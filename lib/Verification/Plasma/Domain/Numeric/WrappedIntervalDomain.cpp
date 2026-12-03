//===-- Verification/Plasma/Domain/WrappedIntervalDomain.cpp ----------------===//
//
// Modular wrapped interval abstract domain (Navas et al. VMCAI 2012) with
// region memory, first-class pointer tracking, affine origin backward
// refinement for unsigned range checks, threshold widening, and narrowing.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"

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
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <stdexcept>

using namespace lotus::plasma;

//===----------------------------------------------------------------------===//
// WrappedInterval circle lattice operations
//===----------------------------------------------------------------------===//

WrappedInterval WrappedInterval::join(const WrappedInterval &other) const {
  if (isBottom())
    return other;
  if (other.isBottom())
    return *this;
  const unsigned w = std::max(width_, other.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = other.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;
  if (a.leq(b))
    return b;

  const uint64_t m = maskForWidth(w);
  const bool bLoInA = a.contains(b.lo_);
  const bool aLoInB = b.contains(a.lo_);
  if (bLoInA && aLoInB)
    return top(w);
  if (bLoInA)
    return makeRange(a.lo_, b.hi_, w);
  if (aLoInB)
    return makeRange(b.lo_, a.hi_, w);

  const uint64_t gapAB = (b.lo_ - a.hi_) & m;
  const uint64_t gapBA = (a.lo_ - b.hi_) & m;
  if (gapAB < gapBA)
    return makeRange(a.lo_, b.hi_, w);
  if (gapBA < gapAB)
    return makeRange(b.lo_, a.hi_, w);
  return (a.lo_ <= b.lo_) ? makeRange(a.lo_, b.hi_, w)
                          : makeRange(b.lo_, a.hi_, w);
}

WrappedInterval WrappedInterval::meet(const WrappedInterval &other) const {
  if (isBottom() || other.isBottom())
    return bottom(std::max(width_, other.width_));
  const unsigned w = std::max(width_, other.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = other.coerceWidth(w);
  if (a.isTop())
    return b;
  if (b.isTop())
    return a;
  if (a.leq(b))
    return a;
  if (b.leq(a))
    return b;

  const bool aLoInB = b.contains(a.lo_);
  const bool aHiInB = b.contains(a.hi_);
  const bool bLoInA = a.contains(b.lo_);
  const bool bHiInA = a.contains(b.hi_);
  if (!aLoInB && !aHiInB && !bLoInA && !bHiInA)
    return bottom(w);
  if (aLoInB && aHiInB && bLoInA && bHiInA) {
    WrappedInterval p1 = makeRange(a.lo_, b.hi_, w);
    WrappedInterval p2 = makeRange(b.lo_, a.hi_, w);
    return p1.join(p2);
  }
  if (aLoInB && bHiInA)
    return makeRange(a.lo_, b.hi_, w);
  if (bLoInA && aHiInB)
    return makeRange(b.lo_, a.hi_, w);
  return (a.cardinality() <= b.cardinality()) ? a : b;
}

WrappedInterval WrappedInterval::widen(const WrappedInterval &next) const {
  return widen(next, 2);
}

WrappedInterval WrappedInterval::widen(const WrappedInterval &next,
                                       unsigned growthFactor) const {
  if (isBottom())
    return next;
  if (next.isBottom())
    return *this;
  const unsigned w = std::max(width_, next.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = next.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;

  const WrappedInterval u = a.join(b);
  if (u.isTop())
    return top(w);

  const __uint128_t maxCard =
      (w >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << w);
  const __uint128_t factor = std::max<unsigned>(2u, growthFactor);
  const __uint128_t cA = a.cardinality();
  const __uint128_t cU = u.cardinality();
  __uint128_t nextCard = std::max(cA * factor, cU);
  if (nextCard * 2 >= maxCard || cU >= (maxCard >> 1))
    return top(w);

  const uint64_t m = maskForWidth(w);
  const uint64_t step = static_cast<uint64_t>(nextCard - 1);
  if (u.lo_ == a.lo_) {
    WrappedInterval candidate = makeRange(a.lo_, (a.lo_ + step) & m, w);
    if (u.leq(candidate))
      return candidate;
  }
  if (u.hi_ == a.hi_) {
    WrappedInterval candidate = makeRange((a.hi_ - step) & m, a.hi_, w);
    if (u.leq(candidate))
      return candidate;
  }
  return makeRange(u.lo_, (u.lo_ + step) & m, w);
}

WrappedInterval WrappedInterval::widenWithMachineThresholds(
    const WrappedInterval &next,
    const std::vector<MachineInt> &thresholds) const {
  if (thresholds.empty())
    return widen(next);
  if (isBottom())
    return next;
  if (next.isBottom())
    return *this;
  const unsigned w = std::max(width_, next.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = next.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;

  const WrappedInterval u = a.join(b);
  if (u.isTop())
    return top(w);

  const uint64_t m = maskForWidth(w);
  std::vector<uint64_t> circleThresholds;
  circleThresholds.reserve(thresholds.size());
  for (const MachineInt &t : thresholds) {
    if (t.width() == w) {
      circleThresholds.push_back(t.signCast(Signedness::Unsigned).toUInt64() &
                                 m);
    } else if (t.width() < w) {
      MachineInt ext = t.ext(w);
      circleThresholds.push_back(ext.signCast(Signedness::Unsigned).toUInt64() &
                                 m);
    } else if (t.isUnsigned() && t.fitsUInt64()) {
      const uint64_t uv = t.toUInt64();
      if (uv <= m)
        circleThresholds.push_back(uv);
    } else if (t.isSigned() && t.fitsInt64()) {
      const int64_t sv = t.toInt64();
      if (sv >= minSigned(w) && sv <= maxSigned(w))
        circleThresholds.push_back(static_cast<uint64_t>(sv) & m);
    }
  }
  if (circleThresholds.empty())
    return a.widen(b);

  const __uint128_t maxCard =
      (w >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << w);
  const uint64_t uSpan = (u.hi_ - u.lo_) & m;

  // Case 1: only clockwise upper bound grew (u.lo_ == a.lo_).
  if (u.lo_ == a.lo_) {
    std::optional<uint64_t> bestHi;
    uint64_t bestSpan = m;
    for (uint64_t tv : circleThresholds) {
      const uint64_t span = (tv - a.lo_) & m;
      if (span >= uSpan && static_cast<__uint128_t>(span) + 1 < maxCard) {
        if (!bestHi || span < bestSpan) {
          bestHi = tv;
          bestSpan = span;
        }
      }
    }
    if (bestHi) {
      WrappedInterval candidate = makeRange(a.lo_, *bestHi, w);
      if (u.leq(candidate))
        return candidate;
    }
    return a.widen(b);
  }

  // Case 2: only counter-clockwise lower bound grew (u.hi_ == a.hi_).
  if (u.hi_ == a.hi_) {
    std::optional<uint64_t> bestLo;
    uint64_t bestSpan = m;
    for (uint64_t tv : circleThresholds) {
      const uint64_t span = (a.hi_ - tv) & m;
      if (span >= uSpan && static_cast<__uint128_t>(span) + 1 < maxCard) {
        if (!bestLo || span < bestSpan) {
          bestLo = tv;
          bestSpan = span;
        }
      }
    }
    if (bestLo) {
      WrappedInterval candidate = makeRange(*bestLo, a.hi_, w);
      if (u.leq(candidate))
        return candidate;
    }
    return a.widen(b);
  }

  // Case 3: both bounds grew. Snap each endpoint independently to its nearest
  // enclosing threshold if the resulting arc stays strictly smaller than top.
  std::optional<uint64_t> bestHi;
  uint64_t bestHiDist = m;
  for (uint64_t tv : circleThresholds) {
    const uint64_t span = (tv - u.lo_) & m;
    if (span >= uSpan && static_cast<__uint128_t>(span) + 1 < maxCard) {
      const uint64_t dist = span - uSpan;
      if (!bestHi || dist < bestHiDist) {
        bestHi = tv;
        bestHiDist = dist;
      }
    }
  }
  const uint64_t newHi = bestHi.value_or(u.hi_);
  const uint64_t spanToNewHi = (newHi - u.lo_) & m;
  std::optional<uint64_t> bestLo;
  uint64_t bestLoDist = m;
  for (uint64_t tv : circleThresholds) {
    const uint64_t span = (newHi - tv) & m;
    if (span >= spanToNewHi && static_cast<__uint128_t>(span) + 1 < maxCard) {
      const uint64_t dist = span - spanToNewHi;
      if (!bestLo || dist < bestLoDist) {
        bestLo = tv;
        bestLoDist = dist;
      }
    }
  }
  if (bestHi || bestLo) {
    const uint64_t newLo = bestLo.value_or(u.lo_);
    WrappedInterval candidate = makeRange(newLo, newHi, w);
    if (!candidate.isTop() && u.leq(candidate) &&
        candidate.cardinality() > a.cardinality())
      return candidate;
  }
  return a.widen(b);
}

WrappedInterval WrappedInterval::widenWithThresholds(
    const WrappedInterval &next, const std::vector<int64_t> &thresholds) const {
  if (thresholds.empty())
    return widen(next);
  if (isBottom())
    return next;
  if (next.isBottom())
    return *this;
  const unsigned w = std::max(width_, next.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = next.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;

  // If neither crosses south pole (clean signed interval), apply signed
  // threshold widening first.
  if (!a.crossesSouthPole() && !b.crossesSouthPole() && w > 1) {
    Interval ia = a.toSignedInterval();
    Interval ib = b.toSignedInterval();
    Interval iw = ia.widenWithThresholds(ib, thresholds);
    if (iw.lo && iw.hi && *iw.lo >= minSigned(w) && *iw.hi <= maxSigned(w)) {
      return makeRange(static_cast<uint64_t>(*iw.lo),
                       static_cast<uint64_t>(*iw.hi), w);
    }
  }
  // Also try unsigned threshold jump if neither crosses north pole.
  if (!a.crossesNorthPole() && !b.crossesNorthPole() &&
      a.hi_ <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) &&
      b.hi_ <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    Interval ia{static_cast<int64_t>(a.lo_), static_cast<int64_t>(a.hi_),
                false};
    Interval ib{static_cast<int64_t>(b.lo_), static_cast<int64_t>(b.hi_),
                false};
    Interval iw = ia.widenWithThresholds(ib, thresholds);
    if (iw.lo && iw.hi && *iw.lo >= 0 &&
        static_cast<uint64_t>(*iw.hi) <= maskForWidth(w)) {
      return makeRange(static_cast<uint64_t>(*iw.lo),
                       static_cast<uint64_t>(*iw.hi), w);
    }
  }
  // Fallback to circular machine-int thresholds (handles south-pole-crossing,
  // north-pole-crossing, and values > INT64_MAX when wrapped).
  std::vector<MachineInt> mThresholds;
  mThresholds.reserve(thresholds.size());
  const uint64_t m = maskForWidth(w);
  for (int64_t t : thresholds) {
    if (t >= minSigned(w) && t <= maxSigned(w)) {
      mThresholds.push_back(MachineInt::fromInt64(t, w, Signedness::Signed));
    } else if (t >= 0 && static_cast<uint64_t>(t) <= m) {
      mThresholds.push_back(
          MachineInt::fromUInt64(static_cast<uint64_t>(t), w, Signedness::Unsigned));
    }
  }
  if (!mThresholds.empty())
    return a.widenWithMachineThresholds(b, mThresholds);
  return a.widen(b);
}

WrappedInterval WrappedInterval::narrow(const WrappedInterval &next) const {
  const auto intersection = meet(next);
  return intersection.leq(*this) ? intersection : *this;
}

WrappedInterval WrappedInterval::narrowWithThresholds(
    const WrappedInterval &next, const std::vector<int64_t> &thresholds) const {
  const unsigned w = std::max(width_, next.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = next.coerceWidth(w);
  if (a.isBottom() || b.isBottom())
    return bottom(w);
  if (a.isTop())
    return b;
  if (b.isTop())
    return a;
  if (thresholds.empty())
    return a.narrow(b);

  const WrappedInterval inter = a.meet(b);
  if (inter.isBottom())
    return bottom(w);
  if (!inter.leq(a))
    return a;

  const uint64_t m = maskForWidth(w);
  const uint64_t sMin = uint64_t{1} << (w - 1);
  const uint64_t sMax = static_cast<uint64_t>(maxSigned(w)) & m;
  auto isBoundaryOrThreshold = [&](uint64_t v) {
    if (v == 0 || v == m || v == sMin || v == sMax)
      return true;
    const int64_t sv = signExtend(v, w);
    if (std::find(thresholds.begin(), thresholds.end(), sv) != thresholds.end())
      return true;
    if (v <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      const int64_t uv = static_cast<int64_t>(v);
      if (std::find(thresholds.begin(), thresholds.end(), uv) !=
          thresholds.end())
        return true;
    }
    return false;
  };

  uint64_t newLo = a.lo_;
  uint64_t newHi = a.hi_;
  if (inter.lo_ != a.lo_ && isBoundaryOrThreshold(a.lo_))
    newLo = inter.lo_;
  if (inter.hi_ != a.hi_ && isBoundaryOrThreshold(a.hi_))
    newHi = inter.hi_;
  WrappedInterval res = makeRange(newLo, newHi, w);
  if (inter.leq(res) && res.leq(a))
    return res;
  return a;
}

llvm::ConstantRange WrappedInterval::toConstantRange() const {
  if (isBottom())
    return llvm::ConstantRange::getEmpty(width_);
  if (isTop())
    return llvm::ConstantRange::getFull(width_);
  return llvm::ConstantRange::getNonEmpty(llvm::APInt(width_, lo_),
                                          llvm::APInt(width_, hi_) + 1);
}

WrappedInterval WrappedInterval::binary(unsigned opcode,
                                        const WrappedInterval &other,
                                        unsigned noWrapFlags) const {
  const unsigned width = std::max(width_, other.width_);
  const unsigned knownFlags = llvm::OverflowingBinaryOperator::NoSignedWrap |
                              llvm::OverflowingBinaryOperator::NoUnsignedWrap;
  if ((noWrapFlags & ~knownFlags) ||
      (noWrapFlags && opcode != llvm::Instruction::Add &&
       opcode != llvm::Instruction::Sub && opcode != llvm::Instruction::Mul &&
       opcode != llvm::Instruction::Shl))
    throw std::invalid_argument("Invalid wrapped arithmetic flags");
  const auto lhs = coerceWidth(width), rhs = other.coerceWidth(width);
  if (lhs.isBottom() || rhs.isBottom())
    return bottom(width);
  auto pointIs = [](const WrappedInterval &value, uint64_t constant) {
    return value.isPoint() && value.lo() == constant;
  };
  const uint64_t allOnes = maskForWidth(width);
  switch (opcode) {
  case llvm::Instruction::Add:
    if (pointIs(lhs, 0))
      return rhs;
    if (pointIs(rhs, 0))
      return lhs;
    break;
  case llvm::Instruction::Sub:
    if (pointIs(rhs, 0))
      return lhs;
    if (pointIs(lhs, 0) && noWrapFlags == 0)
      return rhs.negate();
    break;
  case llvm::Instruction::Mul:
    if (pointIs(lhs, 0) || pointIs(rhs, 0))
      return point(0, width);
    if (width != 1 ||
        !(noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap)) {
      if (pointIs(lhs, 1))
        return rhs;
      if (pointIs(rhs, 1))
        return lhs;
    }
    break;
  case llvm::Instruction::SDiv:
    if (width > 1 && pointIs(rhs, 1))
      return lhs;
    break;
  case llvm::Instruction::UDiv:
    if (pointIs(rhs, 1))
      return lhs;
    break;
  case llvm::Instruction::SRem:
    if (width > 1 && pointIs(rhs, 1))
      return point(0, width);
    break;
  case llvm::Instruction::URem:
    if (pointIs(rhs, 1))
      return point(0, width);
    break;
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
  case llvm::Instruction::AShr:
    if (pointIs(rhs, 0))
      return lhs;
    break;
  case llvm::Instruction::And:
    if (pointIs(lhs, 0) || pointIs(rhs, 0))
      return point(0, width);
    if (pointIs(lhs, allOnes))
      return rhs;
    if (pointIs(rhs, allOnes))
      return lhs;
    break;
  case llvm::Instruction::Or:
    if (pointIs(lhs, allOnes) || pointIs(rhs, allOnes))
      return point(allOnes, width);
    if (pointIs(lhs, 0))
      return rhs;
    if (pointIs(rhs, 0))
      return lhs;
    break;
  case llvm::Instruction::Xor:
    if (pointIs(lhs, 0))
      return rhs;
    if (pointIs(rhs, 0))
      return lhs;
    if (pointIs(lhs, allOnes))
      return rhs.bitNot();
    if (pointIs(rhs, allOnes))
      return lhs.bitNot();
    break;
  default:
    throw std::invalid_argument("Unsupported wrapped integer operation");
  }
  if (noWrapFlags == 0) {
    if (lhs.isPoint() && rhs.isPoint()) {
      const uint64_t a = lhs.lo_;
      const uint64_t b = rhs.lo_;
      switch (opcode) {
      case llvm::Instruction::Add:
        return point(a + b, width);
      case llvm::Instruction::Sub:
        return point(a - b, width);
      case llvm::Instruction::Mul:
        return point(a * b, width);
      case llvm::Instruction::And:
        return point(a & b, width);
      case llvm::Instruction::Or:
        return point(a | b, width);
      case llvm::Instruction::Xor:
        return point(a ^ b, width);
      case llvm::Instruction::Shl:
        return (b >= width) ? bottom(width) : point(a << b, width);
      case llvm::Instruction::LShr:
        return (b >= width) ? bottom(width) : point(a >> b, width);
      case llvm::Instruction::AShr:
        return (b >= width)
                   ? bottom(width)
                   : point(static_cast<uint64_t>(signExtend(a, width) >> b),
                           width);
      default:
        break;
      }
    }
    if (opcode == llvm::Instruction::LShr && rhs.isPoint()) {
      if (rhs.lo_ >= width)
        return bottom(width);
      if (lhs.isTop())
        return makeRange(0, allOnes >> rhs.lo_, width);
      if (!lhs.crossesNorthPole())
        return makeRange(lhs.lo_ >> rhs.lo_, lhs.hi_ >> rhs.lo_, width);
    } else if (opcode == llvm::Instruction::AShr && rhs.isPoint()) {
      if (rhs.lo_ >= width)
        return bottom(width);
      if (!lhs.isTop() && !lhs.crossesSouthPole()) {
        return makeRange(
            static_cast<uint64_t>(signExtend(lhs.lo_, width) >> rhs.lo_),
            static_cast<uint64_t>(signExtend(lhs.hi_, width) >> rhs.lo_),
            width);
      }
    } else if (opcode == llvm::Instruction::And && rhs.isPoint() &&
               ((rhs.lo_ + 1) & rhs.lo_) == 0) {
      const uint64_t msk = rhs.lo_;
      if (!lhs.isTop() && !lhs.crossesNorthPole() && lhs.hi_ <= msk)
        return lhs;
      if (lhs.isTop() || lhs.cardinality() > msk)
        return makeRange(0, msk, width);
    }
    if (lhs.isTop() || rhs.isTop()) {
      if (opcode == llvm::Instruction::Add ||
          opcode == llvm::Instruction::Sub ||
          opcode == llvm::Instruction::Xor)
        return top(width);
    } else if (opcode == llvm::Instruction::Add ||
               opcode == llvm::Instruction::Sub) {
      const uint64_t lenA = (lhs.hi_ - lhs.lo_) & allOnes;
      const uint64_t lenB = (rhs.hi_ - rhs.lo_) & allOnes;
      const __uint128_t totalCard =
          static_cast<__uint128_t>(lenA) + static_cast<__uint128_t>(lenB) + 1;
      const __uint128_t maxCard =
          (width >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << width);
      if (totalCard >= maxCard)
        return top(width);
      if (opcode == llvm::Instruction::Add)
        return makeRange(lhs.lo_ + rhs.lo_, lhs.hi_ + rhs.hi_, width);
      return makeRange(lhs.lo_ - rhs.hi_, lhs.hi_ - rhs.lo_, width);
    }
  }
  const auto operation = static_cast<llvm::Instruction::BinaryOps>(opcode);
  const auto result =
      noWrapFlags
          ? lhs.toConstantRange().overflowingBinaryOp(
                operation, rhs.toConstantRange(), noWrapFlags)
          : lhs.toConstantRange().binaryOp(operation, rhs.toConstantRange());
  if (result.isEmptySet())
    return bottom(width);
  if (result.isFullSet())
    return top(width);
  return makeRange(result.getLower().getZExtValue(),
                   (result.getUpper() - 1).getZExtValue(), width);
}
WrappedInterval WrappedInterval::negate() const {
  if (isBottom() || isTop())
    return *this;
  return makeRange(uint64_t{0} - hi_, uint64_t{0} - lo_, width_);
}
WrappedInterval WrappedInterval::bitNot() const {
  if (isBottom() || isTop())
    return *this;
  return makeRange(~hi_, ~lo_, width_);
}
WrappedInterval WrappedInterval::add(const WrappedInterval &other) const {
  return binary(llvm::Instruction::Add, other);
}
WrappedInterval WrappedInterval::sub(const WrappedInterval &other) const {
  return binary(llvm::Instruction::Sub, other);
}
WrappedInterval WrappedInterval::mul(const WrappedInterval &other) const {
  return binary(llvm::Instruction::Mul, other);
}

WrappedInterval WrappedInterval::zextTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW <= width_)
    return truncTo(dstW);
  const uint64_t m = maskForWidth(width_);
  if (isTop() || crossesNorthPole())
    return makeRange(0, m, dstW);
  return makeRange(lo_, hi_, dstW);
}

WrappedInterval WrappedInterval::sextTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW <= width_)
    return truncTo(dstW);
  if (isTop() || crossesSouthPole()) {
    return makeRange(static_cast<uint64_t>(minSigned(width_)),
                     static_cast<uint64_t>(maxSigned(width_)), dstW);
  }
  return makeRange(static_cast<uint64_t>(signExtend(lo_, width_)),
                   static_cast<uint64_t>(signExtend(hi_, width_)), dstW);
}

WrappedInterval WrappedInterval::truncTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW >= width_)
    return (width_ == dstW) ? *this : top(dstW);
  if (isTop())
    return top(dstW);
  const __uint128_t dstCard =
      (dstW >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << dstW);
  if (cardinality() >= dstCard)
    return top(dstW);
  const uint64_t dm = maskForWidth(dstW);
  return makeRange(lo_ & dm, hi_ & dm, dstW);
}

//===----------------------------------------------------------------------===//
// WrappedIntervalDomain helpers & transfer
//===----------------------------------------------------------------------===//

namespace {

unsigned valueBitWidth(const llvm::Value *V) {
  if (V && V->getType()->isIntegerTy()) {
    unsigned bw = V->getType()->getIntegerBitWidth();
    return std::max(1u, std::min(64u, bw));
  }
  return 64;
}

WrappedInterval getWrappedValue(const WrappedIntervalState &state,
                                const llvm::Value *V) {
  if (!V)
    return WrappedInterval::top(64);
  if (state.isBottom())
    return WrappedInterval::bottom(valueBitWidth(V));
  if (auto opt = state.get(V))
    return *opt;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (C->getBitWidth() >= 1 && C->getBitWidth() <= 64)
      return WrappedInterval::point(C->getZExtValue(), C->getBitWidth());
    return WrappedInterval::top(64);
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return WrappedInterval::point(0, 64);
  }
  return WrappedInterval::top(valueBitWidth(V));
}

Interval getSignedInterval(const WrappedIntervalState &state,
                           const llvm::Value *V) {
  if (!V)
    return Interval::top();
  if (state.isBottom())
    return Interval::bottom();
  if (V->getType()->isIntegerTy() && V->getType()->getIntegerBitWidth() > 64)
    return Interval::top();
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (C->getBitWidth() > 64)
      return Interval::top();
    if (C->getBitWidth() == 1)
      return Interval::point(C->isZero() ? 0 : 1);
    return Interval::point(C->getSExtValue());
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return Interval::point(0);
  }
  if (auto opt = state.get(V))
    return opt->toSignedInterval();
  return Interval::top();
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

PointerAbstractValue resolvePointerValue(const WrappedIntervalState &state,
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
      return resolvePointerValue(state, CE->getOperand(0), oracle, dl, F);
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base =
          resolvePointerValue(state, GEP->getPointerOperand(), oracle, dl, F);
      if (base.isBottom())
        return base;
      const Interval delta =
          computeGepByteDelta(*GEP, *dl, [&](const llvm::Value *idx) {
            return getSignedInterval(state, idx);
          });
      return addPointerOffset(base, delta, GEP->isInBounds());
    }
  }
  return PointerAbstractValue::top();
}

void havocWrappedRegionId(WrappedIntervalState &state, uint32_t regionId) {
  if (regionId == 0)
    return;
  const auto &wmRead = state.wrappedRegionMemoryRead();
  if (wmRead.empty())
    return;
  auto probe = wmRead.lower_bound(RegionKey{regionId, -1, 0, false});
  if (probe == wmRead.end() || probe->first.regionId != regionId)
    return;
  auto &wm = state.wrappedRegionMemory();
  for (auto it = wm.lower_bound(RegionKey{regionId, -1, 0, false});
       it != wm.end() && it->first.regionId == regionId;) {
    it = wm.erase(it);
  }
}

void havocWrappedRegions(WrappedIntervalState &state,
                         const std::vector<RegionKey> &keys) {
  if (keys.empty() || state.wrappedRegionMemoryRead().empty())
    return;
  for (const RegionKey &k : keys) {
    if (!k.isValid())
      continue;
    if (k.isWholeObject()) {
      havocWrappedRegionId(state, k.regionId);
      continue;
    }
    const auto &wmRead = state.wrappedRegionMemoryRead();
    auto probe = wmRead.lower_bound(RegionKey{k.regionId, -1, 0, false});
    bool anyOverlap = false;
    for (auto it = probe; it != wmRead.end() && it->first.regionId == k.regionId;
         ++it) {
      if (k.overlaps(it->first)) {
        anyOverlap = true;
        break;
      }
    }
    if (!anyOverlap)
      continue;
    auto &wm = state.wrappedRegionMemory();
    for (auto it = wm.lower_bound(RegionKey{k.regionId, -1, 0, false});
         it != wm.end() && it->first.regionId == k.regionId;) {
      if (k.overlaps(it->first))
        it = wm.erase(it);
      else
        ++it;
    }
  }
}

void storeWrappedRegion(WrappedIntervalState &state,
                        const std::vector<RegionKey> &targets,
                        const WrappedInterval &wv) {
  if (targets.empty())
    return;
  if (targets.size() == 1 && targets.front().isSingletonScalar()) {
    const RegionKey &key = targets.front();
    havocWrappedRegions(state, targets);
    if (!wv.isTop() && !wv.isBottom()) {
      auto &wm = state.wrappedRegionMemory();
      wm.insert_or_assign(key, wv);
      while (wm.size() > state.regionMemoryRead().maxEntries())
        wm.erase(std::prev(wm.end()));
    }
    return;
  }
  for (const RegionKey &key : targets) {
    if (!key.isValid())
      continue;
    WrappedInterval old = WrappedInterval::top(wv.width());
    const auto &wmRead = state.wrappedRegionMemoryRead();
    auto exact = wmRead.find(key);
    if (exact != wmRead.end() && exact->second.width() == wv.width())
      old = exact->second;
    else if (state.zeroInitRegionsRead().count(key.regionId) != 0)
      old = WrappedInterval::point(0, wv.width());
    if (!wmRead.empty()) {
      auto &wm = state.wrappedRegionMemory();
      for (auto it = wm.lower_bound(RegionKey{key.regionId, -1, 0, false});
           it != wm.end() && it->first.regionId == key.regionId;) {
        if (it->first != key && key.overlaps(it->first))
          it = wm.erase(it);
        else
          ++it;
      }
    }
    const WrappedInterval joined = old.join(wv);
    if (joined.isTop()) {
      if (state.wrappedRegionMemoryRead().count(key) != 0)
        state.wrappedRegionMemory().erase(key);
    } else {
      auto &wm = state.wrappedRegionMemory();
      wm.insert_or_assign(key, joined);
      while (wm.size() > state.regionMemoryRead().maxEntries())
        wm.erase(std::prev(wm.end()));
    }
  }
}

WrappedInterval loadWrappedRegion(const WrappedIntervalState &state,
                                  const std::vector<RegionKey> &targets,
                                  unsigned bw) {
  if (targets.empty())
    return WrappedInterval::top(bw);
  const auto &wm = state.wrappedRegionMemory();
  auto lookupOne = [&](const RegionKey &k) -> WrappedInterval {
    if (!k.isValid())
      return WrappedInterval::top(bw);
    auto it = wm.find(k);
    if (it != wm.end() && it->second.width() == bw)
      return it->second;
    if (state.zeroInitRegions().count(k.regionId) != 0)
      return WrappedInterval::point(0, bw);
    return WrappedInterval::top(bw);
  };
  WrappedInterval res = lookupOne(targets.front());
  for (std::size_t i = 1; i < targets.size() && !res.isTop(); ++i)
    res = res.join(lookupOne(targets[i]));
  return res;
}

void copyWrappedRegionFrom(WrappedIntervalState &dst,
                           const WrappedIntervalState &src,
                           uint32_t regionId) {
  if (regionId == 0 || &dst == &src)
    return;
  havocWrappedRegionId(dst, regionId);
  const auto &srcWm = src.wrappedRegionMemoryRead();
  if (srcWm.empty())
    return;
  auto it = srcWm.lower_bound(RegionKey{regionId, -1, 0, false});
  if (it == srcWm.end() || it->first.regionId != regionId)
    return;
  auto &dstWm = dst.wrappedRegionMemory();
  for (; it != srcWm.end() && it->first.regionId == regionId; ++it)
    dstWm.emplace(*it);
}

WrappedInterval wrappedFromSignedInterval(const Interval &iv, unsigned bw) {
  if (iv.isBottom())
    return WrappedInterval::bottom(bw);
  if (iv.isTop())
    return WrappedInterval::top(bw);
  if (bw == 1) {
    // Interval represents i1 as unsigned [0, 1], whereas
    // WrappedInterval::maxSigned(1) is 0. Handle i1 explicitly.
    if (iv.lo && *iv.lo >= 0 && *iv.lo <= 1) {
      const int64_t hi = iv.hi ? std::min(*iv.hi, int64_t{1}) : int64_t{1};
      if (*iv.lo == 0 && hi == 0)
        return WrappedInterval::point(0, 1);
      if (*iv.lo == 1 && hi == 1)
        return WrappedInterval::point(1, 1);
    }
    return WrappedInterval::top(1);
  }
  if (iv.lo && *iv.lo >= WrappedInterval::minSigned(bw)) {
    const int64_t hiBound = iv.hi
                                ? std::min(*iv.hi, WrappedInterval::maxSigned(bw))
                                : WrappedInterval::maxSigned(bw);
    if (*iv.lo <= hiBound) {
      return WrappedInterval::makeRange(static_cast<uint64_t>(*iv.lo),
                                        static_cast<uint64_t>(hiBound), bw);
    }
  }
  return WrappedInterval::top(bw);
}

void foldRecencyForRegion(WrappedIntervalState &state, uint32_t summaryId,
                          uint32_t recentId) {
  if (summaryId == 0 || recentId == 0 || summaryId == recentId)
    return;
  if (!state.regionMemoryRead().empty())
    state.regionMemory().foldRecentToSummary(recentId, summaryId);
  if (!state.pointerRegionMemoryRead().empty())
    state.pointerRegionMemory().foldRecentToSummary(recentId, summaryId);
  // Fold companion wrappedRegionMemory_ entries from recentId into summaryId
  // by joining recent (renamed to summaryId) with existing summary entries.
  const auto &wmRead = state.wrappedRegionMemoryRead();
  if (!wmRead.empty()) {
    auto rProbe = wmRead.lower_bound(RegionKey{recentId, -1, 0, false});
    const bool hasRecent =
        rProbe != wmRead.end() && rProbe->first.regionId == recentId;
    auto sProbe = wmRead.lower_bound(RegionKey{summaryId, -1, 0, false});
    const bool hasSummary =
        sProbe != wmRead.end() && sProbe->first.regionId == summaryId;
    if (hasRecent || hasSummary) {
      std::map<RegionKey, WrappedInterval> renamedRecent;
      std::map<RegionKey, WrappedInterval> existingSummary;
      auto &wm = state.wrappedRegionMemory();
      for (auto it = wm.begin(); it != wm.end();) {
        if (it->first.regionId == recentId) {
          RegionKey renamed = it->first;
          renamed.regionId = summaryId;
          renamed.isSummary = true;
          renamedRecent.emplace(renamed, it->second);
          it = wm.erase(it);
        } else if (it->first.regionId == summaryId) {
          existingSummary.emplace(it->first, it->second);
          it = wm.erase(it);
        } else {
          ++it;
        }
      }
      for (const auto &entry : existingSummary) {
        auto rIt = renamedRecent.find(entry.first);
        if (rIt != renamedRecent.end() &&
            rIt->second.width() == entry.second.width()) {
          WrappedInterval joined = entry.second.join(rIt->second);
          if (!joined.isTop())
            wm.emplace(entry.first, joined);
        }
      }
    }
  }
  state.eraseZeroInitRegion(recentId);
  const auto &pRead = const_cast<const WrappedIntervalState &>(state).pointers();
  bool anyPointerRef = false;
  for (const auto &kv : pRead) {
    if (std::find(kv.second.regionIds.begin(), kv.second.regionIds.end(),
                  recentId) != kv.second.regionIds.end()) {
      anyPointerRef = true;
      break;
    }
  }
  if (anyPointerRef) {
    for (auto &kv : state.pointers())
      kv.second.replaceRegionId(recentId, summaryId);
  }
  if (!state.pointerRegionMemoryRead().empty()) {
    state.pointerRegionMemory().transformValues([&](PointerAbstractValue &pv) {
      pv.replaceRegionId(recentId, summaryId);
    });
  }
}

using OriginKind = WrappedIntervalState::AffineOrigin::Kind;

WrappedInterval originImage(const WrappedIntervalState &state,
                            const llvm::Value *result,
                            const WrappedIntervalState::AffineOrigin &origin) {
  auto base = getWrappedValue(state, origin.base);
  const unsigned width = valueBitWidth(result);
  switch (origin.kind) {
  case OriginKind::ZExt:
    return base.zextTo(width);
  case OriginKind::SExt:
    return base.sextTo(width);
  case OriginKind::Trunc:
    return base.truncTo(width);
  case OriginKind::Add:
    return base.add(getWrappedValue(state, origin.other));
  case OriginKind::Sub:
    return base.sub(getWrappedValue(state, origin.other));
  case OriginKind::Definition:
    return getWrappedValue(state, result);
  case OriginKind::Affine:
    if (base.width() != width)
      return WrappedInterval::top(width);
    return (origin.sign > 0 ? base : base.negate())
        .add(
            WrappedInterval::point(static_cast<uint64_t>(origin.delta), width));
  }
  return WrappedInterval::top(width);
}

std::vector<std::pair<uint64_t, uint64_t>>
unsignedSegments(const WrappedInterval &value) {
  if (value.isBottom())
    return {};
  const uint64_t maximum = WrappedInterval::maskForWidth(value.width());
  if (value.isTop())
    return {{0, maximum}};
  if (value.crossesNorthPole())
    return {{value.lo(), maximum}, {0, value.hi()}};
  return {{value.lo(), value.hi()}};
}

WrappedInterval truncationPreimage(const WrappedInterval &current,
                                   const WrappedInterval &required) {
  if (current.isBottom() || required.isBottom())
    return WrappedInterval::bottom(current.width());
  if (required.width() >= current.width())
    return required.truncTo(current.width());
  if (required.isTop())
    return current;
  const unsigned lowWidth = required.width();
  uint64_t buckets = 0;
  for (const auto &segment : unsignedSegments(current)) {
    const uint64_t count =
        (segment.second >> lowWidth) - (segment.first >> lowWidth) + 1;
    if (count > 16 || buckets > 16 - count) {
      buckets = 17;
      break;
    }
    buckets += count;
  }
  if (buckets <= 16) {
    auto result = WrappedInterval::bottom(current.width());
    for (const auto &segment : unsignedSegments(current)) {
      const uint64_t first = segment.first >> lowWidth,
                     last = segment.second >> lowWidth;
      for (uint64_t bucket = first;; ++bucket) {
        const uint64_t base = bucket << lowWidth;
        for (const auto &low : unsignedSegments(required)) {
          const uint64_t lower = std::max(segment.first, base + low.first);
          const uint64_t upper = std::min(segment.second, base + low.second);
          if (lower <= upper)
            result = result.join(
                WrappedInterval::makeRange(lower, upper, current.width()));
        }
        if (bucket == last)
          break;
      }
    }
    return result;
  }
  if (required.isPoint()) {
    auto congruence = Congruence::constant(
        WrappedInterval::signExtend(required.lo(), lowWidth));
    const auto period =
        Congruence::constant(1).scale(Integer::powerOfTwo(lowWidth));
    congruence = congruence.join(congruence.add(period));
    const auto refined = congruence.refineInterval(current.toSignedInterval());
    if (refined.isBottom())
      return WrappedInterval::bottom(current.width());
    return WrappedInterval::makeRange(static_cast<uint64_t>(*refined.lo),
                                      static_cast<uint64_t>(*refined.hi),
                                      current.width());
  }
  return current;
}

WrappedInterval originPreimage(const WrappedIntervalState &state,
                               const llvm::Value *result,
                               const WrappedIntervalState::AffineOrigin &origin,
                               const WrappedInterval &required) {
  const auto current = getWrappedValue(state, origin.base);
  const unsigned sourceWidth = valueBitWidth(origin.base),
                 width = valueBitWidth(result);
  switch (origin.kind) {
  case OriginKind::Affine: {
    if (sourceWidth != width)
      return current;
    const auto offset =
        WrappedInterval::point(static_cast<uint64_t>(origin.delta), width);
    return origin.sign > 0 ? required.sub(offset)
                           : required.negate().add(offset);
  }
  case OriginKind::ZExt:
  case OriginKind::SExt: {
    if (sourceWidth >= width)
      return current;
    const auto source = WrappedInterval::top(sourceWidth);
    const auto image = origin.kind == OriginKind::ZExt ? source.zextTo(width)
                                                       : source.sextTo(width);
    return required.meet(image).truncTo(sourceWidth);
  }
  case OriginKind::Trunc:
    return sourceWidth > width ? truncationPreimage(current, required)
                               : current;
  case OriginKind::Add:
    return required.sub(getWrappedValue(state, origin.other));
  case OriginKind::Sub:
    return required.add(getWrappedValue(state, origin.other));
  case OriginKind::Definition:
    return current;
  }
  return current;
}

void tightenWrappedOperand(WrappedIntervalState &out, const llvm::Value *v,
                           const WrappedInterval &req) {
  if (out.isBottom() || !v)
    return;
  if (!out.hasAnyOriginRelation(v)) {
    const auto current = getWrappedValue(out, v);
    const auto allowed = current.meet(req);
    if (allowed.isBottom()) {
      out.setBottom(true);
      return;
    }
    if (llvm::isa<llvm::Constant>(v))
      return;
    const auto refined = allowed.leq(current) ? allowed : current;
    if (!current.leq(refined))
      out.set(v, refined);
    return;
  }
  llvm::SmallVector<std::pair<const llvm::Value *, WrappedInterval>, 16>
      worklist;
  llvm::SmallPtrSet<const llvm::Value *, 16> visited;
  worklist.emplace_back(v, req);
  const std::size_t budget =
      std::max<std::size_t>(32, 8 * (out.origins().size() + 1));
  std::size_t head = 0;
  for (std::size_t step = 0; step < budget && head < worklist.size(); ++step) {
    const auto request = worklist[head++];
    const auto current = getWrappedValue(out, request.first);
    const auto allowed = current.meet(request.second);
    if (allowed.isBottom()) {
      out.setBottom(true);
      return;
    }
    // Circular intersections need not have a greatest lower bound. Keep the
    // current arc if the chosen cover would widen it, but propagate the safe
    // intersection cover through origin relations.
    const auto refined = allowed.leq(current) ? allowed : current;
    const bool changed = !current.leq(refined);
    if (llvm::isa<llvm::Constant>(request.first))
      continue;
    if (changed)
      out.set(request.first, refined);
    const bool first = visited.insert(request.first).second;
    if (!changed && !first)
      continue;
    if (!out.hasAnyOriginRelation(request.first))
      continue;
    if (auto origin = out.getOrigin(request.first);
        origin && origin->kind != OriginKind::Definition) {
      worklist.emplace_back(
          origin->base, originPreimage(out, request.first, *origin, allowed));
      if (origin->other && (origin->kind == OriginKind::Add ||
                            origin->kind == OriginKind::Sub)) {
        const auto base = getWrappedValue(out, origin->base);
        worklist.emplace_back(origin->other, origin->kind == OriginKind::Add
                                                 ? allowed.sub(base)
                                                 : base.sub(allowed));
      }
    }
    for (auto *user : out.originUsers(request.first)) {
      const auto origin = out.getOrigin(user);
      if (origin)
        worklist.emplace_back(user, originImage(out, user, *origin));
    }
  }
}

WrappedIntervalState refineForPredicate(WrappedIntervalState out,
                                        const llvm::ICmpInst &cmp, bool truthy,
                                        const HeapRegionOracle *oracle,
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
      return WrappedIntervalState(true);
    if (pred == llvm::CmpInst::ICMP_EQ) {
      if (pL.isDefinitelyNull() && !llvm::isa<llvm::Constant>(rhs)) {
        if (pR.isDefinitelyNonNull())
          return WrappedIntervalState(true);
        out.setPointer(rhs, PointerAbstractValue::nullPtr());
        out.set(rhs, WrappedInterval::point(0, 64));
        return out;
      }
      if (pR.isDefinitelyNull() && !llvm::isa<llvm::Constant>(lhs)) {
        if (pL.isDefinitelyNonNull())
          return WrappedIntervalState(true);
        out.setPointer(lhs, PointerAbstractValue::nullPtr());
        out.set(lhs, WrappedInterval::point(0, 64));
        return out;
      }
    } else if (pred == llvm::CmpInst::ICMP_NE) {
      if (pL.isDefinitelyNull() && pR.isDefinitelyNull())
        return WrappedIntervalState(true);
      if (pL.isDefinitelyNull() && !llvm::isa<llvm::Constant>(rhs)) {
        pR.mayBeNull = false;
        out.setPointer(rhs, pR);
      } else if (pR.isDefinitelyNull() && !llvm::isa<llvm::Constant>(lhs)) {
        pL.mayBeNull = false;
        out.setPointer(lhs, pL);
      }
    } else if (llvm::CmpInst::isUnsigned(pred)) {
      auto bL = pL.singleKnownRegionId();
      auto bR = pR.singleKnownRegionId();
      auto isSingleLive = [&](uint32_t rid) {
        return !oracle || !oracle->getRegionMeta(rid) ||
               oracle->isSingleLiveObjectRegion(rid);
      };
      if (bL && bR && *bL == *bR && isSingleLive(*bL) && !pL.mayBeNull &&
          !pR.mayBeNull && pL.offset.lo && *pL.offset.lo >= 0 &&
          pR.offset.lo && *pR.offset.lo >= 0) {
        Interval oL = pL.offset, oR = pR.offset;
        if (pred == llvm::CmpInst::ICMP_ULT && oR.hi &&
            *oR.hi > std::numeric_limits<int64_t>::min())
          oL = oL.intersect(Interval{std::nullopt, *oR.hi - 1, false});
        else if (pred == llvm::CmpInst::ICMP_ULE)
          oL = oL.intersect(Interval{std::nullopt, oR.hi, false});
        else if (pred == llvm::CmpInst::ICMP_UGT && oR.lo &&
                 *oR.lo < std::numeric_limits<int64_t>::max())
          oL = oL.intersect(Interval{*oR.lo + 1, std::nullopt, false});
        else if (pred == llvm::CmpInst::ICMP_UGE)
          oL = oL.intersect(Interval{oR.lo, std::nullopt, false});
        if (oL.isBottom())
          return WrappedIntervalState(true);
        pL.offset = oL;
        if (!llvm::isa<llvm::Constant>(lhs))
          out.setPointer(lhs, pL);
      }
    }
    return out;
  }

  if (!lhs->getType()->isIntegerTy() ||
      lhs->getType()->getIntegerBitWidth() > 64)
    return out;
  const unsigned width = valueBitWidth(lhs);
  const auto left = getWrappedValue(out, lhs),
             right = getWrappedValue(out, rhs);
  if (left.isBottom() || right.isBottom())
    return WrappedIntervalState(true);
  if (lhs == rhs && !llvm::isa<llvm::UndefValue>(lhs) &&
      !llvm::isa<llvm::PoisonValue>(lhs))
    return llvm::ICmpInst::compare(llvm::APInt(width, 0), llvm::APInt(width, 0),
                                   pred)
               ? out
               : WrappedIntervalState(true);
  auto convert = [width](const WrappedInterval &value) {
    if (value.isTop())
      return llvm::ConstantRange::getFull(width);
    return llvm::ConstantRange::getNonEmpty(llvm::APInt(width, value.lo()),
                                            llvm::APInt(width, value.hi()) + 1);
  };
  auto wrapped = [width](const llvm::ConstantRange &value) {
    if (value.isEmptySet())
      return WrappedInterval::bottom(width);
    if (value.isFullSet())
      return WrappedInterval::top(width);
    return WrappedInterval::makeRange(value.getLower().getZExtValue(),
                                      (value.getUpper() - 1).getZExtValue(),
                                      width);
  };
  const auto leftAllowed =
      llvm::ConstantRange::makeAllowedICmpRegion(pred, convert(right));
  const auto rightAllowed = llvm::ConstantRange::makeAllowedICmpRegion(
      llvm::CmpInst::getSwappedPredicate(pred), convert(left));
  tightenWrappedOperand(out, lhs, wrapped(leftAllowed));
  tightenWrappedOperand(out, rhs, wrapped(rightAllowed));
  return out;
}

WrappedIntervalState refineForCondition(WrappedIntervalState out,
                                        const llvm::Value *cond, bool truthy,
                                        const HeapRegionOracle *oracle,
                                        const llvm::DataLayout *dl,
                                        unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : WrappedIntervalState(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy, oracle, dl);
    if (!out.isBottom() &&
        !propagateComparison(
            *cmp, truthy,
            [&](const llvm::Value *v) { return getSignedInterval(out, v); },
            [&](const llvm::Value *v, const Interval &iv) {
              WrappedIntervalDomain::refineInterval(out, v, iv);
              return !out.isBottom();
            },
            [&](const llvm::Value *value) {
              const auto origin = out.getOrigin(value);
              return origin && origin->fromInstruction;
            }))
      return WrappedIntervalState(true);
    if (out.isBottom())
      return out;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if ((bo->getOpcode() == llvm::Instruction::And && truthy) ||
          (bo->getOpcode() == llvm::Instruction::Or && !truthy)) {
        std::vector<std::pair<const llvm::Value *, unsigned>> pending{
            {cond, depth}},
            atoms;
        while (!pending.empty()) {
          auto item = pending.back();
          pending.pop_back();
          const auto *node = llvm::dyn_cast<llvm::BinaryOperator>(item.first);
          if (node && item.second < 8 && node->getType()->isIntegerTy(1) &&
              ((node->getOpcode() == llvm::Instruction::And && truthy) ||
               (node->getOpcode() == llvm::Instruction::Or && !truthy))) {
            tightenWrappedOperand(out, node,
                                  WrappedInterval::point(truthy ? 1 : 0, 1));
            pending.emplace_back(node->getOperand(1), item.second + 1);
            pending.emplace_back(node->getOperand(0), item.second + 1);
          } else
            atoms.push_back(item);
        }
        for (unsigned cycle = 0; cycle < 8 && !out.isBottom(); ++cycle) {
          const auto before = out;
          for (const auto &atom : atoms) {
            out = refineForCondition(std::move(out), atom.first, truthy, oracle,
                                     dl, atom.second);
            if (out.isBottom())
              return out;
          }
          if (out == before)
            break;
        }
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0));
            c0 && c0->getBitWidth() == 1) {
          out = refineForCondition(std::move(out), bo->getOperand(1),
                                   c0->isOne() ? !truthy : truthy, oracle, dl,
                                   depth + 1);
        } else if (const auto *c1 =
                       llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1));
                   c1 && c1->getBitWidth() == 1) {
          out = refineForCondition(std::move(out), bo->getOperand(0),
                                   c1->isOne() ? !truthy : truthy, oracle, dl,
                                   depth + 1);
        }
      }
    }
  } else if (const auto *z = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
    if (z->getSrcTy()->isIntegerTy(1) && depth < 8) {
      const unsigned zw = valueBitWidth(z);
      tightenWrappedOperand(out, z, WrappedInterval::point(truthy ? 1 : 0, zw));
      return refineForCondition(std::move(out), z->getOperand(0), truthy,
                                oracle, dl, depth + 1);
    }
  } else if (const auto *s = llvm::dyn_cast<llvm::SExtInst>(cond)) {
    if (s->getSrcTy()->isIntegerTy(1) && depth < 8) {
      const unsigned sw = valueBitWidth(s);
      tightenWrappedOperand(
          out, s,
          WrappedInterval::point(
              truthy ? WrappedInterval::maskForWidth(sw) : 0, sw));
      return refineForCondition(std::move(out), s->getOperand(0), truthy,
                                oracle, dl, depth + 1);
    }
  }
  if (cond->getType()->isIntegerTy() &&
      cond->getType()->getIntegerBitWidth() <= 64) {
    const unsigned width = valueBitWidth(cond);
    const auto allowed =
        truthy ? WrappedInterval::makeRange(
                     1, WrappedInterval::maskForWidth(width), width)
               : WrappedInterval::point(0, width);
    tightenWrappedOperand(out, cond, allowed);
  }
  return out;
}

WrappedInterval transferWrappedScalar(const llvm::Instruction &I,
                                      WrappedIntervalState &out,
                                      const HeapRegionOracle *oracle,
                                      const llvm::DataLayout *dl,
                                      WrapPolicy wrapPolicy) {
  const unsigned w = valueBitWidth(&I);
  const auto *op0 = I.getNumOperands() >= 1 ? I.getOperand(0) : nullptr;
  const auto *op1 = I.getNumOperands() >= 2 ? I.getOperand(1) : nullptr;
  auto rememberOrigin = [&](WrappedIntervalState::AffineOrigin origin) {
    origin.fromInstruction = true;
    out.setOrigin(&I, origin);
  };
  if (const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
    if (op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
        !llvm::isa<llvm::PoisonValue>(op0)) {
      if (I.getOpcode() == llvm::Instruction::Sub ||
          I.getOpcode() == llvm::Instruction::Xor)
        return WrappedInterval::point(0, w);
      if (I.getOpcode() == llvm::Instruction::And ||
          I.getOpcode() == llvm::Instruction::Or) {
        rememberOrigin({op0, 0});
        return getWrappedValue(out, op0);
      }
    }
    auto remember = [&](const llvm::Value *base, int64_t delta = 0,
                        int sign = 1) { rememberOrigin({base, delta, sign}); };
    const auto *const leftConstant = llvm::dyn_cast<llvm::ConstantInt>(op0);
    const auto *const rightConstant = llvm::dyn_cast<llvm::ConstantInt>(op1);
    if (I.getOpcode() == llvm::Instruction::Add) {
      if (rightConstant)
        remember(op0, rightConstant->getSExtValue());
      else if (leftConstant)
        remember(op1, leftConstant->getSExtValue());
      else
        rememberOrigin({op0, 0, 1, OriginKind::Add, op1});
    } else if (I.getOpcode() == llvm::Instruction::Sub) {
      if (rightConstant)
        remember(op0, (-rightConstant->getValue()).getSExtValue());
      else if (leftConstant)
        remember(op1, leftConstant->getSExtValue(), -1);
      else
        rememberOrigin({op0, 0, 1, OriginKind::Sub, op1});
    } else if (I.getOpcode() == llvm::Instruction::Mul) {
      if (rightConstant && rightConstant->isOne())
        remember(op0);
      else if (leftConstant && leftConstant->isOne())
        remember(op1);
      else if (rightConstant && rightConstant->isMinusOne())
        remember(op0, 0, -1);
      else if (leftConstant && leftConstant->isMinusOne())
        remember(op1, 0, -1);
    } else if (I.getOpcode() == llvm::Instruction::Xor) {
      if (rightConstant && rightConstant->isZero())
        remember(op0);
      else if (leftConstant && leftConstant->isZero())
        remember(op1);
      else if (rightConstant && rightConstant->isMinusOne())
        remember(op0, -1, -1);
      else if (leftConstant && leftConstant->isMinusOne())
        remember(op1, -1, -1);
    } else if (I.getOpcode() == llvm::Instruction::And) {
      if (rightConstant && rightConstant->isMinusOne())
        remember(op0);
      else if (leftConstant && leftConstant->isMinusOne())
        remember(op1);
    } else if (I.getOpcode() == llvm::Instruction::Or) {
      if (rightConstant && rightConstant->isZero())
        remember(op0);
      else if (leftConstant && leftConstant->isZero())
        remember(op1);
    } else if (I.isShift() && rightConstant && rightConstant->isZero()) {
      remember(op0);
    } else if (I.getOpcode() == llvm::Instruction::UDiv && rightConstant &&
               rightConstant->isOne()) {
      remember(op0);
    } else if (I.getOpcode() == llvm::Instruction::SDiv && rightConstant) {
      if (w > 1 && rightConstant->isOne())
        remember(op0);
      else if (rightConstant->isMinusOne())
        remember(op0, 0, -1);
    }
    auto rememberDefinition = [&]() {
      const llvm::Value *base = llvm::isa<llvm::Constant>(op0) ? op1 : op0;
      const llvm::Value *other = base == op0 ? op1 : op0;
      rememberOrigin({base, 0, 1, OriginKind::Definition, other});
    };
    if (I.getOpcode() == llvm::Instruction::Mul && !out.getOrigin(&I))
      rememberDefinition();
    unsigned flags = 0;
    if (wrapPolicy == WrapPolicy::AssumeNoUB) {
      if (const auto *overflow =
              llvm::dyn_cast<llvm::OverflowingBinaryOperator>(binary)) {
        if (overflow->hasNoSignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
        if (overflow->hasNoUnsignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
      }
    }
    const WrappedInterval leftW = getWrappedValue(out, op0);
    const WrappedInterval rightW = getWrappedValue(out, op1);
    if (flags) {
      bool guaranteed = true;
      if (leftW.isTop()) {
        if (!(rightW.isPoint() && rightW.lo() == 0))
          guaranteed = false;
      } else if (rightW.isTop()) {
        if (!(binary->getOpcode() == llvm::Instruction::Add &&
              leftW.isPoint() && leftW.lo() == 0))
          guaranteed = false;
      } else {
        const auto left = leftW.toConstantRange();
        const auto right = rightW.toConstantRange();
        for (unsigned flag :
             {static_cast<unsigned>(
                  llvm::OverflowingBinaryOperator::NoSignedWrap),
              static_cast<unsigned>(
                  llvm::OverflowingBinaryOperator::NoUnsignedWrap)}) {
          if ((flags & flag) && !llvm::ConstantRange::makeGuaranteedNoWrapRegion(
                                     binary->getOpcode(), right, flag)
                                     .contains(left))
            guaranteed = false;
        }
      }
      // A possibly-poison result cannot impose an unconditional relation on
      // unrelated input guards. Its definition may be expanded only when a
      // comparison consumes it, where defined execution is required.
      if (!guaranteed)
        rememberDefinition();
    }
    auto result = leftW.binary(binary->getOpcode(), rightW, flags);
    if (result.isBottom()) {
      out.clearOrigin(&I);
      return WrappedInterval::top(w);
    }
    return result;
  }
  switch (I.getOpcode()) {
  case llvm::Instruction::Trunc:
    rememberOrigin({op0, 0, 1, OriginKind::Trunc});
    return getWrappedValue(out, op0).truncTo(w);
  case llvm::Instruction::ZExt:
    rememberOrigin({op0, 0, 1, OriginKind::ZExt});
    return getWrappedValue(out, op0).zextTo(w);
  case llvm::Instruction::SExt:
    rememberOrigin({op0, 0, 1, OriginKind::SExt});
    return getWrappedValue(out, op0).sextTo(w);
  case llvm::Instruction::BitCast:
    if (op0->getType()->isIntegerTy() && valueBitWidth(op0) == w)
      rememberOrigin({op0, 0});
    return getWrappedValue(out, op0).coerceWidth(w);
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
    return getWrappedValue(out, op0).coerceWidth(w);
  case llvm::Instruction::Select: {
    WrappedInterval cond = getWrappedValue(out, I.getOperand(0));
    WrappedInterval tv = getWrappedValue(out, I.getOperand(1));
    WrappedInterval fv = getWrappedValue(out, I.getOperand(2));
    if (!cond.isBottom() && !cond.containsZero()) {
      rememberOrigin({I.getOperand(1), 0});
      return tv;
    }
    if (cond.isPoint() && cond.lo() == 0) {
      rememberOrigin({I.getOperand(2), 0});
      return fv;
    }
    return tv.join(fv);
  }
  case llvm::Instruction::ICmp: {
    const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
    if (op0->getType()->isIntegerTy() &&
        op0->getType()->getIntegerBitWidth() <= 64 &&
        !out.hasAnyOriginRelation(op0) && !out.hasAnyOriginRelation(op1)) {
      const unsigned opW = valueBitWidth(op0);
      if (op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
          !llvm::isa<llvm::PoisonValue>(op0)) {
        const bool res = llvm::ICmpInst::compare(
            llvm::APInt(opW, 0), llvm::APInt(opW, 0), Cmp->getPredicate());
        return WrappedInterval::point(res ? 1 : 0, 1);
      }
      const WrappedInterval L = getWrappedValue(out, op0);
      const WrappedInterval R = getWrappedValue(out, op1);
      if (L.isBottom() || R.isBottom())
        return WrappedInterval::bottom(1);
      if (L.isPoint() && R.isPoint()) {
        const bool res = llvm::ICmpInst::compare(
            llvm::APInt(opW, L.lo()), llvm::APInt(opW, R.lo()),
            Cmp->getPredicate());
        return WrappedInterval::point(res ? 1 : 0, 1);
      }
      if (L.isTop() && R.isTop())
        return WrappedInterval::top(1);
      auto convert = [opW](const WrappedInterval &value) {
        if (value.isTop())
          return llvm::ConstantRange::getFull(opW);
        return llvm::ConstantRange::getNonEmpty(
            llvm::APInt(opW, value.lo()), llvm::APInt(opW, value.hi()) + 1);
      };
      auto wrapped = [opW](const llvm::ConstantRange &value) {
        if (value.isEmptySet())
          return WrappedInterval::bottom(opW);
        if (value.isFullSet())
          return WrappedInterval::top(opW);
        return WrappedInterval::makeRange(value.getLower().getZExtValue(),
                                          (value.getUpper() - 1).getZExtValue(),
                                          opW);
      };
      const llvm::ConstantRange crL = convert(L);
      const llvm::ConstantRange crR = convert(R);
      auto branchFeasible = [&](llvm::CmpInst::Predicate pred) {
        const auto leftAllowed =
            wrapped(llvm::ConstantRange::makeAllowedICmpRegion(pred, crR));
        if (L.meet(leftAllowed).isBottom())
          return false;
        const auto rightAllowed = wrapped(
            llvm::ConstantRange::makeAllowedICmpRegion(
                llvm::CmpInst::getSwappedPredicate(pred), crL));
        return !R.meet(rightAllowed).isBottom();
      };
      const bool tOk = branchFeasible(Cmp->getPredicate());
      const bool fOk = branchFeasible(Cmp->getInversePredicate());
      if (!tOk && !fOk)
        return WrappedInterval::bottom(1);
      if (!fOk)
        return WrappedInterval::point(1, 1);
      if (!tOk)
        return WrappedInterval::point(0, 1);
      return WrappedInterval::top(1);
    }
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (L.isBottom() || R.isBottom())
      return WrappedInterval::bottom(1);
    WrappedIntervalState tSt = refineForPredicate(out, *Cmp, true, oracle, dl);
    WrappedIntervalState fSt = refineForPredicate(out, *Cmp, false, oracle, dl);
    if (tSt.isBottom() && fSt.isBottom())
      return WrappedInterval::bottom(1);
    if (fSt.isBottom())
      return WrappedInterval::point(1, 1);
    if (tSt.isBottom())
      return WrappedInterval::point(0, 1);
    return WrappedInterval::top(1);
  }
  default:
    return WrappedInterval::top(w);
  }
}

} // namespace

const HeapRegionOracle *
WrappedIntervalDomain::resolveOracle(const llvm::Module *M) const {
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

bool WrappedIntervalDomain::leq(const State &a, const State &b) const {
  if (&a == &b || a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  if (!a.values_.sameBacking(b.values_)) {
    if (a.values().size() < b.values().size())
      return false;
    for (const auto &kv : b.values()) {
      WrappedInterval wa =
          a.get(kv.first).value_or(WrappedInterval::top(kv.second.width()));
      if (!wa.leq(kv.second))
        return false;
    }
  }
  if (!a.origins_.sameBacking(b.origins_)) {
    if (a.origins().size() < b.origins().size())
      return false;
    for (const auto &entry : b.origins()) {
      const auto origin = a.getOrigin(entry.first);
      if (!origin || !origin->implies(entry.second))
        return false;
    }
  }
  if (!a.regionMemory_.sameBacking(b.regionMemory_) &&
      !a.regionMemory().leq(b.regionMemory()))
    return false;
  if (!a.wrappedRegionMemory_.sameBacking(b.wrappedRegionMemory_)) {
    for (const auto &kv : b.wrappedRegionMemory()) {
      auto it = a.wrappedRegionMemory().find(kv.first);
      WrappedInterval wa =
          (it != a.wrappedRegionMemory().end() &&
           it->second.width() == kv.second.width())
              ? it->second
              : (a.zeroInitRegions().count(kv.first.regionId) != 0
                     ? WrappedInterval::point(0, kv.second.width())
                     : WrappedInterval::top(kv.second.width()));
      if (!wa.leq(kv.second))
        return false;
    }
  }
  if (!a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_) &&
      !a.pointerRegionMemory().leq(b.pointerRegionMemory()))
    return false;
  if (!a.pointers_.sameBacking(b.pointers_)) {
    if (a.pointers().size() < b.pointers().size())
      return false;
    for (const auto &kv : b.pointers()) {
      auto pa = a.getPointer(kv.first).value_or(PointerAbstractValue::top());
      if (!pa.leq(kv.second))
        return false;
    }
  }
  if (!a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    if (a.zeroInitRegions().size() < b.zeroInitRegions().size())
      return false;
    for (uint32_t z : b.zeroInitRegions()) {
      if (a.zeroInitRegions().count(z) == 0)
        return false;
    }
  }
  return true;
}

WrappedIntervalState WrappedIntervalDomain::join(const State &a,
                                                 const State &b) const {
  if (&a == &b)
    return a;
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State r(false);
  if (a.values_.sameBacking(b.values_)) {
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
        WrappedInterval joined = kv.second.join(it->second);
        if (!joined.isTop())
          rv.try_emplace(kv.first, std::move(joined));
      }
      if (rv.empty())
        r.values_.clear();
    }
  }
  if (a.origins_.sameBacking(b.origins_)) {
    r.origins_ = a.origins_;
    r.originUsers_ = a.originUsers_;
  } else {
    const auto &ao = a.origins();
    const auto &bo = b.origins();
    if (!ao.empty() && !bo.empty()) {
      const auto &smallO = (ao.size() <= bo.size()) ? ao : bo;
      const auto &largeO = (ao.size() <= bo.size()) ? bo : ao;
      State::OriginMap *ro = nullptr;
      State::OriginUserMap *ru = nullptr;
      for (const auto &kv : smallO) {
        auto it = largeO.find(kv.first);
        if (it != largeO.end() && it->second.sameRelation(kv.second)) {
          if (!ro) {
            ro = &r.origins_.write();
            ru = &r.originUsers_.write();
            ro->reserve(smallO.size());
          }
          auto origin = kv.second;
          origin.fromInstruction =
              origin.fromInstruction && it->second.fromInstruction;
          ro->try_emplace(kv.first, origin);
          (*ru)[origin.base].push_back(kv.first);
          if (origin.other && origin.other != origin.base)
            (*ru)[origin.other].push_back(kv.first);
        }
      }
    }
  }
  if (a.regionMemory_.sameBacking(b.regionMemory_)) {
    r.regionMemory_ = a.regionMemory_;
  } else if (!a.regionMemory().empty() && !b.regionMemory().empty()) {
    r.regionMemory() = a.regionMemory();
    r.regionMemory().joinWith(b.regionMemory());
  }
  if (a.wrappedRegionMemory_.sameBacking(b.wrappedRegionMemory_)) {
    r.wrappedRegionMemory_ = a.wrappedRegionMemory_;
  } else {
    const auto &awm = a.wrappedRegionMemory();
    const auto &bwm = b.wrappedRegionMemory();
    const auto &az = a.zeroInitRegions();
    const auto &bz = b.zeroInitRegions();
    if (!awm.empty() || !bwm.empty()) {
      State::WrappedRegionMap *rwm = nullptr;
      auto insertWrapped = [&](const RegionKey &k, WrappedInterval wv) {
        if (!rwm)
          rwm = &r.wrappedRegionMemory();
        rwm->emplace(k, std::move(wv));
      };
      for (const auto &kv : awm) {
        auto it = bwm.find(kv.first);
        WrappedInterval wb = WrappedInterval::top(kv.second.width());
        if (it != bwm.end() && it->second.width() == kv.second.width())
          wb = it->second;
        else if (bz.count(kv.first.regionId) != 0)
          wb = WrappedInterval::point(0, kv.second.width());
        if (!wb.isTop()) {
          WrappedInterval joined = kv.second.join(wb);
          if (!joined.isTop())
            insertWrapped(kv.first, std::move(joined));
        }
      }
      if (!az.empty()) {
        for (const auto &kv : bwm) {
          if (awm.count(kv.first) == 0 && az.count(kv.first.regionId) != 0) {
            WrappedInterval joined =
                WrappedInterval::point(0, kv.second.width()).join(kv.second);
            if (!joined.isTop())
              insertWrapped(kv.first, std::move(joined));
          }
        }
      }
    }
  }
  if (a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_)) {
    r.pointerRegionMemory_ = a.pointerRegionMemory_;
  } else if (!a.pointerRegionMemory().empty() &&
             !b.pointerRegionMemory().empty()) {
    r.pointerRegionMemory() = a.pointerRegionMemory();
    r.pointerRegionMemory().joinWith(b.pointerRegionMemory());
  }
  if (a.pointers_.sameBacking(b.pointers_)) {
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
        PointerAbstractValue joined = kv.second.join(it->second);
        if (!joined.isTop())
          rp.try_emplace(kv.first, std::move(joined));
      }
      if (rp.empty())
        r.pointers_.clear();
    }
  }
  if (a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    r.zeroInitRegions_ = a.zeroInitRegions_;
  } else if (!a.zeroInitRegions().empty() && !b.zeroInitRegions().empty()) {
    const auto &az = a.zeroInitRegions();
    const auto &bz = b.zeroInitRegions();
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

WrappedIntervalState WrappedIntervalDomain::meet(const State &a,
                                                 const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  if (&a == &b)
    return a;
  State r(false);
  if (a.values_.sameBacking(b.values_)) {
    r.values_ = a.values_;
  } else if (b.values().empty()) {
    r.values_ = a.values_;
  } else if (a.values().empty()) {
    r.values_ = b.values_;
  } else {
    auto &rv = r.values_.write();
    rv.reserve(a.values().size() + b.values().size());
    for (const auto &kv : a.values()) {
      auto ob = b.get(kv.first);
      WrappedInterval wv = ob ? kv.second.meet(*ob) : kv.second;
      if (wv.isBottom())
        return bottom();
      if (!wv.isTop())
        rv.try_emplace(kv.first, std::move(wv));
    }
    for (const auto &kv : b.values()) {
      if (!a.get(kv.first).has_value() && !kv.second.isTop())
        rv.try_emplace(kv.first, kv.second);
    }
    if (rv.empty())
      r.values_.clear();
  }
  if (a.origins_.sameBacking(b.origins_)) {
    r.origins_ = a.origins_;
    r.originUsers_ = a.originUsers_;
  } else if (b.origins().empty()) {
    r.origins_ = a.origins_;
    r.originUsers_ = a.originUsers_;
  } else if (a.origins().empty()) {
    r.origins_ = b.origins_;
    r.originUsers_ = b.originUsers_;
  } else {
    r.origins_ = a.origins_;
    r.originUsers_ = a.originUsers_;
    for (const auto &kv : b.origins()) {
      auto old = a.getOrigin(kv.first);
      if (!old)
        r.setOrigin(kv.first, kv.second);
      else if (old->sameRelation(kv.second) && !old->fromInstruction &&
               kv.second.fromInstruction) {
        old->fromInstruction = true;
        r.origins_.write()[kv.first] = *old;
      }
    }
  }
  bool hitBottom = false;
  if (a.regionMemory_.sameBacking(b.regionMemory_) || b.regionMemory().empty()) {
    r.regionMemory_ = a.regionMemory_;
  } else if (a.regionMemory().empty()) {
    r.regionMemory_ = b.regionMemory_;
  } else {
    r.regionMemory() = a.regionMemory();
    r.regionMemory().meetWithFn(b.regionMemory(),
                                [&](const Interval &lhs, const Interval &rhs) {
                                  Interval m = lhs.intersect(rhs);
                                  if (m.isBottom())
                                    hitBottom = true;
                                  return m;
                                });
    if (hitBottom)
      return bottom();
  }
  const auto &az = a.zeroInitRegions();
  const auto &bz = b.zeroInitRegions();
  if (a.wrappedRegionMemory_.sameBacking(b.wrappedRegionMemory_)) {
    r.wrappedRegionMemory_ = a.wrappedRegionMemory_;
  } else {
    const auto &awm = a.wrappedRegionMemory();
    const auto &bwm = b.wrappedRegionMemory();
    if (!awm.empty() || !bwm.empty()) {
      State::WrappedRegionMap *rwm = nullptr;
      auto putWrapped = [&](const RegionKey &k, WrappedInterval wv) {
        if (!rwm)
          rwm = &r.wrappedRegionMemory();
        rwm->emplace(k, std::move(wv));
      };
      for (const auto &kv : awm) {
        auto it = bwm.find(kv.first);
        WrappedInterval wv = kv.second;
        if (it != bwm.end()) {
          if (it->second.width() == kv.second.width())
            wv = kv.second.meet(it->second);
        } else if (bz.count(kv.first.regionId) != 0) {
          wv = kv.second.meet(
              WrappedInterval::point(0, kv.second.width()));
        }
        if (wv.isBottom())
          return bottom();
        if (!wv.isTop())
          putWrapped(kv.first, std::move(wv));
      }
      for (const auto &kv : bwm) {
        if (awm.count(kv.first) == 0) {
          WrappedInterval wv = kv.second;
          if (az.count(kv.first.regionId) != 0) {
            wv = WrappedInterval::point(0, kv.second.width()).meet(kv.second);
          }
          if (wv.isBottom())
            return bottom();
          if (!wv.isTop())
            putWrapped(kv.first, std::move(wv));
        }
      }
    }
  }
  if (a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_) ||
      b.pointerRegionMemory().empty()) {
    r.pointerRegionMemory_ = a.pointerRegionMemory_;
  } else if (a.pointerRegionMemory().empty()) {
    r.pointerRegionMemory_ = b.pointerRegionMemory_;
  } else {
    r.pointerRegionMemory() = a.pointerRegionMemory();
    r.pointerRegionMemory().meetWithFn(
        b.pointerRegionMemory(),
        [&](const PointerAbstractValue &lhs, const PointerAbstractValue &rhs) {
          PointerAbstractValue m = lhs.narrow(rhs);
          if (m.isBottom())
            hitBottom = true;
          return m;
        });
    if (hitBottom)
      return bottom();
  }
  if (a.pointers_.sameBacking(b.pointers_) || b.pointers().empty()) {
    r.pointers_ = a.pointers_;
  } else if (a.pointers().empty()) {
    r.pointers_ = b.pointers_;
  } else {
    auto &rp = r.pointers_.write();
    rp.reserve(a.pointers().size() + b.pointers().size());
    for (const auto &kv : a.pointers()) {
      auto ob = b.getPointer(kv.first);
      PointerAbstractValue pv = ob ? kv.second.narrow(*ob) : kv.second;
      if (pv.isBottom())
        return bottom();
      if (!pv.isTop())
        rp.try_emplace(kv.first, std::move(pv));
    }
    for (const auto &kv : b.pointers()) {
      if (!a.getPointer(kv.first).has_value() && !kv.second.isTop())
        rp.try_emplace(kv.first, kv.second);
    }
    if (rp.empty())
      r.pointers_.clear();
  }
  if (a.zeroInitRegions_.sameBacking(b.zeroInitRegions_) || bz.empty()) {
    r.zeroInitRegions_ = a.zeroInitRegions_;
  } else if (az.empty()) {
    r.zeroInitRegions_ = b.zeroInitRegions_;
  } else {
    r.zeroInitRegions() = az;
    r.zeroInitRegions().insert(bz.begin(), bz.end());
  }
  if (!r.origins().empty()) {
    llvm::SmallVector<const llvm::Value *, 16> originKeys;
    originKeys.reserve(r.origins().size());
    for (const auto &kv : r.origins())
      originKeys.push_back(kv.first);
    for (const llvm::Value *v : originKeys) {
      tightenWrappedOperand(r, v, getWrappedValue(r, v));
      if (r.isBottom())
        return bottom();
    }
  }
  return r;
}

WrappedIntervalState WrappedIntervalDomain::widen(const State &previous,
                                                  const State &next) const {
  return widenWithThresholds(previous, next, {});
}

WrappedIntervalState WrappedIntervalDomain::widenWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (&previous == &next)
    return previous;
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  State r(false);
  if (previous.values_.sameBacking(next.values_)) {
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
          WrappedInterval widened =
              thresholds.empty()
                  ? it->second.widen(kv.second, wideningGrowthFactor_)
                  : it->second.widenWithThresholds(kv.second, thresholds);
          if (!widened.isTop())
            rv.try_emplace(kv.first, std::move(widened));
        }
      } else {
        for (const auto &kv : pv) {
          auto it = nv.find(kv.first);
          if (it == nv.end())
            continue;
          WrappedInterval widened =
              thresholds.empty()
                  ? kv.second.widen(it->second, wideningGrowthFactor_)
                  : kv.second.widenWithThresholds(it->second, thresholds);
          if (!widened.isTop())
            rv.try_emplace(kv.first, std::move(widened));
        }
      }
      if (rv.empty())
        r.values_.clear();
    }
  }
  if (previous.origins_.sameBacking(next.origins_)) {
    r.origins_ = previous.origins_;
    r.originUsers_ = previous.originUsers_;
  } else {
    const auto &po = previous.origins();
    const auto &no = next.origins();
    if (!po.empty() && !no.empty()) {
      const auto &smallO = (po.size() <= no.size()) ? po : no;
      const auto &largeO = (po.size() <= no.size()) ? no : po;
      State::OriginMap *ro = nullptr;
      State::OriginUserMap *ru = nullptr;
      for (const auto &kv : smallO) {
        auto it = largeO.find(kv.first);
        if (it != largeO.end() && it->second.sameRelation(kv.second)) {
          if (!ro) {
            ro = &r.origins_.write();
            ru = &r.originUsers_.write();
            ro->reserve(smallO.size());
          }
          auto origin = kv.second;
          origin.fromInstruction =
              origin.fromInstruction && it->second.fromInstruction;
          ro->try_emplace(kv.first, origin);
          (*ru)[origin.base].push_back(kv.first);
          if (origin.other && origin.other != origin.base)
            (*ru)[origin.other].push_back(kv.first);
        }
      }
    }
  }
  if (previous.regionMemory_.sameBacking(next.regionMemory_)) {
    r.regionMemory_ = previous.regionMemory_;
  } else if (!previous.regionMemory().empty() &&
             !next.regionMemory().empty()) {
    r.regionMemory() = previous.regionMemory();
    r.regionMemory().widenWithFn(
        next.regionMemory(), [&](const Interval &a, const Interval &b) {
          return thresholds.empty() ? a.widen(b)
                                    : a.widenWithThresholds(b, thresholds);
        });
  }
  if (previous.wrappedRegionMemory_.sameBacking(next.wrappedRegionMemory_)) {
    r.wrappedRegionMemory_ = previous.wrappedRegionMemory_;
  } else if (!previous.wrappedRegionMemory().empty() &&
             !next.wrappedRegionMemory().empty()) {
    State::WrappedRegionMap *rwm = nullptr;
    for (const auto &kv : next.wrappedRegionMemory()) {
      auto it = previous.wrappedRegionMemory().find(kv.first);
      if (it == previous.wrappedRegionMemory().end() ||
          it->second.width() != kv.second.width())
        continue;
      WrappedInterval widened =
          thresholds.empty()
              ? it->second.widen(kv.second, wideningGrowthFactor_)
              : it->second.widenWithThresholds(kv.second, thresholds);
      if (!widened.isTop()) {
        if (!rwm)
          rwm = &r.wrappedRegionMemory();
        rwm->emplace(kv.first, std::move(widened));
      }
    }
  }
  if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_)) {
    r.pointerRegionMemory_ = previous.pointerRegionMemory_;
  } else if (!previous.pointerRegionMemory().empty() &&
             !next.pointerRegionMemory().empty()) {
    r.pointerRegionMemory() = previous.pointerRegionMemory();
    r.pointerRegionMemory().widenWithFn(
        next.pointerRegionMemory(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return thresholds.empty() ? a.widen(b)
                                    : a.widenWithThresholds(b, thresholds);
        });
  }
  if (previous.pointers_.sameBacking(next.pointers_)) {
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
          PointerAbstractValue widened =
              thresholds.empty()
                  ? it->second.widen(kv.second)
                  : it->second.widenWithThresholds(kv.second, thresholds);
          if (!widened.isTop())
            rp.try_emplace(kv.first, std::move(widened));
        }
      } else {
        for (const auto &kv : pp) {
          auto it = np.find(kv.first);
          if (it == np.end())
            continue;
          PointerAbstractValue widened =
              thresholds.empty()
                  ? kv.second.widen(it->second)
                  : kv.second.widenWithThresholds(it->second, thresholds);
          if (!widened.isTop())
            rp.try_emplace(kv.first, std::move(widened));
        }
      }
      if (rp.empty())
        r.pointers_.clear();
    }
  }
  if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_)) {
    r.zeroInitRegions_ = previous.zeroInitRegions_;
  } else if (!previous.zeroInitRegions().empty() &&
             !next.zeroInitRegions().empty()) {
    const auto &pz = previous.zeroInitRegions();
    const auto &nz = next.zeroInitRegions();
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

WrappedIntervalState WrappedIntervalDomain::widenWithMachineThresholds(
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
  std::vector<int64_t> signedThresholds;
  signedThresholds.reserve(thresholds.size());
  for (const MachineInt &t : thresholds) {
    if (t.fitsInt64())
      signedThresholds.push_back(t.toInt64());
  }
  std::sort(signedThresholds.begin(), signedThresholds.end());
  signedThresholds.erase(
      std::unique(signedThresholds.begin(), signedThresholds.end()),
      signedThresholds.end());
  State r(false);
  if (previous.values_.sameBacking(next.values_)) {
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
          WrappedInterval widened =
              it->second.widenWithMachineThresholds(kv.second, thresholds);
          if (!widened.isTop())
            rv.try_emplace(kv.first, std::move(widened));
        }
      } else {
        for (const auto &kv : pv) {
          auto it = nv.find(kv.first);
          if (it == nv.end())
            continue;
          WrappedInterval widened =
              kv.second.widenWithMachineThresholds(it->second, thresholds);
          if (!widened.isTop())
            rv.try_emplace(kv.first, std::move(widened));
        }
      }
      if (rv.empty())
        r.values_.clear();
    }
  }
  if (previous.origins_.sameBacking(next.origins_)) {
    r.origins_ = previous.origins_;
    r.originUsers_ = previous.originUsers_;
  } else {
    const auto &po = previous.origins();
    const auto &no = next.origins();
    if (!po.empty() && !no.empty()) {
      const auto &smallO = (po.size() <= no.size()) ? po : no;
      const auto &largeO = (po.size() <= no.size()) ? no : po;
      State::OriginMap *ro = nullptr;
      State::OriginUserMap *ru = nullptr;
      for (const auto &kv : smallO) {
        auto it = largeO.find(kv.first);
        if (it != largeO.end() && it->second.sameRelation(kv.second)) {
          if (!ro) {
            ro = &r.origins_.write();
            ru = &r.originUsers_.write();
            ro->reserve(smallO.size());
          }
          auto origin = kv.second;
          origin.fromInstruction =
              origin.fromInstruction && it->second.fromInstruction;
          ro->try_emplace(kv.first, origin);
          (*ru)[origin.base].push_back(kv.first);
          if (origin.other && origin.other != origin.base)
            (*ru)[origin.other].push_back(kv.first);
        }
      }
    }
  }
  if (previous.regionMemory_.sameBacking(next.regionMemory_)) {
    r.regionMemory_ = previous.regionMemory_;
  } else if (!previous.regionMemory().empty() &&
             !next.regionMemory().empty()) {
    r.regionMemory() = previous.regionMemory();
    r.regionMemory().widenWithFn(
        next.regionMemory(), [&](const Interval &a, const Interval &b) {
          return signedThresholds.empty()
                     ? a.widen(b)
                     : a.widenWithThresholds(b, signedThresholds);
        });
  }
  if (previous.wrappedRegionMemory_.sameBacking(next.wrappedRegionMemory_)) {
    r.wrappedRegionMemory_ = previous.wrappedRegionMemory_;
  } else if (!previous.wrappedRegionMemory().empty() &&
             !next.wrappedRegionMemory().empty()) {
    State::WrappedRegionMap *rwm = nullptr;
    for (const auto &kv : next.wrappedRegionMemory()) {
      auto it = previous.wrappedRegionMemory().find(kv.first);
      if (it == previous.wrappedRegionMemory().end() ||
          it->second.width() != kv.second.width())
        continue;
      WrappedInterval widened =
          it->second.widenWithMachineThresholds(kv.second, thresholds);
      if (!widened.isTop()) {
        if (!rwm)
          rwm = &r.wrappedRegionMemory();
        rwm->emplace(kv.first, std::move(widened));
      }
    }
  }
  if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_)) {
    r.pointerRegionMemory_ = previous.pointerRegionMemory_;
  } else if (!previous.pointerRegionMemory().empty() &&
             !next.pointerRegionMemory().empty()) {
    r.pointerRegionMemory() = previous.pointerRegionMemory();
    r.pointerRegionMemory().widenWithFn(
        next.pointerRegionMemory(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return signedThresholds.empty()
                     ? a.widen(b)
                     : a.widenWithThresholds(b, signedThresholds);
        });
  }
  if (previous.pointers_.sameBacking(next.pointers_)) {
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
          PointerAbstractValue widened =
              signedThresholds.empty()
                  ? it->second.widen(kv.second)
                  : it->second.widenWithThresholds(kv.second, signedThresholds);
          if (!widened.isTop())
            rp.try_emplace(kv.first, std::move(widened));
        }
      } else {
        for (const auto &kv : pp) {
          auto it = np.find(kv.first);
          if (it == np.end())
            continue;
          PointerAbstractValue widened =
              signedThresholds.empty()
                  ? kv.second.widen(it->second)
                  : kv.second.widenWithThresholds(it->second, signedThresholds);
          if (!widened.isTop())
            rp.try_emplace(kv.first, std::move(widened));
        }
      }
      if (rp.empty())
        r.pointers_.clear();
    }
  }
  if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_)) {
    r.zeroInitRegions_ = previous.zeroInitRegions_;
  } else if (!previous.zeroInitRegions().empty() &&
             !next.zeroInitRegions().empty()) {
    const auto &pz = previous.zeroInitRegions();
    const auto &nz = next.zeroInitRegions();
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

WrappedIntervalState WrappedIntervalDomain::narrow(const State &previous,
                                                   const State &next) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  if (&previous == &next)
    return previous;
  State r(false);
  if (previous.values_.sameBacking(next.values_)) {
    r.values_ = previous.values_;
  } else if (next.values().empty()) {
    r.values_ = previous.values_;
  } else if (previous.values().empty()) {
    r.values_ = next.values_;
  } else {
    auto &rv = r.values_.write();
    rv.reserve(previous.values().size() + next.values().size());
    for (const auto &kv : previous.values()) {
      auto on = next.get(kv.first);
      WrappedInterval wv = on ? kv.second.narrow(*on) : kv.second;
      if (wv.isBottom())
        return bottom();
      if (!wv.isTop())
        rv.try_emplace(kv.first, std::move(wv));
    }
    for (const auto &kv : next.values()) {
      if (!previous.get(kv.first).has_value() && !kv.second.isTop())
        rv.try_emplace(kv.first, kv.second);
    }
    if (rv.empty())
      r.values_.clear();
  }
  if (previous.origins_.sameBacking(next.origins_)) {
    r.origins_ = previous.origins_;
    r.originUsers_ = previous.originUsers_;
  } else if (next.origins().empty()) {
    r.origins_ = previous.origins_;
    r.originUsers_ = previous.originUsers_;
  } else if (previous.origins().empty()) {
    r.origins_ = next.origins_;
    r.originUsers_ = next.originUsers_;
  } else {
    r.origins_ = previous.origins_;
    r.originUsers_ = previous.originUsers_;
    for (const auto &kv : next.origins()) {
      auto old = previous.getOrigin(kv.first);
      if (!old)
        r.setOrigin(kv.first, kv.second);
      else if (old->sameRelation(kv.second) && !old->fromInstruction &&
               kv.second.fromInstruction) {
        old->fromInstruction = true;
        r.origins_.write()[kv.first] = *old;
      }
    }
  }
  bool hitBottom = false;
  if (previous.regionMemory_.sameBacking(next.regionMemory_) ||
      next.regionMemory().empty()) {
    r.regionMemory_ = previous.regionMemory_;
  } else if (previous.regionMemory().empty()) {
    r.regionMemory_ = next.regionMemory_;
  } else {
    r.regionMemory() = previous.regionMemory();
    r.regionMemory().narrowWithFn(next.regionMemory(),
                                  [&](const Interval &a, const Interval &b) {
                                    Interval n = a.narrow(b);
                                    if (n.isBottom())
                                      hitBottom = true;
                                    return n;
                                  });
    if (hitBottom)
      return bottom();
  }
  if (previous.wrappedRegionMemory_.sameBacking(next.wrappedRegionMemory_) ||
      next.wrappedRegionMemory().empty()) {
    r.wrappedRegionMemory_ = previous.wrappedRegionMemory_;
  } else if (previous.wrappedRegionMemory().empty()) {
    r.wrappedRegionMemory_ = next.wrappedRegionMemory_;
  } else {
    State::WrappedRegionMap *rwm = nullptr;
    auto putWrapped = [&](const RegionKey &k, WrappedInterval wv) {
      if (!rwm)
        rwm = &r.wrappedRegionMemory();
      rwm->emplace(k, std::move(wv));
    };
    for (const auto &kv : previous.wrappedRegionMemory()) {
      auto it = next.wrappedRegionMemory().find(kv.first);
      WrappedInterval wv =
          (it != next.wrappedRegionMemory().end() &&
           it->second.width() == kv.second.width())
              ? kv.second.narrow(it->second)
              : kv.second;
      if (wv.isBottom())
        return bottom();
      if (!wv.isTop())
        putWrapped(kv.first, std::move(wv));
    }
    for (const auto &kv : next.wrappedRegionMemory()) {
      if (previous.wrappedRegionMemory().count(kv.first) == 0 &&
          !kv.second.isTop())
        putWrapped(kv.first, kv.second);
    }
  }
  if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_) ||
      next.pointerRegionMemory().empty()) {
    r.pointerRegionMemory_ = previous.pointerRegionMemory_;
  } else if (previous.pointerRegionMemory().empty()) {
    r.pointerRegionMemory_ = next.pointerRegionMemory_;
  } else {
    r.pointerRegionMemory() = previous.pointerRegionMemory();
    r.pointerRegionMemory().narrowWithFn(
        next.pointerRegionMemory(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          PointerAbstractValue n = a.narrow(b);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
  }
  if (previous.pointers_.sameBacking(next.pointers_) ||
      next.pointers().empty()) {
    r.pointers_ = previous.pointers_;
  } else if (previous.pointers().empty()) {
    r.pointers_ = next.pointers_;
  } else {
    auto &rp = r.pointers_.write();
    rp.reserve(previous.pointers().size() + next.pointers().size());
    for (const auto &kv : previous.pointers()) {
      auto on = next.getPointer(kv.first);
      PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
      if (pv.isBottom())
        return bottom();
      if (!pv.isTop())
        rp.try_emplace(kv.first, std::move(pv));
    }
    for (const auto &kv : next.pointers()) {
      if (!previous.getPointer(kv.first).has_value() && !kv.second.isTop())
        rp.try_emplace(kv.first, kv.second);
    }
    if (rp.empty())
      r.pointers_.clear();
  }
  if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_) ||
      next.zeroInitRegions().empty()) {
    r.zeroInitRegions_ = previous.zeroInitRegions_;
  } else if (previous.zeroInitRegions().empty()) {
    r.zeroInitRegions_ = next.zeroInitRegions_;
  } else {
    r.zeroInitRegions() = previous.zeroInitRegions();
    r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                               next.zeroInitRegions().end());
  }
  return r;
}

WrappedIntervalState WrappedIntervalDomain::narrowWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (thresholds.empty())
    return narrow(previous, next);
  if (previous.isBottom() || next.isBottom())
    return bottom();
  if (&previous == &next)
    return previous;
  State r(false);
  if (previous.values_.sameBacking(next.values_) || next.values().empty()) {
    r.values_ = previous.values_;
  } else if (previous.values().empty()) {
    r.values_ = next.values_;
  } else {
    auto &rv = r.values_.write();
    rv.reserve(previous.values().size() + next.values().size());
    for (const auto &kv : previous.values()) {
      auto on = next.get(kv.first);
      WrappedInterval wv =
          on ? kv.second.narrowWithThresholds(*on, thresholds) : kv.second;
      if (wv.isBottom())
        return bottom();
      if (!wv.isTop())
        rv.try_emplace(kv.first, std::move(wv));
    }
    for (const auto &kv : next.values()) {
      if (!previous.get(kv.first).has_value() && !kv.second.isTop())
        rv.try_emplace(kv.first, kv.second);
    }
    if (rv.empty())
      r.values_.clear();
  }
  if (previous.origins_.sameBacking(next.origins_) || next.origins().empty()) {
    r.origins_ = previous.origins_;
    r.originUsers_ = previous.originUsers_;
  } else if (previous.origins().empty()) {
    r.origins_ = next.origins_;
    r.originUsers_ = next.originUsers_;
  } else {
    r.origins_ = previous.origins_;
    r.originUsers_ = previous.originUsers_;
    for (const auto &kv : next.origins()) {
      auto old = previous.getOrigin(kv.first);
      if (!old)
        r.setOrigin(kv.first, kv.second);
      else if (old->sameRelation(kv.second) && !old->fromInstruction &&
               kv.second.fromInstruction) {
        old->fromInstruction = true;
        r.origins_.write()[kv.first] = *old;
      }
    }
  }
  bool hitBottom = false;
  if (previous.regionMemory_.sameBacking(next.regionMemory_) ||
      next.regionMemory().empty()) {
    r.regionMemory_ = previous.regionMemory_;
  } else if (previous.regionMemory().empty()) {
    r.regionMemory_ = next.regionMemory_;
  } else {
    r.regionMemory() = previous.regionMemory();
    r.regionMemory().narrowWithFn(
        next.regionMemory(), [&](const Interval &a, const Interval &b) {
          Interval n = a.narrowWithThresholds(b, thresholds);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
  }
  if (previous.wrappedRegionMemory_.sameBacking(next.wrappedRegionMemory_) ||
      next.wrappedRegionMemory().empty()) {
    r.wrappedRegionMemory_ = previous.wrappedRegionMemory_;
  } else if (previous.wrappedRegionMemory().empty()) {
    r.wrappedRegionMemory_ = next.wrappedRegionMemory_;
  } else {
    State::WrappedRegionMap *rwm = nullptr;
    auto putWrapped = [&](const RegionKey &k, WrappedInterval wv) {
      if (!rwm)
        rwm = &r.wrappedRegionMemory();
      rwm->emplace(k, std::move(wv));
    };
    for (const auto &kv : previous.wrappedRegionMemory()) {
      auto it = next.wrappedRegionMemory().find(kv.first);
      WrappedInterval wv =
          (it != next.wrappedRegionMemory().end() &&
           it->second.width() == kv.second.width())
              ? kv.second.narrowWithThresholds(it->second, thresholds)
              : kv.second;
      if (wv.isBottom())
        return bottom();
      if (!wv.isTop())
        putWrapped(kv.first, std::move(wv));
    }
    for (const auto &kv : next.wrappedRegionMemory()) {
      if (previous.wrappedRegionMemory().count(kv.first) == 0 &&
          !kv.second.isTop())
        putWrapped(kv.first, kv.second);
    }
  }
  if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_) ||
      next.pointerRegionMemory().empty()) {
    r.pointerRegionMemory_ = previous.pointerRegionMemory_;
  } else if (previous.pointerRegionMemory().empty()) {
    r.pointerRegionMemory_ = next.pointerRegionMemory_;
  } else {
    r.pointerRegionMemory() = previous.pointerRegionMemory();
    r.pointerRegionMemory().narrowWithFn(
        next.pointerRegionMemory(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          PointerAbstractValue n = a.narrow(b);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
  }
  if (previous.pointers_.sameBacking(next.pointers_) ||
      next.pointers().empty()) {
    r.pointers_ = previous.pointers_;
  } else if (previous.pointers().empty()) {
    r.pointers_ = next.pointers_;
  } else {
    auto &rp = r.pointers_.write();
    rp.reserve(previous.pointers().size() + next.pointers().size());
    for (const auto &kv : previous.pointers()) {
      auto on = next.getPointer(kv.first);
      PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
      if (pv.isBottom())
        return bottom();
      if (!pv.isTop())
        rp.try_emplace(kv.first, std::move(pv));
    }
    for (const auto &kv : next.pointers()) {
      if (!previous.getPointer(kv.first).has_value() && !kv.second.isTop())
        rp.try_emplace(kv.first, kv.second);
    }
    if (rp.empty())
      r.pointers_.clear();
  }
  if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_) ||
      next.zeroInitRegions().empty()) {
    r.zeroInitRegions_ = previous.zeroInitRegions_;
  } else if (previous.zeroInitRegions().empty()) {
    r.zeroInitRegions_ = next.zeroInitRegions_;
  } else {
    r.zeroInitRegions() = previous.zeroInitRegions();
    r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                               next.zeroInitRegions().end());
  }
  return r;
}

WrappedIntervalState WrappedIntervalDomain::post(const Transition &t,
                                                 const State &in) const {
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
    if (!out.wrappedRegionMemoryRead().empty()) {
      bool any = false;
      for (const auto &entry : out.wrappedRegionMemoryRead()) {
        if (notConfined(entry.first)) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &wm = out.wrappedRegionMemory();
        for (auto wit = wm.begin(); wit != wm.end();) {
          if (notConfined(wit->first))
            wit = wm.erase(wit);
          else
            ++wit;
        }
      }
    }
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
        out.set(&CB, WrappedInterval::top(valueBitWidth(&CB)));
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
      if (!out.wrappedRegionMemoryRead().empty())
        havocWrappedRegions(out, expanded);
      if (!out.pointerRegionMemoryRead().empty())
        out.pointerRegionMemory().havocRegions(expanded);
      if (!out.zeroInitRegionsRead().empty()) {
        for (const RegionKey &mk : expanded)
          out.eraseZeroInitRegion(mk.regionId);
      }
    }
    if (eff.updatesOptind && eff.optindRegion) {
      out.regionMemory().strongUpdate(*eff.optindRegion,
                                      Interval{1, std::nullopt, false});
      havocWrappedRegions(out, {*eff.optindRegion});
    }
    if (CB.getType()->isPointerTy()) {
      if (eff.returnsFreshAllocation) {
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, CB);
        uint32_t effId = 0;
        if (summaryId) {
          const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
          if (recentId != 0) {
            foldRecencyForRegion(out, *summaryId, recentId);
            effId = recentId;
          } else {
            effId = *summaryId;
          }
          if (!out.regionMemoryRead().empty())
            out.regionMemory().havocRegionId(effId);
          if (!out.wrappedRegionMemoryRead().empty())
            havocWrappedRegionId(out, effId);
          if (!out.pointerRegionMemoryRead().empty())
            out.pointerRegionMemory().havocRegionId(effId);
          out.eraseZeroInitRegion(effId);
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
          const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(CB);
          if (args.sizeArgIdx >= 0 &&
              static_cast<unsigned>(args.sizeArgIdx) < CB.arg_size()) {
            Interval s = getSignedInterval(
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
            resolvePointerValue(out, CB.getArgOperand(0), O, dl, &F);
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
      const unsigned bw = valueBitWidth(&CB);
      Interval retIv = Interval::top();
      if (eff.returnIntMin.has_value())
        retIv.lo = *eff.returnIntMin;
      if (eff.returnIntMax.has_value())
        retIv.hi = *eff.returnIntMax;
      if (eff.returnIntMaxArgIdx >= 0 &&
          static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB.arg_size()) {
        const Interval argIv = getSignedInterval(
            out,
            CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
        }
      }
      out.set(&CB, wrappedFromSignedInterval(retIv, bw));
    }
  };

  auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  const bool blockWise =
      blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source);
  if (blockWise) {
    auto havocWithRecent = [&](const std::vector<RegionKey> &keys) {
      std::vector<RegionKey> expanded = keys;
      for (const RegionKey &rk : keys) {
        if (auto rId = O->findRecentRegion(rk.regionId))
          expanded.push_back(RegionKey{*rId, rk.offset, rk.size, true});
      }
      if (!out.zeroInitRegionsRead().empty()) {
        for (const RegionKey &rk : expanded)
          out.eraseZeroInitRegion(rk.regionId);
      }
      if (!out.regionMemoryRead().empty())
        out.regionMemory().havocRegions(expanded);
      if (!out.wrappedRegionMemoryRead().empty())
        havocWrappedRegions(out, expanded);
      if (!out.pointerRegionMemoryRead().empty())
        out.pointerRegionMemory().havocRegions(expanded);
    };
    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (needsConservativeMemoryHavoc(I, O != nullptr))
        out.clearRegionMemory();
      out.forgetOriginRelations(&I);
      if (O && dl) {
        if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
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
        } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
          if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
            if (!out.regionMemoryRead().empty())
              out.regionMemory().havocRegionId(*rid);
            if (!out.wrappedRegionMemoryRead().empty())
              havocWrappedRegionId(out, *rid);
            if (!out.pointerRegionMemoryRead().empty())
              out.pointerRegionMemory().havocRegionId(*rid);
            out.eraseZeroInitRegion(*rid);
            if (auto rId = O->findRecentRegion(*rid)) {
              if (!out.regionMemoryRead().empty())
                out.regionMemory().havocRegionId(*rId);
              if (!out.wrappedRegionMemoryRead().empty())
                havocWrappedRegionId(out, *rId);
              if (!out.pointerRegionMemoryRead().empty())
                out.pointerRegionMemory().havocRegionId(*rId);
              out.eraseZeroInitRegion(*rId);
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
      if (I.getType()->isPointerTy())
        out.setPointer(&I, PointerAbstractValue::top());
      else if (I.getType()->isIntegerTy() &&
               I.getType()->getIntegerBitWidth() <= 64)
        out.set(&I, WrappedInterval::top(valueBitWidth(&I)));
    }
  } else {
    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        const Interval length = getSignedInterval(out, MSI->getLength());
        if (length.isPoint() && *length.lo == 0)
          continue;
      }
      if (needsConservativeMemoryHavoc(I, O != nullptr)) {
        out.clearRegionMemory();
      }
      out.forgetOriginRelations(&I);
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
                    resolvePointerValue(out, SI->getValueOperand(), O, dl, &F);
                out.pointerRegionMemory().store(ra.targets, pv);
                if (!out.wrappedRegionMemoryRead().empty())
                  havocWrappedRegions(out, ra.targets);
                if (pv.isDefinitelyNull())
                  out.regionMemory().store(ra.targets, Interval::point(0));
                else if (!out.regionMemoryRead().empty())
                  out.regionMemory().havocRegions(ra.targets);
              } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
                const Interval iv = getSignedInterval(out, SI->getValueOperand());
                out.regionMemory().store(ra.targets, iv);
                if (valTy->getIntegerBitWidth() <= 64) {
                  storeWrappedRegion(
                      out, ra.targets,
                      getWrappedValue(out, SI->getValueOperand()));
                } else if (!out.wrappedRegionMemoryRead().empty()) {
                  havocWrappedRegions(out, ra.targets);
                }
                if (!out.pointerRegionMemoryRead().empty())
                  out.pointerRegionMemory().havocRegions(ra.targets);
              } else {
                if (!out.regionMemoryRead().empty())
                  out.regionMemory().havocRegions(ra.targets);
                if (!out.wrappedRegionMemoryRead().empty())
                  havocWrappedRegions(out, ra.targets);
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
            out = refineForCondition(std::move(out), CB->getArgOperand(0), true,
                                     O, dl);
            if (out.isBottom())
              return out;
          } else if (O && llvm::isa<llvm::MemSetInst>(&I)) {
            const auto *MSI = llvm::cast<llvm::MemSetInst>(&I);
            const PointerAbstractValue destination =
                resolvePointerValue(out, MSI->getRawDest(), O, dl, &F);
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
                if (!out.wrappedRegionMemoryRead().empty())
                  havocWrappedRegionId(out, rk.regionId);
                if (!out.pointerRegionMemoryRead().empty())
                  out.pointerRegionMemory().havocRegionId(rk.regionId);
                if (auto recent = O->findRecentRegion(rk.regionId)) {
                  out.eraseZeroInitRegion(*recent);
                  if (!out.regionMemoryRead().empty())
                    out.regionMemory().havocRegionId(*recent);
                  if (!out.wrappedRegionMemoryRead().empty())
                    havocWrappedRegionId(out, *recent);
                  if (!out.pointerRegionMemoryRead().empty())
                    out.pointerRegionMemory().havocRegionId(*recent);
                }
              }
              // An object-wide fact requires a definite complete overwrite.
              // Partial, unknown-length and may-target writes only invalidate.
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
                const Interval length = getSignedInterval(out, MSI->getLength());
                if (maxObjectBytes && length.lo &&
                    *length.lo >= *maxObjectBytes) {
                  out.zeroInitRegions().insert(region);
                  out.regionMemory().setSmashed(region, Interval::point(0), 0);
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
                               ? getSignedInterval(out, AI->getArraySize())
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
            if (!out.wrappedRegionMemoryRead().empty())
              havocWrappedRegionId(out, effId);
            if (!out.pointerRegionMemoryRead().empty())
              out.pointerRegionMemory().havocRegionId(effId);
            out.eraseZeroInitRegion(effId);
          }
        }
        out.setPointer(&I, PointerAbstractValue::singleton(
                               effId, Interval::point(0), allocIv, false));
      } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        PointerAbstractValue bp =
            resolvePointerValue(out, GEP->getPointerOperand(), O, dl, &F);
        if (dl && !bp.isBottom()) {
          Interval delta =
              computeGepByteDelta(*llvm::cast<llvm::GEPOperator>(GEP), *dl,
                                  [&](const llvm::Value *idx) {
                                    return getSignedInterval(out, idx);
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
                pLoaded = out.pointerRegionMemory().load(ra.targets);
              }
            }
          }
          out.setPointer(&I, pLoaded);
        } else if (LI->getType()->isIntegerTy() &&
                   LI->getType()->getIntegerBitWidth() <= 64) {
          const unsigned bw = valueBitWidth(&I);
          WrappedInterval wLoaded = WrappedInterval::top(bw);
          if (O && dl && !LI->isVolatile()) {
            const auto ts = dl->getTypeStoreSize(LI->getType());
            if (!ts.isScalable()) {
              ResolvedAccess ra =
                  O->resolveAccess(F, &I, LI->getPointerOperand(),
                                   ts.getFixedSize(), LI->getType());
              if (ra.kind == AccessResolutionKind::ExactTargets &&
                  !ra.targets.empty()) {
                const WrappedInterval wExact =
                    loadWrappedRegion(out, ra.targets, bw);
                const Interval iv = out.regionMemory().load(ra.targets);
                const WrappedInterval wFromIv =
                    wrappedFromSignedInterval(iv, bw);
                if (wExact.isTop()) {
                  wLoaded = wFromIv;
                } else if (wFromIv.isTop()) {
                  wLoaded = wExact;
                } else {
                  const WrappedInterval met = wExact.meet(wFromIv);
                  if (!met.isBottom() && met.leq(wExact))
                    wLoaded = met;
                  else
                    wLoaded = wExact;
                }
              }
            }
          }
          out.set(&I, wLoaded);
        }
      } else if (I.getType()->isPointerTy()) {
        PointerAbstractValue ptrRes = PointerAbstractValue::top();
        if (llvm::isa<llvm::BitCastInst>(&I)) {
          ptrRes = resolvePointerValue(out, I.getOperand(0), O, dl, &F);
        } else if (const auto *ASC =
                       llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
          if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0)
            ptrRes = resolvePointerValue(out, I.getOperand(0), O, dl, &F);
        } else if (llvm::isa<llvm::IntToPtrInst>(&I)) {
          WrappedInterval wv = getWrappedValue(out, I.getOperand(0));
          if (wv.isPoint() && wv.lo() == 0)
            ptrRes = PointerAbstractValue::nullPtr();
          else if (!wv.isBottom() && !wv.containsZero())
            ptrRes.mayBeNull = false;
        } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
          WrappedInterval cond = getWrappedValue(out, SI->getCondition());
          PointerAbstractValue tp =
              resolvePointerValue(out, SI->getTrueValue(), O, dl, &F);
          PointerAbstractValue fp =
              resolvePointerValue(out, SI->getFalseValue(), O, dl, &F);
          if (!cond.isBottom() && !cond.containsZero())
            ptrRes = tp;
          else if (cond.isPoint() && cond.lo() == 0)
            ptrRes = fp;
          else
            ptrRes = tp.join(fp);
        }
        out.setPointer(&I, ptrRes);
      } else if (I.getType()->isIntegerTy() &&
                 I.getType()->getIntegerBitWidth() <= 64) {
        out.set(&I, transferWrappedScalar(I, out, O, dl, wrapPolicy_));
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
        const unsigned cw = valueBitWidth(cond);
        const uint64_t cm = WrappedInterval::maskForWidth(cw);
        const bool isDefault = (sw->getDefaultDest() == t.target);
        if (isDefault) {
          std::vector<uint64_t> nonDefaultVals;
          for (const auto &c : sw->cases()) {
            if (c.getCaseSuccessor() != t.target)
              nonDefaultVals.push_back(c.getCaseValue()->getZExtValue() & cm);
          }
          if (!nonDefaultVals.empty()) {
            std::sort(nonDefaultVals.begin(), nonDefaultVals.end());
            nonDefaultVals.erase(
                std::unique(nonDefaultVals.begin(), nonDefaultVals.end()),
                nonDefaultVals.end());
            const WrappedInterval cur = getWrappedValue(out, cond);
            if (cur.isPoint()) {
              if (std::binary_search(nonDefaultVals.begin(),
                                     nonDefaultVals.end(), cur.lo()))
                return bottom();
            } else if (!cur.isBottom() && !cur.isTop() &&
                       cur.cardinality() <= 256) {
              std::optional<uint64_t> firstSurv, lastSurv;
              const uint64_t count = static_cast<uint64_t>(cur.cardinality());
              for (uint64_t step = 0; step < count; ++step) {
                const uint64_t v = (cur.lo() + step) & cm;
                if (!std::binary_search(nonDefaultVals.begin(),
                                        nonDefaultVals.end(), v)) {
                  if (!firstSurv)
                    firstSurv = v;
                  lastSurv = v;
                }
              }
              if (!firstSurv)
                return bottom();
              WrappedInterval refined =
                  WrappedInterval::makeRange(*firstSurv, *lastSurv, cw);
              if (refined != cur)
                tightenWrappedOperand(out, cond, refined);
            } else if (!cur.isBottom() && !cur.isTop()) {
              uint64_t lo = cur.lo();
              uint64_t hi = cur.hi();
              bool trimmed = false;
              while (std::binary_search(nonDefaultVals.begin(),
                                        nonDefaultVals.end(), lo)) {
                if (lo == hi)
                  return bottom();
                lo = (lo + 1) & cm;
                trimmed = true;
              }
              while (std::binary_search(nonDefaultVals.begin(),
                                        nonDefaultVals.end(), hi)) {
                if (lo == hi)
                  return bottom();
                hi = (hi - 1) & cm;
                trimmed = true;
              }
              if (trimmed)
                tightenWrappedOperand(out, cond,
                                      WrappedInterval::makeRange(lo, hi, cw));
            }
          }
        } else {
          WrappedInterval matched = WrappedInterval::bottom(cw);
          bool targetIsCase = false;
          for (const auto &c : sw->cases()) {
            if (c.getCaseSuccessor() == t.target) {
              targetIsCase = true;
              matched = matched.join(WrappedInterval::point(
                  c.getCaseValue()->getZExtValue(), cw));
            }
          }
          if (!targetIsCase)
            return bottom();
          if (!matched.isBottom()) {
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
              tightenWrappedOperand(out, cond, matched);
            }
          }
        }
      }
    }
    if (out.isBottom())
      return out;
    if (t.target) {
      std::vector<std::pair<const llvm::PHINode *, WrappedInterval>> updates;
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
          ptrUpdates.emplace_back(
              phi, resolvePointerValue(out, inc, O, dl, t.target->getParent()));
        } else if (phi->getType()->isIntegerTy() &&
                   phi->getType()->getIntegerBitWidth() <= 64) {
          updates.emplace_back(phi, getWrappedValue(out, inc));
        }
      }
      for (const auto &u : updates) {
        out.forgetOriginRelations(u.first);
        out.set(u.first, u.second);
      }
      for (const auto &u : ptrUpdates)
        out.setPointer(u.first, u.second);
    } else if (t.targetOrdinal == 0 && !F.empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          const llvm::Value *retVal = ret->getReturnValue();
          if (retVal->getType()->isPointerTy()) {
            out.setPointer(&F.getEntryBlock(),
                           resolvePointerValue(out, retVal, O, dl, &F));
            const WrappedInterval rv = getWrappedValue(out, retVal);
            if (rv.isPoint() && rv.lo() == 0)
              out.set(&F.getEntryBlock(), rv);
          } else if (retVal->getType()->isIntegerTy() &&
                     retVal->getType()->getIntegerBitWidth() <= 64) {
            out.set(&F.getEntryBlock(), getWrappedValue(out, retVal));
          }
        }
      }
    }
  }
  return out;
}

WrappedIntervalState
WrappedIntervalDomain::postCall(const Transition &t,
                                const State &callerState) const {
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
      if (!isFunctionLocalValue(caller, kv.first))
        pv.try_emplace(kv.first, kv.second);
    }
    if (pv.empty())
      projected.values_.clear();
  }
  if (!callerState.pointers().empty()) {
    auto &pp = projected.pointers();
    pp.reserve(callerState.pointers().size() + t.callee->arg_size());
    for (const auto &kv : callerState.pointers()) {
      if (!isFunctionLocalValue(caller, kv.first))
        pp.try_emplace(kv.first, kv.second);
    }
    if (pp.empty())
      projected.pointers_.clear();
  }
  projected.regionMemory_ = callerState.regionMemory_;
  projected.wrappedRegionMemory_ = callerState.wrappedRegionMemory_;
  projected.pointerRegionMemory_ = callerState.pointerRegionMemory_;
  projected.zeroInitRegions_ = callerState.zeroInitRegions_;
  if (O) {
    auto inaccessible = [&](uint32_t id) {
      return (caller && O->isStrictlyLocalTo(id, *caller)) ||
             O->isLocalAllocaOf(id, *t.callee);
    };
    auto drop = [&](const RegionKey &k) { return inaccessible(k.regionId); };
    if (!projected.regionMemoryRead().empty())
      projected.regionMemory().eraseIf(drop);
    if (!projected.wrappedRegionMemoryRead().empty()) {
      bool any = false;
      for (const auto &kv : projected.wrappedRegionMemoryRead()) {
        if (drop(kv.first)) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &wm = projected.wrappedRegionMemory();
        for (auto wit = wm.begin(); wit != wm.end();) {
          if (drop(wit->first))
            wit = wm.erase(wit);
          else
            ++wit;
        }
      }
    }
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
          &formal, resolvePointerValue(callerState, actual, O, dl, caller));
    } else if (formal.getType()->isIntegerTy() &&
               formal.getType()->getIntegerBitWidth() <= 64) {
      projected.set(&formal, getWrappedValue(callerState, actual));
    }
    ++actualIdx;
  }
  return projected;
}

WrappedIntervalState
WrappedIntervalDomain::postReturn(const Transition &t, const State &callerState,
                                  const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  if (t.call)
    out.forgetOriginRelations(t.call);
  const llvm::Function *caller =
      t.source ? t.source->getParent()
               : (t.call ? t.call->getFunction() : nullptr);
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  out.regionMemory_ = calleeSummary.regionMemory_;
  out.wrappedRegionMemory_ = calleeSummary.wrappedRegionMemory_;
  out.pointerRegionMemory_ = calleeSummary.pointerRegionMemory_;
  out.zeroInitRegions_ = calleeSummary.zeroInitRegions_;
  if (O) {
    auto inaccessible = [&](uint32_t id) {
      return (callee && O->isLocalAllocaOf(id, *callee)) ||
             (caller && O->isStrictlyLocalTo(id, *caller));
    };
    auto drop = [&](const RegionKey &key) {
      return inaccessible(key.regionId);
    };
    if (!out.regionMemoryRead().empty())
      out.regionMemory().eraseIf(drop);
    if (!out.wrappedRegionMemoryRead().empty()) {
      bool any = false;
      for (const auto &kv : out.wrappedRegionMemoryRead()) {
        if (drop(kv.first)) {
          any = true;
          break;
        }
      }
      if (any) {
        auto &wm = out.wrappedRegionMemory();
        for (auto wit = wm.begin(); wit != wm.end();) {
          if (drop(wit->first))
            wit = wm.erase(wit);
          else
            ++wit;
        }
      }
    }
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
  if (O && caller) {
    llvm::SmallVector<uint32_t, 8> privateRegions;
    auto addPrivate = [&](uint32_t id) {
      if (std::find(privateRegions.begin(), privateRegions.end(), id) ==
          privateRegions.end())
        privateRegions.push_back(id);
    };
    auto collect = [&](const auto &memory) {
      for (const auto &kv : memory.entries())
        if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
          addPrivate(kv.first.regionId);
      for (const auto &kv : memory.smashedEntries())
        if (O->isStrictlyLocalTo(kv.first, *caller))
          addPrivate(kv.first);
    };
    if (!callerState.regionMemoryRead().empty())
      collect(callerState.regionMemory());
    if (!callerState.pointerRegionMemoryRead().empty())
      collect(callerState.pointerRegionMemory());
    if (!callerState.wrappedRegionMemoryRead().empty()) {
      for (const auto &kv : callerState.wrappedRegionMemory())
        if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
          addPrivate(kv.first.regionId);
    }
    if (!callerState.zeroInitRegionsRead().empty()) {
      for (uint32_t region : callerState.zeroInitRegions()) {
        if (O->isStrictlyLocalTo(region, *caller)) {
          addPrivate(region);
          out.zeroInitRegions().insert(region);
        }
      }
    }
    for (uint32_t region : privateRegions) {
      if (!callerState.regionMemoryRead().empty())
        out.regionMemory().copyRegionFrom(callerState.regionMemory(), region);
      copyWrappedRegionFrom(out, callerState, region);
      if (!callerState.pointerRegionMemoryRead().empty())
        out.pointerRegionMemory().copyRegionFrom(
            callerState.pointerRegionMemory(), region);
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
          PointerAbstractValue p = resolvePointerValue(
              calleeSummary, ret->getReturnValue(), O, dl, callee);
          acc = acc.isBottom() ? p : acc.join(p);
        }
      }
      out.setPointer(t.call,
                     acc.isBottom() ? PointerAbstractValue::top() : acc);
    } else if (t.call->getType()->isIntegerTy() &&
               t.call->getType()->getIntegerBitWidth() <= 64) {
      if (!callee->empty()) {
        if (const auto retSlot = calleeSummary.get(&callee->getEntryBlock())) {
          out.set(t.call, *retSlot);
          return out;
        }
      }
      WrappedInterval acc = WrappedInterval::bottom(valueBitWidth(t.call));
      for (const llvm::BasicBlock &bb : *callee) {
        if (const auto *ret =
                llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
            ret && ret->getNumOperands() > 0) {
          WrappedInterval wv =
              getWrappedValue(calleeSummary, ret->getReturnValue());
          acc = acc.isBottom() ? wv : acc.join(wv);
        }
      }
      out.set(t.call, acc.isBottom()
                          ? WrappedInterval::top(valueBitWidth(t.call))
                          : acc);
    }
  }
  return out;
}

WrappedInterval WrappedIntervalDomain::queryWrapped(const State &state,
                                                    const llvm::Value *v) {
  return getWrappedValue(state, v);
}

Interval WrappedIntervalDomain::queryInterval(const State &state,
                                              const llvm::Value *v) {
  return getSignedInterval(state, v);
}

PointerAbstractValue
WrappedIntervalDomain::queryPointer(const State &state, const llvm::Value *v,
                                    const HeapRegionOracle *oracle) {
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
  return resolvePointerValue(state, v, oracle, dl, F);
}

WrappedIntervalState WrappedIntervalDomain::assumeCondition(
    const State &in, const llvm::Value *condition, bool truthy) const {
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return refineForCondition(in, condition, truthy, O, dl);
}

void WrappedIntervalState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  if (values_.read().empty() && pointers_.read().empty()) {
    out << "  top\n";
    return;
  }
  for (const auto &kv : values_.read()) {
    out << "  ";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << " : ";
    if (kv.second.isBottom())
      out << "bottom";
    else if (kv.second.isTop())
      out << "top";
    else
      out << "[" << kv.second.lo() << ", " << kv.second.hi() << "]_i"
          << kv.second.width();
    out << "\n";
  }
}

void WrappedIntervalDomain::refineInterval(State &state, const llvm::Value *v,
                                           const Interval &iv) {
  if (iv.isBottom()) {
    state.setBottom(true);
    return;
  }
  if (!v || !v->getType()->isIntegerTy() ||
      v->getType()->getIntegerBitWidth() > 64)
    return;
  const unsigned w = valueBitWidth(v);
  auto bounded = iv.intersect(machine_integer::range(w));
  if (bounded.isBottom()) {
    state.setBottom(true);
    return;
  }
  tightenWrappedOperand(
      state, v,
      WrappedInterval::makeRange(static_cast<uint64_t>(*bounded.lo),
                                 static_cast<uint64_t>(*bounded.hi), w));
}

WrappedIntervalState WrappedIntervalDomain::backwardPost(
    const Transition &t, const State &preInvariant,
    const State &postState) const {
  return BackwardTransfer<WrappedIntervalDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

WrappedIntervalState WrappedIntervalDomain::forget(State s,
                                                   const llvm::Value *v) const {
  if (s.isBottom() || !v)
    return s;
  s.set(v, WrappedInterval::top());
  s.forgetOriginRelations(v);
  s.setPointer(v, PointerAbstractValue::top());
  return s;
}

WrappedIntervalState WrappedIntervalDomain::forget(
    State s, const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom())
    return s;
  for (const llvm::Value *v : vars) {
    if (!v)
      continue;
    s.set(v, WrappedInterval::top());
    s.forgetOriginRelations(v);
    s.setPointer(v, PointerAbstractValue::top());
  }
  return s;
}

WrappedIntervalState WrappedIntervalDomain::project(
    State s, const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom())
    return s;
  std::set<const llvm::Value *> dropVars;
  for (const auto &kv : s.values()) {
    if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
      dropVars.insert(kv.first);
  }
  for (const auto &kv : s.origins()) {
    if ((!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0) ||
        (kv.second.base && !llvm::isa<llvm::Constant>(kv.second.base) &&
         keep.count(kv.second.base) == 0) ||
        (kv.second.other && !llvm::isa<llvm::Constant>(kv.second.other) &&
         keep.count(kv.second.other) == 0)) {
      dropVars.insert(kv.first);
    }
  }
  for (const auto &kv : s.pointers()) {
    if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
      dropVars.insert(kv.first);
  }
  for (const llvm::Value *v : dropVars) {
    s.set(v, WrappedInterval::top());
    s.forgetOriginRelations(v);
    s.setPointer(v, PointerAbstractValue::top());
  }
  return s;
}

WrappedIntervalState WrappedIntervalDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;
  const State before = s;
  for (const auto &entry : names) {
    s.set(entry.first, WrappedInterval::top());
    s.set(entry.second, WrappedInterval::top());
    s.forgetOriginRelations(entry.first);
    s.forgetOriginRelations(entry.second);
    s.setPointer(entry.first, PointerAbstractValue::top());
    s.setPointer(entry.second, PointerAbstractValue::top());
  }
  for (const auto &entry : names) {
    if (auto wv = before.get(entry.first))
      s.set(entry.second, *wv);
    if (auto pv = before.getPointer(entry.first))
      s.setPointer(entry.second, *pv);
  }
  for (const auto &entry : before.origins()) {
    auto key = names.find(entry.first);
    auto base = names.find(entry.second.base);
    if (key == names.end()) {
      bool overwritten = false;
      for (const auto &r : names)
        overwritten |= (r.second == entry.first);
      if (overwritten)
        continue;
    }
    auto origin = entry.second;
    if (base != names.end()) {
      origin.base = base->second;
    } else {
      bool overwritten = false;
      for (const auto &r : names)
        overwritten |= (r.second == origin.base);
      if (overwritten)
        continue;
    }
    if (origin.other) {
      auto other = names.find(origin.other);
      if (other != names.end()) {
        origin.other = other->second;
      } else {
        bool overwritten = false;
        for (const auto &r : names)
          overwritten |= (r.second == origin.other);
        if (overwritten)
          continue;
      }
    }
    origin.fromInstruction = false;
    s.setOrigin(key == names.end() ? entry.first : key->second, origin);
  }
  return s;
}

WrappedIntervalState WrappedIntervalDomain::expand(
    State s, const llvm::Value *var, const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s = forget(std::move(s), newVar);
  if (auto wv = s.get(var))
    s.set(newVar, *wv);
  if (auto pv = s.getPointer(var))
    s.setPointer(newVar, *pv);
  return s;
}

WrappedIntervalState WrappedIntervalDomain::minimize(State s) const {
  if (s.isBottom())
    return bottom();
  if (!s.values_.empty()) {
    auto &m = s.values_.write();
    domain_transform::pruneExplicitTop(
        m, [](const WrappedInterval &wv) { return wv.isTop(); });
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
