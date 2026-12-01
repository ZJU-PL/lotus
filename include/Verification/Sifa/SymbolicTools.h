//===-- Verification/Sifa/SymbolicTools.h
//----------------------------------===//
//
// Facade for domain operations.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Statistics/SifaStats.h"

namespace lotus {
namespace sifa {

/// Facade delegating to AbstractDomain.
/// Provides top(), bottom(), post(t,input), postCall(t,input),
/// postReturn(t,caller,summary),
/// isBottomLiteral(state). Optionally records SifaStats for TOOLS_POST_* keys.
template <typename LabelT, typename StateT> class SymbolicTools {
public:
  using Domain = AbstractDomain<LabelT, StateT>;
  using State = StateT;
  using Label = LabelT;

  explicit SymbolicTools(Domain &domain, SifaStats *stats = nullptr)
      : domain_(domain), stats_(stats) {}

  State top() const { return domain_.top(); }
  State bottom() const { return domain_.bottom(); }

  State post(const Label &t, const State &input) const {
    if (stats_) {
      stats_->start(SifaStats::Key::TOOLS_POST_TIME);
      stats_->increment(SifaStats::Key::TOOLS_POST_APPLICATIONS);
    }
    State r = domain_.post(t, input);
    if (stats_)
      stats_->stop(SifaStats::Key::TOOLS_POST_TIME);
    return r;
  }

  /// State after entering call.
  State postCall(const Label &t, const State &input) const {
    if (stats_) {
      stats_->start(SifaStats::Key::TOOLS_POST_CALL_TIME);
      stats_->increment(SifaStats::Key::TOOLS_POST_CALL_APPLICATIONS);
    }
    State r = domain_.postCall(t, input);
    if (stats_)
      stats_->stop(SifaStats::Key::TOOLS_POST_CALL_TIME);
    return r;
  }

  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const {
    if (stats_) {
      stats_->start(SifaStats::Key::TOOLS_POST_RETURN_TIME);
      stats_->increment(SifaStats::Key::TOOLS_POST_RETURN_APPLICATIONS);
    }
    State r = domain_.postReturn(t, callerState, calleeSummary);
    if (stats_)
      stats_->stop(SifaStats::Key::TOOLS_POST_RETURN_TIME);
    return r;
  }

  bool isBottomLiteral(const State &s) const {
    return domain_.isBottomLiteral(s);
  }

  Domain &getDomain() { return domain_; }
  const Domain &getDomain() const { return domain_; }

private:
  Domain &domain_;
  SifaStats *stats_ = nullptr;
};

} // namespace sifa
} // namespace lotus

