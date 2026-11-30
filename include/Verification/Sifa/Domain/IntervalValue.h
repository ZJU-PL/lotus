//===-- Verification/Sifa/Domain/IntervalValue.h --------------------------===//
//
// Core signed 64-bit Interval lattice value and RegionMemoryMap operations.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace lotus {
namespace sifa {

struct SatisfyingInputs;

/// Single interval [lo, hi]; unbounded when optional is nullopt
/// (Ultimate-aligned). Bottom = empty set; top = [-inf, +inf] (no bounds).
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

  /// Ultimate: hasLower/hasUpper — finite bound.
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
  Interval join(const Interval &rhs) const {
    if (isBottom())
      return rhs;
    if (rhs.isBottom())
      return *this;
    Interval r;
    r.lo = (lo && rhs.lo) ? std::optional<int64_t>(std::min(*lo, *rhs.lo))
                          : std::nullopt;
    r.hi = (hi && rhs.hi) ? std::optional<int64_t>(std::max(*hi, *rhs.hi))
                          : std::nullopt;
    return r;
  }
  /// Standard widening (Ultimate-aligned). Bottom is identity.
  Interval widen(const Interval &rhs) const {
    if (isBottom())
      return rhs;
    if (rhs.isBottom())
      return *this;
    Interval r;
    r.lo = (!lo || !rhs.lo || *rhs.lo < *lo) ? std::nullopt : lo;
    r.hi = (!hi || !rhs.hi || *rhs.hi > *hi) ? std::nullopt : hi;
    return r;
  }
  /// Widening against a sorted ascending vector of integer thresholds.
  Interval widenWithThresholds(const Interval &rhs,
                               const std::vector<int64_t> &thresholds) const {
    if (isBottom())
      return rhs;
    if (rhs.isBottom())
      return *this;
    if (thresholds.empty())
      return widen(rhs);
    Interval r;
    if (!lo) {
      r.lo = std::nullopt;
    } else if (!rhs.lo) {
      r.lo = std::nullopt;
    } else if (*rhs.lo < *lo) {
      auto it = std::upper_bound(thresholds.begin(), thresholds.end(), *rhs.lo);
      if (it == thresholds.begin())
        r.lo = std::nullopt;
      else
        r.lo = *std::prev(it);
    } else {
      r.lo = lo;
    }
    if (!hi) {
      r.hi = std::nullopt;
    } else if (!rhs.hi) {
      r.hi = std::nullopt;
    } else if (*rhs.hi > *hi) {
      auto it = std::lower_bound(thresholds.begin(), thresholds.end(), *rhs.hi);
      if (it == thresholds.end())
        r.hi = std::nullopt;
      else
        r.hi = *it;
    } else {
      r.hi = hi;
    }
    return r;
  }
  /// Descending narrowing: replaces unbounded/looser bounds with rhs bounds.
  Interval narrow(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    std::optional<int64_t> nl =
        (lo && rhs.lo) ? std::max(*lo, *rhs.lo) : (rhs.lo ? rhs.lo : lo);
    std::optional<int64_t> nh =
        (hi && rhs.hi) ? std::min(*hi, *rhs.hi) : (rhs.hi ? rhs.hi : hi);
    if (nl && nh && *nl > *nh)
      return bottom();
    return {nl, nh, false};
  }
  Interval negate() const {
    if (isBottom())
      return bottom();
    Interval r;
    if (hi) {
      int64_t negHi;
      if (!__builtin_sub_overflow(int64_t{0}, *hi, &negHi))
        r.lo = negHi;
    }
    if (lo) {
      int64_t negLo;
      if (!__builtin_sub_overflow(int64_t{0}, *lo, &negLo))
        r.hi = negLo;
    }
    return r;
  }
  Interval add(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    Interval r;
    if (lo && rhs.lo) {
      int64_t sum;
      r.lo = __builtin_add_overflow(*lo, *rhs.lo, &sum)
                 ? std::nullopt
                 : std::optional<int64_t>(sum);
    }
    if (hi && rhs.hi) {
      int64_t sum;
      r.hi = __builtin_add_overflow(*hi, *rhs.hi, &sum)
                 ? std::nullopt
                 : std::optional<int64_t>(sum);
    }
    return r;
  }
  Interval subtract(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    Interval r;
    if (lo && rhs.hi) {
      int64_t diff;
      r.lo = __builtin_sub_overflow(*lo, *rhs.hi, &diff)
                 ? std::nullopt
                 : std::optional<int64_t>(diff);
    }
    if (hi && rhs.lo) {
      int64_t diff;
      r.hi = __builtin_sub_overflow(*hi, *rhs.lo, &diff)
                 ? std::nullopt
                 : std::optional<int64_t>(diff);
    }
    return r;
  }
  /// Ultimate-aligned: [a,b]*[c,d] = [min(ac,ad,bc,bd), max(ac,ad,bc,bd)].
  /// Uses overflow-safe multiplication; returns top on any overflow.
  Interval multiply(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    if (!lo || !hi || !rhs.lo || !rhs.hi)
      return top();
    int64_t v00, v01, v10, v11;
    if (__builtin_mul_overflow(*lo, *rhs.lo, &v00) ||
        __builtin_mul_overflow(*lo, *rhs.hi, &v01) ||
        __builtin_mul_overflow(*hi, *rhs.lo, &v10) ||
        __builtin_mul_overflow(*hi, *rhs.hi, &v11))
      return top();
    return {std::min({v00, v01, v10, v11}), std::max({v00, v01, v10, v11}),
            false};
  }
  /// Ultimate: divide; containsZero(rhs) => top.
  Interval divide(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    if (rhs.containsZero())
      return top();
    if (!lo || !hi || !rhs.lo || !rhs.hi)
      return top();
    auto safeDiv = [](int64_t a, int64_t b, int64_t &out) -> bool {
      if (b == 0 || (a == std::numeric_limits<int64_t>::min() && b == -1))
        return false;
      out = a / b;
      return true;
    };
    int64_t v00, v01, v10, v11;
    if (!safeDiv(*lo, *rhs.lo, v00) || !safeDiv(*lo, *rhs.hi, v01) ||
        !safeDiv(*hi, *rhs.lo, v10) || !safeDiv(*hi, *rhs.hi, v11))
      return top();
    return {std::min({v00, v01, v10, v11}), std::max({v00, v01, v10, v11}),
            false};
  }
  /// Ultimate: intersect — [max(lo,rhs.lo), min(hi,rhs.hi)]; unbounded sides
  /// preserved.
  Interval intersect(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    std::optional<int64_t> l =
        (lo && rhs.lo) ? std::max(*lo, *rhs.lo) : (lo ? lo : rhs.lo);
    std::optional<int64_t> h =
        (hi && rhs.hi) ? std::min(*hi, *rhs.hi) : (hi ? hi : rhs.hi);
    if (l && h && *l > *h)
      return bottom();
    Interval r;
    r.lo = l;
    r.hi = h;
    r.isBottom_ = false;
    return r;
  }
  /// Ultimate: complement — one half when half-unbounded; top when fully
  /// unbounded; bottom when empty.
  Interval complement() const {
    if (isBottom())
      return top();
    if (!hasLower() && !hasUpper())
      return bottom();
    if (hasLower() && !hasUpper()) {
      if (*lo == std::numeric_limits<int64_t>::min())
        return bottom();
      return {std::nullopt, std::optional<int64_t>(*lo - 1), false};
    }
    if (!hasLower() && hasUpper()) {
      if (*hi == std::numeric_limits<int64_t>::max())
        return bottom();
      return {std::optional<int64_t>(*hi + 1), std::nullopt, false};
    }
    return top();
  }
  SatisfyingInputs satisfyEqual(const Interval &rhs) const;
  SatisfyingInputs satisfyDistinct(const Interval &rhs) const;
  SatisfyingInputs satisfyLessOrEqual(const Interval &rhs) const;
  SatisfyingInputs satisfyGreaterOrEqual(const Interval &rhs) const;

  bool operator==(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return isBottom() == rhs.isBottom();
    return lo == rhs.lo && hi == rhs.hi;
  }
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

/// Ultimate-aligned: SatisfyingInputs for satisfyEqual/satisfyLessOrEqual etc.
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

inline SatisfyingInputs Interval::satisfyEqual(const Interval &rhs) const {
  return SatisfyingInputs(intersect(rhs));
}
inline SatisfyingInputs Interval::satisfyDistinct(const Interval &rhs) const {
  if (isPoint() && rhs.isPoint() && *lo == *rhs.lo)
    return SatisfyingInputs(bottom());
  return SatisfyingInputs(*this, rhs);
}
inline SatisfyingInputs
Interval::satisfyLessOrEqual(const Interval &rhs) const {
  return SatisfyingInputs(
      {lo, hi && rhs.hi ? std::min(*hi, *rhs.hi) : hi},
      {rhs.lo && lo ? std::max(*rhs.lo, *lo) : rhs.lo, rhs.hi});
}
inline SatisfyingInputs
Interval::satisfyGreaterOrEqual(const Interval &rhs) const {
  return rhs.satisfyLessOrEqual(*this).swap();
}

} // namespace sifa
} // namespace lotus
