#include "Dataflow/APA/Analyses/Inter/KnownBits.h"

#include "Dataflow/APA/Domains/KnownBitsTransfer.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include <memory>
#include <vector>

namespace elimination {
namespace {

struct InterKnownBitsAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = KnownBitsState;
  using transfer_t = KnownBitsEdgeTransfer;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = KnownBitsDomain;
};

class InterKnownBitsProblem final
    : public LLVMInterEliminationProblem<InterKnownBitsAnalysisTypes> {
public:
  InterKnownBitsProblem(llvm::Function *Entry, const AliasOracle &Alias,
                        const dataflow::controlflow::InterCFG *ICF)
      : LLVMInterEliminationProblem<InterKnownBitsAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF) {
    Program.compileModule(Entry != nullptr ? Entry->getParent() : nullptr,
                          this->getAbstractDomain().universe(), Alias);
  }

  transfer_t edgeTransfer(n_t Src, n_t Dst) const override {
    return {Src, Dst};
  }

  n_t transferNode(const transfer_t &Transfer) const override {
    return Transfer.Src;
  }

  n_t transferSuccessor(const transfer_t &Transfer) const override {
    return Transfer.Dst;
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    return Program.applyNormalInst(Inst, In, /*InterproceduralCalls=*/true);
  }

  fact_t applyTransfer(const transfer_t &T, const fact_t &In) const override {
    return Program.applyEdge(T, In, /*InterproceduralCalls=*/true);
  }

  fact_t callFlow(n_t CallSite, f_t Callee, const fact_t &In) override {
    return Program.applyCallFlow(CallSite, Callee, In);
  }

  fact_t returnFlow(n_t CallSite, f_t Callee, n_t ExitStmt, n_t,
                    const fact_t &In) override {
    return Program.applyReturnFlow(CallSite, Callee, ExitStmt, In);
  }

  fact_t returnFlowWithCallerFact(n_t CallSite, f_t Callee, n_t ExitStmt,
                                  n_t RetSite, const fact_t &CalleeExit,
                                  const fact_t &CallerFact) override {
    if (!CallerFact.isReachable())
      return this->bottom();
    return returnFlow(CallSite, Callee, ExitStmt, RetSite, CalleeExit);
  }

  fact_t callToRetFlow(n_t CallSite, n_t, const std::vector<f_t> &Callees,
                       const fact_t &In) override {
    return Program.applyCallToRetFlow(CallSite, Callees, In);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry != nullptr && !Entry->empty())
      Seeds[&Entry->getEntryBlock().front()] = Program.makeEntryState(Entry);
    return Seeds;
  }

private:
  KnownBitsCompiledProgram Program;
};

} // namespace

InterKnownBitsResult
runInterElimKnownBits(llvm::Function *Entry,
                      const dataflow::controlflow::InterCFG *ICF,
                      EliminationOptions Options) {
  return runInterElimKnownBits(
      Entry,
      AliasOracle::defaultDyckAA(Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, Options);
}

InterKnownBitsResult
runInterElimKnownBits(llvm::Function *Entry, llvm::AAResults *AA,
                      const dataflow::controlflow::InterCFG *ICF,
                      EliminationOptions Options) {
  return runInterElimKnownBits(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, Options);
}

InterKnownBitsResult
runInterElimKnownBits(llvm::Function *Entry, const AliasOracle &Alias,
                      const dataflow::controlflow::InterCFG *ICF,
                      EliminationOptions Options) {
  InterKnownBitsResult Out;
  if (Entry == nullptr || Entry->isDeclaration())
    return Out;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }
  InterKnownBitsProblem Problem(Entry, Alias, ICF);
  InterEliminationSolver<InterKnownBitsAnalysisTypes,
                         kDefaultInterElimKnownBitsCallStringLength>
      Solver(Problem, Options);
  const auto Status = Solver.solve();
  if (const auto *Result = Solver.getResults())
    Out = *Result;
  Out.setSolveStatus(Status);
  return Out;
}

InterKnownBitsResult
runInterSummaryElimKnownBits(llvm::Function *Entry,
                             const dataflow::controlflow::InterCFG *ICF,
                             PathSummaryEquationOptions Options) {
  return runInterSummaryElimKnownBits(
      Entry,
      AliasOracle::defaultDyckAA(Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, Options);
}

InterKnownBitsResult
runInterSummaryElimKnownBits(llvm::Function *Entry, llvm::AAResults *AA,
                             const dataflow::controlflow::InterCFG *ICF,
                             PathSummaryEquationOptions Options) {
  return runInterSummaryElimKnownBits(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, Options);
}

InterKnownBitsResult
runInterSummaryElimKnownBits(llvm::Function *Entry, const AliasOracle &Alias,
                             const dataflow::controlflow::InterCFG *ICF,
                             PathSummaryEquationOptions Options) {
  InterKnownBitsResult Out;
  if (Entry == nullptr || Entry->isDeclaration())
    return Out;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }
  InterKnownBitsProblem Problem(Entry, Alias, ICF);
  ForwardInterSummarySolver<InterKnownBitsAnalysisTypes,
                            kDefaultInterElimKnownBitsCallStringLength>
      Solver(Problem, Options);
  const auto Status = Solver.solve();
  if (const auto *Result = Solver.getResults())
    Out = *Result;
  Out.setSolveStatus(Status);
  Out.setSummarySolveDiagnostics(Solver.resultDiagnostics());
  return Out;
}

} // namespace elimination
