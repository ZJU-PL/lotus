//===-- Verification/Plasma/Domain/Numeric/BitVector/ViewProductDomain.h ------------===//
//
// View-Product Combinator V[A1[V1], V2, C, C_A2] from TR-1789 Section 5
// (Definitions 4-5) and reduced-product operations (Section 6, Definitions 9-11).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// View-Product Combinator V[A1[V1], V2, C, C_A2] = (A1[V1] ⊕ V2)|_C ★ C_A2(V2, V1).
///
/// Supports:
/// - Explicit view-variable vocabulary V2 (`viewVars()`) owned via a shared
///   `SyntheticBitVectorVarPool`,
/// - Domain modulo view-constraint C (`A1|_C`, TR-1789 Defn. 4) enforced by
///   meeting C into the left component before semantic reduction,
/// - Principle 2 acceptability check (`C ↓_{V1} = ⊤`),
/// - Abstract-domain constructor vocabulary choice C_A2 (optionally
///   restricting the right domain strictly to V2, as in C_I(S, P) = I[S]),
/// - Weak approximation order (Defn. 9), quasi-join (Defn. 10), quasi-meet
///   (Defn. 11), and fixpoint weak semantic reduction.
template <typename LeftDomain, typename RightDomain>
class ViewProductDomain
    : public AbstractDomain<
          Transition,
          std::pair<typename LeftDomain::State, typename RightDomain::State>> {
public:
  using LeftState = typename LeftDomain::State;
  using RightState = typename RightDomain::State;
  using State = std::pair<LeftState, RightState>;
  using Reducer = std::function<void(LeftState &, RightState &)>;
  using Integrity = std::function<bool(const LeftState &, const RightState &)>;
  using ConstraintMeet = std::function<bool(LeftState &, RightState &)>;

  ViewProductDomain(
      LeftDomain left = LeftDomain(), RightDomain right = RightDomain(),
      Reducer reducer = {}, Integrity integrity = {},
      ConstraintMeet constraintMeet = {},
      std::shared_ptr<bitvector_detail::SyntheticBitVectorVarPool> viewPool =
          std::make_shared<bitvector_detail::SyntheticBitVectorVarPool>())
      : left_(std::move(left)), right_(std::move(right)),
        reducer_(std::move(reducer)), integrity_(std::move(integrity)),
        constraintMeet_(std::move(constraintMeet)),
        viewPool_(viewPool ? std::move(viewPool)
                           : std::make_shared<
                                 bitvector_detail::SyntheticBitVectorVarPool>()) {}

  void setConstraintMeet(ConstraintMeet meet) {
    constraintMeet_ = std::move(meet);
  }
  void setReducer(Reducer reducer) { reducer_ = std::move(reducer); }
  void setIntegrity(Integrity integrity) { integrity_ = std::move(integrity); }

  /// Configure the view-product parameters (V2, C, C_A2 vocabulary policy).
  void setViewConstraint(LeftState constraint,
                         std::set<const llvm::Value *> viewVars,
                         bool restrictRightToViewVars = false) {
    viewConstraint_ = std::move(constraint);
    viewVars_ = std::move(viewVars);
    restrictRightToViewVars_ = restrictRightToViewVars;
  }

  /// Conjoin an additional view-constraint `extra` for view-variable `viewVar`
  /// into C (domain modulo C).
  void addViewConstraint(const LeftState &extra, const llvm::Value *viewVar) {
    if (viewVar)
      viewVars_.insert(viewVar);
    if (!viewConstraint_)
      viewConstraint_ = extra;
    else
      viewConstraint_ = left_.meet(*viewConstraint_, extra);
  }

  void setRestrictRightToViewVars(bool restrictToViews) {
    restrictRightToViewVars_ = restrictToViews;
  }
  bool restrictRightToViewVars() const { return restrictRightToViewVars_; }

  const std::set<const llvm::Value *> &viewVars() const { return viewVars_; }
  const std::optional<LeftState> &viewConstraint() const {
    return viewConstraint_;
  }
  const std::shared_ptr<bitvector_detail::SyntheticBitVectorVarPool> &
  viewPool() const {
    return viewPool_;
  }

  /// TR-1789 Section 5 Principle 2: a view-constraint C in A1[V1 ⊎ V2] is
  /// acceptable iff projecting C onto base vocabulary V1 yields ⊤ (i.e., C
  /// does not directly constrain variables in V1).
  bool isAcceptableViewConstraint(
      const std::set<const llvm::Value *> &baseVocabulary) const {
    if (!viewConstraint_)
      return true;
    if (left_.isBottom(*viewConstraint_))
      return false;
    if (!left_.supportsProject())
      return true;
    const LeftState projected =
        left_.projectVars(*viewConstraint_, baseVocabulary);
    return left_.isTop(projected);
  }

  LeftDomain &leftDomain() { return left_; }
  RightDomain &rightDomain() { return right_; }
  const LeftDomain &leftDomain() const { return left_; }
  const RightDomain &rightDomain() const { return right_; }

  State reduce(State state) const {
    if (isBottom(state))
      return bottom();
    // Enforce domain modulo C (TR-1789 Defn. 4): A1|_C = { C ⊓ A | A ∈ A1 }.
    if (viewConstraint_) {
      state.first = left_.meet(state.first, *viewConstraint_);
      if (isBottom(state))
        return bottom();
    }
    if (constraintMeet_) {
      if (!constraintMeet_(state.first, state.second) || isBottom(state))
        return bottom();
    }
    if (reducer_) {
      for (unsigned iteration = 0; iteration < 32; ++iteration) {
        State before = state;
        reducer_(state.first, state.second);
        if (isBottom(state))
          return bottom();
        if (before == state)
          break;
      }
    }
    if (restrictRightToViewVars_ && !viewVars_.empty() &&
        right_.supportsProject()) {
      state.second = right_.projectVars(std::move(state.second), viewVars_);
      if (isBottom(state))
        return bottom();
    }
    if (integrity_ && !integrity_(state.first, state.second))
      return bottom();
    return state;
  }

  State top() const override { return reduce({left_.top(), right_.top()}); }
  State bottom() const override { return {left_.bottom(), right_.bottom()}; }
  bool isBottom(const State &s) const override {
    return left_.isBottom(s.first) || right_.isBottom(s.second);
  }
  bool isTop(const State &s) const override {
    if (isBottom(s))
      return false;
    if (!viewConstraint_ && !constraintMeet_)
      return left_.isTop(s.first) && right_.isTop(s.second);
    return leq(top(), s);
  }
  /// Weak approximation order (TR-1789 Defn. 9).
  bool leq(const State &a, const State &b) const override {
    return isBottom(a) || (!isBottom(b) && left_.leq(a.first, b.first) &&
                           right_.leq(a.second, b.second));
  }
  /// Quasi-join (TR-1789 Defn. 10).
  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    return reduce(
        {left_.join(a.first, b.first), right_.join(a.second, b.second)});
  }
  State widen(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    return reduce(
        {left_.widen(a.first, b.first), right_.widen(a.second, b.second)});
  }
  State
  widenWithThresholds(const State &a, const State &b,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    return reduce({left_.widenWithThresholds(a.first, b.first, thresholds),
                   right_.widenWithThresholds(a.second, b.second, thresholds)});
  }
  /// Quasi-meet (TR-1789 Defn. 11).
  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    return reduce(
        {left_.meet(a.first, b.first), right_.meet(a.second, b.second)});
  }
  bool supportsMeet() const override {
    return left_.supportsMeet() && right_.supportsMeet();
  }
  State narrow(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    return reduce(
        {left_.narrow(a.first, b.first), right_.narrow(a.second, b.second)});
  }
  bool supportsNarrowing() const override {
    return left_.supportsNarrowing() || right_.supportsNarrowing();
  }
  State assumeCondition(const State &input, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(input) || !condition)
      return input;
    return reduce(
        {bitvector_detail::assumeConditionIfSupported(left_, input.first,
                                                      condition, truthy),
         bitvector_detail::assumeConditionIfSupported(right_, input.second,
                                                      condition, truthy)});
  }
  State post(const Transition &t, const State &s) const override {
    if (isBottom(s))
      return bottom();
    return reduce({left_.post(t, s.first), right_.post(t, s.second)});
  }
  State postCall(const Transition &t, const State &s) const override {
    if (isBottom(s))
      return bottom();
    return reduce({left_.postCall(t, s.first), right_.postCall(t, s.second)});
  }
  State postCall(const State &s) const override {
    if (isBottom(s))
      return bottom();
    const AbstractDomain<Transition, LeftState> &leftRef = left_;
    const AbstractDomain<Transition, RightState> &rightRef = right_;
    return reduce({leftRef.postCall(s.first), rightRef.postCall(s.second)});
  }
  State postReturn(const Transition &t, const State &caller,
                   const State &summary) const override {
    if (isBottom(caller) || isBottom(summary))
      return bottom();
    return reduce({left_.postReturn(t, caller.first, summary.first),
                   right_.postReturn(t, caller.second, summary.second)});
  }
  State postReturn(const State &caller, const State &summary) const override {
    if (isBottom(caller) || isBottom(summary))
      return bottom();
    const AbstractDomain<Transition, LeftState> &leftRef = left_;
    const AbstractDomain<Transition, RightState> &rightRef = right_;
    return reduce({leftRef.postReturn(caller.first, summary.first),
                   rightRef.postReturn(caller.second, summary.second)});
  }
  bool supportsBackwardPost() const override {
    return left_.supportsBackwardPost() || right_.supportsBackwardPost();
  }
  State backwardPost(const Transition &t, const State &pre,
                     const State &postState) const override {
    return reduce({left_.backwardPost(t, pre.first, postState.first),
                   right_.backwardPost(t, pre.second, postState.second)});
  }
  bool supportsForget() const override {
    return left_.supportsForget() || right_.supportsForget();
  }
  State
  forgetVars(State s,
             const std::vector<const llvm::Value *> &values) const override {
    if (left_.supportsForget())
      s.first = left_.forgetVars(std::move(s.first), values);
    if (right_.supportsForget())
      s.second = right_.forgetVars(std::move(s.second), values);
    return reduce(std::move(s));
  }
  bool supportsProject() const override {
    return left_.supportsProject() || right_.supportsProject();
  }
  State
  projectVars(State s,
              const std::set<const llvm::Value *> &values) const override {
    if (left_.supportsProject())
      s.first = left_.projectVars(std::move(s.first), values);
    if (right_.supportsProject())
      s.second = right_.projectVars(std::move(s.second), values);
    // Do not re-inject dropped view variables if projection explicitly
    // projected onto a vocabulary disjoint from viewVars_.
    if (isBottom(s))
      return bottom();
    return s;
  }
  bool supportsRename() const override {
    return left_.supportsRename() || right_.supportsRename();
  }
  State renameVars(State s,
                   const std::map<const llvm::Value *, const llvm::Value *>
                       &names) const override {
    if (left_.supportsRename())
      s.first = left_.renameVars(std::move(s.first), names);
    if (right_.supportsRename())
      s.second = right_.renameVars(std::move(s.second), names);
    return reduce(std::move(s));
  }
  void print(llvm::raw_ostream &out, const State &s) const {
    out << "left:\n";
    bitvector_detail::printDomainState(left_, s.first, out);
    out << "right:\n";
    bitvector_detail::printDomainState(right_, s.second, out);
  }

protected:
  LeftDomain left_;
  RightDomain right_;
  Reducer reducer_;
  Integrity integrity_;
  ConstraintMeet constraintMeet_;
  std::set<const llvm::Value *> viewVars_;
  std::optional<LeftState> viewConstraint_;
  bool restrictRightToViewVars_ = false;
  std::shared_ptr<bitvector_detail::SyntheticBitVectorVarPool> viewPool_;
};

} // namespace plasma
} // namespace lotus
