//===-- Verification/Plasma/Engine/Summarizers/ReUseSupersetCallSummarizer.h
//--------===//
//
// Call summarizer that re-uses summaries when input ⊆ knownInput
//
// Uses SummaryCache per callee; reUseOrCompute: if ∃ cached (knownInput,
// summary) with leq(input, knownInput), return meet of such summaries; else
// compute and cache.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Engine/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/SummaryCache.h"
#include "Verification/Plasma/Support/PlasmaStats.h"

#include <algorithm>
#include <unordered_map>

namespace lotus {
namespace plasma {

template <typename LabelT, typename StateT>
class ReUseSupersetCallSummarizer final : public ICallSummarizer<StateT> {
public:
  using Domain = AbstractDomain<LabelT, StateT>;

  ReUseSupersetCallSummarizer(const Domain &domain,
                              ICallSummarizer<StateT> &inner)
      : domain_(domain), inner_(inner) {}

  ReUseSupersetCallSummarizer(PlasmaStats &stats, const Domain &domain,
                              ICallSummarizer<StateT> &inner)
      : stats_(&stats), domain_(domain), inner_(inner) {}

  StateT summarize(const std::string &calleeName,
                   const StateT &inputAfterCall) override {
    if (stats_) {
      stats_->start(PlasmaStats::Key::CALL_SUMMARIZER_OVERALL_TIME);
      stats_->increment(PlasmaStats::Key::CALL_SUMMARIZER_APPLICATIONS);
    }
    const StateT canonicalIn = domain_.supportsMinimize()
                                   ? domain_.minimizeState(inputAfterCall)
                                   : inputAfterCall;
    SummaryCache<StateT> &cache = perCalleeCache_[calleeName];
    const auto isReusable = [this](const StateT &a, const StateT &b) {
      auto subsetEq = domain_.subsetEq(a, b);
      return subsetEq.isTrueForAbstraction() &&
             domain_.equal(subsetEq.getRhs(), b);
    };
    auto supersets = cache.reusableEntries(canonicalIn, isReusable);
    StateT result;
    if (supersets.empty()) {
      result = inner_.summarize(calleeName, canonicalIn);
      if (domain_.supportsMinimize())
        result = domain_.minimizeState(std::move(result));
      cache.store(canonicalIn, result);
    } else if (supersets.size() == 1 || !domain_.supportsMeet()) {
      const auto exact =
          std::find_if(supersets.begin(), supersets.end(),
                       [this, &canonicalIn](const auto &entry) {
                         return domain_.equal(entry.first, canonicalIn);
                       });
      if (exact != supersets.end()) {
        result = exact->second;
      } else if (supersets.size() == 1) {
        result = supersets.front().second;
      } else {
        result = inner_.summarize(calleeName, canonicalIn);
        if (domain_.supportsMinimize())
          result = domain_.minimizeState(std::move(result));
        cache.store(canonicalIn, result);
      }
    } else {
      result = supersets.front().second;
      for (std::size_t i = 1; i < supersets.size(); ++i) {
        result = domain_.meet(result, supersets[i].second);
      }
    }
    if (stats_)
      stats_->stop(PlasmaStats::Key::CALL_SUMMARIZER_OVERALL_TIME);
    return result;
  }

private:
  PlasmaStats *stats_ = nullptr;
  const Domain &domain_;
  ICallSummarizer<StateT> &inner_;
  std::unordered_map<std::string, SummaryCache<StateT>> perCalleeCache_;
};

} // namespace plasma
} // namespace lotus

