//===-- Verification/Plasma/Engine/Summarizers/FixpointLoopSummarizer.h ------------===//
//
// Loop summarization operator.
//
// Summarizes (inner)* by iterating:
//   pre := input
//   post := interpret(inner, pre)
//   until post ⊑ pre (using subsetEq for possibly altered states), then return
//   pre.
//  cache (Star, input)->result, fixpoint iteration timeout.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Graphs/StarDagCache.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/Summarizers/ILoopSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/LoopThresholds.h"
#include "Verification/Plasma/Graphs/RegexDag/FullOverlay.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lotus {
namespace plasma {

struct LoopFixpointOptions {
  unsigned widenDelay = 2;
  // Resource bound, shared by regex and WTO. Exhaustion soundly yields top.
  unsigned maxAscendingIterations = 256;
  bool enableNarrowing = true;
  unsigned narrowingIterations = 2;
  bool usePerLoopThresholds = false;
  std::vector<int64_t> thresholds;
  // Bounded cache for FixpointLoopSummarizer (0 = unlimited exact cache).
  std::size_t maxExactCacheEntries = 6;
  // Prune dead non-alloca SSA instructions across CFG edges in WtoInterpreter
  // when the domain supports forgetVars().
  bool pruneDeadVariables = true;
};

template <typename L, typename StateT>
class FixpointLoopSummarizer final : public ILoopSummarizer<L, StateT> {
public:
  using State = StateT;
  using Domain = AbstractDomain<L, State>;
  using RegexRef = lotus::pathexpressions::RegexRef<L>;

  FixpointLoopSummarizer(PlasmaStats &stats, const Domain &domain,
                         const IFluid<State> &fluid,
                         DagInterpreter<L, State> &dagIpr,
                         std::function<bool()> fixpointTimeout = nullptr,
                         LoopFixpointOptions options = {})
      : stats_(stats), domain_(domain), fluid_(fluid), dagIpr_(dagIpr),
        starDagCache_(stats), fixpointTimeout_(std::move(fixpointTimeout)),
        options_(std::move(options)) {}

  State summarize(const lotus::pathexpressions::Star<L> &star,
                  const State &input) override {
    const auto &dag = starDagCache_.dagOf(star.getInner());
    return summarize(star, &dag, input);
  }

  State summarize(const lotus::pathexpressions::Star<L> &star,
                  const RegexDag<L> *prebuiltDag, const State &input) override {
    if (!prebuiltDag) {
      return summarize(star, input);
    }
    if (domain_.isBottom(input)) {
      return input;
    }

    stats_.start(PlasmaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
    stats_.increment(PlasmaStats::Key::LOOP_SUMMARIZER_APPLICATIONS);

    const void *dagKey = static_cast<const void *>(prebuiltDag);
    State cached;
    if (lookupCache(dagKey, input, cached)) {
      stats_.stop(PlasmaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
      return cached;
    }

    stats_.increment(PlasmaStats::Key::LOOP_SUMMARIZER_CACHE_MISSES);
    stats_.start(PlasmaStats::Key::LOOP_SUMMARIZER_NEW_COMPUTATION_TIME);

    State result = summarizeWithBoundedCache(dagKey, *prebuiltDag, input);

    stats_.stop(PlasmaStats::Key::LOOP_SUMMARIZER_NEW_COMPUTATION_TIME);
    stats_.stop(PlasmaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
    return result;
  }

private:
  struct CacheBucket {
    std::vector<std::pair<State, State>> exactEntries;
    bool hasWidened = false;
    State widenedInput;
    State widenedOutput;
  };

  struct StarDagMeta {
    unsigned nestedStarDepth = 0;
    std::vector<int64_t> loopThresholds;
    bool thresholdsComputed = false;
  };

  using CacheMap = std::unordered_map<const void *, CacheBucket>;

  CacheMap dagCache_;
  std::unordered_map<const void *, StarDagMeta> dagMetaCache_;
  unsigned activeStarDepth_ = 0;

  bool lookupCache(const void *key, const State &input, State &out) const {
    auto it = dagCache_.find(key);
    if (it == dagCache_.end())
      return false;
    const CacheBucket &bucket = it->second;
    for (const auto &e : bucket.exactEntries) {
      if (domain_.equal(e.first, input)) {
        out = e.second;
        return true;
      }
    }
    if (bucket.hasWidened && domain_.leq(input, bucket.widenedInput)) {
      out = bucket.widenedOutput;
      return true;
    }
    return false;
  }

  State summarizeWithBoundedCache(const void *dagKey, const RegexDag<L> &dag,
                                  const State &input) {
    const CacheBucket *existing = nullptr;
    if (auto it = dagCache_.find(dagKey); it != dagCache_.end()) {
      existing = &it->second;
    }

    if (options_.maxExactCacheEntries == 0 || !existing ||
        existing->exactEntries.size() < options_.maxExactCacheEntries) {
      State result = summarizeDagInternal(dag, input);
      dagCache_[dagKey].exactEntries.emplace_back(input, result);
      return result;
    }

    // Cache bucket reached exact-entry cap: widen input into a reusable
    // sound summary slot so outer-loop ascension / multi-caller re-entry
    // converges instead of linearly thrashing exact entries. Never fall back
    // to domain_.top() here: unlike calls, loops have no frame rule to restore
    // loop-invariant locals/allocas/pointers from the enclosing function, and
    // domain_.widen() already preserves invariants while converging unstable
    // dimensions in 1-2 steps.
    State widenedIn = input;
    if (!existing->hasWidened) {
      State joined = input;
      for (const auto &e : existing->exactEntries) {
        joined = domain_.join(joined, e.first);
      }
      widenedIn = domain_.widen(existing->exactEntries.back().first, joined);
    } else {
      State joined = domain_.join(existing->widenedInput, input);
      widenedIn = domain_.widen(existing->widenedInput, joined);
    }

    State result = summarizeDagInternal(dag, widenedIn);
    CacheBucket &bucket = dagCache_[dagKey];
    bucket.hasWidened = true;
    bucket.widenedInput = std::move(widenedIn);
    bucket.widenedOutput = result;
    return result;
  }

  void collectBlocksFromDag(
      const RegexDag<L> &dag,
      std::unordered_set<const llvm::BasicBlock *> &blocks,
      std::unordered_set<const void *> &visitedDags) {
    if constexpr (std::is_same_v<L, Transition>) {
      if (!visitedDags.insert(static_cast<const void *>(&dag)).second) {
        return;
      }
      for (const auto &nodePtr : dag.nodes()) {
        const auto *node = nodePtr.get();
        if (!node || !node->getContent())
          continue;
        const auto &rx = node->getContent();
        if (const auto *lit =
                dynamic_cast<const lotus::pathexpressions::Literal<L> *>(
                    rx.get())) {
          const Transition &t = lit->getLetter();
          if (t.kind == TransitionKind::Edge) {
            if (t.source)
              blocks.insert(t.source);
            if (t.target)
              blocks.insert(t.target);
          }
        } else if (const auto *star =
                       dynamic_cast<const lotus::pathexpressions::Star<L> *>(
                           rx.get())) {
          const RegexDag<L> *childDag = node->getSubDag().get();
          if (!childDag && star->getInner()) {
            childDag = &starDagCache_.dagOf(star->getInner());
          }
          if (childDag) {
            collectBlocksFromDag(*childDag, blocks, visitedDags);
          }
        }
      }
    } else {
      (void)dag;
      (void)blocks;
      (void)visitedDags;
    }
  }

  unsigned computeNestedStarDepth(const RegexDag<L> &dag,
                                  std::unordered_set<const void *> &visiting) {
    const void *key = static_cast<const void *>(&dag);
    if (auto it = dagMetaCache_.find(key); it != dagMetaCache_.end()) {
      return it->second.nestedStarDepth;
    }
    if (!visiting.insert(key).second) {
      return 0;
    }
    unsigned maxChild = 0;
    for (const auto &nodePtr : dag.nodes()) {
      const auto *node = nodePtr.get();
      if (!node || !node->getContent())
        continue;
      if (const auto *star =
              dynamic_cast<const lotus::pathexpressions::Star<L> *>(
                  node->getContent().get())) {
        const RegexDag<L> *childDag = node->getSubDag().get();
        if (!childDag && star->getInner()) {
          childDag = &starDagCache_.dagOf(star->getInner());
        }
        const unsigned childDepth =
            childDag ? computeNestedStarDepth(*childDag, visiting) : 0u;
        if (1u + childDepth > maxChild) {
          maxChild = 1u + childDepth;
        }
      }
    }
    visiting.erase(key);
    dagMetaCache_[key].nestedStarDepth = maxChild;
    return maxChild;
  }

  const StarDagMeta &getOrComputeDagMeta(const RegexDag<L> &dag) {
    const void *key = static_cast<const void *>(&dag);
    auto it = dagMetaCache_.find(key);
    if (it == dagMetaCache_.end()) {
      std::unordered_set<const void *> visiting;
      (void)computeNestedStarDepth(dag, visiting);
      it = dagMetaCache_.find(key);
    }
    StarDagMeta &meta = it->second;
    if constexpr (std::is_same_v<L, Transition>) {
      if (options_.usePerLoopThresholds && !meta.thresholdsComputed &&
          meta.nestedStarDepth < 2) {
        std::unordered_set<const llvm::BasicBlock *> blocks;
        std::unordered_set<const void *> visitedDags;
        collectBlocksFromDag(dag, blocks, visitedDags);
        const llvm::DataLayout *DL = nullptr;
        for (const llvm::BasicBlock *BB : blocks) {
          if (BB && BB->getParent() && BB->getParent()->getParent()) {
            DL = &BB->getParent()->getParent()->getDataLayout();
            break;
          }
        }
        if (!blocks.empty()) {
          meta.loopThresholds = collectLoopThresholdsForBlocks(
              blocks, DL, (meta.nestedStarDepth > 0) ? 8 : 16);
        }
        meta.thresholdsComputed = true;
      }
    }
    return meta;
  }

  State summarizeDagInternal(const RegexDag<L> &dag, const State &input) {
    FullOverlay<L> full;

    const unsigned enclosingDepth = activeStarDepth_;
    struct DepthGuard {
      unsigned &d;
      explicit DepthGuard(unsigned &depth) : d(depth) { ++d; }
      ~DepthGuard() { --d; }
    } depthGuard(activeStarDepth_);

    const StarDagMeta &meta = getOrComputeDagMeta(dag);
    const unsigned nestedDepth = meta.nestedStarDepth;
    const bool hasNestedStar = nestedDepth > 0;
    const bool deeplyNested = (nestedDepth >= 2 || enclosingDepth >= 4);

    unsigned effectiveDelay =
        domain_.prefersImmediateInterpolationWidening()
            ? 0
            : options_.widenDelay;
    if (deeplyNested)
      effectiveDelay = 0;
    else if (hasNestedStar && effectiveDelay > 1)
      effectiveDelay = 1;

    const std::vector<int64_t> *activeThresholds = nullptr;
    if (!deeplyNested) {
      if (options_.usePerLoopThresholds && !meta.loopThresholds.empty()) {
        activeThresholds = &meta.loopThresholds;
      } else if (!options_.thresholds.empty()) {
        activeThresholds = &options_.thresholds;
      }
    }

    State pre = input;
    unsigned iter = 0;
    while (true) {
      if (iter >= options_.maxAscendingIterations ||
          (fixpointTimeout_ && !fixpointTimeout_())) {
        stats_.increment(PlasmaStats::Key::LOOP_WIDENING_TOP_FALLBACKS);
        return domain_.top();
      }
      stats_.increment(PlasmaStats::Key::LOOP_SUMMARIZER_FIXPOINT_ITERATIONS);
      State post = dagIpr_.interpretForSingleMarker(dag, full, pre);
      if (fluid_.shallBeAbstracted(post)) {
        post = domain_.alpha(post);
      }
      auto res = domain_.subsetEq(post, pre);
      post = res.getLhs();
      pre = res.getRhs();
      if (res.isTrueForAbstraction()) {
        break;
      }
      if (iter < effectiveDelay) {
        pre = domain_.join(pre, post);
      } else if (activeThresholds) {
        pre = domain_.widenWithThresholds(pre, post, *activeThresholds);
      } else {
        pre = domain_.widen(pre, post);
      }
      ++iter;
    }

    const unsigned effectiveNarrowIters =
        deeplyNested
            ? 0u
            : (hasNestedStar ? std::min(options_.narrowingIterations, 1u)
                             : options_.narrowingIterations);
    if (options_.enableNarrowing && domain_.supportsNarrowing() && iter > 0) {
      for (unsigned nIter = 0; nIter < effectiveNarrowIters; ++nIter) {
        if (fixpointTimeout_ && !fixpointTimeout_()) {
          break;
        }
        State bodyPost = dagIpr_.interpretForSingleMarker(dag, full, pre);
        if (fluid_.shallBeAbstracted(bodyPost)) {
          bodyPost = domain_.alpha(bodyPost);
        }
        State withEntry = domain_.join(input, bodyPost);
        State narrowed =
            activeThresholds
                ? domain_.narrowWithThresholds(pre, withEntry,
                                               *activeThresholds)
                : domain_.narrow(pre, withEntry);
        if (domain_.equal(narrowed, pre)) {
          break;
        }
        pre = std::move(narrowed);
      }
    }
    return pre;
  }

  PlasmaStats &stats_;
  const Domain &domain_;
  const IFluid<State> &fluid_;
  DagInterpreter<L, State> &dagIpr_;
  StarDagCache<L> starDagCache_;
  std::function<bool()> fixpointTimeout_;
  LoopFixpointOptions options_;
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
extern template class lotus::plasma::FixpointLoopSummarizer<
    lotus::plasma::Transition, bool>;
extern template class lotus::plasma::FixpointLoopSummarizer<
    lotus::plasma::Transition, lotus::plasma::SymAbsState>;
