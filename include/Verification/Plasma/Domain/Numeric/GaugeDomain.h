//===-- Verification/Plasma/Domain/GaugeDomain.h ----------------------------===//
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

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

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
  bool operator!=(const GaugeValue &o) const { return !(*this == o); }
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
  static std::optional<uint64_t> asConstantBytes(const GaugeValue &v,
                                                 uint64_t numBytes) {
    if (v.isBottom() || !v.lb.finite || !v.ub.finite ||
        !v.lb.coeffs.empty() || !v.ub.coeffs.empty() ||
        v.lb.constant != v.ub.constant || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << (numBytes * 8)) - 1);
    return static_cast<uint64_t>(v.lb.constant) & mask;
  }
  static GaugeValue fromConstantBytes(uint64_t rawBits, uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return GaugeValue::top();
    if (numBytes == 8)
      return GaugeValue::point(static_cast<int64_t>(rawBits));
    const unsigned bits = static_cast<unsigned>(numBytes * 8);
    const uint64_t mask = (uint64_t{1} << bits) - 1;
    uint64_t v = rawBits & mask;
    if (v & (uint64_t{1} << (bits - 1)))
      v |= ~mask;
    return GaugeValue::point(static_cast<int64_t>(v));
  }
  static std::optional<std::pair<int64_t, int64_t>>
  asSignedInterval(const GaugeValue &v) {
    if (v.isBottom() || !v.lb.finite || !v.ub.finite ||
        !v.lb.coeffs.empty() || !v.ub.coeffs.empty())
      return std::nullopt;
    return std::pair<int64_t, int64_t>{v.lb.constant, v.ub.constant};
  }
  static GaugeValue fromSignedInterval(int64_t lo, int64_t hi,
                                       uint64_t /*numBytes*/) {
    if (lo > hi)
      return GaugeValue::bottom();
    return GaugeValue::fromInterval(Interval{lo, hi, false});
  }
};

class GaugeState {
public:
  using ValueMap = llvm::DenseMap<const llvm::Value *, GaugeValue>;
  using PointerMap = llvm::DenseMap<const llvm::Value *, PointerAbstractValue>;
  using GaugeOffsetMap = llvm::DenseMap<const llvm::Value *, GaugeValue>;
  using CounterBoundMap = std::map<uintptr_t, Interval>;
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
    const auto &m = values_.read();
    auto it = m.find(v);
    return (it == m.end()) ? GaugeValue::top() : it->second;
  }
  void set(const llvm::Value *v, GaugeValue gv) {
    if (!v || isBottom_)
      return;
    if (gv.isBottom()) {
      setBottom(true);
      return;
    }
    if (gv.isTop()) {
      const auto &m = values_.read();
      if (m.find(v) == m.end())
        return;
      if (m.size() == 1) {
        values_.clear();
        return;
      }
      values_.write().erase(v);
    } else {
      const auto &m = values_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == gv)
        return;
      values_.write()[v] = std::move(gv);
    }
  }
  ValueMap &valuesWrite() { return values_.write(); }
  const ValueMap &values() const { return values_.read(); }

  CounterBoundMap &counterBounds() { return counterBounds_.write(); }
  const CounterBoundMap &counterBounds() const { return counterBounds_.read(); }
  const CounterBoundMap &counterBoundsRead() const {
    return counterBounds_.read();
  }
  Interval getCounterBound(uintptr_t cid) const {
    if (isBottom_)
      return Interval::bottom();
    const auto &m = counterBounds_.read();
    auto it = m.find(cid);
    return (it == m.end())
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
    const auto &cbRead = counterBounds_.read();
    auto cbIt = cbRead.find(cid);
    if (cbIt == cbRead.end() || !(cbIt->second == iv))
      counterBounds_.write()[cid] = iv;
    const auto &secRead = sections_.read();
    auto secIt = secRead.find(cid);
    if (secIt != secRead.end()) {
      if (!secIt->second.has_value() ||
          iv.intersect(Interval::point(*secIt->second)).isBottom())
        sections_.write().erase(cid);
    }
  }

  GaugeSectionState &sections() { return sections_.write(); }
  const GaugeSectionState &sections() const { return sections_.read(); }
  const GaugeSectionState &sectionsRead() const { return sections_.read(); }
  std::optional<int64_t> getSection(uintptr_t cid) const {
    if (isBottom_)
      return std::nullopt;
    const auto &m = sections_.read();
    auto it = m.find(cid);
    if (it == m.end())
      return std::nullopt;
    return it->second;
  }
  void setSection(uintptr_t cid, std::optional<int64_t> val) {
    if (isBottom_)
      return;
    if (!val) {
      clearSection(cid);
      return;
    }
    if (*val < 0) {
      setBottom(true);
      return;
    }
    const auto &m = sections_.read();
    auto it = m.find(cid);
    if (it != m.end() && it->second == *val)
      return;
    sections_.write()[cid] = *val;
  }
  void clearSection(uintptr_t cid) {
    const auto &m = sections_.read();
    if (m.find(cid) == m.end())
      return;
    if (m.size() == 1) {
      sections_.clear();
      return;
    }
    sections_.write().erase(cid);
  }

  /// Explicit counter lifecycle methods (IKOS SectionDomain + GaugeDomain).
  void counterInit(uintptr_t cid, int64_t initVal = 0);
  void counterMark(uintptr_t cid);
  void counterIncrement(uintptr_t cid, int64_t delta);
  void counterUnmark(uintptr_t cid);
  void counterForget(uintptr_t cid);

  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }
  const RegionMap &regionMemoryRead() const { return regionMemory_.read(); }
  PointerRegionMap &pointerRegionMemory() {
    return pointerRegionMemory_.write();
  }
  const PointerRegionMap &pointerRegionMemory() const {
    return pointerRegionMemory_.read();
  }
  const PointerRegionMap &pointerRegionMemoryRead() const {
    return pointerRegionMemory_.read();
  }
  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    const auto &m = pointers_.read();
    auto it = m.find(v);
    if (it == m.end())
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
      const auto &pm = pointers_.read();
      if (pm.find(v) != pm.end()) {
        if (pm.size() == 1)
          pointers_.clear();
        else
          pointers_.write().erase(v);
      }
      const auto &om = pointerGaugeOffsets_.read();
      if (om.find(v) != om.end()) {
        if (om.size() == 1)
          pointerGaugeOffsets_.clear();
        else
          pointerGaugeOffsets_.write().erase(v);
      }
      return;
    }
    if (p.isDefinitelyNull()) {
      const auto &om = pointerGaugeOffsets_.read();
      if (om.find(v) != om.end()) {
        if (om.size() == 1)
          pointerGaugeOffsets_.clear();
        else
          pointerGaugeOffsets_.write().erase(v);
      }
    } else {
      const auto &om = pointerGaugeOffsets_.read();
      auto offIt = om.find(v);
      if (offIt != om.end() &&
          offIt->second.toInterval(counterBounds_.read())
              .intersect(p.offset)
              .isBottom()) {
        if (om.size() == 1)
          pointerGaugeOffsets_.clear();
        else
          pointerGaugeOffsets_.write().erase(v);
      }
    }
    const auto &pm = pointers_.read();
    auto it = pm.find(v);
    if (it != pm.end() && it->second == p)
      return;
    pointers_.write()[v] = std::move(p);
  }
  PointerMap &pointers() { return pointers_.write(); }
  const PointerMap &pointers() const { return pointers_.read(); }
  const PointerMap &pointersRead() const { return pointers_.read(); }
  std::optional<GaugeValue> getPointerGaugeOffset(const llvm::Value *v) const {
    if (isBottom_ || !v)
      return std::nullopt;
    const auto &m = pointerGaugeOffsets_.read();
    auto it = m.find(v);
    if (it == m.end())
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
    if (gv.isTop()) {
      const auto &m = pointerGaugeOffsets_.read();
      if (m.find(v) == m.end())
        return;
      if (m.size() == 1) {
        pointerGaugeOffsets_.clear();
        return;
      }
      pointerGaugeOffsets_.write().erase(v);
    } else {
      const auto &m = pointerGaugeOffsets_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == gv)
        return;
      pointerGaugeOffsets_.write()[v] = std::move(gv);
    }
  }
  GaugeOffsetMap &pointerGaugeOffsets() {
    return pointerGaugeOffsets_.write();
  }
  const GaugeOffsetMap &pointerGaugeOffsets() const {
    return pointerGaugeOffsets_.read();
  }
  const GaugeOffsetMap &pointerGaugeOffsetsRead() const {
    return pointerGaugeOffsets_.read();
  }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_.write(); }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_.read();
  }
  const std::set<uint32_t> &zeroInitRegionsRead() const {
    return zeroInitRegions_.read();
  }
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
  bool operator!=(const GaugeState &o) const { return !(*this == o); }

  void print(llvm::raw_ostream &out) const;

private:
  friend class GaugeDomain;

  template <typename T> class CowStorage {
  public:
    CowStorage() : ptr_(emptyShared()) {}
    CowStorage(const CowStorage &) = default;
    CowStorage &operator=(const CowStorage &) = default;
    CowStorage(CowStorage &&other) noexcept : ptr_(std::move(other.ptr_)) {
      other.ptr_ = emptyShared();
    }
    CowStorage &operator=(CowStorage &&other) noexcept {
      if (this != &other) {
        ptr_ = std::move(other.ptr_);
        other.ptr_ = emptyShared();
      }
      return *this;
    }

    const T &read() const { return *ptr_; }
    T &write() {
      ensureUnique();
      return *ptr_;
    }
    void clear() { ptr_ = emptyShared(); }
    bool sameBacking(const CowStorage &other) const {
      return ptr_ == other.ptr_;
    }
    bool operator==(const CowStorage &other) const {
      return ptr_ == other.ptr_ || *ptr_ == *other.ptr_;
    }
    bool operator!=(const CowStorage &other) const { return !(*this == other); }

  private:
    static const std::shared_ptr<T> &emptyShared() {
      static const std::shared_ptr<T> empty = std::make_shared<T>();
      return empty;
    }
    void ensureUnique() {
      if (ptr_.use_count() > 1)
        ptr_ = std::make_shared<T>(*ptr_);
    }

    std::shared_ptr<T> ptr_;
  };

  bool isBottom_ = false;
  CowStorage<ValueMap> values_;
  CowStorage<CounterBoundMap> counterBounds_;
  CowStorage<GaugeSectionState> sections_;
  CowStorage<RegionMap> regionMemory_;
  CowStorage<PointerMap> pointers_;
  CowStorage<GaugeOffsetMap> pointerGaugeOffsets_;
  CowStorage<PointerRegionMap> pointerRegionMemory_;
  CowStorage<std::set<uint32_t>> zeroInitRegions_;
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
  /// Sound conjunction of two affine gauge states: aligns functionally
  /// matched counters, separates unrelated existential counters, preserves
  /// affine forms from both operands, and cross-refines counter/interval bounds.
  State meet(const State &a, const State &b) const override;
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
  bool supportsBackwardPost() const override { return true; }
  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override;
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

  State forget(State s, const llvm::Value *v) const;
  State forget(State s, const std::vector<const llvm::Value *> &vars) const;
  State project(State s, const std::set<const llvm::Value *> &keep) const;
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const;
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const;
  State minimize(State s) const;

  bool supportsForget() const override { return true; }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    return forget(std::move(s), vars);
  }
  bool supportsProject() const override { return true; }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    return project(std::move(s), keep);
  }
  bool supportsRename() const override { return true; }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    return rename(std::move(s), names);
  }
  bool supportsExpand() const override { return true; }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    return expand(std::move(s), var, newVar);
  }
  bool supportsMinimize() const override { return true; }
  State minimizeState(State s) const override { return minimize(std::move(s)); }

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
