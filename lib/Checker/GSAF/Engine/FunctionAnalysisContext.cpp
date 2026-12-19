#include "Checker/GSAF/Engine/FunctionAnalysisContext.h"

#include <algorithm>
#include <stdexcept>

#include <llvm/Support/ErrorHandling.h>

namespace lotus::gsaf {
using namespace llvm;

FunctionAnalysisContext::FunctionAnalysisContext(GSAFChecker *P, Function *Func)
    : Parent(P), F(Func), BugTraces(P->FuncTraceMap[Func]),
      Smry(P->FuncSmryMap[Func]), DT(&P->getDomTree(Func)),
      PDT(&P->getPostDomTree(Func)), Graph(P->getGraph(Func)) {
  TimeChecker = new Timer(
      GSAFOptions::Timeout,
      [Func]() {
        throw std::runtime_error("[TIMEOUT] " + Func->getName().str());
      },
      6);

  SMTTimeChecker = new Timer(
      GSAFOptions::Timeout,
      [Func]() {
        throw std::runtime_error("[SMT TIMEOUT] " + Func->getName().str());
      },
      1);
  SMTTimeChecker->suspend();

  Vuln = Parent->Vuln->getVulnerability(1);
}

FunctionAnalysisContext::~FunctionAnalysisContext() {
  delete Solver;
  Solver = nullptr;
  CtrlConds.reset();
  delete TimeChecker;
  TimeChecker = nullptr;
  delete SMTTimeChecker;
  SMTTimeChecker = nullptr;
  Fctry = nullptr;
  if (OwnedFactory.Factory)
    Parent->releaseSMTFactory(std::move(OwnedFactory));
}

void FunctionAnalysisContext::ensureSolver() {
  if (Solver)
    return;
  OwnedFactory = Parent->acquireSMTFactory();
  Fctry = OwnedFactory.Factory.get();
  if (GSAFOptions::SolverVersion == 1) {
    auto *configured =
        new GSAFSolver(*Fctry, Parent->getModule()->getDataLayout());
    configured->setModels(Parent->Models, GSAFOptions::EnableHeapAllocFailure,
                          GSAFOptions::EnableFileAllocFailure);
    Solver = configured;
  } else if (GSAFOptions::SolverVersion == 2) {
    auto *configured =
        new DTGSAFSolver(*Fctry, Parent->getModule()->getDataLayout(), DT);
    configured->setModels(Parent->Models, GSAFOptions::EnableHeapAllocFailure,
                          GSAFOptions::EnableFileAllocFailure);
    Solver = configured;
  } else {
    llvm_unreachable(
        "Unsupported symbolic expression solver (can be 1 and 2).");
  }
  if (SMTSolver::GlobalTimeout <= 0 && GSAFOptions::Timeout > 0) {
    Solver->setTimeout(GSAFOptions::Timeout * 1000U);
  }
}

void FunctionAnalysisContext::pushState() {
  NonSymDepsCache.push();
  SymbDepsCache.push();
  CallSiteOutputCache.push();
  UsedRenamingCallSites.push();
  UnsatBlocks.push();
}

void FunctionAnalysisContext::resetState() {
  NonSymDepsCache.reset();
  SymbDepsCache.reset();
  CallSiteOutputCache.reset();
  UsedRenamingCallSites.reset();
  UnsatBlocks.reset();
}

void FunctionAnalysisContext::popState() {
  NonSymDepsCache.pop();
  SymbDepsCache.pop();
  CallSiteOutputCache.pop();
  UsedRenamingCallSites.pop();
  UnsatBlocks.pop();
}

std::vector<Z3_ast> canonicalExprAsts(const SMTExprVec &Vec) {
  std::vector<Z3_ast> Asts;
  Asts.reserve(Vec.size());
  for (unsigned I = 0; I < Vec.size(); ++I) {
    SMTExpr E = Vec[I];
    if (E.isApp() && E.isTrue())
      continue;
    Asts.push_back(static_cast<Z3_ast>(E.getZ3Expr()));
  }
  std::sort(Asts.begin(), Asts.end());
  Asts.erase(std::unique(Asts.begin(), Asts.end()), Asts.end());
  return Asts;
}

} // namespace lotus::gsaf
