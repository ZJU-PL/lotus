#include "Dataflow/APA/Analyses/Intra/KnownBits.h"

#include "Dataflow/APA/Domains/KnownBitsTransfer.h"

namespace elimination {
namespace {

class ElimKnownBitsProblem final
    : public LLVMIntraEliminationProblem<KnownBitsState, KnownBitsDomain,
                                         KnownBitsEdgeTransfer> {
public:
  explicit ElimKnownBitsProblem(llvm::Function *F, const AliasOracle &Alias)
      : LLVMIntraEliminationProblem<KnownBitsState, KnownBitsDomain,
                                    KnownBitsEdgeTransfer>(F),
        F(F) {
    Program.compileFunction(F, this->getAbstractDomain().universe(), Alias);
  }

  KnownBitsState applyTransfer(const KnownBitsEdgeTransfer &T,
                               const KnownBitsState &In) const override {
    return Program.applyEdge(T, In, /*InterproceduralCalls=*/false);
  }

  KnownBitsState initialFact() const override {
    return Program.makeEntryState(F);
  }

private:
  llvm::Function *F = nullptr;
  KnownBitsCompiledProgram Program;
};

} // namespace

KnownBitsResult runIntraElimKnownBits(llvm::Function *F,
                                        EliminationOptions Opts) {
  return runIntraElimKnownBits(
      F, AliasOracle::defaultDyckAA(F != nullptr ? F->getParent() : nullptr),
      Opts);
}

KnownBitsResult runIntraElimKnownBits(llvm::Function *F, llvm::AAResults *AA,
                                        EliminationOptions Opts) {
  return runIntraElimKnownBits(
      F, AliasOracle::resolve(AA, F != nullptr ? F->getParent() : nullptr),
      Opts);
}

KnownBitsResult runIntraElimKnownBits(llvm::Function *F,
                                        const AliasOracle &Alias,
                                        EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return KnownBitsResult{};
  }

  ElimKnownBitsProblem Problem(F, Alias);
  IntraEliminationSolver<
      LLVMAnalysisTypes<KnownBitsState, KnownBitsDomain, KnownBitsEdgeTransfer>>
      Solver(Problem, Opts);
  const auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination
