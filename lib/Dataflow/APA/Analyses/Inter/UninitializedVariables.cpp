#include "Dataflow/APA/Analyses/Inter/UninitializedVariables.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"

#include "Dataflow/APA/Analyses/Inter/FlowHelpers.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace elimination {
namespace {

struct InterUninitializedVariablesAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = UninitializedVariablesFact;
  using transfer_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = UninitializedVariablesDomain;
};

class InterElimUninitializedVariablesProblem
    : public LLVMInterEliminationProblem<
          InterUninitializedVariablesAnalysisTypes> {
public:
  explicit InterElimUninitializedVariablesProblem(
      llvm::Function *Entry, const AliasOracle &Alias,
      llvm::AssumptionCache *AC = nullptr, llvm::DominatorTree *DT = nullptr,
      const dataflow::controlflow::InterCFG *ICF = nullptr)
      : LLVMInterEliminationProblem<InterUninitializedVariablesAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF),
        DL(Entry != nullptr ? &Entry->getParent()->getDataLayout() : nullptr),
        Alias(Alias), AC(AC), DT(DT) {
    buildTransferCache(Entry != nullptr ? Entry->getParent() : nullptr);
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    auto It = Transfers.find(Inst);
    if (It == Transfers.end())
      return In;
    const auto &Act = It->second;
    auto UniversePtr = this->getAbstractDomain().universe();
    const bool SameUniverse = (In.universe() == UniversePtr);

    auto HasIndex = [&](std::size_t Idx, llvm::Value *Val) -> bool {
      if (Idx == kInvalidIdx)
        return false;
      return SameUniverse ? In.testIndex(Idx) : (In.count(Val) != 0);
    };
    auto SetIndex = [&](fact_t &Out, std::size_t Idx, llvm::Value *Val) {
      if (Idx == kInvalidIdx)
        return;
      if (SameUniverse)
        Out.setIndex(Idx);
      else
        Out.insert(Val);
    };

    switch (Act.K) {
    case ActionKind::InsertSelf: {
      if (HasIndex(Act.DstIdx, Act.DstVal))
        return In;
      fact_t Out = In;
      SetIndex(Out, Act.DstIdx, Act.DstVal);
      return Out;
    }
    case ActionKind::StoreAlwaysMark: {
      if (HasIndex(Act.PtrNormIdx, Act.PtrNormVal))
        return In;
      fact_t Out = In;
      SetIndex(Out, Act.PtrNormIdx, Act.PtrNormVal);
      return Out;
    }
    case ActionKind::StoreAlwaysClear: {
      if (In.empty())
        return In;
      fact_t Out = In;
      Out.subtract(Act.ClearMask);
      return Out;
    }
    case ActionKind::StoreConditional: {
      if (HasIndex(Act.SrcIdx, Act.SrcVal)) {
        if (HasIndex(Act.PtrNormIdx, Act.PtrNormVal))
          return In;
        fact_t Out = In;
        SetIndex(Out, Act.PtrNormIdx, Act.PtrNormVal);
        return Out;
      }
      if (In.empty())
        return In;
      fact_t Out = In;
      Out.subtract(Act.ClearMask);
      return Out;
    }
    case ActionKind::PropagateIfSet: {
      if (!HasIndex(Act.SrcIdx, Act.SrcVal) ||
          HasIndex(Act.DstIdx, Act.DstVal))
        return In;
      fact_t Out = In;
      SetIndex(Out, Act.DstIdx, Act.DstVal);
      return Out;
    }
    case ActionKind::PropagateAny2: {
      if ((!HasIndex(Act.SrcIdx, Act.SrcVal) &&
           !HasIndex(Act.SrcIdx2, Act.SrcVal2)) ||
          HasIndex(Act.DstIdx, Act.DstVal))
        return In;
      fact_t Out = In;
      SetIndex(Out, Act.DstIdx, Act.DstVal);
      return Out;
    }
    case ActionKind::PropagatePhi: {
      if (HasIndex(Act.DstIdx, Act.DstVal))
        return In;
      bool AnySet = false;
      for (std::size_t K = 0; K < Act.PhiSrcs.size(); ++K) {
        if (HasIndex(Act.PhiSrcs[K].first, Act.PhiSrcs[K].second)) {
          AnySet = true;
          break;
        }
      }
      if (!AnySet)
        return In;
      fact_t Out = In;
      SetIndex(Out, Act.DstIdx, Act.DstVal);
      return Out;
    }
    }
    return In;
  }

  fact_t callFlow(n_t CallSite, f_t Callee, const fact_t &In) override {
    if (In.empty())
      return this->bottom();
    fact_t Out = retainGlobals(In);
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr) {
      return Out;
    }

    const bool SameUniverse = (In.universe() == GlobalMask.universe());
    llvm_inter::forEachActualFormalPair(
        Call, Callee,
        [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned /*Index*/) {
          bool Uninit = false;
          if (SameUniverse) {
            const std::size_t ActIdx = IndexOf(Actual);
            if (ActIdx != kInvalidIdx && In.testIndex(ActIdx)) {
              Uninit = true;
            } else if (Actual != nullptr && Actual->getType()->isPointerTy()) {
              const std::size_t NormIdx = IndexOf(normalizeMaybePointer(Actual));
              Uninit = (NormIdx != kInvalidIdx && In.testIndex(NormIdx));
            }
          } else {
            Uninit = In.count(Actual) ||
                     (Actual != nullptr && Actual->getType()->isPointerTy() &&
                      In.count(normalizeMaybePointer(Actual)));
          }
          if (Uninit) {
            if (SameUniverse) {
              const std::size_t FormIdx = IndexOf(Formal);
              if (FormIdx != kInvalidIdx) {
                Out.setIndex(FormIdx);
                return;
              }
            }
            Out.insert(Formal);
          }
        });

    return Out;
  }

  fact_t returnFlow(n_t CallSite, f_t Callee, n_t ExitStmt, n_t /*RetSite*/,
                    const fact_t &In) override {
    if (In.empty())
      return this->bottom();
    fact_t Out = retainGlobals(In);
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
    if (Call == nullptr) {
      return Out;
    }

    const bool SameUniverse = (In.universe() == GlobalMask.universe());
    if (Callee != nullptr) {
      llvm_inter::forEachActualFormalPair(
          Call, Callee,
          [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned /*Index*/) {
            if (!Formal->getType()->isPointerTy() || Actual == nullptr)
              return;
            bool FormalUninit = false;
            if (SameUniverse) {
              const std::size_t FormIdx = IndexOf(Formal);
              FormalUninit = (FormIdx != kInvalidIdx && In.testIndex(FormIdx));
            } else {
              FormalUninit = In.count(Formal) != 0;
            }
            if (FormalUninit) {
              llvm::Value *Norm = normalizePointer(Actual);
              if (SameUniverse) {
                const std::size_t NormIdx = IndexOf(Norm);
                if (NormIdx != kInvalidIdx) {
                  Out.setIndex(NormIdx);
                  return;
                }
              }
              Out.insert(Norm);
            }
          });
    }

    if (llvm_inter::hasConcreteReturnValue(Call, Ret)) {
      llvm::Value *RV = Ret->getReturnValue();
      const bool RetUninit =
          SameUniverse ? (IndexOf(RV) != kInvalidIdx && In.testIndex(IndexOf(RV)))
                       : (In.count(RV) != 0);
      if (RetUninit) {
        if (SameUniverse && IndexOf(CallSite) != kInvalidIdx)
          Out.setIndex(IndexOf(CallSite));
        else
          Out.insert(CallSite);
      }
    }
    return Out;
  }

  fact_t callToRetFlow(n_t CallSite, n_t /*RetSite*/,
                       const std::vector<f_t> & /*Callees*/,
                       const fact_t &In) override {
    return normalFlow(CallSite, In);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry == nullptr || Entry->empty()) {
      return Seeds;
    }
    Seeds[&*Entry->getEntryBlock().begin()] = this->bottom();
    return Seeds;
  }

private:
  static constexpr std::size_t kInvalidIdx =
      std::numeric_limits<std::size_t>::max();

  enum class ActionKind : std::uint8_t {
    InsertSelf,
    StoreAlwaysMark,
    StoreAlwaysClear,
    StoreConditional,
    PropagateIfSet,
    PropagateAny2,
    PropagatePhi
  };

  struct TransferAction {
    ActionKind K = ActionKind::InsertSelf;
    std::size_t DstIdx = kInvalidIdx;
    std::size_t SrcIdx = kInvalidIdx;
    std::size_t SrcIdx2 = kInvalidIdx;
    std::size_t PtrNormIdx = kInvalidIdx;
    llvm::Value *DstVal = nullptr;
    llvm::Value *SrcVal = nullptr;
    llvm::Value *SrcVal2 = nullptr;
    llvm::Value *PtrNormVal = nullptr;
    fact_t ClearMask;
    llvm::SmallVector<std::pair<std::size_t, llvm::Value *>, 4> PhiSrcs;
  };

  const llvm::DataLayout *DL = nullptr;
  AliasOracle Alias;
  llvm::AssumptionCache *AC = nullptr;
  llvm::DominatorTree *DT = nullptr;
  llvm::DenseMap<const llvm::Value *, std::size_t> ValIndices;
  llvm::DenseMap<const llvm::Value *, const llvm::Value *> BaseCache;
  llvm::DenseMap<const llvm::Instruction *, TransferAction> Transfers;
  mutable fact_t GlobalMask;
  mutable std::size_t SyncedUniverseCount = 0;

  std::size_t IndexOf(const llvm::Value *V) const {
    if (V == nullptr)
      return kInvalidIdx;
    auto It = ValIndices.find(V);
    return It != ValIndices.end() ? It->second : kInvalidIdx;
  }

  void syncGlobalMask() const {
    const auto U = GlobalMask.universe();
    const std::size_t CurSize = U->size();
    if (SyncedUniverseCount == CurSize)
      return;
    for (std::size_t Idx = SyncedUniverseCount; Idx < CurSize; ++Idx) {
      const llvm::Value *V = U->Values[Idx];
      if (V != nullptr && llvm::isa<llvm::GlobalValue>(V))
        GlobalMask.setIndex(Idx);
    }
    SyncedUniverseCount = CurSize;
  }

  fact_t retainGlobals(const fact_t &In) const {
    if (In.empty())
      return this->bottom();
    if (In.universe() == GlobalMask.universe()) {
      syncGlobalMask();
      return fact_t::filter(In, GlobalMask);
    }
    fact_t Out = this->bottom();
    llvm_inter::copyGlobalValueFacts(In, Out);
    return Out;
  }

  void buildTransferCache(llvm::Module *M) {
    const auto Empty = this->bottom();
    GlobalMask = Empty;
    SyncedUniverseCount = 0;
    if (M == nullptr)
      return;
    (void)DL;

    std::vector<llvm::Value *> PointerValues;
    auto Intern = [&](llvm::Value *V) -> std::size_t {
      if (V == nullptr)
        return kInvalidIdx;
      auto It = ValIndices.find(V);
      if (It != ValIndices.end())
        return It->second;
      const std::size_t Idx = GlobalMask.internIndex(V);
      ValIndices.try_emplace(V, Idx);
      if (llvm::isa<llvm::GlobalValue>(V))
        GlobalMask.setIndex(Idx);
      if (V->getType()->isPointerTy()) {
        PointerValues.push_back(V);
        const auto *Base = llvm::getUnderlyingObject(V);
        BaseCache.try_emplace(V, Base);
        if (Base != nullptr && ValIndices.find(Base) == ValIndices.end()) {
          auto *BaseMut = const_cast<llvm::Value *>(Base);
          const std::size_t BaseIdx = GlobalMask.internIndex(BaseMut);
          ValIndices.try_emplace(Base, BaseIdx);
          if (llvm::isa<llvm::GlobalValue>(BaseMut))
            GlobalMask.setIndex(BaseIdx);
        }
      }
      return Idx;
    };

    for (auto &GV : M->global_values())
      Intern(&GV);
    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      for (auto &Arg : F.args())
        Intern(&Arg);
      for (auto &BB : F) {
        for (auto &I : BB) {
          Intern(&I);
          for (auto &Op : I.operands())
            Intern(Op.get());
        }
      }
    }
    SyncedUniverseCount = GlobalMask.universe()->size();

    llvm::DenseMap<const llvm::Value *, fact_t> BaseClear;
    for (llvm::Value *Candidate : PointerValues) {
      const auto *Base = getBaseObject(Candidate);
      const auto *Norm = Base != nullptr ? Base : Candidate;
      auto It = BaseClear.find(Norm);
      if (It == BaseClear.end())
        It = BaseClear.try_emplace(Norm, Empty).first;
      It->second.setIndex(IndexOf(Candidate));
      It->second.setIndex(IndexOf(Norm));
    }

    llvm::DenseMap<const llvm::Value *, fact_t> StrippedPtrClear;
    if (Alias.isEnabled() && !Alias.usesLLVMAA()) {
      for (llvm::Value *Candidate : PointerValues) {
        const llvm::Value *Stripped = Candidate->stripPointerCasts();
        auto It = StrippedPtrClear.find(Stripped);
        if (It == StrippedPtrClear.end())
          It = StrippedPtrClear.try_emplace(Stripped, Empty).first;
        It->second.setIndex(IndexOf(Candidate));
      }
    }

    llvm::DenseMap<const llvm::Value *, fact_t> AliasClear;
    auto GetAliasClear = [&](llvm::Value *Ptr) -> const fact_t * {
      if (!Alias.isEnabled() || Ptr == nullptr)
        return nullptr;
      auto It = AliasClear.find(Ptr);
      if (It != AliasClear.end())
        return &It->second;
      fact_t Kill = Empty;
      if (Alias.usesLLVMAA()) {
        llvm::MemoryLocation StoreLoc(
            Ptr, llvm::LocationSize::beforeOrAfterPointer(), llvm::AAMDNodes());
        for (llvm::Value *Candidate : PointerValues) {
          llvm::MemoryLocation CandLoc(
              Candidate, llvm::LocationSize::beforeOrAfterPointer(),
              llvm::AAMDNodes());
          if (Alias.mayAlias(Ptr, StoreLoc, Candidate, CandLoc))
            Kill.setIndex(IndexOf(Candidate));
        }
      } else {
        auto StrippedIt = StrippedPtrClear.find(Ptr->stripPointerCasts());
        if (StrippedIt != StrippedPtrClear.end())
          Kill.unionWith(StrippedIt->second);
      }
      return &AliasClear.try_emplace(Ptr, std::move(Kill)).first->second;
    };

    auto BuildClearMask = [&](llvm::Value *Ptr, bool IncludeAA) -> fact_t {
      const auto *Base = getBaseObject(Ptr);
      const auto *Norm = Base != nullptr ? Base : Ptr;
      auto BaseIt = BaseClear.find(Norm);
      fact_t Mask = BaseIt != BaseClear.end() ? BaseIt->second : Empty;
      if (BaseIt == BaseClear.end()) {
        if (std::size_t NormIdx = IndexOf(Norm); NormIdx != kInvalidIdx)
          Mask.setIndex(NormIdx);
      }
      if (IncludeAA) {
        if (const auto *AliasMask = GetAliasClear(Ptr))
          Mask.unionWith(*AliasMask);
      }
      return Mask;
    };

    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
            TransferAction Act;
            Act.K = ActionKind::InsertSelf;
            Act.DstVal = Alloca;
            Act.DstIdx = IndexOf(Alloca);
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            auto *Ptr = Store->getPointerOperand();
            auto *Val = Store->getValueOperand();
            if (Ptr == nullptr)
              continue;
            llvm::Value *NormPtr = normalizePointer(Ptr);
            const std::size_t NormIdx = IndexOf(NormPtr);

            TransferAction Act;
            Act.PtrNormVal = NormPtr;
            Act.PtrNormIdx = NormIdx;
            if (llvm::isa<llvm::UndefValue>(Val) ||
                llvm::isa<llvm::PoisonValue>(Val)) {
              Act.K = ActionKind::StoreAlwaysMark;
              Transfers.try_emplace(&I, std::move(Act));
              continue;
            }

            Act.ClearMask = BuildClearMask(Ptr, /*IncludeAA=*/true);
            if (llvm::isGuaranteedNotToBeUndefOrPoison(Val, AC, Store, DT)) {
              Act.K = ActionKind::StoreAlwaysClear;
              Transfers.try_emplace(&I, std::move(Act));
              continue;
            }

            if (auto *StoredInst = llvm::dyn_cast<llvm::Instruction>(Val)) {
              Act.K = ActionKind::StoreConditional;
              Act.SrcVal = StoredInst;
              Act.SrcIdx = IndexOf(StoredInst);
            } else {
              Act.K = ActionKind::StoreAlwaysClear;
            }
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
            llvm::Value *Src = normalizeMaybePointer(Load->getPointerOperand());
            TransferAction Act;
            Act.K = ActionKind::PropagateIfSet;
            Act.SrcVal = Src;
            Act.SrcIdx = IndexOf(Src);
            Act.DstVal = Load;
            Act.DstIdx = IndexOf(Load);
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
            llvm::Value *Src = normalizeMaybePointer(GEP->getPointerOperand());
            TransferAction Act;
            Act.K = ActionKind::PropagateIfSet;
            Act.SrcVal = Src;
            Act.SrcIdx = IndexOf(Src);
            Act.DstVal = GEP;
            Act.DstIdx = IndexOf(GEP);
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
            TransferAction Act;
            Act.K = ActionKind::PropagatePhi;
            Act.DstVal = Phi;
            Act.DstIdx = IndexOf(Phi);
            for (auto &IncomingUse : Phi->incoming_values()) {
              llvm::Value *Inc = IncomingUse.get();
              Act.PhiSrcs.emplace_back(IndexOf(Inc), Inc);
            }
            if (!Act.PhiSrcs.empty())
              Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
            llvm::Value *TVal = normalizeMaybePointer(Select->getTrueValue());
            llvm::Value *FVal = normalizeMaybePointer(Select->getFalseValue());
            TransferAction Act;
            Act.K = ActionKind::PropagateAny2;
            Act.SrcVal = TVal;
            Act.SrcIdx = IndexOf(TVal);
            Act.SrcVal2 = FVal;
            Act.SrcIdx2 = IndexOf(FVal);
            Act.DstVal = Select;
            Act.DstIdx = IndexOf(Select);
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
            llvm::Value *Src = normalizeMaybePointer(Cast->getOperand(0));
            TransferAction Act;
            Act.K = ActionKind::PropagateIfSet;
            Act.SrcVal = Src;
            Act.SrcIdx = IndexOf(Src);
            Act.DstVal = Cast;
            Act.DstIdx = IndexOf(Cast);
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *Freeze = llvm::dyn_cast<llvm::FreezeInst>(&I)) {
            llvm::Value *Src = normalizeMaybePointer(Freeze->getOperand(0));
            TransferAction Act;
            Act.K = ActionKind::PropagateIfSet;
            Act.SrcVal = Src;
            Act.SrcIdx = IndexOf(Src);
            Act.DstVal = Freeze;
            Act.DstIdx = IndexOf(Freeze);
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            auto *Callee = Call->getCalledFunction();
            if (Callee == nullptr || Call->arg_size() < 2)
              continue;
            const auto ID = Callee->getIntrinsicID();
            if (ID == llvm::Intrinsic::memset) {
              auto *Dest = Call->getArgOperand(0);
              auto *Val = Call->getArgOperand(1);
              llvm::Value *NormDest = normalizePointer(Dest);
              TransferAction Act;
              Act.PtrNormVal = NormDest;
              Act.PtrNormIdx = IndexOf(NormDest);
              if (llvm::isa<llvm::UndefValue>(Val)) {
                Act.K = ActionKind::StoreAlwaysMark;
              } else {
                Act.K = ActionKind::StoreAlwaysClear;
                Act.ClearMask = BuildClearMask(Dest, /*IncludeAA=*/false);
              }
              Transfers.try_emplace(&I, std::move(Act));
            } else if (ID == llvm::Intrinsic::memcpy ||
                       ID == llvm::Intrinsic::memmove) {
              auto *Dest = Call->getArgOperand(0);
              auto *Src = Call->getArgOperand(1);
              llvm::Value *NormDest = normalizePointer(Dest);
              TransferAction Act;
              Act.K = ActionKind::StoreConditional;
              Act.SrcVal = Src;
              Act.SrcIdx = IndexOf(Src);
              Act.PtrNormVal = NormDest;
              Act.PtrNormIdx = IndexOf(NormDest);
              Act.ClearMask = BuildClearMask(Dest, /*IncludeAA=*/false);
              Transfers.try_emplace(&I, std::move(Act));
            }
          }
        }
      }
    }
  }

  const llvm::Value *getBaseObject(const llvm::Value *V) const {
    (void)DL;
    auto It = BaseCache.find(V);
    if (It != BaseCache.end())
      return It->second;
    return llvm::getUnderlyingObject(V);
  }

  llvm::Value *normalizePointer(llvm::Value *Ptr) const {
    auto *Base = getBaseObject(Ptr);
    return Base != nullptr ? const_cast<llvm::Value *>(Base) : Ptr;
  }

  llvm::Value *normalizeMaybePointer(llvm::Value *V) const {
    if (V != nullptr && V->getType()->isPointerTy()) {
      return normalizePointer(V);
    }
    return V;
  }
};

} // namespace

InterUninitializedVariablesResult runInterElimUninitializedVariables(
    llvm::Function *Entry, llvm::AAResults *AA, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, const dataflow::controlflow::InterCFG *ICF,
    EliminationOptions Options) {
  return runInterElimUninitializedVariables(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      AC, DT, ICF, std::move(Options));
}

InterUninitializedVariablesResult runInterElimUninitializedVariables(
    llvm::Function *Entry, const AliasOracle &Alias,
    llvm::AssumptionCache *AC, llvm::DominatorTree *DT,
    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  InterUninitializedVariablesResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }

  InterElimUninitializedVariablesProblem Problem(Entry, Alias, AC, DT, ICF);
  InterEliminationSolver<
      InterUninitializedVariablesAnalysisTypes,
      kDefaultInterElimUninitializedVariablesCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Res = Solver.getResults()) {
    Out = *Res;
  }
  Out.setSolveStatus(Status);
  return Out;
}

InterUninitializedVariablesResult runInterSummaryElimUninitializedVariables(
    llvm::Function *Entry, llvm::AAResults *AA, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  return runInterSummaryElimUninitializedVariables(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      AC, DT, ICF, std::move(Options));
}

InterUninitializedVariablesResult runInterSummaryElimUninitializedVariables(
    llvm::Function *Entry, const AliasOracle &Alias,
    llvm::AssumptionCache *AC, llvm::DominatorTree *DT,
    const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  InterUninitializedVariablesResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }

  InterElimUninitializedVariablesProblem Problem(Entry, Alias, AC, DT, ICF);
  ForwardInterSummarySolver<
      InterUninitializedVariablesAnalysisTypes,
      kDefaultInterElimUninitializedVariablesCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Res = Solver.getResults()) {
    Out = *Res;
  }
  Out.setSolveStatus(Status);
  Out.setSummarySolveDiagnostics(Solver.resultDiagnostics());
  return Out;
}

} // namespace elimination
