//===-- Verification/Plasma/Domain/GaugeDomain.cpp --------------------------===//
//
// Gauge domain implementation.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"

// #include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <stdexcept>
#include <vector>

using namespace lotus::plasma;

namespace {

int64_t satMul64(int64_t a, int64_t b, bool &ok) {
  int64_t r = 0;
  if (__builtin_mul_overflow(a, b, &r)) {
    ok = false;
    return 0;
  }
  return r;
}

int64_t satAdd64(int64_t a, int64_t b, bool &ok) {
  int64_t r = 0;
  if (__builtin_add_overflow(a, b, &r)) {
    ok = false;
    return 0;
  }
  return r;
}

int64_t satSub64(int64_t a, int64_t b, bool &ok) {
  int64_t r = 0;
  if (__builtin_sub_overflow(a, b, &r)) {
    ok = false;
    return 0;
  }
  return r;
}

bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *V) {
  if (!F || !V)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
    return A->getParent() == F;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V))
    return BB->getParent() == F;
  return false;
}

std::optional<int64_t> constantIntValue(const llvm::Value *v) {
  const auto *C = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
  if (!C || C->getBitWidth() > 64)
    return std::nullopt;
  if (C->getBitWidth() == 1)
    return C->isZero() ? int64_t{0} : int64_t{1};
  return C->getSExtValue();
}

Interval evalBoundInterval(const GaugeValue &gv,
                           const std::map<uintptr_t, Interval> &cBounds) {
  return gv.toInterval(cBounds);
}

uintptr_t stableCounterId(const llvm::Value *anchor) {
  return reinterpret_cast<uintptr_t>(anchor);
}

} // namespace

std::optional<int64_t>
GaugeBound::evalMin(const std::map<uintptr_t, Interval> &cBounds) const {
  if (!finite)
    return isLower
               ? std::nullopt
               : std::optional<int64_t>(std::numeric_limits<int64_t>::min());
  __int128 acc = constant;
  for (const auto &kv : coeffs) {
    auto it = cBounds.find(kv.first);
    Interval cb = (it == cBounds.end())
                      ? Interval{int64_t{0}, std::nullopt, false}
                      : it->second;
    if (cb.isBottom())
      return std::nullopt;
    const int64_t loC = cb.lo ? std::max<int64_t>(0, *cb.lo) : 0;
    if (kv.second > 0) {
      acc += static_cast<__int128>(kv.second) * loC;
    } else if (kv.second < 0) {
      if (!cb.hi)
        return std::nullopt;
      acc += static_cast<__int128>(kv.second) * (*cb.hi);
    }
  }
  if (acc < std::numeric_limits<int64_t>::min() ||
      acc > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return static_cast<int64_t>(acc);
}

std::optional<int64_t>
GaugeBound::evalMax(const std::map<uintptr_t, Interval> &cBounds) const {
  if (!finite)
    return std::nullopt;
  __int128 acc = constant;
  for (const auto &kv : coeffs) {
    auto it = cBounds.find(kv.first);
    Interval cb = (it == cBounds.end())
                      ? Interval{int64_t{0}, std::nullopt, false}
                      : it->second;
    if (cb.isBottom())
      return std::nullopt;
    const int64_t loC = cb.lo ? std::max<int64_t>(0, *cb.lo) : 0;
    if (kv.second > 0) {
      if (!cb.hi)
        return std::nullopt;
      acc += static_cast<__int128>(kv.second) * (*cb.hi);
    } else if (kv.second < 0) {
      acc += static_cast<__int128>(kv.second) * loC;
    }
  }
  if (acc < std::numeric_limits<int64_t>::min() ||
      acc > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return static_cast<int64_t>(acc);
}

GaugeBound GaugeBound::add(const GaugeBound &rhs) const {
  if (!finite || !rhs.finite || isLower != rhs.isLower)
    return isLower ? negInf() : posInf();
  bool ok = true;
  GaugeBound out;
  out.finite = true;
  out.isLower = isLower;
  out.constant = satAdd64(constant, rhs.constant, ok);
  if (!ok)
    return isLower ? negInf() : posInf();
  out.coeffs = coeffs;
  for (const auto &kv : rhs.coeffs) {
    int64_t sum = satAdd64(out.coeffs[kv.first], kv.second, ok);
    if (!ok)
      return isLower ? negInf() : posInf();
    if (sum == 0)
      out.coeffs.erase(kv.first);
    else
      out.coeffs[kv.first] = sum;
  }
  return out;
}

GaugeBound GaugeBound::negate(bool resultIsLower) const {
  if (!finite)
    return resultIsLower ? negInf() : posInf();
  bool ok = true;
  GaugeBound out;
  out.finite = true;
  out.isLower = resultIsLower;
  out.constant = satSub64(0, constant, ok);
  if (!ok)
    return resultIsLower ? negInf() : posInf();
  for (const auto &kv : coeffs) {
    int64_t neg = satSub64(0, kv.second, ok);
    if (!ok)
      return resultIsLower ? negInf() : posInf();
    if (neg != 0)
      out.coeffs[kv.first] = neg;
  }
  return out;
}

GaugeBound GaugeBound::sub(const GaugeBound &rhs, bool resultIsLower) const {
  return add(rhs.negate(resultIsLower));
}

GaugeBound GaugeBound::scale(int64_t factor, bool resultIsLower) const {
  if (factor == 0)
    return point(0, resultIsLower);
  if (!finite)
    return resultIsLower ? negInf() : posInf();
  bool ok = true;
  GaugeBound out;
  out.finite = true;
  out.isLower = resultIsLower;
  out.constant = satMul64(constant, factor, ok);
  if (!ok)
    return resultIsLower ? negInf() : posInf();
  for (const auto &kv : coeffs) {
    int64_t p = satMul64(kv.second, factor, ok);
    if (!ok)
      return resultIsLower ? negInf() : posInf();
    if (p != 0)
      out.coeffs[kv.first] = p;
  }
  return out;
}

GaugeBound GaugeBound::shiftCounter(uintptr_t cid, int64_t delta) const {
  if (!finite)
    return *this;
  auto it = coeffs.find(cid);
  if (it == coeffs.end() || it->second == 0)
    return *this;
  bool ok = true;
  int64_t shift = satMul64(it->second, delta, ok);
  int64_t nc = ok ? satAdd64(constant, shift, ok) : 0;
  if (!ok)
    return isLower ? negInf() : posInf();
  GaugeBound out = *this;
  out.constant = nc;
  return out;
}

GaugeBound GaugeBound::remapCounters(const GaugeCounterMap &mapping) const {
  if (!finite || coeffs.empty() || mapping.empty())
    return *this;
  GaugeBound out = point(constant, isLower);
  __int128 accConst = constant;
  for (const auto &kv : coeffs) {
    auto it = mapping.find(kv.first);
    uintptr_t dst = kv.first;
    int64_t shift = 0;
    if (it != mapping.end()) {
      dst = it->second.target;
      shift = it->second.shift;
    }
    accConst += static_cast<__int128>(kv.second) * static_cast<__int128>(shift);
    bool ok = true;
    int64_t sum = satAdd64(out.coeffs[dst], kv.second, ok);
    if (!ok)
      return isLower ? negInf() : posInf();
    if (sum == 0)
      out.coeffs.erase(dst);
    else
      out.coeffs[dst] = sum;
  }
  if (accConst < std::numeric_limits<int64_t>::min() ||
      accConst > std::numeric_limits<int64_t>::max())
    return isLower ? negInf() : posInf();
  out.constant = static_cast<int64_t>(accConst);
  return out;
}

GaugeBound GaugeBound::widen(const GaugeBound &next,
                             const std::vector<int64_t> &thresholds) const {
  if (!finite || !next.finite || isLower != next.isLower)
    return isLower ? negInf() : posInf();
  GaugeBound out = point(constant, isLower);
  // Constant term: keep if stable; otherwise jump to threshold (for plain
  // constants) or widen to +/-inf so the ascending chain terminates.
  if (isLower) {
    if (next.constant < constant) {
      if (coeffs.empty() && next.coeffs.empty() && !thresholds.empty()) {
        auto it = std::upper_bound(thresholds.begin(), thresholds.end(),
                                   next.constant);
        if (it == thresholds.begin())
          return negInf();
        out.constant = *std::prev(it);
      } else {
        return negInf();
      }
    }
  } else {
    if (next.constant > constant) {
      if (coeffs.empty() && next.coeffs.empty() && !thresholds.empty()) {
        auto it = std::lower_bound(thresholds.begin(), thresholds.end(),
                                   next.constant);
        if (it == thresholds.end())
          return posInf();
        out.constant = *it;
      } else {
        return posInf();
      }
    }
  }

  // Counters are non-negative (lambda_k >= 0). Preserve every stable
  // coefficient; if a coefficient moves in the widening direction toward 0,
  // drop it to 0 (strictly shrinking `coeffs` for guaranteed termination);
  // if it moves past 0 in the unbounded direction, widen the bound to +/-inf.
  std::set<uintptr_t> counters;
  for (const auto &kv : coeffs)
    counters.insert(kv.first);
  for (const auto &kv : next.coeffs)
    counters.insert(kv.first);
  for (uintptr_t cid : counters) {
    auto ai = coeffs.find(cid);
    auto bi = next.coeffs.find(cid);
    const int64_t av = (ai == coeffs.end()) ? 0 : ai->second;
    const int64_t bv = (bi == next.coeffs.end()) ? 0 : bi->second;
    if (isLower) {
      if (av <= bv) {
        if (av != 0)
          out.coeffs[cid] = av;
      } else if (bv >= 0) {
        // 0 <= bv < av: dropping coefficient to 0 is sound and strictly
        // reduces the number of active counter terms.
      } else {
        return negInf();
      }
    } else {
      if (av >= bv) {
        if (av != 0)
          out.coeffs[cid] = av;
      } else if (bv <= 0) {
        // av < bv <= 0: dropping coefficient to 0 is sound and strictly
        // reduces the number of active counter terms.
      } else {
        return posInf();
      }
    }
  }
  return out;
}

bool GaugeBound::leq(const GaugeBound &rhs) const {
  if (!finite)
    return isLower || (!rhs.finite && !rhs.isLower);
  if (!rhs.finite)
    return !rhs.isLower;
  if (constant > rhs.constant)
    return false;
  for (const auto &term : coeffs) {
    const auto other = rhs.coeffs.find(term.first);
    if (term.second > (other == rhs.coeffs.end() ? 0 : other->second))
      return false;
  }
  for (const auto &term : rhs.coeffs) {
    if (!coeffs.count(term.first) && term.second < 0)
      return false;
  }
  return true;
}

Interval
GaugeValue::toInterval(const std::map<uintptr_t, Interval> &cBounds) const {
  if (isBottom_)
    return Interval::bottom();
  auto lo = lb.evalMin(cBounds);
  auto hi = ub.evalMax(cBounds);
  if (lo && hi && *lo > *hi)
    return Interval::bottom();
  return Interval{lo, hi, false};
}

GaugeValue GaugeValue::add(const GaugeValue &rhs) const {
  if (isBottom_ || rhs.isBottom_)
    return bottom();
  GaugeValue out;
  out.lb = lb.add(rhs.lb);
  out.ub = ub.add(rhs.ub);
  return out;
}

GaugeValue GaugeValue::sub(const GaugeValue &rhs) const {
  if (isBottom_ || rhs.isBottom_)
    return bottom();
  GaugeValue out;
  out.lb = lb.sub(rhs.ub, true);
  out.ub = ub.sub(rhs.lb, false);
  return out;
}

GaugeValue GaugeValue::scale(int64_t k) const {
  if (isBottom_)
    return bottom();
  if (k >= 0) {
    GaugeValue out;
    out.lb = lb.scale(k, true);
    out.ub = ub.scale(k, false);
    return out;
  }
  GaugeValue out;
  out.lb = ub.scale(k, true);
  out.ub = lb.scale(k, false);
  return out;
}

namespace {

struct SignedGaugeBound {
  int inf = 0; // -1 = -inf, 0 = finite, +1 = +inf
  GaugeBound bound;

  static SignedGaugeBound negInf() {
    SignedGaugeBound s;
    s.inf = -1;
    s.bound = GaugeBound::negInf();
    return s;
  }
  static SignedGaugeBound posInf() {
    SignedGaugeBound s;
    s.inf = 1;
    s.bound = GaugeBound::posInf();
    return s;
  }
  static SignedGaugeBound fromGaugeBound(const GaugeBound &b) {
    if (!b.finite)
      return b.isLower ? negInf() : posInf();
    SignedGaugeBound s;
    s.inf = 0;
    s.bound = b;
    return s;
  }
  static SignedGaugeBound point(int64_t c) {
    SignedGaugeBound s;
    s.inf = 0;
    s.bound = GaugeBound::point(c, true);
    return s;
  }

  SignedGaugeBound scale(int64_t k, bool forLower) const {
    if (k == 0)
      return point(0);
    if (inf != 0)
      return (k > 0 ? inf : -inf) < 0 ? negInf() : posInf();
    GaugeBound scaled = bound.scale(k, forLower);
    if (!scaled.finite)
      return forLower ? negInf() : posInf();
    SignedGaugeBound s;
    s.inf = 0;
    s.bound = std::move(scaled);
    return s;
  }

  static SignedGaugeBound minBound(const SignedGaugeBound &a,
                                   const SignedGaugeBound &b) {
    if (a.inf == -1 || b.inf == -1)
      return negInf();
    if (a.inf == 1)
      return b;
    if (b.inf == 1)
      return a;
    GaugeBound out =
        GaugeBound::point(std::min(a.bound.constant, b.bound.constant), true);
    std::set<uintptr_t> counters;
    for (const auto &kv : a.bound.coeffs)
      counters.insert(kv.first);
    for (const auto &kv : b.bound.coeffs)
      counters.insert(kv.first);
    for (uintptr_t cid : counters) {
      auto ai = a.bound.coeffs.find(cid);
      auto bi = b.bound.coeffs.find(cid);
      const int64_t av = ai == a.bound.coeffs.end() ? 0 : ai->second;
      const int64_t bv = bi == b.bound.coeffs.end() ? 0 : bi->second;
      const int64_t c = std::min(av, bv);
      if (c != 0)
        out.coeffs[cid] = c;
    }
    SignedGaugeBound s;
    s.inf = 0;
    s.bound = std::move(out);
    return s;
  }

  static SignedGaugeBound maxBound(const SignedGaugeBound &a,
                                   const SignedGaugeBound &b) {
    if (a.inf == 1 || b.inf == 1)
      return posInf();
    if (a.inf == -1)
      return b;
    if (b.inf == -1)
      return a;
    GaugeBound out =
        GaugeBound::point(std::max(a.bound.constant, b.bound.constant), false);
    std::set<uintptr_t> counters;
    for (const auto &kv : a.bound.coeffs)
      counters.insert(kv.first);
    for (const auto &kv : b.bound.coeffs)
      counters.insert(kv.first);
    for (uintptr_t cid : counters) {
      auto ai = a.bound.coeffs.find(cid);
      auto bi = b.bound.coeffs.find(cid);
      const int64_t av = ai == a.bound.coeffs.end() ? 0 : ai->second;
      const int64_t bv = bi == b.bound.coeffs.end() ? 0 : bi->second;
      const int64_t c = std::max(av, bv);
      if (c != 0)
        out.coeffs[cid] = c;
    }
    SignedGaugeBound s;
    s.inf = 0;
    s.bound = std::move(out);
    return s;
  }

  GaugeBound toGaugeBound(bool isLower) const {
    if (inf != 0)
      return isLower ? GaugeBound::negInf() : GaugeBound::posInf();
    GaugeBound out = bound;
    out.isLower = isLower;
    return out;
  }
};

} // namespace

GaugeValue GaugeValue::multiply(const Interval &iv) const {
  if (isBottom_ || iv.isBottom())
    return bottom();
  if (iv.isPoint() && iv.lo)
    return scale(*iv.lo);
  if (iv.isTop())
    return top();

  const SignedGaugeBound sLb = SignedGaugeBound::fromGaugeBound(lb);
  const SignedGaugeBound sUb = SignedGaugeBound::fromGaugeBound(ub);
  const GaugeBound zeroLo = GaugeBound::point(0, true);
  const GaugeBound zeroHi = GaugeBound::point(0, false);
  const bool nonNeg = lb.finite && zeroLo.leq(lb);
  const bool nonPos = ub.finite && ub.leq(zeroHi);

  GaugeValue out;
  if (!iv.lo) {
    // iv = [-inf, u]
    const int64_t u = *iv.hi;
    if (nonNeg) {
      out.lb = GaugeBound::negInf();
      out.ub = SignedGaugeBound::maxBound(sLb.scale(u, false),
                                          sUb.scale(u, false))
                   .toGaugeBound(false);
      return out;
    }
    if (nonPos) {
      out.lb =
          SignedGaugeBound::minBound(sLb.scale(u, true), sUb.scale(u, true))
              .toGaugeBound(true);
      out.ub = GaugeBound::posInf();
      return out;
    }
    return top();
  }
  if (!iv.hi) {
    // iv = [l, +inf]
    const int64_t l = *iv.lo;
    if (nonNeg) {
      out.lb =
          SignedGaugeBound::minBound(sLb.scale(l, true), sUb.scale(l, true))
              .toGaugeBound(true);
      out.ub = GaugeBound::posInf();
      return out;
    }
    if (nonPos) {
      out.lb = GaugeBound::negInf();
      out.ub = SignedGaugeBound::maxBound(sLb.scale(l, false),
                                          sUb.scale(l, false))
                   .toGaugeBound(false);
      return out;
    }
    return top();
  }

  // iv = [l, u] bounded
  const int64_t l = *iv.lo;
  const int64_t u = *iv.hi;
  const SignedGaugeBound llLo = sLb.scale(l, true);
  const SignedGaugeBound luLo = sLb.scale(u, true);
  const SignedGaugeBound ulLo = sUb.scale(l, true);
  const SignedGaugeBound uuLo = sUb.scale(u, true);
  out.lb = SignedGaugeBound::minBound(SignedGaugeBound::minBound(llLo, luLo),
                                      SignedGaugeBound::minBound(ulLo, uuLo))
               .toGaugeBound(true);

  const SignedGaugeBound llHi = sLb.scale(l, false);
  const SignedGaugeBound luHi = sLb.scale(u, false);
  const SignedGaugeBound ulHi = sUb.scale(l, false);
  const SignedGaugeBound uuHi = sUb.scale(u, false);
  out.ub = SignedGaugeBound::maxBound(SignedGaugeBound::maxBound(llHi, luHi),
                                      SignedGaugeBound::maxBound(ulHi, uuHi))
               .toGaugeBound(false);
  return out;
}

std::optional<GaugeValue> GaugeValue::divideExact(int64_t k) const {
  if (isBottom_ || k == 0)
    return std::nullopt;
  if (k < 0) {
    if (k == std::numeric_limits<int64_t>::min())
      return std::nullopt;
    auto positive = scale(-1).divideExact(-k);
    return positive;
  }
  auto divideBound = [k](const GaugeBound &bound)
      -> std::optional<GaugeBound> {
    if (!bound.finite)
      return bound;
    if (bound.constant % k != 0)
      return std::nullopt;
    GaugeBound result = bound;
    result.constant /= k;
    for (auto &term : result.coeffs) {
      if (term.second % k != 0)
        return std::nullopt;
      term.second /= k;
    }
    for (auto it = result.coeffs.begin(); it != result.coeffs.end();) {
      if (it->second == 0)
        it = result.coeffs.erase(it);
      else
        ++it;
    }
    return result;
  };
  auto lower = divideBound(lb);
  auto upper = divideBound(ub);
  if (!lower || !upper)
    return std::nullopt;
  GaugeValue result;
  result.lb = *lower;
  result.ub = *upper;
  return result;
}

GaugeValue GaugeValue::coalesceCounter(uintptr_t cid,
                                       const Interval &bound) const {
  if (isBottom_ || bound.isBottom())
    return bottom();
  const int64_t loVal =
      bound.lo ? std::max<int64_t>(0, *bound.lo) : int64_t{0};
  const std::optional<int64_t> hiVal = bound.hi;
  auto eliminate = [&](GaugeBound expression, bool lower) -> GaugeBound {
    if (!expression.finite)
      return expression;
    auto it = expression.coeffs.find(cid);
    if (it == expression.coeffs.end())
      return expression;
    const int64_t coeff = it->second;
    expression.coeffs.erase(it);
    if (coeff == 0)
      return expression;
    const std::optional<int64_t> endpoint =
        (lower == (coeff > 0)) ? std::optional<int64_t>(loVal) : hiVal;
    if (!endpoint)
      return lower ? GaugeBound::negInf() : GaugeBound::posInf();
    const Integer nc =
        Integer(expression.constant) + Integer(coeff) * Integer(*endpoint);
    if (!nc.fitsInt64())
      return lower ? GaugeBound::negInf() : GaugeBound::posInf();
    expression.constant = nc.int64();
    return expression;
  };
  GaugeValue out;
  out.lb = eliminate(lb, true);
  out.ub = eliminate(ub, false);
  if (out.lb.finite && out.ub.finite && out.lb.coeffs.empty() &&
      out.ub.coeffs.empty() && out.lb.constant > out.ub.constant)
    return bottom();
  return out;
}

GaugeValue GaugeValue::shiftCounter(uintptr_t cid, int64_t delta) const {
  if (isBottom_)
    return bottom();
  GaugeValue out;
  out.lb = lb.shiftCounter(cid, delta);
  out.ub = ub.shiftCounter(cid, delta);
  // Follow IKOS Gauge::counter_incr: never violate lb(0) <= ub(0) when
  // distinct lower/upper slopes shift constants past each other.
  if (out.lb.finite && out.ub.finite && out.lb.constant > out.ub.constant) {
    const int64_t lo = out.ub.constant;
    const int64_t hi = out.lb.constant;
    out.lb.constant = lo;
    out.ub.constant = hi;
  }
  return out;
}

GaugeValue GaugeValue::remapCounters(const GaugeCounterMap &mapping) const {
  if (isBottom_ || mapping.empty())
    return *this;
  GaugeValue out;
  out.lb = lb.remapCounters(mapping);
  out.ub = ub.remapCounters(mapping);
  return out;
}

GaugeValue GaugeValue::widen(const GaugeValue &next,
                             const std::vector<int64_t> &thresholds) const {
  if (next.isBottom_)
    return *this;
  if (isBottom_)
    return next;
  GaugeValue out;
  out.lb = lb.widen(next.lb, thresholds);
  out.ub = ub.widen(next.ub, thresholds);
  return out;
}

GaugeValue GaugeValue::widenInterpol(const GaugeValue &other, uintptr_t k,
                                     int64_t u,
                                     std::optional<int64_t> v) const {
  if (isBottom_)
    return other;
  if (other.isBottom_)
    return *this;

  auto divFloor = [](__int128 num, __int128 den) -> __int128 {
    if (den < 0) {
      num = -num;
      den = -den;
    }
    __int128 q = num / den;
    __int128 r = num % den;
    if (r != 0 && num < 0)
      q -= 1;
    return q;
  };
  auto divCeil = [](__int128 num, __int128 den) -> __int128 {
    if (den < 0) {
      num = -num;
      den = -den;
    }
    __int128 q = num / den;
    __int128 r = num % den;
    if (r != 0 && num > 0)
      q += 1;
    return q;
  };
  auto coeffOf = [](const GaugeBound &b, uintptr_t cid) -> __int128 {
    auto it = b.coeffs.find(cid);
    return it == b.coeffs.end() ? __int128{0} : static_cast<__int128>(it->second);
  };
  auto fitsI64 = [](__int128 x) -> bool {
    return x >= std::numeric_limits<int64_t>::min() &&
           x <= std::numeric_limits<int64_t>::max();
  };

  bool lbFinite = lb.finite && other.lb.finite;
  bool ubFinite = ub.finite && other.ub.finite;

  __int128 lbSlope = 0;
  __int128 ubSlope = 0;
  if (v.has_value()) {
    const __int128 vNum = static_cast<__int128>(*v);
    const __int128 uNum = static_cast<__int128>(u);
    const __int128 den = vNum - uNum;
    if (den == 0)
      return join(other, {}, {});
    if (lbFinite) {
      const __int128 num =
          (static_cast<__int128>(other.lb.constant) + coeffOf(other.lb, k) * vNum) -
          (static_cast<__int128>(lb.constant) + coeffOf(lb, k) * uNum);
      lbSlope = divFloor(num, den);
    }
    if (ubFinite) {
      const __int128 num =
          (static_cast<__int128>(other.ub.constant) + coeffOf(other.ub, k) * vNum) -
          (static_cast<__int128>(ub.constant) + coeffOf(ub, k) * uNum);
      ubSlope = divCeil(num, den);
    }
  } else {
    if (lbFinite)
      lbSlope = coeffOf(other.lb, k);
    if (ubFinite)
      ubSlope = coeffOf(other.ub, k);
  }

  __int128 lbNewCst = 0;
  __int128 ubNewCst = 0;
  const __int128 uNum = static_cast<__int128>(u);
  if (lbFinite) {
    lbNewCst = static_cast<__int128>(lb.constant) + coeffOf(lb, k) * uNum -
               lbSlope * uNum;
    if (!v.has_value())
      lbNewCst = std::min(lbNewCst, static_cast<__int128>(other.lb.constant));
    if (!fitsI64(lbSlope) || !fitsI64(lbNewCst))
      lbFinite = false;
  }
  if (ubFinite) {
    ubNewCst = static_cast<__int128>(ub.constant) + coeffOf(ub, k) * uNum -
               ubSlope * uNum;
    if (!v.has_value())
      ubNewCst = std::max(ubNewCst, static_cast<__int128>(other.ub.constant));
    if (!fitsI64(ubSlope) || !fitsI64(ubNewCst))
      ubFinite = false;
  }

  GaugeBound outLb =
      lbFinite ? SignedGaugeBound::minBound(SignedGaugeBound::fromGaugeBound(lb),
                                            SignedGaugeBound::fromGaugeBound(other.lb))
                     .toGaugeBound(true)
               : GaugeBound::negInf();
  GaugeBound outUb =
      ubFinite ? SignedGaugeBound::maxBound(SignedGaugeBound::fromGaugeBound(ub),
                                            SignedGaugeBound::fromGaugeBound(other.ub))
                     .toGaugeBound(false)
               : GaugeBound::posInf();

  if (lbFinite && ubFinite) {
    const int64_t finalLbCst = static_cast<int64_t>(std::min(lbNewCst, ubNewCst));
    const int64_t finalUbCst = static_cast<int64_t>(std::max(lbNewCst, ubNewCst));
    const int64_t finalLbSlope = static_cast<int64_t>(std::min(lbSlope, ubSlope));
    const int64_t finalUbSlope = static_cast<int64_t>(std::max(lbSlope, ubSlope));
    outLb.constant = finalLbCst;
    outUb.constant = finalUbCst;
    if (finalLbSlope == 0)
      outLb.coeffs.erase(k);
    else
      outLb.coeffs[k] = finalLbSlope;
    if (finalUbSlope == 0)
      outUb.coeffs.erase(k);
    else
      outUb.coeffs[k] = finalUbSlope;
    // Guarantee non-inversion across all other outer counters as well.
    std::set<uintptr_t> otherCids;
    for (const auto &kv : outLb.coeffs)
      if (kv.first != k)
        otherCids.insert(kv.first);
    for (const auto &kv : outUb.coeffs)
      if (kv.first != k)
        otherCids.insert(kv.first);
    for (uintptr_t cid : otherCids) {
      int64_t loC = outLb.coeffs.count(cid) ? outLb.coeffs.at(cid) : 0;
      int64_t hiC = outUb.coeffs.count(cid) ? outUb.coeffs.at(cid) : 0;
      if (loC > hiC) {
        std::swap(loC, hiC);
        if (loC == 0)
          outLb.coeffs.erase(cid);
        else
          outLb.coeffs[cid] = loC;
        if (hiC == 0)
          outUb.coeffs.erase(cid);
        else
          outUb.coeffs[cid] = hiC;
      }
    }
  } else if (lbFinite) {
    outLb.constant = static_cast<int64_t>(lbNewCst);
    const int64_t s = static_cast<int64_t>(lbSlope);
    if (s == 0)
      outLb.coeffs.erase(k);
    else
      outLb.coeffs[k] = s;
  } else if (ubFinite) {
    outUb.constant = static_cast<int64_t>(ubNewCst);
    const int64_t s = static_cast<int64_t>(ubSlope);
    if (s == 0)
      outUb.coeffs.erase(k);
    else
      outUb.coeffs[k] = s;
  }

  GaugeValue out;
  out.lb = std::move(outLb);
  out.ub = std::move(outUb);
  return out;
}

GaugeValue GaugeValue::narrowDescending(const GaugeValue &next) const {
  if (isBottom_ || next.isBottom_)
    return bottom();
  GaugeValue out;
  out.lb = lb.finite ? lb : next.lb;
  out.ub = ub.finite ? ub : next.ub;
  if (!out.lb.finite || !out.ub.finite)
    return out;
  if (out.lb.isConstant() && out.ub.isConstant()) {
    if (out.lb.constant > out.ub.constant)
      return bottom();
    return out;
  }
  out.ub = SignedGaugeBound::maxBound(SignedGaugeBound::fromGaugeBound(out.lb),
                                      SignedGaugeBound::fromGaugeBound(out.ub))
               .toGaugeBound(false);
  return out;
}

GaugeValue GaugeValue::narrowWithThresholds(
    const GaugeValue &next, const std::vector<int64_t> &thresholds) const {
  if (isBottom_ || next.isBottom_)
    return bottom();
  auto hasThreshold = [&](int64_t v) {
    return !thresholds.empty() &&
           std::binary_search(thresholds.begin(), thresholds.end(), v);
  };
  GaugeBound outLb = lb;
  if (!lb.finite) {
    outLb = next.lb;
  } else if (lb.isConstant() && hasThreshold(lb.constant) && next.lb.finite &&
             (!next.lb.isConstant() || next.lb.constant > lb.constant)) {
    outLb = next.lb;
  }
  GaugeBound outUb = ub;
  if (!ub.finite) {
    outUb = next.ub;
  } else if (ub.isConstant() && hasThreshold(ub.constant) && next.ub.finite &&
             (!next.ub.isConstant() || next.ub.constant < ub.constant)) {
    outUb = next.ub;
  }
  GaugeValue out;
  out.lb = outLb;
  out.ub = outUb;
  if (!out.lb.finite || !out.ub.finite)
    return out;
  if (out.lb.isConstant() && out.ub.isConstant()) {
    if (out.lb.constant > out.ub.constant)
      return bottom();
    return out;
  }
  // Follow IKOS Gauge::narrowing_interval_threshold: ensure out.lb <= out.ub
  // coefficient-wise so mixed affine bounds never invert.
  out.ub = SignedGaugeBound::maxBound(SignedGaugeBound::fromGaugeBound(out.lb),
                                      SignedGaugeBound::fromGaugeBound(out.ub))
               .toGaugeBound(false);
  return out;
}

GaugeValue
GaugeValue::join(const GaugeValue &rhs,
                 const std::map<uintptr_t, Interval> &aBounds,
                 const std::map<uintptr_t, Interval> &bBounds) const {
  if (isBottom_)
    return rhs;
  if (rhs.isBottom_)
    return *this;
  GaugeValue out;
  auto combine = [](const GaugeBound &a, const GaugeBound &b, bool lower) {
    if (!a.finite || !b.finite)
      return lower ? GaugeBound::negInf() : GaugeBound::posInf();
    GaugeBound result =
        GaugeBound::point(lower ? std::min(a.constant, b.constant)
                                : std::max(a.constant, b.constant),
                          lower);
    std::set<uintptr_t> counters;
    for (const auto &term : a.coeffs)
      counters.insert(term.first);
    for (const auto &term : b.coeffs)
      counters.insert(term.first);
    for (auto id : counters) {
      auto ai = a.coeffs.find(id), bi = b.coeffs.find(id);
      int64_t av = ai == a.coeffs.end() ? 0 : ai->second;
      int64_t bv = bi == b.coeffs.end() ? 0 : bi->second;
      int64_t coefficient = lower ? std::min(av, bv) : std::max(av, bv);
      if (coefficient)
        result.coeffs[id] = coefficient;
    }
    return result;
  };
  // Counters are nonnegative, so coefficient-wise min/max soundly bounds
  // both affine forms without dropping their counter dependence.
  out.lb = combine(lb, rhs.lb, true);
  out.ub = combine(ub, rhs.ub, false);
  return out;
}

namespace {

GaugeValue queryGauge(const GaugeState &state, const llvm::Value *V) {
  if (!V)
    return GaugeValue::top();
  if (state.isBottom())
    return GaugeValue::bottom();
  if (const auto c = constantIntValue(V))
    return GaugeValue::point(*c);
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return GaugeValue::point(0);
  }
  return state.get(V);
}

Interval queryGaugeInterval(const GaugeState &state, const llvm::Value *V) {
  return queryGauge(state, V).toInterval(state.counterBounds());
}

void tightenPointerOffsetsFromGauges(GaugeState &state) {
  if (state.isBottom() || state.pointerGaugeOffsetsRead().empty())
    return;
  std::vector<std::pair<const llvm::Value *, PointerAbstractValue>> updates;
  for (const auto &kv : state.pointerGaugeOffsetsRead()) {
    const Interval symIv = kv.second.toInterval(state.counterBoundsRead());
    if (symIv.isBottom()) {
      state.setBottom(true);
      return;
    }
    auto ptrOpt = state.getPointer(kv.first);
    if (!ptrOpt || ptrOpt->isDefinitelyNull())
      continue;
    PointerAbstractValue ptr = *ptrOpt;
    const Interval tightened = ptr.offset.intersect(symIv);
    if (tightened.isBottom()) {
      state.setBottom(true);
      return;
    }
    if (!(tightened == ptr.offset)) {
      ptr.offset = tightened;
      updates.emplace_back(kv.first, std::move(ptr));
    }
  }
  for (auto &u : updates)
    state.setPointer(u.first, std::move(u.second));
}

GaugeValue computeGepGaugeDelta(const llvm::GEPOperator &GEP,
                                const llvm::DataLayout &DL,
                                const GaugeState &state) {
  GaugeValue total = GaugeValue::point(0);
  llvm::Type *curTy = GEP.getSourceElementType();
  const unsigned indexWidth =
      DL.getIndexSizeInBits(GEP.getPointerAddressSpace());
  if (!indexWidth || indexWidth > 64)
    return GaugeValue::top();
  const int64_t idxMin =
      llvm::APInt::getSignedMinValue(indexWidth).getSExtValue();
  const int64_t idxMax =
      llvm::APInt::getSignedMaxValue(indexWidth).getSExtValue();

  // Track whether every step is guaranteed not to wrap indexWidth-bit signed
  // arithmetic even without `inbounds`.
  bool provablyNoWrap = GEP.isInBounds();
  __int128 worstAbsSum = 0;
  bool worstAbsKnown = true;

  auto signedIndexGauge = [&](const llvm::Value *idxVal,
                              uint64_t elemSize) -> GaugeValue {
    if (!idxVal || !idxVal->getType()->isIntegerTy()) {
      worstAbsKnown = false;
      return GaugeValue::top();
    }
    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
      const int64_t v = C->getValue().sextOrTrunc(indexWidth).getSExtValue();
      const __int128 prod =
          static_cast<__int128>(v) * static_cast<__int128>(elemSize);
      if (prod < idxMin || prod > idxMax) {
        worstAbsKnown = false;
        return GaugeValue::top();
      }
      if (worstAbsKnown)
        worstAbsSum += (prod < 0 ? -prod : prod);
      return GaugeValue::point(static_cast<int64_t>(prod));
    }
    const unsigned width = idxVal->getType()->getIntegerBitWidth();
    if (width > 64) {
      worstAbsKnown = false;
      return GaugeValue::top();
    }
    const GaugeValue gv = queryGauge(state, idxVal);
    if (gv.isBottom())
      return GaugeValue::bottom();
    const Interval iv = gv.toInterval(state.counterBounds());
    if (iv.isBottom())
      return GaugeValue::bottom();
    // For i1, scalar values are 0/1 while GEP indices are signed (0/-1).
    if (width == 1) {
      worstAbsKnown = false;
      auto bits = machine_integer::toRange(iv, 1).sextOrTrunc(indexWidth);
      if (bits.isEmptySet())
        return GaugeValue::bottom();
      const Interval sIv{bits.getSignedMin().getSExtValue(),
                         bits.getSignedMax().getSExtValue(), false};
      return GaugeValue::fromInterval(
          sIv.multiply(Interval::point(static_cast<int64_t>(elemSize))));
    }
    // Guard against truncation when width > indexWidth.
    if (width > indexWidth) {
      if (!iv.lo || !iv.hi || *iv.lo < idxMin || *iv.hi > idxMax) {
        worstAbsKnown = false;
        auto bits = machine_integer::toRange(iv, width).sextOrTrunc(indexWidth);
        if (bits.isEmptySet())
          return GaugeValue::bottom();
        const Interval sIv{bits.getSignedMin().getSExtValue(),
                           bits.getSignedMax().getSExtValue(), false};
        return GaugeValue::fromInterval(
            sIv.multiply(Interval::point(static_cast<int64_t>(elemSize))));
      }
    }
    // Check if src bitwidth < indexWidth guarantees non-wrapping scaling.
    if (width < indexWidth && worstAbsKnown) {
      const __int128 maxAbsIdx = static_cast<__int128>(uint64_t{1} << (width - 1));
      const __int128 maxProd = maxAbsIdx * static_cast<__int128>(elemSize);
      if (maxProd <= idxMax)
        worstAbsSum += maxProd;
      else
        worstAbsKnown = false;
    } else {
      worstAbsKnown = false;
    }
    return gv.scale(static_cast<int64_t>(elemSize));
  };

  for (unsigned idxPos = 0, idxEnd = GEP.getNumIndices(); idxPos < idxEnd;
       ++idxPos) {
    const llvm::Value *idxVal = GEP.getOperand(1 + idxPos);
    if (idxPos == 0) {
      if (!curTy || !curTy->isSized())
        return GaugeValue::top();
      const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() ||
          ts.getFixedSize() >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return GaugeValue::top();
      total = total.add(signedIndexGauge(idxVal, ts.getFixedSize()));
      if (total.isBottom())
        return GaugeValue::bottom();
      continue;
    }
    if (auto *ST = llvm::dyn_cast<llvm::StructType>(curTy)) {
      auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal);
      if (!CI || !ST->isSized())
        return GaugeValue::top();
      const unsigned fieldIdx = static_cast<unsigned>(CI->getZExtValue());
      if (fieldIdx >= ST->getNumElements())
        return GaugeValue::top();
      const uint64_t fOff = DL.getStructLayout(ST)->getElementOffset(fieldIdx);
      if (fOff > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return GaugeValue::top();
      if (worstAbsKnown)
        worstAbsSum += static_cast<__int128>(fOff);
      total = total.add(GaugeValue::point(static_cast<int64_t>(fOff)));
      curTy = ST->getElementType(fieldIdx);
    } else if (auto *AT = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
      curTy = AT->getElementType();
      if (!curTy || !curTy->isSized())
        return GaugeValue::top();
      const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() ||
          ts.getFixedSize() >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return GaugeValue::top();
      total = total.add(signedIndexGauge(idxVal, ts.getFixedSize()));
      if (total.isBottom())
        return GaugeValue::bottom();
    } else if (auto *VT = llvm::dyn_cast<llvm::VectorType>(curTy)) {
      curTy = VT->getElementType();
      if (!curTy || !curTy->isSized())
        return GaugeValue::top();
      const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() ||
          ts.getFixedSize() >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return GaugeValue::top();
      total = total.add(signedIndexGauge(idxVal, ts.getFixedSize()));
      if (total.isBottom())
        return GaugeValue::bottom();
    } else {
      return GaugeValue::top();
    }
  }

  if (total.isBottom())
    return GaugeValue::bottom();
  if (!provablyNoWrap) {
    const Interval totalIv = total.toInterval(state.counterBounds());
    const bool fitsNow =
        !totalIv.isBottom() && totalIv.lo && totalIv.hi &&
        *totalIv.lo >= idxMin && *totalIv.hi <= idxMax;
    const bool fitsAlways = worstAbsKnown && worstAbsSum <= idxMax;
    if (!fitsNow && !fitsAlways)
      return GaugeValue::top();
  }
  return total;
}

PointerAbstractValue resolvePointerValue(const GaugeState &state,
                                         const llvm::Value *V,
                                         const HeapRegionOracle *oracle,
                                         const llvm::DataLayout *dl,
                                         const llvm::Function *F) {
  if (!dl && oracle)
    dl = &oracle->getDataLayout();
  if (!V || !V->getType()->isPointerTy())
    return PointerAbstractValue::top();
  if (state.isBottom())
    return PointerAbstractValue::bottom();
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return PointerAbstractValue::nullPtr();
    return PointerAbstractValue::top();
  }
  if (auto opt = state.getPointer(V)) {
    PointerAbstractValue ptr = *opt;
    if (!ptr.isDefinitelyNull()) {
      if (auto symOff = state.getPointerGaugeOffset(V)) {
        const Interval symIv = symOff->toInterval(state.counterBounds());
        const Interval tightened = ptr.offset.intersect(symIv);
        if (tightened.isBottom())
          return PointerAbstractValue::bottom();
        ptr.offset = tightened;
      }
    }
    return ptr;
  }
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    const bool nullable = GV->hasExternalWeakLinkage();
    if (oracle && !GV->isDeclaration()) {
      std::optional<uint32_t> rid;
      if (F) {
        ResolvedAccess ra = oracle->resolveAccess(*F, nullptr, GV, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && ra.targets.front().isValid()) {
          rid = ra.targets.front().regionId;
        }
      }
      if (!rid)
        rid = oracle->getGlobalRegionId(GV);
      if (rid) {
        Interval allocIv = Interval::top();
        if (auto sz = oracle->getConstantObjectSizeBytes(*rid)) {
          if (*sz <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            allocIv = Interval::point(static_cast<int64_t>(*sz));
        }
        return PointerAbstractValue::singleton(*rid, Interval::point(0),
                                               allocIv, nullable);
      }
    }
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull = nullable;
    return p;
  }
  if (const auto *Fn = llvm::dyn_cast<llvm::Function>(V)) {
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull = Fn->hasExternalWeakLinkage();
    return p;
  }
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V)) {
    PointerAbstractValue p = PointerAbstractValue::top();
    const uint64_t deref = Arg->getDereferenceableBytes();
    p.mayBeNull = !(Arg->hasNonNullAttr() || deref > 0);
    if (deref > 0 &&
        deref <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      p.offset = Interval::point(0);
      p.allocBytes = Interval{static_cast<int64_t>(deref), std::nullopt, false};
    }
    return p;
  }
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast)
      return resolvePointerValue(state, CE->getOperand(0), oracle, dl, F);
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base =
          resolvePointerValue(state, GEP->getPointerOperand(), oracle, dl, F);
      if (base.isBottom())
        return base;
      Interval delta =
          computeGepByteDelta(*GEP, *dl, [&](const llvm::Value *idx) {
            return queryGaugeInterval(state, idx);
          });
      return addPointerOffset(base, delta, GEP->isInBounds());
    }
  }
  return PointerAbstractValue::top();
}

GaugeValue resolvePointerGaugeOffset(const GaugeState &state,
                                     const llvm::Value *V,
                                     const PointerAbstractValue &resolvedPtr,
                                     const HeapRegionOracle *oracle,
                                     const llvm::DataLayout *dl,
                                     const llvm::Function *F) {
  if (!dl && oracle)
    dl = &oracle->getDataLayout();
  if (state.isBottom() || resolvedPtr.isBottom())
    return GaugeValue::bottom();
  if (!V || !V->getType()->isPointerTy() || resolvedPtr.isDefinitelyNull())
    return GaugeValue::top();
  if (auto symOff = state.getPointerGaugeOffset(V))
    return *symOff;
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast) {
      PointerAbstractValue innerPtr =
          resolvePointerValue(state, CE->getOperand(0), oracle, dl, F);
      return resolvePointerGaugeOffset(state, CE->getOperand(0), innerPtr,
                                       oracle, dl, F);
    }
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue basePtr =
          resolvePointerValue(state, GEP->getPointerOperand(), oracle, dl, F);
      GaugeValue baseOff = resolvePointerGaugeOffset(
          state, GEP->getPointerOperand(), basePtr, oracle, dl, F);
      GaugeValue delta = computeGepGaugeDelta(*GEP, *dl, state);
      return baseOff.add(delta);
    }
  }
  if (!resolvedPtr.offset.isTop())
    return GaugeValue::fromInterval(resolvedPtr.offset);
  return GaugeValue::top();
}

LinearExpressionT<uintptr_t> diffBoundExpr(const GaugeBound &a,
                                           const GaugeBound &b) {
  LinearExpressionT<uintptr_t> expr;
  expr.constant = Integer(a.constant) - Integer(b.constant);
  for (const auto &kv : a.coeffs)
    expr.terms[kv.first] = expr.terms[kv.first] + Integer(kv.second);
  for (const auto &kv : b.coeffs) {
    auto &slot = expr.terms[kv.first];
    slot = slot - Integer(kv.second);
    if (slot == 0)
      expr.terms.erase(kv.first);
  }
  return expr;
}

void applyCounterExprLeqZero(GaugeState &state,
                             const LinearExpressionT<uintptr_t> &expression) {
  if (state.isBottom())
    return;
  if (expression.terms.empty()) {
    if (expression.constant > 0)
      state.setBottom(true);
    return;
  }
  bool anyChanged = false;
  for (unsigned cycle = 0; cycle < 8 && !state.isBottom(); ++cycle) {
    bool changed = false;
    const bool feasible = solveLinearInequality(
        expression, [&](uintptr_t id) { return state.getCounterBound(id); },
        [&](uintptr_t id, const Interval &limit) {
          const Interval before = state.getCounterBound(id);
          const Interval after = before.intersect(limit);
          changed |= !(before == after);
          state.setCounterBound(id, after);
          return !state.isBottom();
        });
    if (!feasible)
      state.setBottom(true);
    anyChanged |= changed;
    if (!changed)
      break;
  }
  if (anyChanged && !state.isBottom())
    tightenPointerOffsetsFromGauges(state);
}

void applyCounterExprNeqZero(GaugeState &state,
                             const LinearExpressionT<uintptr_t> &expression) {
  if (state.isBottom())
    return;
  std::optional<Integer> minVal = expression.constant;
  std::optional<Integer> maxVal = expression.constant;
  for (const auto &term : expression.terms) {
    if (term.second == 0)
      continue;
    const Interval cb = state.getCounterBound(term.first);
    if (cb.isBottom()) {
      state.setBottom(true);
      return;
    }
    const int64_t loC = cb.lo ? std::max<int64_t>(0, *cb.lo) : int64_t{0};
    if (term.second > 0) {
      if (minVal)
        *minVal = *minVal + term.second * Integer(loC);
      if (maxVal && cb.hi)
        *maxVal = *maxVal + term.second * Integer(*cb.hi);
      else
        maxVal.reset();
    } else {
      if (minVal && cb.hi)
        *minVal = *minVal + term.second * Integer(*cb.hi);
      else
        minVal.reset();
      if (maxVal)
        *maxVal = *maxVal + term.second * Integer(loC);
    }
  }
  if (minVal && maxVal && *minVal == 0 && *maxVal == 0) {
    state.setBottom(true);
    return;
  }
  if (maxVal && *maxVal == 0) {
    LinearExpressionT<uintptr_t> lowered = expression;
    lowered.constant = lowered.constant + 1;
    applyCounterExprLeqZero(state, lowered);
  } else if (minVal && *minVal == 0) {
    LinearExpressionT<uintptr_t> lowered;
    lowered.add(expression, -1);
    lowered.constant = lowered.constant + 1;
    applyCounterExprLeqZero(state, lowered);
  }
}

GaugeState refineForPredicate(GaugeState out, const llvm::ICmpInst &cmp,
                              bool truthy, const HeapRegionOracle *oracle,
                              const llvm::DataLayout *dl) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  const llvm::Function *F = cmp.getFunction();
  llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy()) {
    PointerAbstractValue pL = resolvePointerValue(out, lhs, oracle, dl, F);
    PointerAbstractValue pR = resolvePointerValue(out, rhs, oracle, dl, F);
    if (pL.isBottom() || pR.isBottom())
      return GaugeState(true);
    if (pred == llvm::CmpInst::ICMP_EQ) {
      if (pL.isDefinitelyNull() && pR.isDefinitelyNull())
        return out;
      if (pL.isDefinitelyNull()) {
        if (pR.isDefinitelyNonNull())
          return GaugeState(true);
        if (!llvm::isa<llvm::Constant>(rhs))
          out.setPointer(rhs, PointerAbstractValue::nullPtr());
      } else if (pR.isDefinitelyNull()) {
        if (pL.isDefinitelyNonNull())
          return GaugeState(true);
        if (!llvm::isa<llvm::Constant>(lhs))
          out.setPointer(lhs, PointerAbstractValue::nullPtr());
      }
    } else if (pred == llvm::CmpInst::ICMP_NE) {
      if (pL.isDefinitelyNull() && pR.isDefinitelyNull())
        return GaugeState(true);
      if (pL.isDefinitelyNull() && !llvm::isa<llvm::Constant>(rhs)) {
        pR.mayBeNull = false;
        out.setPointer(rhs, pR);
      } else if (pR.isDefinitelyNull() && !llvm::isa<llvm::Constant>(lhs)) {
        pL.mayBeNull = false;
        out.setPointer(lhs, pL);
      }
    }
    return out;
  }

  if (!lhs->getType()->isIntegerTy() ||
      lhs->getType()->getIntegerBitWidth() > 64)
    return out;

  GaugeValue gL = queryGauge(out, lhs);
  GaugeValue gR = queryGauge(out, rhs);
  Interval iL = evalBoundInterval(gL, out.counterBounds());
  Interval iR = evalBoundInterval(gR, out.counterBounds());
  if (iL.isBottom() || iR.isBottom())
    return GaugeState(true);

  const unsigned width = lhs->getType()->getIntegerBitWidth();
  if (iL.isPoint() && iR.isPoint())
    return llvm::ICmpInst::compare(llvm::APInt(width, *iL.lo),
                                   llvm::APInt(width, *iR.lo), pred)
               ? out
               : GaugeState(true);
  if (width == 1 && llvm::CmpInst::isSigned(pred))
    return out;

  if (llvm::CmpInst::isUnsigned(pred)) {
    // Partition signed values into non-negative (>= 0) and strictly negative
    // (< 0) pieces: within each piece unsigned order coincides with signed
    // order, and every non-negative value is strictly <u every negative value.
    const bool swapped = (pred == llvm::CmpInst::ICMP_UGT ||
                          pred == llvm::CmpInst::ICMP_UGE);
    const bool strict = (pred == llvm::CmpInst::ICMP_ULT ||
                         pred == llvm::CmpInst::ICMP_UGT);
    const Interval &a = swapped ? iR : iL;
    const Interval &b = swapped ? iL : iR;
    const Interval aPos = width == 1
                              ? a.intersect(Interval{0, 1, false})
                              : a.intersect(Interval{0, std::nullopt, false});
    const Interval aNeg =
        width == 1 ? Interval::bottom()
                   : a.intersect(Interval{std::nullopt, -1, false});
    const Interval bPos = width == 1
                              ? b.intersect(Interval{0, 1, false})
                              : b.intersect(Interval{0, std::nullopt, false});
    const Interval bNeg =
        width == 1 ? Interval::bottom()
                   : b.intersect(Interval{std::nullopt, -1, false});

    auto refinePiece = [](const Interval &x, const Interval &y,
                          bool isStrict) -> std::pair<Interval, Interval> {
      if (x.isBottom() || y.isBottom())
        return {Interval::bottom(), Interval::bottom()};
      std::optional<int64_t> maxX = y.hi;
      std::optional<int64_t> minY = x.lo;
      if (isStrict) {
        if (maxX) {
          if (*maxX == std::numeric_limits<int64_t>::min())
            return {Interval::bottom(), Interval::bottom()};
          maxX = *maxX - 1;
        }
        if (minY) {
          if (*minY == std::numeric_limits<int64_t>::max())
            return {Interval::bottom(), Interval::bottom()};
          minY = *minY + 1;
        }
      }
      const Interval rX = x.intersect(Interval{std::nullopt, maxX, false});
      const Interval rY = y.intersect(Interval{minY, std::nullopt, false});
      if (rX.isBottom() || rY.isBottom())
        return {Interval::bottom(), Interval::bottom()};
      return {rX, rY};
    };

    Interval outA = Interval::bottom();
    Interval outB = Interval::bottom();
    auto accPiece = [&](const Interval &rA, const Interval &rB) {
      if (rA.isBottom() || rB.isBottom())
        return;
      outA = outA.join(rA);
      outB = outB.join(rB);
    };
    if (!aPos.isBottom() && !bPos.isBottom()) {
      auto [rA, rB] = refinePiece(aPos, bPos, strict);
      accPiece(rA, rB);
    }
    if (!aNeg.isBottom() && !bNeg.isBottom()) {
      auto [rA, rB] = refinePiece(aNeg, bNeg, strict);
      accPiece(rA, rB);
    }
    if (!aPos.isBottom() && !bNeg.isBottom()) {
      accPiece(aPos, bNeg);
    }
    if (outA.isBottom() || outB.isBottom())
      return GaugeState(true);

    const Interval &refL = swapped ? outB : outA;
    const Interval &refR = swapped ? outA : outB;
    if (!(refL == iL)) {
      GaugeDomain::refineInterval(out, lhs, refL);
      if (out.isBottom())
        return out;
    }
    if (!(refR == iR)) {
      GaugeDomain::refineInterval(out, rhs, refR);
      if (out.isBottom())
        return out;
    }
    // Re-query after partition tightening: if both operands are now known
    // non-negative or both strictly negative, unsigned order matches signed
    // order and we can apply symbolic relational gauge solving below.
    gL = queryGauge(out, lhs);
    gR = queryGauge(out, rhs);
    iL = evalBoundInterval(gL, out.counterBounds());
    iR = evalBoundInterval(gR, out.counterBounds());
    if (iL.isBottom() || iR.isBottom())
      return GaugeState(true);
    const bool bothNonNeg = iL.lo && *iL.lo >= 0 && iR.lo && *iR.lo >= 0;
    const bool bothNeg =
        width > 1 && iL.hi && *iL.hi < 0 && iR.hi && *iR.hi < 0;
    if (!bothNonNeg && !bothNeg)
      return out;
    switch (pred) {
    case llvm::CmpInst::ICMP_ULT:
      pred = llvm::CmpInst::ICMP_SLT;
      break;
    case llvm::CmpInst::ICMP_ULE:
      pred = llvm::CmpInst::ICMP_SLE;
      break;
    case llvm::CmpInst::ICMP_UGT:
      pred = llvm::CmpInst::ICMP_SGT;
      break;
    case llvm::CmpInst::ICMP_UGE:
      pred = llvm::CmpInst::ICMP_SGE;
      break;
    default:
      break;
    }
  }

  // Symbolic relational guard solving: translate `lhs <op> rhs` into linear
  // counter inequalities over `out.counterBounds()`.
  if (pred == llvm::CmpInst::ICMP_SLT) {
    if (gL.lb.finite && gR.ub.finite) {
      auto expr = diffBoundExpr(gL.lb, gR.ub);
      expr.constant = expr.constant + 1;
      applyCounterExprLeqZero(out, expr);
    }
  } else if (pred == llvm::CmpInst::ICMP_SLE) {
    if (gL.lb.finite && gR.ub.finite)
      applyCounterExprLeqZero(out, diffBoundExpr(gL.lb, gR.ub));
  } else if (pred == llvm::CmpInst::ICMP_SGT) {
    if (gR.lb.finite && gL.ub.finite) {
      auto expr = diffBoundExpr(gR.lb, gL.ub);
      expr.constant = expr.constant + 1;
      applyCounterExprLeqZero(out, expr);
    }
  } else if (pred == llvm::CmpInst::ICMP_SGE) {
    if (gR.lb.finite && gL.ub.finite)
      applyCounterExprLeqZero(out, diffBoundExpr(gR.lb, gL.ub));
  } else if (pred == llvm::CmpInst::ICMP_EQ) {
    if (gL.lb.finite && gR.ub.finite)
      applyCounterExprLeqZero(out, diffBoundExpr(gL.lb, gR.ub));
    if (!out.isBottom() && gR.lb.finite && gL.ub.finite)
      applyCounterExprLeqZero(out, diffBoundExpr(gR.lb, gL.ub));
  } else if (pred == llvm::CmpInst::ICMP_NE) {
    if (gL.lb.finite && gL.ub.finite && gR.lb.finite && gR.ub.finite &&
        gL.lb.constant == gL.ub.constant && gL.lb.coeffs == gL.ub.coeffs &&
        gR.lb.constant == gR.ub.constant && gR.lb.coeffs == gR.ub.coeffs) {
      applyCounterExprNeqZero(out, diffBoundExpr(gL.lb, gR.lb));
    }
  }
  if (out.isBottom())
    return out;

  // Re-evaluate projected intervals after symbolic counter tightening and
  // refine both operands symmetrically.
  iL = evalBoundInterval(queryGauge(out, lhs), out.counterBounds());
  iR = evalBoundInterval(queryGauge(out, rhs), out.counterBounds());
  if (iL.isBottom() || iR.isBottom())
    return GaugeState(true);

  if (pred == llvm::CmpInst::ICMP_SLT) {
    if (iR.hi) {
      if (*iR.hi == std::numeric_limits<int64_t>::min())
        return GaugeState(true);
      GaugeDomain::refineInterval(out, lhs, {std::nullopt, *iR.hi - 1, false});
    }
    if (!out.isBottom() && iL.lo) {
      if (*iL.lo == std::numeric_limits<int64_t>::max())
        return GaugeState(true);
      GaugeDomain::refineInterval(out, rhs, {*iL.lo + 1, std::nullopt, false});
    }
  } else if (pred == llvm::CmpInst::ICMP_SLE) {
    if (iR.hi)
      GaugeDomain::refineInterval(out, lhs, {std::nullopt, *iR.hi, false});
    if (!out.isBottom() && iL.lo)
      GaugeDomain::refineInterval(out, rhs, {*iL.lo, std::nullopt, false});
  } else if (pred == llvm::CmpInst::ICMP_SGT) {
    if (iR.lo) {
      if (*iR.lo == std::numeric_limits<int64_t>::max())
        return GaugeState(true);
      GaugeDomain::refineInterval(out, lhs, {*iR.lo + 1, std::nullopt, false});
    }
    if (!out.isBottom() && iL.hi) {
      if (*iL.hi == std::numeric_limits<int64_t>::min())
        return GaugeState(true);
      GaugeDomain::refineInterval(out, rhs, {std::nullopt, *iL.hi - 1, false});
    }
  } else if (pred == llvm::CmpInst::ICMP_SGE) {
    if (iR.lo)
      GaugeDomain::refineInterval(out, lhs, {*iR.lo, std::nullopt, false});
    if (!out.isBottom() && iL.hi)
      GaugeDomain::refineInterval(out, rhs, {std::nullopt, *iL.hi, false});
  } else if (pred == llvm::CmpInst::ICMP_EQ) {
    const Interval common = iL.intersect(iR);
    if (common.isBottom())
      return GaugeState(true);
    GaugeDomain::refineInterval(out, lhs, common);
    if (!out.isBottom())
      GaugeDomain::refineInterval(out, rhs, common);
  } else if (pred == llvm::CmpInst::ICMP_NE) {
    if (iL.isPoint() && iR.isPoint() && *iL.lo == *iR.lo)
      return GaugeState(true);
    if (iR.isPoint() && iR.lo) {
      if (iL.lo && *iL.lo == *iR.lo) {
        if (*iL.lo == std::numeric_limits<int64_t>::max())
          return GaugeState(true);
        GaugeDomain::refineInterval(out, lhs,
                                    {*iL.lo + 1, std::nullopt, false});
      } else if (iL.hi && *iL.hi == *iR.lo) {
        if (*iL.hi == std::numeric_limits<int64_t>::min())
          return GaugeState(true);
        GaugeDomain::refineInterval(out, lhs,
                                    {std::nullopt, *iL.hi - 1, false});
      }
    }
    if (!out.isBottom() && iL.isPoint() && iL.lo) {
      if (iR.lo && *iR.lo == *iL.lo) {
        if (*iR.lo == std::numeric_limits<int64_t>::max())
          return GaugeState(true);
        GaugeDomain::refineInterval(out, rhs,
                                    {*iR.lo + 1, std::nullopt, false});
      } else if (iR.hi && *iR.hi == *iL.lo) {
        if (*iR.hi == std::numeric_limits<int64_t>::min())
          return GaugeState(true);
        GaugeDomain::refineInterval(out, rhs,
                                    {std::nullopt, *iR.hi - 1, false});
      }
    }
  }
  if (!out.isBottom())
    tightenPointerOffsetsFromGauges(out);
  return out;
}

GaugeState refineForCondition(GaugeState out, const llvm::Value *cond,
                              bool truthy, const HeapRegionOracle *oracle,
                              const llvm::DataLayout *dl, unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : GaugeState(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy, oracle, dl);
    if (!out.isBottom()) {
      if (auto c = comparisonConstraint(
              *cmp, truthy,
              [&](const llvm::Value *v) { return queryGaugeInterval(out, v); }))
        GaugeDomain::addConstraints(out, {*c});
    }
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond);
             bo && bo->getType()->isIntegerTy(1) && depth < 8) {
    if (bo->getOpcode() == llvm::Instruction::And && truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), true, oracle,
                               dl, depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), true, oracle,
                               dl, depth + 1);
    } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), false, oracle,
                               dl, depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), false, oracle,
                               dl, depth + 1);
    }
  }
  if (!out.isBottom() && cond->getType()->isIntegerTy(1)) {
    Interval cur = queryGaugeInterval(out, cond);
    Interval req = cur.intersect(Interval::point(truthy ? 1 : 0));
    if (req.isBottom())
      return GaugeState(true);
    if (!llvm::isa<llvm::Constant>(cond) && out.get(cond).lb.coeffs.empty() &&
        out.get(cond).ub.coeffs.empty())
      out.set(cond, GaugeValue::fromInterval(req));
  }
  return out;
}

} // namespace

const HeapRegionOracle *
GaugeDomain::resolveOracle(const llvm::Module *M) const {
  if (oracle_)
    return oracle_;
  if (!aliasAnalysis_ || !M)
    return nullptr;
  if (!ownedOracle_ || ownedOracleModule_ != M) {
    ownedOracle_ = std::make_shared<HeapRegionOracle>(*M, aliasAnalysis_);
    ownedOracleModule_ = M;
  }
  return ownedOracle_.get();
}

GaugeDomain::CounterAlignment
GaugeDomain::inferCounterAlignment(const State &target, const State &source,
                                   bool requireFunctional) {
  CounterAlignment result;
  if (target.isBottom() || source.isBottom())
    return result;

  struct SingleCounterForm {
    uintptr_t cid = 0;
    int64_t coeff = 0;
    int64_t constant = 0;
    bool exact = false;
  };
  auto extractSingle = [](const GaugeValue &gv) -> std::optional<SingleCounterForm> {
    if (gv.isBottom())
      return std::nullopt;
    if (gv.lb.finite && gv.ub.finite && gv.lb.constant == gv.ub.constant &&
        gv.lb.coeffs == gv.ub.coeffs && gv.lb.coeffs.size() == 1) {
      const auto &term = *gv.lb.coeffs.begin();
      if (term.second != 0)
        return SingleCounterForm{term.first, term.second, gv.lb.constant, true};
    }
    if (gv.lb.finite && gv.lb.coeffs.size() == 1 &&
        (!gv.ub.finite || gv.ub.coeffs == gv.lb.coeffs)) {
      const auto &term = *gv.lb.coeffs.begin();
      if (term.second != 0)
        return SingleCounterForm{term.first, term.second, gv.lb.constant, false};
    }
    if (gv.ub.finite && gv.ub.coeffs.size() == 1 && !gv.lb.finite) {
      const auto &term = *gv.ub.coeffs.begin();
      if (term.second != 0)
        return SingleCounterForm{term.first, term.second, gv.ub.constant, false};
    }
    return std::nullopt;
  };

  auto collectCounters = [](const State &st, std::set<uintptr_t> &out) {
    for (const auto &c : st.counterBounds())
      out.insert(c.first);
    for (const auto &s : st.sections())
      if (s.second.has_value())
        out.insert(s.first);
    auto scan = [&](const GaugeValue &gv) {
      for (const auto &t : gv.lb.coeffs)
        out.insert(t.first);
      for (const auto &t : gv.ub.coeffs)
        out.insert(t.first);
    };
    for (const auto &kv : st.values())
      scan(kv.second);
    for (const auto &kv : st.pointerGaugeOffsets())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().entries())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().smashedEntries())
      scan(kv.second.val);
  };

  std::set<uintptr_t> targetCounters, sourceCounters;
  collectCounters(target, targetCounters);
  collectCounters(source, sourceCounters);
  if (targetCounters.empty() || sourceCounters.empty())
    return result;

  if (requireFunctional) {
    // Functional alignment for narrowing: a source counter `d` is mapped to
    // `c + shift` ONLY when a shared variable or singleton cell is an exact
    // single-counter equality in both states with equal non-zero slope `k`:
    //   target: a0 + k * c,  source: b0 + k * d
    //   => k * (d - c) = a0 - b0  =>  d = c + (a0 - b0) / k.
    auto considerPair = [&](const GaugeValue &gvT, const GaugeValue &gvS) {
      auto fT = extractSingle(gvT);
      auto fS = extractSingle(gvS);
      if (!fT || !fS || !fT->exact || !fS->exact || fT->coeff != fS->coeff)
        return;
      const __int128 diff =
          static_cast<__int128>(fT->constant) - static_cast<__int128>(fS->constant);
      const __int128 k = static_cast<__int128>(fT->coeff);
      if (diff % k != 0) {
        result.contradiction = true;
        return;
      }
      const __int128 shift128 = diff / k;
      if (shift128 < std::numeric_limits<int64_t>::min() ||
          shift128 > std::numeric_limits<int64_t>::max())
        return;
      const int64_t shift = static_cast<int64_t>(shift128);
      auto it = result.mapping.find(fS->cid);
      if (it == result.mapping.end()) {
        result.mapping[fS->cid] = GaugeCounterMapEntry{fT->cid, shift};
      } else if (it->second.target == fT->cid && it->second.shift != shift) {
        // Two exact equalities force incompatible shifts for the same pair.
        result.contradiction = true;
      }
    };

    for (const auto &kv : source.values()) {
      auto gvT = target.get(kv.first);
      if (!gvT.isTop())
        considerPair(gvT, kv.second);
      if (result.contradiction)
        return result;
    }
    for (const auto &kv : source.pointerGaugeOffsets()) {
      auto gvT = target.getPointerGaugeOffset(kv.first);
      if (gvT && !gvT->isTop())
        considerPair(*gvT, kv.second);
      if (result.contradiction)
        return result;
    }
    for (const auto &kv : source.regionMemory().entries()) {
      if (!kv.first.isSingletonScalar())
        continue;
      auto gvT = target.regionMemory().lookup(kv.first);
      if (!gvT.isTop())
        considerPair(gvT, kv.second);
      if (result.contradiction)
        return result;
    }
    return result;
  }

  // Non-functional (existential) alignment for join / widen / leq:
  // Score candidate pairs (srcCid -> (dstCid, shift)) by how many shared
  // scalars and memory cells agree in slope and constant under that mapping,
  // subject to the non-negativity constraint `srcBound.lo - shift >= 0`.
  struct CandidateKey {
    uintptr_t src;
    uintptr_t dst;
    int64_t shift;
    bool operator<(const CandidateKey &o) const {
      return std::tie(src, dst, shift) < std::tie(o.src, o.dst, o.shift);
    }
  };
  std::map<CandidateKey, int> scores;
  auto scorePair = [&](const GaugeValue &gvT, const GaugeValue &gvS) {
    auto fT = extractSingle(gvT);
    auto fS = extractSingle(gvS);
    if (!fT || !fS || fT->coeff != fS->coeff)
      return;
    const __int128 diff =
        static_cast<__int128>(fT->constant) - static_cast<__int128>(fS->constant);
    const __int128 k = static_cast<__int128>(fT->coeff);
    if (diff % k != 0)
      return;
    const __int128 shift128 = diff / k;
    if (shift128 < std::numeric_limits<int64_t>::min() ||
        shift128 > std::numeric_limits<int64_t>::max())
      return;
    const int64_t shift = static_cast<int64_t>(shift128);
    // Rewritten counter value is c_dst = c_src - shift. Must stay >= 0 for
    // every concrete value of c_src.
    const Interval cbS = source.getCounterBound(fS->cid);
    const int64_t loS = cbS.lo ? *cbS.lo : 0;
    const __int128 newLo =
        static_cast<__int128>(loS) - static_cast<__int128>(shift);
    if (newLo < 0 || newLo > std::numeric_limits<int64_t>::max())
      return;
    if (cbS.hi) {
      const __int128 newHi =
          static_cast<__int128>(*cbS.hi) - static_cast<__int128>(shift);
      if (newHi < 0 || newHi > std::numeric_limits<int64_t>::max())
        return;
    }
    scores[CandidateKey{fS->cid, fT->cid, shift}] += (fT->exact && fS->exact) ? 2 : 1;
  };

  for (const auto &kv : source.values()) {
    auto gvT = target.get(kv.first);
    if (!gvT.isTop())
      scorePair(gvT, kv.second);
  }
  for (const auto &kv : source.pointerGaugeOffsets()) {
    auto gvT = target.getPointerGaugeOffset(kv.first);
    if (gvT && !gvT->isTop())
      scorePair(*gvT, kv.second);
  }
  for (const auto &kv : source.regionMemory().entries()) {
    auto gvT = target.regionMemory().lookup(kv.first);
    if (!gvT.isTop())
      scorePair(gvT, kv.second);
  }
  for (const auto &kv : source.regionMemory().smashedEntries()) {
    auto gvT = target.regionMemory().lookupSmashed(kv.first, kv.second.elemBytes);
    if (!gvT.isTop())
      scorePair(gvT, kv.second.val);
  }

  // Greedily pick highest-scoring injective mapping (preferring zero shift and
  // identical counter IDs on ties).
  std::vector<std::pair<int, CandidateKey>> ranked;
  ranked.reserve(scores.size());
  for (const auto &kv : scores)
    ranked.emplace_back(kv.second, kv.first);
  std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
    if (a.first != b.first)
      return a.first > b.first;
    const bool aZero = (a.second.shift == 0);
    const bool bZero = (b.second.shift == 0);
    if (aZero != bZero)
      return aZero;
    const bool aSame = (a.second.src == a.second.dst);
    const bool bSame = (b.second.src == b.second.dst);
    if (aSame != bSame)
      return aSame;
    return a.second < b.second;
  });

  std::set<uintptr_t> usedDst;
  for (const auto &entry : ranked) {
    const auto &cand = entry.second;
    if (result.mapping.count(cand.src) || usedDst.count(cand.dst))
      continue;
    result.mapping[cand.src] = GaugeCounterMapEntry{cand.dst, cand.shift};
    usedDst.insert(cand.dst);
  }

  // If any unmapped source counter collides with a newly occupied target ID,
  // alpha-rename it to a fresh ID so unrelated counters are never conflated.
  std::set<uintptr_t> occupied = targetCounters;
  occupied.insert(sourceCounters.begin(), sourceCounters.end());
  occupied.insert(usedDst.begin(), usedDst.end());
  uintptr_t nextFresh = 1;
  for (uintptr_t srcCid : sourceCounters) {
    if (result.mapping.count(srcCid))
      continue;
    if (usedDst.count(srcCid)) {
      while (occupied.count(nextFresh))
        ++nextFresh;
      result.mapping[srcCid] = GaugeCounterMapEntry{nextFresh, 0};
      occupied.insert(nextFresh);
      usedDst.insert(nextFresh);
    }
  }
  return result;
}

GaugeState GaugeDomain::remapStateCounters(const State &source,
                                           const GaugeCounterMap &mapping) {
  if (source.isBottom() || mapping.empty())
    return source;
  bool identity = true;
  for (const auto &kv : mapping) {
    if (kv.first != kv.second.target || kv.second.shift != 0) {
      identity = false;
      break;
    }
  }
  if (identity)
    return source;

  State out(false);
  std::set<uintptr_t> activeSourceCounters;
  for (const auto &c : source.counterBounds())
    activeSourceCounters.insert(c.first);
  for (const auto &s : source.sections())
    if (s.second.has_value())
      activeSourceCounters.insert(s.first);
  auto recordCounters = [&](const GaugeValue &gv) {
    for (const auto &t : gv.lb.coeffs)
      activeSourceCounters.insert(t.first);
    for (const auto &t : gv.ub.coeffs)
      activeSourceCounters.insert(t.first);
  };
  for (const auto &kv : source.values()) {
    recordCounters(kv.second);
    out.set(kv.first, kv.second.remapCounters(mapping));
  }
  out.regionMemory() = source.regionMemory();
  out.regionMemory().transformValues([&](GaugeValue &gv) {
    recordCounters(gv);
    gv = gv.remapCounters(mapping);
  });
  out.pointerRegionMemory() = source.pointerRegionMemory();
  out.pointers() = source.pointers();
  for (const auto &kv : source.pointerGaugeOffsets()) {
    recordCounters(kv.second);
    out.setPointerGaugeOffset(kv.first, kv.second.remapCounters(mapping));
  }
  out.zeroInitRegions() = source.zeroInitRegions();

  for (uintptr_t srcCid : activeSourceCounters) {
    Interval cb = source.getCounterBound(srcCid);
    uintptr_t dstCid = srcCid;
    int64_t shift = 0;
    auto it = mapping.find(srcCid);
    if (it != mapping.end()) {
      dstCid = it->second.target;
      shift = it->second.shift;
    }
    if (shift != 0 && !cb.isBottom()) {
      Interval shifted;
      if (cb.lo) {
        __int128 nl = static_cast<__int128>(*cb.lo) - static_cast<__int128>(shift);
        if (nl >= 0 && nl <= std::numeric_limits<int64_t>::max())
          shifted.lo = static_cast<int64_t>(nl);
        else if (nl < 0)
          shifted.lo = 0;
      }
      if (cb.hi) {
        __int128 nh = static_cast<__int128>(*cb.hi) - static_cast<__int128>(shift);
        if (nh >= 0 && nh <= std::numeric_limits<int64_t>::max())
          shifted.hi = static_cast<int64_t>(nh);
        else if (nh < 0)
          shifted = Interval::bottom();
      }
      cb = shifted;
    }
    if (source.counterBounds().count(srcCid) || shift != 0)
      out.setCounterBound(dstCid, cb);
    if (auto sec = source.getSection(srcCid)) {
      __int128 ns = static_cast<__int128>(*sec) - static_cast<__int128>(shift);
      if (ns >= 0 && ns <= std::numeric_limits<int64_t>::max())
        out.setSection(dstCid, static_cast<int64_t>(ns));
      else if (ns < 0)
        out.setBottom(true);
    }
  }
  return out;
}

bool GaugeDomain::leq(const State &a, const State &b) const {
  if (&a == &b || a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  if (a.pointers_.sameBacking(b.pointers_) &&
      a.values_.sameBacking(b.values_) &&
      a.counterBounds_.sameBacking(b.counterBounds_) &&
      a.sections_.sameBacking(b.sections_) &&
      a.regionMemory_.sameBacking(b.regionMemory_) &&
      a.pointerGaugeOffsets_.sameBacking(b.pointerGaugeOffsets_) &&
      a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_) &&
      a.zeroInitRegions_.sameBacking(b.zeroInitRegions_))
    return true;
  if (!a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    if (a.zeroInitRegionsRead().size() < b.zeroInitRegionsRead().size())
      return false;
  }
  if (!a.pointers_.sameBacking(b.pointers_)) {
    if (a.pointersRead().size() < b.pointersRead().size())
      return false;
  }

  auto collectStateCounters = [](const State &st, std::set<uintptr_t> &out) {
    for (const auto &c : st.counterBounds())
      out.insert(c.first);
    for (const auto &s : st.sections())
      if (s.second.has_value())
        out.insert(s.first);
    auto scan = [&](const GaugeValue &gv) {
      for (const auto &t : gv.lb.coeffs)
        out.insert(t.first);
      for (const auto &t : gv.ub.coeffs)
        out.insert(t.first);
    };
    for (const auto &kv : st.values())
      scan(kv.second);
    for (const auto &kv : st.pointerGaugeOffsets())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().entries())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().smashedEntries())
      scan(kv.second.val);
  };

  auto checkDirect = [&](const State &candA, const State &origA,
                         const std::set<uintptr_t> *shiftedCounters,
                         int64_t counterDelta) -> bool {
    std::set<uintptr_t> referencedCounters;
    auto checkGaugeLeq = [&](const GaugeValue &va, const GaugeValue &vb) -> bool {
      if (!vb.lb.finite && !vb.ub.finite)
        return true;
      bool linearMatch = true;
      if (vb.lb.finite) {
        // Venet coefficient-wise order: since all counters are non-negative,
        // vb.lb <= va.lb holds when vb.lb.constant <= va.lb.constant and
        // vb.lb.coeff(c) <= va.lb.coeff(c) for every counter c.
        if (va.lb.finite && vb.lb.leq(va.lb)) {
          for (const auto &ckv : vb.lb.coeffs)
            referencedCounters.insert(ckv.first);
          if (!vb.lb.coeffs.empty()) {
            for (const auto &ckv : va.lb.coeffs)
              referencedCounters.insert(ckv.first);
          }
        } else {
          Interval ia = evalBoundInterval(va, candA.counterBounds());
          Interval ib = evalBoundInterval(vb, b.counterBounds());
          bool allPointVb = true;
          for (const auto &ckv : vb.lb.coeffs) {
            if (!b.getCounterBound(ckv.first).isPoint()) {
              allPointVb = false;
              break;
            }
          }
          if (!allPointVb || !ia.lo || !ib.lo || *ia.lo < *ib.lo)
            linearMatch = false;
        }
      }
      if (vb.ub.finite && linearMatch) {
        if (va.ub.finite && va.ub.leq(vb.ub)) {
          for (const auto &ckv : vb.ub.coeffs)
            referencedCounters.insert(ckv.first);
          if (!vb.ub.coeffs.empty()) {
            for (const auto &ckv : va.ub.coeffs)
              referencedCounters.insert(ckv.first);
          }
        } else {
          Interval ia = evalBoundInterval(va, candA.counterBounds());
          Interval ib = evalBoundInterval(vb, b.counterBounds());
          bool allPointVb = true;
          for (const auto &ckv : vb.ub.coeffs) {
            if (!b.getCounterBound(ckv.first).isPoint()) {
              allPointVb = false;
              break;
            }
          }
          if (!allPointVb || !ia.hi || !ib.hi || *ia.hi > *ib.hi)
            linearMatch = false;
        }
      }
      return linearMatch;
    };
    for (const auto &kv : b.values()) {
      if (!checkGaugeLeq(candA.get(kv.first), kv.second))
        return false;
    }
    for (const auto &kv : b.pointerGaugeOffsets()) {
      GaugeValue va = candA.getPointerGaugeOffset(kv.first)
                          .value_or(GaugeValue::top());
      if (va.isTop()) {
        if (auto pa = candA.getPointer(kv.first)) {
          if (!pa->isDefinitelyNull() && !pa->offset.isTop())
            va = GaugeValue::fromInterval(pa->offset);
        }
      }
      if (!checkGaugeLeq(va, kv.second))
        return false;
    }
    for (const auto &skv : b.sections()) {
      if (!skv.second.has_value())
        continue;
      const uintptr_t cid = skv.first;
      const int64_t secB = *skv.second;
      const bool isShifted =
          counterDelta != 0 &&
          (!shiftedCounters || shiftedCounters->count(cid) != 0);
      const int64_t effDelta = isShifted ? counterDelta : 0;
      if (auto secA = origA.getSection(cid)) {
        if (static_cast<__int128>(*secA) + effDelta != secB)
          return false;
      } else {
        const Interval cbA = origA.getCounterBound(cid);
        if (!cbA.isPoint() || !cbA.lo ||
            static_cast<__int128>(*cbA.lo) + effDelta != secB)
          return false;
      }
    }
    for (const auto &entry : b.regionMemory().entries()) {
      for (const auto &term : entry.second.lb.coeffs)
        referencedCounters.insert(term.first);
      for (const auto &term : entry.second.ub.coeffs)
        referencedCounters.insert(term.first);
    }
    for (const auto &entry : b.regionMemory().smashedEntries()) {
      for (const auto &term : entry.second.val.lb.coeffs)
        referencedCounters.insert(term.first);
      for (const auto &term : entry.second.val.ub.coeffs)
        referencedCounters.insert(term.first);
    }
    if (!referencedCounters.empty()) {
      std::set<uintptr_t> origACounters;
      collectStateCounters(origA, origACounters);
      for (uintptr_t cid : referencedCounters) {
        // If origA does not bind `cid` at all, any non-negative witness in
        // b.getCounterBound(cid) satisfies coefficient-wise domination.
        if (!origACounters.count(cid))
          continue;
        Interval cbA = origA.getCounterBound(cid);
        const bool isShifted =
            counterDelta != 0 &&
            (!shiftedCounters || shiftedCounters->count(cid) != 0);
        if (isShifted && !cbA.isBottom()) {
          if (cbA.lo) {
            int64_t nl = 0;
            if (__builtin_add_overflow(*cbA.lo, counterDelta, &nl))
              cbA.lo = std::nullopt;
            else
              cbA.lo = nl;
          }
          if (cbA.hi) {
            int64_t nh = 0;
            if (__builtin_add_overflow(*cbA.hi, counterDelta, &nh))
              cbA.hi = std::nullopt;
            else
              cbA.hi = nh;
          }
        }
        Interval cbB = b.getCounterBound(cid);
        if (!IntervalDomain::intervalLeq(cbA, cbB))
          return false;
      }
    }
    return true;
  };

  const State *checkedA = &a;
  State alignedA;
  bool valsOk = false;
  if (a.values_.sameBacking(b.values_) &&
      a.counterBounds_.sameBacking(b.counterBounds_) &&
      a.sections_.sameBacking(b.sections_) &&
      a.regionMemory_.sameBacking(b.regionMemory_) &&
      a.pointerGaugeOffsets_.sameBacking(b.pointerGaugeOffsets_)) {
    valsOk = true;
  } else {
    valsOk = checkDirect(a, a, nullptr, 0) &&
             (a.regionMemory_.sameBacking(b.regionMemory_) ||
              a.regionMemory().leq(b.regionMemory()));
  }
  if (!valsOk) {
    auto alignment = inferCounterAlignment(b, a, /*requireFunctional=*/false);
    if (!alignment.mapping.empty()) {
      alignedA = remapStateCounters(a, alignment.mapping);
      if (!alignedA.isBottom() && checkDirect(alignedA, alignedA, nullptr, 0) &&
          alignedA.regionMemory().leq(b.regionMemory())) {
        checkedA = &alignedA;
        valsOk = true;
      }
    }
  }
  if (!valsOk && !b.counterBounds().empty() && a.regionMemory().empty() &&
      b.regionMemory().empty()) {
    // Fallback inductive step lambda_b = lambda_a + 1 for shared loop counters.
    State shifted = a;
    std::set<uintptr_t> allShifted;
    for (const auto &ckv : b.counterBounds()) {
      allShifted.insert(ckv.first);
      for (const auto &vkv : a.values()) {
        if (vkv.second.lb.coeffs.count(ckv.first) ||
            vkv.second.ub.coeffs.count(ckv.first)) {
          shifted.set(vkv.first,
                      shifted.get(vkv.first).shiftCounter(ckv.first, -1));
        }
      }
      for (const auto &pkv : a.pointerGaugeOffsets()) {
        if (pkv.second.lb.coeffs.count(ckv.first) ||
            pkv.second.ub.coeffs.count(ckv.first)) {
          auto cur = shifted.getPointerGaugeOffset(pkv.first);
          if (cur)
            shifted.setPointerGaugeOffset(pkv.first,
                                          cur->shiftCounter(ckv.first, -1));
        }
      }
    }
    valsOk = checkDirect(shifted, a, &allShifted, 1);
    // For nested loops, also test stepping a single inner counter by +1 while
    // keeping outer counters unchanged.
    if (!valsOk && b.counterBounds().size() > 1) {
      for (const auto &ckv : b.counterBounds()) {
        State singleShifted = a;
        bool touched = false;
        for (const auto &vkv : a.values()) {
          if (vkv.second.lb.coeffs.count(ckv.first) ||
              vkv.second.ub.coeffs.count(ckv.first)) {
            singleShifted.set(
                vkv.first,
                singleShifted.get(vkv.first).shiftCounter(ckv.first, -1));
            touched = true;
          }
        }
        for (const auto &pkv : a.pointerGaugeOffsets()) {
          if (pkv.second.lb.coeffs.count(ckv.first) ||
              pkv.second.ub.coeffs.count(ckv.first)) {
            auto cur = singleShifted.getPointerGaugeOffset(pkv.first);
            if (cur) {
              singleShifted.setPointerGaugeOffset(
                  pkv.first, cur->shiftCounter(ckv.first, -1));
              touched = true;
            }
          }
        }
        if (touched) {
          std::set<uintptr_t> onlyThis{ckv.first};
          if (checkDirect(singleShifted, a, &onlyThis, 1)) {
            valsOk = true;
            break;
          }
        }
      }
    }
  }
  if (!valsOk)
    return false;
  (void)checkedA;
  if (!a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_) &&
      !a.pointerRegionMemory().leq(b.pointerRegionMemory()))
    return false;
  if (!a.pointers_.sameBacking(b.pointers_)) {
    for (const auto &kv : b.pointers()) {
      auto pa = a.getPointer(kv.first).value_or(PointerAbstractValue::top());
      if (!pa.leq(kv.second))
        return false;
    }
  }
  if (!a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    for (uint32_t z : b.zeroInitRegions()) {
      if (a.zeroInitRegions().count(z) == 0)
        return false;
    }
  }
  return true;
}

GaugeState GaugeDomain::join(const State &a, const State &b) const {
  if (&a == &b)
    return a;
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  if (a.values_.sameBacking(b.values_) &&
      a.counterBounds_.sameBacking(b.counterBounds_) &&
      a.sections_.sameBacking(b.sections_) &&
      a.regionMemory_.sameBacking(b.regionMemory_) &&
      a.pointers_.sameBacking(b.pointers_) &&
      a.pointerGaugeOffsets_.sameBacking(b.pointerGaugeOffsets_) &&
      a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_) &&
      a.zeroInitRegions_.sameBacking(b.zeroInitRegions_))
    return a;
  auto alignment = inferCounterAlignment(a, b, /*requireFunctional=*/false);
  const State alignedBStorage =
      alignment.mapping.empty() ? State() : remapStateCounters(b, alignment.mapping);
  const State &bAligned = alignment.mapping.empty() ? b : alignedBStorage;

  // Uniformize counters (IKOS uniformize_counters): coalesce any counter
  // present in only one branch using its finite bound in that branch rather
  // than joining against an unconstrained default [0, +inf) bound.
  auto collectActiveCounters = [](const State &st, std::set<uintptr_t> &out) {
    for (const auto &c : st.counterBounds())
      out.insert(c.first);
    for (const auto &s : st.sections())
      if (s.second.has_value())
        out.insert(s.first);
    auto scan = [&](const GaugeValue &gv) {
      for (const auto &t : gv.lb.coeffs)
        out.insert(t.first);
      for (const auto &t : gv.ub.coeffs)
        out.insert(t.first);
    };
    for (const auto &kv : st.values())
      scan(kv.second);
    for (const auto &kv : st.pointerGaugeOffsets())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().entries())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().smashedEntries())
      scan(kv.second.val);
  };
  std::set<uintptr_t> countersA, countersB;
  collectActiveCounters(a, countersA);
  collectActiveCounters(bAligned, countersB);

  State aCoalesced;
  const State *aUse = &a;
  for (uintptr_t cid : countersA) {
    if (!countersB.count(cid)) {
      if (aUse == &a) {
        aCoalesced = a;
        aUse = &aCoalesced;
      }
      counterForget(aCoalesced, cid);
    }
  }
  State bCoalesced;
  const State *bUse = &bAligned;
  for (uintptr_t cid : countersB) {
    if (!countersA.count(cid)) {
      if (bUse == &bAligned) {
        bCoalesced = bAligned;
        bUse = &bCoalesced;
      }
      counterForget(bCoalesced, cid);
    }
  }

  State r(false);
  std::set<uintptr_t> liveCounters;
  for (const auto &kv : aUse->values()) {
    GaugeValue gb = bUse->get(kv.first);
    if (gb.isTop())
      continue;
    GaugeValue j =
        kv.second.join(gb, aUse->counterBounds(), bUse->counterBounds());
    if (!j.isTop()) {
      for (const auto &c : j.lb.coeffs)
        liveCounters.insert(c.first);
      for (const auto &c : j.ub.coeffs)
        liveCounters.insert(c.first);
      r.set(kv.first, j);
    }
  }
  auto memoryJoin = aUse->regionMemory();
  memoryJoin.joinWith(bUse->regionMemory());
  auto collectMemoryCounters = [&](const GaugeValue &value) {
    for (const auto &term : value.lb.coeffs)
      liveCounters.insert(term.first);
    for (const auto &term : value.ub.coeffs)
      liveCounters.insert(term.first);
  };
  for (const auto &entry : memoryJoin.entries())
    collectMemoryCounters(entry.second);
  for (const auto &entry : memoryJoin.smashedEntries())
    collectMemoryCounters(entry.second.val);
  for (const auto &kv : aUse->pointerGaugeOffsets()) {
    auto ob = bUse->getPointerGaugeOffset(kv.first);
    if (!ob) {
      if (auto pb = bUse->getPointer(kv.first);
          pb && !pb->isDefinitelyNull() && !pb->offset.isTop())
        ob = GaugeValue::fromInterval(pb->offset);
    }
    if (!ob || ob->isTop())
      continue;
    GaugeValue j =
        kv.second.join(*ob, aUse->counterBounds(), bUse->counterBounds());
    if (!j.isTop()) {
      for (const auto &c : j.lb.coeffs)
        liveCounters.insert(c.first);
      for (const auto &c : j.ub.coeffs)
        liveCounters.insert(c.first);
      r.setPointerGaugeOffset(kv.first, std::move(j));
    }
  }
  for (const auto &kv : bUse->pointerGaugeOffsets()) {
    if (aUse->pointerGaugeOffsets().count(kv.first))
      continue;
    auto pa = aUse->getPointer(kv.first);
    if (!pa || pa->isDefinitelyNull() || pa->offset.isTop())
      continue;
    GaugeValue j = GaugeValue::fromInterval(pa->offset)
                       .join(kv.second, aUse->counterBounds(),
                             bUse->counterBounds());
    if (!j.isTop()) {
      for (const auto &c : j.lb.coeffs)
        liveCounters.insert(c.first);
      for (const auto &c : j.ub.coeffs)
        liveCounters.insert(c.first);
      r.setPointerGaugeOffset(kv.first, std::move(j));
    }
  }
  // Section domain join: keep constant section k = c iff both branches agree.
  for (const auto &skv : aUse->sections()) {
    if (!skv.second.has_value())
      continue;
    if (auto secB = bUse->getSection(skv.first);
        secB.has_value() && *secB == *skv.second) {
      r.setSection(skv.first, *skv.second);
      liveCounters.insert(skv.first);
    }
  }
  for (uintptr_t cid : liveCounters) {
    r.setCounterBound(
        cid, aUse->getCounterBound(cid).join(bUse->getCounterBound(cid)));
  }
  r.regionMemory() = std::move(memoryJoin);
  if (a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_)) {
    r.pointerRegionMemory_ = a.pointerRegionMemory_;
  } else if (!a.pointerRegionMemoryRead().empty() &&
             !b.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory() = a.pointerRegionMemory();
    r.pointerRegionMemory().joinWith(b.pointerRegionMemory());
  }
  if (a.pointers_.sameBacking(b.pointers_)) {
    r.pointers_ = a.pointers_;
  } else {
    const auto &ap = a.pointersRead();
    const auto &bp = b.pointersRead();
    if (!ap.empty() && !bp.empty()) {
      const auto &smallP = (ap.size() <= bp.size()) ? ap : bp;
      const auto &largeP = (ap.size() <= bp.size()) ? bp : ap;
      auto &rp = r.pointers();
      rp.reserve(smallP.size());
      for (const auto &kv : smallP) {
        auto it = largeP.find(kv.first);
        if (it == largeP.end())
          continue;
        PointerAbstractValue joined = kv.second.join(it->second);
        if (!joined.isTop())
          rp.try_emplace(kv.first, std::move(joined));
      }
      if (rp.empty())
        r.pointers_.clear();
    }
  }
  if (!r.pointerGaugeOffsetsRead().empty())
    tightenPointerOffsetsFromGauges(r);
  if (a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    r.zeroInitRegions_ = a.zeroInitRegions_;
  } else if (!a.zeroInitRegionsRead().empty() &&
             !b.zeroInitRegionsRead().empty()) {
    const auto &az = a.zeroInitRegionsRead();
    const auto &bz = b.zeroInitRegionsRead();
    const auto &smallZ = (az.size() <= bz.size()) ? az : bz;
    const auto &largeZ = (az.size() <= bz.size()) ? bz : az;
    std::set<uint32_t> *rz = nullptr;
    for (uint32_t z : smallZ) {
      if (largeZ.count(z) != 0) {
        if (!rz)
          rz = &r.zeroInitRegions();
        rz->insert(z);
      }
    }
  }
  return r;
}

GaugeState GaugeDomain::widen(const State &previous, const State &next) const {
  return widenWithThresholds(previous, next, {});
}

GaugeState
GaugeDomain::widenWithThresholds(const State &previous, const State &next,
                                 const std::vector<int64_t> &thresholds) const {
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  auto alignment =
      inferCounterAlignment(previous, next, /*requireFunctional=*/false);
  const State alignedNextStorage =
      alignment.mapping.empty() ? State()
                                : remapStateCounters(next, alignment.mapping);
  const State &nextAligned = alignment.mapping.empty() ? next : alignedNextStorage;

  State r(false);

  // IKOS SectionDomain interpolation widening: when `sections_` proves a
  // counter `cid` equals a constant `u` in `previous` and `v != u` (either
  // another constant or Top) in `nextAligned`, use exact `(u, v)` section
  // linear interpolation immediately on the first widening step.
  struct SectionStep {
    uintptr_t cid;
    int64_t u;
    std::optional<int64_t> v;
  };
  std::vector<SectionStep> sectionSteps;
  GaugeSectionState joinedSections;
  for (const auto &skv : previous.sections()) {
    if (!skv.second.has_value())
      continue;
    const uintptr_t cid = skv.first;
    const int64_t u = *skv.second;
    const std::optional<int64_t> v = nextAligned.getSection(cid);
    if (v.has_value() && *v == u) {
      joinedSections[cid] = u;
    } else {
      sectionSteps.push_back(SectionStep{cid, u, v});
    }
  }

  auto widenPointerAndMeta = [&]() {
    r.pointerRegionMemory() = previous.pointerRegionMemory();
    r.pointerRegionMemory().widenWithFn(
        next.pointerRegionMemory(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return thresholds.empty() ? a.widen(b)
                                    : a.widenWithThresholds(b, thresholds);
        });
    for (const auto &kv : next.pointers()) {
      auto op = previous.getPointer(kv.first);
      if (!op)
        continue;
      r.setPointer(kv.first, thresholds.empty() ? op->widen(kv.second)
                                                : op->widenWithThresholds(
                                                      kv.second, thresholds));
    }
    tightenPointerOffsetsFromGauges(r);
    for (uint32_t z : previous.zeroInitRegions()) {
      if (next.zeroInitRegions().count(z) != 0)
        r.zeroInitRegions().insert(z);
    }
  };

  if (!sectionSteps.empty()) {
    std::set<uintptr_t> liveCounters;
    auto collectLive = [&](const GaugeValue &gv) {
      for (const auto &c : gv.lb.coeffs)
        liveCounters.insert(c.first);
      for (const auto &c : gv.ub.coeffs)
        liveCounters.insert(c.first);
    };
    auto applySectionInterpol = [&](const GaugeValue &gp,
                                    const GaugeValue &gn) -> GaugeValue {
      GaugeValue acc = gp;
      for (const auto &step : sectionSteps)
        acc = acc.widenInterpol(gn, step.cid, step.u, step.v);
      return acc;
    };

    for (const auto &kv : nextAligned.values()) {
      const GaugeValue gp = previous.get(kv.first);
      if (gp.isTop())
        continue;
      GaugeValue interp = applySectionInterpol(gp, kv.second);
      if (!interp.isTop()) {
        collectLive(interp);
        r.set(kv.first, std::move(interp));
      }
    }

    r.regionMemory() = previous.regionMemory();
    r.regionMemory().widenWithFn(
        nextAligned.regionMemory(),
        [&](const GaugeValue &prevVal, const GaugeValue &nextVal) -> GaugeValue {
          GaugeValue interp = applySectionInterpol(prevVal, nextVal);
          if (!interp.isTop())
            collectLive(interp);
          return interp;
        });

    auto getPtrOffOrInterval = [](const State &st,
                                  const llvm::Value *p) -> GaugeValue {
      if (auto sym = st.getPointerGaugeOffset(p))
        return *sym;
      if (auto ptr = st.getPointer(p);
          ptr && !ptr->isDefinitelyNull() && !ptr->offset.isTop())
        return GaugeValue::fromInterval(ptr->offset);
      return GaugeValue::top();
    };
    std::set<const llvm::Value *> ptrOffKeys;
    for (const auto &kv : previous.pointerGaugeOffsets())
      ptrOffKeys.insert(kv.first);
    for (const auto &kv : nextAligned.pointerGaugeOffsets())
      ptrOffKeys.insert(kv.first);
    for (const llvm::Value *p : ptrOffKeys) {
      const GaugeValue gp = getPtrOffOrInterval(previous, p);
      const GaugeValue gn = getPtrOffOrInterval(nextAligned, p);
      if (gp.isTop() || gn.isTop())
        continue;
      GaugeValue interp = applySectionInterpol(gp, gn);
      if (!interp.isTop()) {
        collectLive(interp);
        r.setPointerGaugeOffset(p, std::move(interp));
      }
    }

    for (const auto &step : sectionSteps)
      liveCounters.insert(step.cid);
    for (const auto &counter : previous.counterBounds())
      liveCounters.insert(counter.first);
    for (const auto &skv : joinedSections) {
      if (skv.second.has_value()) {
        r.setSection(skv.first, *skv.second);
        liveCounters.insert(skv.first);
      }
    }
    for (uintptr_t cid : liveCounters) {
      r.setCounterBound(
          cid, previous.getCounterBound(cid).widenWithThresholds(
                   nextAligned.getCounterBound(cid), thresholds));
    }
    widenPointerAndMeta();
    return r;
  }

  // Assign one fresh shared counter ID for variables/memory whose constant
  // bounds stepped uniformly between `previous` and `next` (interpolation
  // widening), including inner loops preserving outer counter terms.
  const llvm::Value *anchor = nullptr;
  for (const auto &kv : nextAligned.values()) {
    auto before = previous.get(kv.first);
    const auto &after = kv.second;
    if (before.lb.finite && before.ub.finite && after.lb.finite &&
        after.ub.finite &&
        (before.lb.constant != after.lb.constant ||
         before.ub.constant != after.ub.constant)) {
      const bool phi = llvm::isa<llvm::PHINode>(kv.first);
      const bool oldPhi = llvm::isa_and_nonnull<llvm::PHINode>(anchor);
      if (!anchor || (phi && !oldPhi) ||
          (phi == oldPhi && std::less<const llvm::Value *>{}(kv.first, anchor)))
        anchor = kv.first;
    }
  }
  if (!anchor) {
    for (const auto &kv : nextAligned.pointerGaugeOffsets()) {
      auto before = previous.getPointerGaugeOffset(kv.first)
                        .value_or(GaugeValue::top());
      const auto &after = kv.second;
      if (before.lb.finite && before.ub.finite && after.lb.finite &&
          after.ub.finite &&
          (before.lb.constant != after.lb.constant ||
           before.ub.constant != after.ub.constant)) {
        const bool phi = llvm::isa<llvm::PHINode>(kv.first);
        const bool oldPhi = llvm::isa_and_nonnull<llvm::PHINode>(anchor);
        if (!anchor || (phi && !oldPhi) ||
            (phi == oldPhi &&
             std::less<const llvm::Value *>{}(kv.first, anchor)))
          anchor = kv.first;
      }
    }
  }
  uintptr_t loopCid = stableCounterId(anchor);
  // Do not identify a new loop section with a still-live counter, including
  // implicit counters whose bounds are absent from counterBounds().
  std::set<uintptr_t> occupiedCounters;
  auto collectValueCounters = [&](const GaugeValue &value) {
    for (const auto &term : value.lb.coeffs)
      occupiedCounters.insert(term.first);
    for (const auto &term : value.ub.coeffs)
      occupiedCounters.insert(term.first);
  };
  auto collectStateCounters = [&](const State &state) {
    for (const auto &counter : state.counterBounds())
      occupiedCounters.insert(counter.first);
    for (const auto &sec : state.sections())
      if (sec.second.has_value())
        occupiedCounters.insert(sec.first);
    for (const auto &entry : state.values())
      collectValueCounters(entry.second);
    for (const auto &entry : state.pointerGaugeOffsets())
      collectValueCounters(entry.second);
    for (const auto &entry : state.regionMemory().entries())
      collectValueCounters(entry.second);
    for (const auto &entry : state.regionMemory().smashedEntries())
      collectValueCounters(entry.second.val);
  };
  collectStateCounters(previous);
  collectStateCounters(nextAligned);
  while (occupiedCounters.count(loopCid))
    ++loopCid;
  bool usedLoopCid = false;

  auto tryInterpolate = [&](const GaugeValue &gp,
                            const GaugeValue &gn) -> std::optional<GaugeValue> {
    if (!(gp.lb.finite && gn.lb.finite && gp.ub.finite && gn.ub.finite &&
          (gp.lb.constant != gn.lb.constant ||
           gp.ub.constant != gn.ub.constant)))
      return std::nullopt;
    const __int128 dLo = static_cast<__int128>(gn.lb.constant) -
                         static_cast<__int128>(gp.lb.constant);
    const __int128 dHi = static_cast<__int128>(gn.ub.constant) -
                         static_cast<__int128>(gp.ub.constant);
    if (dLo < std::numeric_limits<int64_t>::min() ||
        dLo > std::numeric_limits<int64_t>::max() ||
        dHi < std::numeric_limits<int64_t>::min() ||
        dHi > std::numeric_limits<int64_t>::max())
      return std::nullopt;

    const bool hasOuterCounters =
        !gp.lb.coeffs.empty() || !gp.ub.coeffs.empty() ||
        !gn.lb.coeffs.empty() || !gn.ub.coeffs.empty();
    std::set<uintptr_t> outerCounters;
    if (hasOuterCounters) {
      // For nested loops, only synthesize an inner counter when both bounds
      // step in the same non-zero direction (preserving asymmetric one-sided
      // affine widening termination) and keep counter nesting bounded.
      if (dLo == 0 || dHi == 0 || (dLo > 0) != (dHi > 0))
        return std::nullopt;
      for (const auto &kv : gp.lb.coeffs)
        outerCounters.insert(kv.first);
      for (const auto &kv : gp.ub.coeffs)
        outerCounters.insert(kv.first);
      for (const auto &kv : gn.lb.coeffs)
        outerCounters.insert(kv.first);
      for (const auto &kv : gn.ub.coeffs)
        outerCounters.insert(kv.first);
      if (outerCounters.size() >= 4)
        return std::nullopt;
    }

    // Follow IKOS Gauge::widening_interpol: enforce lb_cst <= ub_cst,
    // lb_outer <= ub_outer for every outer counter, and lb_slope <= ub_slope
    // so the synthesized gauge is never inverted for any counter >= 0.
    const int64_t lbCst = std::min(gp.lb.constant, gp.ub.constant);
    const int64_t ubCst = std::max(gp.lb.constant, gp.ub.constant);
    const int64_t lbSlope =
        static_cast<int64_t>(std::min(dLo, dHi));
    const int64_t ubSlope =
        static_cast<int64_t>(std::max(dLo, dHi));

    GaugeValue interp;
    interp.lb = GaugeBound::point(lbCst, true);
    interp.ub = GaugeBound::point(ubCst, false);
    for (uintptr_t oc : outerCounters) {
      auto coeffOrZero = [&](const GaugeBound &b) -> int64_t {
        auto it = b.coeffs.find(oc);
        return it == b.coeffs.end() ? 0 : it->second;
      };
      int64_t lbO = std::min(coeffOrZero(gp.lb), coeffOrZero(gn.lb));
      int64_t ubO = std::max(coeffOrZero(gp.ub), coeffOrZero(gn.ub));
      if (lbO > ubO)
        std::swap(lbO, ubO);
      if (lbO != 0)
        interp.lb.coeffs[oc] = lbO;
      if (ubO != 0)
        interp.ub.coeffs[oc] = ubO;
    }
    if (lbSlope != 0)
      interp.lb.coeffs[loopCid] = lbSlope;
    if (ubSlope != 0)
      interp.ub.coeffs[loopCid] = ubSlope;
    usedLoopCid = true;
    return interp;
  };

  std::set<uintptr_t> widenedCounters;
  auto widenCounterIfUsed = [&](const GaugeValue &gv) {
    for (const auto &c : gv.lb.coeffs)
      widenedCounters.insert(c.first);
    for (const auto &c : gv.ub.coeffs)
      widenedCounters.insert(c.first);
  };

  for (const auto &kv : nextAligned.values()) {
    const llvm::Value *v = kv.first;
    GaugeValue gp = previous.get(v);
    if (gp.isTop())
      continue;
    const GaugeValue &gn = kv.second;

    if (auto interp = tryInterpolate(gp, gn)) {
      widenCounterIfUsed(*interp);
      r.set(v, *interp);
      continue;
    }

    if (gp == gn) {
      widenCounterIfUsed(gp);
      r.set(v, gp);
      continue;
    }

    // Try convergent symbolic affine widening when counters are present.
    if (!gp.lb.coeffs.empty() || !gp.ub.coeffs.empty()) {
      GaugeValue symW = gp.widen(gn, thresholds);
      if (!symW.isTop() &&
          (!symW.lb.coeffs.empty() || !symW.ub.coeffs.empty())) {
        widenCounterIfUsed(symW);
        r.set(v, symW);
        continue;
      }
    }

    // Fallback to interval threshold widening if counters did not match
    // cleanly.
    Interval ip = gp.toInterval(previous.counterBounds());
    Interval in = gn.toInterval(nextAligned.counterBounds());
    Interval iw = thresholds.empty() ? ip.widen(in)
                                     : ip.widenWithThresholds(in, thresholds);
    r.set(v, GaugeValue::fromInterval(iw));
  }

  // Symbolic memory widening: interpolate uniform constant steps into the same
  // loop counter, or preserve stable affine bounds/coefficients via convergent
  // symbolic widening instead of dropping straight to Top.
  r.regionMemory() = previous.regionMemory();
  r.regionMemory().widenWithFn(
      nextAligned.regionMemory(),
      [&](const GaugeValue &prevVal, const GaugeValue &nextVal) -> GaugeValue {
        if (auto interp = tryInterpolate(prevVal, nextVal)) {
          widenCounterIfUsed(*interp);
          return *interp;
        }
        GaugeValue symW = prevVal.widen(nextVal, thresholds);
        if (!symW.isTop()) {
          widenCounterIfUsed(symW);
          return symW;
        }
        // If symbolic widening hit Top on both sides, fall back to interval
        // widening with thresholds when concrete bounds still stabilize.
        Interval ip = prevVal.toInterval(previous.counterBounds());
        Interval in = nextVal.toInterval(nextAligned.counterBounds());
        Interval iw = thresholds.empty()
                          ? ip.widen(in)
                          : ip.widenWithThresholds(in, thresholds);
        return GaugeValue::fromInterval(iw);
      });

  // Symbolic pointer gauge offset widening: interpolate uniform pointer stride
  // steps into the same loop counter, or preserve stable affine pointer forms.
  {
    auto getPtrOffOrInterval = [](const State &st,
                                  const llvm::Value *p) -> GaugeValue {
      if (auto sym = st.getPointerGaugeOffset(p))
        return *sym;
      if (auto ptr = st.getPointer(p);
          ptr && !ptr->isDefinitelyNull() && !ptr->offset.isTop())
        return GaugeValue::fromInterval(ptr->offset);
      return GaugeValue::top();
    };
    std::set<const llvm::Value *> ptrOffKeys;
    for (const auto &kv : previous.pointerGaugeOffsets())
      ptrOffKeys.insert(kv.first);
    for (const auto &kv : nextAligned.pointerGaugeOffsets())
      ptrOffKeys.insert(kv.first);
    for (const llvm::Value *p : ptrOffKeys) {
      const GaugeValue gp = getPtrOffOrInterval(previous, p);
      const GaugeValue gn = getPtrOffOrInterval(nextAligned, p);
      if (gp.isTop() || gn.isTop())
        continue;
      if (auto interp = tryInterpolate(gp, gn)) {
        widenCounterIfUsed(*interp);
        r.setPointerGaugeOffset(p, *interp);
        continue;
      }
      if (gp == gn) {
        widenCounterIfUsed(gp);
        r.setPointerGaugeOffset(p, gp);
        continue;
      }
      if (!gp.lb.coeffs.empty() || !gp.ub.coeffs.empty()) {
        GaugeValue symW = gp.widen(gn, thresholds);
        if (!symW.isTop() &&
            (!symW.lb.coeffs.empty() || !symW.ub.coeffs.empty())) {
          widenCounterIfUsed(symW);
          r.setPointerGaugeOffset(p, symW);
          continue;
        }
      }
      Interval ip = gp.toInterval(previous.counterBounds());
      Interval in = gn.toInterval(nextAligned.counterBounds());
      Interval iw = thresholds.empty() ? ip.widen(in)
                                       : ip.widenWithThresholds(in, thresholds);
      r.setPointerGaugeOffset(p, GaugeValue::fromInterval(iw));
    }
  }

  if (usedLoopCid) {
    r.setCounterBound(loopCid, Interval{int64_t{0}, std::nullopt, false});
  }
  for (uintptr_t cid : widenedCounters) {
    if (cid == loopCid && usedLoopCid)
      continue;
    r.setCounterBound(
        cid, previous.getCounterBound(cid).widenWithThresholds(
                 nextAligned.getCounterBound(cid), thresholds));
  }
  for (const auto &counter : previous.counterBounds())
    if (!r.counterBounds().count(counter.first))
      r.setCounterBound(
          counter.first,
          counter.second.widenWithThresholds(
              nextAligned.getCounterBound(counter.first), thresholds));
  for (const auto &skv : joinedSections) {
    if (skv.second.has_value())
      r.setSection(skv.first, *skv.second);
  }
  widenPointerAndMeta();
  return r;
}

GaugeState GaugeDomain::meet(const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  if (&a == &b || a == b)
    return a;

  auto isEmptyTop = [](const State &st) {
    return st.values().empty() && st.counterBoundsRead().empty() &&
           st.sectionsRead().empty() && st.regionMemoryRead().empty() &&
           st.pointerGaugeOffsetsRead().empty() && st.pointersRead().empty() &&
           st.pointerRegionMemoryRead().empty() &&
           st.zeroInitRegionsRead().empty();
  };
  if (isEmptyTop(a))
    return b;
  if (isEmptyTop(b))
    return a;

  auto alignment =
      inferCounterAlignment(a, b, /*requireFunctional=*/true);
  if (alignment.contradiction)
    return bottom();

  auto collectCounters = [](const State &st, std::set<uintptr_t> &out) {
    for (const auto &c : st.counterBounds())
      out.insert(c.first);
    for (const auto &s : st.sections())
      if (s.second.has_value())
        out.insert(s.first);
    auto scan = [&](const GaugeValue &gv) {
      for (const auto &t : gv.lb.coeffs)
        out.insert(t.first);
      for (const auto &t : gv.ub.coeffs)
        out.insert(t.first);
    };
    for (const auto &kv : st.values())
      scan(kv.second);
    for (const auto &kv : st.pointerGaugeOffsets())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().entries())
      scan(kv.second);
    for (const auto &kv : st.regionMemory().smashedEntries())
      scan(kv.second.val);
  };

  std::set<uintptr_t> aCounters, bCounters;
  collectCounters(a, aCounters);
  collectCounters(b, bCounters);

  GaugeCounterMap fullMap = alignment.mapping;
  std::set<uintptr_t> occupied = aCounters;
  for (const auto &kv : fullMap)
    occupied.insert(kv.second.target);
  uintptr_t nextFresh = 1;
  for (uintptr_t bCid : bCounters) {
    if (fullMap.count(bCid))
      continue;
    if (aCounters.count(bCid)) {
      while (occupied.count(nextFresh) || bCounters.count(nextFresh))
        ++nextFresh;
      fullMap[bCid] = GaugeCounterMapEntry{nextFresh, 0};
      occupied.insert(nextFresh);
    }
  }

  const State bMappedStorage =
      fullMap.empty() ? State() : remapStateCounters(b, fullMap);
  const State &bUse = fullMap.empty() ? b : bMappedStorage;
  if (bUse.isBottom())
    return bottom();

  State r = a;
  for (const auto &ckv : bUse.counterBounds()) {
    r.setCounterBound(ckv.first,
                      r.getCounterBound(ckv.first).intersect(ckv.second));
    if (r.isBottom())
      return bottom();
  }
  for (const auto &skv : bUse.sections()) {
    if (!skv.second.has_value())
      continue;
    const uintptr_t cid = skv.first;
    const int64_t secVal = *skv.second;
    if (auto secPrev = r.getSection(cid); secPrev && *secPrev != secVal)
      return bottom();
    r.setCounterBound(
        cid, r.getCounterBound(cid).intersect(Interval::point(secVal)));
    if (r.isBottom())
      return bottom();
    r.setSection(cid, secVal);
  }
  for (const auto &skv : a.sections()) {
    if (!skv.second.has_value())
      continue;
    r.setCounterBound(
        skv.first, r.getCounterBound(skv.first).intersect(
                       Interval::point(*skv.second)));
    if (r.isBottom())
      return bottom();
  }

  for (const auto &entry : bUse.pointers()) {
    auto pointer = r.getPointer(entry.first)
                       .value_or(PointerAbstractValue::top())
                       .narrow(entry.second);
    if (pointer.isBottom())
      return bottom();
    r.setPointer(entry.first, pointer);
  }
  r.pointerRegionMemory().meetWithFn(
      bUse.pointerRegionMemory(),
      [&](const PointerAbstractValue &pa, const PointerAbstractValue &pb) {
        auto pointer = pa.narrow(pb);
        if (pointer.isBottom())
          r.setBottom(true);
        return pointer;
      });
  r.zeroInitRegions().insert(bUse.zeroInitRegions().begin(),
                             bUse.zeroInitRegions().end());
  if (r.isBottom())
    return bottom();

  auto meetGaugePair = [&](State &st, const GaugeValue &ga,
                           const GaugeValue &gb) -> GaugeValue {
    if (st.isBottom())
      return GaugeValue::bottom();
    if (ga.isBottom() || gb.isBottom()) {
      st.setBottom(true);
      return GaugeValue::bottom();
    }
    if (ga.isTop())
      return gb;
    if (gb.isTop())
      return ga;

    if (ga.lb.finite && gb.ub.finite)
      applyCounterExprLeqZero(st, diffBoundExpr(ga.lb, gb.ub));
    if (!st.isBottom() && gb.lb.finite && ga.ub.finite)
      applyCounterExprLeqZero(st, diffBoundExpr(gb.lb, ga.ub));
    if (st.isBottom())
      return GaugeValue::bottom();

    const Interval ivA = ga.toInterval(st.counterBounds());
    const Interval ivB = gb.toInterval(st.counterBounds());
    const Interval inter = ivA.intersect(ivB);
    if (inter.isBottom()) {
      st.setBottom(true);
      return GaugeValue::bottom();
    }

    auto pickLower = [&](const GaugeBound &la,
                         const GaugeBound &lb) -> GaugeBound {
      if (!la.finite)
        return lb;
      if (!lb.finite)
        return la;
      if (la.coeffs == lb.coeffs)
        return la.constant >= lb.constant ? la : lb;
      if (la.coeffs.empty())
        return lb;
      if (lb.coeffs.empty())
        return la;
      GaugeValue gva, gvb;
      gva.lb = la;
      gva.ub = GaugeBound::posInf();
      gvb.lb = lb;
      gvb.ub = GaugeBound::posInf();
      const Interval ia = gva.toInterval(st.counterBounds());
      const Interval ib = gvb.toInterval(st.counterBounds());
      if (ia.lo != ib.lo) {
        if (!ia.lo)
          return lb;
        if (!ib.lo)
          return la;
        return *ia.lo > *ib.lo ? la : lb;
      }
      if (la.coeffs.size() != lb.coeffs.size())
        return la.coeffs.size() < lb.coeffs.size() ? la : lb;
      auto absCoeffSum = [](const GaugeBound &b) -> __int128 {
        __int128 s = 0;
        for (const auto &t : b.coeffs)
          s += t.second < 0 ? -static_cast<__int128>(t.second)
                            : static_cast<__int128>(t.second);
        return s;
      };
      const __int128 sa = absCoeffSum(la);
      const __int128 sb = absCoeffSum(lb);
      if (sa != sb)
        return sa < sb ? la : lb;
      return std::tie(la.constant, la.coeffs) <= std::tie(lb.constant, lb.coeffs)
                 ? la
                 : lb;
    };

    auto pickUpper = [&](const GaugeBound &ua,
                         const GaugeBound &ub) -> GaugeBound {
      if (!ua.finite)
        return ub;
      if (!ub.finite)
        return ua;
      if (ua.coeffs == ub.coeffs)
        return ua.constant <= ub.constant ? ua : ub;
      if (ua.coeffs.empty())
        return ub;
      if (ub.coeffs.empty())
        return ua;
      GaugeValue gva, gvb;
      gva.lb = GaugeBound::negInf();
      gva.ub = ua;
      gvb.lb = GaugeBound::negInf();
      gvb.ub = ub;
      const Interval ia = gva.toInterval(st.counterBounds());
      const Interval ib = gvb.toInterval(st.counterBounds());
      if (ia.hi != ib.hi) {
        if (!ia.hi)
          return ub;
        if (!ib.hi)
          return ua;
        return *ia.hi < *ib.hi ? ua : ub;
      }
      if (ua.coeffs.size() != ub.coeffs.size())
        return ua.coeffs.size() < ub.coeffs.size() ? ua : ub;
      auto absCoeffSum = [](const GaugeBound &b) -> __int128 {
        __int128 s = 0;
        for (const auto &t : b.coeffs)
          s += t.second < 0 ? -static_cast<__int128>(t.second)
                            : static_cast<__int128>(t.second);
        return s;
      };
      const __int128 sa = absCoeffSum(ua);
      const __int128 sb = absCoeffSum(ub);
      if (sa != sb)
        return sa < sb ? ua : ub;
      return std::tie(ua.constant, ua.coeffs) <= std::tie(ub.constant, ub.coeffs)
                 ? ua
                 : ub;
    };

    GaugeValue combined;
    combined.lb = pickLower(ga.lb, gb.lb);
    combined.ub = pickUpper(ga.ub, gb.ub);
    if (combined.lb.finite && combined.ub.finite) {
      if (combined.lb.coeffs == combined.ub.coeffs &&
          combined.lb.constant > combined.ub.constant) {
        st.setBottom(true);
        return GaugeValue::bottom();
      }
      if (!(combined.lb.coeffs == combined.ub.coeffs)) {
        // Ensure combined.lb <= combined.ub if picked from mismatched
        // non-comparable bounds.
        if (ga.lb.finite && ga.ub.finite &&
            combined.lb == ga.lb && !(combined.ub == ga.ub)) {
          // Enforce combined.lb <= combined.ub on counters, or fall back to
          // symmetric tighter operand if direct check cannot guarantee ordering.
          applyCounterExprLeqZero(st, diffBoundExpr(combined.lb, combined.ub));
          if (st.isBottom())
            return GaugeValue::bottom();
        }
      }
    }

    (void)refineValue(st, ga, inter);
    (void)refineValue(st, gb, inter);
    if (st.isBottom())
      return GaugeValue::bottom();
    GaugeValue refined = refineValue(st, std::move(combined), inter);
    if (st.isBottom() || refined.isBottom()) {
      st.setBottom(true);
      return GaugeValue::bottom();
    }
    const Interval afterIv = refined.toInterval(st.counterBounds());
    if (afterIv.isBottom()) {
      st.setBottom(true);
      return GaugeValue::bottom();
    }
    if (inter.lo && (!afterIv.lo || *afterIv.lo < *inter.lo))
      refined.lb = GaugeBound::point(*inter.lo, true);
    if (inter.hi && (!afterIv.hi || *afterIv.hi > *inter.hi))
      refined.ub = GaugeBound::point(*inter.hi, false);
    return refined;
  };

  for (const auto &entry : bUse.values()) {
    const GaugeValue ga = r.get(entry.first);
    GaugeValue met = meetGaugePair(r, ga, entry.second);
    if (r.isBottom())
      return bottom();
    r.set(entry.first, std::move(met));
  }
  for (const auto &entry : bUse.pointerGaugeOffsets()) {
    const GaugeValue ga =
        r.getPointerGaugeOffset(entry.first).value_or(GaugeValue::top());
    GaugeValue met = meetGaugePair(r, ga, entry.second);
    if (r.isBottom())
      return bottom();
    r.setPointerGaugeOffset(entry.first, std::move(met));
  }
  r.regionMemory().meetWithFn(
      bUse.regionMemory(), [&](const GaugeValue &ga, const GaugeValue &gb) {
        return meetGaugePair(r, ga, gb);
      });
  if (r.isBottom())
    return bottom();

  // Propagate coupled interval/counter constraints across scalar, offset, and
  // memory facts for a bounded number of rounds.
  std::vector<std::pair<const llvm::Value *, Interval>> bScalarIvs;
  for (const auto &entry : bUse.values())
    bScalarIvs.emplace_back(entry.first,
                            entry.second.toInterval(bUse.counterBounds()));
  std::vector<std::pair<const llvm::Value *, Interval>> aScalarIvs;
  for (const auto &entry : a.values())
    aScalarIvs.emplace_back(entry.first,
                            entry.second.toInterval(a.counterBounds()));

  for (unsigned cycle = 0; cycle < 4; ++cycle) {
    const State before = r;
    for (const auto &entry : bScalarIvs) {
      refineInterval(r, entry.first, entry.second);
      if (r.isBottom())
        return bottom();
    }
    for (const auto &entry : aScalarIvs) {
      refineInterval(r, entry.first, entry.second);
      if (r.isBottom())
        return bottom();
    }
    if (r == before)
      break;
  }

  tightenPointerOffsetsFromGauges(r);
  if (r.isBottom())
    return bottom();

  // Fold singleton counters whose operands already pinned them to points,
  // then prune unreferenced counters so dead auxiliaries do not accumulate.
  std::vector<uintptr_t> pointCountersToFold;
  for (const auto &ckv : r.counterBounds()) {
    const uintptr_t cid = ckv.first;
    if (!ckv.second.isPoint() || r.getSection(cid).has_value())
      continue;
    const bool aPinnedOrAbsent =
        a.counterBounds().count(cid) == 0 || a.getCounterBound(cid).isPoint();
    const bool bPinnedOrAbsent = bUse.counterBounds().count(cid) == 0 ||
                                 bUse.getCounterBound(cid).isPoint();
    if (aPinnedOrAbsent && bPinnedOrAbsent)
      pointCountersToFold.push_back(cid);
  }
  for (uintptr_t cid : pointCountersToFold) {
    r.counterForget(cid);
    if (r.isBottom())
      return bottom();
  }

  std::set<uintptr_t> liveAfterMeet;
  for (const auto &skv : r.sections())
    if (skv.second.has_value())
      liveAfterMeet.insert(skv.first);
  auto markUsed = [&](const GaugeValue &gv) {
    for (const auto &t : gv.lb.coeffs)
      liveAfterMeet.insert(t.first);
    for (const auto &t : gv.ub.coeffs)
      liveAfterMeet.insert(t.first);
  };
  for (const auto &kv : r.values())
    markUsed(kv.second);
  for (const auto &kv : r.pointerGaugeOffsets())
    markUsed(kv.second);
  for (const auto &kv : r.regionMemory().entries())
    markUsed(kv.second);
  for (const auto &kv : r.regionMemory().smashedEntries())
    markUsed(kv.second.val);

  std::vector<uintptr_t> deadCounters;
  for (const auto &ckv : r.counterBounds()) {
    if (!liveAfterMeet.count(ckv.first))
      deadCounters.push_back(ckv.first);
  }
  for (uintptr_t cid : deadCounters)
    r.counterForget(cid);

  return r.isBottom() ? bottom() : r;
}

GaugeState GaugeDomain::narrow(const State &previous, const State &next) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  State r = previous;
  // First infer functionally determined counter alignments (via shared exact
  // single-counter equalities such as x = a0 + k*c in previous and
  // x = b0 + k*d in next). Counters without a unique functional determination
  // remain independently quantified and are refined conservatively via
  // concrete interval projections below.
  auto alignment =
      inferCounterAlignment(previous, next, /*requireFunctional=*/true);
  if (alignment.contradiction)
    return bottom();
  if (!alignment.mapping.empty()) {
    for (const auto &entry : alignment.mapping) {
      const uintptr_t srcCid = entry.first;
      const uintptr_t dstCid = entry.second.target;
      const int64_t shift = entry.second.shift;
      Interval cbNext = next.getCounterBound(srcCid);
      if (shift != 0 && !cbNext.isBottom()) {
        Interval shifted;
        if (cbNext.lo) {
          __int128 nl =
              static_cast<__int128>(*cbNext.lo) - static_cast<__int128>(shift);
          if (nl > std::numeric_limits<int64_t>::max())
            return bottom();
          shifted.lo = nl < 0 ? int64_t{0} : static_cast<int64_t>(nl);
        }
        if (cbNext.hi) {
          __int128 nh =
              static_cast<__int128>(*cbNext.hi) - static_cast<__int128>(shift);
          if (nh < 0)
            return bottom();
          if (nh <= std::numeric_limits<int64_t>::max())
            shifted.hi = static_cast<int64_t>(nh);
        }
        cbNext = shifted;
      }
      r.setCounterBound(dstCid, r.getCounterBound(dstCid).intersect(cbNext));
      if (r.isBottom())
        return bottom();
      if (auto secNext = next.getSection(srcCid)) {
        const __int128 alignedSec =
            static_cast<__int128>(*secNext) - static_cast<__int128>(shift);
        if (alignedSec < 0 ||
            alignedSec > std::numeric_limits<int64_t>::max())
          return bottom();
        const int64_t secVal = static_cast<int64_t>(alignedSec);
        if (auto secPrev = r.getSection(dstCid); secPrev && *secPrev != secVal)
          return bottom();
        r.setCounterBound(
            dstCid, r.getCounterBound(dstCid).intersect(Interval::point(secVal)));
        if (r.isBottom())
          return bottom();
        r.setSection(dstCid, secVal);
      }
    }
    auto allCountersAligned = [&](const GaugeValue &gv) -> bool {
      for (const auto &t : gv.lb.coeffs)
        if (!alignment.mapping.count(t.first))
          return false;
      for (const auto &t : gv.ub.coeffs)
        if (!alignment.mapping.count(t.first))
          return false;
      return !gv.lb.coeffs.empty() || !gv.ub.coeffs.empty();
    };
    auto adoptAligned = [&](const GaugeValue &cur,
                            const GaugeValue &aligned) -> GaugeValue {
      if (cur.isTop())
        return aligned;
      if (cur.lb.coeffs.empty() && cur.ub.coeffs.empty())
        return refineValue(r, aligned, cur.toInterval(r.counterBounds()));
      GaugeValue merged = cur;
      if (!merged.lb.finite && aligned.lb.finite)
        merged.lb = aligned.lb;
      if (!merged.ub.finite && aligned.ub.finite)
        merged.ub = aligned.ub;
      return merged;
    };
    for (const auto &entry : next.values()) {
      if (!allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      r.set(entry.first, adoptAligned(r.get(entry.first), aligned));
      if (r.isBottom())
        return bottom();
    }
    for (const auto &entry : next.pointerGaugeOffsets()) {
      if (!allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue cur =
          r.getPointerGaugeOffset(entry.first).value_or(GaugeValue::top());
      r.setPointerGaugeOffset(entry.first, adoptAligned(cur, aligned));
      if (r.isBottom())
        return bottom();
    }
    for (const auto &entry : next.regionMemory().entries()) {
      if (!entry.first.isSingletonScalar() || !allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue cur = r.regionMemory().lookup(entry.first);
      const GaugeValue adopted = adoptAligned(cur, aligned);
      if (r.isBottom())
        return bottom();
      if (!(adopted == cur)) {
        r.regionMemory().refineCellWithFn(
            entry.first, adopted,
            [](const GaugeValue &, const GaugeValue &v) { return v; });
      }
    }
  } else if (previous.values().empty() && previous.regionMemory().empty() &&
             previous.pointerGaugeOffsets().empty() && next.values().empty() &&
             next.regionMemory().empty() &&
             next.pointerGaugeOffsets().empty()) {
    // Pure counter/section state narrowing without gauges to align.
    for (const auto &skv : next.sections()) {
      if (!skv.second.has_value())
        continue;
      const uintptr_t cid = skv.first;
      const int64_t secVal = *skv.second;
      if (auto secPrev = r.getSection(cid); secPrev && *secPrev != secVal)
        return bottom();
      r.setCounterBound(
          cid, r.getCounterBound(cid).intersect(Interval::point(secVal)));
      if (r.isBottom())
        return bottom();
      r.setSection(cid, secVal);
    }
  }
  std::vector<std::pair<const llvm::Value *, Interval>> projectedValues;
  for (const auto &entry : next.values())
    projectedValues.emplace_back(
        entry.first, entry.second.toInterval(next.counterBounds()));
  std::vector<std::pair<const llvm::Value *, Interval>> projectedPtrOffsets;
  for (const auto &entry : next.pointerGaugeOffsets())
    projectedPtrOffsets.emplace_back(
        entry.first, entry.second.toInterval(next.counterBounds()));
  auto projectedMemory = next.regionMemory();
  projectedMemory.transformValues([&](GaugeValue &value) {
    value = GaugeValue::fromInterval(value.toInterval(next.counterBounds()));
  });

  for (const auto &entry : next.pointers()) {
    auto pointer = r.getPointer(entry.first)
                       .value_or(PointerAbstractValue::top())
                       .narrow(entry.second);
    if (pointer.isBottom())
      return bottom();
    r.setPointer(entry.first, pointer);
  }
  r.pointerRegionMemory().meetWithFn(
      next.pointerRegionMemory(),
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        auto pointer = a.narrow(b);
        if (pointer.isBottom())
          r.setBottom(true);
        return pointer;
      });
  r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                             next.zeroInitRegions().end());
  if (r.isBottom())
    return bottom();

  // A memory constraint may narrow a counter used by an earlier scalar (and
  // conversely). Stop after a bounded number of sound refinement rounds;
  // convergence of this local propagation is not required for soundness.
  for (unsigned cycle = 0; cycle < 8; ++cycle) {
    const State before = r;
    for (const auto &entry : projectedValues) {
      refineInterval(r, entry.first, entry.second);
      if (r.isBottom())
        return bottom();
    }
    for (const auto &entry : projectedPtrOffsets) {
      const GaugeValue cur =
          r.getPointerGaugeOffset(entry.first).value_or(GaugeValue::top());
      GaugeValue refined = refineValue(r, cur, entry.second);
      if (r.isBottom())
        return bottom();
      r.setPointerGaugeOffset(entry.first, std::move(refined));
    }
    r.regionMemory().meetWithFn(
        projectedMemory, [&](const GaugeValue &a, const GaugeValue &b) {
          auto interval = a.toInterval(r.counterBounds())
                              .intersect(b.toInterval(r.counterBounds()));
          auto value = refineValue(r, a.isTop() ? b : a, interval);
          // During map normalization, b may be a surviving previous affine
          // summary rather than a projected next value.
          (void)refineValue(r, b, interval);
          return value;
        });
    if (r.isBottom())
      return bottom();
    if (r == before)
      break;
  }
  tightenPointerOffsetsFromGauges(r);
  return r.isBottom() ? bottom() : r;
}

GaugeState GaugeDomain::narrowDescending(const State &prev,
                                         const State &next) const {
  if (prev.isBottom() || next.isBottom())
    return bottom();
  State r = prev;

  auto alignment =
      inferCounterAlignment(prev, next, /*requireFunctional=*/true);
  if (alignment.contradiction)
    return bottom();

  if (!alignment.mapping.empty()) {
    for (const auto &entry : alignment.mapping) {
      const uintptr_t srcCid = entry.first;
      const uintptr_t dstCid = entry.second.target;
      const int64_t shift = entry.second.shift;
      Interval cbNext = next.getCounterBound(srcCid);
      if (shift != 0 && !cbNext.isBottom()) {
        Interval shifted;
        if (cbNext.lo) {
          __int128 nl =
              static_cast<__int128>(*cbNext.lo) - static_cast<__int128>(shift);
          if (nl > std::numeric_limits<int64_t>::max())
            return bottom();
          shifted.lo = nl < 0 ? int64_t{0} : static_cast<int64_t>(nl);
        }
        if (cbNext.hi) {
          __int128 nh =
              static_cast<__int128>(*cbNext.hi) - static_cast<__int128>(shift);
          if (nh < 0)
            return bottom();
          if (nh <= std::numeric_limits<int64_t>::max())
            shifted.hi = static_cast<int64_t>(nh);
        }
        cbNext = shifted;
      }
      r.setCounterBound(dstCid,
                        r.getCounterBound(dstCid).narrowDescending(cbNext));
      if (r.isBottom())
        return bottom();
      // Only tighten Top section -> constant (terminates in <= 1 step).
      if (!r.getSection(dstCid).has_value()) {
        if (auto secNext = next.getSection(srcCid)) {
          const __int128 alignedSec =
              static_cast<__int128>(*secNext) - static_cast<__int128>(shift);
          if (alignedSec >= 0 &&
              alignedSec <= std::numeric_limits<int64_t>::max()) {
            const int64_t secVal = static_cast<int64_t>(alignedSec);
            if (!r.getCounterBound(dstCid)
                     .intersect(Interval::point(secVal))
                     .isBottom())
              r.setSection(dstCid, secVal);
          }
        }
      }
    }
    auto allCountersAligned = [&](const GaugeValue &gv) -> bool {
      for (const auto &t : gv.lb.coeffs)
        if (!alignment.mapping.count(t.first))
          return false;
      for (const auto &t : gv.ub.coeffs)
        if (!alignment.mapping.count(t.first))
          return false;
      return !gv.lb.coeffs.empty() || !gv.ub.coeffs.empty();
    };
    for (const auto &entry : next.values()) {
      if (!allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue narrowed = r.get(entry.first).narrowDescending(aligned);
      if (narrowed.isBottom())
        return bottom();
      r.set(entry.first, narrowed);
    }
    for (const auto &entry : next.pointerGaugeOffsets()) {
      if (!allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue cur =
          r.getPointerGaugeOffset(entry.first).value_or(GaugeValue::top());
      const GaugeValue narrowed = cur.narrowDescending(aligned);
      if (narrowed.isBottom())
        return bottom();
      r.setPointerGaugeOffset(entry.first, narrowed);
    }
    for (const auto &entry : next.regionMemory().entries()) {
      if (!entry.first.isSingletonScalar() || !allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue cur = r.regionMemory().lookup(entry.first);
      const GaugeValue narrowed = cur.narrowDescending(aligned);
      if (narrowed.isBottom())
        return bottom();
      if (!(narrowed == cur)) {
        r.regionMemory().refineCellWithFn(
            entry.first, narrowed,
            [](const GaugeValue &, const GaugeValue &v) { return v; });
      }
    }
  } else if (prev.values().empty() && prev.regionMemory().empty() &&
             prev.pointerGaugeOffsets().empty()) {
    // Pure counter state: tighten infinite counter bounds and Top sections.
    for (const auto &ckv : next.counterBounds()) {
      r.setCounterBound(
          ckv.first, r.getCounterBound(ckv.first).narrowDescending(ckv.second));
      if (r.isBottom())
        return bottom();
    }
    for (const auto &skv : next.sections()) {
      if (!skv.second.has_value() || r.getSection(skv.first).has_value())
        continue;
      if (!r.getCounterBound(skv.first)
               .intersect(Interval::point(*skv.second))
               .isBottom())
        r.setSection(skv.first, *skv.second);
    }
  }

  // Classical terminating descending narrowing on scalars, pointer offsets,
  // and region memory: replace only infinite lower/upper gauge bounds.
  for (const auto &entry : next.values()) {
    const GaugeValue cur = r.get(entry.first);
    if (cur.lb.finite && cur.ub.finite)
      continue;
    const Interval nextIv = entry.second.toInterval(next.counterBounds());
    const GaugeValue narrowed =
        cur.narrowDescending(GaugeValue::fromInterval(nextIv));
    if (narrowed.isBottom())
      return bottom();
    r.set(entry.first, narrowed);
  }
  for (const auto &entry : next.pointerGaugeOffsets()) {
    const GaugeValue cur =
        r.getPointerGaugeOffset(entry.first).value_or(GaugeValue::top());
    if (cur.lb.finite && cur.ub.finite)
      continue;
    const Interval nextIv = entry.second.toInterval(next.counterBounds());
    const GaugeValue narrowed =
        cur.narrowDescending(GaugeValue::fromInterval(nextIv));
    if (narrowed.isBottom())
      return bottom();
    r.setPointerGaugeOffset(entry.first, narrowed);
  }
  auto projectedMemory = next.regionMemory();
  projectedMemory.transformValues([&](GaugeValue &value) {
    value = GaugeValue::fromInterval(value.toInterval(next.counterBounds()));
  });
  r.regionMemory().meetWithFn(
      projectedMemory, [&](const GaugeValue &a, const GaugeValue &b) {
        if (a.lb.finite && a.ub.finite)
          return a;
        GaugeValue narrowed = a.narrowDescending(b);
        if (narrowed.isBottom())
          r.setBottom(true);
        return narrowed;
      });
  if (r.isBottom())
    return bottom();

  auto narrowPtrDescending = [](const PointerAbstractValue &a,
                                const PointerAbstractValue &b)
      -> PointerAbstractValue {
    if (a.isBottom() || b.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue out = a;
    if (out.kind == PointerAbstractValue::BaseKind::Unknown &&
        b.kind == PointerAbstractValue::BaseKind::KnownSet) {
      out.kind = PointerAbstractValue::BaseKind::KnownSet;
      out.regionIds = b.regionIds;
    }
    out.mayBeNull = out.mayBeNull && b.mayBeNull;
    if (out.kind == PointerAbstractValue::BaseKind::KnownSet &&
        out.regionIds.empty())
      return out.mayBeNull ? PointerAbstractValue::nullPtr()
                           : PointerAbstractValue::bottom();
    out.offset = out.offset.narrowDescending(b.offset);
    out.allocBytes = out.allocBytes.narrowDescending(b.allocBytes);
    if (out.offset.isBottom() || out.allocBytes.isBottom())
      return out.mayBeNull ? PointerAbstractValue::nullPtr()
                           : PointerAbstractValue::bottom();
    return out;
  };
  for (const auto &entry : next.pointers()) {
    auto pointer = narrowPtrDescending(
        r.getPointer(entry.first).value_or(PointerAbstractValue::top()),
        entry.second);
    if (pointer.isBottom())
      return bottom();
    r.setPointer(entry.first, pointer);
  }
  r.pointerRegionMemory().meetWithFn(
      next.pointerRegionMemory(),
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        auto pointer = narrowPtrDescending(a, b);
        if (pointer.isBottom())
          r.setBottom(true);
        return pointer;
      });
  r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                             next.zeroInitRegions().end());
  if (r.isBottom())
    return bottom();
  tightenPointerOffsetsFromGauges(r);
  return r.isBottom() ? bottom() : r;
}

GaugeState GaugeDomain::narrowWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  State r = previous;

  auto alignment =
      inferCounterAlignment(previous, next, /*requireFunctional=*/true);
  if (alignment.contradiction)
    return bottom();
  if (!alignment.mapping.empty()) {
    for (const auto &entry : alignment.mapping) {
      const uintptr_t srcCid = entry.first;
      const uintptr_t dstCid = entry.second.target;
      const int64_t shift = entry.second.shift;
      Interval cbNext = next.getCounterBound(srcCid);
      if (shift != 0 && !cbNext.isBottom()) {
        Interval shifted;
        if (cbNext.lo) {
          __int128 nl =
              static_cast<__int128>(*cbNext.lo) - static_cast<__int128>(shift);
          if (nl > std::numeric_limits<int64_t>::max())
            return bottom();
          shifted.lo = nl < 0 ? int64_t{0} : static_cast<int64_t>(nl);
        }
        if (cbNext.hi) {
          __int128 nh =
              static_cast<__int128>(*cbNext.hi) - static_cast<__int128>(shift);
          if (nh < 0)
            return bottom();
          if (nh <= std::numeric_limits<int64_t>::max())
            shifted.hi = static_cast<int64_t>(nh);
        }
        cbNext = shifted;
      }
      r.setCounterBound(
          dstCid,
          r.getCounterBound(dstCid).narrowWithThresholds(cbNext, thresholds));
      if (r.isBottom())
        return bottom();
      if (!r.getSection(dstCid).has_value()) {
        if (auto secNext = next.getSection(srcCid)) {
          const __int128 alignedSec =
              static_cast<__int128>(*secNext) - static_cast<__int128>(shift);
          if (alignedSec >= 0 &&
              alignedSec <= std::numeric_limits<int64_t>::max()) {
            const int64_t secVal = static_cast<int64_t>(alignedSec);
            if (!r.getCounterBound(dstCid)
                     .intersect(Interval::point(secVal))
                     .isBottom())
              r.setSection(dstCid, secVal);
          }
        }
      }
    }
    auto allCountersAligned = [&](const GaugeValue &gv) -> bool {
      for (const auto &t : gv.lb.coeffs)
        if (!alignment.mapping.count(t.first))
          return false;
      for (const auto &t : gv.ub.coeffs)
        if (!alignment.mapping.count(t.first))
          return false;
      return !gv.lb.coeffs.empty() || !gv.ub.coeffs.empty();
    };
    for (const auto &entry : next.values()) {
      if (!allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue cur = r.get(entry.first);
      const GaugeValue narrowed = cur.narrowWithThresholds(aligned, thresholds);
      if (narrowed.isBottom())
        return bottom();
      r.set(entry.first, narrowed);
      if (r.isBottom())
        return bottom();
    }
    for (const auto &entry : next.pointerGaugeOffsets()) {
      if (!allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue cur =
          r.getPointerGaugeOffset(entry.first).value_or(GaugeValue::top());
      const GaugeValue narrowed = cur.narrowWithThresholds(aligned, thresholds);
      if (narrowed.isBottom())
        return bottom();
      r.setPointerGaugeOffset(entry.first, narrowed);
      if (r.isBottom())
        return bottom();
    }
    for (const auto &entry : next.regionMemory().entries()) {
      if (!entry.first.isSingletonScalar() || !allCountersAligned(entry.second))
        continue;
      const GaugeValue aligned = entry.second.remapCounters(alignment.mapping);
      const GaugeValue cur = r.regionMemory().lookup(entry.first);
      const GaugeValue narrowed = cur.narrowWithThresholds(aligned, thresholds);
      if (narrowed.isBottom())
        return bottom();
      if (!(narrowed == cur)) {
        r.regionMemory().refineCellWithFn(
            entry.first, narrowed,
            [](const GaugeValue &, const GaugeValue &v) { return v; });
      }
    }
  } else if (previous.values().empty() && previous.regionMemory().empty() &&
             previous.pointerGaugeOffsets().empty()) {
    for (const auto &skv : next.sections()) {
      if (!skv.second.has_value() || r.getSection(skv.first).has_value())
        continue;
      if (!r.getCounterBound(skv.first)
               .intersect(Interval::point(*skv.second))
               .isBottom())
        r.setSection(skv.first, *skv.second);
    }
  }

  for (const auto &entry : next.pointers()) {
    auto pointer = r.getPointer(entry.first)
                       .value_or(PointerAbstractValue::top())
                       .narrow(entry.second);
    if (pointer.isBottom())
      return bottom();
    r.setPointer(entry.first, pointer);
  }
  r.pointerRegionMemory().meetWithFn(
      next.pointerRegionMemory(),
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        auto pointer = a.narrow(b);
        if (pointer.isBottom())
          r.setBottom(true);
        return pointer;
      });
  r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                             next.zeroInitRegions().end());
  if (r.isBottom())
    return bottom();

  // Tighten infinite or threshold-matching scalar/memory/counter bounds using
  // projected intervals from `next`.
  for (const auto &entry : next.values()) {
    const Interval nextIv = entry.second.toInterval(next.counterBounds());
    const Interval curIv = queryGaugeInterval(r, entry.first);
    const Interval targetIv = curIv.narrowWithThresholds(nextIv, thresholds);
    if (targetIv.isBottom())
      return bottom();
    if (!(targetIv == curIv)) {
      refineInterval(r, entry.first, targetIv);
      if (r.isBottom())
        return bottom();
    }
  }
  for (const auto &entry : next.pointerGaugeOffsets()) {
    const Interval nextIv = entry.second.toInterval(next.counterBounds());
    const GaugeValue cur =
        r.getPointerGaugeOffset(entry.first).value_or(GaugeValue::top());
    const Interval curIv = cur.toInterval(r.counterBounds());
    const Interval targetIv = curIv.narrowWithThresholds(nextIv, thresholds);
    if (targetIv.isBottom())
      return bottom();
    if (!(targetIv == curIv)) {
      GaugeValue refined = refineValue(r, cur, targetIv);
      if (r.isBottom())
        return bottom();
      r.setPointerGaugeOffset(entry.first, std::move(refined));
    }
  }
  auto projectedMemory = next.regionMemory();
  projectedMemory.transformValues([&](GaugeValue &value) {
    value = GaugeValue::fromInterval(value.toInterval(next.counterBounds()));
  });
  r.regionMemory().meetWithFn(
      projectedMemory, [&](const GaugeValue &a, const GaugeValue &b) {
        const Interval curIv = a.toInterval(r.counterBounds());
        const Interval nextIv = b.toInterval(r.counterBounds());
        const Interval targetIv = curIv.narrowWithThresholds(nextIv, thresholds);
        if (targetIv.isBottom()) {
          r.setBottom(true);
          return GaugeValue::bottom();
        }
        if (targetIv == curIv)
          return a;
        return refineValue(r, a.isTop() ? b : a, targetIv);
      });
  tightenPointerOffsetsFromGauges(r);
  return r.isBottom() ? bottom() : r;
}

GaugeState GaugeDomain::post(const Transition &t, const State &in) const {
  if (in.isBottom() || t.kind != TransitionKind::Edge || !t.source)
    return in;
  State out = in;
  const llvm::Function &F = *t.source->getParent();
  const llvm::Module *M = F.getParent();
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  auto havocNonConfined = [&]() {
    if (!O) {
      out.clearRegionMemory();
      return;
    }
    auto notConfined = [&](const RegionKey &k) {
      return !O->isStrictlyLocalTo(k.regionId, F);
    };
    if (!out.regionMemoryRead().empty())
      out.regionMemory().eraseIf(notConfined);
    if (!out.pointerRegionMemoryRead().empty())
      out.pointerRegionMemory().eraseIf(notConfined);
    if (!out.zeroInitRegionsRead().empty()) {
      bool any = false;
      for (uint32_t z : out.zeroInitRegionsRead()) {
        if (!O->isStrictlyLocalTo(z, F)) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &zr = out.zeroInitRegions();
        for (auto it = zr.begin(); it != zr.end();) {
          if (!O->isStrictlyLocalTo(*it, F))
            it = zr.erase(it);
          else
            ++it;
        }
      }
    }
  };

  auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)) {
    auto havocWithRecent = [&](const std::vector<RegionKey> &keys) {
      std::vector<RegionKey> expanded = keys;
      for (const RegionKey &rk : keys) {
        if (auto rId = O->findRecentRegion(rk.regionId))
          expanded.push_back(RegionKey{*rId, rk.offset, rk.size, true});
      }
      for (const RegionKey &rk : expanded)
        out.zeroInitRegions().erase(rk.regionId);
      out.regionMemory().havocRegions(expanded);
      out.pointerRegionMemory().havocRegions(expanded);
    };
    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (const auto *memset = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        const auto length = queryGaugeInterval(out, memset->getLength());
        if (length.isPoint() && *length.lo == 0)
          continue;
      }
      if (needsConservativeMemoryHavoc(I, O != nullptr))
        out.clearRegionMemory();
      if (O) {
        if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
          if (!dl) {
            havocNonConfined();
          } else {
            const auto ts = dl->getTypeStoreSize(SI->getValueOperand()->getType());
            if (ts.isScalable()) {
              havocNonConfined();
            } else {
              ResolvedAccess ra = O->resolveAccess(
                  F, &I, SI->getPointerOperand(), ts.getFixedSize(),
                  SI->getValueOperand()->getType());
              if (ra.kind == AccessResolutionKind::ExactTargets)
                havocWithRecent(ra.targets);
              else if (ra.kind == AccessResolutionKind::Unknown)
                havocNonConfined();
            }
          }
        } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
          if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
            out.regionMemory().havocRegionId(*rid);
            out.pointerRegionMemory().havocRegionId(*rid);
            out.zeroInitRegions().erase(*rid);
            if (auto recent = O->findRecentRegion(*rid)) {
              out.regionMemory().havocRegionId(*recent);
              out.pointerRegionMemory().havocRegionId(*recent);
              out.zeroInitRegions().erase(*recent);
            }
          }
        } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty())
            havocWithRecent(eff.modifiedRegions);
        }
      }
      if (I.getType()->isVoidTy())
        continue;
      if (I.getType()->isPointerTy()) {
        out.setPointer(&I, PointerAbstractValue::top());
        out.setPointerGaugeOffset(&I, GaugeValue::top());
        out.set(&I, GaugeValue::top());
      } else if (I.getType()->isIntegerTy() &&
                 I.getType()->getIntegerBitWidth() <= 64) {
        out.set(&I, GaugeValue::top());
      }
    }
  } else {
  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    // An empty memset writes no bytes, even when no region oracle is
    // available. Recognize it before the generic memory-havoc fallback.
    if (const auto *memset = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
      const auto length = queryGaugeInterval(out, memset->getLength());
      if (length.isPoint() && *length.lo == 0)
        continue;
    }
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.clearRegionMemory();
    }
    if (I.getType()->isVoidTy()) {
      if (O && dl && llvm::isa<llvm::StoreInst>(&I)) {
        const auto *SI = llvm::cast<llvm::StoreInst>(&I);
        llvm::Type *valTy = SI->getValueOperand()->getType();
        const auto ts = dl->getTypeStoreSize(valTy);
        if (ts.isScalable()) {
          havocNonConfined();
        } else {
          ResolvedAccess ra = O->resolveAccess(F, &I, SI->getPointerOperand(),
                                               ts.getFixedSize(), valTy);
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            for (const RegionKey &rk : ra.targets)
              out.zeroInitRegions().erase(rk.regionId);
            if (!SI->isVolatile() && valTy->isIntegerTy() &&
                valTy->getIntegerBitWidth() <= 64) {
              out.regionMemory().store(ra.targets,
                                       queryGauge(out, SI->getValueOperand()));
              out.pointerRegionMemory().havocRegions(ra.targets);
            } else if (!SI->isVolatile() && valTy->isPointerTy()) {
              const auto pointer =
                  resolvePointerValue(out, SI->getValueOperand(), O, dl, &F);
              out.pointerRegionMemory().store(ra.targets, pointer);
              if (pointer.isDefinitelyNull())
                out.regionMemory().store(ra.targets, GaugeValue::point(0));
              else
                out.regionMemory().havocRegions(ra.targets);
            } else {
              out.regionMemory().havocRegions(ra.targets);
              out.pointerRegionMemory().havocRegions(ra.targets);
            }
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(
            CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                   : nullptr);
        if (callee &&
            (callee->getName() == "llvm.assume" ||
             callee->getName() == "__VERIFIER_assume" ||
             callee->getName() == "__CPROVER_assume") &&
            CB->arg_size() >= 1) {
          out = refineForCondition(std::move(out), CB->getArgOperand(0), true,
                                   O, dl);
          if (out.isBottom())
            return out;
        } else if (O && llvm::isa<llvm::MemSetInst>(&I)) {
          const auto *MSI = llvm::cast<llvm::MemSetInst>(&I);
          const auto destination =
              resolvePointerValue(out, MSI->getRawDest(), O, dl, &F);
          const auto access =
              O->resolveAccess(F, &I, MSI->getRawDest(), 0, nullptr);
          std::set<uint32_t> targets;
          if (access.kind == AccessResolutionKind::ExactTargets)
            for (const auto &key : access.targets)
              if (key.isValid())
                targets.insert(key.regionId);
          if (destination.kind == PointerAbstractValue::BaseKind::KnownSet)
            targets.insert(destination.regionIds.begin(),
                           destination.regionIds.end());
          if (access.kind == AccessResolutionKind::NullOnly ||
              destination.isDefinitelyNull())
            continue;
          if (targets.empty()) {
            havocNonConfined();
            continue;
          }
          // A partial or may-target write invalidates facts about each
          // possibly affected object. It cannot establish whole-object zero.
          for (uint32_t region : targets) {
            out.zeroInitRegions().erase(region);
            out.regionMemory().havocRegionId(region);
            out.pointerRegionMemory().havocRegionId(region);
            if (auto recent = O->findRecentRegion(region)) {
              out.zeroInitRegions().erase(*recent);
              out.regionMemory().havocRegionId(*recent);
              out.pointerRegionMemory().havocRegionId(*recent);
            }
          }
          if (targets.size() != 1 || destination.mayBeNull || MSI->isVolatile())
            continue;
          const uint32_t region = *targets.begin();
          if (!O->isSingleLiveObjectRegion(region))
            continue;
          std::optional<int64_t> maxObjectBytes;
          if (auto size = O->getConstantObjectSizeBytes(region)) {
            if (*size <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
              maxObjectBytes = static_cast<int64_t>(*size);
          } else if (destination.allocBytes.lo && destination.allocBytes.hi &&
                     *destination.allocBytes.lo >= 0) {
            maxObjectBytes = *destination.allocBytes.hi;
          }
          const auto length = queryGaugeInterval(out, MSI->getLength());
          const auto byte = queryGaugeInterval(out, MSI->getValue());
          if (destination.offset.isPoint() && *destination.offset.lo == 0 &&
              maxObjectBytes && length.lo && *length.lo >= *maxObjectBytes &&
              byte.isPoint() && *byte.lo == 0) {
            out.zeroInitRegions().insert(region);
            out.regionMemory().setSmashed(region, GaugeValue::point(0), 0);
            out.pointerRegionMemory().setSmashed(
                region, PointerAbstractValue::nullPtr(), 0);
          }
        } else if (O) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty()) {
            out.regionMemory().havocRegions(eff.modifiedRegions);
            out.pointerRegionMemory().havocRegions(eff.modifiedRegions);
            for (const RegionKey &mk : eff.modifiedRegions)
              out.zeroInitRegions().erase(mk.regionId);
          }
        }
      }
      continue;
    }

    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (O) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory)
          havocNonConfined();
        else if (!eff.modifiedRegions.empty()) {
          out.regionMemory().havocRegions(eff.modifiedRegions);
          out.pointerRegionMemory().havocRegions(eff.modifiedRegions);
          for (const RegionKey &mk : eff.modifiedRegions)
            out.zeroInitRegions().erase(mk.regionId);
        }
        if (eff.updatesOptind && eff.optindRegion) {
          out.regionMemory().strongUpdate(*eff.optindRegion,
                                          Interval{1, std::nullopt, false});
        }
        if (CB->getType()->isPointerTy() && eff.returnsFreshAllocation) {
          uint32_t effId =
              O->getCanonicalAllocationRegionId(F, *CB).value_or(0);
          if (effId != 0) {
            out.regionMemory().havocRegionId(effId);
            out.pointerRegionMemory().havocRegionId(effId);
            out.zeroInitRegions().erase(effId);
            if (eff.returnsZeroInitialized) {
              out.zeroInitRegions().insert(effId);
              out.regionMemory().setSmashed(effId, Interval::point(0), 0);
              out.pointerRegionMemory().setSmashed(
                  effId, PointerAbstractValue::nullPtr(), 0);
            }
          }
          Interval allocIv = Interval::top();
          if (eff.freshAllocSizeBytes &&
              *eff.freshAllocSizeBytes <=
                  static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            allocIv =
                Interval::point(static_cast<int64_t>(*eff.freshAllocSizeBytes));
          } else {
            const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(*CB);
            if (args.sizeArgIdx >= 0 &&
                static_cast<unsigned>(args.sizeArgIdx) < CB->arg_size()) {
              Interval s = queryGaugeInterval(
                  out,
                  CB->getArgOperand(static_cast<unsigned>(args.sizeArgIdx)));
              if (!s.isBottom() && s.lo && *s.lo >= 0)
                allocIv = s;
            }
          }
          const PointerObjectFacts pof = O->getPointerObjectFacts(F, CB);
          out.setPointer(
              CB, PointerAbstractValue::singleton(effId, Interval::point(0),
                                                  allocIv, pof.mayBeNull));
          out.setPointerGaugeOffset(CB, GaugeValue::point(0));
          continue;
        }
        if (CB->getType()->isPointerTy()) {
          if (eff.returnsAliasToArg0 && CB->arg_size() >= 1) {
            PointerAbstractValue pv =
                resolvePointerValue(out, CB->getArgOperand(0), O, dl, &F);
            GaugeValue symOff = resolvePointerGaugeOffset(
                out, CB->getArgOperand(0), pv, O, dl, &F);
            const PointerObjectFacts pof = O->getPointerObjectFacts(F, CB);
            if (!pv.isBottom()) {
              if (eff.returnsAliasSubpointer && !pv.isDefinitelyNull()) {
                pv.offset = pv.offset.add(Interval{0, std::nullopt, false});
                symOff = symOff.add(
                    GaugeValue::fromInterval(Interval{0, std::nullopt, false}));
              }
              if (eff.returnsArg0OrNull) {
                if (!pv.isDefinitelyNull())
                  pv.mayBeNull = pof.mayBeNull;
              } else if (!pof.mayBeNull) {
                pv.mayBeNull = false;
              }
            }
            out.setPointer(CB, pv);
            out.setPointerGaugeOffset(
                CB, pv.isDefinitelyNull() ? GaugeValue::top() : symOff);
          } else {
            PointerAbstractValue pv = PointerAbstractValue::top();
            pv.mayBeNull = O->getPointerObjectFacts(F, CB).mayBeNull;
            out.setPointer(CB, pv);
            out.setPointerGaugeOffset(CB, GaugeValue::top());
          }
          continue;
        }
        if (CB->getType()->isIntegerTy() &&
            CB->getType()->getIntegerBitWidth() <= 64) {
          Interval retIv = Interval::top();
          if (eff.returnIntMin.has_value())
            retIv.lo = *eff.returnIntMin;
          if (eff.returnIntMax.has_value())
            retIv.hi = *eff.returnIntMax;
          if (eff.returnIntMaxArgIdx >= 0 &&
              static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB->arg_size()) {
            const Interval argIv =
                queryGaugeInterval(out, CB->getArgOperand(static_cast<unsigned>(
                                            eff.returnIntMaxArgIdx)));
            if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
              retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
            }
          }
          out.set(CB, GaugeValue::fromInterval(retIv));
          continue;
        }
      }
      if (CB->getType()->isPointerTy())
        out.setPointer(CB, PointerAbstractValue::top());
      else if (CB->getType()->isIntegerTy() &&
               CB->getType()->getIntegerBitWidth() <= 64)
        out.set(CB, GaugeValue::top());
      continue;
    }

    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      Interval allocIv = Interval::top();
      if (dl && AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
        const auto ts = dl->getTypeAllocSize(AI->getAllocatedType());
        if (!ts.isScalable() &&
            ts.getFixedSize() <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          Interval elemSz =
              Interval::point(static_cast<int64_t>(ts.getFixedSize()));
          Interval cnt = AI->isArrayAllocation()
                             ? queryGaugeInterval(out, AI->getArraySize())
                             : Interval::point(1);
          if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0)
            allocIv = cnt.multiply(elemSz);
        }
      }
      uint32_t rid =
          O ? O->getCanonicalAllocationRegionId(F, *AI).value_or(0) : 0;
      if (rid != 0) {
        out.regionMemory().havocRegionId(rid);
        out.pointerRegionMemory().havocRegionId(rid);
        out.zeroInitRegions().erase(rid);
      }
      out.setPointer(&I, PointerAbstractValue::singleton(
                             rid, Interval::point(0), allocIv, false));
      out.setPointerGaugeOffset(&I, GaugeValue::point(0));
    } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      PointerAbstractValue bp =
          resolvePointerValue(out, GEP->getPointerOperand(), O, dl, &F);
      if (bp.isBottom())
        return bottom();
      GaugeValue symOffset = GaugeValue::top();
      if (dl) {
        Interval delta =
            computeGepByteDelta(*llvm::cast<llvm::GEPOperator>(GEP), *dl,
                                [&](const llvm::Value *idx) {
                                  return queryGaugeInterval(out, idx);
                                });
        if (delta.isBottom())
          return bottom();
        const bool trackSym = !bp.mayBeNull || GEP->isInBounds();
        if (trackSym) {
          GaugeValue baseSymOff = resolvePointerGaugeOffset(
              out, GEP->getPointerOperand(), bp, O, dl, &F);
          GaugeValue symDelta = computeGepGaugeDelta(
              *llvm::cast<llvm::GEPOperator>(GEP), *dl, out);
          if (symDelta.isBottom())
            return bottom();
          symOffset = baseSymOff.add(symDelta);
          if (symOffset.isBottom())
            return bottom();
        }
        bp = addPointerOffset(bp, delta, GEP->isInBounds());
        if (bp.isBottom())
          return bottom();
        if (!bp.isDefinitelyNull() && !symOffset.isTop()) {
          const Interval symIv = symOffset.toInterval(out.counterBounds());
          if (symIv.isBottom())
            return bottom();
          const Interval tightened = bp.offset.intersect(symIv);
          if (tightened.isBottom())
            return bottom();
          bp.offset = tightened;
        }
      }
      out.setPointer(&I, bp);
      out.setPointerGaugeOffset(
          &I, bp.isDefinitelyNull() ? GaugeValue::top() : symOffset);
      out.set(&I, bp.isDefinitelyNull() ? GaugeValue::point(0)
                                        : GaugeValue::top());
    } else if (I.getType()->isPointerTy()) {
      PointerAbstractValue pv = PointerAbstractValue::top();
      GaugeValue symOff = GaugeValue::top();
      if (llvm::isa<llvm::BitCastInst>(&I)) {
        pv = resolvePointerValue(out, I.getOperand(0), O, dl, &F);
        symOff = resolvePointerGaugeOffset(out, I.getOperand(0), pv, O, dl, &F);
      } else if (const auto *ASC =
                     llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
        if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0) {
          pv = resolvePointerValue(out, I.getOperand(0), O, dl, &F);
          symOff =
              resolvePointerGaugeOffset(out, I.getOperand(0), pv, O, dl, &F);
        }
      } else if (llvm::isa<llvm::IntToPtrInst>(&I)) {
        const Interval iv = queryGaugeInterval(out, I.getOperand(0));
        if (iv.isPoint() && iv.lo && *iv.lo == 0) {
          pv = PointerAbstractValue::nullPtr();
        } else if (!iv.isBottom() && !iv.containsZero()) {
          pv.mayBeNull = false;
        }
      } else if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra =
                O->resolveAccess(F, &I, LI->getPointerOperand(),
                                 ts.getFixedSize(), LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              pv = out.pointerRegionMemory().load(ra.targets);
            }
          }
        }
      } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        Interval cond = queryGaugeInterval(out, SI->getCondition());
        PointerAbstractValue tp =
            resolvePointerValue(out, SI->getTrueValue(), O, dl, &F);
        PointerAbstractValue fp =
            resolvePointerValue(out, SI->getFalseValue(), O, dl, &F);
        GaugeValue tOff =
            resolvePointerGaugeOffset(out, SI->getTrueValue(), tp, O, dl, &F);
        GaugeValue fOff =
            resolvePointerGaugeOffset(out, SI->getFalseValue(), fp, O, dl, &F);
        if (!cond.isBottom() && !cond.containsZero()) {
          pv = tp;
          symOff = tOff;
        } else if (cond.isPoint() && cond.lo && *cond.lo == 0) {
          pv = fp;
          symOff = fOff;
        } else {
          pv = tp.join(fp);
          symOff = tOff.join(fOff, out.counterBounds(), out.counterBounds());
        }
      }
      out.setPointer(&I, pv);
      out.setPointerGaugeOffset(
          &I, pv.isDefinitelyNull() ? GaugeValue::top() : symOff);
    } else if (I.getType()->isIntegerTy() &&
               I.getType()->getIntegerBitWidth() <= 64) {
      GaugeValue gv = GaugeValue::top();
      bool castExact = false;
      auto gaugeConstant = [](const GaugeValue &value)
          -> std::optional<int64_t> {
        if (value.isBottom() || !value.lb.finite || !value.ub.finite ||
            !value.lb.coeffs.empty() || !value.ub.coeffs.empty() ||
            value.lb.constant != value.ub.constant)
          return std::nullopt;
        return value.lb.constant;
      };
      if (I.getOpcode() == llvm::Instruction::Add) {
        gv = queryGauge(out, I.getOperand(0))
                 .add(queryGauge(out, I.getOperand(1)));
      } else if (I.getOpcode() == llvm::Instruction::Sub) {
        if (I.getOperand(0) == I.getOperand(1) &&
            !llvm::isa<llvm::UndefValue>(I.getOperand(0)) &&
            !llvm::isa<llvm::PoisonValue>(I.getOperand(0)))
          gv = GaugeValue::point(0);
        else
          gv = queryGauge(out, I.getOperand(0))
                   .sub(queryGauge(out, I.getOperand(1)));
      } else if (I.getOpcode() == llvm::Instruction::Mul) {
        const GaugeValue g0 = queryGauge(out, I.getOperand(0));
        const GaugeValue g1 = queryGauge(out, I.getOperand(1));
        auto k1 = constantIntValue(I.getOperand(1));
        if (!k1)
          k1 = gaugeConstant(g1);
        auto k0 = constantIntValue(I.getOperand(0));
        if (!k0)
          k0 = gaugeConstant(g0);
        if (k1) {
          gv = g0.scale(*k1);
        } else if (k0) {
          gv = g1.scale(*k0);
        } else if (g1.lb.coeffs.empty() && g1.ub.coeffs.empty() &&
                   !g1.isTop()) {
          gv = g0.multiply(g1.toInterval(out.counterBounds()));
        } else if (g0.lb.coeffs.empty() && g0.ub.coeffs.empty() &&
                   !g0.isTop()) {
          gv = g1.multiply(g0.toInterval(out.counterBounds()));
        } else {
          Interval a = g0.toInterval(out.counterBounds());
          Interval b = g1.toInterval(out.counterBounds());
          gv = GaugeValue::fromInterval(a.multiply(b));
        }
      } else if (I.getOpcode() == llvm::Instruction::Shl) {
        auto sh = constantIntValue(I.getOperand(1));
        if (!sh)
          sh = gaugeConstant(queryGauge(out, I.getOperand(1)));
        if (sh && *sh >= 0 && *sh < 63)
          gv = queryGauge(out, I.getOperand(0)).scale(int64_t{1} << *sh);
      } else if (I.getOpcode() == llvm::Instruction::SDiv ||
                 I.getOpcode() == llvm::Instruction::UDiv) {
        // Division by one is an exact affine identity for both signed and
        // unsigned machine arithmetic. Other divisors use the
        // ConstantRange fallback below.
        auto divisor = constantIntValue(I.getOperand(1));
        if (!divisor)
          divisor = gaugeConstant(queryGauge(out, I.getOperand(1)));
        if (divisor && *divisor == 1) {
          gv = queryGauge(out, I.getOperand(0));
        } else if (divisor && *divisor != 0) {
          const GaugeValue operand = queryGauge(out, I.getOperand(0));
          const Interval operandInterval =
              queryGaugeInterval(out, I.getOperand(0));
          const bool unsignedSafe =
              I.getOpcode() != llvm::Instruction::UDiv ||
              (operandInterval.lo && *operandInterval.lo >= 0);
          const bool signedMinSafe =
              I.getOpcode() != llvm::Instruction::SDiv ||
              *divisor != -1 ||
              (operandInterval.lo &&
               *operandInterval.lo > std::numeric_limits<int64_t>::min()) ||
              (operandInterval.hi &&
               *operandInterval.hi < std::numeric_limits<int64_t>::min());
          const bool unsignedDivisorRepresentable =
              I.getOpcode() != llvm::Instruction::UDiv || *divisor > 0;
          if (unsignedSafe && signedMinSafe && unsignedDivisorRepresentable) {
            if (auto exact = operand.divideExact(*divisor))
              gv = *exact;
          }
        }
      } else if (I.getOpcode() == llvm::Instruction::SRem ||
                 I.getOpcode() == llvm::Instruction::URem) {
        auto divisor = constantIntValue(I.getOperand(1));
        if (!divisor)
          divisor = gaugeConstant(queryGauge(out, I.getOperand(1)));
        if (divisor && *divisor == 1) {
          gv = GaugeValue::point(0);
        } else if (divisor && *divisor != 0) {
          // Single-period mod_to_sub: when dividend `y` lies within a single
          // quotient bucket [q*d, (q+1)*d - 1] (or signed truncated bucket),
          // y % d == y - q*d preserves the symbolic gauge.
          const GaugeValue operand = queryGauge(out, I.getOperand(0));
          const Interval opIv = operand.toInterval(out.counterBounds());
          const bool isURem = (I.getOpcode() == llvm::Instruction::URem);
          int64_t d = *divisor;
          if (!isURem && d < 0 && d != std::numeric_limits<int64_t>::min())
            d = -d;
          if (d > 0 && !opIv.isBottom() && opIv.lo && opIv.hi &&
              (!isURem || *opIv.lo >= 0)) {
            const int64_t qLo = *opIv.lo / d;
            const int64_t qHi = *opIv.hi / d;
            if (qLo == qHi) {
              const __int128 offset =
                  static_cast<__int128>(qLo) * static_cast<__int128>(d);
              if (offset >= std::numeric_limits<int64_t>::min() &&
                  offset <= std::numeric_limits<int64_t>::max()) {
                gv = offset == 0
                         ? operand
                         : operand.sub(
                               GaugeValue::point(static_cast<int64_t>(offset)));
              }
            }
          }
        }
      } else if (I.getOpcode() == llvm::Instruction::LShr ||
                 I.getOpcode() == llvm::Instruction::AShr) {
        auto amount = constantIntValue(I.getOperand(1));
        if (!amount)
          amount = gaugeConstant(queryGauge(out, I.getOperand(1)));
        if (amount && *amount == 0)
          gv = queryGauge(out, I.getOperand(0));
        else if (amount && *amount > 0 && *amount < 63) {
          const int64_t divisor = int64_t{1} << *amount;
          const GaugeValue operand = queryGauge(out, I.getOperand(0));
          const Interval operandInterval =
              queryGaugeInterval(out, I.getOperand(0));
          if (I.getOpcode() == llvm::Instruction::AShr ||
              (operandInterval.lo && *operandInterval.lo >= 0)) {
            if (auto exact = operand.divideExact(divisor))
              gv = *exact;
          }
        }
      } else if (I.getOpcode() == llvm::Instruction::And ||
                 I.getOpcode() == llvm::Instruction::Or ||
                 I.getOpcode() == llvm::Instruction::Xor) {
        const auto lhs = queryGauge(out, I.getOperand(0));
        const auto rhs = queryGauge(out, I.getOperand(1));
        auto lhsConstant = constantIntValue(I.getOperand(0));
        if (!lhsConstant)
          lhsConstant = gaugeConstant(lhs);
        auto rhsConstant = constantIntValue(I.getOperand(1));
        if (!rhsConstant)
          rhsConstant = gaugeConstant(rhs);
        const unsigned width = I.getType()->getIntegerBitWidth();
        // Constants are kept in signed form by constantIntValue(); the
        // all-ones bit pattern is therefore -1 except for i1, represented as
        // the native boolean value 1.
        const int64_t allOnes = width == 1 ? 1 : -1;
        if (I.getOpcode() == llvm::Instruction::And) {
          if ((lhsConstant && *lhsConstant == 0) ||
              (rhsConstant && *rhsConstant == 0))
            gv = GaugeValue::point(0);
          else if (lhsConstant && *lhsConstant == allOnes)
            gv = rhs;
          else if (rhsConstant && *rhsConstant == allOnes)
            gv = lhs;
        } else if (I.getOpcode() == llvm::Instruction::Or) {
          if (lhsConstant && *lhsConstant == 0)
            gv = rhs;
          else if (rhsConstant && *rhsConstant == 0)
            gv = lhs;
        } else if (I.getOpcode() == llvm::Instruction::Xor) {
          if (I.getOperand(0) == I.getOperand(1))
            gv = GaugeValue::point(0);
          else if (lhsConstant && *lhsConstant == 0)
            gv = rhs;
          else if (rhsConstant && *rhsConstant == 0)
            gv = lhs;
        }
      } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        Interval cond = queryGaugeInterval(out, SI->getCondition());
        GaugeValue tv = queryGauge(out, SI->getTrueValue());
        GaugeValue fv = queryGauge(out, SI->getFalseValue());
        if (!cond.isBottom() && !cond.containsZero())
          gv = tv;
        else if (cond.isPoint() && cond.lo && *cond.lo == 0)
          gv = fv;
        else
          gv = tv.join(fv, out.counterBounds(), out.counterBounds());
      } else if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        GaugeState tSt = refineForPredicate(out, *Cmp, true, O, dl);
        GaugeState fSt = refineForPredicate(out, *Cmp, false, O, dl);
        if (tSt.isBottom() && fSt.isBottom())
          return bottom();
        if (tSt.isBottom())
          gv = GaugeValue::point(0);
        else if (fSt.isBottom())
          gv = GaugeValue::point(1);
        else
          gv = GaugeValue::fromInterval(Interval{0, 1, false});
      } else if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra =
                O->resolveAccess(F, &I, LI->getPointerOperand(),
                                 ts.getFixedSize(), LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              gv = out.regionMemory().load(ra.targets);
            }
          }
        }
      } else if (const auto *CI = llvm::dyn_cast<llvm::CastInst>(&I)) {
        if (CI->getSrcTy()->isIntegerTy() &&
            CI->getSrcTy()->getIntegerBitWidth() <= 64) {
          const unsigned srcBw = CI->getSrcTy()->getIntegerBitWidth();
          const unsigned dstBw = I.getType()->getIntegerBitWidth();
          const GaugeValue srcGv = queryGauge(out, CI->getOperand(0));
          const Interval srcIv = srcGv.toInterval(out.counterBounds());
          const bool srcValid =
              !srcGv.isBottom() && !srcGv.isTop() &&
              !srcIv.intersect(machine_integer::range(srcBw)).isBottom();
          const bool srcFitsSrcRange =
              !srcIv.isBottom() && srcIv.lo && srcIv.hi &&
              IntervalDomain::intervalLeq(srcIv, machine_integer::range(srcBw));
          const bool srcHasCoeffs =
              !srcGv.lb.coeffs.empty() || !srcGv.ub.coeffs.empty();
          if (srcValid && dstBw <= 64) {
            if (CI->getOpcode() == llvm::Instruction::SExt) {
              if (srcBw == 1) {
                if (srcFitsSrcRange) {
                  gv = srcGv.negate();
                  castExact = true;
                }
              } else if (srcHasCoeffs || srcFitsSrcRange) {
                gv = srcGv;
                castExact = true;
              }
            } else if (CI->getOpcode() == llvm::Instruction::ZExt) {
              const Interval dstRange = machine_integer::range(dstBw);
              const bool dstFits =
                  (srcBw < dstBw && srcBw <= 63) ||
                  (srcIv.hi && dstRange.hi && *srcIv.hi <= *dstRange.hi);
              if (srcIv.lo && *srcIv.lo >= 0 && dstFits &&
                  ((srcBw > 1 && srcHasCoeffs) || srcFitsSrcRange)) {
                gv = srcGv;
                castExact = true;
              }
            } else if (CI->getOpcode() == llvm::Instruction::Trunc) {
              const Interval dstRange = machine_integer::range(dstBw);
              if (!srcIv.isBottom() && srcIv.lo && srcIv.hi &&
                  IntervalDomain::intervalLeq(srcIv, dstRange)) {
                gv = srcGv;
                castExact = true;
              }
            }
          }
        }
      }
      if (auto scalar = machine_integer::transfer(I, [&](const llvm::Value *v) {
            return queryGaugeInterval(out, v);
          })) {
        const auto *overflow =
            llvm::dyn_cast<llvm::OverflowingBinaryOperator>(&I);
        const Interval mathematical = gv.toInterval(out.counterBounds());
        const unsigned bits = I.getType()->getIntegerBitWidth();
        const bool noWrap =
            castExact || (bits > 1 && overflow && overflow->hasNoSignedWrap());
        const bool inRange =
            !mathematical.isBottom() && mathematical.lo && mathematical.hi &&
            IntervalDomain::intervalLeq(mathematical,
                                        machine_integer::range(bits));
        // Keep affine gauges for non-wrapping arithmetic and exact casts; fall
        // back to the shared machine-integer transfer when wrapping occurs.
        if ((!noWrap && !inRange) || gv.isTop() ||
            (llvm::isa<llvm::CastInst>(I) && !castExact) ||
            mathematical.intersect(machine_integer::range(bits)).isBottom())
          gv = GaugeValue::fromInterval(*scalar);
      }
      out.set(&I, gv);
    }
  }
  }

  // A single return slot survives joins of exits whose return operands are
  // different SSA values. Keep its gauge (and pointer facts) in the summary.
  if (!t.target && !t.stopBefore && t.targetOrdinal == 0) {
    if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
            t.source->getTerminator())) {
      if (const llvm::Value *value = ret->getReturnValue()) {
        const auto *slot = &F.getEntryBlock();
        out.set(slot, queryGauge(out, value));
        if (value->getType()->isPointerTy()) {
          PointerAbstractValue retPtr =
              resolvePointerValue(out, value, O, dl, &F);
          GaugeValue retSymOff =
              resolvePointerGaugeOffset(out, value, retPtr, O, dl, &F);
          out.setPointer(slot, retPtr);
          out.setPointerGaugeOffset(
              slot, retPtr.isDefinitelyNull() ? GaugeValue::top() : retSymOff);
        } else {
          out.setPointer(slot, PointerAbstractValue::top());
          out.setPointerGaugeOffset(slot, GaugeValue::top());
        }
      }
    }
  }
  if (t.stopBefore == nullptr && t.landsAtBlockEntry()) {
    const llvm::Instruction *term = t.source->getTerminator();
    if (const auto *br = llvm::dyn_cast<llvm::BranchInst>(term);
        br && br->isConditional()) {
      if (br->getSuccessor(0) == br->getSuccessor(1)) {
        if (br->getSuccessor(0) != t.target)
          return bottom();
      } else if (br->getSuccessor(0) == t.target) {
        out =
            refineForCondition(std::move(out), br->getCondition(), true, O, dl);
      } else if (br->getSuccessor(1) == t.target) {
        out = refineForCondition(std::move(out), br->getCondition(), false, O,
                                 dl);
      } else {
        return bottom();
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      if (cond && cond->getType()->isIntegerTy() &&
          cond->getType()->getIntegerBitWidth() <= 64) {
        const Interval origCur = queryGaugeInterval(out, cond);
        if (origCur.isBottom())
          return bottom();
        const bool isDefault = (sw->getDefaultDest() == t.target);
        Interval matched = Interval::bottom();
        bool hasAnyCase = false;
        std::set<int64_t> excluded;
        for (const auto &c : sw->cases()) {
          const llvm::ConstantInt *cv = c.getCaseValue();
          const int64_t val = cv->getBitWidth() == 1
                                  ? (cv->isZero() ? int64_t{0} : int64_t{1})
                                  : cv->getSExtValue();
          if (c.getCaseSuccessor() == t.target) {
            hasAnyCase = true;
            const Interval ci = Interval::point(val);
            if (!origCur.intersect(ci).isBottom())
              matched = matched.join(ci);
          } else {
            excluded.insert(val);
          }
        }
        if (!isDefault) {
          if (!hasAnyCase || matched.isBottom())
            return bottom();
          // Refine both scalar value and any counters referenced by `cond`.
          GaugeDomain::refineInterval(out, cond, matched);
          if (out.isBottom())
            return bottom();
        } else if (!excluded.empty()) {
          // Default branch: exclude explicit case values matching interval
          // endpoints of `cond`.
          Interval trimmed = origCur;
          while (!trimmed.isBottom() && trimmed.lo &&
                 excluded.count(*trimmed.lo) != 0) {
            if (*trimmed.lo == std::numeric_limits<int64_t>::max()) {
              trimmed = Interval::bottom();
              break;
            }
            trimmed.lo = *trimmed.lo + 1;
          }
          while (!trimmed.isBottom() && trimmed.hi &&
                 excluded.count(*trimmed.hi) != 0) {
            if (*trimmed.hi == std::numeric_limits<int64_t>::min()) {
              trimmed = Interval::bottom();
              break;
            }
            trimmed.hi = *trimmed.hi - 1;
          }
          if (trimmed.isBottom())
            return bottom();
          if (!(trimmed == origCur)) {
            GaugeDomain::refineInterval(out, cond, trimmed);
            if (out.isBottom())
              return bottom();
          }
        }
      }
    }
    if (out.isBottom())
      return out;
    if (t.target) {
      std::vector<std::pair<const llvm::PHINode *, GaugeValue>> updates;
      std::vector<std::pair<const llvm::PHINode *, PointerAbstractValue>>
          ptrUpdates;
      std::vector<std::pair<const llvm::PHINode *, GaugeValue>> ptrOffUpdates;
      for (const llvm::Instruction &I : *t.target) {
        const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
        if (!phi)
          break;
        const int idx =
            phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
        const llvm::Value *inc =
            idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                     : nullptr;
        if (phi->getType()->isPointerTy()) {
          PointerAbstractValue pv =
              resolvePointerValue(out, inc, O, dl, t.target->getParent());
          GaugeValue symOff = resolvePointerGaugeOffset(
              out, inc, pv, O, dl, t.target->getParent());
          ptrUpdates.emplace_back(phi, pv);
          ptrOffUpdates.emplace_back(
              phi, pv.isDefinitelyNull() ? GaugeValue::top() : symOff);
        } else if (phi->getType()->isIntegerTy() &&
                   phi->getType()->getIntegerBitWidth() <= 64) {
          updates.emplace_back(phi, queryGauge(out, inc));
        }
      }
      for (const auto &u : updates)
        out.set(u.first, u.second);
      for (const auto &u : ptrUpdates)
        out.setPointer(u.first, u.second);
      for (const auto &u : ptrOffUpdates)
        out.setPointerGaugeOffset(u.first, u.second);
    }
  }
  return out;
}

GaugeState GaugeDomain::postCall(const Transition &t,
                                 const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller =
      t.source ? t.source->getParent() : t.call->getFunction();
  const llvm::Module *M = t.callee->getParent();
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  if (!callerState.values().empty()) {
    auto &pv = projected.values_.write();
    pv.reserve(callerState.values().size() + t.callee->arg_size());
    for (const auto &kv : callerState.values()) {
      if (!isFunctionLocalValue(caller, kv.first) &&
          !isFunctionLocalValue(t.callee, kv.first))
        pv.try_emplace(kv.first, kv.second);
    }
    if (pv.empty())
      projected.values_.clear();
  }
  if (!callerState.pointers().empty()) {
    auto &pp = projected.pointers();
    pp.reserve(callerState.pointers().size() + t.callee->arg_size());
    for (const auto &kv : callerState.pointers()) {
      if (!isFunctionLocalValue(caller, kv.first) &&
          !isFunctionLocalValue(t.callee, kv.first))
        pp.try_emplace(kv.first, kv.second);
    }
    if (pp.empty())
      projected.pointers_.clear();
  }
  if (!callerState.pointerGaugeOffsets().empty()) {
    auto &po = projected.pointerGaugeOffsets();
    po.reserve(callerState.pointerGaugeOffsets().size() + t.callee->arg_size());
    for (const auto &kv : callerState.pointerGaugeOffsets()) {
      if (!isFunctionLocalValue(caller, kv.first) &&
          !isFunctionLocalValue(t.callee, kv.first))
        po.try_emplace(kv.first, kv.second);
    }
    if (po.empty())
      projected.pointerGaugeOffsets_.clear();
  }
  projected.counterBounds_ = callerState.counterBounds_;
  projected.sections_ = callerState.sections_;
  projected.regionMemory_ = callerState.regionMemory_;
  projected.pointerRegionMemory_ = callerState.pointerRegionMemory_;
  projected.zeroInitRegions_ = callerState.zeroInitRegions_;
  if (O) {
    auto inaccessible = [&](uint32_t id) {
      return (caller && O->isStrictlyLocalTo(id, *caller)) ||
             O->isLocalAllocaOf(id, *t.callee);
    };
    auto drop = [&](const RegionKey &key) { return inaccessible(key.regionId); };
    if (!projected.regionMemoryRead().empty())
      projected.regionMemory().eraseIf(drop);
    if (!projected.pointerRegionMemoryRead().empty())
      projected.pointerRegionMemory().eraseIf(drop);
    if (!projected.zeroInitRegionsRead().empty()) {
      bool any = false;
      for (uint32_t z : projected.zeroInitRegionsRead()) {
        if (inaccessible(z)) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &zr = projected.zeroInitRegions();
        for (auto it = zr.begin(); it != zr.end();) {
          if (inaccessible(*it))
            it = zr.erase(it);
          else
            ++it;
        }
      }
    }
  }
  unsigned ai = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (ai >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(ai);
    if (formal.getType()->isPointerTy()) {
      const auto pointer = resolvePointerValue(callerState, actual, O, dl, caller);
      const auto symOff =
          resolvePointerGaugeOffset(callerState, actual, pointer, O, dl, caller);
      projected.setPointer(&formal, pointer);
      projected.setPointerGaugeOffset(
          &formal, pointer.isDefinitelyNull() ? GaugeValue::top() : symOff);
      if (pointer.isDefinitelyNull())
        projected.set(&formal, GaugeValue::point(0));
    } else if (formal.getType()->isIntegerTy() &&
               formal.getType()->getIntegerBitWidth() <= 64) {
      projected.set(&formal, queryGauge(callerState, actual));
    }
    ++ai;
  }
  return projected;
}

GaugeState GaugeDomain::postReturn(const Transition &t,
                                   const State &callerState,
                                   const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  const llvm::Function *caller = t.source ? t.source->getParent()
      : (t.call ? t.call->getFunction() : nullptr);
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  // A summary may describe another invocation, including a recursive one.
  // Equal counter IDs therefore do not establish equal existential counters.
  // Eliminate the saved caller interpretation before importing the callee's.
  // Include implicit counters: they need not appear in counterBounds().
  std::set<uintptr_t> importedCounters;
  for (const auto &counter : calleeSummary.counterBounds())
    importedCounters.insert(counter.first);
  for (const auto &sec : calleeSummary.sections())
    if (sec.second.has_value())
      importedCounters.insert(sec.first);
  auto collectCounters = [&](const GaugeValue &value) {
    for (const auto &term : value.lb.coeffs)
      importedCounters.insert(term.first);
    for (const auto &term : value.ub.coeffs)
      importedCounters.insert(term.first);
  };
  for (const auto &entry : calleeSummary.values())
    collectCounters(entry.second);
  for (const auto &entry : calleeSummary.pointerGaugeOffsets())
    collectCounters(entry.second);
  for (const auto &entry : calleeSummary.regionMemory().entries())
    collectCounters(entry.second);
  for (const auto &entry : calleeSummary.regionMemory().smashedEntries())
    collectCounters(entry.second.val);
  State out = callerState;
  for (uintptr_t counter : importedCounters) {
    counterForget(out, counter);
    out.setCounterBound(counter, calleeSummary.getCounterBound(counter));
    if (auto sec = calleeSummary.getSection(counter))
      out.setSection(counter, *sec);
  }
  // Save caller-private gauges after eliminating colliding counters. Copying
  // their original expressions would reinterpret them as callee counters.
  const auto callerMemory = out.regionMemory();
  const auto callerPointerMemory = out.pointerRegionMemory();
  for (const auto &entry : calleeSummary.values()) {
    if (!isFunctionLocalValue(callee, entry.first))
      out.set(entry.first, entry.second);
  }
  for (const auto &entry : calleeSummary.pointers()) {
    if (!isFunctionLocalValue(callee, entry.first))
      out.setPointer(entry.first, entry.second);
  }
  for (const auto &entry : calleeSummary.pointerGaugeOffsets()) {
    if (!isFunctionLocalValue(callee, entry.first))
      out.setPointerGaugeOffset(entry.first, entry.second);
  }
  out.regionMemory() = calleeSummary.regionMemory();
  out.pointerRegionMemory() = calleeSummary.pointerRegionMemory();
  out.zeroInitRegions() = calleeSummary.zeroInitRegions();
  if (O) {
    auto dropRegion = [&](uint32_t id) {
      return (callee && O->isLocalAllocaOf(id, *callee)) ||
             (caller && O->isStrictlyLocalTo(id, *caller));
    };
    auto drop = [&](const RegionKey &key) { return dropRegion(key.regionId); };
    out.regionMemory().eraseIf(drop);
    out.pointerRegionMemory().eraseIf(drop);
    for (auto it = out.zeroInitRegions().begin();
         it != out.zeroInitRegions().end();) {
      if (dropRegion(*it))
        it = out.zeroInitRegions().erase(it);
      else
        ++it;
    }
    if (caller) {
      std::set<uint32_t> privateRegions;
      auto collectPrivate = [&](uint32_t id) {
        if (O->isStrictlyLocalTo(id, *caller))
          privateRegions.insert(id);
      };
      for (const auto &entry : callerMemory.entries())
        collectPrivate(entry.first.regionId);
      for (const auto &entry : callerMemory.smashedEntries())
        collectPrivate(entry.first);
      for (const auto &entry : callerPointerMemory.entries())
        collectPrivate(entry.first.regionId);
      for (const auto &entry : callerPointerMemory.smashedEntries())
        collectPrivate(entry.first);
      for (uint32_t id : privateRegions) {
        out.regionMemory().copyRegionFrom(callerMemory, id);
        out.pointerRegionMemory().copyRegionFrom(callerPointerMemory, id);
      }
      for (uint32_t id : callerState.zeroInitRegions())
        if (O->isStrictlyLocalTo(id, *caller))
          out.zeroInitRegions().insert(id);
    }
  }
  if (t.call) {
    // Repeated visits to a call must replace every representation of its old
    // result, even when the new summary has no supported return fact.
    out.set(t.call, GaugeValue::top());
    out.setPointer(t.call, PointerAbstractValue::top());
    out.setPointerGaugeOffset(t.call, GaugeValue::top());
  }
  if (t.call && callee && !t.call->getType()->isVoidTy()) {
    const auto *slot = callee->empty() ? nullptr : &callee->getEntryBlock();
    if (t.call->getType()->isPointerTy()) {
      auto result = slot ? calleeSummary.getPointer(slot) : std::nullopt;
      if (!result) {
        PointerAbstractValue acc = PointerAbstractValue::bottom();
        for (const llvm::BasicBlock &bb : *callee) {
          const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              bb.getTerminator());
          if (ret && ret->getReturnValue())
            acc = acc.join(resolvePointerValue(
                calleeSummary, ret->getReturnValue(), O, dl, callee));
        }
        result = acc.isBottom() ? PointerAbstractValue::top() : acc;
      }
      out.setPointer(t.call, *result);
      if (result->isDefinitelyNull()) {
        out.set(t.call, GaugeValue::point(0));
        out.setPointerGaugeOffset(t.call, GaugeValue::top());
      } else {
        auto symOff =
            slot ? calleeSummary.getPointerGaugeOffset(slot) : std::nullopt;
        if (!symOff) {
          GaugeValue acc = GaugeValue::bottom();
          for (const llvm::BasicBlock &bb : *callee) {
            const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
                bb.getTerminator());
            if (ret && ret->getReturnValue()) {
              PointerAbstractValue rp = resolvePointerValue(
                  calleeSummary, ret->getReturnValue(), O, dl, callee);
              acc = acc.join(resolvePointerGaugeOffset(
                                 calleeSummary, ret->getReturnValue(), rp, O,
                                 dl, callee),
                             calleeSummary.counterBounds(),
                             calleeSummary.counterBounds());
            }
          }
          if (!acc.isBottom() && !acc.isTop())
            symOff = acc;
        }
        if (symOff)
          out.setPointerGaugeOffset(t.call, *symOff);
      }
    } else if (t.call->getType()->isIntegerTy() &&
               t.call->getType()->getIntegerBitWidth() <= 64) {
      GaugeValue result = slot ? calleeSummary.get(slot) : GaugeValue::top();
      if (result.isTop()) {
        result = GaugeValue::bottom();
        for (const llvm::BasicBlock &bb : *callee) {
          const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              bb.getTerminator());
          if (ret && ret->getReturnValue())
            result = result.join(queryGauge(calleeSummary, ret->getReturnValue()),
                                 calleeSummary.counterBounds(),
                                 calleeSummary.counterBounds());
        }
      }
      out.set(t.call, result.isBottom() ? GaugeValue::top() : result);
    }
  }
  return out;
}

Interval GaugeDomain::queryInterval(const State &state, const llvm::Value *v) {
  return queryGaugeInterval(state, v);
}

GaugeValue GaugeDomain::queryPointerGaugeOffset(const State &state,
                                                const llvm::Value *v) {
  if (state.isBottom())
    return GaugeValue::bottom();
  if (!v || !v->getType()->isPointerTy())
    return GaugeValue::top();
  const llvm::Module *M = nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(v)) {
    F = I->getFunction();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *GV = llvm::dyn_cast<llvm::GlobalValue>(v)) {
    M = GV->getParent();
  }
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  PointerAbstractValue ptr = resolvePointerValue(state, v, nullptr, dl, F);
  return resolvePointerGaugeOffset(state, v, ptr, nullptr, dl, F);
}

PointerAbstractValue GaugeDomain::queryPointer(const State &state,
                                               const llvm::Value *v,
                                               const HeapRegionOracle *oracle) {
  const llvm::Module *M = nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(v)) {
    F = I->getFunction();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalValue>(v)) {
    M = GV->getParent();
  }
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return resolvePointerValue(state, v, oracle, dl, F);
}

GaugeState GaugeDomain::assumeCondition(const State &in,
                                        const llvm::Value *condition,
                                        bool truthy) const {
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return refineForCondition(in, condition, truthy, O, dl);
}

void GaugeState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  if (values_.read().empty() && pointers_.read().empty()) {
    out << "  top\n";
    return;
  }
  for (const auto &kv : values_.read()) {
    Interval iv = kv.second.toInterval(counterBounds_.read());
    out << "  ";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << " : ";
    if (iv.isBottom())
      out << "bottom";
    else if (iv.isTop())
      out << "[-inf, +inf]";
    else
      out << "[" << (iv.lo ? std::to_string(*iv.lo) : "-inf") << ", "
          << (iv.hi ? std::to_string(*iv.hi) : "+inf") << "]";
    if (!kv.second.lb.coeffs.empty() || !kv.second.ub.coeffs.empty())
      out << " (gauge)";
    out << "\n";
  }
}

GaugeValue GaugeDomain::refineValue(State &state, GaugeValue gv,
                                    const Interval &iv) {
  if (state.isBottom())
    return GaugeValue::bottom();
  auto bounds = gv.toInterval(state.counterBounds()).intersect(iv);
  if (bounds.isBottom()) {
    state.setBottom(true);
    return GaugeValue::bottom();
  }
  auto constrain = [&](const GaugeBound &bound, int64_t limit, bool upper) {
    if (!bound.finite)
      return;
    LinearExpressionT<uintptr_t> expression;
    expression.constant = Integer(bound.constant) - Integer(limit);
    for (const auto &term : bound.coeffs)
      expression.terms[term.first] = Integer(term.second);
    if (!upper) {
      LinearExpressionT<uintptr_t> inverse;
      inverse.add(expression, -1);
      expression = inverse;
    }
    applyCounterExprLeqZero(state, expression);
  };
  if (bounds.hi)
    constrain(gv.lb, *bounds.hi, true);
  if (bounds.lo)
    constrain(gv.ub, *bounds.lo, false);
  if (state.isBottom())
    return GaugeValue::bottom();
  // Each constant side can be tightened independently. Keeping an affine
  // side preserves dependencies that a plain interval would discard.
  if (gv.lb.coeffs.empty() && bounds.lo)
    gv.lb = GaugeBound::point(*bounds.lo, true);
  if (gv.ub.coeffs.empty() && bounds.hi)
    gv.ub = GaugeBound::point(*bounds.hi, false);
  return gv;
}

void GaugeDomain::refineInterval(State &state, const llvm::Value *v,
                                 const Interval &iv) {
  auto refined = refineValue(state, queryGauge(state, v), iv);
  if (v && !llvm::isa<llvm::Constant>(v))
    state.set(v, std::move(refined));
}

void GaugeDomain::addConstraints(
    State &state, const std::vector<LinearConstraint> &constraints) {
  if (state.isBottom() || constraints.empty())
    return;

  auto evaluateToCounterBounds =
      [&](const LinearExpression &expr, bool &lbFinite, bool &ubFinite,
          LinearExpressionT<uintptr_t> &lbExpr,
          LinearExpressionT<uintptr_t> &ubExpr) -> bool {
    lbFinite = true;
    ubFinite = true;
    lbExpr = {};
    ubExpr = {};
    lbExpr.constant = expr.constant;
    ubExpr.constant = expr.constant;
    auto addScaledBound = [](LinearExpressionT<uintptr_t> &dst,
                             const GaugeBound &b, const Integer &scale) {
      dst.constant = dst.constant + scale * Integer(b.constant);
      for (const auto &kv : b.coeffs) {
        auto &slot = dst.terms[kv.first];
        slot = slot + scale * Integer(kv.second);
        if (slot == 0)
          dst.terms.erase(kv.first);
      }
    };
    for (const auto &term : expr.terms) {
      if (term.second == 0)
        continue;
      const GaugeValue gv = queryGauge(state, term.first);
      if (gv.isBottom()) {
        state.setBottom(true);
        return false;
      }
      if (term.second > 0) {
        if (lbFinite && gv.lb.finite)
          addScaledBound(lbExpr, gv.lb, term.second);
        else
          lbFinite = false;
        if (ubFinite && gv.ub.finite)
          addScaledBound(ubExpr, gv.ub, term.second);
        else
          ubFinite = false;
      } else {
        if (lbFinite && gv.ub.finite)
          addScaledBound(lbExpr, gv.ub, term.second);
        else
          lbFinite = false;
        if (ubFinite && gv.lb.finite)
          addScaledBound(ubExpr, gv.lb, term.second);
        else
          ubFinite = false;
      }
    }
    return true;
  };

  for (unsigned round = 0; round < 4 && !state.isBottom(); ++round) {
    const State before = state;
    // 1. Symbolic gauge evaluation -> counter bound tightening (IKOS to_gauge).
    for (const auto &constraint : constraints) {
      bool lbFinite = false, ubFinite = false;
      LinearExpressionT<uintptr_t> lbExpr, ubExpr;
      if (!evaluateToCounterBounds(constraint.expression, lbFinite, ubFinite,
                                   lbExpr, ubExpr))
        return;
      if (constraint.relation == LinearRelation::LessEqual) {
        if (lbFinite)
          applyCounterExprLeqZero(state, lbExpr);
      } else if (constraint.relation == LinearRelation::Equal) {
        if (lbFinite)
          applyCounterExprLeqZero(state, lbExpr);
        if (!state.isBottom() && ubFinite) {
          LinearExpressionT<uintptr_t> negUb;
          negUb.add(ubExpr, -1);
          applyCounterExprLeqZero(state, negUb);
        }
      } else if (constraint.relation == LinearRelation::NotEqual) {
        if (lbFinite && ubFinite && lbExpr.constant == ubExpr.constant &&
            lbExpr.terms == ubExpr.terms) {
          applyCounterExprNeqZero(state, lbExpr);
        }
      }
      if (state.isBottom())
        return;
    }
    // 2. Variable-interval propagation (also refines referenced counters).
    if (!solveLinearConstraints(
            constraints,
            [&](const llvm::Value *v) { return queryGaugeInterval(state, v); },
            [&](const llvm::Value *v, const Interval &iv) {
              refineInterval(state, v, iv);
              return !state.isBottom();
            })) {
      state.setBottom(true);
      return;
    }
    if (state == before)
      break;
  }
  if (!state.isBottom())
    tightenPointerOffsetsFromGauges(state);
}

void GaugeState::counterForget(uintptr_t counter) {
  if (isBottom_)
    return;
  Interval bounds = getCounterBound(counter);
  if (auto sec = getSection(counter))
    bounds = bounds.intersect(Interval::point(*sec));
  if (bounds.isBottom()) {
    setBottom(true);
    return;
  }
  if (!values_.read().empty()) {
    const auto vals = values_;
    for (const auto &entry : vals.read()) {
      if (entry.second.lb.coeffs.count(counter) ||
          entry.second.ub.coeffs.count(counter))
        set(entry.first, entry.second.coalesceCounter(counter, bounds));
    }
  }
  if (!regionMemory_.read().empty()) {
    regionMemory_.write().transformValues([&](GaugeValue &value) {
      value = value.coalesceCounter(counter, bounds);
    });
  }
  if (!pointerGaugeOffsets_.read().empty()) {
    const auto ptrOffs = pointerGaugeOffsets_;
    for (const auto &entry : ptrOffs.read()) {
      if (entry.second.lb.coeffs.count(counter) ||
          entry.second.ub.coeffs.count(counter))
        setPointerGaugeOffset(entry.first,
                              entry.second.coalesceCounter(counter, bounds));
    }
  }
  clearSection(counter);
  if (counterBounds_.read().count(counter) != 0) {
    if (counterBounds_.read().size() == 1)
      counterBounds_.clear();
    else
      counterBounds_.write().erase(counter);
  }
  tightenPointerOffsetsFromGauges(*this);
}

void GaugeState::counterUnmark(uintptr_t counter) { counterForget(counter); }

void GaugeState::counterInit(uintptr_t counter, int64_t initVal) {
  if (initVal < 0)
    throw std::invalid_argument("Gauge counters must be nonnegative");
  if (isBottom_)
    return;
  counterForget(counter);
  if (isBottom_)
    return;
  sections_.write()[counter] = initVal;
  setCounterBound(counter, Interval::point(initVal));
}

void GaugeState::counterMark(uintptr_t counter) {
  if (isBottom_)
    return;
  int64_t lo = 0;
  const auto &cb = counterBounds_.read();
  if (auto it = cb.find(counter);
      it != cb.end() && it->second.lo && *it->second.lo > 0) {
    lo = *it->second.lo;
  }
  clearSection(counter);
  setCounterBound(counter, Interval{lo, std::nullopt, false});
}

void GaugeState::counterIncrement(uintptr_t counter, int64_t delta) {
  if (delta < 0)
    throw std::invalid_argument("Gauge counter increments must be nonnegative");
  if (isBottom_)
    return;
  const auto &secRead = sections_.read();
  if (auto secIt = secRead.find(counter);
      secIt != secRead.end() && secIt->second.has_value()) {
    bool ok = true;
    int64_t nextSec = satAdd64(*secIt->second, delta, ok);
    if (ok && nextSec >= 0)
      sections_.write()[counter] = nextSec;
    else
      clearSection(counter);
  }
  const Interval bounds = getCounterBound(counter).add(Interval::point(delta));
  if (!values_.read().empty()) {
    const auto vals = values_;
    for (const auto &entry : vals.read()) {
      if (entry.second.lb.coeffs.count(counter) ||
          entry.second.ub.coeffs.count(counter))
        set(entry.first, entry.second.shiftCounter(counter, -delta));
    }
  }
  if (!regionMemory_.read().empty()) {
    regionMemory_.write().transformValues(
        [&](GaugeValue &value) { value = value.shiftCounter(counter, -delta); });
  }
  if (!pointerGaugeOffsets_.read().empty()) {
    const auto ptrOffs = pointerGaugeOffsets_;
    for (const auto &entry : ptrOffs.read()) {
      if (entry.second.lb.coeffs.count(counter) ||
          entry.second.ub.coeffs.count(counter))
        setPointerGaugeOffset(entry.first,
                              entry.second.shiftCounter(counter, -delta));
    }
  }
  setCounterBound(counter, bounds);
}

void GaugeDomain::counterForget(State &state, uintptr_t counter) {
  state.counterForget(counter);
}
void GaugeDomain::counterUnmark(State &state, uintptr_t counter) {
  state.counterUnmark(counter);
}
void GaugeDomain::counterInit(State &state, uintptr_t counter, int64_t value) {
  state.counterInit(counter, value);
}
void GaugeDomain::counterMark(State &state, uintptr_t counter) {
  state.counterMark(counter);
}
void GaugeDomain::counterIncrement(State &state, uintptr_t counter,
                                   int64_t delta) {
  state.counterIncrement(counter, delta);
}

GaugeState GaugeDomain::backwardPost(const Transition &t,
                                     const State &preInvariant,
                                     const State &postState) const {
  return BackwardTransfer<GaugeDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

GaugeState GaugeDomain::forget(State s, const llvm::Value *v) const {
  if (s.isBottom() || !v || llvm::isa<llvm::Constant>(v))
    return s;
  s.set(v, GaugeValue::top());
  s.setPointer(v, PointerAbstractValue::top());
  s.setPointerGaugeOffset(v, GaugeValue::top());
  return s;
}

GaugeState GaugeDomain::forget(State s,
                               const std::vector<const llvm::Value *> &vars)
    const {
  if (s.isBottom() || vars.empty())
    return s;
  for (const llvm::Value *v : vars) {
    if (!v || llvm::isa<llvm::Constant>(v))
      continue;
    s.set(v, GaugeValue::top());
    s.setPointer(v, PointerAbstractValue::top());
    s.setPointerGaugeOffset(v, GaugeValue::top());
  }
  return s;
}

GaugeState
GaugeDomain::project(State s, const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom())
    return s;
  std::vector<const llvm::Value *> drop;
  for (const auto &kv : s.values()) {
    if (kv.first && !llvm::isa<llvm::Constant>(kv.first) &&
        keep.count(kv.first) == 0)
      drop.push_back(kv.first);
  }
  for (const auto &kv : s.pointers()) {
    if (kv.first && !llvm::isa<llvm::Constant>(kv.first) &&
        keep.count(kv.first) == 0)
      drop.push_back(kv.first);
  }
  for (const auto &kv : s.pointerGaugeOffsetsRead()) {
    if (kv.first && !llvm::isa<llvm::Constant>(kv.first) &&
        keep.count(kv.first) == 0)
      drop.push_back(kv.first);
  }
  return forget(std::move(s), drop);
}

GaugeState GaugeDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;

  struct SavedEntry {
    const llvm::Value *dst = nullptr;
    GaugeValue val = GaugeValue::top();
    bool hasVal = false;
    PointerAbstractValue ptr = PointerAbstractValue::top();
    bool hasPtr = false;
    GaugeValue ptrOff = GaugeValue::top();
    bool hasPtrOff = false;
  };
  std::vector<SavedEntry> saved;
  saved.reserve(names.size());
  for (const auto &entry : names) {
    const llvm::Value *src = entry.first;
    SavedEntry item;
    item.dst = entry.second;
    GaugeValue gv = s.get(src);
    if (!gv.isTop()) {
      item.val = std::move(gv);
      item.hasVal = true;
    }
    if (auto pv = s.getPointer(src); pv && !pv->isTop()) {
      item.ptr = *pv;
      item.hasPtr = true;
    }
    auto offIt = s.pointerGaugeOffsetsRead().find(src);
    if (offIt != s.pointerGaugeOffsetsRead().end() && !offIt->second.isTop()) {
      item.ptrOff = offIt->second;
      item.hasPtrOff = true;
    }
    if (item.hasVal || item.hasPtr || item.hasPtrOff)
      saved.push_back(std::move(item));
  }

  for (const auto &entry : names) {
    if (!names.count(entry.second)) {
      s.set(entry.second, GaugeValue::top());
      s.setPointer(entry.second, PointerAbstractValue::top());
      s.setPointerGaugeOffset(entry.second, GaugeValue::top());
    }
    s.set(entry.first, GaugeValue::top());
    s.setPointer(entry.first, PointerAbstractValue::top());
    s.setPointerGaugeOffset(entry.first, GaugeValue::top());
  }

  for (auto &item : saved) {
    if (item.hasVal)
      s.set(item.dst, std::move(item.val));
    if (item.hasPtr)
      s.setPointer(item.dst, std::move(item.ptr));
    if (item.hasPtrOff)
      s.setPointerGaugeOffset(item.dst, std::move(item.ptrOff));
  }
  return s;
}

GaugeState GaugeDomain::expand(State s, const llvm::Value *var,
                               const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s = forget(std::move(s), newVar);

  // Preserve unary constant bounds without tying newVar to var's loop counters.
  const Interval iv = queryInterval(s, var);
  if (iv.isBottom())
    return GaugeState(true);
  if (!iv.isTop())
    s.set(newVar, GaugeValue::fromInterval(iv));
  if (auto pv = s.getPointer(var); pv && !pv->isTop())
    s.setPointer(newVar, *pv);
  return s;
}

GaugeState GaugeDomain::minimize(State s) const {
  if (s.isBottom())
    return s;
  if (!s.values().empty()) {
    std::vector<const llvm::Value *> topVals;
    for (const auto &kv : s.values()) {
      if (kv.second.isTop())
        topVals.push_back(kv.first);
    }
    for (const llvm::Value *v : topVals)
      s.set(v, GaugeValue::top());
  }
  if (!s.pointers().empty()) {
    std::vector<const llvm::Value *> topPtrs;
    for (const auto &kv : s.pointers()) {
      if (kv.second.isTop())
        topPtrs.push_back(kv.first);
    }
    for (const llvm::Value *v : topPtrs)
      s.setPointer(v, PointerAbstractValue::top());
  }
  if (!s.pointerGaugeOffsetsRead().empty()) {
    std::vector<const llvm::Value *> topOffs;
    for (const auto &kv : s.pointerGaugeOffsetsRead()) {
      if (kv.second.isTop())
        topOffs.push_back(kv.first);
    }
    for (const llvm::Value *v : topOffs)
      s.setPointerGaugeOffset(v, GaugeValue::top());
  }
  return s;
}
