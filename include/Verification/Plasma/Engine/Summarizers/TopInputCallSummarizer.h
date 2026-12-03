//===-- Verification/Plasma/Engine/Summarizers/TopInputCallSummarizer.h ------------===//
//
// Call summarizer that interprets callee with top input and caches
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Graphs/ProcedureResourceCache.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Graphs/ProcedureResources.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/Support/Transition.h"

#include <optional>
#include <string>
#include <unordered_map>

namespace lotus {
namespace plasma {

template <typename StateT>
class TopInputCallSummarizer final : public ICallSummarizer<StateT> {
public:
  using Domain = AbstractDomain<Transition, StateT>;

  /// Stub: always returns the given top state (e.g. for tests or
  /// intraprocedural only).
  explicit TopInputCallSummarizer(StateT topState)
      : useStub_(true), topState_(std::move(topState)) {}

  TopInputCallSummarizer(PlasmaStats &stats, const Domain &domain,
                         ProcedureResourceCache &cache,
                         DagInterpreter<Transition, StateT> &dagIpr)
      : useStub_(false), stats_(&stats), domain_(&domain), cache_(&cache),
        dagIpr_(&dagIpr) {}

  StateT summarize(const std::string &calleeName,
                   const StateT &inputAfterCall) override {
    if (useStub_) {
      (void)calleeName;
      (void)inputAfterCall;
      return *topState_;
    }
    stats_->start(PlasmaStats::Key::CALL_SUMMARIZER_OVERALL_TIME);
    stats_->increment(PlasmaStats::Key::CALL_SUMMARIZER_APPLICATIONS);

    StateT result;
    auto it = procToSummary_.find(calleeName);
    if (it != procToSummary_.end()) {
      result = it->second;
    } else {
      result = computeTopSummary(calleeName);
      procToSummary_.emplace(calleeName, result);
    }

    stats_->stop(PlasmaStats::Key::CALL_SUMMARIZER_OVERALL_TIME);
    return result;
  }

private:
  StateT computeTopSummary(const std::string &callee) {
    stats_->start(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
    stats_->increment(PlasmaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);

    const ProcedureResources &res = cache_->resourcesOf(callee);
    StateT result = dagIpr_->interpretForSingleMarker(
        res.getRegexDag(), res.getDagOverlayPathToReturn(), domain_->top());

    stats_->stop(PlasmaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
    return result;
  }

  bool useStub_ = true;
  std::optional<StateT> topState_; // stub only

  PlasmaStats *stats_ = nullptr;
  const Domain *domain_ = nullptr;
  ProcedureResourceCache *cache_ = nullptr;
  DagInterpreter<Transition, StateT> *dagIpr_ = nullptr;
  std::unordered_map<std::string, StateT> procToSummary_;
};

} // namespace plasma
} // namespace lotus

