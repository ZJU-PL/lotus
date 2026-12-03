//===-- Verification/Plasma/Engine/Summarizers/InterpretCallSummarizer.h -----------===//
//
// Call summarization operator
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/CFG.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Graphs/ProcedureResourceCache.h"
#include "Verification/Plasma/Graphs/ProcedureResources.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace lotus {
namespace plasma {

struct CallSummarizerOptions {
  // Functional summary cache keyed by (callee, inputAfterCall). Callers may
  // bound per-callee cache entries explicitly for scalability.
  std::size_t maxCacheEntriesPerCallee = std::numeric_limits<std::size_t>::max();
  std::size_t maxWidenedSummarySteps = 2;
  unsigned maxCallDepth = std::numeric_limits<unsigned>::max();
  unsigned maxRecursionIterations = 16;
  unsigned widenDelay = 2;
  // CLAM does not compute precise recursive summaries by default.
  bool analyzeRecursiveFunctions = false;
  // Exempt tiny acyclic leaf/allocator wrappers (e.g. ckd_calloc) from
  // top() summary fallback so call-site allocation sizes are preserved.
  bool exemptSmallWrappers = false;
};

/// True iff \p F is a small acyclic function (no loops, <= maxBlocks basic
/// blocks, no indirect calls, and defined callees have depth <= maxDepth).
/// Such functions (e.g. malloc/calloc wrappers or simple accessors) cannot
/// cause O(b^depth) call-tree blowup and benefit from exact call-site
/// evaluation.
inline bool isSmallAcyclicWrapperFunction(const llvm::Function &F,
                                          unsigned maxBlocks = 16,
                                          unsigned maxDepth = 1) {
  if (F.isDeclaration() || F.empty() || F.size() > maxBlocks)
    return false;
  // Fast DFS cycle check on small CFG.
  std::unordered_map<const llvm::BasicBlock *, uint8_t> color;
  color.reserve(F.size() * 2);
  std::vector<std::pair<const llvm::BasicBlock *, llvm::const_succ_iterator>>
      stack;
  const llvm::BasicBlock *entry = &F.getEntryBlock();
  color[entry] = 1;
  stack.emplace_back(entry, llvm::succ_begin(entry));
  while (!stack.empty()) {
    auto &[bb, it] = stack.back();
    if (it == llvm::succ_end(bb)) {
      color[bb] = 2;
      stack.pop_back();
      continue;
    }
    const llvm::BasicBlock *succ = *it;
    ++it;
    const uint8_t c = color[succ];
    if (c == 1)
      return false; // back-edge => loop
    if (c == 0) {
      color[succ] = 1;
      stack.emplace_back(succ, llvm::succ_begin(succ));
    }
  }

  for (const llvm::BasicBlock &BB : F) {
    for (const llvm::Instruction &I : BB) {
      const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (!CB || llvm::isa<llvm::IntrinsicInst>(CB))
        continue;
      const llvm::Value *calledOp =
          CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                 : nullptr;
      const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(calledOp);
      if (!callee)
        return false; // indirect call
      if (!callee->isDeclaration() && !callee->empty()) {
        if (maxDepth == 0 || callee == &F)
          return false;
        if (!isSmallAcyclicWrapperFunction(*callee, maxBlocks, maxDepth - 1))
          return false;
      }
    }
  }
  return true;
}

template <typename StateT>
class InterpretCallSummarizer final : public ICallSummarizer<StateT> {
public:
  using Domain = AbstractDomain<Transition, StateT>;
  using ProcEvaluator =
      std::function<StateT(const llvm::Function &, const StateT &)>;

  InterpretCallSummarizer(PlasmaStats &stats, const llvm::Module &M,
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
  InterpretCallSummarizer(PlasmaStats &stats, const llvm::Module &M,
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
  InterpretCallSummarizer(PlasmaStats &stats, const llvm::Module &M,
                          const Domain &domain, ProcEvaluator procEvaluator,
                          CallSummarizerOptions options = {})
      : stats_(stats), M_(M), domain_(&domain),
        procEval_(std::move(procEvaluator)), options_(options) {}

  StateT summarize(const std::string &calleeName,
                   const StateT &inputAfterCall) override {
    return summarizeInternal(nullptr, M_.getFunction(calleeName),
                             inputAfterCall);
  }

  StateT summarizeCall(const Transition &t, const std::string &calleeName,
                       const StateT &inputAfterCall) override {
    const llvm::Function *callee =
        t.callee ? t.callee : M_.getFunction(calleeName);
    return summarizeInternal(t.call, callee, inputAfterCall);
  }

private:
  struct CacheEntry {
    StateT input;
    StateT result;
  };

  struct WidenedSummaryEntry {
    StateT input;
    StateT result;
    std::size_t steps = 0;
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
    StackGuard(std::vector<ActiveFrame> &f, ActiveFrame frame) : frames(f) {
      frames.push_back(std::move(frame));
    }
    ~StackGuard() {
      if (!frames.empty())
        frames.pop_back();
    }
  };

  StateT summarizeInternal(const llvm::CallBase *callSite,
                           const llvm::Function *callee,
                           const StateT &inputAfterCall) {
    (void)callSite;
    if (!callee || callee->isDeclaration() || callee->empty()) {
      return inputAfterCall;
    }
    if (domain_ && domain_->isBottom(inputAfterCall)) {
      return domain_->bottom();
    }
    const StateT canonicalIn =
        (domain_ && domain_->supportsMinimize())
            ? domain_->minimizeState(inputAfterCall)
            : inputAfterCall;

    stats_.increment(PlasmaStats::Key::CALL_SUMMARIZER_APPLICATIONS);

    // 1. Check active call stack first for direct or mutual recursion cycles.
    for (std::size_t i = activeFrames_.size(); i > 0; --i) {
      const std::size_t idx = i - 1;
      if (activeFrames_[idx].fn == callee) {
        if (!domain_)
          return canonicalIn;
        if (!options_.analyzeRecursiveFunctions) {
          stats_.increment(PlasmaStats::Key::RECURSION_FIXPOINT_TOP_FALLBACKS);
          return domain_->top();
        }
        activeFrames_[idx].sawRecursiveCall = true;
        activeFrames_[idx].backInput =
            domain_->join(activeFrames_[idx].backInput, canonicalIn);
        for (std::size_t k = idx + 1; k < activeFrames_.size(); ++k)
          activeFrames_[k].dirty = true;
        return activeFrames_[idx].summaryGuess;
      }
    }

    // 2. Functional cache lookup keyed by (callee, canonicalIn).
    auto &entries = resultCache_[callee];
    for (const auto &e : entries) {
      if (statesEqual(e.input, canonicalIn)) {
        return e.result;
      }
    }

    // 2b. Reuse a previously widened per-callee summary whenever it soundly
    // subsumes canonicalIn (by monotonicity: in <= wIn => f(in) <= f(wIn)).
    if (domain_) {
      auto wIt = widenedSummaryCache_.find(callee);
      if (wIt != widenedSummaryCache_.end() &&
          domain_->leq(canonicalIn, wIt->second.input)) {
        return wIt->second.result;
      }
    }

    // 3. Bound total call depth soundly.
    if (activeFrames_.size() >= options_.maxCallDepth) {
      stats_.increment(PlasmaStats::Key::CALL_DEPTH_TRUNCATIONS);
      return domain_ ? domain_->top() : canonicalIn;
    }

    // 3b. Exempt tiny acyclic wrappers (e.g. calloc/malloc wrappers) from
    // top() truncation: cache up to 32 exact entries, and beyond that evaluate
    // directly in O(1) without losing caller allocation sizes.
    if (domain_ && options_.exemptSmallWrappers && isSmallWrapperCached(callee)) {
      const std::size_t wrapperCap =
          std::max<std::size_t>(options_.maxCacheEntriesPerCallee, 32u);
      const bool shouldStore = entries.size() < wrapperCap;
      stats_.increment(PlasmaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
      stats_.start(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      StateT result = evaluateWithRecursionFixpoint(callee, canonicalIn);
      if (domain_->supportsMinimize())
        result = domain_->minimizeState(std::move(result));
      stats_.stop(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      if (shouldStore && !lastFrameWasDirty_) {
        resultCache_[callee].push_back(CacheEntry{canonicalIn, result});
      }
      return result;
    }

    // 4. Bound functional summary cache budget per callee: smoothly widen
    // caller inputs up to maxWidenedSummarySteps before falling back to top().
    if (domain_ && entries.size() >= options_.maxCacheEntriesPerCallee) {
      auto topIt = topSummaryCache_.find(callee);
      if (topIt != topSummaryCache_.end()) {
        return topIt->second;
      }

      if (options_.maxWidenedSummarySteps > 0) {
        auto wIt = widenedSummaryCache_.find(callee);
        if (wIt == widenedSummaryCache_.end()) {
          StateT seed = canonicalIn;
          bool haveSeed = false;
          for (const auto &e : entries) {
            seed = haveSeed ? domain_->join(seed, e.input) : e.input;
            haveSeed = true;
          }
          const StateT joined =
              haveSeed ? domain_->join(seed, canonicalIn) : canonicalIn;
          const StateT widenedIn =
              haveSeed ? domain_->widen(seed, joined) : joined;
          stats_.increment(PlasmaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
          stats_.start(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
          StateT summary = evaluateWithRecursionFixpoint(callee, widenedIn);
          if (domain_->supportsMinimize())
            summary = domain_->minimizeState(std::move(summary));
          stats_.stop(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
          if (!lastFrameWasDirty_) {
            widenedSummaryCache_.insert_or_assign(
                callee, WidenedSummaryEntry{widenedIn, summary, 1});
          }
          return summary;
        }
        if (wIt->second.steps < options_.maxWidenedSummarySteps) {
          const StateT prevIn = wIt->second.input;
          const std::size_t nextSteps = wIt->second.steps + 1;
          const StateT joined = domain_->join(prevIn, canonicalIn);
          const StateT widenedIn = domain_->widen(prevIn, joined);
          stats_.increment(PlasmaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
          stats_.start(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
          StateT summary = evaluateWithRecursionFixpoint(callee, widenedIn);
          if (domain_->supportsMinimize())
            summary = domain_->minimizeState(std::move(summary));
          stats_.stop(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
          if (!lastFrameWasDirty_) {
            widenedSummaryCache_.insert_or_assign(
                callee, WidenedSummaryEntry{widenedIn, summary, nextSteps});
          }
          return summary;
        }
      }

      stats_.increment(PlasmaStats::Key::CALL_CACHE_TRUNCATIONS);
      stats_.increment(PlasmaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
      stats_.start(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      StateT summary = evaluateWithRecursionFixpoint(callee, domain_->top());
      if (domain_->supportsMinimize())
        summary = domain_->minimizeState(std::move(summary));
      stats_.stop(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      if (!lastFrameWasDirty_)
        topSummaryCache_.emplace(callee, summary);
      return summary;
    }

    stats_.increment(PlasmaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
    stats_.start(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
    StateT result = evaluateWithRecursionFixpoint(callee, canonicalIn);
    if (domain_ && domain_->supportsMinimize())
      result = domain_->minimizeState(std::move(result));
    stats_.stop(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);

    if (!lastFrameWasDirty_) {
      resultCache_[callee].push_back(CacheEntry{canonicalIn, result});
    }
    return result;
  }

  StateT evaluateWithRecursionFixpoint(const llvm::Function *callee,
                                       const StateT &initialIn) {
    ActiveFrame frame;
    frame.fn = callee;
    frame.entryInput = initialIn;
    frame.backInput = domain_ ? domain_->bottom() : initialIn;
    frame.summaryGuess = domain_ ? domain_->bottom() : initialIn;

    const std::size_t frameIdx = activeFrames_.size();
    StackGuard guard(activeFrames_, std::move(frame));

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
      stats_.increment(PlasmaStats::Key::RECURSION_FIXPOINT_TOP_FALLBACKS);
      result = domain_->top();
    }
    lastFrameWasDirty_ = wasDirty;
    return result;
  }

  bool isSmallWrapperCached(const llvm::Function *callee) const {
    auto it = smallWrapperCache_.find(callee);
    if (it != smallWrapperCache_.end())
      return it->second;
    const bool res = callee && isSmallAcyclicWrapperFunction(*callee);
    smallWrapperCache_.emplace(callee, res);
    return res;
  }

  bool statesEqual(const StateT &a, const StateT &b) const {
    if (domain_)
      return domain_->equal(a, b);
    return a == b;
  }

  PlasmaStats &stats_;
  const llvm::Module &M_;
  const Domain *domain_ = nullptr;
  ProcEvaluator procEval_;
  CallSummarizerOptions options_;

  std::vector<ActiveFrame> activeFrames_;
  bool lastFrameWasDirty_ = false;

  std::unordered_map<const llvm::Function *, std::vector<CacheEntry>>
      resultCache_;
  std::unordered_map<const llvm::Function *, WidenedSummaryEntry>
      widenedSummaryCache_;
  std::unordered_map<const llvm::Function *, StateT> topSummaryCache_;
  mutable std::unordered_map<const llvm::Function *, bool> smallWrapperCache_;
};

} // namespace plasma
} // namespace lotus
