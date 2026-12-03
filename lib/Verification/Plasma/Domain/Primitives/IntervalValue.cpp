//===-- Verification/Plasma/Domain/Primitives/IntervalValue.cpp -------------===//
//
// Out-of-line implementations for mathematical Interval operations.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"

#include <algorithm>
#include <iterator>
#include <limits>

namespace lotus {
namespace plasma {

namespace interval_detail {

std::optional<int64_t> lowerBound(const Endpoint &bound) {
  if (bound.infinity < 0 || bound.value < std::numeric_limits<int64_t>::min())
    return std::nullopt;
  if (bound.infinity > 0 || bound.value > std::numeric_limits<int64_t>::max())
    return std::numeric_limits<int64_t>::max();
  return static_cast<int64_t>(bound.value);
}

std::optional<int64_t> upperBound(const Endpoint &bound) {
  if (bound.infinity > 0 || bound.value > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  if (bound.infinity < 0 || bound.value < std::numeric_limits<int64_t>::min())
    return std::numeric_limits<int64_t>::min();
  return static_cast<int64_t>(bound.value);
}

Endpoint multiply(Endpoint a, Endpoint b) {
  if (a.sign() == 0 || b.sign() == 0)
    return {};
  if (a.infinity || b.infinity)
    return {a.sign() * b.sign(), 0};
  return {0, a.value * b.value};
}

Endpoint divide(Endpoint a, Endpoint b) {
  if (b.infinity)
    return {};
  if (a.infinity)
    return {a.sign() * b.sign(), 0};
  return {0, a.value / b.value};
}

} // namespace interval_detail

Interval Interval::join(const Interval &rhs) const {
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

Interval Interval::widen(const Interval &rhs) const {
  if (isBottom())
    return rhs;
  if (rhs.isBottom())
    return *this;
  Interval r;
  r.lo = (!lo || !rhs.lo || *rhs.lo < *lo) ? std::nullopt : lo;
  r.hi = (!hi || !rhs.hi || *rhs.hi > *hi) ? std::nullopt : hi;
  return r;
}

Interval Interval::widenWithThresholds(
    const Interval &rhs, const std::vector<int64_t> &thresholds) const {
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

Interval Interval::narrow(const Interval &rhs) const {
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

Interval Interval::narrowDescending(const Interval &rhs) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  std::optional<int64_t> nl = lo ? lo : rhs.lo;
  std::optional<int64_t> nh = hi ? hi : rhs.hi;
  if (nl && nh && *nl > *nh)
    return bottom();
  return {nl, nh, false};
}

Interval Interval::narrowWithThresholds(
    const Interval &rhs, const std::vector<int64_t> &thresholds) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (thresholds.empty())
    return narrowDescending(rhs);
  auto hasThreshold = [&](int64_t v) {
    return std::binary_search(thresholds.begin(), thresholds.end(), v);
  };
  std::optional<int64_t> nl = lo;
  if (!lo) {
    nl = rhs.lo;
  } else if (rhs.lo && *rhs.lo > *lo && hasThreshold(*lo)) {
    nl = rhs.lo;
  }
  std::optional<int64_t> nh = hi;
  if (!hi) {
    nh = rhs.hi;
  } else if (rhs.hi && *rhs.hi < *hi && hasThreshold(*hi)) {
    nh = rhs.hi;
  }
  if (nl && nh && *nl > *nh)
    return bottom();
  return {nl, nh, false};
}

Interval Interval::negate() const {
  if (isBottom())
    return bottom();
  Interval result;
  if (hi)
    result.lo = interval_detail::lowerBound({0, -static_cast<__int128>(*hi)});
  if (lo)
    result.hi = interval_detail::upperBound({0, -static_cast<__int128>(*lo)});
  return result;
}

Interval Interval::add(const Interval &rhs) const {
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

Interval Interval::subtract(const Interval &rhs) const {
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

Interval Interval::multiply(const Interval &rhs) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  using interval_detail::Endpoint;
  const Endpoint corners[] = {
      interval_detail::multiply(Endpoint::lower(lo), Endpoint::lower(rhs.lo)),
      interval_detail::multiply(Endpoint::lower(lo), Endpoint::upper(rhs.hi)),
      interval_detail::multiply(Endpoint::upper(hi), Endpoint::lower(rhs.lo)),
      interval_detail::multiply(Endpoint::upper(hi), Endpoint::upper(rhs.hi))};
  return {interval_detail::lowerBound(
              *std::min_element(std::begin(corners), std::end(corners))),
          interval_detail::upperBound(
              *std::max_element(std::begin(corners), std::end(corners))),
          false};
}

Interval Interval::divide(const Interval &rhs) const {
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

Interval Interval::intersect(const Interval &rhs) const {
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

Interval Interval::complement() const {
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

SatisfyingInputs Interval::satisfyEqual(const Interval &rhs) const {
  return SatisfyingInputs(intersect(rhs));
}

SatisfyingInputs Interval::satisfyDistinct(const Interval &rhs) const {
  if (isPoint() && rhs.isPoint() && *lo == *rhs.lo)
    return SatisfyingInputs(bottom());
  return SatisfyingInputs(*this, rhs);
}

SatisfyingInputs Interval::satisfyLessOrEqual(const Interval &rhs) const {
  if (isBottom() || rhs.isBottom())
    return SatisfyingInputs(bottom(), bottom());
  std::optional<int64_t> newLhsHi =
      rhs.hi ? (hi ? std::optional<int64_t>(std::min(*hi, *rhs.hi)) : rhs.hi)
             : hi;
  std::optional<int64_t> newRhsLo =
      lo ? (rhs.lo ? std::optional<int64_t>(std::max(*lo, *rhs.lo)) : lo)
         : rhs.lo;
  if ((lo && newLhsHi && *lo > *newLhsHi) ||
      (newRhsLo && rhs.hi && *newRhsLo > *rhs.hi))
    return SatisfyingInputs(bottom(), bottom());
  return SatisfyingInputs({lo, newLhsHi, false}, {newRhsLo, rhs.hi, false});
}

SatisfyingInputs Interval::satisfyGreaterOrEqual(const Interval &rhs) const {
  return rhs.satisfyLessOrEqual(*this).swap();
}

} // namespace plasma
} // namespace lotus
