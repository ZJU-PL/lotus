/*
 * Reaching Definitions Analysis (Forward)
 *
 * Analysis writers just use std::set - framework handles container optimization
 *
 * Author: rainoftime
 */
#include "Dataflow/Mono/Analyses/Intra/ReachingDefinitions.h"

#include "llvm/ADT/DenseMap.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/IntraSolver.h"

#include <vector>

using namespace llvm;

namespace mono {

namespace {

class FastReachingDefsProblem final
    : public IntraMonoProblem<detail::IndexedBitSetAnalysisTypes> {
public:
  FastReachingDefsProblem(Function *F, std::vector<Value *> SortedUniverse,
                          llvm::DenseMap<Instruction *, uint32_t> DefIndex)
      : IntraMonoProblem<detail::IndexedBitSetAnalysisTypes>(
            {F}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(SortedUniverse.size()), false)),
        Universe(std::move(SortedUniverse)), DefIndex(std::move(DefIndex)) {}

  ::dataflow::controlflow::FlowDirection direction() const override {
    return ::dataflow::controlflow::FlowDirection::Forward;
  }

  mono_container_t normalFlow(Instruction *Inst,
                              const mono_container_t &In) override {
    mono_container_t Out = In;
    auto It = DefIndex.find(Inst);
    if (It != DefIndex.end()) {
      Out.set(It->second);
    }
    return Out;
  }

  std::unordered_map<Instruction *, mono_container_t> initialSeeds() override {
    std::unordered_map<Instruction *, mono_container_t> Seeds;
    auto *F = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (F == nullptr || F->empty()) {
      return Seeds;
    }
    Seeds[&*F->getEntryBlock().begin()] = bottom();
    return Seeds;
  }

  const std::vector<Value *> &getUniverse() const { return Universe; }
  const llvm::DenseMap<Instruction *, uint32_t> &getDefIndex() const {
    return DefIndex;
  }

private:
  std::vector<Value *> Universe;
  llvm::DenseMap<Instruction *, uint32_t> DefIndex;
};

} // namespace

// ============================================================================
// Public API
// ============================================================================

std::unique_ptr<DataFlowResult> runIntraMonoReachingDefinitions(Function *F) {
  if (F == nullptr || F->isDeclaration()) {
    return nullptr;
  }

  std::vector<Value *> Universe;
  Universe.reserve(F->getInstructionCount());
  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      if (!Inst.getType()->isVoidTy()) {
        Universe.push_back(&Inst);
      }
    }
  }
  detail::sortAndUniqueValues(Universe);

  llvm::DenseMap<Instruction *, uint32_t> DefIndex;
  DefIndex.reserve(Universe.size());
  for (uint32_t I = 0; I < static_cast<uint32_t>(Universe.size()); ++I) {
    DefIndex.try_emplace(static_cast<Instruction *>(Universe[I]), I);
  }

  FastReachingDefsProblem Problem(F, std::move(Universe), std::move(DefIndex));
  IntraMonoSolver<detail::IndexedBitSetAnalysisTypes> Solver(Problem);
  Solver.solve();

  const auto &SortedUniverse = Problem.getUniverse();
  const auto &DefMap = Problem.getDefIndex();
  auto Result = std::make_unique<DataFlowResult>();
  for (auto &BB : *F) {
    for (auto &Inst : BB) {
      auto *I = &Inst;
      detail::bitVectorToValueSet(Solver.getInResultsAt(I), SortedUniverse,
                                  Result->IN(I));
      detail::bitVectorToValueSet(Solver.getOutResultsAt(I), SortedUniverse,
                                  Result->OUT(I));
      if (DefMap.count(I) != 0) {
        Result->GEN(I).insert(I);
      }
    }
  }

  return Result;
}

std::unique_ptr<DataFlowResult>
runIntraMonoReachingDefinitionsBitVector(Function *F) {
  return runIntraMonoReachingDefinitions(F);
}

} // namespace mono
