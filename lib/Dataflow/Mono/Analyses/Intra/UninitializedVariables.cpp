#include "Dataflow/Mono/Analyses/Intra/UninitializedVariables.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/IntraSolver.h"

#include <limits>
#include <memory>
#include <vector>

using namespace llvm;

namespace mono {
namespace {

constexpr uint32_t kUninitInvalidIdx = std::numeric_limits<uint32_t>::max();

bool functionHasUninitSource(const Function &F) {
  for (const auto &BB : F) {
    for (const auto &I : BB) {
      if (isa<AllocaInst>(&I)) {
        return true;
      }
      if (const auto *Store = dyn_cast<StoreInst>(&I)) {
        if (isa<UndefValue>(Store->getValueOperand())) {
          return true;
        }
      } else if (const auto *Call = dyn_cast<CallBase>(&I)) {
        const auto *Callee = Call->getCalledFunction();
        if (Callee != nullptr &&
            Callee->getIntrinsicID() == Intrinsic::memset &&
            Call->arg_size() >= 2 && isa<UndefValue>(Call->getArgOperand(1))) {
          return true;
        }
      }
    }
  }
  return false;
}

struct UninitInstEffects {
  enum class Kind : uint8_t {
    None,
    Alloca,
    StoreUndef,
    StoreVal,
    Load,
    BitCast,
    GEP,
    Phi,
    Select,
    MemSetUndef,
    MemSetVal,
    MemCpyMove,
  };
  Kind InstKind = Kind::None;
  uint32_t SelfIdx = kUninitInvalidIdx;
  uint32_t PtrIdx = kUninitInvalidIdx;
  uint32_t ClearMaskIdx = kUninitInvalidIdx;
  uint32_t QueryMask0Idx = kUninitInvalidIdx;
  uint32_t QueryMask1Idx = kUninitInvalidIdx;
  SmallVector<uint32_t, 4> PhiIncomingIdxs;
};

struct UninitContext {
  std::vector<Value *> Universe;
  std::vector<llvm::BitVector> Masks;
  llvm::DenseMap<Instruction *, UninitInstEffects> InstEffects;
};

UninitContext buildUninitContext(Function *F, lotus::AliasAnalysisWrapper *AA,
                                 detail::AliasMemoizer &Memo) {
  UninitContext Ctx;
  std::vector<Value *> &Universe = Ctx.Universe;
  Universe.reserve(detail::estimateInstructionCount(*F));

  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      if (isa<AllocaInst>(&Inst) || isa<LoadInst>(&Inst) ||
          isa<BitCastInst>(&Inst) || isa<GetElementPtrInst>(&Inst) ||
          isa<PHINode>(&Inst) || isa<SelectInst>(&Inst)) {
        Universe.push_back(&Inst);
      } else if (auto *Store = dyn_cast<StoreInst>(&Inst)) {
        if (Store->getPointerOperand() != nullptr) {
          Universe.push_back(Store->getPointerOperand());
        }
      } else if (auto *Call = dyn_cast<CallBase>(&Inst)) {
        auto *Callee = Call->getCalledFunction();
        if (Callee != nullptr &&
            (Callee->getIntrinsicID() == Intrinsic::memset ||
             Callee->getIntrinsicID() == Intrinsic::memcpy ||
             Callee->getIntrinsicID() == Intrinsic::memmove) &&
            Call->arg_size() >= 2 && Call->getArgOperand(0) != nullptr) {
          Universe.push_back(Call->getArgOperand(0));
        }
      }
    }
  }
  detail::sortAndUniqueValues(Universe);
  const unsigned U = static_cast<unsigned>(Universe.size());
  const auto ValToIdx = detail::buildValueIndexMap(Universe);
  auto LookupIdx = [&](const Value *V) -> uint32_t {
    if (V == nullptr) {
      return kUninitInvalidIdx;
    }
    auto It = ValToIdx.find(V);
    return It == ValToIdx.end() ? kUninitInvalidIdx : It->second;
  };

  detail::PointerBaseGrouping Grouping;
  for (uint32_t I = 0; I < static_cast<uint32_t>(U); ++I) {
    Grouping.addMember(Universe[I], I, Memo);
  }
  const bool UseDyckEquiv = Memo.usesDyckEquivClasses();
  Grouping.buildDyckClasses(Memo);

  llvm::DenseMap<const Value *, const Value *> UnderlyingCache;
  auto GetUnderlyingCached = [&](const Value *V) -> const Value * {
    if (V == nullptr) {
      return nullptr;
    }
    auto It = UnderlyingCache.find(V);
    if (It != UnderlyingCache.end()) {
      return It->second;
    }
    const Value *Base = llvm::getUnderlyingObject(V);
    UnderlyingCache.try_emplace(V, Base);
    return Base;
  };

  llvm::DenseMap<const Value *, uint32_t> ClearMaskCache;
  llvm::DenseMap<const Value *, uint32_t> QueryMaskCache;
  llvm::DenseMap<const Value *, uint32_t> PtrBaseQueryMaskCache;

  auto GetClearMaskIdx = [&](const Value *Ptr) -> uint32_t {
    if (Ptr == nullptr) {
      return kUninitInvalidIdx;
    }
    if (Memo.hasAA() && Ptr->getType()->isPointerTy()) {
      const Value *PtrBase = Memo.stripCastsCached(Ptr);
      auto It = ClearMaskCache.find(PtrBase);
      if (It != ClearMaskCache.end()) {
        return It->second;
      }
      uint32_t MaskIdx = static_cast<uint32_t>(Ctx.Masks.size());
      llvm::BitVector Mask(U, false);
      if (UseDyckEquiv) {
        auto GIt = Grouping.BaseToGroupIdx.find(PtrBase);
        if (GIt != Grouping.BaseToGroupIdx.end()) {
          for (uint32_t CandIdx : Grouping.Groups[GIt->second].MemberIdxs) {
            Mask.set(CandIdx);
          }
        }
      } else {
        for (const auto &Group : Grouping.Groups) {
          if (Group.Base == PtrBase ||
              Memo.queryStrippedCached(PtrBase, Group.Base) ==
                  AliasResult::MustAlias) {
            for (uint32_t CandIdx : Group.MemberIdxs) {
              Mask.set(CandIdx);
            }
          }
        }
      }
      Ctx.Masks.push_back(std::move(Mask));
      ClearMaskCache.try_emplace(PtrBase, MaskIdx);
      return MaskIdx;
    }
    auto It = ClearMaskCache.find(Ptr);
    if (It != ClearMaskCache.end()) {
      return It->second;
    }
    uint32_t MaskIdx = static_cast<uint32_t>(Ctx.Masks.size());
    llvm::BitVector Mask(U, false);
    const Value *Base = GetUnderlyingCached(Ptr);
    for (uint32_t I = 0; I < static_cast<uint32_t>(U); ++I) {
      Value *Cand = Universe[I];
      if (Cand == Ptr ||
          (Cand->getType()->isPointerTy() &&
           GetUnderlyingCached(Cand) == Base)) {
        Mask.set(I);
      }
    }
    Ctx.Masks.push_back(std::move(Mask));
    ClearMaskCache.try_emplace(Ptr, MaskIdx);
    return MaskIdx;
  };

  auto GetQueryMaskIdx = [&](const Value *V) -> uint32_t {
    if (V == nullptr) {
      return kUninitInvalidIdx;
    }
    auto It = QueryMaskCache.find(V);
    if (It != QueryMaskCache.end()) {
      return It->second;
    }
    uint32_t DirectIdx = LookupIdx(V);
    if (!V->getType()->isPointerTy()) {
      if (DirectIdx == kUninitInvalidIdx) {
        QueryMaskCache.try_emplace(V, kUninitInvalidIdx);
        return kUninitInvalidIdx;
      }
      uint32_t MaskIdx = static_cast<uint32_t>(Ctx.Masks.size());
      llvm::BitVector Mask(U, false);
      Mask.set(DirectIdx);
      Ctx.Masks.push_back(std::move(Mask));
      QueryMaskCache.try_emplace(V, MaskIdx);
      return MaskIdx;
    }

    const Value *VBase = Memo.stripCastsCached(V);
    auto BaseIt = PtrBaseQueryMaskCache.find(VBase);
    uint32_t BaseMaskIdx = kUninitInvalidIdx;
    if (BaseIt != PtrBaseQueryMaskCache.end()) {
      BaseMaskIdx = BaseIt->second;
    } else {
      llvm::BitVector Mask(U, false);
      if (UseDyckEquiv) {
        Grouping.forEachDyckMayAliasGroup(
            VBase, Memo, kUninitInvalidIdx,
            [&](const detail::PointerBaseGroup &Group) {
              for (uint32_t CandIdx : Group.MemberIdxs) {
                Mask.set(CandIdx);
              }
            });
      } else {
        for (const auto &Group : Grouping.Groups) {
          if (Group.Base == VBase || !Memo.hasAA() ||
              Memo.queryStrippedCached(VBase, Group.Base) !=
                  AliasResult::NoAlias) {
            for (uint32_t CandIdx : Group.MemberIdxs) {
              Mask.set(CandIdx);
            }
          }
        }
      }
      if (Mask.any()) {
        BaseMaskIdx = static_cast<uint32_t>(Ctx.Masks.size());
        Ctx.Masks.push_back(std::move(Mask));
      }
      PtrBaseQueryMaskCache.try_emplace(VBase, BaseMaskIdx);
    }

    uint32_t ResultIdx = BaseMaskIdx;
    if (DirectIdx != kUninitInvalidIdx &&
        (BaseMaskIdx == kUninitInvalidIdx || !Ctx.Masks[BaseMaskIdx].test(DirectIdx))) {
      llvm::BitVector Mask = (BaseMaskIdx == kUninitInvalidIdx)
                                 ? llvm::BitVector(U, false)
                                 : Ctx.Masks[BaseMaskIdx];
      Mask.set(DirectIdx);
      ResultIdx = static_cast<uint32_t>(Ctx.Masks.size());
      Ctx.Masks.push_back(std::move(Mask));
    }
    QueryMaskCache.try_emplace(V, ResultIdx);
    return ResultIdx;
  };

  Ctx.InstEffects.reserve(detail::estimateInstructionCount(*F));
  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      UninitInstEffects Eff;
      if (auto *Alloca = dyn_cast<AllocaInst>(&Inst)) {
        Eff.InstKind = UninitInstEffects::Kind::Alloca;
        Eff.SelfIdx = LookupIdx(Alloca);
      } else if (auto *Store = dyn_cast<StoreInst>(&Inst)) {
        auto *Ptr = Store->getPointerOperand();
        auto *Val = Store->getValueOperand();
        Eff.PtrIdx = LookupIdx(Ptr);
        if (isa<UndefValue>(Val)) {
          Eff.InstKind = UninitInstEffects::Kind::StoreUndef;
        } else {
          Eff.InstKind = UninitInstEffects::Kind::StoreVal;
          Eff.QueryMask0Idx = GetQueryMaskIdx(Val);
          Eff.ClearMaskIdx = GetClearMaskIdx(Ptr);
        }
      } else if (auto *Load = dyn_cast<LoadInst>(&Inst)) {
        Eff.InstKind = UninitInstEffects::Kind::Load;
        Eff.SelfIdx = LookupIdx(Load);
        Eff.QueryMask0Idx = GetQueryMaskIdx(Load->getPointerOperand());
      } else if (auto *Bitcast = dyn_cast<BitCastInst>(&Inst)) {
        Eff.InstKind = UninitInstEffects::Kind::BitCast;
        Eff.SelfIdx = LookupIdx(Bitcast);
        Eff.QueryMask0Idx = GetQueryMaskIdx(Bitcast->getOperand(0));
      } else if (auto *GEP = dyn_cast<GetElementPtrInst>(&Inst)) {
        Eff.InstKind = UninitInstEffects::Kind::GEP;
        Eff.SelfIdx = LookupIdx(GEP);
        Eff.QueryMask0Idx = GetQueryMaskIdx(GEP->getPointerOperand());
      } else if (auto *Phi = dyn_cast<PHINode>(&Inst)) {
        Eff.InstKind = UninitInstEffects::Kind::Phi;
        Eff.SelfIdx = LookupIdx(Phi);
        for (auto &IncomingUse : Phi->incoming_values()) {
          uint32_t Idx = LookupIdx(IncomingUse.get());
          if (Idx != kUninitInvalidIdx) {
            Eff.PhiIncomingIdxs.push_back(Idx);
          }
        }
      } else if (auto *Select = dyn_cast<SelectInst>(&Inst)) {
        Eff.InstKind = UninitInstEffects::Kind::Select;
        Eff.SelfIdx = LookupIdx(Select);
        Eff.QueryMask0Idx = GetQueryMaskIdx(Select->getTrueValue());
        Eff.QueryMask1Idx = GetQueryMaskIdx(Select->getFalseValue());
      } else if (auto *Call = dyn_cast<CallBase>(&Inst)) {
        auto *Callee = Call->getCalledFunction();
        if (Callee != nullptr &&
            Callee->getIntrinsicID() == Intrinsic::memset &&
            Call->arg_size() >= 2) {
          auto *Dest = Call->getArgOperand(0);
          auto *Val = Call->getArgOperand(1);
          Eff.PtrIdx = LookupIdx(Dest);
          if (isa<UndefValue>(Val)) {
            Eff.InstKind = UninitInstEffects::Kind::MemSetUndef;
          } else {
            Eff.InstKind = UninitInstEffects::Kind::MemSetVal;
            Eff.ClearMaskIdx = GetClearMaskIdx(Dest);
          }
        } else if (Callee != nullptr &&
                   (Callee->getIntrinsicID() == Intrinsic::memcpy ||
                    Callee->getIntrinsicID() == Intrinsic::memmove) &&
                   Call->arg_size() >= 2) {
          auto *Dest = Call->getArgOperand(0);
          auto *Src = Call->getArgOperand(1);
          Eff.InstKind = UninitInstEffects::Kind::MemCpyMove;
          Eff.PtrIdx = LookupIdx(Dest);
          Eff.QueryMask0Idx = GetQueryMaskIdx(Src);
          Eff.ClearMaskIdx = GetClearMaskIdx(Dest);
        }
      }
      if (Eff.InstKind != UninitInstEffects::Kind::None) {
        Ctx.InstEffects.try_emplace(&Inst, std::move(Eff));
      }
    }
  }
  return Ctx;
}

class FastUninitProblem final
    : public IntraMonoProblem<detail::IndexedBitSetAnalysisTypes> {
public:
  FastUninitProblem(Function *F, lotus::AliasAnalysisWrapper *AA,
                    UninitContext Ctx)
      : IntraMonoProblem<detail::IndexedBitSetAnalysisTypes>(
            {F}, AA,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(Ctx.Universe.size()), false)),
        Ctx(std::move(Ctx)) {}

  mono_container_t normalFlow(Instruction *Inst,
                              const mono_container_t &In) override {
    auto It = Ctx.InstEffects.find(Inst);
    if (It == Ctx.InstEffects.end()) {
      return In;
    }
    const auto &Eff = It->second;
    mono_container_t Out = In;

    auto TestMask = [&](uint32_t MaskIdx) -> bool {
      return MaskIdx != kUninitInvalidIdx && In.anyCommon(Ctx.Masks[MaskIdx]);
    };

    switch (Eff.InstKind) {
    case UninitInstEffects::Kind::Alloca:
      if (Eff.SelfIdx != kUninitInvalidIdx) {
        Out.set(Eff.SelfIdx);
      }
      break;
    case UninitInstEffects::Kind::StoreUndef:
    case UninitInstEffects::Kind::MemSetUndef:
      if (Eff.PtrIdx != kUninitInvalidIdx) {
        Out.set(Eff.PtrIdx);
      }
      break;
    case UninitInstEffects::Kind::StoreVal:
      if (TestMask(Eff.QueryMask0Idx)) {
        if (Eff.PtrIdx != kUninitInvalidIdx) {
          Out.set(Eff.PtrIdx);
        }
      } else if (Eff.ClearMaskIdx != kUninitInvalidIdx) {
        Out.reset(Ctx.Masks[Eff.ClearMaskIdx]);
      }
      break;
    case UninitInstEffects::Kind::MemSetVal:
      if (Eff.ClearMaskIdx != kUninitInvalidIdx) {
        Out.reset(Ctx.Masks[Eff.ClearMaskIdx]);
      }
      break;
    case UninitInstEffects::Kind::MemCpyMove:
      if (TestMask(Eff.QueryMask0Idx)) {
        if (Eff.PtrIdx != kUninitInvalidIdx) {
          Out.set(Eff.PtrIdx);
        }
      } else if (Eff.ClearMaskIdx != kUninitInvalidIdx) {
        Out.reset(Ctx.Masks[Eff.ClearMaskIdx]);
      }
      break;
    case UninitInstEffects::Kind::Load:
    case UninitInstEffects::Kind::BitCast:
    case UninitInstEffects::Kind::GEP:
      if (Eff.SelfIdx != kUninitInvalidIdx && TestMask(Eff.QueryMask0Idx)) {
        Out.set(Eff.SelfIdx);
      }
      break;
    case UninitInstEffects::Kind::Phi:
      if (Eff.SelfIdx != kUninitInvalidIdx) {
        for (uint32_t InIdx : Eff.PhiIncomingIdxs) {
          if (In.test(InIdx)) {
            Out.set(Eff.SelfIdx);
            break;
          }
        }
      }
      break;
    case UninitInstEffects::Kind::Select:
      if (Eff.SelfIdx != kUninitInvalidIdx &&
          (TestMask(Eff.QueryMask0Idx) || TestMask(Eff.QueryMask1Idx))) {
        Out.set(Eff.SelfIdx);
      }
      break;
    case UninitInstEffects::Kind::None:
      break;
    }
    return Out;
  }

  std::unordered_map<Instruction *, mono_container_t> initialSeeds() override {
    std::unordered_map<Instruction *, mono_container_t> Seeds;
    auto *F = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (F == nullptr || F->empty()) {
      return Seeds;
    }
    Seeds[&F->getEntryBlock().front()] = bottom();
    return Seeds;
  }

  const UninitContext &getContext() const { return Ctx; }

private:
  UninitContext Ctx;
};

} // namespace

std::unique_ptr<DataFlowResult>
runIntraMonoUninitializedVariables(Function *F, const DebugConfig &DebugCfg) {
  if (F == nullptr || F->isDeclaration()) {
    return nullptr;
  }

  if (!functionHasUninitSource(*F)) {
    auto Result = std::make_unique<DataFlowResult>();
    for (auto &BB : *F) {
      for (auto &Inst : BB) {
        auto *I = &Inst;
        Result->IN(I);
        Result->OUT(I);
        if (auto *Store = dyn_cast<StoreInst>(I)) {
          if (!isa<UndefValue>(Store->getValueOperand())) {
            Result->KILL(I).insert(Store->getPointerOperand());
          }
        }
      }
    }
    return Result;
  }

  auto AliasState = detail::getOrCreateSharedDyckAAState(F);
  auto *AA = AliasState ? AliasState->Wrapper.get() : nullptr;
  detail::AliasMemoizer FallbackMemo(AA);
  detail::AliasMemoizer &Memo = AliasState ? AliasState->Memo : FallbackMemo;
  auto Ctx = buildUninitContext(F, AA, Memo);
  FastUninitProblem Problem(F, AA, std::move(Ctx));
  IntraMonoSolver<detail::IndexedBitSetAnalysisTypes> Solver(Problem);
  Solver.setDebugConfig(DebugCfg);
  Solver.solve();

  const auto &SortedUniverse = Problem.getContext().Universe;
  auto Result = std::make_unique<DataFlowResult>();
  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      auto *I = &Inst;
      detail::bitVectorToValueSet(Solver.getInResultsAt(I), SortedUniverse,
                                  Result->IN(I));
      detail::bitVectorToValueSet(Solver.getOutResultsAt(I), SortedUniverse,
                                  Result->OUT(I));

      if (isa<AllocaInst>(I)) {
        Result->GEN(I).insert(I);
      }
      if (auto *Store = dyn_cast<StoreInst>(I)) {
        if (!isa<UndefValue>(Store->getValueOperand())) {
          Result->KILL(I).insert(Store->getPointerOperand());
        }
      }
    }
  }

  return Result;
}

} // namespace mono
