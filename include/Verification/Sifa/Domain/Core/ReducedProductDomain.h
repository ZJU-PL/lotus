//===-- Verification/Sifa/Domain/Core/ReducedProductDomain.h --------------===//
//
// Generic policy-driven ReducedDomainProduct (modeled on Crab's
// reduced_numerical_domain_product2) and built-in machine-integer reduction
// policies for Sifa abstract domains.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/Value.h"

#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Sifa/Domain/Numeric/GaugeDomain.h"
#include "Verification/Sifa/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Sifa/Domain/Numeric/OctagonDomain.h"
#include "Verification/Sifa/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Sifa/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Sifa/Domain/Primitives/IntervalValue.h"
#include "Verification/Sifa/Domain/Primitives/MachineInteger.h"
#include "Verification/Sifa/Domain/Primitives/PointerAbstractValue.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace sifa {

/// Status returned by ReducedDomainProduct reduction fixpoint iterations.
enum class ReducedProductStatus {
  FixedPoint,
  Bottom,
  BudgetExhausted,
};

/// Result metadata for ReducedDomainProduct::reduceWithStatus.
struct ReducedProductReductionResult {
  ReducedProductStatus status = ReducedProductStatus::FixedPoint;
  std::size_t steps = 0;
};

namespace reduced_product_detail {

//--- C++17 SFINAE detection traits -------------------------------------------

template <typename D, typename = void>
struct HasTrackedVariables : std::false_type {};
template <typename D>
struct HasTrackedVariables<
    D, std::void_t<decltype(D::trackedVariables(
           std::declval<const typename D::State &>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryInterval : std::false_type {};
template <typename D>
struct HasQueryInterval<
    D, std::void_t<decltype(D::queryInterval(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryPointer : std::false_type {};
template <typename D>
struct HasQueryPointer<
    D, std::void_t<decltype(D::queryPointer(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const HeapRegionOracle *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasAssumeCondition : std::false_type {};
template <typename D>
struct HasAssumeCondition<
    D, std::void_t<decltype(std::declval<const D &>().assumeCondition(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename D, typename LabelT, typename = void>
struct HasBackwardPost : std::false_type {};
template <typename D, typename LabelT>
struct HasBackwardPost<
    D, LabelT,
    std::void_t<decltype(std::declval<const D &>().backwardPost(
        std::declval<const LabelT &>(),
        std::declval<const typename D::State &>()))>> : std::true_type {};

template <typename S, typename = void> struct HasSetBottom : std::false_type {};
template <typename S>
struct HasSetBottom<S, std::void_t<decltype(std::declval<S &>().setBottom(
                           std::declval<bool>()))>> : std::true_type {};

template <typename S> void markBottomIfPossible(S &s) {
  if constexpr (HasSetBottom<S>::value) {
    s.setBottom(true);
  }
}

template <typename S1, typename S2>
void markBottomIfPossible(std::pair<S1, S2> &p) {
  markBottomIfPossible(p.first);
  markBottomIfPossible(p.second);
}

inline bool isTrackedIntVar(const llvm::Value *v) {
  return v != nullptr && !llvm::isa<llvm::Constant>(v) &&
         v->getType()->isIntegerTy() &&
         v->getType()->getIntegerBitWidth() >= 1 &&
         v->getType()->getIntegerBitWidth() <= 64;
}

inline bool isOctagonBottom(const OctagonState &s) {
  return s.isBottom() || s.hasNegativeSelfLoop();
}

inline bool isPackedOctagonBottom(const PackedOctagonState &s) {
  return s.isBottom() || s.hasAnyNegativeSelfLoop();
}

/// Deterministic bounded worklist over tracked integer variables.
struct VarWorklist {
  std::deque<const llvm::Value *> queue;
  std::set<const llvm::Value *, std::less<const llvm::Value *>> inQueue;

  void push(const llvm::Value *v) {
    if (!isTrackedIntVar(v))
      return;
    if (inQueue.insert(v).second)
      queue.push_back(v);
  }

  template <typename Range> void pushAll(const Range &vars) {
    std::set<const llvm::Value *, std::less<const llvm::Value *>> ordered;
    for (const llvm::Value *v : vars) {
      if (isTrackedIntVar(v))
        ordered.insert(v);
    }
    for (const llvm::Value *v : ordered)
      push(v);
  }

  bool empty() const { return queue.empty(); }

  const llvm::Value *pop() {
    const llvm::Value *v = queue.front();
    queue.pop_front();
    inQueue.erase(v);
    return v;
  }
};

/// Re-enqueue every Octagon-tracked variable whose interval tightened since
/// the last snapshot (propagating transitive DBM closure changes).
inline void enqueueChangedOctagonVars(
    const OctagonState &oct,
    std::unordered_map<const llvm::Value *, Interval> &cachedIv,
    VarWorklist &worklist) {
  for (const llvm::Value *u : OctagonDomain::trackedVariables(oct)) {
    if (!isTrackedIntVar(u))
      continue;
    const Interval cur = OctagonDomain::queryInterval(oct, u);
    auto it = cachedIv.find(u);
    if (it == cachedIv.end() || !(it->second == cur)) {
      cachedIv[u] = cur;
      worklist.push(u);
    }
  }
}

/// Re-enqueue only variables in `v`'s relational pack whose interval tightened
/// after refining `v` in `PackedOctagonState` (O(|pack|) instead of O(N)).
inline void enqueueChangedPackedOctagonVars(
    const PackedOctagonState &po, const llvm::Value *v,
    std::unordered_map<const llvm::Value *, Interval> &cachedIv,
    VarWorklist &worklist) {
  auto packId = po.packs().findPackId(v);
  if (!packId)
    return;
  auto vars = po.packs().packVars(*packId);
  if (!vars)
    return;
  for (const llvm::Value *u : *vars) {
    if (!isTrackedIntVar(u))
      continue;
    const Interval cur = PackedOctagonDomain::queryInterval(po, u);
    auto it = cachedIv.find(u);
    if (it == cachedIv.end() || !(it->second == cur)) {
      cachedIv[u] = cur;
      worklist.push(u);
    }
  }
}

/// Re-enqueue every Gauge-tracked variable referencing any counter whose bound
/// changed between \p beforeCounters and `gauge.counterBounds()`.
inline void enqueueChangedGaugeCounterVars(
    const GaugeState &gauge,
    const std::map<uintptr_t, Interval> &beforeCounters,
    VarWorklist &worklist) {
  std::set<uintptr_t> changedCounters;
  for (const auto &kv : gauge.counterBounds()) {
    auto it = beforeCounters.find(kv.first);
    if (it == beforeCounters.end() || !(it->second == kv.second))
      changedCounters.insert(kv.first);
  }
  if (changedCounters.empty())
    return;
  for (const auto &kv : gauge.values()) {
    bool depends = false;
    for (const auto &t : kv.second.lb.coeffs) {
      if (changedCounters.count(t.first)) {
        depends = true;
        break;
      }
    }
    if (!depends) {
      for (const auto &t : kv.second.ub.coeffs) {
        if (changedCounters.count(t.first)) {
          depends = true;
          break;
        }
      }
    }
    if (depends)
      worklist.push(kv.first);
  }
}

} // namespace reduced_product_detail

//===----------------------------------------------------------------------===//
// Generic Policy-Driven ReducedDomainProduct
//===----------------------------------------------------------------------===//

/// Generic policy-driven reduced product of two Sifa AbstractDomains.
///
/// Modeled on Crab's `reduced_numerical_domain_product2`:
/// - `join`, `meet`, `narrow`, `narrowWithThresholds`, `post`, `postCall`,
///   `postReturn`, and `assumeCondition` apply `ReductionPolicyT` after
///   component-wise operations.
/// - `widen` and `widenWithThresholds` intentionally SKIP reduction to
///   guarantee ascending-chain termination.
/// - Bottom is canonicalized across both components whenever either component
///   becomes bottom.
template <typename LabelT, typename Domain1T, typename Domain2T,
          typename ReductionPolicyT>
class ReducedDomainProduct final
    : public AbstractDomain<
          LabelT,
          std::pair<typename Domain1T::State, typename Domain2T::State>> {
public:
  using Label = LabelT;
  using Domain1 = Domain1T;
  using Domain2 = Domain2T;
  using Policy = ReductionPolicyT;
  using State1 = typename Domain1T::State;
  using State2 = typename Domain2T::State;
  using State = std::pair<State1, State2>;
  using ReductionStatus = ReducedProductStatus;
  using ReductionResult = ReducedProductReductionResult;

  static constexpr std::size_t kDefaultReductionBudget = 4096;

  /// Borrow existing domain instances (zero-overhead reference binding).
  ReducedDomainProduct(const Domain1T &d1, const Domain2T &d2,
                       ReductionPolicyT policy = ReductionPolicyT{})
      : d1_(&d1), d2_(&d2), policy_(std::move(policy)) {}

  /// Default-construct owning domain instances when both domains are
  /// default-constructible.
  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<std::is_default_constructible_v<D1> &&
                                 std::is_default_constructible_v<D2>,
                             int> = 0>
  explicit ReducedDomainProduct(ReductionPolicyT policy = ReductionPolicyT{})
      : owned1_(std::in_place), owned2_(std::in_place), d1_(&*owned1_),
        d2_(&*owned2_), policy_(std::move(policy)) {}

  ReducedDomainProduct(const ReducedDomainProduct &other)
      : owned1_(other.owned1_), owned2_(other.owned2_),
        d1_(owned1_ ? &*owned1_ : other.d1_),
        d2_(owned2_ ? &*owned2_ : other.d2_), policy_(other.policy_) {}

  ReducedDomainProduct(ReducedDomainProduct &&other) noexcept(
      std::is_nothrow_move_constructible_v<std::optional<Domain1T>> &&
      std::is_nothrow_move_constructible_v<std::optional<Domain2T>> &&
      std::is_nothrow_move_constructible_v<ReductionPolicyT>)
      : owned1_(std::move(other.owned1_)), owned2_(std::move(other.owned2_)),
        d1_(owned1_ ? &*owned1_ : other.d1_),
        d2_(owned2_ ? &*owned2_ : other.d2_),
        policy_(std::move(other.policy_)) {}

  ReducedDomainProduct &operator=(const ReducedDomainProduct &other) {
    if (this != &other) {
      owned1_ = other.owned1_;
      owned2_ = other.owned2_;
      d1_ = owned1_ ? &*owned1_ : other.d1_;
      d2_ = owned2_ ? &*owned2_ : other.d2_;
      policy_ = other.policy_;
    }
    return *this;
  }

  ReducedDomainProduct &operator=(ReducedDomainProduct &&other) noexcept(
      std::is_nothrow_move_assignable_v<std::optional<Domain1T>> &&
      std::is_nothrow_move_assignable_v<std::optional<Domain2T>> &&
      std::is_nothrow_move_assignable_v<ReductionPolicyT>) {
    if (this != &other) {
      owned1_ = std::move(other.owned1_);
      owned2_ = std::move(other.owned2_);
      d1_ = owned1_ ? &*owned1_ : other.d1_;
      d2_ = owned2_ ? &*owned2_ : other.d2_;
      policy_ = std::move(other.policy_);
    }
    return *this;
  }

  const Domain1T &firstDomain() const { return *d1_; }
  const Domain2T &secondDomain() const { return *d2_; }
  const ReductionPolicyT &policy() const { return policy_; }

  //--- Reduction interface ---------------------------------------------------

  ReductionResult
  reduceWithStatus(State &s,
                   std::size_t maxSteps = kDefaultReductionBudget) const {
    if (isBottom(s)) {
      s = bottom();
      return {ReductionStatus::Bottom, 0};
    }
    ReductionResult res = policy_.reduce(s.first, s.second, maxSteps);
    if (res.status == ReductionStatus::Bottom || isBottom(s)) {
      s = bottom();
      res.status = ReductionStatus::Bottom;
    }
    return res;
  }

  void reduce(State &s) const { (void)reduceWithStatus(s); }

  State reduced(State s) const {
    reduce(s);
    return s;
  }

  //--- AbstractDomain lattice operations -------------------------------------

  State top() const override { return {d1_->top(), d2_->top()}; }
  State bottom() const override { return {d1_->bottom(), d2_->bottom()}; }

  bool isBottom(const State &s) const override {
    return d1_->isBottom(s.first) || d2_->isBottom(s.second);
  }

  bool isTop(const State &s) const override {
    return !isBottom(s) && d1_->isTop(s.first) && d2_->isTop(s.second);
  }

  bool isEqBottom(const State &s) const override {
    return d1_->isEqBottom(s.first) || d2_->isEqBottom(s.second);
  }

  State alpha(const State &s) const override {
    if (isBottom(s))
      return bottom();
    return {d1_->alpha(s.first), d2_->alpha(s.second)};
  }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return d1_->leq(a.first, b.first) && d2_->leq(a.second, b.second);
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a)) {
      State r = b;
      reduce(r);
      return r;
    }
    if (isBottom(b)) {
      State r = a;
      reduce(r);
      return r;
    }
    State r{d1_->join(a.first, b.first), d2_->join(a.second, b.second)};
    reduce(r);
    return r;
  }

  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    State r{d1_->meet(a.first, b.first), d2_->meet(a.second, b.second)};
    reduce(r);
    return r;
  }

  bool supportsMeet() const override {
    return d1_->supportsMeet() && d2_->supportsMeet();
  }

  /// Widening intentionally skips `reduce()` to guarantee ascending-chain
  /// termination.
  State widen(const State &prev, const State &next) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {d1_->widen(prev.first, next.first),
            d2_->widen(prev.second, next.second)};
  }

  /// Threshold widening intentionally skips `reduce()` to guarantee
  /// ascending-chain termination.
  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {d1_->widenWithThresholds(prev.first, next.first, thresholds),
            d2_->widenWithThresholds(prev.second, next.second, thresholds)};
  }

  State narrow(const State &prev, const State &next) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    State r{d1_->narrow(prev.first, next.first),
            d2_->narrow(prev.second, next.second)};
    reduce(r);
    return r;
  }

  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    State r{d1_->narrowWithThresholds(prev.first, next.first, thresholds),
            d2_->narrowWithThresholds(prev.second, next.second, thresholds)};
    reduce(r);
    return r;
  }

  bool supportsNarrowing() const override {
    return d1_->supportsNarrowing() || d2_->supportsNarrowing();
  }

  bool prefersImmediateInterpolationWidening() const override {
    return d1_->prefersImmediateInterpolationWidening() ||
           d2_->prefersImmediateInterpolationWidening();
  }

  bool supportsSplitBlockTransfer() const override {
    return d1_->supportsSplitBlockTransfer() &&
           d2_->supportsSplitBlockTransfer();
  }

  //--- Transfer operations ---------------------------------------------------

  State post(const Label &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    State r{d1_->post(t, in.first), d2_->post(t, in.second)};
    reduce(r);
    return r;
  }

  State postCall(const Label &t, const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    State r{d1_->postCall(t, callerState.first),
            d2_->postCall(t, callerState.second)};
    reduce(r);
    return r;
  }

  State postCall(const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    State r{static_cast<const AbstractDomain<Label, State1> *>(d1_)->postCall(
                callerState.first),
            static_cast<const AbstractDomain<Label, State2> *>(d2_)->postCall(
                callerState.second)};
    reduce(r);
    return r;
  }

  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    State r{d1_->postReturn(t, callerState.first, calleeSummary.first),
            d2_->postReturn(t, callerState.second, calleeSummary.second)};
    reduce(r);
    return r;
  }

  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    State r{
        static_cast<const AbstractDomain<Label, State1> *>(d1_)->postReturn(
            callerState.first, calleeSummary.first),
        static_cast<const AbstractDomain<Label, State2> *>(d2_)->postReturn(
            callerState.second, calleeSummary.second)};
    reduce(r);
    return r;
  }

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(in))
      return bottom();
    State1 s1 = in.first;
    State2 s2 = in.second;
    if constexpr (reduced_product_detail::HasAssumeCondition<Domain1T>::value)
      s1 = d1_->assumeCondition(in.first, condition, truthy);
    if constexpr (reduced_product_detail::HasAssumeCondition<Domain2T>::value)
      s2 = d2_->assumeCondition(in.second, condition, truthy);
    State r{std::move(s1), std::move(s2)};
    reduce(r);
    return r;
  }

  template <
      typename D1 = Domain1T, typename D2 = Domain2T,
      std::enable_if_t<
          reduced_product_detail::HasBackwardPost<D1, LabelT>::value ||
              reduced_product_detail::HasBackwardPost<D2, LabelT>::value,
          int> = 0>
  State backwardPost(const Label &t, const State &postState) const {
    if (isBottom(postState))
      return bottom();
    State1 s1 = d1_->top();
    State2 s2 = d2_->top();
    if constexpr (reduced_product_detail::HasBackwardPost<D1, LabelT>::value)
      s1 = d1_->backwardPost(t, postState.first);
    if constexpr (reduced_product_detail::HasBackwardPost<D2, LabelT>::value)
      s2 = d2_->backwardPost(t, postState.second);
    State r{std::move(s1), std::move(s2)};
    reduce(r);
    return r;
  }

  //--- Static query helpers --------------------------------------------------

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::set<const llvm::Value *, std::less<const llvm::Value *>> seen;
    if constexpr (reduced_product_detail::HasTrackedVariables<Domain1T>::value) {
      for (const llvm::Value *v : Domain1T::trackedVariables(state.first))
        seen.insert(v);
    }
    if constexpr (reduced_product_detail::HasTrackedVariables<Domain2T>::value) {
      for (const llvm::Value *v : Domain2T::trackedVariables(state.second))
        seen.insert(v);
    }
    return {seen.begin(), seen.end()};
  }

  static Interval queryInterval(const State &state, const llvm::Value *v) {
    Interval iv = Interval::top();
    if constexpr (reduced_product_detail::HasQueryInterval<Domain1T>::value) {
      iv = iv.intersect(Domain1T::queryInterval(state.first, v));
      if (iv.isBottom())
        return Interval::bottom();
    }
    if constexpr (reduced_product_detail::HasQueryInterval<Domain2T>::value) {
      iv = iv.intersect(Domain2T::queryInterval(state.second, v));
    }
    return iv;
  }

  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    PointerAbstractValue ptr = PointerAbstractValue::top();
    if constexpr (reduced_product_detail::HasQueryPointer<Domain1T>::value) {
      ptr = ptr.narrow(Domain1T::queryPointer(state.first, v, oracle));
      if (ptr.isBottom())
        return PointerAbstractValue::bottom();
    }
    if constexpr (reduced_product_detail::HasQueryPointer<Domain2T>::value) {
      ptr = ptr.narrow(Domain2T::queryPointer(state.second, v, oracle));
    }
    return ptr;
  }

private:
  std::optional<Domain1T> owned1_;
  std::optional<Domain2T> owned2_;
  const Domain1T *d1_ = nullptr;
  const Domain2T *d2_ = nullptr;
  ReductionPolicyT policy_{};
};

//===----------------------------------------------------------------------===//
// Built-in Machine-Integer Reduction Policies
//===----------------------------------------------------------------------===//

/// No-op reduction policy (pure Cartesian product with canonicalized bottom).
struct NoOpReductionPolicy {
  template <typename S1, typename S2>
  ReducedProductReductionResult reduce(S1 & /*s1*/, S2 & /*s2*/,
                                       std::size_t /*maxSteps*/) const {
    return {ReducedProductStatus::FixedPoint, 0};
  }
};

/// Bidirectional reduction between OctagonState and SplitWrappedIntervalState.
///
/// - Tightens Octagon unary bounds from `SplitWrappedInterval::toSignedInterval()`
///   and propagates transitive DBM closure tightenings back through the worklist.
/// - Tightens SplitWrappedInterval from `OctagonDomain::queryInterval()` so
///   variables that wrap retain tight split hemispheres while non-wrapping
///   variables keep full relational octagon invariants.
struct OctagonSplitWrappedReduction {
  ReducedProductReductionResult reduce(OctagonState &oct,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      oct.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isOctagonBottom(oct) || sw.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(OctagonDomain::trackedVariables(oct));
    worklist.pushAll(SplitWrappedIntervalDomain::trackedVariables(sw));

    std::unordered_map<const llvm::Value *, Interval> octIvCache;
    for (const llvm::Value *v : OctagonDomain::trackedVariables(oct)) {
      if (isTrackedIntVar(v))
        octIvCache[v] = OctagonDomain::queryInterval(oct, v);
    }

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      if (swVal.isBottom())
        return failBottom(steps);
      Interval octIv = OctagonDomain::queryInterval(oct, v);
      if (octIv.isBottom())
        return failBottom(steps);

      // SplitWrapped -> Octagon (via exact signed hull).
      bool octChanged = false;
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return failBottom(steps);
      if (!swSignedIv.isTop()) {
        const Interval combined = octIv.intersect(swSignedIv);
        if (combined.isBottom())
          return failBottom(steps);
        if (!(combined == octIv)) {
          OctagonDomain::refineInterval(oct, v, combined);
          if (isOctagonBottom(oct))
            return failBottom(steps);
          octChanged = true;
        }
      }

      // Octagon -> SplitWrapped.
      octIv = OctagonDomain::queryInterval(oct, v);
      if (octIv.isBottom())
        return failBottom(steps);
      octIvCache[v] = octIv;

      bool swChanged = false;
      if (!octIv.isTop()) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, octIv);
        if (sw.isBottom())
          return failBottom(steps);
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return failBottom(steps);
        swChanged = (swAfter != swVal);
      }

      if (octChanged)
        enqueueChangedOctagonVars(oct, octIvCache, worklist);
      if (swChanged)
        worklist.push(v);
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between OctagonState and KnownBitsState.
///
/// - Tightens Octagon unary bounds from `KnownBitsValue::toSignedInterval()`.
/// - Tightens KnownBits from `KnownBitsValue::fromConstantRange(toRange(octIv, w))`.
struct OctagonKnownBitsReduction {
  ReducedProductReductionResult reduce(OctagonState &oct, KnownBitsState &kb,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      oct.setBottom(true);
      kb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isOctagonBottom(oct) || kb.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(OctagonDomain::trackedVariables(oct));
    worklist.pushAll(KnownBitsDomain::trackedVariables(kb));

    std::unordered_map<const llvm::Value *, Interval> octIvCache;
    for (const llvm::Value *v : OctagonDomain::trackedVariables(oct)) {
      if (isTrackedIntVar(v))
        octIvCache[v] = OctagonDomain::queryInterval(oct, v);
    }

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();
      const KnownBitsValue kbVal = KnownBitsDomain::queryKnownBits(kb, v);
      if (kbVal.isBottom())
        return failBottom(steps);
      Interval octIv = OctagonDomain::queryInterval(oct, v);
      if (octIv.isBottom())
        return failBottom(steps);

      // KnownBits -> Octagon.
      bool octChanged = false;
      const Interval kbIv = kbVal.toSignedInterval();
      if (kbIv.isBottom())
        return failBottom(steps);
      if (!kbIv.isTop()) {
        const Interval combined = octIv.intersect(kbIv);
        if (combined.isBottom())
          return failBottom(steps);
        if (!(combined == octIv)) {
          OctagonDomain::refineInterval(oct, v, combined);
          if (isOctagonBottom(oct))
            return failBottom(steps);
          octChanged = true;
        }
      }

      // Octagon -> KnownBits (via llvm::ConstantRange).
      octIv = OctagonDomain::queryInterval(oct, v);
      if (octIv.isBottom())
        return failBottom(steps);
      octIvCache[v] = octIv;

      bool kbChanged = false;
      if (!octIv.isTop()) {
        const llvm::ConstantRange cr = machine_integer::toRange(octIv, width);
        if (cr.isEmptySet())
          return failBottom(steps);
        const KnownBitsValue fromOct = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue met = kbVal.meet(fromOct);
        if (met.isBottom())
          return failBottom(steps);
        if (met != kbVal) {
          KnownBitsDomain::refineKnownBits(kb, v, met);
          if (kb.isBottom())
            return failBottom(steps);
          kbChanged = true;
        }
      }

      if (octChanged)
        enqueueChangedOctagonVars(oct, octIvCache, worklist);
      if (kbChanged)
        worklist.push(v);
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between GaugeState and SplitWrappedIntervalState.
///
/// - Tightens Gauge variables AND referenced loop counters from
///   `SplitWrappedInterval::toSignedInterval()`, propagating counter tightenings
///   to every dependent Gauge variable in the worklist.
/// - Tightens SplitWrappedInterval from `GaugeDomain::queryInterval()`.
struct GaugeSplitWrappedReduction {
  ReducedProductReductionResult reduce(GaugeState &gauge,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      gauge.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (gauge.isBottom() || sw.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(GaugeDomain::trackedVariables(gauge));
    worklist.pushAll(SplitWrappedIntervalDomain::trackedVariables(sw));

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      if (swVal.isBottom())
        return failBottom(steps);
      Interval gaugeIv = GaugeDomain::queryInterval(gauge, v);
      if (gaugeIv.isBottom())
        return failBottom(steps);

      // SplitWrapped -> Gauge (including symbolic counter refinement).
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return failBottom(steps);
      if (!swSignedIv.isTop()) {
        const Interval combined = gaugeIv.intersect(swSignedIv);
        if (combined.isBottom())
          return failBottom(steps);
        if (!(combined == gaugeIv)) {
          const auto countersBefore = gauge.counterBounds();
          GaugeDomain::refineInterval(gauge, v, combined);
          if (gauge.isBottom())
            return failBottom(steps);
          enqueueChangedGaugeCounterVars(gauge, countersBefore, worklist);
        }
      }

      // Gauge -> SplitWrapped.
      gaugeIv = GaugeDomain::queryInterval(gauge, v);
      if (gaugeIv.isBottom())
        return failBottom(steps);
      if (!gaugeIv.isTop()) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, gaugeIv);
        if (sw.isBottom())
          return failBottom(steps);
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return failBottom(steps);
        if (swAfter != swVal)
          worklist.push(v);
      }
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between SplitWrappedIntervalState and CongruenceState.
///
/// - Uses `SplitWrappedInterval::reduceWithCongruence` directly per hemisphere
///   (never converting lossily through a single signed Interval).
/// - Extracts singleton (and exact 2-point) congruences from SplitWrappedInterval
///   back into CongruenceState.
struct SplitWrappedCongruenceReduction {
  ReducedProductReductionResult reduce(SplitWrappedIntervalState &sw,
                                       CongruenceState &cong,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      sw.setBottom(true);
      cong.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (sw.isBottom() || cong.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(SplitWrappedIntervalDomain::trackedVariables(sw));
    worklist.pushAll(CongruenceDomain::trackedVariables(cong));

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();
      SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      Congruence congVal = CongruenceDomain::queryCongruence(cong, v);
      if (swVal.isBottom() || congVal.isBottom())
        return failBottom(steps);

      // Congruence -> SplitWrapped (direct per-hemisphere reduction).
      if (!congVal.isTop()) {
        const SplitWrappedInterval reducedSw =
            swVal.reduceWithCongruence(congVal);
        if (reducedSw.isBottom())
          return failBottom(steps);
        if (reducedSw != swVal) {
          sw.set(v, reducedSw);
          if (sw.isBottom())
            return failBottom(steps);
          swVal = reducedSw;
        }
      }

      // SplitWrapped -> Congruence (exact singleton or 2-point extraction).
      Congruence extracted = Congruence::top();
      if (swVal.isSingleton()) {
        const int64_t val =
            (width == 1)
                ? static_cast<int64_t>(swVal.singletonBits() & 1)
                : SplitWrappedInterval::signExtend(swVal.singletonBits(),
                                                   width);
        extracted = Congruence::constant(val);
      } else if (swVal.hasH0() && swVal.hasH1() &&
                 swVal.lo0() == swVal.hi0() && swVal.lo1() == swVal.hi1() &&
                 width > 1) {
        const int64_t v0 =
            SplitWrappedInterval::signExtend(swVal.lo0(), width);
        const int64_t v1 =
            SplitWrappedInterval::signExtend(swVal.lo1(), width);
        extracted = Congruence::constant(v0).join(Congruence::constant(v1));
      }
      if (!extracted.isTop()) {
        const Congruence met = congVal.meet(extracted);
        if (met.isBottom())
          return failBottom(steps);
        if (met != congVal) {
          cong.set(v, met);
          if (cong.isBottom())
            return failBottom(steps);
          worklist.push(v);
        }
      }
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between SplitWrappedIntervalState and KnownBitsState
/// via `SplitWrappedInterval::reduceWithKnownBits`.
struct SplitWrappedKnownBitsReduction {
  ReducedProductReductionResult reduce(SplitWrappedIntervalState &sw,
                                       KnownBitsState &kb,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      sw.setBottom(true);
      kb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (sw.isBottom() || kb.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(SplitWrappedIntervalDomain::trackedVariables(sw));
    worklist.pushAll(KnownBitsDomain::trackedVariables(kb));

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      KnownBitsValue kbVal = KnownBitsDomain::queryKnownBits(kb, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return failBottom(steps);

      SplitWrappedInterval swNew = swVal;
      KnownBitsValue kbNew = kbVal;
      const bool changed =
          SplitWrappedInterval::reduceWithKnownBits(swNew, kbNew);
      if (swNew.isBottom() || kbNew.isBottom())
        return failBottom(steps);
      if (changed) {
        if (swNew != swVal)
          sw.set(v, swNew);
        if (kbNew != kbVal)
          kb.set(v, kbNew);
        if (sw.isBottom() || kb.isBottom())
          return failBottom(steps);
      }
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// 3-way reduction policy between OctagonState and
/// ReducedSplitWrappedKnownBitsState (Octagon x SplitWrapped x KnownBits).
struct OctagonReducedSWKBReduction {
  ReducedProductReductionResult reduce(OctagonState &oct,
                                       ReducedSplitWrappedKnownBitsState &swkb,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      oct.setBottom(true);
      swkb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isOctagonBottom(oct) || swkb.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(OctagonDomain::trackedVariables(oct));
    worklist.pushAll(
        SplitWrappedIntervalDomain::trackedVariables(swkb.splitWrapped));
    worklist.pushAll(KnownBitsDomain::trackedVariables(swkb.knownBits));

    std::unordered_map<const llvm::Value *, Interval> octIvCache;
    for (const llvm::Value *v : OctagonDomain::trackedVariables(oct)) {
      if (isTrackedIntVar(v))
        octIvCache[v] = OctagonDomain::queryInterval(oct, v);
    }

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();

      // 1. Reduce SplitWrapped <-> KnownBits on `v`.
      SplitWrappedInterval swVal = SplitWrappedIntervalDomain::querySplitWrapped(
          swkb.splitWrapped, v);
      KnownBitsValue kbVal =
          KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return failBottom(steps);
      if (SplitWrappedInterval::reduceWithKnownBits(swVal, kbVal)) {
        if (swVal.isBottom() || kbVal.isBottom())
          return failBottom(steps);
        swkb.splitWrapped.set(v, swVal);
        swkb.knownBits.set(v, kbVal);
        if (swkb.isBottom())
          return failBottom(steps);
      }

      // 2. SWKB -> Octagon (using the meet of SW and KB signed intervals).
      Interval octIv = OctagonDomain::queryInterval(oct, v);
      if (octIv.isBottom())
        return failBottom(steps);
      const Interval swkbIv =
          swVal.toSignedInterval().intersect(kbVal.toSignedInterval());
      if (swkbIv.isBottom())
        return failBottom(steps);

      bool octChanged = false;
      if (!swkbIv.isTop()) {
        const Interval combined = octIv.intersect(swkbIv);
        if (combined.isBottom())
          return failBottom(steps);
        if (!(combined == octIv)) {
          OctagonDomain::refineInterval(oct, v, combined);
          if (isOctagonBottom(oct))
            return failBottom(steps);
          octChanged = true;
        }
      }

      // 3. Octagon -> SplitWrapped & KnownBits, followed by SW <-> KB closure.
      octIv = OctagonDomain::queryInterval(oct, v);
      if (octIv.isBottom())
        return failBottom(steps);
      octIvCache[v] = octIv;

      bool swkbChanged = false;
      if (!octIv.isTop()) {
        const SplitWrappedInterval swBefore = swVal;
        const KnownBitsValue kbBefore = kbVal;
        SplitWrappedIntervalDomain::refineInterval(swkb.splitWrapped, v, octIv);
        if (swkb.splitWrapped.isBottom())
          return failBottom(steps);
        const llvm::ConstantRange cr = machine_integer::toRange(octIv, width);
        if (cr.isEmptySet())
          return failBottom(steps);
        const KnownBitsValue fromOct = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue kbMet = kbVal.meet(fromOct);
        if (kbMet.isBottom())
          return failBottom(steps);
        if (kbMet != kbVal) {
          KnownBitsDomain::refineKnownBits(swkb.knownBits, v, kbMet);
          if (swkb.knownBits.isBottom())
            return failBottom(steps);
        }
        SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped, v);
        KnownBitsValue kbAfter =
            KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
        if (swAfter.isBottom() || kbAfter.isBottom())
          return failBottom(steps);
        if (SplitWrappedInterval::reduceWithKnownBits(swAfter, kbAfter)) {
          if (swAfter.isBottom() || kbAfter.isBottom())
            return failBottom(steps);
          swkb.splitWrapped.set(v, swAfter);
          swkb.knownBits.set(v, kbAfter);
          if (swkb.isBottom())
            return failBottom(steps);
        }
        swkbChanged = (swAfter != swBefore) || (kbAfter != kbBefore);
      }

      if (octChanged)
        enqueueChangedOctagonVars(oct, octIvCache, worklist);
      if (swkbChanged)
        worklist.push(v);
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Composes an `OuterPolicy` on `(State1, std::pair<Inner1, Inner2>)` with an
/// `InnerPolicy` on `(Inner1, Inner2)` in a bounded alternating fixpoint loop.
template <typename OuterPolicy, typename InnerPolicy>
struct ChainedReductionPolicy {
  OuterPolicy outer{};
  InnerPolicy inner{};

  template <typename State1, typename Inner1, typename Inner2>
  ReducedProductReductionResult reduce(State1 &s1,
                                       std::pair<Inner1, Inner2> &s2,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    std::size_t totalSteps = 0;
    constexpr unsigned kMaxOuterRounds = 16;
    for (unsigned round = 0; round < kMaxOuterRounds; ++round) {
      if (totalSteps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, totalSteps};

      const State1 prev1 = s1;
      const std::pair<Inner1, Inner2> prev2 = s2;

      const auto innerRes =
          inner.reduce(s2.first, s2.second, maxSteps - totalSteps);
      totalSteps += innerRes.steps;
      if (innerRes.status == ReducedProductStatus::Bottom) {
        markBottomIfPossible(s1);
        markBottomIfPossible(s2);
        return {ReducedProductStatus::Bottom, totalSteps};
      }
      if (innerRes.status == ReducedProductStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, totalSteps};

      const auto outerRes = outer.reduce(s1, s2, maxSteps - totalSteps);
      totalSteps += outerRes.steps;
      if (outerRes.status == ReducedProductStatus::Bottom) {
        markBottomIfPossible(s1);
        markBottomIfPossible(s2);
        return {ReducedProductStatus::Bottom, totalSteps};
      }
      if (outerRes.status == ReducedProductStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, totalSteps};

      if (s1 == prev1 && s2 == prev2)
        return {ReducedProductStatus::FixedPoint, totalSteps};
    }
    return {ReducedProductStatus::BudgetExhausted, totalSteps};
  }
};

/// Bidirectional reduction between PackedOctagonState and
/// SplitWrappedIntervalState with O(|pack|) pack-local closure propagation.
struct PackedOctagonSplitWrappedReduction {
  ReducedProductReductionResult reduce(PackedOctagonState &po,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      po.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isPackedOctagonBottom(po) || sw.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(PackedOctagonDomain::trackedVariables(po));
    worklist.pushAll(SplitWrappedIntervalDomain::trackedVariables(sw));

    std::unordered_map<const llvm::Value *, Interval> poIvCache;
    for (const llvm::Value *v : PackedOctagonDomain::trackedVariables(po)) {
      if (isTrackedIntVar(v))
        poIvCache[v] = PackedOctagonDomain::queryInterval(po, v);
    }

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      if (swVal.isBottom())
        return failBottom(steps);
      Interval poIv = PackedOctagonDomain::queryInterval(po, v);
      if (poIv.isBottom())
        return failBottom(steps);

      bool poChanged = false;
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return failBottom(steps);
      if (!swSignedIv.isTop()) {
        const Interval combined = poIv.intersect(swSignedIv);
        if (combined.isBottom())
          return failBottom(steps);
        if (!(combined == poIv)) {
          PackedOctagonDomain::refineInterval(po, v, combined);
          if (isPackedOctagonBottom(po))
            return failBottom(steps);
          poChanged = true;
        }
      }

      poIv = PackedOctagonDomain::queryInterval(po, v);
      if (poIv.isBottom())
        return failBottom(steps);
      poIvCache[v] = poIv;

      bool swChanged = false;
      if (!poIv.isTop()) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, poIv);
        if (sw.isBottom())
          return failBottom(steps);
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return failBottom(steps);
        swChanged = (swAfter != swVal);
      }

      if (poChanged)
        enqueueChangedPackedOctagonVars(po, v, poIvCache, worklist);
      if (swChanged)
        worklist.push(v);
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// 3-way reduction policy between PackedOctagonState and
/// ReducedSplitWrappedKnownBitsState (PackedOctagon x SplitWrapped x KnownBits).
struct PackedOctagonReducedSWKBReduction {
  ReducedProductReductionResult reduce(PackedOctagonState &po,
                                       ReducedSplitWrappedKnownBitsState &swkb,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      po.setBottom(true);
      swkb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isPackedOctagonBottom(po) || swkb.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    worklist.pushAll(PackedOctagonDomain::trackedVariables(po));
    worklist.pushAll(
        SplitWrappedIntervalDomain::trackedVariables(swkb.splitWrapped));
    worklist.pushAll(KnownBitsDomain::trackedVariables(swkb.knownBits));

    std::unordered_map<const llvm::Value *, Interval> poIvCache;
    for (const llvm::Value *v : PackedOctagonDomain::trackedVariables(po)) {
      if (isTrackedIntVar(v))
        poIvCache[v] = PackedOctagonDomain::queryInterval(po, v);
    }

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();

      SplitWrappedInterval swVal = SplitWrappedIntervalDomain::querySplitWrapped(
          swkb.splitWrapped, v);
      KnownBitsValue kbVal =
          KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return failBottom(steps);
      if (SplitWrappedInterval::reduceWithKnownBits(swVal, kbVal)) {
        if (swVal.isBottom() || kbVal.isBottom())
          return failBottom(steps);
        swkb.splitWrapped.set(v, swVal);
        swkb.knownBits.set(v, kbVal);
        if (swkb.isBottom())
          return failBottom(steps);
      }

      Interval poIv = PackedOctagonDomain::queryInterval(po, v);
      if (poIv.isBottom())
        return failBottom(steps);
      const Interval swkbIv =
          swVal.toSignedInterval().intersect(kbVal.toSignedInterval());
      if (swkbIv.isBottom())
        return failBottom(steps);

      bool poChanged = false;
      if (!swkbIv.isTop()) {
        const Interval combined = poIv.intersect(swkbIv);
        if (combined.isBottom())
          return failBottom(steps);
        if (!(combined == poIv)) {
          PackedOctagonDomain::refineInterval(po, v, combined);
          if (isPackedOctagonBottom(po))
            return failBottom(steps);
          poChanged = true;
        }
      }

      poIv = PackedOctagonDomain::queryInterval(po, v);
      if (poIv.isBottom())
        return failBottom(steps);
      poIvCache[v] = poIv;

      bool swkbChanged = false;
      if (!poIv.isTop()) {
        const SplitWrappedInterval swBefore = swVal;
        const KnownBitsValue kbBefore = kbVal;
        SplitWrappedIntervalDomain::refineInterval(swkb.splitWrapped, v, poIv);
        if (swkb.splitWrapped.isBottom())
          return failBottom(steps);
        const llvm::ConstantRange cr = machine_integer::toRange(poIv, width);
        if (cr.isEmptySet())
          return failBottom(steps);
        const KnownBitsValue fromPo = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue kbMet = kbVal.meet(fromPo);
        if (kbMet.isBottom())
          return failBottom(steps);
        if (kbMet != kbVal) {
          swkb.knownBits.set(v, kbMet);
          if (swkb.knownBits.isBottom())
            return failBottom(steps);
        }
        SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped, v);
        KnownBitsValue kbAfter =
            KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
        if (swAfter.isBottom() || kbAfter.isBottom())
          return failBottom(steps);
        if (SplitWrappedInterval::reduceWithKnownBits(swAfter, kbAfter)) {
          if (swAfter.isBottom() || kbAfter.isBottom())
            return failBottom(steps);
          swkb.splitWrapped.set(v, swAfter);
          swkb.knownBits.set(v, kbAfter);
          if (swkb.isBottom())
            return failBottom(steps);
        }
        swkbChanged = (swAfter != swBefore) || (kbAfter != kbBefore);
      }

      if (poChanged)
        enqueueChangedPackedOctagonVars(po, v, poIvCache, worklist);
      if (swkbChanged)
        worklist.push(v);
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

//===----------------------------------------------------------------------===//
// Standard Machine-Integer Reduced Product Aliases
//===----------------------------------------------------------------------===//

using OctagonSplitWrappedDomain =
    ReducedDomainProduct<Transition, OctagonDomain, SplitWrappedIntervalDomain,
                         OctagonSplitWrappedReduction>;

using PackedOctagonSplitWrappedDomain =
    ReducedDomainProduct<Transition, PackedOctagonDomain,
                         SplitWrappedIntervalDomain,
                         PackedOctagonSplitWrappedReduction>;

using OctagonKnownBitsDomain =
    ReducedDomainProduct<Transition, OctagonDomain, KnownBitsDomain,
                         OctagonKnownBitsReduction>;

using GaugeSplitWrappedDomain =
    ReducedDomainProduct<Transition, GaugeDomain, SplitWrappedIntervalDomain,
                         GaugeSplitWrappedReduction>;

using SplitWrappedCongruenceDomain =
    ReducedDomainProduct<Transition, SplitWrappedIntervalDomain,
                         CongruenceDomain, SplitWrappedCongruenceReduction>;

using OctagonSplitWrappedKnownBitsDomain =
    ReducedDomainProduct<Transition, OctagonDomain,
                         ReducedSplitWrappedKnownBitsDomain,
                         OctagonReducedSWKBReduction>;

using PackedOctagonSplitWrappedKnownBitsDomain =
    ReducedDomainProduct<Transition, PackedOctagonDomain,
                         ReducedSplitWrappedKnownBitsDomain,
                         PackedOctagonReducedSWKBReduction>;

} // namespace sifa
} // namespace lotus
