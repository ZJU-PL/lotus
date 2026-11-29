/**
 * @file InterproceduralAnalyzer.h
 * @brief Top-down, CLAM-aligned context-sensitive interprocedural analyzer
 *        for SymAbsAI.
 *
 * Aligns standalone SymAbsAI interprocedural strategy with CLAM:
 *  - Full call-site context sensitivity by default (callStringDepth = UINT_MAX)
 *  - Unbounded per-callee summary cache & call depth by default
 *  - Conservative top handling of recursive SCCs by default
 *  - Opt-in precise recursive fixpoints via analyzeRecursiveFunctions
 */
#pragma once

#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/AbstractValue.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"

#include "llvm/ADT/ArrayRef.h"

#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace llvm {
class BasicBlock;
class CallBase;
class Function;
class ReturnInst;
} // namespace llvm

namespace symabs_ai {

struct InterproceduralOptions {
  unsigned callStringDepth = std::numeric_limits<unsigned>::max();
  std::size_t maxCacheEntriesPerCallee =
      std::numeric_limits<std::size_t>::max();
  unsigned maxCallDepth = std::numeric_limits<unsigned>::max();
  bool analyzeRecursiveFunctions = false;
  unsigned maxRecursionIterations = 16;
  unsigned widenDelay = 2;
  bool seedEntryGlobals = true;
};

class InterproceduralAnalyzer {
public:
  InterproceduralAnalyzer(ModuleContext &mctx,
                          llvm::ArrayRef<llvm::Function *> entries,
                          const InterproceduralOptions &options = {});
  ~InterproceduralAnalyzer();

  void analyze();

  const FunctionContext *functionContextFor(const llvm::Function *fn) const;
  const Analyzer *baseAnalyzerFor(const llvm::Function *fn) const;
  const AbstractValue *at(const llvm::Function *fn, llvm::BasicBlock *bb) const;
  const AbstractValue *after(const llvm::Function *fn,
                             llvm::BasicBlock *bb) const;

  const std::vector<llvm::Function *> &reachableFunctions() const {
    return reachableOrder_;
  }

  SymAbsCallAssumptionHook makeCheckCallHook();

private:
  using CallStringKey = std::vector<const llvm::CallBase *>;

  struct CallStringKeyHash {
    std::size_t operator()(const CallStringKey &cs) const noexcept;
  };

  struct FunctionBundle {
    std::unique_ptr<FunctionContext> fctx;
    std::unique_ptr<FragmentDecomposition> fragDecomp;
    DomainConstructor domainCtor;
    std::unique_ptr<Analyzer> helperAnalyzer;
  };

  struct CalleeReturnBranch {
    llvm::BasicBlock *retBB = nullptr;
    const llvm::ReturnInst *retInst = nullptr;
    std::shared_ptr<AbstractValue> stateBeforeRet;
  };

  struct CalleeExitSummary {
    const llvm::Function *callee = nullptr;
    std::vector<CalleeReturnBranch> branches;
  };

  struct CachedEntry {
    CallStringKey callString;
    std::shared_ptr<AbstractValue> entryState;
    std::shared_ptr<const CalleeExitSummary> summary;
    bool topFallback = false;
  };

  struct ActiveFrame {
    const llvm::Function *fn = nullptr;
    std::shared_ptr<AbstractValue> entryInput;
    std::shared_ptr<AbstractValue> backInput;
    std::shared_ptr<const CalleeExitSummary> summaryGuess;
    bool guessTopFallback = true;
    bool sawRecursiveCall = false;
    bool dirty = false;
  };

  struct StackGuard;

  FunctionBundle &getOrCreateBundle(const llvm::Function *fn);
  void computeRecursiveSccFunctions();
  void recordFunctionReachable(llvm::Function *fn);
  CallStringKey buildCallStringKey(const llvm::CallBase *callSite) const;
  std::shared_ptr<AbstractValue>
  makeBottomAt(const llvm::Function *fn, llvm::BasicBlock *bb, bool after);
  std::shared_ptr<AbstractValue>
  makeTopAt(const llvm::Function *fn, llvm::BasicBlock *bb, bool after);
  bool absLeq(const std::shared_ptr<AbstractValue> &a,
              const std::shared_ptr<AbstractValue> &b) const;
  bool absEqual(const std::shared_ptr<AbstractValue> &a,
                const std::shared_ptr<AbstractValue> &b) const;
  std::shared_ptr<AbstractValue>
  absJoin(const std::shared_ptr<AbstractValue> &a,
          const std::shared_ptr<AbstractValue> &b) const;
  std::shared_ptr<AbstractValue>
  absWiden(const std::shared_ptr<AbstractValue> &prev,
           const std::shared_ptr<AbstractValue> &next) const;

  std::shared_ptr<AbstractValue>
  projectEnterCallState(const llvm::CallBase &call,
                        const FunctionContext &callerFctx,
                        const AbstractValue &callerState,
                        const ValueMapping &vmBefore,
                        const llvm::Function &callee);

  std::optional<z3::expr>
  resolveReturnConstraint(const llvm::CallBase &call,
                          const FunctionContext &callerFctx,
                          const ValueMapping &vmAfter,
                          const llvm::Function *callee,
                          const CalleeExitSummary *summaryOrNull);

  std::optional<z3::expr>
  handleDirectCall(const llvm::CallBase &call,
                   const FunctionContext &callerFctx,
                   const AbstractValue &stateBeforeCall,
                   const ValueMapping &vmBefore, const ValueMapping &vmAfter);

  struct EvalOutcome {
    std::shared_ptr<const CalleeExitSummary> summary;
    bool topFallback = false;
  };

  EvalOutcome analyzeCalleeOnce(llvm::Function &callee,
                                const AbstractValue &entryState,
                                bool mergeBlockStates);
  EvalOutcome evaluateWithRecursionFixpoint(llvm::Function &callee,
                                            const llvm::CallBase *callSite,
                                            std::shared_ptr<AbstractValue> entryIn,
                                            bool mergeBlockStates);
  EvalOutcome summarizeCall(llvm::Function &callee,
                            const llvm::CallBase *callSite,
                            std::shared_ptr<AbstractValue> calleeEntry,
                            bool mergeBlockStates);

  bool exitSummaryLeq(const CalleeExitSummary &lhs,
                      const CalleeExitSummary &rhs) const;
  std::shared_ptr<const CalleeExitSummary>
  joinExitSummaries(const llvm::Function &callee,
                    const CalleeExitSummary &lhs,
                    const CalleeExitSummary &rhs, bool widen) const;
  void mergeAnalyzerBlockStates(llvm::Function &fn, Analyzer &analyzer);

  ModuleContext &mctx_;
  std::vector<llvm::Function *> entries_;
  InterproceduralOptions options_;
  bool analyzed_ = false;
  bool sawOpenIndirect_ = false;
  bool lastFrameWasDirty_ = false;

  std::unordered_map<const llvm::Function *, std::unique_ptr<FunctionBundle>>
      bundles_;
  std::unordered_set<const llvm::Function *> recursiveFns_;
  std::unordered_set<const llvm::Function *> reachableSet_;
  std::vector<llvm::Function *> reachableOrder_;
  std::vector<llvm::Function *> pendingIndirectTargets_;

  std::vector<ActiveFrame> activeFrames_;
  std::vector<const llvm::CallBase *> callStack_;
  std::unordered_map<
      const llvm::Function *,
      std::unordered_map<CallStringKey, std::vector<CachedEntry>,
                         CallStringKeyHash>>
      resultCache_;
  std::unordered_map<const llvm::Function *, CachedEntry> topSummaryCache_;

  std::unordered_map<const llvm::Function *,
                     std::unordered_map<llvm::BasicBlock *,
                                        std::shared_ptr<AbstractValue>>>
      mergedAt_;
  std::unordered_map<const llvm::Function *,
                     std::unordered_map<llvm::BasicBlock *,
                                        std::shared_ptr<AbstractValue>>>
      mergedAfter_;
};

} // namespace symabs_ai
