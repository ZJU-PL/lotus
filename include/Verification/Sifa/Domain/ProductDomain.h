//===-- Verification/Sifa/Domain/ProductDomain.h --------------------------===//
//
// Generalized variadic ProductDomain<LabelT, Domains...> and Reduced Numeric +
// Congruence Product Domain (`ReducedNumericCongruenceDomain`) for Sifa.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Domain/CongruenceDomain.h"
#include "Verification/Sifa/Domain/IntervalDomain.h"
#include "Verification/Sifa/Domain/WrappedIntervalDomain.h"

#include <cstdint>
#include <tuple>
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
    return leqImpl(a, b, std::index_sequence_for<DomainTs...>{});
  }
  State join(const State &a, const State &b) const override {
    return joinImpl(a, b, std::index_sequence_for<DomainTs...>{});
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
    ((res = res &&
            std::get<Is>(domains_).leq(std::get<Is>(a), std::get<Is>(b))),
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
    return std::make_tuple(
        std::get<Is>(domains_).post(t, std::get<Is>(in))...);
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
    : public AbstractDomain<Transition,
                            std::pair<typename NumDomainT::State,
                                      CongruenceState>> {
public:
  using NumState = typename NumDomainT::State;
  using State = std::pair<NumState, CongruenceState>;

  ReducedNumericCongruenceDomain(const NumDomainT &numDom,
                                 const CongruenceDomain &congDom)
      : numDom_(numDom), congDom_(congDom) {}

  State top() const override { return {numDom_.top(), congDom_.top()}; }
  State bottom() const override { return {numDom_.bottom(), congDom_.bottom()}; }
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
    return {numDom_.join(a.first, b.first), congDom_.join(a.second, b.second)};
  }

  State widen(const State &prev, const State &next) const override {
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
    return reduce({numDom_.post(t, in.first), congDom_.post(t, in.second)});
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
    for (const auto &kv : s.second.values()) {
      Interval iv = NumDomainT::queryInterval(s.first, kv.first);
      Interval ref = kv.second.refineInterval(iv);
      if (ref.isBottom())
        return bottom();
      if (ref.isPoint() && ref.lo && kv.second.mod() != 0)
        s.second.set(kv.first, Congruence::constant(*ref.lo));
    }
    return s;
  }

  const NumDomainT &numDom_;
  const CongruenceDomain &congDom_;
};

} // namespace sifa
} // namespace lotus
