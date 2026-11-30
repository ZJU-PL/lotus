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
#include "Verification/Sifa/Domain/OctagonDomain.h"
#include "Verification/Sifa/Domain/WrappedIntervalDomain.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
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
/// Octagon / Gauge) with CongruenceDomain, exchanging numerical and modular
/// constraints through a bounded worklist.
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
      return reduce(b);
    if (isBottom(b))
      return reduce(a);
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
    Congruence c = queryCongruence(state, v);
    return c.refineInterval(nIv);
  }

  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    return NumDomainT::queryPointer(state.first, v, oracle);
  }

  static Congruence queryCongruence(const State &state, const llvm::Value *v) {
    Congruence c = CongruenceDomain::queryCongruence(state.second, v);
    if constexpr (std::is_same<NumState, GaugeState>::value)
      c = c.meet(gaugeCongruence(state.first, state.first.get(v)));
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

  enum class ReductionStatus { FixedPoint, Bottom, BudgetExhausted };
  struct ReductionResult {
    State state;
    ReductionStatus status;
    std::size_t steps;
  };
  static constexpr std::size_t kDefaultReductionBudget = 4096;

  /// A work item exchanges one scalar, exact cell, or access-width summary.
  /// FixedPoint means that every supported exchange has stabilized, including
  /// newly discovered variables and indirect numerical-domain changes. A
  /// budget-limited result remains sound, but need not be fully reduced.
  ReductionResult reduceWithStatus(
      State s, std::size_t maxSteps = kDefaultReductionBudget) const {
    if (isBottom(s))
      return {bottom(), ReductionStatus::Bottom, 0};
    std::set<ReductionItem> known, pending;
    std::deque<ReductionItem> worklist;
    auto enqueue = [&](const ReductionItem &item) {
      if (pending.insert(item).second)
        worklist.push_back(item);
    };
    auto discover = [&]() {
      auto add = [&](const ReductionItem &item) {
        if (known.insert(item).second)
          enqueue(item);
      };
      for (auto *v : NumDomainT::trackedVariables(s.first))
        add(ReductionItem::scalar(v));
      for (const auto &entry : s.second.values())
        add(ReductionItem::scalar(entry.first));
      if constexpr (std::is_same<NumState, WrappedIntervalState>::value) {
        // A relation can track an otherwise unconstrained operand. Refining
        // its result can materialize that operand during this reduction.
        for (const auto &entry : s.first.origins()) {
          add(ReductionItem::scalar(entry.first));
          add(ReductionItem::scalar(entry.second.base));
          if (entry.second.other)
            add(ReductionItem::scalar(entry.second.other));
        }
      }
      auto memory = [&](const auto &map) {
        for (const auto &entry : map.entries())
          add(ReductionItem::cell(entry.first));
        for (const auto &entry : map.smashedEntries())
          add(ReductionItem::summary(entry.first, entry.second.elemBytes));
      };
      memory(s.first.regionMemory());
      memory(s.second.regionMemory());
      if constexpr (std::is_same<NumState, OctagonState>::value)
        for (const auto &key : NumDomainT::trackedRegionMemory(s.first))
          add(ReductionItem::cell(key));
    };
    discover();
    std::size_t steps = 0;
    while (!worklist.empty() && steps < maxSteps) {
      const auto item = worklist.front();
      worklist.pop_front();
      pending.erase(item);
      ++steps;
      bool numericalChanged = false, memoryChanged = false;
      if (item.kind == ReductionItem::Scalar) {
        const auto iv = NumDomainT::queryInterval(s.first, item.variable);
        const auto oldCongruence =
            CongruenceDomain::queryCongruence(s.second, item.variable);
        auto c = oldCongruence;
        if constexpr (std::is_same<NumState, GaugeState>::value)
          c = c.meet(gaugeCongruence(s.first, s.first.get(item.variable)));
        const auto refined = c.refineInterval(iv);
        if (refined.isBottom())
          return {bottom(), ReductionStatus::Bottom, steps};
        if (!(refined == iv)) {
          // Equality observes indirect origin/counter/closure changes as well
          // as changes to this variable's own interval projection.
          const NumState before = s.first;
          NumDomainT::refineInterval(s.first, item.variable, refined);
          numericalChanged = !(before == s.first);
        }
        if (refined.isPoint())
          c = c.meet(Congruence::constant(*refined.lo));
        if (c != oldCongruence)
          s.second.set(item.variable, c);
      } else {
        const auto numericalBefore = s.first.regionMemory();
        const auto congruenceBefore = s.second.regionMemory();
        // Counter/DBM refinement can change scalars and other memory cells.
        // Observe the entire numerical state for these relational domains.
        if constexpr (std::is_same<NumState, GaugeState>::value ||
                      std::is_same<NumState, OctagonState>::value) {
          const NumState before = s.first;
          reduceMemory(s, item);
          numericalChanged = !(before == s.first);
        } else {
          reduceMemory(s, item);
        }
        memoryChanged = !(numericalBefore == s.first.regionMemory()) ||
                        !(congruenceBefore == s.second.regionMemory());
      }
      if (isBottom(s))
        return {bottom(), ReductionStatus::Bottom, steps};
      if (numericalChanged || memoryChanged) {
        // Domain APIs expose no uniform fine-grained dependency graph. Use
        // conservative dependencies: numerical changes revisit scalars;
        // counter/DBM changes and summary normalization also revisit memory.
        discover();
        for (const auto &dependent : known) {
          if ((numericalChanged &&
               (dependent.kind == ReductionItem::Scalar ||
                std::is_same<NumState, GaugeState>::value ||
                std::is_same<NumState, OctagonState>::value)) ||
              (memoryChanged && dependent.kind != ReductionItem::Scalar))
            enqueue(dependent);
        }
      }
    }
    return {std::move(s), worklist.empty() ? ReductionStatus::FixedPoint
                                        : ReductionStatus::BudgetExhausted,
            steps};
  }

private:
  struct ReductionItem {
    enum Kind { Scalar, Cell, Summary } kind = Scalar;
    const llvm::Value *variable = nullptr;
    RegionKey key;
    static ReductionItem scalar(const llvm::Value *v) {
      return {Scalar, v, {}};
    }
    static ReductionItem cell(const RegionKey &key) {
      return {Cell, nullptr, key};
    }
    static ReductionItem summary(uint32_t region, uint64_t width) {
      return {Summary, nullptr, {region, -1, width, true}};
    }
    bool operator<(const ReductionItem &other) const {
      if (kind != other.kind)
        return kind < other.kind;
      if (kind == Scalar)
        return std::less<const llvm::Value *>()(variable, other.variable);
      return key < other.key;
    }
  };

  static Congruence gaugeCongruence(const GaugeState &state,
                                    const GaugeValue &value) {
    if (value.isBottom())
      return Congruence::bottom();
    // An affine enclosure is an equality only when its two finite forms
    // coincide. Different lower/upper forms do not imply a modular class.
    if (!value.lb.finite || !value.ub.finite ||
        value.lb.constant != value.ub.constant ||
        value.lb.coeffs != value.ub.coeffs)
      return Congruence::top();
    auto result = Congruence::constant(value.lb.constant);
    for (const auto &term : value.lb.coeffs) {
      const auto bound = state.getCounterBound(term.first);
      auto counter = bound.isPoint() ? Congruence::constant(*bound.lo)
                                     : Congruence::top();
      // Congruence addition computes the coefficient gcd. Its unbounded
      // arithmetic also handles INT64_MIN and large singleton products.
      result = result.add(counter.scale(Integer(term.second)));
    }
    return result;
  }

  template <typename ValueT>
  static Interval memoryInterval(const NumState &state, const ValueT &value) {
    if constexpr (std::is_same<NumState, GaugeState>::value)
      return value.toInterval(state.counterBounds());
    else
      return value;
  }

  template <typename ValueT>
  static Congruence memoryCongruence(const NumState &state,
                                     const ValueT &value) {
    auto c = Congruence::top();
    if constexpr (std::is_same<NumState, GaugeState>::value)
      c = gaugeCongruence(state, value);
    const auto iv = memoryInterval(state, value);
    if (iv.isBottom())
      return Congruence::bottom();
    return iv.isPoint() ? c.meet(Congruence::constant(*iv.lo)) : c;
  }

  static void reduceMemory(State &s, const ReductionItem &item) {
    const bool summary = item.kind == ReductionItem::Summary;
    const auto &key = item.key;
    auto &numeric = s.first.regionMemory();
    auto &modular = s.second.regionMemory();
    const auto value = summary ? numeric.lookupSmashed(key.regionId, key.size)
                               : numeric.lookup(key);
    const auto oldCongruence =
        summary ? modular.lookupSmashed(key.regionId, key.size)
                : modular.lookup(key);
    auto iv = memoryInterval(s.first, value);
    if constexpr (std::is_same<NumState, OctagonState>::value)
      if (!summary)
        iv = NumDomainT::queryRegionMemory(s.first, key);
    auto c = oldCongruence.meet(memoryCongruence(s.first, value));
    // Summary constraints are universal for matching accesses. A precise
    // cell can use a summary, but must never refine every cell in its region.
    auto compatible = [&](uint64_t width) {
      return width == 0 ||
             (width == key.size &&
              (summary || width == 1 ||
               (key.offset >= 0 &&
                static_cast<uint64_t>(key.offset) % width == 0)));
    };
    for (const auto &entry : numeric.smashedEntries()) {
      if (entry.first == key.regionId && compatible(entry.second.elemBytes)) {
        iv = iv.intersect(memoryInterval(s.first, entry.second.val));
        c = c.meet(memoryCongruence(s.first, entry.second.val));
      }
    }
    for (const auto &entry : modular.smashedEntries())
      if (entry.first == key.regionId && compatible(entry.second.elemBytes))
        c = c.meet(entry.second.val);
    const auto refined = c.refineInterval(iv);
    if (refined.isBottom()) {
      s.second.setBottom(true);
      return;
    }
    if (refined.isPoint())
      c = c.meet(Congruence::constant(*refined.lo));
    if constexpr (std::is_same<NumState, GaugeState>::value) {
      const auto narrowed = GaugeDomain::refineValue(s.first, value, refined);
      if (!(narrowed == value)) {
        auto meet = [&](const GaugeValue &a, const GaugeValue &b) {
          const auto both = a.toInterval(s.first.counterBounds())
                                .intersect(b.toInterval(s.first.counterBounds()));
          // Refine both sets of counters; retain the existing cell's affine
          // form. The other form is still represented by its summary fact.
          auto result = GaugeDomain::refineValue(s.first, a.isTop() ? b : a, both);
          (void)GaugeDomain::refineValue(s.first, b, both);
          return result;
        };
        if (summary)
          numeric.refineSmashedWithFn(key.regionId, key.size, narrowed, meet);
        else
          numeric.refineCellWithFn(key, narrowed, meet);
      }
    } else if constexpr (std::is_same<NumState, OctagonState>::value) {
      if (!summary) {
        // Even an unchanged effective interval may represent a sparse/summary
        // constraint not yet propagated through the relational DBM.
        NumDomainT::refineRegionMemory(s.first, key, refined);
      } else if (!(refined == value)) {
        numeric.refineSmashedWithFn(
            key.regionId, key.size, refined,
            [](const Interval &a, const Interval &b) { return a.intersect(b); });
      }
    } else if (!(refined == value)) {
      auto meet = [](const Interval &a, const Interval &b) {
        return a.intersect(b);
      };
      if (summary)
        numeric.refineSmashedWithFn(key.regionId, key.size, refined, meet);
      else
        numeric.refineCellWithFn(key, refined, meet);
    }
    if (c != oldCongruence) {
      auto meet = [](const Congruence &a, const Congruence &b) {
        return a.meet(b);
      };
      if (summary)
        modular.refineSmashedWithFn(key.regionId, key.size, c, meet);
      else
        modular.refineCellWithFn(key, c, meet);
    }
  }

  // Existing domain operations intentionally accept partial reductions when
  // the work budget is exhausted. Call reduceWithStatus when completeness of
  // the supported exchanges must be inspected; raw widenings stay unreduced.
  State reduce(State s) const {
    return reduceWithStatus(std::move(s)).state;
  }

  const NumDomainT &numDom_;
  const CongruenceDomain &congDom_;
};

} // namespace sifa
} // namespace lotus
