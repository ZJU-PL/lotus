//===-- Verification/Sifa/Domain/GaugeDomain.h ----------------------------===//
//
// Gauge abstract domain (Venet CAV 2012):
// Tracks per-variable linear counter bounds [c0 + sum c_k * lambda_k,
// d0 + sum d_k * lambda_k] over non-negative loop trip-counters lambda_k >= 0,
// plus region memory and pointer abstract values. Enables exact strided and
// multi-induction loop bounds (e.g., p = 4 * i, i < n => p <= 4n - 4)
// with zero external library dependencies.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Value.h"

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Primitives/IntervalValue.h"
#include "Verification/Sifa/Domain/Primitives/LinearConstraints.h"
#include "Verification/Sifa/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace sifa {

/// Affine alignment entry mapping a source counter `c_src` to
/// `target + shift` (i.e. `c_src = target + shift`).
struct GaugeCounterMapEntry {
  uintptr_t target = 0;
  int64_t shift = 0;
};
using GaugeCounterMap = std::map<uintptr_t, GaugeCounterMapEntry>;

/// Section domain state (IKOS ConstantDomain `_sections`): maps each active
/// counter ID to its known constant section value `k = c` (`c >= 0`), or
/// absent/`std::nullopt` for Top.
using GaugeSectionState = std::map<uintptr_t, std::optional<int64_t>>;

/// Linear expression over non-negative counters: constant + sum(c_k *
/// lambda_k). An absent `isFinite` denotes -infinity (for lower) or +infinity
/// (for upper).
struct GaugeBound {
  bool finite = false;
  bool isLower = true;
  int64_t constant = 0;
  std::map<uintptr_t, int64_t> coeffs;

  static GaugeBound negInf() {
    GaugeBound g;
    g.finite = false;
    g.isLower = true;
    return g;
  }
  static GaugeBound posInf() {
    GaugeBound g;
    g.finite = false;
    g.isLower = false;
    return g;
  }
  static GaugeBound point(int64_t c, bool lower) {
    GaugeBound g;
    g.finite = true;
    g.isLower = lower;
    g.constant = c;
    return g;
  }

  bool isConstant() const { return finite && coeffs.empty(); }

  std::optional<int64_t>
  evalMin(const std::map<uintptr_t, Interval> &cBounds) const;
  std::optional<int64_t>
  evalMax(const std::map<uintptr_t, Interval> &cBounds) const;

  GaugeBound add(const GaugeBound &rhs) const;
  GaugeBound sub(const GaugeBound &rhs, bool resultIsLower) const;
  GaugeBound negate(bool resultIsLower) const;
  GaugeBound scale(int64_t factor, bool resultIsLower) const;
  GaugeBound shiftCounter(uintptr_t cid, int64_t delta) const;
  GaugeBound remapCounters(const GaugeCounterMap &mapping) const;
  GaugeBound widen(const GaugeBound &next,
                   const std::vector<int64_t> &thresholds = {}) const;
  /// Coefficient-wise partial order over non-negative counters (Venet 2012).
  bool leq(const GaugeBound &rhs) const;

  bool operator==(const GaugeBound &o) const {
    return finite == o.finite && isLower == o.isLower &&
           (!finite || (constant == o.constant && coeffs == o.coeffs));
  }
  bool operator!=(const GaugeBound &o) const { return !(*this == o); }
};

struct GaugeValue {
  GaugeValue() = default;
  GaugeValue(const Interval &iv) { *this = fromInterval(iv); }
  bool isBottom_ = false;
  GaugeBound lb = GaugeBound::negInf();
  GaugeBound ub = GaugeBound::posInf();

  static GaugeValue bottom() {
    GaugeValue g;
    g.isBottom_ = true;
    return g;
  }
  static GaugeValue top() { return GaugeValue{}; }
  static GaugeValue point(int64_t c) {
    GaugeValue g;
    g.lb = GaugeBound::point(c, true);
    g.ub = GaugeBound::point(c, false);
    return g;
  }
  static GaugeValue fromInterval(const Interval &iv) {
    if (iv.isBottom())
      return bottom();
    GaugeValue g;
    g.lb = iv.lo ? GaugeBound::point(*iv.lo, true) : GaugeBound::negInf();
    g.ub = iv.hi ? GaugeBound::point(*iv.hi, false) : GaugeBound::posInf();
    return g;
  }

  bool isBottom() const { return isBottom_; }
  bool isTop() const { return !isBottom_ && !lb.finite && !ub.finite; }

  Interval toInterval(const std::map<uintptr_t, Interval> &cBounds) const;
  GaugeValue join(const GaugeValue &rhs,
                  const std::map<uintptr_t, Interval> &aBounds,
                  const std::map<uintptr_t, Interval> &bBounds) const;
  GaugeValue add(const GaugeValue &rhs) const;
  GaugeValue sub(const GaugeValue &rhs) const;
  GaugeValue negate() const { return scale(-1); }
  GaugeValue scale(int64_t k) const;
  /// Multiplication by an interval (IKOS Gauge * Interval).
  GaugeValue multiply(const Interval &iv) const;
  /// Exact affine division when every finite coefficient is divisible by k.
  /// Returns nullopt when truncation would destroy the gauge form.
  std::optional<GaugeValue> divideExact(int64_t k) const;
  /// Coalesce (eliminate) counter \p cid using its interval bound \p bound.
  GaugeValue coalesceCounter(uintptr_t cid, const Interval &bound) const;
  GaugeValue shiftCounter(uintptr_t cid, int64_t delta) const;
  GaugeValue remapCounters(const GaugeCounterMap &mapping) const;
  GaugeValue widen(const GaugeValue &next,
                   const std::vector<int64_t> &thresholds = {}) const;
  /// IKOS-style linear interpolation widening over counter \p k moving from
  /// constant section \p u to section \p v (constant or Top when nullopt).
  GaugeValue widenInterpol(const GaugeValue &other, uintptr_t k, int64_t u,
                           std::optional<int64_t> v) const;
  /// Classical terminating descending narrowing: tightens only infinite bounds.
  GaugeValue narrowDescending(const GaugeValue &next) const;
  GaugeValue
  narrowWithThresholds(const GaugeValue &next,
                       const std::vector<int64_t> &thresholds) const;

  bool operator==(const GaugeValue &o) const {
    if (isBottom_ || o.isBottom_)
      return isBottom_ == o.isBottom_;
    return lb == o.lb && ub == o.ub;
  }
};

struct GaugeRegionOps {
  static GaugeValue top() { return GaugeValue::top(); }
  static bool isTop(const GaugeValue &v) { return v.isTop(); }
  static GaugeValue join(const GaugeValue &a, const GaugeValue &b) {
    return a.join(b, {}, {});
  }
  static GaugeValue widen(const GaugeValue &a, const GaugeValue &b) {
    return a.widen(b);
  }
  static bool leq(const GaugeValue &a, const GaugeValue &b) {
    if (a.isBottom() || b.isTop())
      return true;
    if (b.isBottom())
      return false;
    // Counters are nonnegative. Coefficientwise domination is sufficient
    // even when a join changed the affine coefficients of a memory bound.
    auto boundLeq = [](const GaugeBound &left, const GaugeBound &right) {
      if (left.constant > right.constant)
        return false;
      for (const auto &term : left.coeffs) {
        const auto other = right.coeffs.find(term.first);
        if (term.second > (other == right.coeffs.end() ? 0 : other->second))
          return false;
      }
      for (const auto &term : right.coeffs)
        if (!left.coeffs.count(term.first) && term.second < 0)
          return false;
      return true;
    };
    return (!b.lb.finite || (a.lb.finite && boundLeq(b.lb, a.lb))) &&
           (!b.ub.finite || (a.ub.finite && boundLeq(a.ub, b.ub)));
  }
  static bool equals(const GaugeValue &a, const GaugeValue &b) {
    return a == b;
  }
};

class GaugeState {
public:
  using RegionMap = RegionMemoryMap<GaugeValue, GaugeRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  GaugeState() = default;
  explicit GaugeState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (b) {
      values_.clear();
      counterBounds_.clear();
      sections_.clear();
      regionMemory_.clear();
      pointers_.clear();
      pointerGaugeOffsets_.clear();
      pointerRegionMemory_.clear();
      zeroInitRegions_.clear();
    }
  }

  GaugeValue get(const llvm::Value *v) const {
    if (isBottom_)
      return GaugeValue::bottom();
    auto it = values_.find(v);
    return (it == values_.end()) ? GaugeValue::top() : it->second;
  }
  void set(const llvm::Value *v, GaugeValue gv) {
    if (!v || isBottom_)
      return;
    if (gv.isBottom()) {
      setBottom(true);
      return;
    }
    if (gv.isTop())
      values_.erase(v);
    else
      values_[v] = std::move(gv);
  }
  const std::unordered_map<const llvm::Value *, GaugeValue> &values() const {
    return values_;
  }

  std::map<uintptr_t, Interval> &counterBounds() { return counterBounds_; }
  const std::map<uintptr_t, Interval> &counterBounds() const {
    return counterBounds_;
  }
  Interval getCounterBound(uintptr_t cid) const {
    if (isBottom_)
      return Interval::bottom();
    auto it = counterBounds_.find(cid);
    return (it == counterBounds_.end())
               ? Interval{int64_t{0}, std::nullopt, false}
               : it->second;
  }
  void setCounterBound(uintptr_t cid, Interval iv) {
    if (isBottom_)
      return;
    iv = iv.intersect(Interval{0, std::nullopt, false});
    if (iv.isBottom()) {
      setBottom(true);
      return;
    }
    if (!iv.lo || *iv.lo < 0)
      iv.lo = 0;
    counterBounds_[cid] = iv;
    auto secIt = sections_.find(cid);
    if (secIt != sections_.end()) {
      if (!secIt->second.has_value() ||
          iv.intersect(Interval::point(*secIt->second)).isBottom())
        sections_.erase(secIt);
    }
  }

  GaugeSectionState &sections() { return sections_; }
  const GaugeSectionState &sections() const { return sections_; }
  std::optional<int64_t> getSection(uintptr_t cid) const {
    if (isBottom_)
      return std::nullopt;
    auto it = sections_.find(cid);
    if (it == sections_.end())
      return std::nullopt;
    return it->second;
  }
  void setSection(uintptr_t cid, std::optional<int64_t> val) {
    if (isBottom_)
      return;
    if (!val) {
      sections_.erase(cid);
      return;
    }
    if (*val < 0) {
      setBottom(true);
      return;
    }
    sections_[cid] = *val;
  }
  void clearSection(uintptr_t cid) { sections_.erase(cid); }

  /// Explicit counter lifecycle methods (IKOS SectionDomain + GaugeDomain).
  void counterInit(uintptr_t cid, int64_t initVal = 0);
  void counterMark(uintptr_t cid);
  void counterIncrement(uintptr_t cid, int64_t delta);
  void counterUnmark(uintptr_t cid);
  void counterForget(uintptr_t cid);

  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  PointerRegionMap &pointerRegionMemory() { return pointerRegionMemory_; }
  const PointerRegionMap &pointerRegionMemory() const {
    return pointerRegionMemory_;
  }
  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    auto it = pointers_.find(v);
    if (it == pointers_.end())
      return std::nullopt;
    return it->second;
  }
  void setPointer(const llvm::Value *v, PointerAbstractValue p) {
    if (!v || isBottom_)
      return;
    if (p.isBottom()) {
      setBottom(true);
      return;
    }
    if (p.isTop()) {
      pointers_.erase(v);
      pointerGaugeOffsets_.erase(v);
      return;
    }
    if (p.isDefinitelyNull()) {
      pointerGaugeOffsets_.erase(v);
    } else {
      auto offIt = pointerGaugeOffsets_.find(v);
      if (offIt != pointerGaugeOffsets_.end() &&
          offIt->second.toInterval(counterBounds_)
              .intersect(p.offset)
              .isBottom()) {
        pointerGaugeOffsets_.erase(offIt);
      }
    }
    pointers_[v] = std::move(p);
  }
  std::unordered_map<const llvm::Value *, PointerAbstractValue> &pointers() {
    return pointers_;
  }
  const std::unordered_map<const llvm::Value *, PointerAbstractValue> &
  pointers() const {
    return pointers_;
  }
  std::optional<GaugeValue> getPointerGaugeOffset(const llvm::Value *v) const {
    if (isBottom_ || !v)
      return std::nullopt;
    auto it = pointerGaugeOffsets_.find(v);
    if (it == pointerGaugeOffsets_.end())
      return std::nullopt;
    return it->second;
  }
  void setPointerGaugeOffset(const llvm::Value *v, GaugeValue gv) {
    if (!v || isBottom_)
      return;
    if (gv.isBottom()) {
      setBottom(true);
      return;
    }
    if (gv.isTop())
      pointerGaugeOffsets_.erase(v);
    else
      pointerGaugeOffsets_[v] = std::move(gv);
  }
  std::unordered_map<const llvm::Value *, GaugeValue> &pointerGaugeOffsets() {
    return pointerGaugeOffsets_;
  }
  const std::unordered_map<const llvm::Value *, GaugeValue> &
  pointerGaugeOffsets() const {
    return pointerGaugeOffsets_;
  }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const { return zeroInitRegions_; }
  void clearRegionMemory() {
    regionMemory_.clear();
    pointerRegionMemory_.clear();
    zeroInitRegions_.clear();
  }

  bool operator==(const GaugeState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return values_ == o.values_ && counterBounds_ == o.counterBounds_ &&
           sections_ == o.sections_ && regionMemory_ == o.regionMemory_ &&
           pointers_ == o.pointers_ &&
           pointerGaugeOffsets_ == o.pointerGaugeOffsets_ &&
           pointerRegionMemory_ == o.pointerRegionMemory_ &&
           zeroInitRegions_ == o.zeroInitRegions_;
  }

  void print(llvm::raw_ostream &out) const;

private:
  bool isBottom_ = false;
  std::unordered_map<const llvm::Value *, GaugeValue> values_;
  std::map<uintptr_t, Interval> counterBounds_;
  GaugeSectionState sections_;
  RegionMap regionMemory_;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers_;
  std::unordered_map<const llvm::Value *, GaugeValue> pointerGaugeOffsets_;
  PointerRegionMap pointerRegionMemory_;
  std::set<uint32_t> zeroInitRegions_;
};

class GaugeDomain final : public AbstractDomain<Transition, GaugeState> {
public:
  using State = GaugeState;
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &entry : state.values())
      result.push_back(entry.first);
    return result;
  }

  GaugeDomain() = default;
  explicit GaugeDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  GaugeDomain(const BlockTransferPolicy *policy,
              lotus::AliasAnalysisWrapper *aa,
              const HeapRegionOracle *oracle = nullptr)
      : blockTransferPolicy_(policy), aliasAnalysis_(aa), oracle_(oracle) {}

  void setBlockTransferPolicy(const BlockTransferPolicy *policy) {
    blockTransferPolicy_ = policy;
  }
  const BlockTransferPolicy *getBlockTransferPolicy() const {
    return blockTransferPolicy_;
  }
  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    aliasAnalysis_ = aa;
    ownedOracle_.reset();
    ownedOracleModule_ = nullptr;
  }
  void setRegionOracle(const HeapRegionOracle *oracle) { oracle_ = oracle; }
  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  bool leq(const State &a, const State &b) const override;
  State join(const State &a, const State &b) const override;
  State widen(const State &previous, const State &next) const override;
  State
  widenWithThresholds(const State &previous, const State &next,
                      const std::vector<int64_t> &thresholds) const override;
  /// Strongest representable conjunction of two affine gauge states.
  State meet(const State &previous, const State &next) const override {
    return narrow(previous, next);
  }
  bool supportsMeet() const override { return true; }
  State narrow(const State &previous, const State &next) const override;
  /// Classical terminating descending narrowing: only tightens infinite
  /// lower/upper gauge bounds and infinite counter bounds.
  State narrowDescending(const State &prev, const State &next) const;
  State narrowWithThresholds(
      const State &previous, const State &next,
      const std::vector<int64_t> &thresholds) const override;
  bool supportsNarrowing() const override { return true; }
  bool prefersImmediateInterpolationWidening() const override { return true; }

  State post(const Transition &t, const State &in) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  struct CounterAlignment {
    GaugeCounterMap mapping;
    bool contradiction = false;
  };
  /// Infer an explicit counter alignment mapping counters in \p source to
  /// counters in \p target (`c_src = target + shift`). When
  /// \p requireFunctional is true (for narrowing), only counters functionally
  /// determined by shared exact single-counter equalities are mapped.
  static CounterAlignment inferCounterAlignment(const State &target,
                                                const State &source,
                                                bool requireFunctional = false);
  /// Rewrite \p source by applying \p mapping to all scalar values, memory
  /// values, and counter bounds.
  static State remapStateCounters(const State &source,
                                  const GaugeCounterMap &mapping);

  static void counterInit(State &state, uintptr_t counter, int64_t value = 0);
  static void counterMark(State &state, uintptr_t counter);
  static void counterIncrement(State &state, uintptr_t counter, int64_t delta);
  static void counterUnmark(State &state, uintptr_t counter);
  static void counterForget(State &state, uintptr_t counter);
  /// Refine a scalar or memory gauge and its counters by an interval constraint.
  /// Affine bounds remain symbolic when the conjunction is not representable
  /// by a single tighter bound.
  static GaugeValue refineValue(State &state, GaugeValue value,
                                const Interval &iv);
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);
  /// Evaluate each linear constraint symbolically through gauges to tighten
  /// counter bounds and variable intervals.
  static void addConstraints(State &state,
                             const std::vector<LinearConstraint> &constraints);
  static Interval queryInterval(const State &state, const llvm::Value *v);
  static GaugeValue queryPointerGaugeOffset(const State &state,
                                            const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus
