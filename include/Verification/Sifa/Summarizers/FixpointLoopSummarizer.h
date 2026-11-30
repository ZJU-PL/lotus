//===-- Verification/Sifa/Summarizers/FixpointLoopSummarizer.h ------------===//
//
// Loop summarization operator (ported from Ultimate Sifa).
//
// Paper (TACAS 2020 "Ultimate Taipan..."): computes a summary for the
// Kleene-star operator of regular expressions by fixpoint iteration; nested
// loops resolved by recursively inserting summaries. "Our current
// implementation does this by computing a fixpoint and resolving nested loops
// by recursively inserting summaries."
//
// Summarizes (inner)* by iterating:
//   pre := input
//   post := interpret(inner, pre)
//   until post ⊑ pre (using subsetEq for possibly altered states), then return
//   pre.
// Ultimate-aligned: cache (Star, input)->result, fixpoint iteration timeout.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/Caches/StarDagCache.h"
#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Fluid/IFluid.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/RegexDag/FullOverlay.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Summarizers/ILoopSummarizer.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <tuple>
#include <vector>

namespace lotus {
namespace sifa {

struct LoopFixpointOptions {
  unsigned widenDelay = 2;
  // Resource bound, shared by regex and WTO. Exhaustion soundly yields top.
  unsigned maxAscendingIterations = 256;
  bool enableNarrowing = true;
  unsigned narrowingIterations = 2;
  std::vector<int64_t> thresholds;
};

template <typename L, typename StateT>
class FixpointLoopSummarizer final : public ILoopSummarizer<L, StateT> {
public:
  using State = StateT;
  using Domain = AbstractDomain<L, State>;
  using RegexRef = lotus::pathexpressions::RegexRef<L>;

  /// \p fixpointTimeout: optional; when set, called each fixpoint iteration;
  /// return false to stop and use domain.top() as summary (Ultimate
  /// mFixpointIterationTimeout).
  FixpointLoopSummarizer(SifaStats &stats, const Domain &domain,
                         const IFluid<State> &fluid,
                         DagInterpreter<L, State> &dagIpr,
                         std::function<bool()> fixpointTimeout = nullptr,
                         LoopFixpointOptions options = {})
      : stats_(stats), domain_(domain), fluid_(fluid), dagIpr_(dagIpr),
        starDagCache_(stats), fixpointTimeout_(std::move(fixpointTimeout)),
        options_(std::move(options)) {}

  State summarize(const lotus::pathexpressions::Star<L> &star,
                  const State &input) override {
    stats_.start(SifaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
    stats_.increment(SifaStats::Key::LOOP_SUMMARIZER_APPLICATIONS);

    const void *innerKey = star.getInner() ? star.getInner().get() : nullptr;
    State cached;
    if (lookupCache(cache_, innerKey, input, cached)) {
      stats_.stop(SifaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
      return cached;
    }

    stats_.increment(SifaStats::Key::LOOP_SUMMARIZER_CACHE_MISSES);
    stats_.start(SifaStats::Key::LOOP_SUMMARIZER_NEW_COMPUTATION_TIME);
    State result = summarizeInternal(star.getInner(), input);
    putCache(cache_, innerKey, input, result);
    stats_.stop(SifaStats::Key::LOOP_SUMMARIZER_NEW_COMPUTATION_TIME);
    stats_.stop(SifaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
    return result;
  }

  State summarize(const lotus::pathexpressions::Star<L> &star,
                  const RegexDag<L> *prebuiltDag, const State &input) override {
    if (!prebuiltDag) {
      return summarize(star, input);
    }
    stats_.start(SifaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
    stats_.increment(SifaStats::Key::LOOP_SUMMARIZER_APPLICATIONS);

    const void *dagKey = static_cast<const void *>(prebuiltDag);
    State cached;
    if (lookupCache(dagCache_, dagKey, input, cached)) {
      stats_.stop(SifaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
      return cached;
    }

    stats_.increment(SifaStats::Key::LOOP_SUMMARIZER_CACHE_MISSES);
    stats_.start(SifaStats::Key::LOOP_SUMMARIZER_NEW_COMPUTATION_TIME);
    State result = summarizeDagInternal(*prebuiltDag, input);
    putCache(dagCache_, dagKey, input, result);
    stats_.stop(SifaStats::Key::LOOP_SUMMARIZER_NEW_COMPUTATION_TIME);
    stats_.stop(SifaStats::Key::LOOP_SUMMARIZER_OVERALL_TIME);
    return result;
  }

private:
  using CacheMap =
      std::unordered_map<const void *, std::vector<std::pair<State, State>>>;

  // Per-inner-regex cache: map from inner regex pointer to list of (input,
  // result) pairs. Using an unordered_map keyed by the inner regex pointer
  // avoids scanning all entries for every lookup; the per-key list is still
  // scanned linearly but is typically tiny (one entry per distinct input state
  // for that loop body).
  CacheMap cache_;
  CacheMap dagCache_;

  bool lookupCache(const CacheMap &map, const void *key, const State &input,
                   State &out) const {
    auto it = map.find(key);
    if (it == map.end())
      return false;
    for (const auto &e : it->second) {
      if (domain_.equal(e.first, input)) {
        out = e.second;
        return true;
      }
    }
    return false;
  }
  static void putCache(CacheMap &map, const void *key, const State &input,
                       const State &result) {
    map[key].emplace_back(input, result);
  }

  State summarizeInternal(const RegexRef &inner, const State &input) {
    const auto &dag = starDagCache_.dagOf(inner);
    return summarizeDagInternal(dag, input);
  }

  State summarizeDagInternal(const RegexDag<L> &dag, const State &input) {
    FullOverlay<L> full;

    State pre = input;
    unsigned iter = 0;
    const unsigned effectiveDelay =
        domain_.prefersImmediateInterpolationWidening() ? 0
                                                        : options_.widenDelay;
    while (true) {
      if (iter >= options_.maxAscendingIterations ||
          (fixpointTimeout_ && !fixpointTimeout_())) {
        stats_.increment(SifaStats::Key::LOOP_WIDENING_TOP_FALLBACKS);
        return domain_.top();
      }
      stats_.increment(SifaStats::Key::LOOP_SUMMARIZER_FIXPOINT_ITERATIONS);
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
      } else if (!options_.thresholds.empty()) {
        pre = domain_.widenWithThresholds(pre, post, options_.thresholds);
      } else {
        pre = domain_.widen(pre, post);
      }
      ++iter;
    }

    if (options_.enableNarrowing && domain_.supportsNarrowing() && iter > 0) {
      for (unsigned nIter = 0; nIter < options_.narrowingIterations; ++nIter) {
        if (fixpointTimeout_ && !fixpointTimeout_()) {
          break;
        }
        State bodyPost = dagIpr_.interpretForSingleMarker(dag, full, pre);
        if (fluid_.shallBeAbstracted(bodyPost)) {
          bodyPost = domain_.alpha(bodyPost);
        }
        State withEntry = domain_.join(input, bodyPost);
        State narrowed = domain_.narrow(pre, withEntry);
        if (domain_.equal(narrowed, pre)) {
          break;
        }
        pre = std::move(narrowed);
      }
    }
    return pre;
  }

  SifaStats &stats_;
  const Domain &domain_;
  const IFluid<State> &fluid_;
  DagInterpreter<L, State> &dagIpr_;
  StarDagCache<L> starDagCache_;
  std::function<bool()> fixpointTimeout_;
  LoopFixpointOptions options_;
};

} // namespace sifa
} // namespace lotus

#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/SifaSymAbs.h"
extern template class lotus::sifa::FixpointLoopSummarizer<
    lotus::sifa::Transition, bool>;
extern template class lotus::sifa::FixpointLoopSummarizer<
    lotus::sifa::Transition, lotus::sifa::SymAbsState>;
