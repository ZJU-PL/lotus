#include "Dataflow/APA/Analyses/Intra/UninitializedVariables.h"

#include "../SolverKernels.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"

#include <limits>
#include <utility>
#include <vector>

namespace elimination {
namespace {

class ElimUninitializedVariablesProblem
    : public LLVMIntraEliminationProblem<UninitializedVariablesFact,
                                         UninitializedVariablesDomain> {
public:
  ElimUninitializedVariablesProblem(llvm::Function *F, const AliasOracle &Alias,
                                    llvm::AssumptionCache *AC,
                                    llvm::DominatorTree *DT)
      : LLVMIntraEliminationProblem<UninitializedVariablesFact,
                                    UninitializedVariablesDomain>(F),
        DL(F != nullptr ? &F->getParent()->getDataLayout() : nullptr),
        Alias(Alias), AC(AC), DT(DT) {
    buildTransferCache(F);
  }

  UninitializedVariablesFact
  applyTransfer(const transfer_t &T,
                const UninitializedVariablesFact &In) const override {
    auto It = Transfers.find(T);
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
    auto SetIndex = [&](UninitializedVariablesFact &Out, std::size_t Idx,
                        llvm::Value *Val) {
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
      UninitializedVariablesFact Out = In;
      SetIndex(Out, Act.DstIdx, Act.DstVal);
      return Out;
    }
    case ActionKind::StoreAlwaysMark: {
      if (HasIndex(Act.PtrNormIdx, Act.PtrNormVal))
        return In;
      UninitializedVariablesFact Out = In;
      SetIndex(Out, Act.PtrNormIdx, Act.PtrNormVal);
      return Out;
    }
    case ActionKind::StoreAlwaysClear: {
      if (In.empty())
        return In;
      UninitializedVariablesFact Out = In;
      Out.subtract(Act.ClearMask);
      return Out;
    }
    case ActionKind::StoreConditional: {
      if (HasIndex(Act.SrcIdx, Act.SrcVal)) {
        if (HasIndex(Act.PtrNormIdx, Act.PtrNormVal))
          return In;
        UninitializedVariablesFact Out = In;
        SetIndex(Out, Act.PtrNormIdx, Act.PtrNormVal);
        return Out;
      }
      if (In.empty())
        return In;
      UninitializedVariablesFact Out = In;
      Out.subtract(Act.ClearMask);
      return Out;
    }
    case ActionKind::PropagateIfSet: {
      if (!HasIndex(Act.SrcIdx, Act.SrcVal) ||
          HasIndex(Act.DstIdx, Act.DstVal))
        return In;
      UninitializedVariablesFact Out = In;
      SetIndex(Out, Act.DstIdx, Act.DstVal);
      return Out;
    }
    case ActionKind::PropagateAny2: {
      if ((!HasIndex(Act.SrcIdx, Act.SrcVal) &&
           !HasIndex(Act.SrcIdx2, Act.SrcVal2)) ||
          HasIndex(Act.DstIdx, Act.DstVal))
        return In;
      UninitializedVariablesFact Out = In;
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
      UninitializedVariablesFact Out = In;
      SetIndex(Out, Act.DstIdx, Act.DstVal);
      return Out;
    }
    }
    return In;
  }

  UninitializedVariablesFact initialFact() const override {
    return this->bottom();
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
    UninitializedVariablesFact ClearMask;
    llvm::SmallVector<std::pair<std::size_t, llvm::Value *>, 4> PhiSrcs;
  };

  const llvm::DataLayout *DL;
  AliasOracle Alias;
  llvm::AssumptionCache *AC = nullptr;
  llvm::DominatorTree *DT = nullptr;
  llvm::DenseMap<const llvm::Instruction *, TransferAction> Transfers;

  void buildTransferCache(llvm::Function *F) {
    if (F == nullptr || F->isDeclaration())
      return;
    (void)DL;

    const auto Empty = this->bottom();
    auto Universe = Empty;
    llvm::DenseMap<const llvm::Value *, std::size_t> ValIndices;
    llvm::DenseMap<const llvm::Value *, const llvm::Value *> BaseCache;
    std::vector<llvm::Value *> PointerValues;

    auto Intern = [&](llvm::Value *V) -> std::size_t {
      if (V == nullptr)
        return kInvalidIdx;
      auto It = ValIndices.find(V);
      if (It != ValIndices.end())
        return It->second;
      const std::size_t Idx = Universe.internIndex(V);
      ValIndices.try_emplace(V, Idx);
      if (V->getType()->isPointerTy()) {
        PointerValues.push_back(V);
        const auto *Base = llvm::getUnderlyingObject(V);
        BaseCache.try_emplace(V, Base);
        if (Base != nullptr &&
            ValIndices.find(Base) == ValIndices.end()) {
          const std::size_t BaseIdx =
              Universe.internIndex(const_cast<llvm::Value *>(Base));
          ValIndices.try_emplace(Base, BaseIdx);
        }
      }
      return Idx;
    };

    for (auto &Arg : F->args())
      Intern(&Arg);
    for (auto &BB : *F) {
      for (auto &I : BB) {
        Intern(&I);
        for (auto &Op : I.operands())
          Intern(Op.get());
      }
    }

    auto GetBaseObject = [&](const llvm::Value *V) -> const llvm::Value * {
      auto It = BaseCache.find(V);
      if (It != BaseCache.end())
        return It->second;
      return llvm::getUnderlyingObject(V);
    };

    auto NormalizePtr = [&](llvm::Value *Ptr) -> llvm::Value * {
      const auto *Base = GetBaseObject(Ptr);
      return Base != nullptr ? const_cast<llvm::Value *>(Base) : Ptr;
    };

    auto NormalizeMaybePtr = [&](llvm::Value *V) -> llvm::Value * {
      if (V != nullptr && V->getType()->isPointerTy())
        return NormalizePtr(V);
      return V;
    };

    auto IndexOf = [&](const llvm::Value *V) -> std::size_t {
      if (V == nullptr)
        return kInvalidIdx;
      auto It = ValIndices.find(V);
      return It != ValIndices.end() ? It->second : kInvalidIdx;
    };

    llvm::DenseMap<const llvm::Value *, UninitializedVariablesFact> BaseClear;
    for (llvm::Value *Candidate : PointerValues) {
      const auto *Base = GetBaseObject(Candidate);
      const auto *Norm = Base != nullptr ? Base : Candidate;
      auto It = BaseClear.find(Norm);
      if (It == BaseClear.end())
        It = BaseClear.try_emplace(Norm, Empty).first;
      It->second.setIndex(IndexOf(Candidate));
      It->second.setIndex(IndexOf(Norm));
    }

    llvm::DenseMap<const llvm::Value *, UninitializedVariablesFact>
        StrippedPtrClear;
    if (Alias.isEnabled() && !Alias.usesLLVMAA()) {
      for (llvm::Value *Candidate : PointerValues) {
        const llvm::Value *Stripped = Candidate->stripPointerCasts();
        auto It = StrippedPtrClear.find(Stripped);
        if (It == StrippedPtrClear.end())
          It = StrippedPtrClear.try_emplace(Stripped, Empty).first;
        It->second.setIndex(IndexOf(Candidate));
      }
    }

    llvm::DenseMap<const llvm::Value *, UninitializedVariablesFact> AliasClear;
    auto GetAliasClear =
        [&](llvm::Value *Ptr) -> const UninitializedVariablesFact * {
      if (!Alias.isEnabled() || Ptr == nullptr)
        return nullptr;
      auto It = AliasClear.find(Ptr);
      if (It != AliasClear.end())
        return &It->second;
      UninitializedVariablesFact Kill = Empty;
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
        // UninitializedVariables is a may-analysis; clearing on MayAlias
        // under unification PTA (e.g. DyckAA) is unsound. Only clear exact
        // must-alias pointers (plus BaseClear when underlying object matches).
        auto StrippedIt = StrippedPtrClear.find(Ptr->stripPointerCasts());
        if (StrippedIt != StrippedPtrClear.end())
          Kill.unionWith(StrippedIt->second);
      }
      return &AliasClear.try_emplace(Ptr, std::move(Kill)).first->second;
    };

    auto BuildClearMask = [&](llvm::Value *Ptr,
                              bool IncludeAA) -> UninitializedVariablesFact {
      const auto *Base = GetBaseObject(Ptr);
      const auto *Norm = Base != nullptr ? Base : Ptr;
      auto BaseIt = BaseClear.find(Norm);
      UninitializedVariablesFact Mask =
          BaseIt != BaseClear.end() ? BaseIt->second : Empty;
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

    for (auto &BB : *F) {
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
          llvm::Value *NormPtr = NormalizePtr(Ptr);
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
          llvm::Value *Src = NormalizeMaybePtr(Load->getPointerOperand());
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
          llvm::Value *Src = NormalizeMaybePtr(GEP->getPointerOperand());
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
          llvm::Value *TVal = NormalizeMaybePtr(Select->getTrueValue());
          llvm::Value *FVal = NormalizeMaybePtr(Select->getFalseValue());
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
          llvm::Value *Src = NormalizeMaybePtr(Cast->getOperand(0));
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
          llvm::Value *Src = NormalizeMaybePtr(Freeze->getOperand(0));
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
            llvm::Value *NormDest = NormalizePtr(Dest);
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
            llvm::Value *NormDest = NormalizePtr(Dest);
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
};

} // namespace

UninitializedVariablesResult
runIntraElimUninitializedVariables(llvm::Function *F, EliminationOptions Opts) {
  return runIntraElimUninitializedVariables(
      F, AliasOracle::defaultDyckAA(F != nullptr ? F->getParent() : nullptr),
      nullptr, nullptr, Opts);
}

UninitializedVariablesResult
runIntraElimUninitializedVariables(llvm::Function *F, llvm::AAResults *AA,
                                   EliminationOptions Opts) {
  return runIntraElimUninitializedVariables(F, AA, nullptr, nullptr, Opts);
}

UninitializedVariablesResult runIntraElimUninitializedVariables(
    llvm::Function *F, llvm::AAResults *AA, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, EliminationOptions Opts) {
  return runIntraElimUninitializedVariables(
      F, AliasOracle::resolve(AA, F != nullptr ? F->getParent() : nullptr), AC,
      DT, Opts);
}

UninitializedVariablesResult runIntraElimUninitializedVariables(
    llvm::Function *F, const AliasOracle &Alias, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return UninitializedVariablesResult{};
  }

  ElimUninitializedVariablesProblem Problem(F, Alias, AC, DT);
  IntraEliminationSolver<LLVMAnalysisTypes<UninitializedVariablesFact,
                                           UninitializedVariablesDomain>>
      Solver(Problem, Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination
