#pragma once

#include "Checker/GSAF/Engine/Checker.h"
#include "Checker/GSAF/Engine/FunctionAnalysisContext.h"
#include "Checker/GSAF/Engine/SummaryInliner.h"
#include "Checker/GSAF/Engine/Traversal.h"

namespace lotus::gsaf {

/// Per-function analysis worker composing shared FunctionAnalysisContext,
/// interprocedural SummaryInliner, and Traversal scheduler.
/// Member order guarantees Traversal and SummaryInliner tear down Z3 objects
/// before FunctionAnalysisContext releases the pooled SMTFactory.
class FunctionAnalyzer : public GSAFFunctionWorker {
private:
  FunctionAnalysisContext Ctx;
  SummaryInliner Inliner;
  Traversal Engine;

public:
  FunctionAnalyzer(GSAFChecker *P, llvm::Function *F);
  ~FunctionAnalyzer() override = default;

  void run() override;

  FunctionAnalysisContext &context() { return Ctx; }
  const FunctionAnalysisContext &context() const { return Ctx; }
  SummaryInliner &summaryInliner() { return Inliner; }
  const SummaryInliner &summaryInliner() const { return Inliner; }
  Traversal &traversal() { return Engine; }
  const Traversal &traversal() const { return Engine; }
};

} // namespace lotus::gsaf
