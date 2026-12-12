#include "Dataflow/Mono/Analyses/Intra/Reachability.h"

#include "llvm/ADT/DenseMap.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/IntraSolver.h"

#include <vector>

using namespace llvm;

namespace mono {

namespace {

class FastReachableProblem final
    : public IntraMonoProblem<detail::IndexedBitSetAnalysisTypes> {
public:
  FastReachableProblem(Function *F, std::vector<Value *> SortedUniverse,
                       llvm::DenseMap<Instruction *, uint32_t> GenIndex)
      : IntraMonoProblem<detail::IndexedBitSetAnalysisTypes>(
            {F}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(SortedUniverse.size()), false)),
        Universe(std::move(SortedUniverse)), GenIndex(std::move(GenIndex)) {}

  ::dataflow::controlflow::FlowDirection direction() const override {
    return ::dataflow::controlflow::FlowDirection::Backward;
  }

  mono_container_t normalFlow(Instruction *Inst,
                              const mono_container_t &In) override {
    mono_container_t Out = In;
    auto It = GenIndex.find(Inst);
    if (It != GenIndex.end()) {
      Out.set(It->second);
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
  const llvm::DenseMap<Instruction *, uint32_t> &getGenIndex() const {
    return GenIndex;
  }

private:
  std::vector<Value *> Universe;
  llvm::DenseMap<Instruction *, uint32_t> GenIndex;
};

template <typename FilterFn>
std::unique_ptr<DataFlowResult>
runReachabilityImpl(Function *f, const FilterFn &Filter,
                    const DebugConfig &DebugCfg) {
  if (f == nullptr || f->isDeclaration()) {
    return nullptr;
  }

  std::vector<Value *> Universe;
  Universe.reserve(detail::estimateInstructionCount(*f));
  for (auto &BB : *f) {
    for (auto &Inst : BB) {
      if (Filter(&Inst)) {
        Universe.push_back(&Inst);
      }
    }
  }
  detail::sortAndUniqueValues(Universe);

  llvm::DenseMap<Instruction *, uint32_t> GenIndex;
  GenIndex.reserve(Universe.size());
  for (uint32_t I = 0; I < static_cast<uint32_t>(Universe.size()); ++I) {
    GenIndex.try_emplace(static_cast<Instruction *>(Universe[I]), I);
  }

  FastReachableProblem Problem(f, std::move(Universe), std::move(GenIndex));
  IntraMonoSolver<detail::IndexedBitSetAnalysisTypes> Solver(Problem);
  Solver.setDebugConfig(DebugCfg);
  Solver.solve();

  const auto &SortedUniverse = Problem.getUniverse();
  const auto &GenMap = Problem.getGenIndex();
  auto Result = std::make_unique<DataFlowResult>();
  for (auto &BB : *f) {
    for (auto &Inst : BB) {
      auto *I = &Inst;
      detail::bitVectorToValueSet(Solver.getInResultsAt(I), SortedUniverse,
                                  Result->OUT(I));
      detail::bitVectorToValueSet(Solver.getOutResultsAt(I), SortedUniverse,
                                  Result->IN(I));
      if (GenMap.count(I) != 0) {
        Result->GEN(I).insert(I);
      }
    }
  }

  return Result;
}

} // namespace

std::unique_ptr<DataFlowResult>
runIntraMonoReachability(Function *f,
                         const std::function<bool(Instruction *i)> &filter,
                         const DebugConfig &DebugCfg) {
  return runReachabilityImpl(f, filter, DebugCfg);
}

std::unique_ptr<DataFlowResult>
runIntraMonoReachability(Function *f, const DebugConfig &DebugCfg) {
  return runReachabilityImpl(f, [](Instruction *) { return true; }, DebugCfg);
}

} // namespace mono
