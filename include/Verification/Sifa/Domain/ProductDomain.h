//===-- Verification/Sifa/Domain/ProductDomain.h --------------------------===//
//
// Generalized variadic ProductDomain<LabelT, Domains...> and Reduced Numeric +
// Congruence Product Domain (`ReducedNumericCongruenceDomain`) for Sifa.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Instructions.h"

#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Domain/CongruenceDomain.h"
#include "Verification/Sifa/Domain/GaugeDomain.h"
#include "Verification/Sifa/Domain/IntervalDomain.h"
#include "Verification/Sifa/Domain/WrappedIntervalDomain.h"

#include <cstdint>
#include <set>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace lotus {
namespace sifa {

/// Generalized variadic Cartesian product over any number of domains.
template <typename LabelT, typename... DomainTs>
class ProductDomain final
    : public AbstractDomain<LabelT, std::tuple<typename DomainTs::State...>> {
public:
  using Label = LabelT;
  using State = std::tuple<typename DomainTs::State...>;

  explicit ProductDomain(const DomainTs &...domains) : domains_(domains...) {}

  State top() const override {
    return topImpl(std::index_sequence_for<DomainTs...>{});
  }
  State bottom() const override {
    return bottomImpl(std::index_sequence_for<DomainTs...>{});
  }
  bool isBottom(const State &s) const override {
    return isBottomImpl(s, std::index_sequence_for<DomainTs...>{});
  }
  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return leqImpl(a, b, std::index_sequence_for<DomainTs...>{});
  }
  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    return joinImpl(a, b, std::index_sequence_for<DomainTs...>{});
  }
  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    return meetImpl(a, b, std::index_sequence_for<DomainTs...>{});
  }
  bool supportsMeet() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsMeet() && ...); }, domains_);
  }
  State alpha(const State &s) const override {
    return alphaImpl(s, std::index_sequence_for<DomainTs...>{});
  }
  State widen(const State &prev, const State &next) const override {
    return widenImpl(prev, next, std::index_sequence_for<DomainTs...>{});
  }
  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    return widenThresholdsImpl(prev, next, thresholds,
                               std::index_sequence_for<DomainTs...>{});
  }
  State narrow(const State &prev, const State &next) const override {
    return narrowImpl(prev, next, std::index_sequence_for<DomainTs...>{});
  }
  bool supportsNarrowing() const override {
    return supportsNarrowingImpl(std::index_sequence_for<DomainTs...>{});
  }
  bool prefersImmediateInterpolationWidening() const override {
    return prefersImmediateImpl(std::index_sequence_for<DomainTs...>{});
  }
  bool supportsSplitBlockTransfer() const override {
    return supportsSplitImpl(std::index_sequence_for<DomainTs...>{});
  }
  State post(const Label &t, const State &in) const override {
    return postImpl(t, in, std::index_sequence_for<DomainTs...>{});
  }
  State postCall(const Label &t, const State &callerState) const override {
    return postCallImpl(t, callerState, std::index_sequence_for<DomainTs...>{});
  }
  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    return postReturnImpl(t, callerState, calleeSummary,
                          std::index_sequence_for<DomainTs...>{});
  }

private:
  template <std::size_t... Is>
  State meetImpl(const State &a, const State &b,
                 std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).meet(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  State alphaImpl(const State &s, std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).alpha(std::get<Is>(s))...);
  }
  template <std::size_t... Is> State topImpl(std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).top()...);
  }
  template <std::size_t... Is>
  State bottomImpl(std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).bottom()...);
  }
  template <std::size_t... Is>
  bool isBottomImpl(const State &s, std::index_sequence<Is...>) const {
    bool res = false;
    ((res = res || std::get<Is>(domains_).isBottom(std::get<Is>(s))), ...);
    return res;
  }
  template <std::size_t... Is>
  bool leqImpl(const State &a, const State &b,
               std::index_sequence<Is...>) const {
    bool res = true;
    ((res =
          res && std::get<Is>(domains_).leq(std::get<Is>(a), std::get<Is>(b))),
     ...);
    return res;
  }
  template <std::size_t... Is>
  State joinImpl(const State &a, const State &b,
                 std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).join(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  State widenImpl(const State &a, const State &b,
                  std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).widen(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  State widenThresholdsImpl(const State &a, const State &b,
                            const std::vector<int64_t> &thresholds,
                            std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).widenWithThresholds(
        std::get<Is>(a), std::get<Is>(b), thresholds)...);
  }
  template <std::size_t... Is>
  State narrowImpl(const State &a, const State &b,
                   std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).narrow(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  bool supportsNarrowingImpl(std::index_sequence<Is...>) const {
    bool res = false;
    ((res = res || std::get<Is>(domains_).supportsNarrowing()), ...);
    return res;
  }
  template <std::size_t... Is>
  bool prefersImmediateImpl(std::index_sequence<Is...>) const {
    bool res = false;
    ((res = res ||
            std::get<Is>(domains_).prefersImmediateInterpolationWidening()),
     ...);
    return res;
  }
  template <std::size_t... Is>
  bool supportsSplitImpl(std::index_sequence<Is...>) const {
    bool res = true;
    ((res = res && std::get<Is>(domains_).supportsSplitBlockTransfer()), ...);
    return res;
  }
  template <std::size_t... Is>
  State postImpl(const Label &t, const State &in,
                 std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).post(t, std::get<Is>(in))...);
  }
  template <std::size_t... Is>
  State postCallImpl(const Label &t, const State &callerState,
                     std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).postCall(t, std::get<Is>(callerState))...);
  }
  template <std::size_t... Is>
  State postReturnImpl(const Label &t, const State &callerState,
                       const State &calleeSummary,
                       std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).postReturn(
        t, std::get<Is>(callerState), std::get<Is>(calleeSummary))...);
  }

  std::tuple<const DomainTs &...> domains_;
};

/// Reduced product of a numerical Sifa domain (Interval / WrappedInterval /
/// Octagon) with CongruenceDomain, exchanging interval <-> congruence bounds.
template <typename NumDomainT>
class ReducedNumericCongruenceDomain final
    : public AbstractDomain<
          Transition, std::pair<typename NumDomainT::State, CongruenceState>> {
public:
  using NumState = typename NumDomainT::State;
  using State = std::pair<NumState, CongruenceState>;

  ReducedNumericCongruenceDomain(const NumDomainT &numDom,
                                 const CongruenceDomain &congDom)
      : numDom_(numDom), congDom_(congDom) {}

  State top() const override { return {numDom_.top(), congDom_.top()}; }
  State bottom() const override {
    return {numDom_.bottom(), congDom_.bottom()};
  }
  bool isBottom(const State &s) const override {
    return numDom_.isBottom(s.first) || congDom_.isBottom(s.second);
  }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return numDom_.leq(a.first, b.first) && congDom_.leq(a.second, b.second);
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    return reduce(
        {numDom_.join(a.first, b.first), congDom_.join(a.second, b.second)});
  }

  State meet(const State &a, const State &b) const override {
    return reduce(
        {numDom_.meet(a.first, b.first), congDom_.meet(a.second, b.second)});
  }
  bool supportsMeet() const override {
    return numDom_.supportsMeet() && congDom_.supportsMeet();
  }
  State widen(const State &prev, const State &next) const override {
    // Reduction is delayed until transfer so component widening terminates.
    return {numDom_.widen(prev.first, next.first),
            congDom_.widen(prev.second, next.second)};
  }

  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    return {numDom_.widenWithThresholds(prev.first, next.first, thresholds),
            congDom_.widenWithThresholds(prev.second, next.second, thresholds)};
  }

  State narrow(const State &prev, const State &next) const override {
    return reduce({numDom_.narrow(prev.first, next.first),
                   congDom_.narrow(prev.second, next.second)});
  }

  bool supportsNarrowing() const override {
    return numDom_.supportsNarrowing();
  }
  bool prefersImmediateInterpolationWidening() const override {
    return numDom_.prefersImmediateInterpolationWidening();
  }
  bool supportsSplitBlockTransfer() const override {
    return numDom_.supportsSplitBlockTransfer() &&
           congDom_.supportsSplitBlockTransfer();
  }

  State post(const Transition &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    State out = reduce(in);
    if (t.kind != TransitionKind::Edge || !t.source)
      return reduce({numDom_.post(t, out.first), congDom_.post(t, out.second)});
    auto it =
        t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
    for (; it != t.source->end() && &*it != t.stopBefore && !it->isTerminator();
         ++it) {
      if (llvm::isa<llvm::PHINode>(*it))
        continue;
      Transition step = t;
      step.segmentStart = &*it;
      step.stopBefore = it->getNextNode();
      step.target = nullptr;
      out = reduce(
          {numDom_.post(step, out.first), congDom_.post(step, out.second)});
      if (isBottom(out))
        return bottom();
    }
    if (!t.stopBefore && it != t.source->end()) {
      Transition edge = t;
      edge.segmentStart = &*it;
      out = reduce(
          {numDom_.post(edge, out.first), congDom_.post(edge, out.second)});
    }
    return out;
  }

  State postCall(const Transition &t, const State &caller) const override {
    if (isBottom(caller))
      return bottom();
    return reduce({numDom_.postCall(t, caller.first),
                   congDom_.postCall(t, caller.second)});
  }

  State postReturn(const Transition &t, const State &caller,
                   const State &summary) const override {
    if (isBottom(caller) || isBottom(summary))
      return bottom();
    return reduce({numDom_.postReturn(t, caller.first, summary.first),
                   congDom_.postReturn(t, caller.second, summary.second)});
  }

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(in))
      return bottom();
    return reduce({numDom_.assumeCondition(in.first, condition, truthy),
                   congDom_.assumeCondition(in.second, condition, truthy)});
  }

  static Interval queryInterval(const State &state, const llvm::Value *v) {
    Interval nIv = NumDomainT::queryInterval(state.first, v);
    Congruence c = CongruenceDomain::queryCongruence(state.second, v);
    return c.refineInterval(nIv);
  }

  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    return NumDomainT::queryPointer(state.first, v, oracle);
  }

  static Congruence queryCongruence(const State &state, const llvm::Value *v) {
    Congruence c = CongruenceDomain::queryCongruence(state.second, v);
    Interval nIv = NumDomainT::queryInterval(state.first, v);
    if (nIv.isBottom())
      return Congruence::bottom();
    if (nIv.isPoint() && nIv.lo)
      return c.meet(Congruence::constant(*nIv.lo));
    return c;
  }

  static Congruence
  queryPointerAlignment(const State &state, const llvm::Value *v,
                        const HeapRegionOracle *oracle = nullptr) {
    return CongruenceDomain::queryPointerAlignment(state.second, v, oracle);
  }

private:
  State reduce(State s) const {
    if (numDom_.isBottom(s.first) || congDom_.isBottom(s.second))
      return bottom();
    std::set<const llvm::Value *> variables;
    for (auto *v : NumDomainT::trackedVariables(s.first))
      variables.insert(v);
    for (const auto &kv : s.second.values())
      variables.insert(kv.first);
    // Bounded reduction cycles also propagate newly exposed octagonal bounds.
    for (unsigned cycle = 0; cycle < 8; ++cycle) {
      bool changed = false;
      for (auto *v : variables) {
        Interval iv = NumDomainT::queryInterval(s.first, v);
        Congruence c = CongruenceDomain::queryCongruence(s.second, v);
        Interval ref = c.refineInterval(iv);
        if (ref.isBottom())
          return bottom();
        if (!(ref == iv)) {
          NumDomainT::refineInterval(s.first, v, ref);
          changed = true;
        }
        if (ref.isPoint() && !c.isConstant()) {
          s.second.set(v, Congruence::constant(*ref.lo));
          changed = true;
        }
      }
      if (numDom_.isBottom(s.first) || congDom_.isBottom(s.second))
        return bottom();
      if (!changed)
        break;
    }
    std::set<RegionKey> cells;
    for (const auto &kv : s.first.regionMemory().entries())
      cells.insert(kv.first);
    for (const auto &kv : s.second.regionMemory().entries())
      cells.insert(kv.first);
    for (const auto &key : cells) {
      Interval iv;
      if constexpr (std::is_same<NumState, GaugeState>::value)
        iv = s.first.regionMemory().lookup(key).toInterval(
            s.first.counterBounds());
      else
        iv = s.first.regionMemory().lookup(key);
      auto c = s.second.regionMemory().lookup(key);
      auto ref = c.refineInterval(iv);
      if (ref.isBottom())
        return bottom();
      if (!(ref == iv)) {
        if constexpr (std::is_same<NumState, GaugeState>::value) {
          const auto value = s.first.regionMemory().lookup(key);
          // Preserve symbolic relations; constant-only cells can be refined
          // directly, while scalar counter propagation handles affine cells.
          if (value.lb.coeffs.empty() && value.ub.coeffs.empty())
            s.first.regionMemory().strongUpdate(key,
                                                GaugeValue::fromInterval(ref));
        } else
          s.first.regionMemory().strongUpdate(key, ref);
      }
      if (ref.isPoint() && !c.isConstant())
        s.second.regionMemory().strongUpdate(key,
                                             Congruence::constant(*ref.lo));
    }
    return s;
  }

  const NumDomainT &numDom_;
  const CongruenceDomain &congDom_;
};

} // namespace sifa
} // namespace lotus
