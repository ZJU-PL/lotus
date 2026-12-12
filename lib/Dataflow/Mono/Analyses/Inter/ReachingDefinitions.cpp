#include "Dataflow/Mono/Analyses/Inter/ReachingDefinitions.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Module.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/InterSolver.h"

#include <algorithm>
#include <functional>
#include <vector>

namespace mono {
namespace {

class FastInterReachingDefinitionsProblem final
    : public detail::IndexedBitSetProblemBase<
          InterMonoProblem<detail::IndexedBitSetAnalysisTypes>> {
public:
  FastInterReachingDefinitionsProblem(
      llvm::Function *Entry, std::vector<llvm::Instruction *> SortedUniverse,
      llvm::DenseMap<llvm::Instruction *, uint32_t> DefToIdx)
      : detail::IndexedBitSetProblemBase<
            InterMonoProblem<detail::IndexedBitSetAnalysisTypes>>(
            {Entry}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(SortedUniverse.size()), false)),
        Universe(std::move(SortedUniverse)), DefToIdx(std::move(DefToIdx)) {}

  void applyNormalFlow(llvm::Instruction *Inst, mono_container_t &Out) const {
    if (Inst != nullptr) {
      auto It = DefToIdx.find(Inst);
      if (It != DefToIdx.end()) {
        Out.set(It->second);
      }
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

  mono_container_t callFlow(llvm::Instruction *, llvm::Function *,
                            const mono_container_t &In) override {
    return In;
  }

  mono_container_t returnFlow(llvm::Instruction *, llvm::Function *,
                              llvm::Instruction *, llvm::Instruction *,
                              const mono_container_t &In) override {
    return In;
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

  const std::vector<llvm::Instruction *> &getUniverse() const {
    return Universe;
  }

private:
  std::vector<llvm::Instruction *> Universe;
  llvm::DenseMap<llvm::Instruction *, uint32_t> DefToIdx;
};

} // namespace

std::unique_ptr<InterMonoReachingDefinitionsResult>
runInterMonoReachingDefinitions(llvm::Function *Entry) {
  if (Entry == nullptr || Entry->isDeclaration()) {
    return nullptr;
  }

  std::vector<llvm::Instruction *> Universe;
  if (auto *M = Entry->getParent()) {
    for (auto &F : *M) {
      if (F.isDeclaration()) {
        continue;
      }
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (!I.getType()->isVoidTy()) {
            Universe.push_back(&I);
          }
        }
      }
    }
  }
  std::sort(Universe.begin(), Universe.end(),
            std::less<llvm::Instruction *>{});
  Universe.erase(std::unique(Universe.begin(), Universe.end()), Universe.end());

  llvm::DenseMap<llvm::Instruction *, uint32_t> DefToIdx;
  DefToIdx.reserve(Universe.size());
  for (uint32_t I = 0; I < static_cast<uint32_t>(Universe.size()); ++I) {
    DefToIdx.try_emplace(Universe[I], I);
  }

  FastInterReachingDefinitionsProblem Problem(Entry, std::move(Universe),
                                              std::move(DefToIdx));
  InterMonoSolver<detail::IndexedBitSetAnalysisTypes,
                  kDefaultReachingDefinitionsCallStringLength>
      Solver(Problem);
  Solver.solve();
  const auto &SortedUniverse = Problem.getUniverse();
  return detail::materializeInterResult<InterMonoReachingDefinitionsResult>(
      Solver.getResults(),
      [&SortedUniverse](const llvm::BitVector &BV,
                        ReachingDefinitionsDomain::value_type &Dest) {
        detail::bitVectorToStdSetHint(BV, SortedUniverse, Dest.getSet());
      });
}

} // namespace mono
