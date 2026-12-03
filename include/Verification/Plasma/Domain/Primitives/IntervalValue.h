//===-- Verification/Plasma/Domain/Primitives/IntervalValue.h ---------------===//
//
// Mathematical intervals with signed 64-bit finite bounds. Machine arithmetic
// is handled by MachineInteger.h; unrepresentable bounds round outward.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace lotus {
namespace plasma {

namespace interval_detail {
struct Endpoint {
  int infinity = 0;
  __int128 value = 0;
  static Endpoint lower(std::optional<int64_t> value) {
    return value ? Endpoint{0, *value} : Endpoint{-1, 0};
  }
  static Endpoint upper(std::optional<int64_t> value) {
    return value ? Endpoint{0, *value} : Endpoint{1, 0};
  }
  int sign() const {
    return infinity ? infinity : (value > 0 ? 1 : value < 0 ? -1 : 0);
  }
  bool operator<(const Endpoint &other) const {
    if (infinity != other.infinity)
      return infinity < other.infinity;
    return infinity == 0 && value < other.value;
  }
};
std::optional<int64_t> lowerBound(const Endpoint &bound);
std::optional<int64_t> upperBound(const Endpoint &bound);
Endpoint multiply(Endpoint a, Endpoint b);
Endpoint divide(Endpoint a, Endpoint b);
} // namespace interval_detail

struct SatisfyingInputs;

struct Interval {
  std::optional<int64_t> lo;
  std::optional<int64_t> hi;
  /// True iff this interval represents bottom (empty set). When false and both
  /// lo/hi nullopt, interval is top.
  bool isBottom_ = false;

  static Interval bottom() {
    Interval i;
    i.isBottom_ = true;
    return i;
  }
  static Interval top() { return {std::nullopt, std::nullopt, false}; }
  static Interval point(int64_t p) { return {p, p, false}; }
  bool isBottom() const { return isBottom_ || (lo && hi && *lo > *hi); }
  bool isTop() const { return !isBottom_ && !lo && !hi; }
  bool isUnbounded() const { return !lo || !hi; }

  bool hasLower() const { return lo.has_value(); }
  bool hasUpper() const { return hi.has_value(); }
  int64_t getLower() const { return lo.value_or(0); }
  int64_t getUpper() const { return hi.value_or(0); }
  bool isPoint() const { return !isBottom() && lo && hi && *lo == *hi; }
  bool containsZero() const {
    if (isBottom())
      return false;
    return (!lo || *lo <= 0) && (!hi || *hi >= 0);
  }

  /// Hull (join): [min(lo,rhs.lo), max(hi,rhs.hi)]. Bottom is identity for
  /// join.
  Interval join(const Interval &rhs) const;
  Interval widen(const Interval &rhs) const;
  /// Widening against a sorted ascending vector of integer thresholds.
  Interval widenWithThresholds(const Interval &rhs,
                               const std::vector<int64_t> &thresholds) const;
  /// Descending narrowing: replaces unbounded/looser bounds with rhs bounds.
  Interval narrow(const Interval &rhs) const;
  /// Classical terminating narrowing: only tightens infinite endpoints.
  Interval narrowDescending(const Interval &rhs) const;
  /// IKOS-style threshold narrowing against a sorted ascending vector of
  /// integer thresholds: tightens infinite endpoints or endpoints matching a
  /// threshold.
  Interval narrowWithThresholds(const Interval &rhs,
                                const std::vector<int64_t> &thresholds) const;
  Interval negate() const;
  Interval add(const Interval &rhs) const;
  Interval subtract(const Interval &rhs) const;
  Interval multiply(const Interval &rhs) const;
  Interval divide(const Interval &rhs) const;
  Interval intersect(const Interval &rhs) const;
  Interval complement() const;

  SatisfyingInputs satisfyEqual(const Interval &rhs) const;
  SatisfyingInputs satisfyDistinct(const Interval &rhs) const;
  SatisfyingInputs satisfyLessOrEqual(const Interval &rhs) const;
  SatisfyingInputs satisfyGreaterOrEqual(const Interval &rhs) const;

  bool operator==(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return isBottom() == rhs.isBottom();
    return lo == rhs.lo && hi == rhs.hi;
  }
  bool operator!=(const Interval &rhs) const { return !(*this == rhs); }
};

struct IntervalRegionOps {
  static Interval top() { return Interval::top(); }
  static bool isTop(const Interval &i) { return i.isTop(); }
  static Interval join(const Interval &a, const Interval &b) {
    return a.join(b);
  }
  static Interval widen(const Interval &a, const Interval &b) {
    return a.widen(b);
  }
  static Interval meet(const Interval &a, const Interval &b) {
    return a.intersect(b);
  }
  static bool leq(const Interval &ia, const Interval &ib) {
    if (ia.isBottom())
      return true;
    if (ib.isBottom())
      return false;
    if (ib.lo.has_value() && (!ia.lo.has_value() || *ia.lo < *ib.lo))
      return false;
    if (ib.hi.has_value() && (!ia.hi.has_value() || *ia.hi > *ib.hi))
      return false;
    return true;
  }
  static bool equals(const Interval &a, const Interval &b) { return a == b; }
};

struct SatisfyingInputs {
  Interval lhs;
  Interval rhs;
  SatisfyingInputs() = default;
  explicit SatisfyingInputs(const Interval &lhsAndRhs)
      : lhs(lhsAndRhs), rhs(lhsAndRhs) {}
  SatisfyingInputs(const Interval &l, const Interval &r) : lhs(l), rhs(r) {}
  const Interval &getLhs() const { return lhs; }
  const Interval &getRhs() const { return rhs; }
  SatisfyingInputs swap() const { return SatisfyingInputs(rhs, lhs); }
};

} // namespace plasma
} // namespace lotus
