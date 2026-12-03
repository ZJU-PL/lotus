//===-- Verification/Plasma/Domain/StatsWrapperDomain.h
//----------------------===//
//
// Domain wrapper that updates PlasmaStats.
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Support/PlasmaStats.h"

namespace lotus {
namespace plasma {

template <typename LabelT, typename StateT>
class StatsWrapperDomain final : public AbstractDomain<LabelT, StateT> {
public:
  using Label = LabelT;
  using State = StateT;
  using Domain = AbstractDomain<Label, State>;
  using SubsetEqResult = typename Domain::SubsetEqResult;
  using EqBottomResult = typename Domain::EqBottomResult;

  StatsWrapperDomain(PlasmaStats &stats, const Domain &inner)
      : stats_(stats), inner_(inner) {}

  State top() const override { return inner_.top(); }
  State bottom() const override { return inner_.bottom(); }
  bool isBottom(const State &s) const override { return inner_.isBottom(s); }
  bool isTop(const State &s) const override { return inner_.isTop(s); }
  bool isBottomLiteral(const State &s) const override {
    return inner_.isBottomLiteral(s);
  }

  bool leq(const State &a, const State &b) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_ISSUBSETEQ_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_ISSUBSETEQ_APPLICATIONS);
    bool r = inner_.leq(a, b);
    stats_.stop(PlasmaStats::Key::DOMAIN_ISSUBSETEQ_TIME);
    return r;
  }
  bool equal(const State &a, const State &b) const override {
    return inner_.equal(a, b);
  }
  SubsetEqResult subsetEq(const State &subset,
                          const State &superset) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_ISSUBSETEQ_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_ISSUBSETEQ_APPLICATIONS);
    SubsetEqResult r = inner_.subsetEq(subset, superset);
    stats_.stop(PlasmaStats::Key::DOMAIN_ISSUBSETEQ_TIME);
    return r;
  }
  State join(const State &a, const State &b) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_JOIN_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_JOIN_APPLICATIONS);
    State r = inner_.join(a, b);
    stats_.stop(PlasmaStats::Key::DOMAIN_JOIN_TIME);
    return r;
  }
  State widen(const State &prev, const State &next) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_WIDEN_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_WIDEN_APPLICATIONS);
    State r = inner_.widen(prev, next);
    stats_.stop(PlasmaStats::Key::DOMAIN_WIDEN_TIME);
    return r;
  }
  State widenWithThresholds(
      const State &prev, const State &next,
      const std::vector<int64_t> &thresholds) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_WIDEN_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_WIDEN_APPLICATIONS);
    State r = inner_.widenWithThresholds(prev, next, thresholds);
    stats_.stop(PlasmaStats::Key::DOMAIN_WIDEN_TIME);
    return r;
  }
  State narrow(const State &prev, const State &next) const override {
    return inner_.narrow(prev, next);
  }
  State narrowWithThresholds(
      const State &prev, const State &next,
      const std::vector<int64_t> &thresholds) const override {
    return inner_.narrowWithThresholds(prev, next, thresholds);
  }
  bool supportsNarrowing() const override { return inner_.supportsNarrowing(); }
  bool prefersImmediateInterpolationWidening() const override {
    return inner_.prefersImmediateInterpolationWidening();
  }
  bool supportsSplitBlockTransfer() const override {
    return inner_.supportsSplitBlockTransfer();
  }
  State meet(const State &a, const State &b) const override {
    return inner_.meet(a, b);
  }
  bool supportsMeet() const override { return inner_.supportsMeet(); }

  State alpha(const State &s) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_ALPHA_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_ALPHA_APPLICATIONS);
    State r = inner_.alpha(s);
    stats_.stop(PlasmaStats::Key::DOMAIN_ALPHA_TIME);
    return r;
  }
  bool isEqBottom(const State &s) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_ISBOTTOM_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_ISBOTTOM_APPLICATIONS);
    bool r = inner_.isEqBottom(s);
    stats_.stop(PlasmaStats::Key::DOMAIN_ISBOTTOM_TIME);
    return r;
  }
  EqBottomResult isEqBottomResult(const State &s) const override {
    stats_.start(PlasmaStats::Key::DOMAIN_ISBOTTOM_TIME);
    stats_.increment(PlasmaStats::Key::DOMAIN_ISBOTTOM_APPLICATIONS);
    EqBottomResult r = inner_.isEqBottomResult(s);
    stats_.stop(PlasmaStats::Key::DOMAIN_ISBOTTOM_TIME);
    return r;
  }

  State post(const Label &t, const State &in) const override {
    return inner_.post(t, in);
  }
  bool supportsBackwardPost() const override {
    return inner_.supportsBackwardPost();
  }
  State backwardPost(const Label &t, const State &preInvariant,
                     const State &postState) const override {
    return inner_.backwardPost(t, preInvariant, postState);
  }
  State postCall(const Label &t, const State &callerState) const override {
    return inner_.postCall(t, callerState);
  }
  State postCall(const State &callerState) const override {
    return inner_.postCall(callerState);
  }
  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    return inner_.postReturn(t, callerState, calleeSummary);
  }
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    return inner_.postReturn(callerState, calleeSummary);
  }

  bool supportsForget() const override { return inner_.supportsForget(); }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    return inner_.supportsForget() ? inner_.forgetVars(std::move(s), vars) : s;
  }
  bool supportsProject() const override { return inner_.supportsProject(); }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    return inner_.supportsProject() ? inner_.projectVars(std::move(s), keep) : s;
  }
  bool supportsRename() const override { return inner_.supportsRename(); }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    return inner_.supportsRename() ? inner_.renameVars(std::move(s), names) : s;
  }
  bool supportsExpand() const override { return inner_.supportsExpand(); }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    return inner_.supportsExpand()
               ? inner_.expandVar(std::move(s), var, newVar)
               : s;
  }
  bool supportsMinimize() const override { return inner_.supportsMinimize(); }
  State minimizeState(State s) const override {
    return inner_.supportsMinimize() ? inner_.minimizeState(std::move(s)) : s;
  }

  State forget(State s, const llvm::Value *v) const {
    return inner_.supportsForget()
               ? inner_.forgetVars(std::move(s),
                                   std::vector<const llvm::Value *>{v})
               : s;
  }
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    return forgetVars(std::move(s), vars);
  }
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    return projectVars(std::move(s), keep);
  }
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    return renameVars(std::move(s), names);
  }
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    return expandVar(std::move(s), var, newVar);
  }
  State minimize(State s) const { return minimizeState(std::move(s)); }

private:
  PlasmaStats &stats_;
  const Domain &inner_;
};

} // namespace plasma
} // namespace lotus

