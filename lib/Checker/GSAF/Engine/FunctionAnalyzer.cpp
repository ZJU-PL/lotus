#include "Checker/GSAF/Engine/FunctionAnalyzer.h"

namespace lotus::gsaf {

FunctionAnalyzer::FunctionAnalyzer(GSAFChecker *P, llvm::Function *F)
    : GSAFFunctionWorker(P, F), Ctx(P, F), Inliner(Ctx), Engine(Ctx, Inliner) {
  Inliner.initSummary();
}

void FunctionAnalyzer::run() { Engine.run(); }

} // namespace lotus::gsaf
