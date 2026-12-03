//===-- Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.cpp ---===//
//
// Crab-style Split Wrapped Interval domain (swrapped_interval) and its reduced
// product with KnownBitsDomain (ReducedSplitWrappedKnownBitsDomain).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"

// #include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>
#include <unordered_set>

using namespace lotus::plasma;

//===----------------------------------------------------------------------===//
// SplitWrappedInterval value implementation
//===----------------------------------------------------------------------===//

namespace {

struct Hemisphere {
  bool has = false;
  uint64_t lo = 0;
  uint64_t hi = 0;
};

Hemisphere intersectInterval(bool hasA, uint64_t loA, uint64_t hiA, bool hasB,
                             uint64_t loB, uint64_t hiB) {
  if (!hasA || !hasB)
    return {false, 0, 0};
  const uint64_t lo = std::max(loA, loB);
  const uint64_t hi = std::min(hiA, hiB);
  if (lo > hi)
    return {false, 0, 0};
  return {true, lo, hi};
}

Hemisphere joinHemisphere(bool hasA, uint64_t loA, uint64_t hiA, bool hasB,
                          uint64_t loB, uint64_t hiB) {
  if (!hasA)
    return {hasB, loB, hiB};
  if (!hasB)
    return {hasA, loA, hiA};
  return {true, std::min(loA, loB), std::max(hiA, hiB)};
}

Hemisphere widenHemisphere(bool prevHas, uint64_t prevLo, uint64_t prevHi,
                           bool nextHas, uint64_t nextLo, uint64_t nextHi,
                           uint64_t domLo, uint64_t domHi,
                           unsigned growthRate) {
  if (!prevHas)
    return {nextHas, nextLo, nextHi};
  if (!nextHas)
    return {prevHas, prevLo, prevHi};
  if (prevLo <= nextLo && nextHi <= prevHi)
    return {true, prevLo, prevHi};

  const uint64_t uLo = std::min(prevLo, nextLo);
  const uint64_t uHi = std::max(prevHi, nextHi);
  const __uint128_t prevSpan = static_cast<__uint128_t>(prevHi - prevLo);
  const __uint128_t factor = std::max<unsigned>(2u, growthRate);
  const __uint128_t grownSpan = std::max<__uint128_t>(
      prevSpan * factor + (factor - 1), static_cast<__uint128_t>(uHi - uLo));

  uint64_t newLo = prevLo;
  uint64_t newHi = prevHi;
  if (uHi > prevHi) {
    const __uint128_t candHi = static_cast<__uint128_t>(prevLo) + grownSpan;
    newHi = (candHi >= domHi)
                ? domHi
                : static_cast<uint64_t>(std::max<__uint128_t>(candHi, uHi));
  }
  if (uLo < prevLo) {
    const __uint128_t candLo =
        (static_cast<__uint128_t>(prevHi) >
         static_cast<__uint128_t>(domLo) + grownSpan)
            ? (static_cast<__uint128_t>(prevHi) - grownSpan)
            : static_cast<__uint128_t>(domLo);
    newLo = static_cast<uint64_t>(std::min<__uint128_t>(candLo, uLo));
  }
  return {true, newLo, newHi};
}

Hemisphere widenHemisphereWithThresholds(bool prevHas, uint64_t prevLo,
                                         uint64_t prevHi, bool nextHas,
                                         uint64_t nextLo, uint64_t nextHi,
                                         uint64_t domLo, uint64_t domHi,
                                         const std::vector<uint64_t> &ts,
                                         unsigned growthRate) {
  if (!prevHas)
    return {nextHas, nextLo, nextHi};
  if (!nextHas)
    return {prevHas, prevLo, prevHi};
  if (prevLo <= nextLo && nextHi <= prevHi)
    return {true, prevLo, prevHi};

  uint64_t newLo = prevLo;
  uint64_t newHi = prevHi;
  if (nextHi > prevHi) {
    auto it = std::lower_bound(ts.begin(), ts.end(), nextHi);
    while (it != ts.end() && *it <= prevHi)
      ++it;
    if (it != ts.end() && *it <= domHi) {
      newHi = *it;
    } else {
      Hemisphere fast = widenHemisphere(true, prevLo, prevHi, true, prevLo,
                                        nextHi, domLo, domHi, growthRate);
      newHi = fast.hi;
    }
  }
  if (nextLo < prevLo) {
    auto it = std::upper_bound(ts.begin(), ts.end(), nextLo);
    if (it != ts.begin()) {
      --it;
      if (*it >= domLo && *it < prevLo) {
        newLo = *it;
      } else {
        Hemisphere fast = widenHemisphere(true, prevLo, prevHi, true, nextLo,
                                          prevHi, domLo, domHi, growthRate);
        newLo = fast.lo;
      }
    } else {
      Hemisphere fast = widenHemisphere(true, prevLo, prevHi, true, nextLo,
                                        prevHi, domLo, domHi, growthRate);
      newLo = fast.lo;
    }
  }
  return {true, newLo, newHi};
}

Hemisphere narrowHemisphere(bool prevHas, uint64_t prevLo, uint64_t prevHi,
                            bool nextHas, uint64_t nextLo, uint64_t nextHi,
                            uint64_t domLo, uint64_t domHi,
                            const std::vector<uint64_t> *ts) {
  if (!prevHas || !nextHas)
    return {false, 0, 0};
  const uint64_t meetLo = std::max(prevLo, nextLo);
  const uint64_t meetHi = std::min(prevHi, nextHi);
  if (meetLo > meetHi)
    return {false, 0, 0};
  auto isNarrowable = [&](uint64_t v, uint64_t boundary) {
    if (v == boundary)
      return true;
    return ts && std::binary_search(ts->begin(), ts->end(), v);
  };
  uint64_t newLo = prevLo;
  uint64_t newHi = prevHi;
  if (meetLo > prevLo && isNarrowable(prevLo, domLo))
    newLo = meetLo;
  if (meetHi < prevHi && isNarrowable(prevHi, domHi))
    newHi = meetHi;
  if (newLo > newHi)
    return {false, 0, 0};
  return {true, newLo, newHi};
}

/// Smallest w-bit unsigned value x >= lo satisfying (x & zero) == 0 and
/// (x & one) == one, or std::nullopt if no such value exists.
std::optional<uint64_t> minMatchGE(uint64_t lo, uint64_t zero, uint64_t one,
                                   unsigned w) {
  const uint64_t m = SplitWrappedInterval::maskForWidth(w);
  lo &= m;
  zero &= m;
  one &= m;
  if ((zero & one) != 0)
    return std::nullopt;
  for (int k = static_cast<int>(w) - 1; k >= 0; --k) {
    const uint64_t bit = uint64_t{1} << k;
    const bool loBit = (lo & bit) != 0;
    if (!loBit && (one & bit)) {
      const uint64_t lowMask = (k == 0) ? 0 : ((uint64_t{1} << k) - 1);
      const uint64_t highPart = (lo & ~lowMask) | bit;
      return (highPart | (one & lowMask)) & m;
    }
    if (loBit && (zero & bit)) {
      for (unsigned j = static_cast<unsigned>(k) + 1; j < w; ++j) {
        const uint64_t jBit = uint64_t{1} << j;
        if (!(lo & jBit) && !(zero & jBit) && !(one & jBit)) {
          const uint64_t lowMask = (uint64_t{1} << j) - 1;
          const uint64_t highPart = (lo & ~lowMask) | jBit;
          return (highPart | (one & lowMask)) & m;
        }
      }
      return std::nullopt;
    }
  }
  return lo;
}

/// Largest w-bit unsigned value x <= hi satisfying (x & zero) == 0 and
/// (x & one) == one, or std::nullopt if no such value exists.
std::optional<uint64_t> maxMatchLE(uint64_t hi, uint64_t zero, uint64_t one,
                                   unsigned w) {
  const uint64_t m = SplitWrappedInterval::maskForWidth(w);
  hi &= m;
  zero &= m;
  one &= m;
  if ((zero & one) != 0)
    return std::nullopt;
  for (int k = static_cast<int>(w) - 1; k >= 0; --k) {
    const uint64_t bit = uint64_t{1} << k;
    const bool hiBit = (hi & bit) != 0;
    if (hiBit && (zero & bit)) {
      const uint64_t lowMask = (k == 0) ? 0 : ((uint64_t{1} << k) - 1);
      const uint64_t highPart = (hi & ~lowMask) & ~bit;
      return (highPart | ((~zero) & lowMask)) & m;
    }
    if (!hiBit && (one & bit)) {
      for (unsigned j = static_cast<unsigned>(k) + 1; j < w; ++j) {
        const uint64_t jBit = uint64_t{1} << j;
        if ((hi & jBit) && !(zero & jBit) && !(one & jBit)) {
          const uint64_t lowMask = (uint64_t{1} << j) - 1;
          const uint64_t highPart = (hi & ~lowMask) & ~jBit;
          return (highPart | ((~zero) & lowMask)) & m;
        }
      }
      return std::nullopt;
    }
  }
  return hi;
}

SplitWrappedInterval signedLowerHalfLine(uint64_t bound, unsigned w) {
  bound &= SplitWrappedInterval::maskForWidth(w);
  if (bound <= SplitWrappedInterval::maxH0(w)) {
    return SplitWrappedInterval::fromHemispheres(
        w, true, 0, bound, true, SplitWrappedInterval::minH1(w),
        SplitWrappedInterval::maxH1(w));
  }
  return SplitWrappedInterval::fromHemispheres(
      w, false, 0, 0, true, SplitWrappedInterval::minH1(w), bound);
}

SplitWrappedInterval signedUpperHalfLine(uint64_t bound, unsigned w) {
  bound &= SplitWrappedInterval::maskForWidth(w);
  if (bound <= SplitWrappedInterval::maxH0(w)) {
    return SplitWrappedInterval::fromHemispheres(
        w, true, bound, SplitWrappedInterval::maxH0(w), false, 0, 0);
  }
  return SplitWrappedInterval::fromHemispheres(
      w, true, 0, SplitWrappedInterval::maxH0(w), true, bound,
      SplitWrappedInterval::maxH1(w));
}

SplitWrappedInterval unsignedLowerHalfLine(uint64_t bound, unsigned w) {
  bound &= SplitWrappedInterval::maskForWidth(w);
  if (bound <= SplitWrappedInterval::maxH0(w)) {
    return SplitWrappedInterval::fromHemispheres(w, true, 0, bound, false, 0,
                                                 0);
  }
  return SplitWrappedInterval::fromHemispheres(
      w, true, 0, SplitWrappedInterval::maxH0(w), true,
      SplitWrappedInterval::minH1(w), bound);
}

SplitWrappedInterval unsignedUpperHalfLine(uint64_t bound, unsigned w) {
  bound &= SplitWrappedInterval::maskForWidth(w);
  if (bound <= SplitWrappedInterval::maxH0(w)) {
    return SplitWrappedInterval::fromHemispheres(
        w, true, bound, SplitWrappedInterval::maxH0(w), true,
        SplitWrappedInterval::minH1(w), SplitWrappedInterval::maxH1(w));
  }
  return SplitWrappedInterval::fromHemispheres(
      w, false, 0, 0, true, bound, SplitWrappedInterval::maxH1(w));
}

} // namespace

SplitWrappedInterval SplitWrappedInterval::fromHemispheres(
    unsigned w, bool hasH0, uint64_t lo0, uint64_t hi0, bool hasH1,
    uint64_t lo1, uint64_t hi1) {
  w = clampWidth(w);
  SplitWrappedInterval res(w, true);
  if (hasH0) {
    const uint64_t clampedHi = std::min(hi0, maxH0(w));
    if (lo0 <= clampedHi) {
      res.hasH0_ = true;
      res.lo0_ = lo0;
      res.hi0_ = clampedHi;
    }
  }
  if (hasH1) {
    const uint64_t clampedLo = std::max(lo1, minH1(w));
    const uint64_t clampedHi = std::min(hi1, maxH1(w));
    if (clampedLo <= clampedHi) {
      res.hasH1_ = true;
      res.lo1_ = clampedLo;
      res.hi1_ = clampedHi;
    }
  }
  return res;
}

SplitWrappedInterval SplitWrappedInterval::point(uint64_t v, unsigned w) {
  w = clampWidth(w);
  v &= maskForWidth(w);
  if (v <= maxH0(w))
    return fromHemispheres(w, true, v, v, false, 0, 0);
  return fromHemispheres(w, false, 0, 0, true, v, v);
}

SplitWrappedInterval SplitWrappedInterval::fromUnsignedRange(uint64_t lo,
                                                             uint64_t hi,
                                                             unsigned w) {
  w = clampWidth(w);
  const uint64_t m = maskForWidth(w);
  lo &= m;
  hi &= m;
  if (lo > hi)
    return bottom(w);
  Hemisphere h0 = intersectInterval(true, lo, hi, true, 0, maxH0(w));
  Hemisphere h1 = intersectInterval(true, lo, hi, true, minH1(w), maxH1(w));
  return fromHemispheres(w, h0.has, h0.lo, h0.hi, h1.has, h1.lo, h1.hi);
}

SplitWrappedInterval SplitWrappedInterval::fromSignedRange(int64_t lo,
                                                           int64_t hi,
                                                           unsigned w) {
  w = clampWidth(w);
  if (lo > hi)
    return bottom(w);
  if (w == 1) {
    // Support both Plasma's unsigned i1 convention [0, 1] and signed [-1, 0].
    if (lo == 0 && hi == 0)
      return point(0, 1);
    if ((lo == 1 && hi == 1) || (lo == -1 && hi == -1))
      return point(1, 1);
    return top(1);
  }
  lo = std::max(lo, minSigned(w));
  hi = std::min(hi, maxSigned(w));
  if (lo > hi)
    return bottom(w);
  const uint64_t m = maskForWidth(w);
  if (lo >= 0) {
    return fromHemispheres(w, true, static_cast<uint64_t>(lo),
                           static_cast<uint64_t>(hi), false, 0, 0);
  }
  if (hi < 0) {
    return fromHemispheres(w, false, 0, 0, true,
                           static_cast<uint64_t>(lo) & m,
                           static_cast<uint64_t>(hi) & m);
  }
  // Spans negative and non-negative: [lo, -1] in H1 and [0, hi] in H0.
  return fromHemispheres(w, true, 0, static_cast<uint64_t>(hi), true,
                         static_cast<uint64_t>(lo) & m, maxH1(w));
}

SplitWrappedInterval
SplitWrappedInterval::fromConstantRange(const llvm::ConstantRange &cr) {
  const unsigned w = clampWidth(cr.getBitWidth());
  if (cr.isEmptySet())
    return bottom(w);
  if (cr.isFullSet() || cr.getBitWidth() > 64)
    return top(w);
  const uint64_t lo = cr.getLower().getZExtValue();
  const uint64_t hi = (cr.getUpper() - 1).getZExtValue();
  if (lo <= hi)
    return fromUnsignedRange(lo, hi, w);
  // Wrapped range: [lo, maxH1] U [0, hi].
  return fromUnsignedRange(lo, maxH1(w), w).join(fromUnsignedRange(0, hi, w));
}

SplitWrappedInterval
SplitWrappedInterval::fromWrappedInterval(const WrappedInterval &wi) {
  if (wi.isBottom())
    return bottom(wi.width());
  if (wi.isTop())
    return top(wi.width());
  return fromConstantRange(wi.toConstantRange());
}

SplitWrappedInterval
SplitWrappedInterval::fromKnownBits(const KnownBitsValue &kb) {
  if (kb.isBottom())
    return bottom(clampWidth(kb.bitWidth()));
  if (kb.bitWidth() > 64 || kb.isTop())
    return top(clampWidth(kb.bitWidth()));
  SplitWrappedInterval sw = top(kb.bitWidth());
  KnownBitsValue copy = kb;
  reduceWithKnownBits(sw, copy);
  return sw;
}

SplitWrappedInterval SplitWrappedInterval::coerceWidth(unsigned targetW) const {
  targetW = clampWidth(targetW);
  if (width_ == targetW)
    return *this;
  if (isBottom())
    return bottom(targetW);
  return top(targetW);
}

bool SplitWrappedInterval::leq(const SplitWrappedInterval &other) const {
  if (isBottom() || other.isTop())
    return true;
  if (other.isBottom() || isTop())
    return false;
  const unsigned w = std::max(width_, other.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = other.coerceWidth(w);
  if (a.isBottom() || b.isTop())
    return true;
  if (b.isBottom() || a.isTop())
    return false;
  if (a.hasH0_ && (!b.hasH0_ || a.lo0_ < b.lo0_ || a.hi0_ > b.hi0_))
    return false;
  if (a.hasH1_ && (!b.hasH1_ || a.lo1_ < b.lo1_ || a.hi1_ > b.hi1_))
    return false;
  return true;
}

SplitWrappedInterval
SplitWrappedInterval::join(const SplitWrappedInterval &other) const {
  if (isBottom())
    return other;
  if (other.isBottom())
    return *this;
  const unsigned w = std::max(width_, other.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = other.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  Hemisphere h0 =
      joinHemisphere(a.hasH0_, a.lo0_, a.hi0_, b.hasH0_, b.lo0_, b.hi0_);
  Hemisphere h1 =
      joinHemisphere(a.hasH1_, a.lo1_, a.hi1_, b.hasH1_, b.lo1_, b.hi1_);
  return fromHemispheres(w, h0.has, h0.lo, h0.hi, h1.has, h1.lo, h1.hi);
}

SplitWrappedInterval
SplitWrappedInterval::meet(const SplitWrappedInterval &other) const {
  if (isBottom() || other.isBottom())
    return bottom(std::max(width_, other.width_));
  if (isTop())
    return other;
  if (other.isTop())
    return *this;
  const unsigned w = std::max(width_, other.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = other.coerceWidth(w);
  Hemisphere h0 =
      intersectInterval(a.hasH0_, a.lo0_, a.hi0_, b.hasH0_, b.lo0_, b.hi0_);
  Hemisphere h1 =
      intersectInterval(a.hasH1_, a.lo1_, a.hi1_, b.hasH1_, b.lo1_, b.hi1_);
  return fromHemispheres(w, h0.has, h0.lo, h0.hi, h1.has, h1.lo, h1.hi);
}

SplitWrappedInterval
SplitWrappedInterval::widen(const SplitWrappedInterval &next,
                            unsigned growthRate) const {
  if (isBottom())
    return next;
  if (next.isBottom())
    return *this;
  const unsigned w = std::max(width_, next.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = next.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;
  Hemisphere h0 = widenHemisphere(a.hasH0_, a.lo0_, a.hi0_, b.hasH0_, b.lo0_,
                                  b.hi0_, 0, maxH0(w), growthRate);
  Hemisphere h1 = widenHemisphere(a.hasH1_, a.lo1_, a.hi1_, b.hasH1_, b.lo1_,
                                  b.hi1_, minH1(w), maxH1(w), growthRate);
  return fromHemispheres(w, h0.has, h0.lo, h0.hi, h1.has, h1.lo, h1.hi);
}

SplitWrappedInterval SplitWrappedInterval::widenWithMachineThresholds(
    const SplitWrappedInterval &next, const std::vector<MachineInt> &thresholds,
    unsigned growthRate) const {
  if (thresholds.empty())
    return widen(next, growthRate);
  if (isBottom())
    return next;
  if (next.isBottom())
    return *this;
  const unsigned w = std::max(width_, next.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = next.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;

  const uint64_t m = maskForWidth(w);
  std::vector<uint64_t> ts0;
  std::vector<uint64_t> ts1;
  for (const MachineInt &t : thresholds) {
    std::optional<uint64_t> bits;
    if (t.width() == w) {
      bits = t.signCast(Signedness::Unsigned).toUInt64() & m;
    } else if (t.width() < w) {
      bits = t.ext(w).signCast(Signedness::Unsigned).toUInt64() & m;
    } else if (t.isUnsigned() && t.fitsUInt64() && t.toUInt64() <= m) {
      bits = t.toUInt64();
    } else if (t.isSigned() && t.fitsInt64() && t.toInt64() >= minSigned(w) &&
               t.toInt64() <= maxSigned(w)) {
      bits = static_cast<uint64_t>(t.toInt64()) & m;
    }
    if (!bits)
      continue;
    if (*bits <= maxH0(w))
      ts0.push_back(*bits);
    else
      ts1.push_back(*bits);
  }
  std::sort(ts0.begin(), ts0.end());
  ts0.erase(std::unique(ts0.begin(), ts0.end()), ts0.end());
  std::sort(ts1.begin(), ts1.end());
  ts1.erase(std::unique(ts1.begin(), ts1.end()), ts1.end());

  Hemisphere h0 = widenHemisphereWithThresholds(
      a.hasH0_, a.lo0_, a.hi0_, b.hasH0_, b.lo0_, b.hi0_, 0, maxH0(w), ts0,
      growthRate);
  Hemisphere h1 = widenHemisphereWithThresholds(
      a.hasH1_, a.lo1_, a.hi1_, b.hasH1_, b.lo1_, b.hi1_, minH1(w), maxH1(w),
      ts1, growthRate);
  return fromHemispheres(w, h0.has, h0.lo, h0.hi, h1.has, h1.lo, h1.hi);
}

SplitWrappedInterval SplitWrappedInterval::widenWithThresholds(
    const SplitWrappedInterval &next, const std::vector<int64_t> &thresholds,
    unsigned growthRate) const {
  if (thresholds.empty())
    return widen(next, growthRate);
  const unsigned w = std::max(width_, next.width_);
  const uint64_t m = maskForWidth(w);
  std::vector<MachineInt> mTs;
  mTs.reserve(thresholds.size());
  for (int64_t t : thresholds) {
    if (t >= minSigned(w) && t <= maxSigned(w)) {
      mTs.push_back(MachineInt::fromInt64(t, w, Signedness::Signed));
    } else if (t >= 0 && static_cast<uint64_t>(t) <= m) {
      mTs.push_back(MachineInt::fromUInt64(static_cast<uint64_t>(t), w,
                                           Signedness::Unsigned));
    }
  }
  return widenWithMachineThresholds(next, mTs, growthRate);
}

SplitWrappedInterval
SplitWrappedInterval::narrow(const SplitWrappedInterval &next) const {
  const unsigned w = std::max(width_, next.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = next.coerceWidth(w);
  if (a.isBottom() || b.isBottom())
    return bottom(w);
  if (a.isTop())
    return b;
  if (b.isTop())
    return a;
  Hemisphere h0 = narrowHemisphere(a.hasH0_, a.lo0_, a.hi0_, b.hasH0_, b.lo0_,
                                   b.hi0_, 0, maxH0(w), nullptr);
  Hemisphere h1 = narrowHemisphere(a.hasH1_, a.lo1_, a.hi1_, b.hasH1_, b.lo1_,
                                   b.hi1_, minH1(w), maxH1(w), nullptr);
  return fromHemispheres(w, h0.has, h0.lo, h0.hi, h1.has, h1.lo, h1.hi);
}

SplitWrappedInterval SplitWrappedInterval::narrowWithThresholds(
    const SplitWrappedInterval &next,
    const std::vector<int64_t> &thresholds) const {
  if (thresholds.empty())
    return narrow(next);
  const unsigned w = std::max(width_, next.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = next.coerceWidth(w);
  if (a.isBottom() || b.isBottom())
    return bottom(w);
  if (a.isTop())
    return b;
  if (b.isTop())
    return a;

  const uint64_t m = maskForWidth(w);
  std::vector<uint64_t> ts0;
  std::vector<uint64_t> ts1;
  for (int64_t t : thresholds) {
    if (t >= 0 && static_cast<uint64_t>(t) <= maxH0(w)) {
      ts0.push_back(static_cast<uint64_t>(t));
    } else if (t >= minSigned(w) && t < 0) {
      ts1.push_back(static_cast<uint64_t>(t) & m);
    } else if (t >= 0 && static_cast<uint64_t>(t) >= minH1(w) &&
               static_cast<uint64_t>(t) <= maxH1(w)) {
      ts1.push_back(static_cast<uint64_t>(t));
    }
  }
  std::sort(ts0.begin(), ts0.end());
  ts0.erase(std::unique(ts0.begin(), ts0.end()), ts0.end());
  std::sort(ts1.begin(), ts1.end());
  ts1.erase(std::unique(ts1.begin(), ts1.end()), ts1.end());

  Hemisphere h0 = narrowHemisphere(a.hasH0_, a.lo0_, a.hi0_, b.hasH0_, b.lo0_,
                                   b.hi0_, 0, maxH0(w), &ts0);
  Hemisphere h1 = narrowHemisphere(a.hasH1_, a.lo1_, a.hi1_, b.hasH1_, b.lo1_,
                                   b.hi1_, minH1(w), maxH1(w), &ts1);
  return fromHemispheres(w, h0.has, h0.lo, h0.hi, h1.has, h1.lo, h1.hi);
}

std::vector<llvm::ConstantRange>
SplitWrappedInterval::toHemisphereRanges() const {
  std::vector<llvm::ConstantRange> ranges;
  ranges.reserve(2);
  if (hasH0_) {
    ranges.push_back(llvm::ConstantRange::getNonEmpty(
        llvm::APInt(width_, lo0_), llvm::APInt(width_, hi0_) + 1));
  }
  if (hasH1_) {
    ranges.push_back(llvm::ConstantRange::getNonEmpty(
        llvm::APInt(width_, lo1_), llvm::APInt(width_, hi1_) + 1));
  }
  return ranges;
}

llvm::ConstantRange SplitWrappedInterval::toConstantRange() const {
  if (isBottom())
    return llvm::ConstantRange::getEmpty(width_);
  if (isTop())
    return llvm::ConstantRange::getFull(width_);
  if (hasH0_ && !hasH1_) {
    return llvm::ConstantRange::getNonEmpty(llvm::APInt(width_, lo0_),
                                            llvm::APInt(width_, hi0_) + 1);
  }
  if (!hasH0_ && hasH1_) {
    return llvm::ConstantRange::getNonEmpty(llvm::APInt(width_, lo1_),
                                            llvm::APInt(width_, hi1_) + 1);
  }
  // Both hemispheres present: pick the smaller covering arc.
  const uint64_t m = maskForWidth(width_);
  const __uint128_t fullCard =
      (width_ >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << width_);
  // Signed hull [lo1_, hi0_] wraps across 0.
  const __uint128_t signedCard =
      (((hi0_ + 1) & m) == lo1_)
          ? fullCard
          : (static_cast<__uint128_t>((hi0_ - lo1_) & m) + 1);
  // Unsigned hull [lo0_, hi1_] crosses the signed boundary.
  const __uint128_t unsignedCard =
      static_cast<__uint128_t>(hi1_ - lo0_) + 1;
  if (signedCard >= fullCard && unsignedCard >= fullCard)
    return llvm::ConstantRange::getFull(width_);
  if (signedCard < unsignedCard) {
    return llvm::ConstantRange::getNonEmpty(llvm::APInt(width_, lo1_),
                                            llvm::APInt(width_, hi0_) + 1);
  }
  return llvm::ConstantRange::getNonEmpty(llvm::APInt(width_, lo0_),
                                          llvm::APInt(width_, hi1_) + 1);
}

Interval SplitWrappedInterval::toSignedInterval() const {
  if (isBottom())
    return Interval::bottom();
  if (width_ == 1)
    return Interval{hasH0_ ? 0 : 1, hasH1_ ? 1 : 0, false};
  return Interval{signExtend(signedMinBits(), width_),
                  signExtend(signedMaxBits(), width_), false};
}

Interval SplitWrappedInterval::toUnsignedInterval() const {
  if (isBottom())
    return Interval::bottom();
  const uint64_t uMin = unsignedMinBits();
  const uint64_t uMax = unsignedMaxBits();
  constexpr uint64_t kMaxI64 =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  std::optional<int64_t> lo =
      (uMin <= kMaxI64) ? std::optional<int64_t>(static_cast<int64_t>(uMin))
                        : std::optional<int64_t>(
                              std::numeric_limits<int64_t>::max());
  std::optional<int64_t> hi =
      (uMax <= kMaxI64) ? std::optional<int64_t>(static_cast<int64_t>(uMax))
                        : std::nullopt;
  return Interval{lo, hi, false};
}

KnownBitsValue SplitWrappedInterval::toKnownBits() const {
  if (isBottom())
    return KnownBitsValue::bottom(width_);
  if (isTop())
    return KnownBitsValue::top(width_);
  KnownBitsValue res = KnownBitsValue::bottom(width_);
  for (const llvm::ConstantRange &r : toHemisphereRanges())
    res = res.join(KnownBitsValue::fromConstantRange(r));
  return res;
}

SplitWrappedInterval SplitWrappedInterval::binary(
    unsigned opcode, const SplitWrappedInterval &other,
    unsigned noWrapFlags) const {
  const unsigned w = std::max(width_, other.width_);
  const unsigned knownFlags = llvm::OverflowingBinaryOperator::NoSignedWrap |
                              llvm::OverflowingBinaryOperator::NoUnsignedWrap;
  if ((noWrapFlags & ~knownFlags) ||
      (noWrapFlags && opcode != llvm::Instruction::Add &&
       opcode != llvm::Instruction::Sub && opcode != llvm::Instruction::Mul &&
       opcode != llvm::Instruction::Shl))
    throw std::invalid_argument("Invalid split-wrapped arithmetic flags");

  const SplitWrappedInterval lhs = coerceWidth(w);
  const SplitWrappedInterval rhs = other.coerceWidth(w);
  if (lhs.isBottom() || rhs.isBottom())
    return bottom(w);

  if (lhs.isTop() && rhs.isTop() && noWrapFlags == 0 &&
      opcode != llvm::Instruction::SDiv && opcode != llvm::Instruction::UDiv &&
      opcode != llvm::Instruction::SRem && opcode != llvm::Instruction::URem)
    return top(w);

  const uint64_t m = maskForWidth(w);
  if (lhs.isSingleton() && rhs.isSingleton()) {
    const uint64_t a = lhs.singletonBits();
    const uint64_t b = rhs.singletonBits();
    auto checkWrapFlags = [&](__int128 sVal, __uint128_t uVal) -> bool {
      if ((noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap) != 0) {
        if (sVal < minSigned(w) || sVal > maxSigned(w))
          return false;
      }
      if ((noWrapFlags & llvm::OverflowingBinaryOperator::NoUnsignedWrap) != 0) {
        if (uVal > m)
          return false;
      }
      return true;
    };
    switch (opcode) {
    case llvm::Instruction::Add: {
      if (noWrapFlags &&
          !checkWrapFlags(static_cast<__int128>(signExtend(a, w)) +
                              signExtend(b, w),
                          static_cast<__uint128_t>(a) + b))
        return bottom(w);
      return point((a + b) & m, w);
    }
    case llvm::Instruction::Sub: {
      if (noWrapFlags &&
          !checkWrapFlags(static_cast<__int128>(signExtend(a, w)) -
                              signExtend(b, w),
                          (a < b) ? (static_cast<__uint128_t>(m) + 1)
                                  : static_cast<__uint128_t>(a - b)))
        return bottom(w);
      return point((a - b) & m, w);
    }
    case llvm::Instruction::Mul: {
      if (noWrapFlags) {
        const __int128 sa = signExtend(a, w);
        const __int128 sb = signExtend(b, w);
        if (!checkWrapFlags(sa * sb, static_cast<__uint128_t>(a) * b))
          return bottom(w);
      }
      return point((a * b) & m, w);
    }
    case llvm::Instruction::And:
      return point(a & b, w);
    case llvm::Instruction::Or:
      return point(a | b, w);
    case llvm::Instruction::Xor:
      return point(a ^ b, w);
    case llvm::Instruction::Shl: {
      if (b >= w)
        return bottom(w);
      if (noWrapFlags && b > 0) {
        if ((noWrapFlags & llvm::OverflowingBinaryOperator::NoUnsignedWrap) &&
            (a >> (w - b)) != 0)
          return bottom(w);
        if (noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap) {
          const int64_t sa = signExtend(a, w);
          const int64_t shifted = signExtend((a << b) & m, w);
          if ((shifted >> b) != sa)
            return bottom(w);
        }
      }
      return point((a << b) & m, w);
    }
    case llvm::Instruction::LShr:
      return (b >= w) ? bottom(w) : point(a >> b, w);
    case llvm::Instruction::AShr:
      return (b >= w)
                 ? bottom(w)
                 : point(static_cast<uint64_t>(signExtend(a, w) >> b) & m, w);
    default:
      break;
    }
  }

  if (noWrapFlags == 0) {
    if (rhs.isSingleton()) {
      const uint64_t c = rhs.singletonBits();
      if (opcode == llvm::Instruction::And) {
        if (c == 0)
          return point(0, w);
        if (c == m)
          return lhs;
        if ((c & (c + 1)) == 0) {
          SplitWrappedInterval acc = bottom(w);
          auto applyMaskSeg = [&](uint64_t lo, uint64_t hi) {
            if ((lo & ~c) == (hi & ~c))
              acc = acc.join(fromUnsignedRange(lo & c, hi & c, w));
            else
              acc = acc.join(fromUnsignedRange(0, c, w));
          };
          if (lhs.hasH0_)
            applyMaskSeg(lhs.lo0_, lhs.hi0_);
          if (lhs.hasH1_)
            applyMaskSeg(lhs.lo1_, lhs.hi1_);
          return acc;
        }
      } else if (opcode == llvm::Instruction::Or) {
        if (c == 0)
          return lhs;
        if (c == m)
          return point(m, w);
      } else if (opcode == llvm::Instruction::Xor) {
        if (c == 0)
          return lhs;
        if (c == m)
          return lhs.bitNot();
      } else if (opcode == llvm::Instruction::Mul) {
        if (c == 0)
          return point(0, w);
        if (c == 1)
          return lhs;
      } else if (opcode == llvm::Instruction::LShr) {
        if (c >= w)
          return bottom(w);
        SplitWrappedInterval acc = bottom(w);
        if (lhs.hasH0_)
          acc = acc.join(fromUnsignedRange(lhs.lo0_ >> c, lhs.hi0_ >> c, w));
        if (lhs.hasH1_)
          acc = acc.join(fromUnsignedRange(lhs.lo1_ >> c, lhs.hi1_ >> c, w));
        return acc;
      } else if (opcode == llvm::Instruction::AShr) {
        if (c >= w)
          return bottom(w);
        SplitWrappedInterval acc = bottom(w);
        if (lhs.hasH0_)
          acc = acc.join(fromUnsignedRange(lhs.lo0_ >> c, lhs.hi0_ >> c, w));
        if (lhs.hasH1_) {
          const int64_t sLo = signExtend(lhs.lo1_, w) >> c;
          const int64_t sHi = signExtend(lhs.hi1_, w) >> c;
          acc = acc.join(fromSignedRange(sLo, sHi, w));
        }
        return acc;
      } else if (opcode == llvm::Instruction::Shl && c == 0) {
        return lhs;
      }
    } else if (lhs.isSingleton()) {
      const uint64_t c = lhs.singletonBits();
      if (opcode == llvm::Instruction::And) {
        if (c == 0)
          return point(0, w);
        if (c == m)
          return rhs;
      } else if (opcode == llvm::Instruction::Or) {
        if (c == 0)
          return rhs;
        if (c == m)
          return point(m, w);
      } else if (opcode == llvm::Instruction::Xor) {
        if (c == 0)
          return rhs;
        if (c == m)
          return rhs.bitNot();
      } else if (opcode == llvm::Instruction::Mul) {
        if (c == 0)
          return point(0, w);
        if (c == 1)
          return rhs;
      }
    }
    if ((opcode == llvm::Instruction::LShr ||
         opcode == llvm::Instruction::AShr) &&
        !rhs.hasH1_ && rhs.hasH0_ && rhs.hi0_ < w) {
      const uint64_t rLo = rhs.lo0_;
      const uint64_t rHi = rhs.hi0_;
      SplitWrappedInterval acc = bottom(w);
      if (opcode == llvm::Instruction::LShr) {
        if (lhs.hasH0_)
          acc = acc.join(fromUnsignedRange(lhs.lo0_ >> rHi, lhs.hi0_ >> rLo, w));
        if (lhs.hasH1_)
          acc = acc.join(fromUnsignedRange(lhs.lo1_ >> rHi, lhs.hi1_ >> rLo, w));
      } else {
        if (lhs.hasH0_)
          acc = acc.join(fromUnsignedRange(lhs.lo0_ >> rHi, lhs.hi0_ >> rLo, w));
        if (lhs.hasH1_) {
          const int64_t sLo = signExtend(lhs.lo1_, w) >> rLo;
          const int64_t sHi = signExtend(lhs.hi1_, w) >> rHi;
          acc = acc.join(fromSignedRange(sLo, sHi, w));
        }
      }
      return acc;
    }
  }

  if (opcode == llvm::Instruction::Add || opcode == llvm::Instruction::Sub) {
    const __uint128_t cap =
        (w >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << w);
    llvm::SmallVector<std::pair<uint64_t, uint64_t>, 2> aSegs, bSegs;
    if (lhs.hasH0_)
      aSegs.emplace_back(lhs.lo0_, lhs.hi0_);
    if (lhs.hasH1_)
      aSegs.emplace_back(lhs.lo1_, lhs.hi1_);
    if (rhs.hasH0_)
      bSegs.emplace_back(rhs.lo0_, rhs.hi0_);
    if (rhs.hasH1_)
      bSegs.emplace_back(rhs.lo1_, rhs.hi1_);

    SplitWrappedInterval acc = bottom(w);
    const uint64_t h1Max = maxH1(w);
    const bool hasNSW =
        (noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap) != 0;
    const bool hasNUW =
        (noWrapFlags & llvm::OverflowingBinaryOperator::NoUnsignedWrap) != 0;
    const __int128 sMinDom = minSigned(w);
    const __int128 sMaxDom = maxSigned(w);

    for (const auto &segA : aSegs) {
      const __uint128_t spanA = segA.second - segA.first;
      for (const auto &segB : bSegs) {
        if (noWrapFlags == 0) {
          const __uint128_t spanB = segB.second - segB.first;
          if (spanA + spanB >= cap - 1)
            return top(w);
          uint64_t resLo = 0;
          uint64_t resHi = 0;
          if (opcode == llvm::Instruction::Add) {
            resLo = static_cast<uint64_t>(
                (static_cast<__uint128_t>(segA.first) + segB.first) & m);
            resHi = static_cast<uint64_t>(
                (static_cast<__uint128_t>(segA.second) + segB.second) & m);
          } else {
            resLo = static_cast<uint64_t>(
                (static_cast<__uint128_t>(segA.first) - segB.second) & m);
            resHi = static_cast<uint64_t>(
                (static_cast<__uint128_t>(segA.second) - segB.first) & m);
          }
          if (resLo <= resHi) {
            acc = acc.join(fromUnsignedRange(resLo, resHi, w));
          } else {
            acc = acc.join(fromUnsignedRange(resLo, h1Max, w))
                      .join(fromUnsignedRange(0, resHi, w));
          }
        } else {
          SplitWrappedInterval pairRes = top(w);
          if (hasNSW) {
            const __int128 sLoA = signExtend(segA.first, w);
            const __int128 sHiA = signExtend(segA.second, w);
            const __int128 sLoB = signExtend(segB.first, w);
            const __int128 sHiB = signExtend(segB.second, w);
            const __int128 rawLo = (opcode == llvm::Instruction::Add)
                                       ? (sLoA + sLoB)
                                       : (sLoA - sHiB);
            const __int128 rawHi = (opcode == llvm::Instruction::Add)
                                       ? (sHiA + sHiB)
                                       : (sHiA - sLoB);
            const __int128 cLo = std::max(rawLo, sMinDom);
            const __int128 cHi = std::min(rawHi, sMaxDom);
            if (cLo > cHi)
              continue;
            pairRes = fromSignedRange(static_cast<int64_t>(cLo),
                                      static_cast<int64_t>(cHi), w);
          }
          if (hasNUW) {
            __int128 cLo = 0;
            __int128 cHi = -1;
            if (opcode == llvm::Instruction::Add) {
              const __uint128_t uLo =
                  static_cast<__uint128_t>(segA.first) + segB.first;
              const __uint128_t uHi =
                  static_cast<__uint128_t>(segA.second) + segB.second;
              if (uLo > m)
                continue;
              cLo = static_cast<__int128>(uLo);
              cHi = static_cast<__int128>(std::min<__uint128_t>(uHi, m));
            } else {
              if (segA.second < segB.first)
                continue;
              cLo = (segA.first > segB.second)
                        ? static_cast<__int128>(segA.first - segB.second)
                        : 0;
              cHi = static_cast<__int128>(segA.second - segB.first);
            }
            const SplitWrappedInterval uRes = fromUnsignedRange(
                static_cast<uint64_t>(cLo), static_cast<uint64_t>(cHi), w);
            pairRes = hasNSW ? pairRes.meet(uRes) : uRes;
            if (pairRes.isBottom())
              continue;
          }
          acc = acc.join(pairRes);
        }
        if (acc.isTop())
          return acc;
      }
    }
    return acc;
  }

  const auto op = static_cast<llvm::Instruction::BinaryOps>(opcode);
  llvm::SmallVector<llvm::ConstantRange, 2> lhsRanges, rhsRanges;
  if (lhs.hasH0_)
    lhsRanges.push_back(llvm::ConstantRange::getNonEmpty(
        llvm::APInt(w, lhs.lo0_), llvm::APInt(w, lhs.hi0_) + 1));
  if (lhs.hasH1_)
    lhsRanges.push_back(llvm::ConstantRange::getNonEmpty(
        llvm::APInt(w, lhs.lo1_), llvm::APInt(w, lhs.hi1_) + 1));
  if (rhs.hasH0_)
    rhsRanges.push_back(llvm::ConstantRange::getNonEmpty(
        llvm::APInt(w, rhs.lo0_), llvm::APInt(w, rhs.hi0_) + 1));
  if (rhs.hasH1_)
    rhsRanges.push_back(llvm::ConstantRange::getNonEmpty(
        llvm::APInt(w, rhs.lo1_), llvm::APInt(w, rhs.hi1_) + 1));
  SplitWrappedInterval acc = bottom(w);
  for (const llvm::ConstantRange &rA : lhsRanges) {
    for (const llvm::ConstantRange &rB : rhsRanges) {
      const llvm::ConstantRange res =
          noWrapFlags ? rA.overflowingBinaryOp(op, rB, noWrapFlags)
                      : rA.binaryOp(op, rB);
      if (!res.isEmptySet())
        acc = acc.join(fromConstantRange(res));
      if (acc.isTop())
        return acc;
    }
  }
  return acc;
}

SplitWrappedInterval SplitWrappedInterval::add(const SplitWrappedInterval &o,
                                               unsigned noWrapFlags) const {
  return binary(llvm::Instruction::Add, o, noWrapFlags);
}
SplitWrappedInterval SplitWrappedInterval::sub(const SplitWrappedInterval &o,
                                               unsigned noWrapFlags) const {
  return binary(llvm::Instruction::Sub, o, noWrapFlags);
}
SplitWrappedInterval SplitWrappedInterval::mul(const SplitWrappedInterval &o,
                                               unsigned noWrapFlags) const {
  return binary(llvm::Instruction::Mul, o, noWrapFlags);
}
SplitWrappedInterval SplitWrappedInterval::sdiv(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::SDiv, o);
}
SplitWrappedInterval SplitWrappedInterval::udiv(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::UDiv, o);
}
SplitWrappedInterval SplitWrappedInterval::srem(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::SRem, o);
}
SplitWrappedInterval SplitWrappedInterval::urem(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::URem, o);
}
SplitWrappedInterval SplitWrappedInterval::shl(const SplitWrappedInterval &o,
                                               unsigned noWrapFlags) const {
  return binary(llvm::Instruction::Shl, o, noWrapFlags);
}
SplitWrappedInterval SplitWrappedInterval::lshr(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::LShr, o);
}
SplitWrappedInterval SplitWrappedInterval::ashr(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::AShr, o);
}
SplitWrappedInterval SplitWrappedInterval::bitAnd(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::And, o);
}
SplitWrappedInterval SplitWrappedInterval::bitOr(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::Or, o);
}
SplitWrappedInterval SplitWrappedInterval::bitXor(const SplitWrappedInterval &o) const {
  return binary(llvm::Instruction::Xor, o);
}
SplitWrappedInterval SplitWrappedInterval::negate() const {
  if (isBottom() || isTop())
    return *this;
  return point(0, width_).sub(*this);
}
SplitWrappedInterval SplitWrappedInterval::bitNot() const {
  if (isBottom() || isTop())
    return *this;
  const uint64_t m = maskForWidth(width_);
  // Bitwise NOT flips MSB, swapping H0 and H1 while reversing order inside
  // each hemisphere.
  const bool newH0 = hasH1_;
  const uint64_t newLo0 = newH0 ? ((~hi1_) & m) : 0;
  const uint64_t newHi0 = newH0 ? ((~lo1_) & m) : 0;
  const bool newH1 = hasH0_;
  const uint64_t newLo1 = newH1 ? ((~hi0_) & m) : 0;
  const uint64_t newHi1 = newH1 ? ((~lo0_) & m) : 0;
  return fromHemispheres(width_, newH0, newLo0, newHi0, newH1, newLo1, newHi1);
}

SplitWrappedInterval SplitWrappedInterval::truncTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW == width_)
    return *this;
  if (dstW > width_)
    return top(dstW);
  SplitWrappedInterval acc = bottom(dstW);
  for (const llvm::ConstantRange &r : toHemisphereRanges()) {
    acc = acc.join(fromConstantRange(r.truncate(dstW)));
    if (acc.isTop())
      return acc;
  }
  return acc;
}

SplitWrappedInterval SplitWrappedInterval::zextTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW <= width_)
    return truncTo(dstW);
  // All values fit in H0 of dstW because dstW > width_.
  const uint64_t uMin = unsignedMinBits();
  const uint64_t uMax = unsignedMaxBits();
  return fromHemispheres(dstW, true, uMin, uMax, false, 0, 0);
}

SplitWrappedInterval SplitWrappedInterval::sextTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW <= width_)
    return truncTo(dstW);
  const uint64_t dm = maskForWidth(dstW);
  bool newH0 = hasH0_;
  uint64_t newLo0 = lo0_;
  uint64_t newHi0 = hi0_;
  bool newH1 = hasH1_;
  uint64_t newLo1 =
      hasH1_ ? (static_cast<uint64_t>(signExtend(lo1_, width_)) & dm) : 0;
  uint64_t newHi1 =
      hasH1_ ? (static_cast<uint64_t>(signExtend(hi1_, width_)) & dm) : 0;
  return fromHemispheres(dstW, newH0, newLo0, newHi0, newH1, newLo1, newHi1);
}

SplitWrappedInterval SplitWrappedInterval::excludePoint(uint64_t v) const {
  if (isBottom())
    return *this;
  v &= maskForWidth(width_);
  bool h0 = hasH0_;
  uint64_t l0 = lo0_, u0 = hi0_;
  bool h1 = hasH1_;
  uint64_t l1 = lo1_, u1 = hi1_;
  if (h0 && v >= l0 && v <= u0) {
    if (l0 == u0)
      h0 = false;
    else if (v == l0)
      ++l0;
    else if (v == u0)
      --u0;
  }
  if (h1 && v >= l1 && v <= u1) {
    if (l1 == u1)
      h1 = false;
    else if (v == l1)
      ++l1;
    else if (v == u1)
      --u1;
  }
  return fromHemispheres(width_, h0, l0, u0, h1, l1, u1);
}

std::optional<bool>
SplitWrappedInterval::evaluatePredicate(llvm::CmpInst::Predicate pred,
                                        const SplitWrappedInterval &rhs) const {
  if (isBottom() || rhs.isBottom())
    return std::nullopt;
  const unsigned w = std::max(width_, rhs.width_);
  const SplitWrappedInterval a = coerceWidth(w);
  const SplitWrappedInterval b = rhs.coerceWidth(w);
  auto [tL, tR] = refineComparison(pred, a, b);
  auto [fL, fR] =
      refineComparison(llvm::CmpInst::getInversePredicate(pred), a, b);
  const bool canBeTrue = !tL.isBottom() && !tR.isBottom();
  const bool canBeFalse = !fL.isBottom() && !fR.isBottom();
  if (canBeTrue && !canBeFalse)
    return true;
  if (!canBeTrue && canBeFalse)
    return false;
  return std::nullopt;
}

std::pair<SplitWrappedInterval, SplitWrappedInterval>
SplitWrappedInterval::refineComparison(llvm::CmpInst::Predicate pred,
                                       const SplitWrappedInterval &lhsIn,
                                       const SplitWrappedInterval &rhsIn) {
  const unsigned w = std::max(lhsIn.width_, rhsIn.width_);
  const SplitWrappedInterval lhs = lhsIn.coerceWidth(w);
  const SplitWrappedInterval rhs = rhsIn.coerceWidth(w);
  if (lhs.isBottom() || rhs.isBottom())
    return {bottom(w), bottom(w)};

  const uint64_t m = maskForWidth(w);
  switch (pred) {
  case llvm::CmpInst::ICMP_EQ: {
    SplitWrappedInterval met = lhs.meet(rhs);
    return {met, met};
  }
  case llvm::CmpInst::ICMP_NE: {
    SplitWrappedInterval outL = lhs;
    SplitWrappedInterval outR = rhs;
    if (rhs.isSingleton())
      outL = outL.excludePoint(rhs.singletonBits());
    if (lhs.isSingleton())
      outR = outR.excludePoint(lhs.singletonBits());
    if (outL.isBottom() || outR.isBottom())
      return {bottom(w), bottom(w)};
    return {outL, outR};
  }
  case llvm::CmpInst::ICMP_SLE: {
    SplitWrappedInterval outL = lhs.meet(signedLowerHalfLine(rhs.signedMaxBits(), w));
    SplitWrappedInterval outR = rhs.meet(signedUpperHalfLine(lhs.signedMinBits(), w));
    if (outL.isBottom() || outR.isBottom())
      return {bottom(w), bottom(w)};
    return {outL, outR};
  }
  case llvm::CmpInst::ICMP_SLT: {
    const uint64_t rMax = rhs.signedMaxBits();
    const uint64_t lMin = lhs.signedMinBits();
    if (rMax == minH1(w) || lMin == maxH0(w))
      return {bottom(w), bottom(w)};
    SplitWrappedInterval outL =
        lhs.meet(signedLowerHalfLine((rMax - 1) & m, w));
    SplitWrappedInterval outR =
        rhs.meet(signedUpperHalfLine((lMin + 1) & m, w));
    if (outL.isBottom() || outR.isBottom())
      return {bottom(w), bottom(w)};
    return {outL, outR};
  }
  case llvm::CmpInst::ICMP_SGE: {
    auto [r, l] = refineComparison(llvm::CmpInst::ICMP_SLE, rhs, lhs);
    return {l, r};
  }
  case llvm::CmpInst::ICMP_SGT: {
    auto [r, l] = refineComparison(llvm::CmpInst::ICMP_SLT, rhs, lhs);
    return {l, r};
  }
  case llvm::CmpInst::ICMP_ULE: {
    SplitWrappedInterval outL =
        lhs.meet(unsignedLowerHalfLine(rhs.unsignedMaxBits(), w));
    SplitWrappedInterval outR =
        rhs.meet(unsignedUpperHalfLine(lhs.unsignedMinBits(), w));
    if (outL.isBottom() || outR.isBottom())
      return {bottom(w), bottom(w)};
    return {outL, outR};
  }
  case llvm::CmpInst::ICMP_ULT: {
    const uint64_t rMax = rhs.unsignedMaxBits();
    const uint64_t lMin = lhs.unsignedMinBits();
    if (rMax == 0 || lMin == maxH1(w))
      return {bottom(w), bottom(w)};
    SplitWrappedInterval outL = lhs.meet(unsignedLowerHalfLine(rMax - 1, w));
    SplitWrappedInterval outR = rhs.meet(unsignedUpperHalfLine(lMin + 1, w));
    if (outL.isBottom() || outR.isBottom())
      return {bottom(w), bottom(w)};
    return {outL, outR};
  }
  case llvm::CmpInst::ICMP_UGE: {
    auto [r, l] = refineComparison(llvm::CmpInst::ICMP_ULE, rhs, lhs);
    return {l, r};
  }
  case llvm::CmpInst::ICMP_UGT: {
    auto [r, l] = refineComparison(llvm::CmpInst::ICMP_ULT, rhs, lhs);
    return {l, r};
  }
  default:
    return {lhs, rhs};
  }
}

bool SplitWrappedInterval::reduceWithKnownBits(SplitWrappedInterval &sw,
                                               KnownBitsValue &kb) {
  if (sw.isBottom() || kb.isBottom()) {
    const bool changed = !sw.isBottom() || !kb.isBottom();
    const unsigned w =
        kb.bitWidth() <= 64 ? clampWidth(kb.bitWidth()) : sw.width();
    sw = bottom(w);
    kb = KnownBitsValue::bottom(kb.bitWidth());
    return changed;
  }
  if (sw.isTop() && kb.isTop())
    return false;
  if (kb.bitWidth() > 64)
    return false;

  const unsigned w = sw.isTop() ? clampWidth(kb.bitWidth()) : sw.width();
  if (sw.isTop() && kb.isTop())
    return false;
  if (sw.isTop())
    sw = top(w);
  if (kb.isTop())
    kb = KnownBitsValue::top(w);
  if (sw.width() != kb.bitWidth())
    return false;

  const uint64_t widthMask = maskForWidth(w);
  const uint64_t signBit = uint64_t{1} << (w - 1);
  const uint64_t origZ = kb.zeroWord64() & widthMask;
  const uint64_t origO = kb.oneWord64() & widthMask;
  if (origZ == 0 && origO == 0 && sw.hasH0_ && sw.hasH1_)
    return false;
  if (sw.isSingleton() && (origZ | origO) == widthMask &&
      origO == sw.singletonBits())
    return false;

  const SplitWrappedInterval origSW = sw;

  bool hasH0 = sw.hasH0_ && ((origO & signBit) == 0);
  uint64_t lo0 = sw.lo0_, hi0 = sw.hi0_;
  uint64_t hz0 = origZ | signBit;
  uint64_t ho0 = origO;

  bool hasH1 = sw.hasH1_ && ((origZ & signBit) == 0);
  uint64_t lo1 = sw.lo1_, hi1 = sw.hi1_;
  uint64_t hz1 = origZ;
  uint64_t ho1 = origO | signBit;

  auto reduceOneHemisphere = [&](bool &hasH, uint64_t &lo, uint64_t &hi,
                                 uint64_t &hz, uint64_t &ho) {
    if (!hasH || (hz & ho) != 0) {
      hasH = false;
      return;
    }
    for (unsigned round = 0; round < 2; ++round) {
      uint64_t targetLo = lo;
      if (((lo & hz) | ((~lo) & ho)) != 0) {
        const auto newLo = minMatchGE(lo, hz, ho, w);
        if (!newLo) {
          hasH = false;
          return;
        }
        targetLo = *newLo;
      }
      uint64_t targetHi = hi;
      if (((hi & hz) | ((~hi) & ho)) != 0) {
        const auto newHi = maxMatchLE(hi, hz, ho, w);
        if (!newHi) {
          hasH = false;
          return;
        }
        targetHi = *newHi;
      }
      if (targetLo > targetHi) {
        hasH = false;
        return;
      }
      const bool boundsChanged = (targetLo != lo || targetHi != hi);
      lo = targetLo;
      hi = targetHi;

      const uint64_t diff = lo ^ hi;
      uint64_t commonMask;
      if (diff == 0) {
        commonMask = widthMask;
      } else {
        const unsigned varyingLowBits = 64u - llvm::countLeadingZeros(diff);
        commonMask = (varyingLowBits >= w)
                         ? uint64_t{0}
                         : ((~uint64_t{0} << varyingLowBits) & widthMask);
      }
      const uint64_t nextZ = hz | ((~lo) & commonMask);
      const uint64_t nextO = ho | (lo & commonMask);
      if ((nextZ & nextO) != 0) {
        hasH = false;
        return;
      }
      const bool bitsChanged = (nextZ != hz || nextO != ho);
      hz = nextZ;
      ho = nextO;
      if (!boundsChanged && !bitsChanged)
        break;
    }
  };

  reduceOneHemisphere(hasH0, lo0, hi0, hz0, ho0);
  reduceOneHemisphere(hasH1, lo1, hi1, hz1, ho1);

  if (!hasH0 && !hasH1) {
    sw = bottom(w);
    kb = KnownBitsValue::bottom(w);
    return true;
  }

  sw = fromHemispheres(w, hasH0, lo0, hi0, hasH1, lo1, hi1);
  const uint64_t outZ = (hasH0 && hasH1) ? (hz0 & hz1) : (hasH0 ? hz0 : hz1);
  const uint64_t outO = (hasH0 && hasH1) ? (ho0 & ho1) : (hasH0 ? ho0 : ho1);
  if (sw.isBottom() || (outZ & outO) != 0) {
    sw = bottom(w);
    kb = KnownBitsValue::bottom(w);
    return true;
  }
  const bool kbChanged = (outZ != origZ || outO != origO);
  if (kbChanged)
    kb = KnownBitsValue::fromWordsKnownValid(w, outZ, outO);
  return kbChanged || (sw != origSW);
}

SplitWrappedInterval
SplitWrappedInterval::reduceWithCongruence(const Congruence &c) const {
  if (isBottom() || c.isBottom())
    return bottom(width_);
  if (c.isTop())
    return *this;

  const uint64_t m = maskForWidth(width_);
  bool newH0 = false;
  uint64_t newLo0 = 0, newHi0 = 0;
  if (hasH0_) {
    const Interval h0Iv{static_cast<int64_t>(lo0_), static_cast<int64_t>(hi0_),
                        false};
    const Interval ref0 = c.refineInterval(h0Iv);
    if (!ref0.isBottom() && ref0.lo && ref0.hi && *ref0.lo >= 0 &&
        static_cast<uint64_t>(*ref0.hi) <= maxH0(width_)) {
      newH0 = true;
      newLo0 = static_cast<uint64_t>(*ref0.lo);
      newHi0 = static_cast<uint64_t>(*ref0.hi);
    }
  }

  bool newH1 = false;
  uint64_t newLo1 = 0, newHi1 = 0;
  if (hasH1_) {
    if (width_ == 1) {
      // Congruence for i1 uses 0/1 or signed -1; accept if either 1 or -1 is
      // congruent.
      if (c.contains(1) || c.contains(-1)) {
        newH1 = true;
        newLo1 = 1;
        newHi1 = 1;
      }
    } else {
      const Interval h1Iv{signExtend(lo1_, width_), signExtend(hi1_, width_),
                          false};
      const Interval ref1 = c.refineInterval(h1Iv);
      if (!ref1.isBottom() && ref1.lo && ref1.hi && *ref1.lo >= minSigned(width_) &&
          *ref1.hi < 0) {
        newH1 = true;
        newLo1 = static_cast<uint64_t>(*ref1.lo) & m;
        newHi1 = static_cast<uint64_t>(*ref1.hi) & m;
      }
    }
  }
  return fromHemispheres(width_, newH0, newLo0, newHi0, newH1, newLo1, newHi1);
}

void SplitWrappedInterval::print(llvm::raw_ostream &out) const {
  if (isBottom()) {
    out << "bottom";
    return;
  }
  if (isTop()) {
    out << "top_i" << width_;
    return;
  }
  out << "{";
  if (hasH0_)
    out << "H0:[" << lo0_ << ", " << hi0_ << "]";
  if (hasH0_ && hasH1_)
    out << ", ";
  if (hasH1_)
    out << "H1:[" << lo1_ << ", " << hi1_ << "]";
  out << "}_i" << width_;
}

//===----------------------------------------------------------------------===//
// SplitWrappedIntervalDomain helpers & LLVM IR transfer
//===----------------------------------------------------------------------===//

namespace {

unsigned swBitWidth(const llvm::Value *V) {
  if (V && V->getType()->isIntegerTy())
    return std::max(1u, std::min(64u, V->getType()->getIntegerBitWidth()));
  return 64;
}

SplitWrappedInterval getSplitWrapped(const SplitWrappedIntervalState &state,
                                     const llvm::Value *V) {
  if (!V)
    return SplitWrappedInterval::top(64);
  const unsigned w = swBitWidth(V);
  if (state.isBottom())
    return SplitWrappedInterval::bottom(w);
  if (auto opt = state.get(V)) {
    if (opt->width() == w)
      return *opt;
  }
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (CI->getBitWidth() >= 1 && CI->getBitWidth() <= 64)
      return SplitWrappedInterval::point(CI->getZExtValue(), CI->getBitWidth());
    return SplitWrappedInterval::top(64);
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return SplitWrappedInterval::point(0, 64);
  }
  return SplitWrappedInterval::top(w);
}

Interval getSWSignedInterval(const SplitWrappedIntervalState &state,
                             const llvm::Value *V) {
  if (!V)
    return Interval::top();
  if (state.isBottom())
    return Interval::bottom();
  if (V->getType()->isIntegerTy() && V->getType()->getIntegerBitWidth() > 64)
    return Interval::top();
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (CI->getBitWidth() > 64)
      return Interval::top();
    if (CI->getBitWidth() == 1)
      return Interval::point(CI->isZero() ? 0 : 1);
    return Interval::point(CI->getSExtValue());
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return Interval::point(0);
  }
  if (auto opt = state.get(V))
    return opt->toSignedInterval();
  return Interval::top();
}

bool isSWFunctionLocalValue(const llvm::Function *F, const llvm::Value *V) {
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

PointerAbstractValue
resolveSWPointerValue(const SplitWrappedIntervalState &state,
                      const llvm::Value *V, const HeapRegionOracle *oracle,
                      const llvm::DataLayout *dl, const llvm::Function *F) {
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
  if (auto opt = state.getPointer(V))
    return *opt;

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
    p.mayBeNull =
        !(Arg->hasNonNullAttr() || Arg->getDereferenceableBytes() > 0);
    const uint64_t deref = Arg->getDereferenceableBytes();
    if (deref > 0 &&
        deref <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      p.offset = Interval::point(0);
      p.allocBytes = Interval{static_cast<int64_t>(deref), std::nullopt, false};
    }
    return p;
  }
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast)
      return resolveSWPointerValue(state, CE->getOperand(0), oracle, dl, F);
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base = resolveSWPointerValue(
          state, GEP->getPointerOperand(), oracle, dl, F);
      if (base.isBottom())
        return base;
      const Interval delta =
          computeGepByteDelta(*GEP, *dl, [&](const llvm::Value *idx) {
            return getSWSignedInterval(state, idx);
          });
      return addPointerOffset(base, delta, GEP->isInBounds());
    }
  }
  return PointerAbstractValue::top();
}

void foldSWRecencyForRegion(SplitWrappedIntervalState &state,
                            uint32_t summaryId, uint32_t recentId) {
  if (summaryId == 0 || recentId == 0 || summaryId == recentId)
    return;
  const bool recentWasZeroInit =
      state.zeroInitRegionsRead().count(recentId) != 0;
  if (!state.regionMemoryRead().empty())
    state.regionMemory().foldRecentToSummary(recentId, summaryId);
  if (!state.pointerRegionMemoryRead().empty())
    state.pointerRegionMemory().foldRecentToSummary(recentId, summaryId);
  if (!recentWasZeroInit)
    state.eraseZeroInitRegion(summaryId);
  state.eraseZeroInitRegion(recentId);
  if (!state.pointers().empty()) {
    llvm::SmallVector<std::pair<const llvm::Value *, PointerAbstractValue>, 8>
        ptrUpdates;
    for (const auto &kv : state.pointers()) {
      PointerAbstractValue copy = kv.second;
      copy.replaceRegionId(recentId, summaryId);
      if (copy != kv.second)
        ptrUpdates.emplace_back(kv.first, std::move(copy));
    }
    for (auto &u : ptrUpdates)
      state.setPointer(u.first, std::move(u.second));
  }
  if (!state.pointerRegionMemoryRead().empty()) {
    state.pointerRegionMemory().transformValues([&](PointerAbstractValue &pv) {
      pv.replaceRegionId(recentId, summaryId);
    });
  }
}

SplitWrappedInterval splitWrappedFromSignedInterval(const Interval &iv,
                                                    unsigned bw) {
  if (iv.isBottom())
    return SplitWrappedInterval::bottom(bw);
  if (iv.isTop())
    return SplitWrappedInterval::top(bw);
  if (bw == 1) {
    if (iv.lo && *iv.lo >= 0 && *iv.lo <= 1) {
      const int64_t hi = iv.hi ? std::min(*iv.hi, int64_t{1}) : int64_t{1};
      if (*iv.lo == 0 && hi == 0)
        return SplitWrappedInterval::point(0, 1);
      if (*iv.lo == 1 && hi == 1)
        return SplitWrappedInterval::point(1, 1);
    }
    return SplitWrappedInterval::top(1);
  }
  const int64_t lo = iv.lo
                         ? std::max(*iv.lo, SplitWrappedInterval::minSigned(bw))
                         : SplitWrappedInterval::minSigned(bw);
  const int64_t hi = iv.hi
                         ? std::min(*iv.hi, SplitWrappedInterval::maxSigned(bw))
                         : SplitWrappedInterval::maxSigned(bw);
  if (lo > hi)
    return SplitWrappedInterval::bottom(bw);
  return SplitWrappedInterval::fromSignedRange(lo, hi, bw);
}

void tightenSWOperand(SplitWrappedIntervalState &state, const llvm::Value *v,
                      const SplitWrappedInterval &req,
                      const llvm::BasicBlock *guardBlock = nullptr,
                      unsigned depth = 0) {
  if (state.isBottom() || !v || depth >= 6)
    return;
  if (!v->getType()->isIntegerTy() || v->getType()->getIntegerBitWidth() > 64)
    return;
  const SplitWrappedInterval cur = getSplitWrapped(state, v);
  const SplitWrappedInterval met = cur.meet(req);
  if (met.isBottom()) {
    state.setBottom(true);
    return;
  }
  if (llvm::isa<llvm::Constant>(v))
    return;
  if (met != cur)
    state.set(v, met);

  // Lightweight backward propagation through affine add/sub/casts is sound
  // ONLY when `v` is defined in the same basic block as the guard (`guardBlock`),
  // guaranteeing no intervening loop-header PHI overwrote `v`'s operands!
  const auto *inst = llvm::dyn_cast<llvm::Instruction>(v);
  if (!guardBlock || !inst || inst->getParent() != guardBlock)
    return;

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(v)) {
    const llvm::Value *op0 = BO->getOperand(0);
    const llvm::Value *op1 = BO->getOperand(1);
    const SplitWrappedInterval l = getSplitWrapped(state, op0);
    const SplitWrappedInterval r = getSplitWrapped(state, op1);
    if (BO->getOpcode() == llvm::Instruction::Add) {
      if (r.isSingleton())
        tightenSWOperand(state, op0, met.sub(r), guardBlock, depth + 1);
      else if (l.isSingleton())
        tightenSWOperand(state, op1, met.sub(l), guardBlock, depth + 1);
    } else if (BO->getOpcode() == llvm::Instruction::Sub) {
      if (r.isSingleton())
        tightenSWOperand(state, op0, met.add(r), guardBlock, depth + 1);
      else if (l.isSingleton())
        tightenSWOperand(state, op1, l.sub(met), guardBlock, depth + 1);
    }
  } else if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(v)) {
    if (ZE->getSrcTy()->isIntegerTy() &&
        ZE->getSrcTy()->getIntegerBitWidth() <= 64) {
      const unsigned srcW = swBitWidth(ZE->getOperand(0));
      const SplitWrappedInterval image =
          SplitWrappedInterval::top(srcW).zextTo(met.width());
      const SplitWrappedInterval allowed = met.meet(image);
      if (allowed.isBottom()) {
        state.setBottom(true);
        return;
      }
      tightenSWOperand(state, ZE->getOperand(0), allowed.truncTo(srcW),
                       guardBlock, depth + 1);
    }
  } else if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(v)) {
    if (SE->getSrcTy()->isIntegerTy() &&
        SE->getSrcTy()->getIntegerBitWidth() <= 64) {
      const unsigned srcW = swBitWidth(SE->getOperand(0));
      const SplitWrappedInterval image =
          SplitWrappedInterval::top(srcW).sextTo(met.width());
      const SplitWrappedInterval allowed = met.meet(image);
      if (allowed.isBottom()) {
        state.setBottom(true);
        return;
      }
      tightenSWOperand(state, SE->getOperand(0), allowed.truncTo(srcW),
                       guardBlock, depth + 1);
    }
  }
}

SplitWrappedIntervalState
refineSWForPredicate(SplitWrappedIntervalState out, const llvm::ICmpInst &cmp,
                     bool truthy, const HeapRegionOracle *oracle,
                     const llvm::DataLayout *dl) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  const llvm::Function *F = cmp.getFunction();
  const llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy()) {
    PointerAbstractValue pL = resolveSWPointerValue(out, lhs, oracle, dl, F);
    PointerAbstractValue pR = resolveSWPointerValue(out, rhs, oracle, dl, F);
    if (pL.isBottom() || pR.isBottom())
      return SplitWrappedIntervalState(true);
    if (pred == llvm::CmpInst::ICMP_EQ) {
      if (pL.isDefinitelyNull() && !llvm::isa<llvm::Constant>(rhs)) {
        if (pR.isDefinitelyNonNull())
          return SplitWrappedIntervalState(true);
        out.setPointer(rhs, PointerAbstractValue::nullPtr());
        return out;
      }
      if (pR.isDefinitelyNull() && !llvm::isa<llvm::Constant>(lhs)) {
        if (pL.isDefinitelyNonNull())
          return SplitWrappedIntervalState(true);
        out.setPointer(lhs, PointerAbstractValue::nullPtr());
        return out;
      }
    } else if (pred == llvm::CmpInst::ICMP_NE) {
      if (pL.isDefinitelyNull() && pR.isDefinitelyNull())
        return SplitWrappedIntervalState(true);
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
  const unsigned w = swBitWidth(lhs);
  if (lhs == rhs && !llvm::isa<llvm::UndefValue>(lhs) &&
      !llvm::isa<llvm::PoisonValue>(lhs)) {
    return llvm::ICmpInst::compare(llvm::APInt(w, 0), llvm::APInt(w, 0), pred)
               ? out
               : SplitWrappedIntervalState(true);
  }
  const SplitWrappedInterval swL = getSplitWrapped(out, lhs);
  const SplitWrappedInterval swR = getSplitWrapped(out, rhs);
  if (swL.isBottom() || swR.isBottom())
    return SplitWrappedIntervalState(true);

  auto [refL, refR] = SplitWrappedInterval::refineComparison(pred, swL, swR);
  if (refL.isBottom() || refR.isBottom())
    return SplitWrappedIntervalState(true);
  tightenSWOperand(out, lhs, refL, cmp.getParent());
  if (!out.isBottom())
    tightenSWOperand(out, rhs, refR, cmp.getParent());
  return out;
}

SplitWrappedIntervalState refineSWForCondition(SplitWrappedIntervalState out,
                                               const llvm::Value *cond,
                                               bool truthy,
                                               const HeapRegionOracle *oracle,
                                               const llvm::DataLayout *dl,
                                               unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!CI->isZero()) == truthy) ? out : SplitWrappedIntervalState(true);

  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineSWForPredicate(std::move(out), *cmp, truthy, oracle, dl);
    if (out.isBottom())
      return out;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if ((bo->getOpcode() == llvm::Instruction::And && truthy) ||
          (bo->getOpcode() == llvm::Instruction::Or && !truthy)) {
        tightenSWOperand(out, bo,
                         SplitWrappedInterval::point(truthy ? 1 : 0, 1));
        out = refineSWForCondition(std::move(out), bo->getOperand(0), truthy,
                                   oracle, dl, depth + 1);
        out = refineSWForCondition(std::move(out), bo->getOperand(1), truthy,
                                   oracle, dl, depth + 1);
        return out;
      }
      if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0));
            c0 && c0->getBitWidth() == 1) {
          return refineSWForCondition(std::move(out), bo->getOperand(1),
                                      c0->isOne() ? !truthy : truthy, oracle,
                                      dl, depth + 1);
        }
        if (const auto *c1 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1));
            c1 && c1->getBitWidth() == 1) {
          return refineSWForCondition(std::move(out), bo->getOperand(0),
                                      c1->isOne() ? !truthy : truthy, oracle,
                                      dl, depth + 1);
        }
      }
    }
  } else if (const auto *z = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
    if (z->getSrcTy()->isIntegerTy(1) && depth < 8) {
      tightenSWOperand(
          out, z, SplitWrappedInterval::point(truthy ? 1 : 0, swBitWidth(z)));
      return refineSWForCondition(std::move(out), z->getOperand(0), truthy,
                                  oracle, dl, depth + 1);
    }
  } else if (const auto *s = llvm::dyn_cast<llvm::SExtInst>(cond)) {
    if (s->getSrcTy()->isIntegerTy(1) && depth < 8) {
      const unsigned sw = swBitWidth(s);
      tightenSWOperand(
          out, s,
          SplitWrappedInterval::point(
              truthy ? SplitWrappedInterval::maskForWidth(sw) : 0, sw));
      return refineSWForCondition(std::move(out), s->getOperand(0), truthy,
                                  oracle, dl, depth + 1);
    }
  }

  if (cond->getType()->isIntegerTy() &&
      cond->getType()->getIntegerBitWidth() <= 64) {
    const unsigned w = swBitWidth(cond);
    if (!truthy) {
      tightenSWOperand(out, cond, SplitWrappedInterval::point(0, w));
    } else if (w == 1) {
      tightenSWOperand(out, cond, SplitWrappedInterval::point(1, 1));
    } else {
      tightenSWOperand(out, cond, SplitWrappedInterval::top(w).excludePoint(0));
    }
  }
  return out;
}

SplitWrappedInterval
transferSplitWrappedScalar(const llvm::Instruction &I,
                           const SplitWrappedIntervalState &state,
                           const HeapRegionOracle *oracle,
                           const llvm::DataLayout *dl, WrapPolicy wrapPolicy) {
  const unsigned w = swBitWidth(&I);
  const llvm::Value *op0 = I.getNumOperands() >= 1 ? I.getOperand(0) : nullptr;
  const llvm::Value *op1 = I.getNumOperands() >= 2 ? I.getOperand(1) : nullptr;

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
    if (op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
        !llvm::isa<llvm::PoisonValue>(op0)) {
      if (BO->getOpcode() == llvm::Instruction::Sub ||
          BO->getOpcode() == llvm::Instruction::Xor)
        return SplitWrappedInterval::point(0, w);
      if (BO->getOpcode() == llvm::Instruction::And ||
          BO->getOpcode() == llvm::Instruction::Or)
        return getSplitWrapped(state, op0);
    }
    unsigned flags = 0;
    if (wrapPolicy == WrapPolicy::AssumeNoUB) {
      if (const auto *ob = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(BO)) {
        if (ob->hasNoSignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
        if (ob->hasNoUnsignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
      }
    }
    const SplitWrappedInterval res = getSplitWrapped(state, op0).binary(
        BO->getOpcode(), getSplitWrapped(state, op1), flags);
    return res.isBottom() ? SplitWrappedInterval::top(w) : res;
  }

  switch (I.getOpcode()) {
  case llvm::Instruction::Trunc:
    return getSplitWrapped(state, op0).truncTo(w);
  case llvm::Instruction::ZExt:
    return getSplitWrapped(state, op0).zextTo(w);
  case llvm::Instruction::SExt:
    return getSplitWrapped(state, op0).sextTo(w);
  case llvm::Instruction::BitCast:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
    return getSplitWrapped(state, op0).coerceWidth(w);
  case llvm::Instruction::Select: {
    const SplitWrappedInterval cond = getSplitWrapped(state, I.getOperand(0));
    const SplitWrappedInterval tv = getSplitWrapped(state, I.getOperand(1));
    const SplitWrappedInterval fv = getSplitWrapped(state, I.getOperand(2));
    if (!cond.isBottom() && !cond.containsZero())
      return tv;
    if (cond.isSingleton() && cond.singletonBits() == 0)
      return fv;
    return tv.join(fv);
  }
  case llvm::Instruction::ICmp: {
    const auto *cmp = llvm::cast<llvm::ICmpInst>(&I);
    if (op0->getType()->isPointerTy() && op1->getType()->isPointerTy()) {
      SplitWrappedIntervalState tSt =
          refineSWForPredicate(state, *cmp, true, oracle, dl);
      SplitWrappedIntervalState fSt =
          refineSWForPredicate(state, *cmp, false, oracle, dl);
      if (tSt.isBottom() && fSt.isBottom())
        return SplitWrappedInterval::bottom(1);
      if (fSt.isBottom())
        return SplitWrappedInterval::point(1, 1);
      if (tSt.isBottom())
        return SplitWrappedInterval::point(0, 1);
      return SplitWrappedInterval::top(1);
    }
    if (!op0->getType()->isIntegerTy() ||
        op0->getType()->getIntegerBitWidth() > 64)
      return SplitWrappedInterval::top(1);
    if (op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
        !llvm::isa<llvm::PoisonValue>(op0)) {
      const unsigned opW = swBitWidth(op0);
      const bool res = llvm::ICmpInst::compare(
          llvm::APInt(opW, 0), llvm::APInt(opW, 0), cmp->getPredicate());
      return SplitWrappedInterval::point(res ? 1 : 0, 1);
    }
    const SplitWrappedInterval l = getSplitWrapped(state, op0);
    const SplitWrappedInterval r = getSplitWrapped(state, op1);
    if (auto eval = l.evaluatePredicate(cmp->getPredicate(), r))
      return SplitWrappedInterval::point(*eval ? 1 : 0, 1);
    return SplitWrappedInterval::top(1);
  }
  default:
    return SplitWrappedInterval::top(w);
  }
}

} // namespace

//===----------------------------------------------------------------------===//
// SplitWrappedIntervalDomain methods
//===----------------------------------------------------------------------===//

const HeapRegionOracle *
SplitWrappedIntervalDomain::resolveOracle(const llvm::Module *M) const {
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

bool SplitWrappedIntervalDomain::leq(const State &a, const State &b) const {
  if (&a == &b || a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  if (!a.sameValuesBacking(b)) {
    const auto &av = a.values();
    const auto &bv = b.values();
    if (av.size() < bv.size())
      return false;
    for (const auto &kv : bv) {
      auto it = av.find(kv.first);
      if (it == av.end() || !it->second.leq(kv.second))
        return false;
    }
  }
  if (!a.samePointersBacking(b)) {
    const auto &ap = a.pointers();
    const auto &bp = b.pointers();
    if (ap.size() < bp.size())
      return false;
    for (const auto &kv : bp) {
      auto it = ap.find(kv.first);
      if (it == ap.end() || !it->second.leq(kv.second))
        return false;
    }
  }
  if (!a.sameRegionMemoryBacking(b) &&
      !a.regionMemoryRead().leq(b.regionMemoryRead()))
    return false;
  if (!a.samePointerRegionMemoryBacking(b) &&
      !a.pointerRegionMemoryRead().leq(b.pointerRegionMemoryRead()))
    return false;
  if (!a.sameZeroInitRegionsBacking(b)) {
    for (uint32_t z : b.zeroInitRegionsRead()) {
      if (a.zeroInitRegionsRead().count(z) == 0)
        return false;
    }
  }
  return true;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::join(
    const State &a, const State &b) const {
  if (&a == &b)
    return a;
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  if (a.sameValuesBacking(b) && a.samePointersBacking(b) &&
      a.sameRegionMemoryBacking(b) && a.samePointerRegionMemoryBacking(b) &&
      a.sameZeroInitRegionsBacking(b))
    return a;

  State r(false);
  if (a.sameValuesBacking(b)) {
    r.values_ = a.values_;
  } else {
    const auto &av = a.values();
    const auto &bv = b.values();
    if (!av.empty() && !bv.empty()) {
      const auto &smallV = (av.size() <= bv.size()) ? av : bv;
      const auto &largeV = (av.size() <= bv.size()) ? bv : av;
      auto &rv = r.values_.write();
      rv.reserve(smallV.size());
      for (const auto &kv : smallV) {
        auto it = largeV.find(kv.first);
        if (it == largeV.end())
          continue;
        if (reduced_product_detail::VarTouchScope::current() != nullptr &&
            !(kv.second == it->second)) {
          reduced_product_detail::recordTouchedVar(kv.first);
        }
        SplitWrappedInterval j = kv.second.join(it->second);
        if (!j.isTop())
          rv.try_emplace(kv.first, std::move(j));
      }
      if (rv.empty())
        r.values_.clear();
    }
  }
  if (a.samePointersBacking(b)) {
    r.pointers_ = a.pointers_;
  } else {
    const auto &ap = a.pointers();
    const auto &bp = b.pointers();
    if (!ap.empty() && !bp.empty()) {
      const auto &smallP = (ap.size() <= bp.size()) ? ap : bp;
      const auto &largeP = (ap.size() <= bp.size()) ? bp : ap;
      auto &rp = r.pointers_.write();
      rp.reserve(smallP.size());
      for (const auto &kv : smallP) {
        auto it = largeP.find(kv.first);
        if (it == largeP.end())
          continue;
        PointerAbstractValue j = kv.second.join(it->second);
        if (!j.isTop())
          rp.try_emplace(kv.first, std::move(j));
      }
      if (rp.empty())
        r.pointers_.clear();
    }
  }
  if (a.sameRegionMemoryBacking(b)) {
    r.regionMemory_ = a.regionMemory_;
  } else if (!a.regionMemoryRead().empty() && !b.regionMemoryRead().empty()) {
    r.regionMemory() = a.regionMemoryRead();
    r.regionMemory().joinWith(b.regionMemoryRead());
  }
  if (a.samePointerRegionMemoryBacking(b)) {
    r.pointerRegionMemory_ = a.pointerRegionMemory_;
  } else if (!a.pointerRegionMemoryRead().empty() &&
             !b.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory() = a.pointerRegionMemoryRead();
    r.pointerRegionMemory().joinWith(b.pointerRegionMemoryRead());
  }
  if (a.sameZeroInitRegionsBacking(b)) {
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

SplitWrappedIntervalState SplitWrappedIntervalDomain::meet(
    const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  if (&a == &b)
    return a;
  if (a.sameValuesBacking(b) && a.samePointersBacking(b) &&
      a.sameRegionMemoryBacking(b) && a.samePointerRegionMemoryBacking(b) &&
      a.sameZeroInitRegionsBacking(b))
    return a;

  bool hitBottom = false;
  State r(false);
  if (a.sameValuesBacking(b)) {
    r.values_ = a.values_;
  } else if (b.values().empty()) {
    r.values_ = a.values_;
  } else if (a.values().empty()) {
    r.values_ = b.values_;
  } else {
    const auto &av = a.values();
    const auto &bv = b.values();
    auto &rv = r.values_.write();
    rv.reserve(av.size() + bv.size());
    for (const auto &kv : av) {
      auto it = bv.find(kv.first);
      if (it == bv.end()) {
        rv.try_emplace(kv.first, kv.second);
        continue;
      }
      SplitWrappedInterval m = kv.second.meet(it->second);
      if (m.isBottom())
        return bottom();
      if (!m.isTop())
        rv.try_emplace(kv.first, std::move(m));
    }
    for (const auto &kv : bv) {
      if (av.find(kv.first) == av.end())
        rv.try_emplace(kv.first, kv.second);
    }
    if (rv.empty())
      r.values_.clear();
  }

  if (a.samePointersBacking(b)) {
    r.pointers_ = a.pointers_;
  } else if (b.pointers().empty()) {
    r.pointers_ = a.pointers_;
  } else if (a.pointers().empty()) {
    r.pointers_ = b.pointers_;
  } else {
    const auto &ap = a.pointers();
    const auto &bp = b.pointers();
    auto &rp = r.pointers_.write();
    rp.reserve(ap.size() + bp.size());
    for (const auto &kv : ap) {
      auto it = bp.find(kv.first);
      if (it == bp.end()) {
        rp.try_emplace(kv.first, kv.second);
        continue;
      }
      PointerAbstractValue m = kv.second.narrow(it->second);
      if (m.isBottom())
        return bottom();
      if (!m.isTop())
        rp.try_emplace(kv.first, std::move(m));
    }
    for (const auto &kv : bp) {
      if (ap.find(kv.first) == ap.end())
        rp.try_emplace(kv.first, kv.second);
    }
    if (rp.empty())
      r.pointers_.clear();
  }

  if (a.sameRegionMemoryBacking(b) || b.regionMemoryRead().empty()) {
    r.regionMemory_ = a.regionMemory_;
  } else if (a.regionMemoryRead().empty()) {
    r.regionMemory_ = b.regionMemory_;
  } else {
    r.regionMemory() = a.regionMemoryRead();
    r.regionMemory().meetWithFn(
        b.regionMemoryRead(),
        [&](const SplitWrappedInterval &va, const SplitWrappedInterval &vb) {
          SplitWrappedInterval m = va.meet(vb);
          if (m.isBottom())
            hitBottom = true;
          return m;
        });
    if (hitBottom)
      return bottom();
  }

  if (a.samePointerRegionMemoryBacking(b) ||
      b.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory_ = a.pointerRegionMemory_;
  } else if (a.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory_ = b.pointerRegionMemory_;
  } else {
    r.pointerRegionMemory() = a.pointerRegionMemoryRead();
    r.pointerRegionMemory().meetWithFn(
        b.pointerRegionMemoryRead(),
        [&](const PointerAbstractValue &pa, const PointerAbstractValue &pb) {
          PointerAbstractValue m = pa.narrow(pb);
          if (m.isBottom())
            hitBottom = true;
          return m;
        });
    if (hitBottom)
      return bottom();
  }

  if (a.sameZeroInitRegionsBacking(b) || b.zeroInitRegionsRead().empty()) {
    r.zeroInitRegions_ = a.zeroInitRegions_;
  } else if (a.zeroInitRegionsRead().empty()) {
    r.zeroInitRegions_ = b.zeroInitRegions_;
  } else {
    r.zeroInitRegions() = a.zeroInitRegionsRead();
    r.zeroInitRegions().insert(b.zeroInitRegionsRead().begin(),
                               b.zeroInitRegionsRead().end());
  }
  return r;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::widen(
    const State &previous, const State &next) const {
  return widenWithThresholds(previous, next, {});
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::widenWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (&previous == &next)
    return previous;
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  State r(false);
  if (previous.sameValuesBacking(next)) {
    r.values_ = previous.values_;
  } else {
    const auto &pv = previous.values();
    const auto &nv = next.values();
    if (!pv.empty() && !nv.empty()) {
      auto &rv = r.values_.write();
      rv.reserve(std::min(pv.size(), nv.size()));
      if (nv.size() <= pv.size()) {
        for (const auto &kv : nv) {
          auto it = pv.find(kv.first);
          if (it == pv.end())
            continue;
          SplitWrappedInterval wv =
              thresholds.empty()
                  ? it->second.widen(kv.second, wideningGrowthRate_)
                  : it->second.widenWithThresholds(kv.second, thresholds,
                                                   wideningGrowthRate_);
          if (!wv.isTop())
            rv.try_emplace(kv.first, std::move(wv));
        }
      } else {
        for (const auto &kv : pv) {
          auto it = nv.find(kv.first);
          if (it == nv.end())
            continue;
          SplitWrappedInterval wv =
              thresholds.empty()
                  ? kv.second.widen(it->second, wideningGrowthRate_)
                  : kv.second.widenWithThresholds(it->second, thresholds,
                                                  wideningGrowthRate_);
          if (!wv.isTop())
            rv.try_emplace(kv.first, std::move(wv));
        }
      }
      if (rv.empty())
        r.values_.clear();
    }
  }
  if (previous.samePointersBacking(next)) {
    r.pointers_ = previous.pointers_;
  } else {
    const auto &pp = previous.pointers();
    const auto &np = next.pointers();
    if (!pp.empty() && !np.empty()) {
      auto &rp = r.pointers_.write();
      rp.reserve(std::min(pp.size(), np.size()));
      if (np.size() <= pp.size()) {
        for (const auto &kv : np) {
          auto it = pp.find(kv.first);
          if (it == pp.end())
            continue;
          PointerAbstractValue wp =
              thresholds.empty()
                  ? it->second.widen(kv.second)
                  : it->second.widenWithThresholds(kv.second, thresholds);
          if (!wp.isTop())
            rp.try_emplace(kv.first, std::move(wp));
        }
      } else {
        for (const auto &kv : pp) {
          auto it = np.find(kv.first);
          if (it == np.end())
            continue;
          PointerAbstractValue wp =
              thresholds.empty()
                  ? kv.second.widen(it->second)
                  : kv.second.widenWithThresholds(it->second, thresholds);
          if (!wp.isTop())
            rp.try_emplace(kv.first, std::move(wp));
        }
      }
      if (rp.empty())
        r.pointers_.clear();
    }
  }
  if (previous.sameRegionMemoryBacking(next)) {
    r.regionMemory_ = previous.regionMemory_;
  } else if (!previous.regionMemoryRead().empty() &&
             !next.regionMemoryRead().empty()) {
    r.regionMemory() = previous.regionMemoryRead();
    r.regionMemory().widenWithFn(
        next.regionMemoryRead(),
        [&](const SplitWrappedInterval &a, const SplitWrappedInterval &b) {
          return thresholds.empty()
                     ? a.widen(b, wideningGrowthRate_)
                     : a.widenWithThresholds(b, thresholds, wideningGrowthRate_);
        });
  }
  if (previous.samePointerRegionMemoryBacking(next)) {
    r.pointerRegionMemory_ = previous.pointerRegionMemory_;
  } else if (!previous.pointerRegionMemoryRead().empty() &&
             !next.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory() = previous.pointerRegionMemoryRead();
    r.pointerRegionMemory().widenWithFn(
        next.pointerRegionMemoryRead(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return thresholds.empty() ? a.widen(b)
                                    : a.widenWithThresholds(b, thresholds);
        });
  }
  if (previous.sameZeroInitRegionsBacking(next)) {
    r.zeroInitRegions_ = previous.zeroInitRegions_;
  } else if (!previous.zeroInitRegionsRead().empty() &&
             !next.zeroInitRegionsRead().empty()) {
    const auto &pz = previous.zeroInitRegionsRead();
    const auto &nz = next.zeroInitRegionsRead();
    const auto &smallZ = (pz.size() <= nz.size()) ? pz : nz;
    const auto &largeZ = (pz.size() <= nz.size()) ? nz : pz;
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

SplitWrappedIntervalState SplitWrappedIntervalDomain::widenWithMachineThresholds(
    const State &previous, const State &next,
    const std::vector<MachineInt> &thresholds) const {
  if (thresholds.empty())
    return widen(previous, next);
  if (&previous == &next)
    return previous;
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  std::vector<int64_t> signedTs;
  signedTs.reserve(thresholds.size());
  for (const MachineInt &t : thresholds) {
    if (t.fitsInt64())
      signedTs.push_back(t.toInt64());
  }
  std::sort(signedTs.begin(), signedTs.end());
  signedTs.erase(std::unique(signedTs.begin(), signedTs.end()), signedTs.end());

  State r(false);
  if (previous.sameValuesBacking(next)) {
    r.values_ = previous.values_;
  } else {
    const auto &pv = previous.values();
    const auto &nv = next.values();
    if (!pv.empty() && !nv.empty()) {
      auto &rv = r.values_.write();
      rv.reserve(std::min(pv.size(), nv.size()));
      if (nv.size() <= pv.size()) {
        for (const auto &kv : nv) {
          auto it = pv.find(kv.first);
          if (it == pv.end())
            continue;
          SplitWrappedInterval wv = it->second.widenWithMachineThresholds(
              kv.second, thresholds, wideningGrowthRate_);
          if (!wv.isTop())
            rv.try_emplace(kv.first, std::move(wv));
        }
      } else {
        for (const auto &kv : pv) {
          auto it = nv.find(kv.first);
          if (it == nv.end())
            continue;
          SplitWrappedInterval wv = kv.second.widenWithMachineThresholds(
              it->second, thresholds, wideningGrowthRate_);
          if (!wv.isTop())
            rv.try_emplace(kv.first, std::move(wv));
        }
      }
      if (rv.empty())
        r.values_.clear();
    }
  }
  if (previous.samePointersBacking(next)) {
    r.pointers_ = previous.pointers_;
  } else {
    const auto &pp = previous.pointers();
    const auto &np = next.pointers();
    if (!pp.empty() && !np.empty()) {
      auto &rp = r.pointers_.write();
      rp.reserve(std::min(pp.size(), np.size()));
      if (np.size() <= pp.size()) {
        for (const auto &kv : np) {
          auto it = pp.find(kv.first);
          if (it == pp.end())
            continue;
          PointerAbstractValue wp =
              signedTs.empty()
                  ? it->second.widen(kv.second)
                  : it->second.widenWithThresholds(kv.second, signedTs);
          if (!wp.isTop())
            rp.try_emplace(kv.first, std::move(wp));
        }
      } else {
        for (const auto &kv : pp) {
          auto it = np.find(kv.first);
          if (it == np.end())
            continue;
          PointerAbstractValue wp =
              signedTs.empty()
                  ? kv.second.widen(it->second)
                  : kv.second.widenWithThresholds(it->second, signedTs);
          if (!wp.isTop())
            rp.try_emplace(kv.first, std::move(wp));
        }
      }
      if (rp.empty())
        r.pointers_.clear();
    }
  }
  if (previous.sameRegionMemoryBacking(next)) {
    r.regionMemory_ = previous.regionMemory_;
  } else if (!previous.regionMemoryRead().empty() &&
             !next.regionMemoryRead().empty()) {
    r.regionMemory() = previous.regionMemoryRead();
    r.regionMemory().widenWithFn(
        next.regionMemoryRead(),
        [&](const SplitWrappedInterval &a, const SplitWrappedInterval &b) {
          return a.widenWithMachineThresholds(b, thresholds, wideningGrowthRate_);
        });
  }
  if (previous.samePointerRegionMemoryBacking(next)) {
    r.pointerRegionMemory_ = previous.pointerRegionMemory_;
  } else if (!previous.pointerRegionMemoryRead().empty() &&
             !next.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory() = previous.pointerRegionMemoryRead();
    r.pointerRegionMemory().widenWithFn(
        next.pointerRegionMemoryRead(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return signedTs.empty() ? a.widen(b)
                                  : a.widenWithThresholds(b, signedTs);
        });
  }
  if (previous.sameZeroInitRegionsBacking(next)) {
    r.zeroInitRegions_ = previous.zeroInitRegions_;
  } else if (!previous.zeroInitRegionsRead().empty() &&
             !next.zeroInitRegionsRead().empty()) {
    const auto &pz = previous.zeroInitRegionsRead();
    const auto &nz = next.zeroInitRegionsRead();
    const auto &smallZ = (pz.size() <= nz.size()) ? pz : nz;
    const auto &largeZ = (pz.size() <= nz.size()) ? nz : pz;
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

SplitWrappedIntervalState SplitWrappedIntervalDomain::narrow(
    const State &previous, const State &next) const {
  return narrowWithThresholds(previous, next, {});
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::narrowWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  if (&previous == &next)
    return previous;

  bool hitBottom = false;
  State r(false);
  if (previous.sameValuesBacking(next) || next.values().empty()) {
    r.values_ = previous.values_;
  } else if (previous.values().empty()) {
    r.values_ = next.values_;
  } else {
    const auto &pv = previous.values();
    const auto &nv = next.values();
    auto &rv = r.values_.write();
    rv.reserve(pv.size() + nv.size());
    for (const auto &kv : pv) {
      auto it = nv.find(kv.first);
      if (it == nv.end()) {
        rv.try_emplace(kv.first, kv.second);
        continue;
      }
      SplitWrappedInterval n =
          thresholds.empty() ? kv.second.narrow(it->second)
                             : kv.second.narrowWithThresholds(it->second,
                                                              thresholds);
      if (n.isBottom())
        return bottom();
      if (!n.isTop())
        rv.try_emplace(kv.first, std::move(n));
    }
    for (const auto &kv : nv) {
      if (pv.find(kv.first) == pv.end())
        rv.try_emplace(kv.first, kv.second);
    }
    if (rv.empty())
      r.values_.clear();
  }

  if (previous.samePointersBacking(next) || next.pointers().empty()) {
    r.pointers_ = previous.pointers_;
  } else if (previous.pointers().empty()) {
    r.pointers_ = next.pointers_;
  } else {
    const auto &pp = previous.pointers();
    const auto &np = next.pointers();
    auto &rp = r.pointers_.write();
    rp.reserve(pp.size() + np.size());
    for (const auto &kv : pp) {
      auto it = np.find(kv.first);
      if (it == np.end()) {
        rp.try_emplace(kv.first, kv.second);
        continue;
      }
      PointerAbstractValue p = kv.second.narrow(it->second);
      if (p.isBottom())
        return bottom();
      if (!p.isTop())
        rp.try_emplace(kv.first, std::move(p));
    }
    for (const auto &kv : np) {
      if (pp.find(kv.first) == pp.end())
        rp.try_emplace(kv.first, kv.second);
    }
    if (rp.empty())
      r.pointers_.clear();
  }

  if (previous.sameRegionMemoryBacking(next) ||
      next.regionMemoryRead().empty()) {
    r.regionMemory_ = previous.regionMemory_;
  } else if (previous.regionMemoryRead().empty()) {
    r.regionMemory_ = next.regionMemory_;
  } else {
    r.regionMemory() = previous.regionMemoryRead();
    r.regionMemory().narrowWithFn(
        next.regionMemoryRead(),
        [&](const SplitWrappedInterval &a, const SplitWrappedInterval &b) {
          SplitWrappedInterval n =
              thresholds.empty() ? a.narrow(b)
                                 : a.narrowWithThresholds(b, thresholds);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
  }

  if (previous.samePointerRegionMemoryBacking(next) ||
      next.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory_ = previous.pointerRegionMemory_;
  } else if (previous.pointerRegionMemoryRead().empty()) {
    r.pointerRegionMemory_ = next.pointerRegionMemory_;
  } else {
    r.pointerRegionMemory() = previous.pointerRegionMemoryRead();
    r.pointerRegionMemory().narrowWithFn(
        next.pointerRegionMemoryRead(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          PointerAbstractValue n = a.narrow(b);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
  }

  if (previous.sameZeroInitRegionsBacking(next) ||
      next.zeroInitRegionsRead().empty()) {
    r.zeroInitRegions_ = previous.zeroInitRegions_;
  } else if (previous.zeroInitRegionsRead().empty()) {
    r.zeroInitRegions_ = next.zeroInitRegions_;
  } else {
    r.zeroInitRegions() = previous.zeroInitRegionsRead();
    r.zeroInitRegions().insert(next.zeroInitRegionsRead().begin(),
                               next.zeroInitRegionsRead().end());
  }
  return r;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::post(
    const Transition &t, const State &in) const {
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
        for (auto zit = zr.begin(); zit != zr.end();) {
          if (!O->isStrictlyLocalTo(*zit, F))
            zit = zr.erase(zit);
          else
            ++zit;
        }
      }
    }
  };

  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O) {
      if (CB.getType()->isPointerTy())
        out.setPointer(&CB, PointerAbstractValue::top());
      else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64)
        out.set(&CB, SplitWrappedInterval::top(swBitWidth(&CB)));
      return;
    }
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      havocNonConfined();
    } else if (!eff.modifiedRegions.empty()) {
      std::vector<RegionKey> expanded = eff.modifiedRegions;
      for (const RegionKey &mk : eff.modifiedRegions) {
        if (auto rId = O->findRecentRegion(mk.regionId))
          expanded.push_back(RegionKey{*rId, mk.offset, mk.size, true});
      }
      if (!out.regionMemoryRead().empty())
        out.regionMemory().havocRegions(expanded);
      if (!out.pointerRegionMemoryRead().empty())
        out.pointerRegionMemory().havocRegions(expanded);
      if (!out.zeroInitRegionsRead().empty()) {
        for (const RegionKey &mk : expanded)
          out.eraseZeroInitRegion(mk.regionId);
      }
    }
    if (eff.updatesOptind && eff.optindRegion) {
      out.regionMemory().strongUpdate(
          *eff.optindRegion,
          SplitWrappedInterval::fromSignedRange(
              1, SplitWrappedInterval::maxSigned(32), 32));
    }
    if (CB.getType()->isPointerTy()) {
      if (eff.returnsFreshAllocation) {
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, CB);
        uint32_t effId = 0;
        if (summaryId) {
          const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
          if (recentId != 0) {
            foldSWRecencyForRegion(out, *summaryId, recentId);
            effId = recentId;
          } else {
            effId = *summaryId;
          }
          if (!out.regionMemoryRead().empty())
            out.regionMemory().havocRegionId(effId);
          if (!out.pointerRegionMemoryRead().empty())
            out.pointerRegionMemory().havocRegionId(effId);
          out.eraseZeroInitRegion(effId);
          if (eff.returnsZeroInitialized) {
            out.zeroInitRegions().insert(effId);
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
          const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(CB);
          if (args.sizeArgIdx >= 0 &&
              static_cast<unsigned>(args.sizeArgIdx) < CB.arg_size()) {
            Interval s = getSWSignedInterval(
                out, CB.getArgOperand(static_cast<unsigned>(args.sizeArgIdx)));
            if (!s.isBottom() && s.lo && *s.lo >= 0)
              allocIv = s;
          }
        }
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        out.setPointer(
            &CB, PointerAbstractValue::singleton(effId, Interval::point(0),
                                                 allocIv, pof.mayBeNull));
      } else if (eff.returnsAliasToArg0 && CB.arg_size() >= 1) {
        PointerAbstractValue pv =
            resolveSWPointerValue(out, CB.getArgOperand(0), O, dl, &F);
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        if (!pv.isBottom()) {
          if (eff.returnsAliasSubpointer && !pv.isDefinitelyNull())
            pv.offset = pv.offset.add(Interval{0, std::nullopt, false});
          if (eff.returnsArg0OrNull) {
            if (!pv.isDefinitelyNull())
              pv.mayBeNull = pof.mayBeNull;
          } else if (!pof.mayBeNull) {
            pv.mayBeNull = false;
          }
        }
        out.setPointer(&CB, pv);
      } else {
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = pof.mayBeNull;
        out.setPointer(&CB, pv);
      }
    } else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64) {
      const unsigned bw = swBitWidth(&CB);
      Interval retIv = Interval::top();
      if (eff.returnIntMin.has_value())
        retIv.lo = *eff.returnIntMin;
      if (eff.returnIntMax.has_value())
        retIv.hi = *eff.returnIntMax;
      if (eff.returnIntMaxArgIdx >= 0 &&
          static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB.arg_size()) {
        const Interval argIv = getSWSignedInterval(
            out,
            CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
        }
      }
      out.set(&CB, splitWrappedFromSignedInterval(retIv, bw));
    }
  };

  auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  const bool blockWise =
      blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source);
  if (blockWise) {
    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (needsConservativeMemoryHavoc(I, O != nullptr))
        out.clearRegionMemory();
      if (O && dl) {
        if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
          const auto ts = dl->getTypeStoreSize(SI->getValueOperand()->getType());
          if (ts.isScalable()) {
            havocNonConfined();
          } else {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, SI->getPointerOperand(), ts.getFixedSize(),
                SI->getValueOperand()->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              if (!out.regionMemoryRead().empty())
                out.regionMemory().havocRegions(ra.targets);
              if (!out.pointerRegionMemoryRead().empty())
                out.pointerRegionMemory().havocRegions(ra.targets);
              if (!out.zeroInitRegionsRead().empty()) {
                for (const RegionKey &rk : ra.targets)
                  out.eraseZeroInitRegion(rk.regionId);
              }
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              havocNonConfined();
            }
          }
        } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
          if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
            if (!out.regionMemoryRead().empty())
              out.regionMemory().havocRegionId(*rid);
            if (!out.pointerRegionMemoryRead().empty())
              out.pointerRegionMemory().havocRegionId(*rid);
            out.eraseZeroInitRegion(*rid);
          }
        } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty()) {
            if (!out.regionMemoryRead().empty())
              out.regionMemory().havocRegions(eff.modifiedRegions);
            if (!out.pointerRegionMemoryRead().empty())
              out.pointerRegionMemory().havocRegions(eff.modifiedRegions);
            if (!out.zeroInitRegionsRead().empty()) {
              for (const RegionKey &mk : eff.modifiedRegions)
                out.eraseZeroInitRegion(mk.regionId);
            }
          }
        }
      }
      if (I.getType()->isPointerTy())
        out.setPointer(&I, PointerAbstractValue::top());
      else if (I.getType()->isIntegerTy() &&
               I.getType()->getIntegerBitWidth() <= 64)
        out.set(&I, SplitWrappedInterval::top(swBitWidth(&I)));
    }
  } else {
    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        const Interval length = getSWSignedInterval(out, MSI->getLength());
        if (length.isPoint() && *length.lo == 0)
          continue;
      }
      if (needsConservativeMemoryHavoc(I, O != nullptr))
        out.clearRegionMemory();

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
              if (!out.zeroInitRegionsRead().empty()) {
                for (const RegionKey &rk : ra.targets)
                  out.eraseZeroInitRegion(rk.regionId);
              }
              if (!SI->isVolatile() && valTy->isPointerTy()) {
                const PointerAbstractValue pv =
                    resolveSWPointerValue(out, SI->getValueOperand(), O, dl, &F);
                out.pointerRegionMemory().store(ra.targets, pv);
                if (!out.regionMemoryRead().empty())
                  out.regionMemory().havocRegions(ra.targets);
              } else if (!SI->isVolatile() && valTy->isIntegerTy() &&
                         valTy->getIntegerBitWidth() <= 64) {
                out.regionMemory().store(
                    ra.targets, getSplitWrapped(out, SI->getValueOperand()));
                if (!out.pointerRegionMemoryRead().empty())
                  out.pointerRegionMemory().havocRegions(ra.targets);
              } else {
                if (!out.regionMemoryRead().empty())
                  out.regionMemory().havocRegions(ra.targets);
                if (!out.pointerRegionMemoryRead().empty())
                  out.pointerRegionMemory().havocRegions(ra.targets);
              }
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              havocNonConfined();
            }
          }
        } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          const llvm::Value *op =
              CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                     : nullptr;
          const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(op);
          bool isAssume = false;
          if (callee && CB->arg_size() >= 1) {
            if (callee->getIntrinsicID() == llvm::Intrinsic::assume) {
              isAssume = true;
            } else {
              const llvm::StringRef cname = callee->getName();
              isAssume =
                  (cname == "__VERIFIER_assume" || cname == "__CPROVER_assume");
            }
          }
          if (isAssume) {
            out = refineSWForCondition(std::move(out), CB->getArgOperand(0),
                                       true, O, dl);
            if (out.isBottom())
              return out;
          } else if (O && llvm::isa<llvm::MemSetInst>(&I)) {
            const auto *MSI = llvm::cast<llvm::MemSetInst>(&I);
            const PointerAbstractValue destination =
                resolveSWPointerValue(out, MSI->getRawDest(), O, dl, &F);
            uint64_t lenConst = 0;
            if (const auto *LCI =
                    llvm::dyn_cast<llvm::ConstantInt>(MSI->getLength())) {
              if (LCI->getBitWidth() <= 64)
                lenConst = LCI->getZExtValue();
            }
            ResolvedAccess ra =
                O->resolveAccess(F, &I, MSI->getRawDest(), lenConst, nullptr);
            const auto *ValCI =
                llvm::dyn_cast<llvm::ConstantInt>(MSI->getValue());
            const bool isZeroByte = ValCI && ValCI->isZero();
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets) {
                out.eraseZeroInitRegion(rk.regionId);
                if (!out.regionMemoryRead().empty())
                  out.regionMemory().havocRegionId(rk.regionId);
                if (!out.pointerRegionMemoryRead().empty())
                  out.pointerRegionMemory().havocRegionId(rk.regionId);
                if (auto recent = O->findRecentRegion(rk.regionId)) {
                  out.eraseZeroInitRegion(*recent);
                  if (!out.regionMemoryRead().empty())
                    out.regionMemory().havocRegionId(*recent);
                  if (!out.pointerRegionMemoryRead().empty())
                    out.pointerRegionMemory().havocRegionId(*recent);
                }
              }
              if (isZeroByte && !MSI->isVolatile() && ra.targets.size() == 1 &&
                  ra.targets.front().isValid() && !destination.mayBeNull &&
                  destination.offset.isPoint() && *destination.offset.lo == 0 &&
                  O->isSingleLiveObjectRegion(ra.targets.front().regionId)) {
                const uint32_t region = ra.targets.front().regionId;
                std::optional<int64_t> maxObjectBytes;
                if (const auto bytes = O->getConstantObjectSizeBytes(region)) {
                  if (*bytes <=
                      static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                    maxObjectBytes = static_cast<int64_t>(*bytes);
                } else if (destination.allocBytes.lo &&
                           destination.allocBytes.hi &&
                           *destination.allocBytes.lo >= 0) {
                  maxObjectBytes = *destination.allocBytes.hi;
                }
                const Interval length =
                    getSWSignedInterval(out, MSI->getLength());
                if (maxObjectBytes && length.lo &&
                    *length.lo >= *maxObjectBytes) {
                  out.zeroInitRegions().insert(region);
                  out.pointerRegionMemory().setSmashed(
                      region, PointerAbstractValue::nullPtr(), 0);
                }
              }
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              havocNonConfined();
            }
          } else {
            applyCallEffect(*CB);
          }
        }
        continue;
      }

      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        applyCallEffect(*CB);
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
                               ? getSWSignedInterval(out, AI->getArraySize())
                               : Interval::point(1);
            if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0)
              allocIv = cnt.multiply(elemSz);
          }
        }
        uint32_t effId = 0;
        if (O) {
          if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
            effId = *rid;
            if (!out.regionMemoryRead().empty())
              out.regionMemory().havocRegionId(effId);
            if (!out.pointerRegionMemoryRead().empty())
              out.pointerRegionMemory().havocRegionId(effId);
            out.eraseZeroInitRegion(effId);
          }
        }
        out.setPointer(&I, PointerAbstractValue::singleton(
                               effId, Interval::point(0), allocIv, false));
      } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        PointerAbstractValue bp =
            resolveSWPointerValue(out, GEP->getPointerOperand(), O, dl, &F);
        if (dl && !bp.isBottom()) {
          Interval delta =
              computeGepByteDelta(*llvm::cast<llvm::GEPOperator>(GEP), *dl,
                                  [&](const llvm::Value *idx) {
                                    return getSWSignedInterval(out, idx);
                                  });
          bp = addPointerOffset(bp, delta, GEP->isInBounds());
        }
        out.setPointer(&I, bp);
      } else if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (LI->getType()->isPointerTy()) {
          PointerAbstractValue pLoaded = PointerAbstractValue::top();
          if (O && dl && !LI->isVolatile()) {
            const auto ts = dl->getTypeStoreSize(LI->getType());
            if (!ts.isScalable()) {
              ResolvedAccess ra =
                  O->resolveAccess(F, &I, LI->getPointerOperand(),
                                   ts.getFixedSize(), LI->getType());
              if (ra.kind == AccessResolutionKind::ExactTargets &&
                  !ra.targets.empty()) {
                pLoaded = out.pointerRegionMemoryRead().load(ra.targets);
              }
            }
          }
          out.setPointer(&I, pLoaded);
        } else if (LI->getType()->isIntegerTy() &&
                   LI->getType()->getIntegerBitWidth() <= 64) {
          const unsigned bw = swBitWidth(&I);
          SplitWrappedInterval loaded = SplitWrappedInterval::top(bw);
          if (O && dl && !LI->isVolatile()) {
            const auto ts = dl->getTypeStoreSize(LI->getType());
            if (!ts.isScalable()) {
              ResolvedAccess ra =
                  O->resolveAccess(F, &I, LI->getPointerOperand(),
                                   ts.getFixedSize(), LI->getType());
              if (ra.kind == AccessResolutionKind::ExactTargets &&
                  !ra.targets.empty()) {
                SplitWrappedInterval raw = out.regionMemoryRead().load(ra.targets);
                if (!raw.isTop() && raw.width() == bw) {
                  loaded = raw;
                } else if (!out.zeroInitRegionsRead().empty()) {
                  bool allZeroInit = true;
                  for (const RegionKey &rk : ra.targets) {
                    if (!rk.isValid() ||
                        out.zeroInitRegionsRead().count(rk.regionId) == 0) {
                      allZeroInit = false;
                      break;
                    }
                  }
                  if (allZeroInit)
                    loaded = SplitWrappedInterval::point(0, bw);
                }
              }
            }
          }
          out.set(&I, loaded);
        }
      } else if (I.getType()->isPointerTy()) {
        PointerAbstractValue ptrRes = PointerAbstractValue::top();
        if (llvm::isa<llvm::BitCastInst>(&I)) {
          ptrRes = resolveSWPointerValue(out, I.getOperand(0), O, dl, &F);
        } else if (const auto *ASC =
                       llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
          if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0)
            ptrRes = resolveSWPointerValue(out, I.getOperand(0), O, dl, &F);
        } else if (llvm::isa<llvm::IntToPtrInst>(&I)) {
          SplitWrappedInterval sw = getSplitWrapped(out, I.getOperand(0));
          if (sw.isSingleton() && sw.singletonBits() == 0)
            ptrRes = PointerAbstractValue::nullPtr();
          else if (!sw.isBottom() && !sw.containsZero())
            ptrRes.mayBeNull = false;
        } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
          SplitWrappedInterval cond = getSplitWrapped(out, SI->getCondition());
          PointerAbstractValue tp =
              resolveSWPointerValue(out, SI->getTrueValue(), O, dl, &F);
          PointerAbstractValue fp =
              resolveSWPointerValue(out, SI->getFalseValue(), O, dl, &F);
          if (!cond.isBottom() && !cond.containsZero())
            ptrRes = tp;
          else if (cond.isSingleton() && cond.singletonBits() == 0)
            ptrRes = fp;
          else
            ptrRes = tp.join(fp);
        }
        out.setPointer(&I, ptrRes);
      } else if (I.getType()->isIntegerTy() &&
                 I.getType()->getIntegerBitWidth() <= 64) {
        out.set(&I, transferSplitWrappedScalar(I, out, O, dl, wrapPolicy_));
        if (out.isBottom())
          return out;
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
        out = refineSWForCondition(std::move(out), br->getCondition(), true, O,
                                   dl);
      } else if (br->getSuccessor(1) == t.target) {
        out = refineSWForCondition(std::move(out), br->getCondition(), false, O,
                                   dl);
      } else {
        return bottom();
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      if (cond && cond->getType()->isIntegerTy() &&
          cond->getType()->getIntegerBitWidth() <= 64) {
        const unsigned cw = swBitWidth(cond);
        const uint64_t cm = SplitWrappedInterval::maskForWidth(cw);
        const bool isDefault = (sw->getDefaultDest() == t.target);
        if (isDefault) {
          std::vector<uint64_t> excluded;
          for (const auto &c : sw->cases()) {
            if (c.getCaseSuccessor() != t.target)
              excluded.push_back(c.getCaseValue()->getZExtValue() & cm);
          }
          if (!excluded.empty()) {
            SplitWrappedInterval cur = getSplitWrapped(out, cond);
            // Repeatedly trim excluded endpoints (order-independent fixpoint).
            bool changed = true;
            while (changed && !cur.isBottom()) {
              changed = false;
              for (uint64_t v : excluded) {
                SplitWrappedInterval next = cur.excludePoint(v);
                if (next != cur) {
                  cur = next;
                  changed = true;
                }
              }
            }
            if (cur.isBottom())
              return bottom();
            tightenSWOperand(out, cond, cur);
          }
        } else {
          SplitWrappedInterval matched = SplitWrappedInterval::bottom(cw);
          bool targetIsCase = false;
          for (const auto &c : sw->cases()) {
            if (c.getCaseSuccessor() == t.target) {
              targetIsCase = true;
              matched = matched.join(SplitWrappedInterval::point(
                  c.getCaseValue()->getZExtValue(), cw));
            }
          }
          if (!targetIsCase)
            return bottom();
          if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond)) {
            bool hits = false;
            const uint64_t cv = C->getZExtValue() & cm;
            for (const auto &c : sw->cases()) {
              if (c.getCaseSuccessor() == t.target &&
                  (c.getCaseValue()->getZExtValue() & cm) == cv) {
                hits = true;
                break;
              }
            }
            if (!hits)
              return bottom();
          } else {
            tightenSWOperand(out, cond, matched);
          }
        }
      }
    }
    if (out.isBottom())
      return out;

    if (t.target) {
      std::vector<std::pair<const llvm::PHINode *, SplitWrappedInterval>>
          updates;
      std::vector<std::pair<const llvm::PHINode *, PointerAbstractValue>>
          ptrUpdates;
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
          ptrUpdates.emplace_back(phi, resolveSWPointerValue(
                                           out, inc, O, dl,
                                           t.target->getParent()));
        } else if (phi->getType()->isIntegerTy() &&
                   phi->getType()->getIntegerBitWidth() <= 64) {
          updates.emplace_back(phi, getSplitWrapped(out, inc));
        }
      }
      for (const auto &u : updates)
        out.set(u.first, u.second);
      for (const auto &u : ptrUpdates)
        out.setPointer(u.first, u.second);
    } else if (t.targetOrdinal == 0 && !F.empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          const llvm::Value *retVal = ret->getReturnValue();
          if (retVal->getType()->isPointerTy()) {
            out.setPointer(&F.getEntryBlock(),
                           resolveSWPointerValue(out, retVal, O, dl, &F));
          } else if (retVal->getType()->isIntegerTy() &&
                     retVal->getType()->getIntegerBitWidth() <= 64) {
            out.set(&F.getEntryBlock(), getSplitWrapped(out, retVal));
          }
        }
      }
    }
  }

  return out;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::backwardPost(
    const Transition &t, const State &preInvariant,
    const State &postState) const {
  return BackwardTransfer<SplitWrappedIntervalDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

SplitWrappedIntervalState
SplitWrappedIntervalDomain::forget(State s, const llvm::Value *v) const {
  if (s.isBottom() || !v)
    return s;
  s.set(v, SplitWrappedInterval::top());
  s.setPointer(v, PointerAbstractValue::top());
  return s;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::forget(
    State s, const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom())
    return s;
  for (const llvm::Value *v : vars) {
    if (!v)
      continue;
    s.set(v, SplitWrappedInterval::top());
    s.setPointer(v, PointerAbstractValue::top());
  }
  return s;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::project(
    State s, const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom())
    return s;
  if (!s.values().empty()) {
    std::vector<const llvm::Value *> drop;
    for (const auto &kv : s.values()) {
      if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
        drop.push_back(kv.first);
    }
    for (const llvm::Value *v : drop)
      s.set(v, SplitWrappedInterval::top());
  }
  if (!s.pointers().empty()) {
    std::vector<const llvm::Value *> drop;
    for (const auto &kv : s.pointers()) {
      if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
        drop.push_back(kv.first);
    }
    for (const llvm::Value *v : drop)
      s.setPointer(v, PointerAbstractValue::top());
  }
  return s;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;
  const State before = s;
  for (const auto &entry : names) {
    s.set(entry.first, SplitWrappedInterval::top());
    s.set(entry.second, SplitWrappedInterval::top());
    s.setPointer(entry.first, PointerAbstractValue::top());
    s.setPointer(entry.second, PointerAbstractValue::top());
  }
  for (const auto &entry : names) {
    if (auto sw = before.get(entry.first))
      s.set(entry.second, *sw);
    if (auto pv = before.getPointer(entry.first))
      s.setPointer(entry.second, *pv);
  }
  return s;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::expand(
    State s, const llvm::Value *var, const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s = forget(std::move(s), newVar);
  if (auto sw = s.get(var))
    s.set(newVar, *sw);
  if (auto pv = s.getPointer(var))
    s.setPointer(newVar, *pv);
  return s;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::minimize(State s) const {
  if (s.isBottom())
    return bottom();
  if (!s.values_.empty()) {
    auto &m = s.values_.write();
    domain_transform::pruneExplicitTop(
        m, [](const SplitWrappedInterval &sw) { return sw.isTop(); });
    if (m.empty())
      s.values_.clear();
  }
  if (!s.pointers_.empty()) {
    auto &m = s.pointers_.write();
    domain_transform::pruneExplicitTop(
        m, [](const PointerAbstractValue &pv) { return pv.isTop(); });
    if (m.empty())
      s.pointers_.clear();
  }
  return s;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::postCall(
    const Transition &t, const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller =
      t.source ? t.source->getParent() : t.call->getFunction();
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  if (!callerState.values().empty()) {
    auto &pv = projected.values_.write();
    pv.reserve(callerState.values().size() + t.callee->arg_size());
    for (const auto &kv : callerState.values()) {
      if (!isSWFunctionLocalValue(caller, kv.first))
        pv.try_emplace(kv.first, kv.second);
    }
    if (pv.empty())
      projected.values_.clear();
  }
  if (!callerState.pointers().empty()) {
    auto &pp = projected.pointers_.write();
    pp.reserve(callerState.pointers().size() + t.callee->arg_size());
    for (const auto &kv : callerState.pointers()) {
      if (!isSWFunctionLocalValue(caller, kv.first))
        pp.try_emplace(kv.first, kv.second);
    }
    if (pp.empty())
      projected.pointers_.clear();
  }
  projected.regionMemory_ = callerState.regionMemory_;
  projected.pointerRegionMemory_ = callerState.pointerRegionMemory_;
  projected.zeroInitRegions_ = callerState.zeroInitRegions_;
  if (O) {
    const symabs_ai::FunctionMemoryFootprint *fp =
        t.callee ? &O->getTransitiveFunctionFootprint(*t.callee) : nullptr;
    const bool filterByFootprint =
        fp && !fp->readsUnknownMemory && !fp->modifiesUnknownMemory;
    auto inaccessible = [&](uint32_t id) {
      if ((caller && O->isStrictlyLocalTo(id, *caller)) ||
          O->isLocalAllocaOf(id, *t.callee))
        return true;
      if (filterByFootprint) {
        const uint32_t canon = O->canonicalizeRegionId(id);
        return fp->readRegions.count(canon) == 0 &&
               fp->modifiedRegions.count(canon) == 0;
      }
      return false;
    };
    auto drop = [&](const RegionKey &k) { return inaccessible(k.regionId); };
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
  unsigned actualIdx = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIdx >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(actualIdx);
    if (formal.getType()->isPointerTy()) {
      projected.setPointer(
          &formal, resolveSWPointerValue(callerState, actual, O, dl, caller));
    } else if (formal.getType()->isIntegerTy() &&
               formal.getType()->getIntegerBitWidth() <= 64) {
      projected.set(&formal, getSplitWrapped(callerState, actual));
    }
    ++actualIdx;
  }
  return projected;
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::postReturn(
    const Transition &t, const State &callerState,
    const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  const llvm::Function *caller =
      t.source ? t.source->getParent()
               : (t.call ? t.call->getFunction() : nullptr);
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  out.regionMemory_ = calleeSummary.regionMemory_;
  out.pointerRegionMemory_ = calleeSummary.pointerRegionMemory_;
  out.zeroInitRegions_ = calleeSummary.zeroInitRegions_;
  const symabs_ai::FunctionMemoryFootprint *fp =
      (O && callee) ? &O->getTransitiveFunctionFootprint(*callee) : nullptr;
  auto isPreservedFromCaller = [&](uint32_t id) {
    if (!O)
      return false;
    if (caller && O->isStrictlyLocalTo(id, *caller))
      return true;
    if (callee && O->isLocalAllocaOf(id, *callee))
      return false;
    if (fp && !fp->modifiesUnknownMemory) {
      const uint32_t canon = O->canonicalizeRegionId(id);
      return fp->modifiedRegions.count(canon) == 0;
    }
    return false;
  };
  if (O) {
    auto inaccessible = [&](uint32_t id) {
      return (callee && O->isLocalAllocaOf(id, *callee)) ||
             isPreservedFromCaller(id);
    };
    auto drop = [&](const RegionKey &k) { return inaccessible(k.regionId); };
    if (!out.regionMemoryRead().empty())
      out.regionMemory().eraseIf(drop);
    if (!out.pointerRegionMemoryRead().empty())
      out.pointerRegionMemory().eraseIf(drop);
    if (!out.zeroInitRegionsRead().empty()) {
      bool any = false;
      for (uint32_t z : out.zeroInitRegionsRead()) {
        if (inaccessible(z)) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &zr = out.zeroInitRegions();
        for (auto it = zr.begin(); it != zr.end();) {
          if (inaccessible(*it))
            it = zr.erase(it);
          else
            ++it;
        }
      }
    }
  }
  if (O &&
      (!callerState.regionMemoryRead().empty() ||
       !callerState.pointerRegionMemoryRead().empty() ||
       !callerState.zeroInitRegionsRead().empty())) {
    std::set<uint32_t> preservedRegions;
    auto collect = [&](const auto &memory) {
      for (const auto &kv : memory.entries())
        if (isPreservedFromCaller(kv.first.regionId))
          preservedRegions.insert(kv.first.regionId);
      for (const auto &kv : memory.smashedEntries())
        if (isPreservedFromCaller(kv.first))
          preservedRegions.insert(kv.first);
    };
    collect(callerState.regionMemoryRead());
    collect(callerState.pointerRegionMemoryRead());
    for (uint32_t region : callerState.zeroInitRegionsRead()) {
      if (isPreservedFromCaller(region)) {
        preservedRegions.insert(region);
        out.zeroInitRegions().insert(region);
      }
    }
    for (uint32_t region : preservedRegions) {
      if (!callerState.regionMemoryRead().empty())
        out.regionMemory().copyRegionFrom(callerState.regionMemoryRead(),
                                          region);
      if (!callerState.pointerRegionMemoryRead().empty())
        out.pointerRegionMemory().copyRegionFrom(
            callerState.pointerRegionMemoryRead(), region);
    }
  }

  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    if (t.call->getType()->isPointerTy()) {
      if (!callee->empty()) {
        if (const auto retSlot =
                calleeSummary.getPointer(&callee->getEntryBlock())) {
          out.setPointer(t.call, *retSlot);
          return out;
        }
      }
      PointerAbstractValue acc = PointerAbstractValue::bottom();
      for (const llvm::BasicBlock &bb : *callee) {
        if (const auto *ret =
                llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
            ret && ret->getNumOperands() > 0) {
          PointerAbstractValue p = resolveSWPointerValue(
              calleeSummary, ret->getReturnValue(), O, dl, callee);
          acc = acc.isBottom() ? p : acc.join(p);
        }
      }
      out.setPointer(t.call,
                     acc.isBottom() ? PointerAbstractValue::top() : acc);
    } else if (t.call->getType()->isIntegerTy() &&
               t.call->getType()->getIntegerBitWidth() <= 64) {
      const unsigned bw = swBitWidth(t.call);
      if (!callee->empty()) {
        if (const auto retSlot = calleeSummary.get(&callee->getEntryBlock());
            retSlot && retSlot->width() == bw) {
          out.set(t.call, *retSlot);
          return out;
        }
      }
      SplitWrappedInterval acc = SplitWrappedInterval::bottom(bw);
      for (const llvm::BasicBlock &bb : *callee) {
        if (const auto *ret =
                llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
            ret && ret->getNumOperands() > 0) {
          SplitWrappedInterval sw =
              getSplitWrapped(calleeSummary, ret->getReturnValue());
          acc = acc.isBottom() ? sw : acc.join(sw);
        }
      }
      out.set(t.call, acc.isBottom() ? SplitWrappedInterval::top(bw) : acc);
    }
  }
  return out;
}

SplitWrappedInterval
SplitWrappedIntervalDomain::querySplitWrapped(const State &state,
                                              const llvm::Value *v) {
  return getSplitWrapped(state, v);
}

Interval SplitWrappedIntervalDomain::queryInterval(const State &state,
                                                   const llvm::Value *v) {
  return getSWSignedInterval(state, v);
}

Interval
SplitWrappedIntervalDomain::queryUnsignedInterval(const State &state,
                                                  const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (state.isBottom())
    return Interval::bottom();
  if (!v->getType()->isIntegerTy() || v->getType()->getIntegerBitWidth() > 64)
    return Interval::top();
  return getSplitWrapped(state, v).toUnsignedInterval();
}

PointerAbstractValue SplitWrappedIntervalDomain::queryPointer(
    const State &state, const llvm::Value *v, const HeapRegionOracle *oracle) {
  const llvm::Module *M = nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(v)) {
    F = I->getFunction();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(v)) {
    F = Arg->getParent();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalValue>(v)) {
    M = GV->getParent();
  }
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return resolveSWPointerValue(state, v, oracle, dl, F);
}

void SplitWrappedIntervalDomain::refineSplitWrapped(
    State &state, const llvm::Value *v, const SplitWrappedInterval &sw) {
  if (sw.isBottom()) {
    state.setBottom(true);
    return;
  }
  tightenSWOperand(state, v, sw);
}

void SplitWrappedIntervalDomain::refineInterval(State &state,
                                                const llvm::Value *v,
                                                const Interval &iv) {
  if (iv.isBottom()) {
    state.setBottom(true);
    return;
  }
  if (!v || !v->getType()->isIntegerTy() ||
      v->getType()->getIntegerBitWidth() > 64)
    return;
  const unsigned bw = swBitWidth(v);
  tightenSWOperand(state, v, splitWrappedFromSignedInterval(iv, bw));
}

SplitWrappedIntervalState SplitWrappedIntervalDomain::assumeCondition(
    const State &in, const llvm::Value *condition, bool truthy) const {
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return refineSWForCondition(in, condition, truthy, O, dl);
}

void SplitWrappedIntervalState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  const auto &vals = values_.read();
  if (vals.empty() && pointers_.empty()) {
    out << "  top\n";
    return;
  }
  for (const auto &kv : vals) {
    const llvm::Value *v = kv.first;
    out << "  ";
    if (v && v->hasName())
      out << "%" << v->getName();
    else
      out << v;
    out << " : ";
    kv.second.print(out);
    out << "\n";
  }
}

//===----------------------------------------------------------------------===//
// ReducedSplitWrappedKnownBitsDomain implementation
//===----------------------------------------------------------------------===//

void ReducedSplitWrappedKnownBitsState::print(llvm::raw_ostream &out) const {
  if (isBottom()) {
    out << "  bottom\n";
    return;
  }
  out << "SplitWrapped:\n";
  splitWrapped.print(out);
  out << "KnownBits:\n";
  knownBits.print(out);
}

void ReducedSplitWrappedKnownBitsDomain::reduceVariable(State &state,
                                                        const llvm::Value *v) {
  if (state.isBottom() || !v || llvm::isa<llvm::Constant>(v))
    return;
  if (v->getType()->isIntegerTy() && v->getType()->getIntegerBitWidth() > 64)
    return;

  const auto &swMap = state.splitWrapped.values();
  const auto &kbMap = state.knownBits.values();
  auto swIt = swMap.find(v);
  auto kbIt = kbMap.find(v);
  if (swIt == swMap.end() && kbIt == kbMap.end())
    return;

  if (swIt != swMap.end() && kbIt == kbMap.end() &&
      swIt->second.hasH0() && swIt->second.hasH1())
    return;
  if (swIt != swMap.end() && kbIt != kbMap.end() &&
      swIt->second.isSingleton() && kbIt->second.bitWidth() <= 64 &&
      kbIt->second.isConstant() &&
      kbIt->second.oneWord64() == swIt->second.singletonBits())
    return;

  unsigned w = 64;
  if (v->getType()->isIntegerTy()) {
    w = v->getType()->getIntegerBitWidth();
  } else if (swIt != swMap.end()) {
    w = swIt->second.width();
  } else if (kbIt != kbMap.end() && kbIt->second.bitWidth() <= 64) {
    w = kbIt->second.bitWidth();
  } else {
    return;
  }

  SplitWrappedInterval sw =
      (swIt != swMap.end()) ? swIt->second : SplitWrappedInterval::top(w);
  KnownBitsValue kb =
      (kbIt != kbMap.end()) ? kbIt->second : KnownBitsValue::top(w);
  if (sw.width() != w || kb.bitWidth() != w)
    return;

  if (SplitWrappedInterval::reduceWithKnownBits(sw, kb)) {
    if (sw.isBottom() || kb.isBottom()) {
      state.setBottom(true);
      return;
    }
    state.splitWrapped.set(v, std::move(sw));
    state.knownBits.set(v, std::move(kb));
  }
}

namespace {

void reduceRegionMemoryCells(ReducedSplitWrappedKnownBitsState &state) {
  if (state.isBottom())
    return;
  const auto &swRM = state.splitWrapped.regionMemoryRead();
  const auto &kbRM = state.knownBits.regionMemoryRead();
  if (swRM.empty() && kbRM.empty())
    return;
  llvm::SmallVector<RegionKey, 16> keys;
  keys.reserve(swRM.entries().size() + kbRM.entries().size());
  for (const auto &kv : swRM.entries())
    keys.push_back(kv.first);
  for (const auto &kv : kbRM.entries()) {
    if (swRM.entries().count(kv.first) == 0)
      keys.push_back(kv.first);
  }
  for (const RegionKey &k : keys) {
    SplitWrappedInterval sw = state.splitWrapped.regionMemoryRead().lookup(k);
    KnownBitsValue kb = state.knownBits.regionMemoryRead().lookup(k);
    if (sw.isTop() && kb.isTop())
      continue;
    if (kb.bitWidth() > 64)
      continue;
    if (SplitWrappedInterval::reduceWithKnownBits(sw, kb)) {
      if (sw.isBottom() || kb.isBottom()) {
        state.setBottom(true);
        return;
      }
      state.splitWrapped.regionMemory().refineCellWithFn(
          k, sw,
          [](const SplitWrappedInterval &a, const SplitWrappedInterval &b) {
            return a.meet(b);
          });
      state.knownBits.regionMemory().refineCellWithFn(
          k, kb, [](const KnownBitsValue &a, const KnownBitsValue &b) {
            return a.meet(b);
          });
    }
  }
}

void collectConditionVars(
    const llvm::Value *expr,
    llvm::SmallVectorImpl<const llvm::Value *> &outVars,
    llvm::SmallPtrSetImpl<const llvm::Value *> &seen, unsigned depth = 0) {
  if (!expr || depth > 8 || llvm::isa<llvm::Constant>(expr))
    return;
  if (!seen.insert(expr).second)
    return;
  if (expr->getType()->isIntegerTy() &&
      expr->getType()->getIntegerBitWidth() <= 64)
    outVars.push_back(expr);
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(expr)) {
    if (llvm::isa<llvm::ICmpInst>(I) || llvm::isa<llvm::BinaryOperator>(I) ||
        llvm::isa<llvm::CastInst>(I) || llvm::isa<llvm::SelectInst>(I)) {
      for (const llvm::Value *op : I->operands())
        collectConditionVars(op, outVars, seen, depth + 1);
    }
  }
}

} // namespace

void ReducedSplitWrappedKnownBitsDomain::reduce(State &state) {
  if (state.isBottom()) {
    state.isReduced = true;
    return;
  }
  const auto &swVals = state.splitWrapped.values();
  const auto &kbVals = state.knownBits.values();
  if (!swVals.empty() || !kbVals.empty()) {
    llvm::SmallVector<const llvm::Value *, 32> vars;
    vars.reserve(swVals.size() + kbVals.size());
    for (const auto &kv : swVals)
      vars.push_back(kv.first);
    for (const auto &kv : kbVals) {
      if (swVals.find(kv.first) == swVals.end())
        vars.push_back(kv.first);
    }
    for (const llvm::Value *v : vars) {
      reduceVariable(state, v);
      if (state.isBottom()) {
        state.isReduced = true;
        return;
      }
    }
  }
  reduceRegionMemoryCells(state);
  state.isReduced = true;
}

bool ReducedSplitWrappedKnownBitsDomain::leq(const State &a,
                                             const State &b) const {
  if (&a == &b || a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  return swDomain_.leq(a.splitWrapped, b.splitWrapped) &&
         kbDomain_.leq(a.knownBits, b.knownBits);
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::join(const State &a, const State &b) const {
  if (&a == &b)
    return a;
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  if (a.isReduced && b.isReduced) {
    State res(swDomain_.join(a.splitWrapped, b.splitWrapped),
              kbDomain_.join(a.knownBits, b.knownBits), false);
    if ((!res.splitWrapped.regionMemoryRead().empty() ||
         !res.knownBits.regionMemoryRead().empty()) &&
        (!a.splitWrapped.sameRegionMemoryBacking(b.splitWrapped) ||
         a.knownBits.regionMemoryRead() != b.knownBits.regionMemoryRead())) {
      reduceRegionMemoryCells(res);
    }
    res.isReduced = true;
    return res;
  }
  State res(swDomain_.join(a.splitWrapped, b.splitWrapped),
            kbDomain_.join(a.knownBits, b.knownBits), false);
  reduce(res);
  return res;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::meet(const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  if (&a == &b)
    return a;
  State res(swDomain_.meet(a.splitWrapped, b.splitWrapped),
            kbDomain_.meet(a.knownBits, b.knownBits), false);
  if (a.isReduced && b.isReduced &&
      a.splitWrapped.sameValuesBacking(b.splitWrapped) &&
      a.knownBits.sameValuesBacking(b.knownBits) &&
      a.splitWrapped.sameRegionMemoryBacking(b.splitWrapped) &&
      a.knownBits.regionMemoryRead() == b.knownBits.regionMemoryRead()) {
    res.isReduced = true;
    return res;
  }
  reduce(res);
  return res;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::widen(const State &previous,
                                          const State &next) const {
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  // Delay reduction on widen to preserve widening termination.
  return State(swDomain_.widen(previous.splitWrapped, next.splitWrapped),
               kbDomain_.widen(previous.knownBits, next.knownBits), false);
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::widenWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  // Delay reduction on widenWithThresholds to preserve widening termination.
  return State(swDomain_.widenWithThresholds(previous.splitWrapped,
                                             next.splitWrapped, thresholds),
               kbDomain_.widen(previous.knownBits, next.knownBits), false);
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::narrow(const State &previous,
                                           const State &next) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  if (&previous == &next && previous.isReduced)
    return previous;
  State res(swDomain_.narrow(previous.splitWrapped, next.splitWrapped),
            kbDomain_.narrow(previous.knownBits, next.knownBits), false);
  reduce(res);
  return res;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::narrowWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  State res(swDomain_.narrowWithThresholds(previous.splitWrapped,
                                           next.splitWrapped, thresholds),
            kbDomain_.narrow(previous.knownBits, next.knownBits), false);
  reduce(res);
  return res;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::post(const Transition &t,
                                         const State &in) const {
  if (in.isBottom())
    return in;
  State res(swDomain_.post(t, in.splitWrapped),
            kbDomain_.post(t, in.knownBits), false);
  if (res.isBottom()) {
    res.isReduced = true;
    return res;
  }
  if (!in.isReduced || t.kind != TransitionKind::Edge || !t.source) {
    reduce(res);
    return res;
  }

  const bool trackMem = !res.splitWrapped.regionMemoryRead().empty() ||
                        !res.knownBits.regionMemoryRead().empty();
  if (!trackMem && res.splitWrapped.values().empty() &&
      res.knownBits.values().empty()) {
    res.isReduced = true;
    return res;
  }

  bool wroteMem = false;
  llvm::SmallVector<const llvm::Value *, 16> condVars;
  llvm::SmallPtrSet<const llvm::Value *, 16> condSeen;

  auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;
  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    if (trackMem && I.mayWriteToMemory())
      wroteMem = true;
    if (I.getType()->isIntegerTy() && I.getType()->getIntegerBitWidth() <= 64) {
      reduceVariable(res, &I);
      if (res.isBottom())
        return res;
    } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (CB->arg_size() >= 1) {
        const llvm::Function *callee = CB->getCalledFunction();
        if (!callee && CB->getCalledOperand())
          callee = llvm::dyn_cast<llvm::Function>(
              CB->getCalledOperand()->stripPointerCasts());
        if (callee) {
          bool isAssume = callee->getIntrinsicID() == llvm::Intrinsic::assume;
          if (!isAssume) {
            const llvm::StringRef cname = callee->getName();
            isAssume =
                (cname == "__VERIFIER_assume" || cname == "__CPROVER_assume");
          }
          if (isAssume)
            collectConditionVars(CB->getArgOperand(0), condVars, condSeen);
        }
      }
    }
  }
  if (t.stopBefore == nullptr && t.landsAtBlockEntry()) {
    const llvm::Instruction *term = t.source->getTerminator();
    if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term);
        br && br->isConditional() && br->getSuccessor(0) != br->getSuccessor(1)) {
      collectConditionVars(br->getCondition(), condVars, condSeen);
    } else if (const auto *sw = llvm::dyn_cast_or_null<llvm::SwitchInst>(term)) {
      if (const llvm::Value *cond = sw->getCondition()) {
        if (cond->getType()->isIntegerTy() &&
            cond->getType()->getIntegerBitWidth() <= 64) {
          reduceVariable(res, cond);
          if (res.isBottom())
            return res;
        }
      }
    }
    if (t.target) {
      for (const llvm::Instruction &I : *t.target) {
        if (!llvm::isa<llvm::PHINode>(&I))
          break;
        if (I.getType()->isIntegerTy() &&
            I.getType()->getIntegerBitWidth() <= 64) {
          reduceVariable(res, &I);
          if (res.isBottom())
            return res;
        }
      }
    } else if (t.targetOrdinal == 0) {
      const llvm::Function &F = *t.source->getParent();
      if (!F.empty()) {
        if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
                t.source->getTerminator());
            ret && ret->getNumOperands() > 0 &&
            ret->getReturnValue()->getType()->isIntegerTy() &&
            ret->getReturnValue()->getType()->getIntegerBitWidth() <= 64) {
          reduceVariable(res, &F.getEntryBlock());
          if (res.isBottom())
            return res;
        }
      }
    }
  }
  for (const llvm::Value *cv : condVars) {
    reduceVariable(res, cv);
    if (res.isBottom())
      return res;
  }
  if (wroteMem) {
    reduceRegionMemoryCells(res);
    if (res.isBottom())
      return res;
  }
  res.isReduced = true;
  return res;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::postCall(const Transition &t,
                                             const State &callerState) const {
  if (callerState.isBottom())
    return callerState;
  State res(swDomain_.postCall(t, callerState.splitWrapped),
            kbDomain_.postCall(t, callerState.knownBits), false);
  if (res.isBottom()) {
    res.isReduced = true;
    return res;
  }
  if (callerState.isReduced && t.callee) {
    for (const llvm::Argument &formal : t.callee->args()) {
      if (formal.getType()->isIntegerTy() &&
          formal.getType()->getIntegerBitWidth() <= 64) {
        reduceVariable(res, &formal);
        if (res.isBottom())
          return res;
      }
    }
    res.isReduced = true;
    return res;
  }
  reduce(res);
  return res;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::postReturn(
    const Transition &t, const State &callerState,
    const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State res(swDomain_.postReturn(t, callerState.splitWrapped,
                                 calleeSummary.splitWrapped),
            kbDomain_.postReturn(t, callerState.knownBits,
                                 calleeSummary.knownBits),
            false);
  if (res.isBottom()) {
    res.isReduced = true;
    return res;
  }
  if (callerState.isReduced && calleeSummary.isReduced) {
    if (t.call && t.call->getType()->isIntegerTy() &&
        t.call->getType()->getIntegerBitWidth() <= 64) {
      reduceVariable(res, t.call);
      if (res.isBottom())
        return res;
    }
    reduceRegionMemoryCells(res);
    res.isReduced = true;
    return res;
  }
  reduce(res);
  return res;
}

SplitWrappedInterval
ReducedSplitWrappedKnownBitsDomain::querySplitWrapped(const State &state,
                                                      const llvm::Value *v) {
  if (state.isBottom())
    return SplitWrappedInterval::bottom(swBitWidth(v));
  SplitWrappedInterval sw =
      SplitWrappedIntervalDomain::querySplitWrapped(state.splitWrapped, v);
  if (v && v->getType()->isIntegerTy() &&
      v->getType()->getIntegerBitWidth() <= 64) {
    KnownBitsValue kb = KnownBitsDomain::queryKnownBits(state.knownBits, v);
    SplitWrappedInterval::reduceWithKnownBits(sw, kb);
  }
  return sw;
}

KnownBitsValue
ReducedSplitWrappedKnownBitsDomain::queryKnownBits(const State &state,
                                                   const llvm::Value *v) {
  if (state.isBottom())
    return KnownBitsValue::bottom(
        v && v->getType()->isIntegerTy() ? v->getType()->getIntegerBitWidth()
                                         : 64);
  KnownBitsValue kb = KnownBitsDomain::queryKnownBits(state.knownBits, v);
  if (v && v->getType()->isIntegerTy() &&
      v->getType()->getIntegerBitWidth() <= 64) {
    SplitWrappedInterval sw =
        SplitWrappedIntervalDomain::querySplitWrapped(state.splitWrapped, v);
    SplitWrappedInterval::reduceWithKnownBits(sw, kb);
  }
  return kb;
}

Interval
ReducedSplitWrappedKnownBitsDomain::queryInterval(const State &state,
                                                  const llvm::Value *v) {
  if (state.isBottom())
    return Interval::bottom();
  if (!v || !v->getType()->isIntegerTy())
    return Interval::top();
  if (v->getType()->getIntegerBitWidth() <= 64)
    return querySplitWrapped(state, v).toSignedInterval();
  return queryKnownBits(state, v).toSignedInterval();
}

Interval
ReducedSplitWrappedKnownBitsDomain::queryUnsignedInterval(const State &state,
                                                          const llvm::Value *v) {
  if (state.isBottom())
    return Interval::bottom();
  if (!v || !v->getType()->isIntegerTy())
    return Interval::top();
  if (v->getType()->getIntegerBitWidth() <= 64)
    return querySplitWrapped(state, v).toUnsignedInterval();
  return queryKnownBits(state, v).toUnsignedInterval();
}

PointerAbstractValue ReducedSplitWrappedKnownBitsDomain::queryPointer(
    const State &state, const llvm::Value *v, const HeapRegionOracle *oracle) {
  return SplitWrappedIntervalDomain::queryPointer(state.splitWrapped, v,
                                                  oracle);
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::assumeCondition(
    const State &in, const llvm::Value *condition, bool truthy) const {
  if (in.isBottom())
    return in;
  State res(swDomain_.assumeCondition(in.splitWrapped, condition, truthy),
            kbDomain_.assumeCondition(in.knownBits, condition, truthy), false);
  if (res.isBottom()) {
    res.isReduced = true;
    return res;
  }
  if (in.isReduced) {
    llvm::SmallVector<const llvm::Value *, 16> condVars;
    llvm::SmallPtrSet<const llvm::Value *, 16> condSeen;
    collectConditionVars(condition, condVars, condSeen);
    for (const llvm::Value *cv : condVars) {
      reduceVariable(res, cv);
      if (res.isBottom())
        return res;
    }
    res.isReduced = true;
    return res;
  }
  reduce(res);
  return res;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::backwardPost(const Transition &t,
                                                 const State &preInvariant,
                                                 const State &postState) const {
  if (isBottom(preInvariant) || isBottom(postState))
    return bottom();
  State res(swDomain_.backwardPost(t, preInvariant.splitWrapped,
                                   postState.splitWrapped),
            kbDomain_.backwardPost(t, preInvariant.knownBits,
                                   postState.knownBits),
            false);
  reduce(res);
  return res;
}

std::vector<const llvm::Value *>
ReducedSplitWrappedKnownBitsDomain::trackedVariables(const State &state) {
  std::set<const llvm::Value *, std::less<const llvm::Value *>> seen;
  for (const llvm::Value *v :
       SplitWrappedIntervalDomain::trackedVariables(state.splitWrapped))
    seen.insert(v);
  for (const llvm::Value *v : KnownBitsDomain::trackedVariables(state.knownBits))
    seen.insert(v);
  return {seen.begin(), seen.end()};
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::forget(State s, const llvm::Value *v) const {
  if (isBottom(s))
    return bottom();
  s.splitWrapped = swDomain_.forget(std::move(s.splitWrapped), v);
  s.knownBits = kbDomain_.forget(std::move(s.knownBits), v);
  return s;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::forget(
    State s, const std::vector<const llvm::Value *> &vars) const {
  if (isBottom(s))
    return bottom();
  s.splitWrapped = swDomain_.forget(std::move(s.splitWrapped), vars);
  s.knownBits = kbDomain_.forget(std::move(s.knownBits), vars);
  return s;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::project(
    State s, const std::set<const llvm::Value *> &keep) const {
  if (isBottom(s))
    return bottom();
  s.splitWrapped = swDomain_.project(std::move(s.splitWrapped), keep);
  s.knownBits = kbDomain_.project(std::move(s.knownBits), keep);
  return s;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (isBottom(s) || names.empty())
    return s;
  s.splitWrapped = swDomain_.rename(std::move(s.splitWrapped), names);
  s.knownBits = kbDomain_.rename(std::move(s.knownBits), names);
  return s;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::expand(State s, const llvm::Value *var,
                                           const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (isBottom(s) || var == newVar)
    return s;
  s.splitWrapped = swDomain_.expand(std::move(s.splitWrapped), var, newVar);
  s.knownBits = kbDomain_.expand(std::move(s.knownBits), var, newVar);
  reduceVariable(s, newVar);
  return s;
}

ReducedSplitWrappedKnownBitsState
ReducedSplitWrappedKnownBitsDomain::minimize(State s) const {
  if (isBottom(s))
    return bottom();
  s.splitWrapped = swDomain_.minimize(std::move(s.splitWrapped));
  s.knownBits = kbDomain_.minimize(std::move(s.knownBits));
  reduce(s);
  return s;
}
