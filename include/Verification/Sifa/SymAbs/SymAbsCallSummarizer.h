//===-- Verification/Sifa/SymAbs/SymAbsCallSummarizer.h -------------------===//
//
// CLAM-aligned context-sensitive call summarizer for Sifa + SymAbsAI.
//
// Supports full call-string contexts by default (configurable via
// CallSummarizerOptions::callStringDepth), unbounded summary caching by default
// (configurable via maxCacheEntriesPerCallee / maxCallDepth), and conservative
// top handling of recursive cycles by default with opt-in recursive fixpoint
// summaries (--interprocedural-recursive).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/EngineKind.h"
#include "Verification/Sifa/Fluid/IFluid.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"
#include "Verification/Sifa/Summarizers/InterpretCallSummarizer.h"
#include "Verification/Sifa/SymAbs/SifaSymAbsDomain.h"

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
namespace sifa {

class SymAbsContextCallSummarizer final : public ICallSummarizer<SymAbsState> {
public:
  SymAbsContextCallSummarizer(const llvm::Module &M,
                              const SifaSymAbsDomain &symDom,
                              const IFluid<SymAbsState> &fluid,
                              CallSummarizerOptions options = {},
                              LoopFixpointOptions loopOptions = {},
                              SifaEngineKind engine = SifaEngineKind::Regex);

  SymAbsState summarize(const std::string &calleeName,
                        const SymAbsState &inputAfterCall) override;

  SymAbsState summarizeCall(const Transition &t, const std::string &calleeName,
                            const SymAbsState &inputAfterCall) override;

  std::optional<z3::expr> resolveReturnConstraint(
      const llvm::CallBase &call, const symabs_ai::FunctionContext &callerFctx,
      const symabs_ai::ValueMapping &vmCallAfter, const llvm::Function *callee,
      const symabs_ai::AbstractValue *summaryToken) const;

private:
  using CallStringKey = std::vector<const llvm::CallBase *>;

  struct CallStringKeyHash {
    std::size_t operator()(const CallStringKey &cs) const noexcept;
  };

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
    CallStringKey callString;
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

  CallStringKey buildCallStringKey(const llvm::CallBase *callSite) const;
  const CalleeResources &getOrCreateResources(const llvm::Function &callee);
  std::shared_ptr<const CalleeExitSummary>
  computeCalleeExitSummary(const llvm::Function &callee,
                           const SymAbsState &entryState);
  SymAbsState
  evaluateWithRecursionFixpoint(const llvm::Function *callee,
                                const llvm::CallBase *callSite,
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
  const SifaSymAbsDomain &symDom_;
  const IFluid<SymAbsState> &fluid_;
  CallSummarizerOptions options_;
  LoopFixpointOptions loopOptions_;
  SifaEngineKind engine_ = SifaEngineKind::Regex;
  SifaStats localStats_;
  std::vector<ActiveFrame> activeFrames_;
  std::vector<const llvm::CallBase *> callStack_;
  bool lastFrameWasDirty_ = false;
  std::unordered_map<
      const llvm::Function *,
      std::unordered_map<CallStringKey, std::vector<CachedEntry>,
                         CallStringKeyHash>>
      resultCache_;
  std::unordered_map<const llvm::Function *, CachedEntry> topSummaryCache_;
  std::unordered_map<const symabs_ai::AbstractValue *,
                     std::shared_ptr<const CalleeExitSummary>>
      tokenMap_;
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

} // namespace sifa
} // namespace lotus
