#include "Dataflow/Mono/Analyses/Inter/Reachability.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/InterSolver.h"

#include <vector>

namespace mono {
namespace {

class FastInterReachabilityProblem final
    : public detail::IndexedBitSetProblemBase<
          InterMonoProblem<detail::IndexedBitSetAnalysisTypes>> {
public:
  FastInterReachabilityProblem(llvm::Function *Entry,
                               std::vector<llvm::Value *> SortedUniverse,
                               llvm::DenseMap<llvm::Instruction *, uint32_t> InstIdx)
      : detail::IndexedBitSetProblemBase<
            InterMonoProblem<detail::IndexedBitSetAnalysisTypes>>(
            {Entry}, nullptr,
            detail::IndexedBitSetDomain(
                static_cast<unsigned>(SortedUniverse.size()), false)),
        Universe(std::move(SortedUniverse)), InstToIdx(std::move(InstIdx)) {}

  dataflow::controlflow::FlowDirection direction() const override {
    return dataflow::controlflow::FlowDirection::Backward;
  }

  void applyNormalFlow(llvm::Instruction *Inst, mono_container_t &Out) const {
    if (Inst != nullptr) {
      auto It = InstToIdx.find(Inst);
      if (It != InstToIdx.end()) {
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
  std::vector<llvm::Value *> Universe;
  llvm::DenseMap<llvm::Instruction *, uint32_t> InstToIdx;
};

} // namespace

std::unique_ptr<InterMonoReachabilityResult>
runInterMonoReachability(llvm::Function *Entry) {
  if (Entry == nullptr || Entry->isDeclaration()) {
    return nullptr;
  }
  std::vector<llvm::Value *> Universe;
  if (auto *M = Entry->getParent()) {
    for (auto &F : *M) {
      if (F.isDeclaration()) {
        continue;
      }
      for (auto &BB : F) {
        for (auto &I : BB) {
          Universe.push_back(&I);
        }
      }
    }
  }
  detail::sortAndUniqueValues(Universe);
  llvm::DenseMap<llvm::Instruction *, uint32_t> InstToIdx;
  InstToIdx.reserve(Universe.size());
  for (uint32_t I = 0; I < static_cast<uint32_t>(Universe.size()); ++I) {
    InstToIdx.try_emplace(static_cast<llvm::Instruction *>(Universe[I]), I);
  }

  FastInterReachabilityProblem Problem(Entry, std::move(Universe),
                                       std::move(InstToIdx));
  InterMonoSolver<detail::IndexedBitSetAnalysisTypes,
                  kDefaultReachabilityCallStringLength>
      Solver(Problem);
  Solver.solve();
  const auto &SortedUniverse = Problem.getUniverse();
  return detail::materializeInterResult<InterMonoReachabilityResult>(
      Solver.getResults(),
      [&SortedUniverse](const llvm::BitVector &BV,
                        ReachabilityDomain::value_type &Dest) {
        detail::bitVectorToStdSetHint(BV, SortedUniverse, Dest.getSet());
      });
}

} // namespace mono
