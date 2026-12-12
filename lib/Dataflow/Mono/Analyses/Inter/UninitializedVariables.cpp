#include "Dataflow/Mono/Analyses/Inter/UninitializedVariables.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/InterSolver.h"

#include <limits>
#include <utility>
#include <vector>

namespace mono {
namespace {

constexpr uint32_t kInterUninitInvalid = std::numeric_limits<uint32_t>::max();

struct InterUninitEffects {
  enum class Kind : uint8_t {
    None,
    Alloca,
    Store,
    Load,
    BitCast,
    GEP,
    Phi,
    Select,
  };
  Kind InstKind = Kind::None;
  uint32_t SelfIdx = kInterUninitInvalid;
  uint32_t PtrIdx = kInterUninitInvalid;
  uint32_t ClearMaskIdx = kInterUninitInvalid;
  bool ValAlwaysUninit = false;
  uint32_t QueryMask0Idx = kInterUninitInvalid;
  bool Select1AlwaysUninit = false;
  uint32_t QueryMask1Idx = kInterUninitInvalid;
  bool PhiAnyAlwaysUninit = false;
  llvm::SmallVector<uint32_t, 4> PhiQueryMasks;
};

struct InterUninitContext {
  std::vector<llvm::Value *> Universe;
  llvm::DenseMap<const llvm::Value *, uint32_t> ValToIdx;
  std::vector<llvm::BitVector> Masks;
  llvm::DenseMap<llvm::Instruction *, InterUninitEffects> InstEffects;
  llvm::DenseMap<const llvm::Value *, uint32_t> ValQueryMaskCache;
  llvm::DenseMap<const llvm::ReturnInst *, std::pair<bool, uint32_t>>
      RetValQueryCache;
  llvm::SmallVector<uint32_t, 32> PointerIndices;
  llvm::DenseMap<const llvm::Value *, const llvm::Value *> UnderlyingCache;
  llvm::DenseMap<const llvm::Value *, llvm::SmallVector<uint32_t, 4>>
      UnderlyingGroups;

  const llvm::Value *getUnderlyingCached(const llvm::Value *V) {
    if (V == nullptr) {
      return nullptr;
    }
    auto It = UnderlyingCache.find(V);
    if (It != UnderlyingCache.end()) {
      return It->second;
    }
    const llvm::Value *Base = llvm::getUnderlyingObject(V);
    UnderlyingCache.try_emplace(V, Base);
    return Base;
  }

  static bool isAlwaysUninitVal(const llvm::Value *V) {
    return V != nullptr &&
           (llvm::isa<llvm::UndefValue>(V) || llvm::isa<llvm::PoisonValue>(V));
  }

  uint32_t lookupIdx(const llvm::Value *V) const {
    if (V == nullptr) {
      return kInterUninitInvalid;
    }
    auto It = ValToIdx.find(V);
    return It == ValToIdx.end() ? kInterUninitInvalid : It->second;
  }

  std::pair<bool, uint32_t> getQueryForVal(const llvm::Value *V) {
    if (V == nullptr) {
      return {false, kInterUninitInvalid};
    }
    if (isAlwaysUninitVal(V)) {
      return {true, kInterUninitInvalid};
    }
    auto It = ValQueryMaskCache.find(V);
    if (It != ValQueryMaskCache.end()) {
      return {false, It->second};
    }
    const unsigned U = static_cast<unsigned>(Universe.size());
    llvm::BitVector Mask(U, false);
    uint32_t Direct = lookupIdx(V);
    if (Direct != kInterUninitInvalid) {
      Mask.set(Direct);
    }
    if (V->getType()->isPointerTy()) {
      const llvm::Value *Base = getUnderlyingCached(V);
      auto GIt = UnderlyingGroups.find(Base);
      if (GIt != UnderlyingGroups.end()) {
        for (uint32_t CandIdx : GIt->second) {
          Mask.set(CandIdx);
        }
      }
    }
    uint32_t MaskIdx = kInterUninitInvalid;
    if (Mask.any()) {
      MaskIdx = static_cast<uint32_t>(Masks.size());
      Masks.push_back(std::move(Mask));
    }
    ValQueryMaskCache.try_emplace(V, MaskIdx);
    return {false, MaskIdx};
  }
};

class FastInterUninitializedVariablesProblem final
    : public detail::IndexedBitSetProblemBase<
          InterMonoProblem<detail::IndexedBitSetAnalysisTypes>> {
public:
  FastInterUninitializedVariablesProblem(llvm::Function *Entry,
                                         InterUninitContext Ctx)
      : detail::IndexedBitSetProblemBase<
            InterMonoProblem<detail::IndexedBitSetAnalysisTypes>>(
            {Entry}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(Ctx.Universe.size()), false)),
        Ctx(std::move(Ctx)) {}

  void applyNormalFlow(llvm::Instruction *Inst, mono_container_t &Out) const {
    if (Inst == nullptr) {
      return;
    }
    auto It = Ctx.InstEffects.find(Inst);
    if (It == Ctx.InstEffects.end()) {
      return;
    }
    const auto &Eff = It->second;

    auto Test = [&](bool Always, uint32_t MaskIdx) -> bool {
      return Always ||
             (MaskIdx != kInterUninitInvalid && Out.anyCommon(Ctx.Masks[MaskIdx]));
    };

    switch (Eff.InstKind) {
    case InterUninitEffects::Kind::Alloca:
      if (Eff.SelfIdx != kInterUninitInvalid) {
        Out.set(Eff.SelfIdx);
      }
      break;
    case InterUninitEffects::Kind::Store:
      if (Test(Eff.ValAlwaysUninit, Eff.QueryMask0Idx)) {
        if (Eff.PtrIdx != kInterUninitInvalid) {
          Out.set(Eff.PtrIdx);
        }
      } else if (Eff.ClearMaskIdx != kInterUninitInvalid) {
        Out.reset(Ctx.Masks[Eff.ClearMaskIdx]);
      }
      break;
    case InterUninitEffects::Kind::Load:
    case InterUninitEffects::Kind::BitCast:
    case InterUninitEffects::Kind::GEP:
      if (Eff.SelfIdx != kInterUninitInvalid &&
          Test(Eff.ValAlwaysUninit, Eff.QueryMask0Idx)) {
        Out.set(Eff.SelfIdx);
      }
      break;
    case InterUninitEffects::Kind::Phi:
      if (Eff.SelfIdx != kInterUninitInvalid) {
        if (Eff.PhiAnyAlwaysUninit) {
          Out.set(Eff.SelfIdx);
        } else {
          for (uint32_t MIdx : Eff.PhiQueryMasks) {
            if (MIdx != kInterUninitInvalid && Out.anyCommon(Ctx.Masks[MIdx])) {
              Out.set(Eff.SelfIdx);
              break;
            }
          }
        }
      }
      break;
    case InterUninitEffects::Kind::Select:
      if (Eff.SelfIdx != kInterUninitInvalid &&
          (Test(Eff.ValAlwaysUninit, Eff.QueryMask0Idx) ||
           Test(Eff.Select1AlwaysUninit, Eff.QueryMask1Idx))) {
        Out.set(Eff.SelfIdx);
      }
      break;
    case InterUninitEffects::Kind::None:
      break;
    }
  }

  mono_container_t normalFlow(llvm::Instruction *Inst,
                              const mono_container_t &In) override {
    auto Out = In;
    applyNormalFlow(Inst, Out);
    return Out;
  }

  void normalFlowInPlace(llvm::Instruction *Inst, const mono_container_t &In,
                         mono_container_t &Out) override {
    Out = In;
    applyNormalFlow(Inst, Out);
  }

  mono_container_t callFlow(llvm::Instruction *CallSite, llvm::Function *Callee,
                            const mono_container_t &In) override {
    auto Out = In;
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr) {
      return Out;
    }
    auto Key = std::make_pair(Call, Callee);
    auto CacheIt = CallArgCache.find(Key);
    if (CacheIt == CallArgCache.end()) {
      CallArgList List;
      unsigned Index = 0;
      for (auto &Formal : Callee->args()) {
        if (Index >= Call->arg_size()) {
          break;
        }
        uint32_t FIdx = Ctx.lookupIdx(&Formal);
        if (FIdx != kInterUninitInvalid) {
          auto Q = Ctx.getQueryForVal(Call->getArgOperand(Index));
          List.push_back({Q.first, Q.second, FIdx});
        }
        ++Index;
      }
      CacheIt = CallArgCache.try_emplace(Key, std::move(List)).first;
    }
    for (const auto &Entry : CacheIt->second) {
      if (Entry.Always || (Entry.MaskIdx != kInterUninitInvalid &&
                           In.anyCommon(Ctx.Masks[Entry.MaskIdx]))) {
        Out.set(Entry.FormalIdx);
      }
    }
    return Out;
  }

  mono_container_t returnFlow(llvm::Instruction *CallSite, llvm::Function *,
                              llvm::Instruction *ExitStmt, llvm::Instruction *,
                              const mono_container_t &In) override {
    auto Out = In;
    auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
    if (Ret != nullptr && CallSite != nullptr &&
        !CallSite->getType()->isVoidTy()) {
      auto RetIt = Ctx.RetValQueryCache.find(Ret);
      if (RetIt != Ctx.RetValQueryCache.end()) {
        const auto &Q = RetIt->second;
        if (Q.first ||
            (Q.second != kInterUninitInvalid && In.anyCommon(Ctx.Masks[Q.second]))) {
          uint32_t CallIdx = Ctx.lookupIdx(CallSite);
          if (CallIdx != kInterUninitInvalid) {
            Out.set(CallIdx);
          }
        }
      }
    }
    return Out;
  }

  mono_container_t callToRetFlow(llvm::Instruction *, llvm::Instruction *,
                                 llvm::ArrayRef<llvm::Function *>,
                                 const mono_container_t &In) override {
    return In;
  }

  std::unordered_map<llvm::Instruction *, mono_container_t>
  initialSeeds() override {
    std::unordered_map<llvm::Instruction *, mono_container_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry != nullptr && !Entry->empty()) {
      Seeds[&Entry->getEntryBlock().front()] = bottom();
    }
    return Seeds;
  }

  const std::vector<llvm::Value *> &getUniverse() const { return Ctx.Universe; }

private:
  struct CallArgMapping {
    bool Always;
    uint32_t MaskIdx;
    uint32_t FormalIdx;
  };
  using CallArgList = llvm::SmallVector<CallArgMapping, 4>;

  InterUninitContext Ctx;
  llvm::DenseMap<std::pair<const llvm::CallBase *, const llvm::Function *>,
                 CallArgList>
      CallArgCache;
};

InterUninitContext buildInterUninitContext(llvm::Module *M) {
  InterUninitContext Ctx;
  if (M != nullptr) {
    for (auto &F : *M) {
      if (F.isDeclaration()) {
        continue;
      }
      for (auto &Arg : F.args()) {
        Ctx.Universe.push_back(&Arg);
      }
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (llvm::isa<llvm::AllocaInst>(&I) ||
              llvm::isa<llvm::LoadInst>(&I) ||
              llvm::isa<llvm::BitCastInst>(&I) ||
              llvm::isa<llvm::GetElementPtrInst>(&I) ||
              llvm::isa<llvm::PHINode>(&I) ||
              llvm::isa<llvm::SelectInst>(&I)) {
            Ctx.Universe.push_back(&I);
          } else if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            if (!Call->getType()->isVoidTy()) {
              Ctx.Universe.push_back(Call);
            }
          } else if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            if (Store->getPointerOperand() != nullptr) {
              Ctx.Universe.push_back(Store->getPointerOperand());
            }
          }
        }
      }
    }
  }
  detail::sortAndUniqueValues(Ctx.Universe);
  Ctx.ValToIdx = detail::buildValueIndexMap(Ctx.Universe);

  const unsigned U = static_cast<unsigned>(Ctx.Universe.size());
  for (uint32_t I = 0; I < static_cast<uint32_t>(U); ++I) {
    if (Ctx.Universe[I] != nullptr && Ctx.Universe[I]->getType()->isPointerTy()) {
      Ctx.PointerIndices.push_back(I);
      const llvm::Value *Base = Ctx.getUnderlyingCached(Ctx.Universe[I]);
      Ctx.UnderlyingGroups[Base].push_back(I);
    }
  }

  llvm::DenseMap<const llvm::Value *, uint32_t> ClearMaskCache;
  auto GetClearMaskIdx = [&](const llvm::Value *Ptr) -> uint32_t {
    if (Ptr == nullptr) {
      return kInterUninitInvalid;
    }
    auto It = ClearMaskCache.find(Ptr);
    if (It != ClearMaskCache.end()) {
      return It->second;
    }
    const llvm::Value *Base = Ctx.getUnderlyingCached(Ptr);
    llvm::BitVector Mask(U, false);
    uint32_t DirectPtr = Ctx.lookupIdx(Ptr);
    if (DirectPtr != kInterUninitInvalid) {
      Mask.set(DirectPtr);
    }
    auto GIt = Ctx.UnderlyingGroups.find(Base);
    if (GIt != Ctx.UnderlyingGroups.end()) {
      for (uint32_t CandIdx : GIt->second) {
        Mask.set(CandIdx);
      }
    }
    uint32_t Idx = kInterUninitInvalid;
    if (Mask.any()) {
      Idx = static_cast<uint32_t>(Ctx.Masks.size());
      Ctx.Masks.push_back(std::move(Mask));
    }
    ClearMaskCache.try_emplace(Ptr, Idx);
    return Idx;
  };

  if (M != nullptr) {
    for (auto &F : *M) {
      if (F.isDeclaration()) {
        continue;
      }
      for (auto &BB : F) {
        for (auto &I : BB) {
          InterUninitEffects Eff;
          if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
            Eff.InstKind = InterUninitEffects::Kind::Alloca;
            Eff.SelfIdx = Ctx.lookupIdx(Alloca);
          } else if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            Eff.InstKind = InterUninitEffects::Kind::Store;
            Eff.PtrIdx = Ctx.lookupIdx(Store->getPointerOperand());
            auto Q = Ctx.getQueryForVal(Store->getValueOperand());
            Eff.ValAlwaysUninit = Q.first;
            Eff.QueryMask0Idx = Q.second;
            Eff.ClearMaskIdx = GetClearMaskIdx(Store->getPointerOperand());
          } else if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
            Eff.InstKind = InterUninitEffects::Kind::Load;
            Eff.SelfIdx = Ctx.lookupIdx(Load);
            auto Q = Ctx.getQueryForVal(Load->getPointerOperand());
            Eff.ValAlwaysUninit = Q.first;
            Eff.QueryMask0Idx = Q.second;
          } else if (auto *Cast = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
            Eff.InstKind = InterUninitEffects::Kind::BitCast;
            Eff.SelfIdx = Ctx.lookupIdx(Cast);
            auto Q = Ctx.getQueryForVal(Cast->getOperand(0));
            Eff.ValAlwaysUninit = Q.first;
            Eff.QueryMask0Idx = Q.second;
          } else if (auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
            Eff.InstKind = InterUninitEffects::Kind::GEP;
            Eff.SelfIdx = Ctx.lookupIdx(GEP);
            auto Q = Ctx.getQueryForVal(GEP->getPointerOperand());
            Eff.ValAlwaysUninit = Q.first;
            Eff.QueryMask0Idx = Q.second;
          } else if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
            Eff.InstKind = InterUninitEffects::Kind::Phi;
            Eff.SelfIdx = Ctx.lookupIdx(Phi);
            for (auto &Incoming : Phi->incoming_values()) {
              auto Q = Ctx.getQueryForVal(Incoming.get());
              if (Q.first) {
                Eff.PhiAnyAlwaysUninit = true;
                break;
              }
              if (Q.second != kInterUninitInvalid) {
                Eff.PhiQueryMasks.push_back(Q.second);
              }
            }
          } else if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
            Eff.InstKind = InterUninitEffects::Kind::Select;
            Eff.SelfIdx = Ctx.lookupIdx(Select);
            auto Q0 = Ctx.getQueryForVal(Select->getTrueValue());
            auto Q1 = Ctx.getQueryForVal(Select->getFalseValue());
            Eff.ValAlwaysUninit = Q0.first;
            Eff.QueryMask0Idx = Q0.second;
            Eff.Select1AlwaysUninit = Q1.first;
            Eff.QueryMask1Idx = Q1.second;
          } else if (auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(&I)) {
            if (Ret->getReturnValue() != nullptr) {
              Ctx.RetValQueryCache.try_emplace(
                  Ret, Ctx.getQueryForVal(Ret->getReturnValue()));
            }
          }
          if (Eff.InstKind != InterUninitEffects::Kind::None) {
            Ctx.InstEffects.try_emplace(&I, std::move(Eff));
          }
        }
      }
    }
  }
  return Ctx;
}

} // namespace

std::unique_ptr<InterMonoUninitializedVariablesResult>
runInterMonoUninitializedVariables(llvm::Function *Entry) {
  if (Entry == nullptr || Entry->isDeclaration()) {
    return nullptr;
  }
  auto Ctx = buildInterUninitContext(Entry->getParent());
  FastInterUninitializedVariablesProblem Problem(Entry, std::move(Ctx));
  InterMonoSolver<detail::IndexedBitSetAnalysisTypes,
                  kDefaultUninitializedVariablesCallStringLength>
      Solver(Problem);
  Solver.solve();
  const auto &SortedUniverse = Problem.getUniverse();
  return detail::materializeInterResult<InterMonoUninitializedVariablesResult>(
      Solver.getResults(),
      [&SortedUniverse](const llvm::BitVector &BV,
                        UninitializedVariablesDomain::value_type &Dest) {
        detail::bitVectorToStdSetHint(BV, SortedUniverse, Dest.getSet());
      });
}

} // namespace mono
