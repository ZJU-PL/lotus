#pragma once

#include <functional>
#include <string>

#include <llvm/IR/Module.h>
#include <llvm/Pass.h>
#include <llvm/Support/ErrorHandling.h>

using namespace llvm;

/**
 * ParallelSchedulerPass is an example LLVM ModulePass that demonstrates
 * how to use the PipelineScheduler for parallel analysis.
 *
 * Usage example:
 *   auto *Pass = new ParallelSchedulerPass();
 *   Pass->setAnalysisCallback([](const Function *F) {
 *     // Your analysis code here
 *   });
 *   Pass->runOnModule(M);
 */
class ParallelSchedulerPass : public ModulePass {
public:
  enum AnalysisMode {
    AM_Local = 0,
    AM_BottomUp = 1,
    AM_TopDown = 2
  };

  static char ID;

  ParallelSchedulerPass();
  virtual ~ParallelSchedulerPass();

private:
  /// Client-provided analysis callback
  std::function<void(const Function *)> AnalysisCallback;

  /// Client-provided garbage collection callback
  std::function<void(const Function *)> GCCallback;

  /// Human-readable name for this pass
  std::string Name;

  /// Analysis type (local, bottom-up, or top-down)
  AnalysisMode AnalysisType;

  /// Enable garbage collection
  bool EnableGC;

  void getAnalysisUsage(AnalysisUsage &AU) const override;
  bool runOnModule(Module &M) override;

public:
  /// Set the human-readable name for this scheduler pass
  void setName(const char *N) { this->Name.assign(N); }

  /// Set the analysis callback that will be invoked for each function
  void setAnalysisCallback(std::function<void(const Function *)> CB) {
    AnalysisCallback = std::move(CB);
  }

  /// Set the garbage collection callback for memory cleanup
  void setGCCallback(std::function<void(const Function *)> CB) {
    GCCallback = std::move(CB);
  }

  /// Set analysis type.
  void setAnalysisType(AnalysisMode Type) { AnalysisType = Type; }

  /// Set analysis type: 0=Local, 1=BottomUp, 2=TopDown.
  /// Invalid values are rejected immediately instead of silently changing the
  /// scheduler mode.
  void setAnalysisType(int Type) {
    switch (Type) {
    case AM_Local:
    case AM_BottomUp:
    case AM_TopDown:
      AnalysisType = static_cast<AnalysisMode>(Type);
      return;
    default:
      report_fatal_error("ParallelSchedulerPass received invalid analysis "
                         "type");
    }
  }

  /// Enable/disable automatic garbage collection
  void setEnableGC(bool Enable) { EnableGC = Enable; }
};

