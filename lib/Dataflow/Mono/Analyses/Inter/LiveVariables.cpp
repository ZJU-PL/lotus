#include "Dataflow/Mono/Analyses/Inter/LiveVariables.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Argument.h"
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

constexpr uint32_t kLiveInvalidIdx = std::numeric_limits<uint32_t>::max();

struct InterLiveEffects {
  uint32_t KillIdx = kLiveInvalidIdx;
  llvm::SmallVector<uint32_t, 4> GenIdxs;
};

class FastInterLiveVariablesProblem final
    : public detail::IndexedBitSetProblemBase<
          InterMonoProblem<detail::IndexedBitSetAnalysisTypes>> {
public:
  FastInterLiveVariablesProblem(
      llvm::Function *Entry, std::vector<llvm::Value *> SortedUniverse,
      llvm::DenseMap<const llvm::Value *, uint32_t> ValToIdx,
      llvm::DenseMap<llvm::Instruction *, InterLiveEffects> Effects)
      : detail::IndexedBitSetProblemBase<
            InterMonoProblem<detail::IndexedBitSetAnalysisTypes>>(
            {Entry}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(SortedUniverse.size()), false)),
        Universe(std::move(SortedUniverse)), ValToIdx(std::move(ValToIdx)),
        Effects(std::move(Effects)) {}

  dataflow::controlflow::FlowDirection direction() const override {
    return dataflow::controlflow::FlowDirection::Backward;
  }

  void applyNormalFlow(llvm::Instruction *Inst, mono_container_t &Out) const {
    if (Inst == nullptr) {
      return;
    }
    auto It = Effects.find(Inst);
    if (It == Effects.end()) {
      return;
    }
    if (It->second.KillIdx != kLiveInvalidIdx) {
      Out.reset(It->second.KillIdx);
    }
    for (uint32_t Idx : It->second.GenIdxs) {
      Out.set(Idx);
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
    mapActualsAndFormals(llvm::dyn_cast_or_null<llvm::CallBase>(CallSite),
                         Callee, In, Out);
    return Out;
  }

  mono_container_t returnFlow(llvm::Instruction *CallSite,
                              llvm::Function *Callee, llvm::Instruction *,
                              llvm::Instruction *,
                              const mono_container_t &In) override {
    auto Out = In;
    mapActualsAndFormals(llvm::dyn_cast_or_null<llvm::CallBase>(CallSite),
                         Callee, In, Out);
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
    if (Entry == nullptr) {
      return Seeds;
    }
    const auto Empty = bottom();
    for (auto &BB : *Entry) {
      if (auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator())) {
        Seeds[Ret] = Empty;
      }
    }
    return Seeds;
  }

  const std::vector<llvm::Value *> &getUniverse() const { return Universe; }

private:
  using ArgPairList = llvm::SmallVector<std::pair<uint32_t, uint32_t>, 4>;

  const ArgPairList &getArgPairs(const llvm::CallBase *Call,
                                 llvm::Function *Callee) {
    auto Key = std::make_pair(Call, Callee);
    auto It = ArgPairCache.find(Key);
    if (It != ArgPairCache.end()) {
      return It->second;
    }
    auto &Pairs = ArgPairCache[Key];
    unsigned Index = 0;
    for (auto &Formal : Callee->args()) {
      if (Index >= Call->arg_size()) {
        break;
      }
      auto *Actual = Call->getArgOperand(Index++);
      auto FIt = ValToIdx.find(&Formal);
      auto AIt = ValToIdx.find(Actual);
      uint32_t FIdx = FIt == ValToIdx.end() ? kLiveInvalidIdx : FIt->second;
      uint32_t AIdx = AIt == ValToIdx.end() ? kLiveInvalidIdx : AIt->second;
      if (FIdx != kLiveInvalidIdx && AIdx != kLiveInvalidIdx) {
        Pairs.emplace_back(AIdx, FIdx);
      }
    }
    return Pairs;
  }

  void mapActualsAndFormals(const llvm::CallBase *Call, llvm::Function *Callee,
                            const mono_container_t &In, mono_container_t &Out) {
    if (Call == nullptr || Callee == nullptr) {
      return;
    }
    for (const auto &Pair : getArgPairs(Call, Callee)) {
      if (In.test(Pair.second)) {
        Out.set(Pair.first);
      }
      if (In.test(Pair.first)) {
        Out.set(Pair.second);
      }
    }
  }

  std::vector<llvm::Value *> Universe;
  llvm::DenseMap<const llvm::Value *, uint32_t> ValToIdx;
  llvm::DenseMap<llvm::Instruction *, InterLiveEffects> Effects;
  llvm::DenseMap<std::pair<const llvm::CallBase *, const llvm::Function *>,
                 ArgPairList>
      ArgPairCache;
};

} // namespace

std::unique_ptr<InterMonoLiveVariablesResult>
runInterMonoLiveVariables(llvm::Function *Entry) {
  if (Entry == nullptr || Entry->isDeclaration()) {
    return nullptr;
  }

  std::vector<llvm::Value *> Universe;
  if (auto *M = Entry->getParent()) {
    for (auto &F : *M) {
      if (F.isDeclaration()) {
        continue;
      }
      for (auto &Arg : F.args()) {
        Universe.push_back(&Arg);
      }
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (!I.getType()->isVoidTy()) {
            Universe.push_back(&I);
          }
          for (auto &Op : I.operands()) {
            if (llvm::isa<llvm::Instruction>(Op) ||
                llvm::isa<llvm::Argument>(Op)) {
              Universe.push_back(Op.get());
            }
          }
          if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            for (auto &CallArg : Call->args()) {
              if (CallArg.get() != nullptr) {
                Universe.push_back(CallArg.get());
              }
            }
          }
        }
      }
    }
  }
  detail::sortAndUniqueValues(Universe);
  auto ValToIdx = detail::buildValueIndexMap(Universe);

  llvm::DenseMap<llvm::Instruction *, InterLiveEffects> Effects;
  if (auto *M = Entry->getParent()) {
    for (auto &F : *M) {
      if (F.isDeclaration()) {
        continue;
      }
      for (auto &BB : F) {
        for (auto &I : BB) {
          InterLiveEffects Eff;
          if (!I.getType()->isVoidTy()) {
            auto KIt = ValToIdx.find(&I);
            if (KIt != ValToIdx.end()) {
              Eff.KillIdx = KIt->second;
            }
          }
          for (auto &Op : I.operands()) {
            if (llvm::isa<llvm::Instruction>(Op) ||
                llvm::isa<llvm::Argument>(Op)) {
              auto GIt = ValToIdx.find(Op.get());
              if (GIt != ValToIdx.end()) {
                Eff.GenIdxs.push_back(GIt->second);
              }
            }
          }
          Effects.try_emplace(&I, std::move(Eff));
        }
      }
    }
  }

  FastInterLiveVariablesProblem Problem(
      Entry, std::move(Universe), std::move(ValToIdx), std::move(Effects));
  InterMonoSolver<detail::IndexedBitSetAnalysisTypes,
                  kDefaultLiveVariablesCallStringLength>
      Solver(Problem);
  Solver.solve();
  const auto &SortedUniverse = Problem.getUniverse();
  return detail::materializeInterResult<InterMonoLiveVariablesResult>(
      Solver.getResults(),
      [&SortedUniverse](const llvm::BitVector &BV,
                        LiveVariablesDomain::value_type &Dest) {
        detail::bitVectorToStdSetHint(BV, SortedUniverse, Dest.getSet());
      });
}

} // namespace mono
