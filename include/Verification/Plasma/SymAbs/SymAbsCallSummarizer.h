//===-- Verification/Plasma/SymAbs/SymAbsCallSummarizer.h -------------------===//
//
// CLAM-aligned functional context-sensitive call summarizer for Plasma + SymAbsAI.
//
// Caches summaries keyed by (callee, abstract entry state) with unbounded
// caching by default (configurable via maxCacheEntriesPerCallee / maxCallDepth),
// and conservative top handling of recursive cycles by default with opt-in
// recursive fixpoint summaries (--interprocedural-recursive).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/EngineKind.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/InterpretCallSummarizer.h"
#include "Verification/Plasma/Graphs/ProcedureResources.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"

#include "llvm/ADT/DenseMap.h"

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace llvm {
class BasicBlock;
class CallBase;
class Function;
class Module;
class ReturnInst;
} // namespace llvm

namespace symabs_ai {
class AbstractValue;
class FunctionContext;
class ValueMapping;
} // namespace symabs_ai

namespace z3 {
class expr;
} // namespace z3

namespace lotus {
namespace plasma {

class SymAbsContextCallSummarizer final : public ICallSummarizer<SymAbsState> {
public:
  SymAbsContextCallSummarizer(const llvm::Module &M,
                              const PlasmaSymAbsDomain &symDom,
                              const IFluid<SymAbsState> &fluid,
                              CallSummarizerOptions options = {},
                              LoopFixpointOptions loopOptions = {},
                              PlasmaEngineKind engine = PlasmaEngineKind::Regex);

  SymAbsState summarize(const std::string &calleeName,
                        const SymAbsState &inputAfterCall) override;

  SymAbsState summarizeCall(const Transition &t, const std::string &calleeName,
                            const SymAbsState &inputAfterCall) override;

  std::optional<z3::expr> resolveReturnConstraint(
      const llvm::CallBase &call, const symabs_ai::FunctionContext &callerFctx,
      const symabs_ai::ValueMapping &vmCallAfter, const llvm::Function *callee,
      const symabs_ai::AbstractValue *summaryToken) const;

private:
  struct CalleeReturnBranch {
    llvm::BasicBlock *retBB = nullptr;
    const llvm::ReturnInst *retInst = nullptr;
    SymAbsState stateBeforeRet;
  };

  struct CalleeExitSummary {
    const llvm::Function *callee = nullptr;
    std::vector<CalleeReturnBranch> branches;
  };

  struct CachedEntry {
    SymAbsState input;
    SymAbsState token;
    std::shared_ptr<const CalleeExitSummary> summary;
  };

  struct ActiveFrame {
    const llvm::Function *fn = nullptr;
    SymAbsState entryInput;
    SymAbsState backInput;
    std::shared_ptr<const CalleeExitSummary> summaryGuess;
    SymAbsState summaryToken;
    bool sawRecursiveCall = false;
    bool dirty = false;
  };

  struct CalleeResources {
    std::vector<llvm::BasicBlock *> retBlocks;
    std::unique_ptr<ProcedureResources> procRes;
  };

  struct StackGuard;

  SymAbsState summarizeInternal(const llvm::CallBase *callSite,
                                const std::string &calleeName,
                                const SymAbsState &inputAfterCall);

  const CalleeResources &getOrCreateResources(const llvm::Function &callee);
  std::shared_ptr<const CalleeExitSummary>
  computeCalleeExitSummary(const llvm::Function &callee,
                           const SymAbsState &entryState);
  SymAbsState
  evaluateWithRecursionFixpoint(const llvm::Function *callee,
                                const SymAbsState &initialIn,
                                std::shared_ptr<const CalleeExitSummary> &outSum);
  SymAbsState makeTokenForSummary(
      const llvm::Function &callee,
      std::shared_ptr<const CalleeExitSummary> summary);
  bool exitSummaryLeq(const CalleeExitSummary &lhs,
                      const CalleeExitSummary &rhs) const;
  std::shared_ptr<const CalleeExitSummary>
  joinExitSummaries(const llvm::Function &callee,
                    const CalleeExitSummary &lhs,
                    const CalleeExitSummary &rhs, bool widen) const;

  const llvm::Module &M_;
  const PlasmaSymAbsDomain &symDom_;
  const IFluid<SymAbsState> &fluid_;
  CallSummarizerOptions options_;
  LoopFixpointOptions loopOptions_;
  PlasmaEngineKind engine_ = PlasmaEngineKind::Regex;
  PlasmaStats localStats_;
  std::vector<ActiveFrame> activeFrames_;
  bool lastFrameWasDirty_ = false;
  std::unordered_map<const llvm::Function *, std::vector<CachedEntry>>
      resultCache_;
  std::unordered_map<const llvm::Function *, CachedEntry> topSummaryCache_;
  // Recursion replaces its guess on each iteration. A later token (even
  // an unregistered top fallback) can reuse an expired guess's address.
  struct TokenEntry {
    std::weak_ptr<symabs_ai::AbstractValue> token;
    std::shared_ptr<const CalleeExitSummary> summary;
  };
  std::unordered_map<const symabs_ai::AbstractValue *, TokenEntry> tokenMap_;
  std::unordered_map<const llvm::Function *, std::unique_ptr<CalleeResources>>
      procResMap_;
};

class ForwardingSymAbsCallSummarizer final
    : public ICallSummarizer<SymAbsState> {
public:
  explicit ForwardingSymAbsCallSummarizer(SymAbsContextCallSummarizer &shared)
      : shared_(shared) {}

  SymAbsState summarize(const std::string &calleeName,
                        const SymAbsState &stateAfterCall) override {
    return shared_.summarize(calleeName, stateAfterCall);
  }

  SymAbsState summarizeCall(const Transition &t, const std::string &calleeName,
                            const SymAbsState &stateAfterCall) override {
    return shared_.summarizeCall(t, calleeName, stateAfterCall);
  }

private:
  SymAbsContextCallSummarizer &shared_;
};

} // namespace plasma
} // namespace lotus
