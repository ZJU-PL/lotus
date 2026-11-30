//===-- Verification/Sifa/Domain/IntervalValue.h --------------------------===//
//
// Mathematical intervals with signed 64-bit finite bounds. Machine arithmetic
// is handled by MachineInteger.h; unrepresentable bounds round outward.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <vector>

namespace lotus {
namespace sifa {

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
inline std::optional<int64_t> lowerBound(const Endpoint &bound) {
  if (bound.infinity < 0 || bound.value < std::numeric_limits<int64_t>::min())
    return std::nullopt;
  if (bound.infinity > 0 || bound.value > std::numeric_limits<int64_t>::max())
    return std::numeric_limits<int64_t>::max();
  return static_cast<int64_t>(bound.value);
}
inline std::optional<int64_t> upperBound(const Endpoint &bound) {
  if (bound.infinity > 0 || bound.value > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  if (bound.infinity < 0 || bound.value < std::numeric_limits<int64_t>::min())
    return std::numeric_limits<int64_t>::min();
  return static_cast<int64_t>(bound.value);
}
inline Endpoint multiply(Endpoint a, Endpoint b) {
  if (a.sign() == 0 || b.sign() == 0)
    return {};
  if (a.infinity || b.infinity)
    return {a.sign() * b.sign(), 0};
  return {0, a.value * b.value};
}
inline Endpoint divide(Endpoint a, Endpoint b) {
  // The denominator interval excludes zero. Finite/infinite tends to zero;
  // infinite/infinite corners do not introduce extrema beyond other corners.
  if (b.infinity)
    return {};
  if (a.infinity)
    return {a.sign() * b.sign(), 0};
  return {0, a.value / b.value};
}
} // namespace interval_detail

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
    Interval result;
    if (hi)
      result.lo = interval_detail::lowerBound({0, -static_cast<__int128>(*hi)});
    if (lo)
      result.hi = interval_detail::upperBound({0, -static_cast<__int128>(*lo)});
    return result;
  }
  Interval add(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    Interval result;
    if (lo && rhs.lo)
      result.lo = interval_detail::lowerBound(
          {0, static_cast<__int128>(*lo) + *rhs.lo});
    if (hi && rhs.hi)
      result.hi = interval_detail::upperBound(
          {0, static_cast<__int128>(*hi) + *rhs.hi});
    return result;
  }
  Interval subtract(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    Interval result;
    if (lo && rhs.hi)
      result.lo = interval_detail::lowerBound(
          {0, static_cast<__int128>(*lo) - *rhs.hi});
    if (hi && rhs.lo)
      result.hi = interval_detail::upperBound(
          {0, static_cast<__int128>(*hi) - *rhs.lo});
    return result;
  }
  Interval multiply(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    using interval_detail::Endpoint;
    const Endpoint corners[] = {
        interval_detail::multiply(Endpoint::lower(lo), Endpoint::lower(rhs.lo)),
        interval_detail::multiply(Endpoint::lower(lo), Endpoint::upper(rhs.hi)),
        interval_detail::multiply(Endpoint::upper(hi), Endpoint::lower(rhs.lo)),
        interval_detail::multiply(Endpoint::upper(hi),
                                  Endpoint::upper(rhs.hi))};
    return {interval_detail::lowerBound(
                *std::min_element(std::begin(corners), std::end(corners))),
            interval_detail::upperBound(
                *std::max_element(std::begin(corners), std::end(corners))),
            false};
  }
  Interval divide(const Interval &rhs) const {
    if (isBottom() || rhs.isBottom())
      return bottom();
    if (rhs.containsZero()) {
      if (rhs.isPoint())
        return top();
      Interval result = bottom();
      if (!rhs.lo || *rhs.lo < 0)
        result = result.join(divide({rhs.lo, -1, false}));
      if (!rhs.hi || *rhs.hi > 0)
        result = result.join(divide({1, rhs.hi, false}));
      return result;
    }
    using interval_detail::Endpoint;
    const Endpoint corners[] = {
        interval_detail::divide(Endpoint::lower(lo), Endpoint::lower(rhs.lo)),
        interval_detail::divide(Endpoint::lower(lo), Endpoint::upper(rhs.hi)),
        interval_detail::divide(Endpoint::upper(hi), Endpoint::lower(rhs.lo)),
        interval_detail::divide(Endpoint::upper(hi), Endpoint::upper(rhs.hi))};
    return {interval_detail::lowerBound(
                *std::min_element(std::begin(corners), std::end(corners))),
            interval_detail::upperBound(
                *std::max_element(std::begin(corners), std::end(corners))),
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
      return {std::nullopt,
              interval_detail::upperBound({0, static_cast<__int128>(*lo) - 1}),
              false};
    }
    if (!hasLower() && hasUpper()) {
      return {interval_detail::lowerBound({0, static_cast<__int128>(*hi) + 1}),
              std::nullopt, false};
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
