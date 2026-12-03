//===-- Verification/Plasma/Domain/CompoundDomain.h -------------------------===//
//
// Product of multiple domains.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"

#include <tuple>
#include <utility>

namespace lotus {
namespace plasma {

template <typename LabelT, typename State1, typename State2>
class CompoundDomain final
    : public AbstractDomain<LabelT, std::pair<State1, State2>> {
public:
  using Label = LabelT;
  using State = std::pair<State1, State2>;
  using Domain1 = AbstractDomain<Label, State1>;
  using Domain2 = AbstractDomain<Label, State2>;

  CompoundDomain(const Domain1 &d1, const Domain2 &d2) : d1_(d1), d2_(d2) {}

  State top() const override { return {d1_.top(), d2_.top()}; }
  State bottom() const override { return {d1_.bottom(), d2_.bottom()}; }
  bool isBottom(const State &s) const override {
    return d1_.isBottom(s.first) || d2_.isBottom(s.second);
  }
  bool isTop(const State &s) const override {
    return d1_.isTop(s.first) && d2_.isTop(s.second);
  }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return d1_.leq(a.first, b.first) && d2_.leq(a.second, b.second);
  }
  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    return {d1_.join(a.first, b.first), d2_.join(a.second, b.second)};
  }
  State widen(const State &prev, const State &next) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {d1_.widen(prev.first, next.first),
            d2_.widen(prev.second, next.second)};
  }
  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {d1_.widenWithThresholds(prev.first, next.first, thresholds),
            d2_.widenWithThresholds(prev.second, next.second, thresholds)};
  }
  State narrow(const State &prev, const State &next) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return {d1_.narrow(prev.first, next.first),
            d2_.narrow(prev.second, next.second)};
  }
  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return {d1_.narrowWithThresholds(prev.first, next.first, thresholds),
            d2_.narrowWithThresholds(prev.second, next.second, thresholds)};
  }
  bool supportsNarrowing() const override {
    return d1_.supportsNarrowing() || d2_.supportsNarrowing();
  }
  bool prefersImmediateInterpolationWidening() const override {
    return d1_.prefersImmediateInterpolationWidening() ||
           d2_.prefersImmediateInterpolationWidening();
  }
  bool supportsSplitBlockTransfer() const override {
    return d1_.supportsSplitBlockTransfer() && d2_.supportsSplitBlockTransfer();
  }
  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    return {d1_.meet(a.first, b.first), d2_.meet(a.second, b.second)};
  }
  bool supportsMeet() const override {
    return d1_.supportsMeet() && d2_.supportsMeet();
  }

  State alpha(const State &s) const override {
    if (isBottom(s))
      return bottom();
    return {d1_.alpha(s.first), d2_.alpha(s.second)};
  }
  bool isEqBottom(const State &s) const override {
    return d1_.isEqBottom(s.first) || d2_.isEqBottom(s.second);
  }

  State post(const Label &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    return {d1_.post(t, in.first), d2_.post(t, in.second)};
  }
  bool supportsBackwardPost() const override {
    return d1_.supportsBackwardPost() || d2_.supportsBackwardPost();
  }
  State backwardPost(const Label &t, const State &preInvariant,
                     const State &postState) const override {
    if (isBottom(preInvariant) || isBottom(postState))
      return bottom();
    return {d1_.backwardPost(t, preInvariant.first, postState.first),
            d2_.backwardPost(t, preInvariant.second, postState.second)};
  }
  State postCall(const Label &t, const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    return {d1_.postCall(t, callerState.first),
            d2_.postCall(t, callerState.second)};
  }
  State postCall(const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    return {d1_.postCall(callerState.first), d2_.postCall(callerState.second)};
  }
  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    return {d1_.postReturn(t, callerState.first, calleeSummary.first),
            d2_.postReturn(t, callerState.second, calleeSummary.second)};
  }
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    return {d1_.postReturn(callerState.first, calleeSummary.first),
            d2_.postReturn(callerState.second, calleeSummary.second)};
  }

  bool supportsForget() const override {
    return d1_.supportsForget() || d2_.supportsForget();
  }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    if (isBottom(s))
      return bottom();
    State r{d1_.supportsForget() ? d1_.forgetVars(std::move(s.first), vars)
                                 : std::move(s.first),
            d2_.supportsForget() ? d2_.forgetVars(std::move(s.second), vars)
                                 : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }
  bool supportsProject() const override {
    return d1_.supportsProject() || d2_.supportsProject();
  }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    if (isBottom(s))
      return bottom();
    State r{d1_.supportsProject() ? d1_.projectVars(std::move(s.first), keep)
                                  : std::move(s.first),
            d2_.supportsProject() ? d2_.projectVars(std::move(s.second), keep)
                                  : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }
  bool supportsRename() const override {
    return d1_.supportsRename() || d2_.supportsRename();
  }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    if (isBottom(s))
      return bottom();
    State r{d1_.supportsRename() ? d1_.renameVars(std::move(s.first), names)
                                 : std::move(s.first),
            d2_.supportsRename() ? d2_.renameVars(std::move(s.second), names)
                                 : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }
  bool supportsExpand() const override {
    return d1_.supportsExpand() || d2_.supportsExpand();
  }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    if (isBottom(s))
      return bottom();
    State r{d1_.supportsExpand() ? d1_.expandVar(std::move(s.first), var, newVar)
                                 : std::move(s.first),
            d2_.supportsExpand()
                ? d2_.expandVar(std::move(s.second), var, newVar)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }
  bool supportsMinimize() const override {
    return d1_.supportsMinimize() || d2_.supportsMinimize();
  }
  State minimizeState(State s) const override {
    if (isBottom(s))
      return bottom();
    State r{d1_.supportsMinimize() ? d1_.minimizeState(std::move(s.first))
                                   : std::move(s.first),
            d2_.supportsMinimize() ? d2_.minimizeState(std::move(s.second))
                                   : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }

  State forget(State s, const llvm::Value *v) const {
    return forgetVars(std::move(s), std::vector<const llvm::Value *>{v});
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
  const Domain1 &d1_;
  const Domain2 &d2_;
};

} // namespace plasma
} // namespace lotus
