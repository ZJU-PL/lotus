/*
 *
 * Author: rainoftime
 */
#include "Dataflow/Mono/Analyses/Intra/LiveVariables.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/IntraSolver.h"

#include <limits>
#include <vector>

using namespace llvm;

namespace mono {

namespace {

struct LiveInstEffects {
  uint32_t KillIdx = std::numeric_limits<uint32_t>::max();
  llvm::SmallVector<uint32_t, 4> GenIdxs;
};

class FastLiveVariablesProblem final
    : public IntraMonoProblem<detail::IndexedBitSetAnalysisTypes> {
public:
  FastLiveVariablesProblem(Function *F, std::vector<Value *> SortedUniverse,
                           llvm::DenseMap<Instruction *, LiveInstEffects> Effects)
      : IntraMonoProblem<detail::IndexedBitSetAnalysisTypes>(
            {F}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(SortedUniverse.size()), false)),
        Universe(std::move(SortedUniverse)), Effects(std::move(Effects)) {}

  ::dataflow::controlflow::FlowDirection direction() const override {
    return ::dataflow::controlflow::FlowDirection::Backward;
  }

  mono_container_t normalFlow(Instruction *Inst,
                              const mono_container_t &In) override {
    mono_container_t Out = In;
    auto It = Effects.find(Inst);
    if (It == Effects.end()) {
      return Out;
    }
    const auto &Eff = It->second;
    if (Eff.KillIdx != std::numeric_limits<uint32_t>::max()) {
      Out.reset(Eff.KillIdx);
    }
    for (uint32_t Idx : Eff.GenIdxs) {
      Out.set(Idx);
    }
    return Out;
  }

  std::unordered_map<Instruction *, mono_container_t> initialSeeds() override {
    std::unordered_map<Instruction *, mono_container_t> Seeds;
    auto *F = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (F == nullptr) {
      return Seeds;
    }
    const auto Bottom = bottom();
    for (auto &BB : *F) {
      if (auto *Ret = dyn_cast<ReturnInst>(BB.getTerminator())) {
        Seeds[Ret] = Bottom;
      }
    }
    return Seeds;
  }

  const std::vector<Value *> &getUniverse() const { return Universe; }
  const llvm::DenseMap<Instruction *, LiveInstEffects> &getEffects() const {
    return Effects;
  }

private:
  std::vector<Value *> Universe;
  llvm::DenseMap<Instruction *, LiveInstEffects> Effects;
};

} // namespace

// SSA register liveness analysis
std::unique_ptr<DataFlowResult>
runIntraMonoLiveVariables(Function *f, const DebugConfig &DebugCfg) {
  if (f == nullptr || f->isDeclaration()) {
    return nullptr;
  }

  std::vector<Value *> Universe;
  Universe.reserve(f->arg_size() + f->getInstructionCount());
  for (auto &Arg : f->args()) {
    Universe.push_back(&Arg);
  }
  for (auto &BB : *f) {
    for (auto &Inst : BB) {
      if (!Inst.getType()->isVoidTy()) {
        Universe.push_back(&Inst);
      }
      for (auto &Op : Inst.operands()) {
        if (isa<Instruction>(Op) || isa<Argument>(Op)) {
          Universe.push_back(Op.get());
        }
      }
    }
  }
  detail::sortAndUniqueValues(Universe);
  const auto ValueToIdx = detail::buildValueIndexMap(Universe);

  llvm::DenseMap<Instruction *, LiveInstEffects> Effects;
  Effects.reserve(f->getInstructionCount());
  for (auto &BB : *f) {
    for (auto &Inst : BB) {
      LiveInstEffects Eff;
      if (!Inst.getType()->isVoidTy()) {
        auto KIt = ValueToIdx.find(&Inst);
        if (KIt != ValueToIdx.end()) {
          Eff.KillIdx = KIt->second;
        }
      }
      for (auto &Op : Inst.operands()) {
        if (isa<Instruction>(Op) || isa<Argument>(Op)) {
          auto GIt = ValueToIdx.find(Op.get());
          if (GIt != ValueToIdx.end()) {
            Eff.GenIdxs.push_back(GIt->second);
          }
        }
      }
      Effects.try_emplace(&Inst, std::move(Eff));
    }
  }

  FastLiveVariablesProblem Problem(f, std::move(Universe), std::move(Effects));
  IntraMonoSolver<detail::IndexedBitSetAnalysisTypes> Solver(Problem);
  Solver.setDebugConfig(DebugCfg);
  Solver.solve();

  const auto &SortedUniverse = Problem.getUniverse();
  const auto &EffectsMap = Problem.getEffects();
  auto Result = std::make_unique<DataFlowResult>();
  for (auto &BB : *f) {
    for (auto &Inst : BB) {
      auto *I = &Inst;
      detail::bitVectorToValueSet(Solver.getInResultsAt(I), SortedUniverse,
                                  Result->OUT(I));
      detail::bitVectorToValueSet(Solver.getOutResultsAt(I), SortedUniverse,
                                  Result->IN(I));
      const auto &Eff = EffectsMap.find(I)->second;
      if (!Eff.GenIdxs.empty()) {
        auto &GenSet = Result->GEN(I);
        for (uint32_t Idx : Eff.GenIdxs) {
          GenSet.insert(SortedUniverse[Idx]);
        }
      }
      if (Eff.KillIdx != std::numeric_limits<uint32_t>::max()) {
        Result->KILL(I).insert(SortedUniverse[Eff.KillIdx]);
      }
    }
  }

  return Result;
}

} // namespace mono
