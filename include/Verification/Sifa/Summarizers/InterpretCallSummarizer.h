//===-- Verification/Sifa/Summarizers/InterpretCallSummarizer.h -----------===//
//
// Call summarization operator (ported from Ultimate Library-Sifa).
//
// Paper (TACAS 2020 "Ultimate Taipan..."): the call summarization operator
// computes a summary for a procedure call, with CLAM-style full call-site
// contexts by default and optional bounded recursive fixpoint refinement.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Module.h"

#include "Verification/Sifa/Caches/ProcedureResourceCache.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace lotus {
namespace sifa {

struct CallSummarizerOptions {
  // CLAM-style default: retain the full call-site context and do not impose
  // an artificial per-callee summary budget. Callers may opt into bounded
  // contexts explicitly for scalability.
  unsigned callStringDepth = std::numeric_limits<unsigned>::max();
  std::size_t maxCacheEntriesPerCallee = std::numeric_limits<std::size_t>::max();
  unsigned maxCallDepth = std::numeric_limits<unsigned>::max();
  unsigned maxRecursionIterations = 16;
  unsigned widenDelay = 2;
  // CLAM does not compute precise recursive summaries by default.
  bool analyzeRecursiveFunctions = false;
};

template <typename StateT>
class InterpretCallSummarizer final : public ICallSummarizer<StateT> {
public:
  using Domain = AbstractDomain<Transition, StateT>;
  using ProcEvaluator =
      std::function<StateT(const llvm::Function &, const StateT &)>;

  InterpretCallSummarizer(SifaStats &stats, const llvm::Module &M,
                          ProcedureResourceCache &cache,
                          DagInterpreter<Transition, StateT> &dagInterpreter,
                          const Domain &domain,
                          CallSummarizerOptions options = {})
      : stats_(stats), M_(M), domain_(&domain), options_(options) {
    procEval_ = [&cache, &dagInterpreter](const llvm::Function &callee,
                                          const StateT &in) -> StateT {
      const ProcedureResources &res = cache.resourcesOf(callee);
      return dagInterpreter.interpretForSingleMarker(
          res.getRegexDag(), res.getDagOverlayPathToReturn(), in);
    };
  }

  /// Legacy constructor without domain (uses default equal() via ==).
  InterpretCallSummarizer(SifaStats &stats, const llvm::Module &M,
                          ProcedureResourceCache &cache,
                          DagInterpreter<Transition, StateT> &dagInterpreter)
      : stats_(stats), M_(M), domain_(nullptr), options_() {
    procEval_ = [&cache, &dagInterpreter](const llvm::Function &callee,
                                          const StateT &in) -> StateT {
      const ProcedureResources &res = cache.resourcesOf(callee);
      return dagInterpreter.interpretForSingleMarker(
          res.getRegexDag(), res.getDagOverlayPathToReturn(), in);
    };
  }

  /// Generic engine-agnostic constructor (used by WtoInterpreter / WtoIcfgInterpreter).
  InterpretCallSummarizer(SifaStats &stats, const llvm::Module &M,
                          const Domain &domain, ProcEvaluator procEvaluator,
                          CallSummarizerOptions options = {})
      : stats_(stats), M_(M), domain_(&domain),
        procEval_(std::move(procEvaluator)), options_(options) {}

  static constexpr std::size_t kMaxCacheEntriesPerCallee = 8;
  static constexpr unsigned kMaxCallDepth = 16;

  StateT summarize(const std::string &calleeName,
                   const StateT &inputAfterCall) override {
    return summarizeInternal(nullptr, calleeName, inputAfterCall);
  }

  StateT summarizeCall(const Transition &t, const std::string &calleeName,
                       const StateT &inputAfterCall) override {
    return summarizeInternal(t.call, calleeName, inputAfterCall);
  }

private:
  using CallStringKey = std::vector<const llvm::CallBase *>;

  struct CallStringKeyHash {
    std::size_t operator()(const CallStringKey &cs) const noexcept {
      std::size_t h = 0x9e3779b97f4a7c15ULL;
      for (const llvm::CallBase *cb : cs) {
        h ^= std::hash<const void *>{}(cb) + 0x9e3779b97f4a7c15ULL + (h << 6) +
             (h >> 2);
      }
      return h;
    }
  };

  struct CacheEntry {
    CallStringKey callString;
    StateT input;
    StateT result;
  };

  struct ActiveFrame {
    const llvm::Function *fn = nullptr;
    StateT entryInput;
    StateT backInput;
    StateT summaryGuess;
    bool sawRecursiveCall = false;
    bool dirty = false;
  };

  struct StackGuard {
    std::vector<ActiveFrame> &frames;
    std::vector<const llvm::CallBase *> &callStack;
    bool pushedCallSite;
    StackGuard(std::vector<ActiveFrame> &f,
               std::vector<const llvm::CallBase *> &cs, ActiveFrame frame,
               const llvm::CallBase *site)
        : frames(f), callStack(cs), pushedCallSite(site != nullptr) {
      frames.push_back(std::move(frame));
      if (pushedCallSite)
        callStack.push_back(site);
    }
    ~StackGuard() {
      if (pushedCallSite && !callStack.empty())
        callStack.pop_back();
      if (!frames.empty())
        frames.pop_back();
    }
  };

  CallStringKey buildCallStringKey(const llvm::CallBase *callSite) const {
    CallStringKey key;
    if (options_.callStringDepth == 0)
      return key;
    const unsigned keepPrev = callSite ? (options_.callStringDepth - 1)
                                       : options_.callStringDepth;
    const std::size_t avail = callStack_.size();
    const std::size_t start =
        (avail > keepPrev) ? (avail - keepPrev) : std::size_t{0};
    for (std::size_t i = start; i < avail; ++i)
      key.push_back(callStack_[i]);
    if (callSite)
      key.push_back(callSite);
    return key;
  }

  StateT summarizeInternal(const llvm::CallBase *callSite,
                           const std::string &calleeName,
                           const StateT &inputAfterCall) {
    const llvm::Function *callee = M_.getFunction(calleeName);
    if (!callee || callee->isDeclaration() || callee->empty()) {
      return inputAfterCall;
    }
    if (domain_ && domain_->isBottom(inputAfterCall)) {
      return domain_->bottom();
    }

    stats_.increment(SifaStats::Key::CALL_SUMMARIZER_APPLICATIONS);

    // 1. Check active call stack first for direct or mutual recursion cycles.
    for (std::size_t i = activeFrames_.size(); i > 0; --i) {
      const std::size_t idx = i - 1;
      if (activeFrames_[idx].fn == callee) {
        if (!domain_)
          return inputAfterCall;
        if (!options_.analyzeRecursiveFunctions) {
          stats_.increment(SifaStats::Key::RECURSION_FIXPOINT_TOP_FALLBACKS);
          return domain_->top();
        }
        activeFrames_[idx].sawRecursiveCall = true;
        activeFrames_[idx].backInput =
            domain_->join(activeFrames_[idx].backInput, inputAfterCall);
        for (std::size_t k = idx + 1; k < activeFrames_.size(); ++k)
          activeFrames_[k].dirty = true;
        return activeFrames_[idx].summaryGuess;
      }
    }

    const CallStringKey csKey = buildCallStringKey(callSite);

    // 2. Context-sensitive cache lookup keyed by (callee, call-string suffix, input).
    auto &calleeBuckets = resultCache_[callee];
    auto &entries = calleeBuckets[csKey];
    for (const auto &e : entries) {
      if (statesEqual(e.input, inputAfterCall)) {
        return e.result;
      }
    }

    // 3. Bound total call depth soundly.
    if (activeFrames_.size() >= options_.maxCallDepth) {
      stats_.increment(SifaStats::Key::CALL_DEPTH_TRUNCATIONS);
      return domain_ ? domain_->top() : inputAfterCall;
    }

    // 4. Bound context-sensitive cache budget per call-string bucket (and total
    // distinct call strings per callee) via sound context-insensitive top() summary.
    if (domain_ && (entries.size() >= options_.maxCacheEntriesPerCallee ||
                    (entries.empty() &&
                     calleeBuckets.size() >= options_.maxCacheEntriesPerCallee))) {
      stats_.increment(SifaStats::Key::CALL_CACHE_TRUNCATIONS);
      auto topIt = topSummaryCache_.find(callee);
      if (topIt != topSummaryCache_.end()) {
        return topIt->second;
      }
      if (entries.empty())
        calleeBuckets.erase(csKey);
      stats_.increment(SifaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
      stats_.start(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      const StateT summary =
          evaluateWithRecursionFixpoint(callee, callSite, domain_->top());
      stats_.stop(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      if (!lastFrameWasDirty_)
        topSummaryCache_.emplace(callee, summary);
      return summary;
    }

    stats_.increment(SifaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
    stats_.start(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
    const StateT result =
        evaluateWithRecursionFixpoint(callee, callSite, inputAfterCall);
    stats_.stop(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);

    if (!lastFrameWasDirty_) {
      resultCache_[callee][csKey].push_back(
          CacheEntry{csKey, inputAfterCall, result});
    }
    return result;
  }

  StateT evaluateWithRecursionFixpoint(const llvm::Function *callee,
                                       const llvm::CallBase *callSite,
                                       const StateT &initialIn) {
    ActiveFrame frame;
    frame.fn = callee;
    frame.entryInput = initialIn;
    frame.backInput = domain_ ? domain_->bottom() : initialIn;
    frame.summaryGuess = domain_ ? domain_->bottom() : initialIn;

    const std::size_t frameIdx = activeFrames_.size();
    StackGuard guard(activeFrames_, callStack_, std::move(frame), callSite);

    if (!domain_) {
      lastFrameWasDirty_ = false;
      return procEval_(*callee, initialIn);
    }

    StateT result = domain_->top();
    bool converged = false;
    bool wasDirty = false;
    for (unsigned iter = 0; iter < options_.maxRecursionIterations; ++iter) {
      ActiveFrame &curFrame = activeFrames_[frameIdx];
      curFrame.sawRecursiveCall = false;
      curFrame.backInput = domain_->bottom();
      curFrame.dirty = false;

      const StateT curIn = curFrame.entryInput;
      const StateT candSummary = procEval_(*callee, curIn);

      ActiveFrame &afterFrame = activeFrames_[frameIdx];
      wasDirty = afterFrame.dirty;
      if (!afterFrame.sawRecursiveCall) {
        result = candSummary;
        converged = true;
        break;
      }

      const StateT oldIn = afterFrame.entryInput;
      const StateT oldSum = afterFrame.summaryGuess;
      const StateT mergedIn = domain_->join(oldIn, afterFrame.backInput);
      const StateT joinedSum = domain_->join(oldSum, candSummary);

      if (domain_->leq(mergedIn, oldIn) && domain_->leq(candSummary, oldSum)) {
        result = oldSum;
        converged = true;
        break;
      }

      if (iter < options_.widenDelay) {
        afterFrame.entryInput = mergedIn;
        afterFrame.summaryGuess = joinedSum;
      } else {
        afterFrame.entryInput = domain_->widen(oldIn, mergedIn);
        afterFrame.summaryGuess = domain_->widen(oldSum, joinedSum);
      }
    }

    if (!converged) {
      stats_.increment(SifaStats::Key::RECURSION_FIXPOINT_TOP_FALLBACKS);
      result = domain_->top();
    }
    lastFrameWasDirty_ = wasDirty;
    return result;
  }

  bool statesEqual(const StateT &a, const StateT &b) const {
    if (domain_)
      return domain_->equal(a, b);
    return a == b;
  }

  SifaStats &stats_;
  const llvm::Module &M_;
  const Domain *domain_ = nullptr;
  ProcEvaluator procEval_;
  CallSummarizerOptions options_;

  std::vector<ActiveFrame> activeFrames_;
  std::vector<const llvm::CallBase *> callStack_;
  bool lastFrameWasDirty_ = false;

  std::unordered_map<
      const llvm::Function *,
      std::unordered_map<CallStringKey, std::vector<CacheEntry>,
                         CallStringKeyHash>>
      resultCache_;
  std::unordered_map<const llvm::Function *, StateT> topSummaryCache_;
};

} // namespace sifa
} // namespace lotus
