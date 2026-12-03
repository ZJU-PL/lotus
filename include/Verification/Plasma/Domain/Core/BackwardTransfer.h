//===-- Verification/Plasma/Domain/Core/BackwardTransfer.h ------------------===//
//
// General, sound, reusable machine-integer backward transfer engine
// (BackwardTransfer<DomainT>, modeled on Crab's backward_assign_operations)
// supporting SplitWrappedIntervalDomain, KnownBitsDomain, IntervalDomain,
// WrappedIntervalDomain, CongruenceDomain, and OctagonDomain via C++17
// if constexpr dispatch.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MathExtras.h"

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

namespace backward_detail {

constexpr unsigned kMaxForwardCacheInsts = 64;
constexpr unsigned kMaxCongruenceWidth = 1024;

inline uint64_t modInverseOdd64(uint64_t u, unsigned w) noexcept {
  uint64_t inv = 1;
  for (int i = 0; i < 6; ++i)
    inv *= 2 - u * inv;
  return inv & SplitWrappedInterval::maskForWidth(w);
}

inline llvm::APInt modInverseOddAPInt(const llvm::APInt &u) {
  const unsigned w = u.getBitWidth();
  llvm::APInt inv(w, 1);
  if (w <= 1)
    return inv;
  const llvm::APInt two(w, 2);
  for (unsigned iter = 0; iter < 32 && (uint64_t{1} << iter) < w; ++iter)
    inv = inv * (two - u * inv);
  return inv;
}

inline Congruence liftCongruenceMod2W(const Congruence &c, unsigned w) {
  if (c.isBottom())
    return Congruence::bottom();
  if (!w || w > kMaxCongruenceWidth)
    return Congruence::top();
  const Integer twoW = Integer::powerOfTwo(w);
  return Congruence::fromModRem(c.mod() == 0 ? twoW : gcd(c.mod(), twoW),
                                c.rem());
}

inline SplitWrappedInterval intervalToSplitWrapped(const Interval &iv,
                                                   unsigned w) {
  if (iv.isBottom())
    return SplitWrappedInterval::bottom(w);
  if (w == 0 || w > 64)
    return SplitWrappedInterval::top(64);
  const Interval bounded = iv.intersect(machine_integer::range(w));
  if (bounded.isBottom())
    return SplitWrappedInterval::bottom(w);
  if (w == 1) {
    const bool has0 = bounded.lo && *bounded.lo <= 0 && bounded.hi &&
                      *bounded.hi >= 0;
    const bool has1 = bounded.lo && *bounded.lo <= 1 && bounded.hi &&
                      *bounded.hi >= 1;
    if (!has0 && !has1)
      return SplitWrappedInterval::bottom(1);
    if (has0 && has1)
      return SplitWrappedInterval::top(1);
    return SplitWrappedInterval::point(has1 ? 1 : 0, 1);
  }
  if (!bounded.lo || !bounded.hi)
    return SplitWrappedInterval::top(w);
  return SplitWrappedInterval::fromSignedRange(*bounded.lo, *bounded.hi, w);
}

inline WrappedInterval intervalToWrapped(const Interval &iv, unsigned w) {
  if (iv.isBottom())
    return WrappedInterval::bottom(w);
  if (w == 0 || w > 64)
    return WrappedInterval::top(64);
  const Interval bounded = iv.intersect(machine_integer::range(w));
  if (bounded.isBottom())
    return WrappedInterval::bottom(w);
  if (!bounded.lo || !bounded.hi)
    return WrappedInterval::top(w);
  const uint64_t m = WrappedInterval::maskForWidth(w);
  return WrappedInterval::makeRange(static_cast<uint64_t>(*bounded.lo) & m,
                                    static_cast<uint64_t>(*bounded.hi) & m, w);
}

inline std::optional<int64_t> integerToInt64ClampedLower(const Integer &v) {
  if (v.fitsInt64())
    return v.int64();
  if (v < Integer(std::numeric_limits<int64_t>::min()))
    return std::nullopt;
  return std::numeric_limits<int64_t>::max();
}

inline std::optional<int64_t> integerToInt64ClampedUpper(const Integer &v) {
  if (v.fitsInt64())
    return v.int64();
  if (v > Integer(std::numeric_limits<int64_t>::max()))
    return std::nullopt;
  return std::numeric_limits<int64_t>::min();
}

/// Exact integer preimage of `x * y in dst` for non-zero signed interval `y`.
inline Interval exactSignedMulDivPreimage(const Interval &dst,
                                          const Interval &factor) {
  if (dst.isBottom() || factor.isBottom())
    return Interval::bottom();
  if (!factor.lo || !factor.hi)
    return Interval::top();
  if (*factor.lo <= 0 && *factor.hi >= 0)
    return Interval::top();

  auto solvePos = [](const Interval &d, const Integer &rLo,
                     const Integer &rHi) -> Interval {
    std::optional<int64_t> xLo;
    std::optional<int64_t> xHi;
    if (d.lo) {
      const Integer dl(*d.lo);
      const Integer q = dl >= 0 ? ceilDivide(dl, rHi) : ceilDivide(dl, rLo);
      if (q > Integer(std::numeric_limits<int64_t>::max()))
        return Interval::bottom();
      xLo = integerToInt64ClampedLower(q);
    }
    if (d.hi) {
      const Integer dh(*d.hi);
      const Integer q = dh >= 0 ? floorDivide(dh, rLo) : floorDivide(dh, rHi);
      if (q < Integer(std::numeric_limits<int64_t>::min()))
        return Interval::bottom();
      xHi = integerToInt64ClampedUpper(q);
    }
    if (xLo && xHi && *xLo > *xHi)
      return Interval::bottom();
    return Interval{xLo, xHi, false};
  };

  if (*factor.lo > 0)
    return solvePos(dst, Integer(*factor.lo), Integer(*factor.hi));
  // factor.hi < 0: negate both dst and factor.
  Interval negDst = dst.negate();
  return solvePos(negDst, -Integer(*factor.hi), -Integer(*factor.lo));
}

/// Exact signed truncating-toward-zero division preimage for `lhs sdiv rhs = dst`.
inline Interval exactSDivLhsPreimage(const Interval &dstIv,
                                     const Interval &rhsIv, unsigned w) {
  if (dstIv.isBottom() || rhsIv.isBottom())
    return Interval::bottom();
  if (w < 2 || w > 64)
    return Interval::top();
  const Interval rangeW = machine_integer::range(w);
  const Interval q = dstIv.intersect(rangeW);
  const Interval d = rhsIv.intersect(rangeW);
  if (q.isBottom() || d.isBottom())
    return Interval::bottom();
  if (!q.lo || !q.hi || !d.lo || !d.hi)
    return rangeW;

  const Integer minS(*rangeW.lo);
  const Integer maxS(*rangeW.hi);
  const Interval dPos = d.intersect(Interval{int64_t{1}, rangeW.hi, false});
  const Interval dNeg = d.intersect(Interval{rangeW.lo, int64_t{-1}, false});
  if (dPos.isBottom() && dNeg.isBottom())
    return rangeW; // Divisor can only be 0 (UB); stay sound without pruning.

  const Interval qPos = q.intersect(Interval{int64_t{1}, rangeW.hi, false});
  const Interval qNeg = q.intersect(Interval{rangeW.lo, int64_t{-1}, false});
  const bool qHasZero = q.containsZero();

  bool any = false;
  Integer accLo = 0;
  Integer accHi = 0;
  auto addRange = [&](Integer lo, Integer hi) {
    if (lo < minS)
      lo = minS;
    if (hi > maxS)
      hi = maxS;
    if (lo > hi)
      return;
    if (!any) {
      accLo = lo;
      accHi = hi;
      any = true;
    } else {
      if (lo < accLo)
        accLo = lo;
      if (hi > accHi)
        accHi = hi;
    }
  };

  if (!dPos.isBottom()) {
    const Integer dLo(*dPos.lo), dHi(*dPos.hi);
    if (!qPos.isBottom()) {
      const Integer qLo(*qPos.lo), qHi(*qPos.hi);
      addRange(qLo * dLo, qHi * dHi + dHi - 1);
    }
    if (!qNeg.isBottom()) {
      const Integer qLo(*qNeg.lo), qHi(*qNeg.hi);
      addRange(qLo * dHi - dHi + 1, qHi * dLo);
    }
    if (qHasZero)
      addRange(-(dHi - 1), dHi - 1);
  }
  if (!dNeg.isBottom()) {
    const Integer dLo(*dNeg.lo), dHi(*dNeg.hi);
    if (!qPos.isBottom()) {
      const Integer qLo(*qPos.lo), qHi(*qPos.hi);
      addRange(qHi * dLo + dLo + 1, qLo * dHi);
    }
    if (!qNeg.isBottom()) {
      const Integer qLo(*qNeg.lo), qHi(*qNeg.hi);
      addRange(qHi * dHi, qLo * dLo - dLo - 1);
    }
    if (qHasZero) {
      const Integer maxAbsD = -dLo;
      addRange(-(maxAbsD - 1), maxAbsD - 1);
    }
  }
  if (!any)
    return Interval::bottom();
  return Interval{accLo.int64(), accHi.int64(), false};
}

/// Exact unsigned division preimage for `lhs udiv rhs = dst` on SplitWrappedInterval.
inline SplitWrappedInterval
exactUDivLhsPreimageSW(const SplitWrappedInterval &dstSW,
                       const SplitWrappedInterval &rhsSW, unsigned w) {
  if (dstSW.isBottom() || rhsSW.isBottom())
    return SplitWrappedInterval::bottom(w);
  if (w == 0 || w > 64)
    return SplitWrappedInterval::top(64);
  const SplitWrappedInterval nonZeroRhs = rhsSW.excludePoint(0);
  if (nonZeroRhs.isBottom())
    return SplitWrappedInterval::top(w); // Divisor is strictly 0 (UB).

  const __uint128_t maxU = SplitWrappedInterval::maskForWidth(w);
  SplitWrappedInterval acc = SplitWrappedInterval::bottom(w);

  auto collect = [&](uint64_t qLo, uint64_t qHi, uint64_t dLo, uint64_t dHi) {
    if (dLo == 0)
      dLo = 1;
    if (dLo > dHi)
      return;
    const __uint128_t xLo = static_cast<__uint128_t>(qLo) * dLo;
    if (xLo > maxU)
      return;
    __uint128_t xHi =
        static_cast<__uint128_t>(qHi) * dHi + static_cast<__uint128_t>(dHi - 1);
    if (xHi > maxU)
      xHi = maxU;
    acc = acc.join(SplitWrappedInterval::fromUnsignedRange(
        static_cast<uint64_t>(xLo), static_cast<uint64_t>(xHi), w));
  };

  auto forEachHemi = [](const SplitWrappedInterval &sw, auto &&fn) {
    if (sw.hasH0())
      fn(sw.lo0(), sw.hi0());
    if (sw.hasH1())
      fn(sw.lo1(), sw.hi1());
  };
  forEachHemi(dstSW, [&](uint64_t qLo, uint64_t qHi) {
    forEachHemi(nonZeroRhs, [&](uint64_t dLo, uint64_t dHi) {
      collect(qLo, qHi, dLo, dHi);
    });
  });
  return acc;
}

/// Exact bitwise backward transfer on KnownBitsValue.
/// Returns false iff the preimage is bottom (contradiction).
inline bool backwardBitwiseKnownBits(unsigned opcode,
                                     const KnownBitsValue &dstKB,
                                     KnownBitsValue &lhsKB,
                                     KnownBitsValue &rhsKB, bool sameOperand) {
  if (dstKB.isBottom() || lhsKB.isBottom() || rhsKB.isBottom())
    return false;
  const unsigned w = dstKB.bitWidth();
  if (sameOperand) {
    if (opcode == llvm::Instruction::Xor)
      return dstKB.contains(llvm::APInt(w, 0));
    if (opcode == llvm::Instruction::And || opcode == llvm::Instruction::Or) {
      lhsKB = lhsKB.meet(dstKB);
      rhsKB = lhsKB;
      return !lhsKB.isBottom();
    }
    return true;
  }
  if (opcode == llvm::Instruction::Xor) {
    lhsKB = lhsKB.meet(dstKB.xor_(rhsKB));
    if (lhsKB.isBottom())
      return false;
    rhsKB = rhsKB.meet(dstKB.xor_(lhsKB));
    return !rhsKB.isBottom();
  }
  if (opcode == llvm::Instruction::And) {
    llvm::KnownBits nl = lhsKB.raw();
    nl.One |= dstKB.knownOne();
    nl.Zero |= (dstKB.knownZero() & rhsKB.knownOne());
    lhsKB = KnownBitsValue::fromKnownBits(std::move(nl));
    if (lhsKB.isBottom())
      return false;
    llvm::KnownBits nr = rhsKB.raw();
    nr.One |= dstKB.knownOne();
    nr.Zero |= (dstKB.knownZero() & lhsKB.knownOne());
    rhsKB = KnownBitsValue::fromKnownBits(std::move(nr));
    return !rhsKB.isBottom();
  }
  if (opcode == llvm::Instruction::Or) {
    llvm::KnownBits nl = lhsKB.raw();
    nl.Zero |= dstKB.knownZero();
    nl.One |= (dstKB.knownOne() & rhsKB.knownZero());
    lhsKB = KnownBitsValue::fromKnownBits(std::move(nl));
    if (lhsKB.isBottom())
      return false;
    llvm::KnownBits nr = rhsKB.raw();
    nr.Zero |= dstKB.knownZero();
    nr.One |= (dstKB.knownOne() & lhsKB.knownZero());
    rhsKB = KnownBitsValue::fromKnownBits(std::move(nr));
    return !rhsKB.isBottom();
  }
  return true;
}

/// Exact shift backward transfer on KnownBitsValue for a fixed shift count s < w.
inline KnownBitsValue backwardShiftKnownBitsConst(unsigned opcode,
                                                  const KnownBitsValue &dstKB,
                                                  const KnownBitsValue &lhsKB,
                                                  unsigned s) {
  const unsigned w = dstKB.bitWidth();
  if (dstKB.isBottom() || lhsKB.isBottom())
    return KnownBitsValue::bottom(w);
  if (s >= w)
    return lhsKB;
  if (s == 0)
    return lhsKB.meet(dstKB);
  if (opcode == llvm::Instruction::Shl) {
    const llvm::APInt lowMask = llvm::APInt::getLowBitsSet(w, s);
    if (!(dstKB.knownOne() & lowMask).isZero())
      return KnownBitsValue::bottom(w);
    llvm::KnownBits cand(w);
    cand.Zero = dstKB.knownZero().lshr(s);
    cand.One = dstKB.knownOne().lshr(s);
    return lhsKB.meet(KnownBitsValue::fromKnownBits(std::move(cand)));
  }
  if (opcode == llvm::Instruction::LShr) {
    const llvm::APInt highMask = llvm::APInt::getHighBitsSet(w, s);
    if (!(dstKB.knownOne() & highMask).isZero())
      return KnownBitsValue::bottom(w);
    llvm::KnownBits cand(w);
    cand.Zero = dstKB.knownZero().shl(s);
    cand.One = dstKB.knownOne().shl(s);
    return lhsKB.meet(KnownBitsValue::fromKnownBits(std::move(cand)));
  }
  if (opcode == llvm::Instruction::AShr) {
    const llvm::APInt signMask = llvm::APInt::getHighBitsSet(w, s + 1);
    const bool has0 = !(dstKB.knownZero() & signMask).isZero();
    const bool has1 = !(dstKB.knownOne() & signMask).isZero();
    if (has0 && has1)
      return KnownBitsValue::bottom(w);
    llvm::KnownBits cand(w);
    cand.Zero = dstKB.knownZero().shl(s);
    cand.One = dstKB.knownOne().shl(s);
    if (has0)
      cand.Zero.setSignBit();
    if (has1)
      cand.One.setSignBit();
    return lhsKB.meet(KnownBitsValue::fromKnownBits(std::move(cand)));
  }
  return lhsKB;
}

/// Exact shift backward transfer on SplitWrappedInterval for a fixed shift s < w.
inline SplitWrappedInterval
backwardShiftSplitWrappedConst(unsigned opcode,
                               const SplitWrappedInterval &dstSW,
                               const SplitWrappedInterval &lhsSW, unsigned s,
                               unsigned noWrapFlags) {
  const unsigned w = dstSW.width();
  if (dstSW.isBottom() || lhsSW.isBottom())
    return SplitWrappedInterval::bottom(w);
  if (s >= w)
    return lhsSW;
  if (s == 0)
    return lhsSW.meet(dstSW);

  if (opcode == llvm::Instruction::LShr) {
    const uint64_t maxDst = SplitWrappedInterval::maskForWidth(w - s);
    const SplitWrappedInterval validDst =
        dstSW.meet(SplitWrappedInterval::fromUnsignedRange(0, maxDst, w));
    if (validDst.isBottom())
      return SplitWrappedInterval::bottom(w);
    const uint64_t lowOnes = SplitWrappedInterval::maskForWidth(s);
    SplitWrappedInterval acc = SplitWrappedInterval::bottom(w);
    auto addH = [&](uint64_t lo, uint64_t hi) {
      const uint64_t xLo = lo << s;
      const uint64_t xHi = (hi << s) | lowOnes;
      acc = acc.join(SplitWrappedInterval::fromUnsignedRange(xLo, xHi, w));
    };
    if (validDst.hasH0())
      addH(validDst.lo0(), validDst.hi0());
    if (validDst.hasH1())
      addH(validDst.lo1(), validDst.hi1());
    return lhsSW.meet(acc);
  }

  if (opcode == llvm::Instruction::AShr) {
    if (w == 1)
      return lhsSW.meet(dstSW);
    const int64_t minDst =
        -static_cast<int64_t>(uint64_t{1} << (w - 1 - s));
    const int64_t maxDst =
        static_cast<int64_t>((uint64_t{1} << (w - 1 - s)) - 1);
    const SplitWrappedInterval validDst =
        dstSW.meet(SplitWrappedInterval::fromSignedRange(minDst, maxDst, w));
    if (validDst.isBottom())
      return SplitWrappedInterval::bottom(w);
    const Integer factor = Integer::powerOfTwo(s);
    const Integer remMax = factor - 1;
    SplitWrappedInterval acc = SplitWrappedInterval::bottom(w);
    auto addSignedH = [&](uint64_t uLo, uint64_t uHi) {
      const Integer qLo(SplitWrappedInterval::signExtend(uLo, w));
      const Integer qHi(SplitWrappedInterval::signExtend(uHi, w));
      const int64_t xLo = (qLo * factor).int64();
      const int64_t xHi = (qHi * factor + remMax).int64();
      acc = acc.join(SplitWrappedInterval::fromSignedRange(xLo, xHi, w));
    };
    if (validDst.hasH0())
      addSignedH(validDst.lo0(), validDst.hi0());
    if (validDst.hasH1())
      addSignedH(validDst.lo1(), validDst.hi1());
    return lhsSW.meet(acc);
  }

  if (opcode == llvm::Instruction::Shl) {
    // Low s bits of dst must be 0.
    llvm::KnownBits zeroLow(w);
    zeroLow.Zero = llvm::APInt::getLowBitsSet(w, s);
    SplitWrappedInterval validDst = dstSW;
    KnownBitsValue dstKB = dstSW.toKnownBits().meet(
        KnownBitsValue::fromKnownBits(std::move(zeroLow)));
    if (dstKB.isBottom())
      return SplitWrappedInterval::bottom(w);
    SplitWrappedInterval::reduceWithKnownBits(validDst, dstKB);
    if (validDst.isBottom())
      return SplitWrappedInterval::bottom(w);

    SplitWrappedInterval result = lhsSW;
    KnownBitsValue lhsKB =
        backwardShiftKnownBitsConst(opcode, dstKB, lhsSW.toKnownBits(), s);
    if (lhsKB.isBottom())
      return SplitWrappedInterval::bottom(w);
    SplitWrappedInterval::reduceWithKnownBits(result, lhsKB);
    if (result.isBottom())
      return SplitWrappedInterval::bottom(w);

    if ((noWrapFlags & llvm::OverflowingBinaryOperator::NoUnsignedWrap) != 0) {
      result = result.meet(validDst.lshr(SplitWrappedInterval::point(s, w)));
      if (result.isBottom())
        return SplitWrappedInterval::bottom(w);
    }
    if ((noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap) != 0) {
      result = result.meet(validDst.ashr(SplitWrappedInterval::point(s, w)));
      if (result.isBottom())
        return SplitWrappedInterval::bottom(w);
    }
    if (s <= 4 && s < w) {
      const SplitWrappedInterval qSW =
          validDst.lshr(SplitWrappedInterval::point(s, w));
      const uint64_t step = uint64_t{1} << (w - s);
      SplitWrappedInterval joined = SplitWrappedInterval::bottom(w);
      const unsigned count = 1u << s;
      for (unsigned t = 0; t < count; ++t) {
        const SplitWrappedInterval shifted =
            qSW.add(SplitWrappedInterval::point(static_cast<uint64_t>(t) * step,
                                                w));
        joined = joined.join(result.meet(shifted));
      }
      result = result.meet(joined);
    }
    return result;
  }

  return lhsSW;
}

/// Exact modular + non-wrapping backward Mul preimage for `x * factor = dst`
/// on SplitWrappedInterval.
inline SplitWrappedInterval
backwardMulSplitWrapped(const SplitWrappedInterval &dstSW,
                        const SplitWrappedInterval &factorSW,
                        const SplitWrappedInterval &varSW,
                        unsigned noWrapFlags) {
  const unsigned w = dstSW.width();
  if (dstSW.isBottom() || factorSW.isBottom() || varSW.isBottom())
    return SplitWrappedInterval::bottom(w);

  SplitWrappedInterval result = varSW;
  if (!dstSW.containsZero()) {
    result = result.excludePoint(0);
    if (result.isBottom())
      return SplitWrappedInterval::bottom(w);
  }

  if (factorSW.isSingleton()) {
    const uint64_t c = factorSW.singletonBits();
    if (c == 0)
      return dstSW.containsZero() ? result : SplitWrappedInterval::bottom(w);

    const unsigned k = static_cast<unsigned>(llvm::countTrailingZeros(c));
    if (k < w) {
      const uint64_t u = c >> k;
      const uint64_t uInv = modInverseOdd64(u, w);
      const SplitWrappedInterval dPrime =
          dstSW.mul(SplitWrappedInterval::point(uInv, w));
      if (k == 0) {
        result = result.meet(dPrime);
      } else {
        // 2^k * x === dPrime (mod 2^w) -> same as backward Shl by k!
        result = result.meet(backwardShiftSplitWrappedConst(
            llvm::Instruction::Shl, dPrime, result, k, /*noWrapFlags=*/0));
      }
      if (result.isBottom())
        return SplitWrappedInterval::bottom(w);
    }
  }

  // Also check non-wrapping signed / unsigned mathematical division preimage.
  if (w <= 64) {
    const Interval rangeW = machine_integer::range(w);
    const Interval varS = result.toSignedInterval();
    const Interval facS = factorSW.toSignedInterval();
    const Interval prodS = varS.multiply(facS);
    const bool signedNoWrap =
        ((noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap) != 0) ||
        (!prodS.isBottom() && prodS.lo && prodS.hi &&
         IntervalDomain::intervalLeq(prodS, rangeW));
    if (signedNoWrap && !facS.containsZero()) {
      const Interval divPre =
          exactSignedMulDivPreimage(dstSW.toSignedInterval(), facS);
      if (divPre.isBottom())
        return SplitWrappedInterval::bottom(w);
      result = result.meet(intervalToSplitWrapped(divPre, w));
      if (result.isBottom())
        return SplitWrappedInterval::bottom(w);
    }

    const bool unsignedNoWrap =
        ((noWrapFlags & llvm::OverflowingBinaryOperator::NoUnsignedWrap) != 0) ||
        (static_cast<__uint128_t>(result.unsignedMaxBits()) *
             static_cast<__uint128_t>(factorSW.unsignedMaxBits()) <=
         static_cast<__uint128_t>(SplitWrappedInterval::maskForWidth(w)));
    if (unsignedNoWrap && !factorSW.containsZero()) {
      const uint64_t rLo = factorSW.unsignedMinBits();
      const uint64_t rHi = factorSW.unsignedMaxBits();
      const uint64_t dLo = dstSW.unsignedMinBits();
      const uint64_t dHi = dstSW.unsignedMaxBits();
      if (rLo >= 1) {
        const uint64_t xLo =
            static_cast<uint64_t>((static_cast<__uint128_t>(dLo) + rHi - 1) / rHi);
        const uint64_t xHi = dHi / rLo;
        if (xLo > xHi)
          return SplitWrappedInterval::bottom(w);
        result = result.meet(SplitWrappedInterval::fromUnsignedRange(xLo, xHi, w));
      }
    }
  }

  return result;
}

/// Exact backward Mul preimage for KnownBitsValue when factor is constant.
inline KnownBitsValue backwardMulKnownBits(const KnownBitsValue &dstKB,
                                           const KnownBitsValue &factorKB,
                                           const KnownBitsValue &varKB) {
  const unsigned w = dstKB.bitWidth();
  if (dstKB.isBottom() || factorKB.isBottom() || varKB.isBottom())
    return KnownBitsValue::bottom(w);
  if (!factorKB.isConstant())
    return varKB;
  const llvm::APInt c = factorKB.constantValue();
  if (c.isZero())
    return dstKB.contains(llvm::APInt(w, 0)) ? varKB
                                             : KnownBitsValue::bottom(w);
  const unsigned k = c.countTrailingZeros();
  if (k >= w)
    return varKB;
  const llvm::APInt u = c.lshr(k);
  const llvm::APInt uInv = modInverseOddAPInt(u);
  const KnownBitsValue dPrime = dstKB.mul(KnownBitsValue::constant(uInv));
  if (k == 0)
    return varKB.meet(dPrime);
  return backwardShiftKnownBitsConst(llvm::Instruction::Shl, dPrime, varKB, k);
}

inline OctagonState copyOctagonStateMetadata(OctagonState result,
                                             const OctagonState &source,
                                             bool copyMemory,
                                             bool copyOverflow = true) {
  if (copyMemory) {
    for (const auto &entry : source.memory())
      result.setMemory(entry.first, entry.second);
    result.regionMemory() = source.regionMemory();
    result.pointerRegionMemory() = source.pointerRegionMemory();
    result.zeroInitRegions() = source.zeroInitRegions();
  }
  result.pointers() = source.pointers();
  if (copyOverflow) {
    for (const auto &entry : source.overflowIntervals()) {
      if (!result.varToIndex().count(entry.first))
        result.setOverflowInterval(entry.first, entry.second);
    }
  }
  return result;
}

inline void forgetVarOctagon(OctagonState &state, const llvm::Value *v) {
  if (!v || state.isBottom())
    return;
  if (v->getType()->isPointerTy()) {
    state.setPointer(v, PointerAbstractValue::top());
    auto ptrOff = state.ptrOffsetToIndex();
    auto allocSz = state.allocSizeToIndex();
    const bool hasOff = ptrOff.count(v) != 0;
    const bool hasSz = allocSz.count(v) != 0;
    if (hasOff || hasSz) {
      auto matrix = state.closedMatrix();
      if (hasOff) {
        matrix.relaxVarInPlace(ptrOff[v]);
        ptrOff.erase(v);
      }
      if (hasSz) {
        matrix.relaxVarInPlace(allocSz[v]);
        allocSz.erase(v);
      }
      auto result =
          OctagonState(state.varToIndex(), state.regionToIndex(),
                       std::move(ptrOff), std::move(allocSz), std::move(matrix));
      result.compactUnconstrainedVars();
      state = copyOctagonStateMetadata(std::move(result), state, true);
    }
    return;
  }
  if (state.getOverflowInterval(v).has_value())
    state.setOverflowInterval(v, Interval::top());
  auto variables = state.varToIndex();
  auto found = variables.find(v);
  if (found == variables.end())
    return;
  auto matrix = state.closedMatrix();
  matrix.relaxVarInPlace(found->second);
  variables.erase(found);
  auto result = OctagonState(std::move(variables), state.regionToIndex(),
                             state.ptrOffsetToIndex(), state.allocSizeToIndex(),
                             std::move(matrix));
  result.compactUnconstrainedVars();
  state = copyOctagonStateMetadata(std::move(result), state, true);
}

inline void clearMemoryOctagon(OctagonState &state) {
  if (state.isBottom())
    return;
  if (state.regionToIndex().empty() && state.memory().empty() &&
      state.regionMemory().empty() && state.pointerRegionMemory().empty() &&
      state.zeroInitRegions().empty())
    return;
  auto matrix = state.closedMatrix();
  for (const auto &entry : state.regionToIndex())
    matrix.relaxVarInPlace(entry.second);
  auto result = OctagonState(state.varToIndex(), {}, state.ptrOffsetToIndex(),
                             state.allocSizeToIndex(), std::move(matrix));
  result.compactUnconstrainedVars();
  state = copyOctagonStateMetadata(std::move(result), state, /*copyMemory=*/false);
}

template <typename T, typename = void>
struct HasClearRegionMemory : std::false_type {};
template <typename T>
struct HasClearRegionMemory<T, std::void_t<decltype(std::declval<T &>().clearRegionMemory())>>
    : std::true_type {};

template <typename T, typename = void>
struct HasClearMemory : std::false_type {};
template <typename T>
struct HasClearMemory<T, std::void_t<decltype(std::declval<T &>().clearMemory())>>
    : std::true_type {};

template <typename T, typename = void>
struct HasSetPointer : std::false_type {};
template <typename T>
struct HasSetPointer<
    T, std::void_t<decltype(std::declval<T &>().setPointer(
           std::declval<const llvm::Value *>(),
           std::declval<PointerAbstractValue>()))>> : std::true_type {};

template <typename DomainT>
void forgetVar(typename DomainT::State &state, const llvm::Value *v) {
  if (!v)
    return;
  if constexpr (std::is_same_v<DomainT, IntervalDomain>) {
    state.set(v, Interval::top());
    if (v->getType()->isPointerTy())
      state.setPointer(v, PointerAbstractValue::top());
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    state.set(v, Congruence::top());
    if (v->getType()->isPointerTy())
      state.setPtrAlignment(v, Congruence::top());
  } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
    state.set(v, SplitWrappedInterval::top());
    if (v->getType()->isPointerTy())
      state.setPointer(v, PointerAbstractValue::top());
  } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
    state.set(v, WrappedInterval::top());
    state.forgetOriginRelations(v);
    if (v->getType()->isPointerTy())
      state.setPointer(v, PointerAbstractValue::top());
  } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
    state.set(v, KnownBitsValue::top());
  } else if constexpr (std::is_same_v<DomainT, GaugeDomain>) {
    state.set(v, GaugeValue::top());
    if (v->getType()->isPointerTy())
      state.setPointer(v, PointerAbstractValue::top());
  } else if constexpr (std::is_same_v<DomainT, OctagonDomain>) {
    forgetVarOctagon(state, v);
  } else if constexpr (std::is_same_v<DomainT, ZoneDomain>) {
    state.forgetScalar(v);
    if (v->getType()->isPointerTy())
      state.setPointer(v, PointerAbstractValue::top());
  } else if constexpr (std::is_same_v<DomainT, PackedZoneDomain>) {
    PackedZoneDomain::forgetScalar(state, v);
    if (v->getType()->isPointerTy())
      state.setPointer(v, PointerAbstractValue::top());
  } else if constexpr (std::is_same_v<DomainT, PackedOctagonDomain>) {
    PackedOctagonDomain::forgetScalar(state, v);
    if (v->getType()->isPointerTy())
      state.setPointer(v, PointerAbstractValue::top());
  } else {
    state.set(v, Interval::top());
    if constexpr (HasSetPointer<typename DomainT::State>::value) {
      if (v->getType()->isPointerTy())
        state.setPointer(v, PointerAbstractValue::top());
    }
  }
}

template <typename DomainT> void clearMemory(typename DomainT::State &state) {
  if constexpr (std::is_same_v<DomainT, OctagonDomain>) {
    clearMemoryOctagon(state);
  } else if constexpr (std::is_same_v<DomainT, ZoneDomain>) {
    state.clearAllMemory();
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    state.regionMemory().clear();
  } else {
    if constexpr (HasClearMemory<typename DomainT::State>::value)
      state.clearMemory();
    if constexpr (HasClearRegionMemory<typename DomainT::State>::value)
      state.clearRegionMemory();
  }
}

template <typename DomainT>
unsigned extractWrapFlags(const DomainT &domain,
                          const llvm::Instruction &inst) {
  WrapPolicy policy = WrapPolicy::AssumeNoUB;
  if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain> ||
                std::is_same_v<DomainT, WrappedIntervalDomain> ||
                std::is_same_v<DomainT, CongruenceDomain> ||
                std::is_same_v<DomainT, KnownBitsDomain>) {
    policy = domain.getWrapPolicy();
  }
  if (policy == WrapPolicy::StrictWrapping)
    return 0;
  unsigned flags = 0;
  if (const auto *ob = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(&inst)) {
    if (ob->hasNoSignedWrap())
      flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
    if (ob->hasNoUnsignedWrap())
      flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
  }
  return flags;
}

} // namespace backward_detail

/// General, sound machine-integer backward transfer engine for Plasma domains.
template <typename DomainT> class BackwardTransfer {
public:
  using Domain = DomainT;
  using State = typename DomainT::State;

  explicit BackwardTransfer(const DomainT &domain) : domain_(domain) {}

  /// Meet two states soundly even for domains where supportsMeet() is false
  /// (e.g., WrappedIntervalDomain).
  State meetStates(State pre, const State &post) const {
    if (domain_.isBottom(pre) || domain_.isBottom(post))
      return domain_.bottom();
    if (domain_.supportsMeet())
      return domain_.meet(pre, post);
    if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      for (const auto &entry : post.values()) {
        const WrappedInterval met =
            WrappedIntervalDomain::queryWrapped(pre, entry.first)
                .meet(entry.second);
        if (met.isBottom())
          return domain_.bottom();
        pre.set(entry.first, met);
      }
      return pre;
    } else {
      for (const llvm::Value *v : DomainT::trackedVariables(post)) {
        DomainT::refineInterval(pre, v, DomainT::queryInterval(post, v));
        if (domain_.isBottom(pre))
          return domain_.bottom();
      }
      return pre;
    }
  }

  /// Backward transfer for a binary operator `dst = lhs op rhs`.
  State backwardApply(const llvm::BinaryOperator &bo, State pre,
                      const State &post) const {
    if (domain_.isBottom(pre) || domain_.isBottom(post))
      return domain_.bottom();

    const llvm::Value *dst = &bo;
    const llvm::Value *lhs = bo.getOperand(0);
    const llvm::Value *rhs = bo.getOperand(1);
    const unsigned opc = bo.getOpcode();

    if (!dst->getType()->isIntegerTy())
      return meetUnchanged(std::move(pre), post, dst);

    const unsigned w = dst->getType()->getIntegerBitWidth();
    const unsigned noWrapFlags = backward_detail::extractWrapFlags(domain_, bo);
    const bool sameOp = lhs == rhs && !llvm::isa<llvm::UndefValue>(lhs) &&
                        !llvm::isa<llvm::PoisonValue>(lhs);

    if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
      const SplitWrappedInterval dstPost =
          SplitWrappedIntervalDomain::querySplitWrapped(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || w == 0 || w > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardApplySplitWrapped(opc, dstPost, lhs, rhs, w, noWrapFlags,
                                       sameOp, std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      const WrappedInterval dstPost =
          WrappedIntervalDomain::queryWrapped(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || w == 0 || w > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardApplyWrapped(opc, dstPost, lhs, rhs, w, noWrapFlags,
                                  sameOp, std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
      const KnownBitsValue dstPost = KnownBitsDomain::queryKnownBits(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || w == 0)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardApplyKnownBits(opc, dstPost, lhs, rhs, w, sameOp,
                                    std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
      const Congruence dstPost = CongruenceDomain::queryCongruence(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || w == 0 ||
          w > backward_detail::kMaxCongruenceWidth)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardApplyCongruence(opc, dstPost, lhs, rhs, w, noWrapFlags,
                                     sameOp, std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                         std::is_same_v<DomainT, PackedOctagonDomain> ||
                         std::is_same_v<DomainT, ZoneDomain> ||
                         std::is_same_v<DomainT, PackedZoneDomain>) {
      const Interval dstPost = DomainT::queryInterval(post, dst);
      State postCopy = post;
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || w == 0 || w > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardApplyIntervalOrOctagon(opc, dst, dstPost, lhs, rhs, w,
                                            noWrapFlags, sameOp, std::move(pre),
                                            &postCopy);
    } else {
      // IntervalDomain and other interval-view domains.
      const Interval dstPost = DomainT::queryInterval(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || w == 0 || w > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardApplyIntervalOrOctagon(opc, dst, dstPost, lhs, rhs, w,
                                            noWrapFlags, sameOp, std::move(pre),
                                            nullptr);
    }
  }

  /// Backward transfer for a cast instruction `dst = cast(src)`.
  State backwardCast(const llvm::CastInst &ci, State pre,
                     const State &post) const {
    if (domain_.isBottom(pre) || domain_.isBottom(post))
      return domain_.bottom();

    const llvm::Value *dst = &ci;
    const llvm::Value *src = ci.getOperand(0);
    const unsigned opc = ci.getOpcode();

    if (!dst->getType()->isIntegerTy() || !src->getType()->isIntegerTy())
      return meetUnchanged(std::move(pre), post, dst);

    const unsigned srcW = src->getType()->getIntegerBitWidth();
    const unsigned dstW = dst->getType()->getIntegerBitWidth();

    if (opc != llvm::Instruction::Trunc && opc != llvm::Instruction::ZExt &&
        opc != llvm::Instruction::SExt && opc != llvm::Instruction::BitCast)
      return meetUnchanged(std::move(pre), post, dst);

    if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
      const SplitWrappedInterval dstPost =
          SplitWrappedIntervalDomain::querySplitWrapped(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || srcW == 0 || srcW > 64 || dstW == 0 ||
          dstW > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardCastSplitWrapped(opc, dstPost, src, srcW, dstW,
                                      std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      const WrappedInterval dstPost =
          WrappedIntervalDomain::queryWrapped(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || srcW == 0 || srcW > 64 || dstW == 0 ||
          dstW > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardCastWrapped(opc, dstPost, src, srcW, dstW, std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
      const KnownBitsValue dstPost = KnownBitsDomain::queryKnownBits(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || srcW == 0 || dstW == 0)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardCastKnownBits(opc, dstPost, src, srcW, dstW,
                                   std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
      const Congruence dstPost = CongruenceDomain::queryCongruence(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || srcW == 0 || dstW == 0 ||
          srcW > backward_detail::kMaxCongruenceWidth ||
          dstW > backward_detail::kMaxCongruenceWidth)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardCastCongruence(opc, dstPost, src, srcW, dstW,
                                    std::move(pre));
    } else if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                         std::is_same_v<DomainT, PackedOctagonDomain> ||
                         std::is_same_v<DomainT, ZoneDomain> ||
                         std::is_same_v<DomainT, PackedZoneDomain>) {
      const Interval dstPost = DomainT::queryInterval(post, dst);
      State postCopy = post;
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || srcW == 0 || srcW > 64 || dstW == 0 ||
          dstW > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardCastIntervalOrOctagon(opc, dst, dstPost, src, srcW, dstW,
                                           std::move(pre), &postCopy);
    } else {
      const Interval dstPost = DomainT::queryInterval(post, dst);
      pre = meetUnchanged(std::move(pre), post, dst);
      if (domain_.isBottom(pre) || srcW == 0 || srcW > 64 || dstW == 0 ||
          dstW > 64)
        return pre;
      if (dstPost.isBottom())
        return domain_.bottom();
      return backwardCastIntervalOrOctagon(opc, dst, dstPost, src, srcW, dstW,
                                           std::move(pre), nullptr);
    }
  }

  /// Backward transfer for `dst = select cond, trueVal, falseVal`.
  State backwardSelect(const llvm::SelectInst &si, State pre,
                       const State &post) const {
    if (domain_.isBottom(pre) || domain_.isBottom(post))
      return domain_.bottom();

    const llvm::Value *dst = &si;
    const llvm::Value *cond = si.getCondition();
    const llvm::Value *tVal = si.getTrueValue();
    const llvm::Value *fVal = si.getFalseValue();

    if (!dst->getType()->isIntegerTy())
      return meetUnchanged(std::move(pre), post, dst);

    State base = meetUnchanged(std::move(pre), post, dst);
    if (domain_.isBottom(base))
      return domain_.bottom();

    State tBranch = domain_.assumeCondition(base, cond, true);
    if (!domain_.isBottom(tBranch))
      tBranch = refineEqualToPostValue(std::move(tBranch), tVal, post, dst);

    State fBranch = domain_.assumeCondition(base, cond, false);
    if (!domain_.isBottom(fBranch))
      fBranch = refineEqualToPostValue(std::move(fBranch), fVal, post, dst);

    return domain_.join(tBranch, fBranch);
  }

  /// Backward transfer for assuming `cond == truthy`.
  State backwardAssume(const llvm::Value *cond, bool truthy, State pre,
                       const State &post) const {
    if (domain_.isBottom(pre) || domain_.isBottom(post))
      return domain_.bottom();
    State combined = meetStates(std::move(pre), post);
    if (domain_.isBottom(combined))
      return domain_.bottom();
    return domain_.assumeCondition(combined, cond, truthy);
  }

  /// Backward transfer over a Transition `t`: applies terminator guard & PHI
  /// preimages first, then walks `[segmentStart, stopBefore)` in reverse
  /// instruction order to refine `preInvariant` from `postState`.
  State backwardPost(const Transition &t, State preInvariant,
                     const State &postState) const {
    if (domain_.isBottom(preInvariant) || domain_.isBottom(postState))
      return domain_.bottom();

    if (t.kind == TransitionKind::Marker)
      return meetStates(std::move(preInvariant), postState);

    if (t.kind != TransitionKind::Edge || !t.source)
      return preInvariant;

    // Collect instructions in [segmentStart, stopBefore).
    std::vector<const llvm::Instruction *> insts;
    auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
    if (!t.segmentStart) {
      while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
        ++it;
    }
    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      insts.push_back(&I);
    }

    // Build forward intermediate invariants for small blocks so each backward
    // step has tight local pre-invariants (never stale loop-backedge values).
    const bool cacheFwd = insts.size() <= backward_detail::kMaxForwardCacheInsts;
    std::vector<State> fwdStates;
    State preForBlock = preInvariant;
    if (cacheFwd) {
      fwdStates.reserve(insts.size() + 1);
      fwdStates.push_back(preInvariant);
      for (const llvm::Instruction *inst : insts) {
        Transition step = Transition::makeEdge(t.id, t.source, t.source, 0, 1,
                                               inst, inst->getNextNode());
        State next = domain_.post(step, fwdStates.back());
        if (domain_.isBottom(next))
          return domain_.bottom();
        fwdStates.push_back(std::move(next));
      }
    } else {
      for (const llvm::Instruction *inst : insts) {
        if (!inst->getType()->isVoidTy())
          backward_detail::forgetVar<DomainT>(preForBlock, inst);
        if (llvm::isa<llvm::StoreInst>(inst) ||
            llvm::isa<llvm::CallBase>(inst))
          backward_detail::clearMemory<DomainT>(preForBlock);
      }
    }

    const State &endFwd = cacheFwd ? fwdStates.back() : preForBlock;
    State cur = postState;

    // 1. Reverse terminator edge (PHIs at target entry, then branch/switch guard).
    if (t.stopBefore == nullptr && t.landsAtBlockEntry()) {
      if (t.target) {
        cur = backwardPhis(t.source, t.target, endFwd, std::move(cur));
        if (domain_.isBottom(cur))
          return domain_.bottom();
      }
      const llvm::Instruction *term = t.source->getTerminator();
      if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term);
          br && br->isConditional()) {
        if (br->getSuccessor(0) == br->getSuccessor(1)) {
          if (br->getSuccessor(0) != t.target)
            return domain_.bottom();
          cur = meetStates(endFwd, cur);
        } else if (br->getSuccessor(0) == t.target) {
          cur = backwardAssume(br->getCondition(), true, endFwd, cur);
        } else if (br->getSuccessor(1) == t.target) {
          cur = backwardAssume(br->getCondition(), false, endFwd, cur);
        } else {
          return domain_.bottom();
        }
      } else if (const auto *sw = llvm::dyn_cast_or_null<llvm::SwitchInst>(term)) {
        cur = backwardSwitchGuard(*sw, t.target, endFwd, std::move(cur));
      } else {
        cur = meetStates(endFwd, cur);
      }
      if (domain_.isBottom(cur))
        return domain_.bottom();
    } else {
      cur = meetStates(endFwd, cur);
      if (domain_.isBottom(cur))
        return domain_.bottom();
    }

    // 2. Walk block segment instructions in reverse order.
    for (std::size_t idx = insts.size(); idx > 0; --idx) {
      const llvm::Instruction &I = *insts[idx - 1];
      const State &stepPre = cacheFwd ? fwdStates[idx - 1] : preForBlock;

      if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        cur = backwardApply(*bo, stepPre, cur);
      } else if (const auto *ci = llvm::dyn_cast<llvm::CastInst>(&I)) {
        cur = backwardCast(*ci, stepPre, cur);
      } else if (const auto *si = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        cur = backwardSelect(*si, stepPre, cur);
      } else if (const auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        const std::optional<bool> boolVal = queryKnownBool(cur, icmp);
        cur = meetUnchanged(stepPre, cur, icmp);
        if (!domain_.isBottom(cur) && boolVal.has_value())
          cur = domain_.assumeCondition(cur, icmp, *boolVal);
      } else if (const auto *cb = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(
            cb->getCalledOperand() ? cb->getCalledOperand()->stripPointerCasts()
                                   : nullptr);
        if (callee &&
            (callee->getName() == "llvm.assume" ||
             callee->getName() == "__VERIFIER_assume" ||
             callee->getName() == "__CPROVER_assume") &&
            cb->arg_size() >= 1) {
          cur = backwardAssume(cb->getArgOperand(0), true, stepPre, cur);
        } else {
          State postWithout = cur;
          if (!I.getType()->isVoidTy())
            backward_detail::forgetVar<DomainT>(postWithout, &I);
          backward_detail::clearMemory<DomainT>(postWithout);
          cur = meetStates(stepPre, postWithout);
        }
      } else if (llvm::isa<llvm::StoreInst>(&I)) {
        State postWithout = cur;
        backward_detail::clearMemory<DomainT>(postWithout);
        cur = meetStates(stepPre, postWithout);
      } else {
        cur = meetUnchanged(stepPre, cur, &I);
      }

      if (domain_.isBottom(cur))
        return domain_.bottom();
    }

    return meetStates(std::move(preInvariant), cur);
  }

private:
  const DomainT &domain_;

  State meetUnchanged(State pre, const State &post,
                      const llvm::Value *assigned) const {
    State postWithout = post;
    if (assigned)
      backward_detail::forgetVar<DomainT>(postWithout, assigned);
    return meetStates(std::move(pre), postWithout);
  }

  static std::optional<bool> queryKnownBool(const State &state,
                                            const llvm::Value *v) {
    if (!v || !v->getType()->isIntegerTy(1))
      return std::nullopt;
    if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
      const KnownBitsValue kb = KnownBitsDomain::queryKnownBits(state, v);
      if (kb.isConstant())
        return !kb.constantValue().isZero();
      return std::nullopt;
    } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
      const SplitWrappedInterval sw =
          SplitWrappedIntervalDomain::querySplitWrapped(state, v);
      if (sw.isSingleton())
        return sw.singletonBits() != 0;
      return std::nullopt;
    } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      const WrappedInterval wi = WrappedIntervalDomain::queryWrapped(state, v);
      if (wi.isPoint())
        return wi.lo() != 0;
      return std::nullopt;
    } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
      const Congruence c = CongruenceDomain::queryCongruence(state, v);
      if (c.isExactConstant())
        return c.rem() != 0;
      return std::nullopt;
    } else {
      const Interval iv = DomainT::queryInterval(state, v);
      if (iv.isPoint())
        return *iv.lo != 0;
      return std::nullopt;
    }
  }

  State refineEqualToPostValue(State state, const llvm::Value *targetVar,
                               const State &post,
                               const llvm::Value *postVal) const {
    if (domain_.isBottom(state) || !targetVar || !postVal)
      return state;
    if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
      const SplitWrappedInterval desired =
          SplitWrappedIntervalDomain::querySplitWrapped(post, postVal);
      if (desired.isBottom())
        return domain_.bottom();
      const SplitWrappedInterval cur =
          SplitWrappedIntervalDomain::querySplitWrapped(state, targetVar);
      const SplitWrappedInterval met = cur.meet(desired);
      if (met.isBottom())
        return domain_.bottom();
      if (!llvm::isa<llvm::Constant>(targetVar))
        state.set(targetVar, met);
      return state;
    } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      const WrappedInterval desired =
          WrappedIntervalDomain::queryWrapped(post, postVal);
      if (desired.isBottom())
        return domain_.bottom();
      const WrappedInterval cur =
          WrappedIntervalDomain::queryWrapped(state, targetVar);
      const WrappedInterval met = cur.meet(desired);
      if (met.isBottom())
        return domain_.bottom();
      if (!llvm::isa<llvm::Constant>(targetVar))
        state.set(targetVar, met);
      return state;
    } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
      const KnownBitsValue desired =
          KnownBitsDomain::queryKnownBits(post, postVal);
      if (desired.isBottom())
        return domain_.bottom();
      const KnownBitsValue cur =
          KnownBitsDomain::queryKnownBits(state, targetVar);
      const KnownBitsValue met = cur.meet(desired);
      if (met.isBottom())
        return domain_.bottom();
      if (!llvm::isa<llvm::Constant>(targetVar))
        state.set(targetVar, met);
      return state;
    } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
      const Congruence desired =
          CongruenceDomain::queryCongruence(post, postVal);
      if (desired.isBottom())
        return domain_.bottom();
      const Congruence cur =
          CongruenceDomain::queryCongruence(state, targetVar);
      const Congruence met = cur.meet(desired);
      if (met.isBottom())
        return domain_.bottom();
      if (!llvm::isa<llvm::Constant>(targetVar))
        state.set(targetVar, met);
      return state;
    } else if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                         std::is_same_v<DomainT, PackedOctagonDomain> ||
                         std::is_same_v<DomainT, ZoneDomain> ||
                         std::is_same_v<DomainT, PackedZoneDomain>) {
      const Interval desired = DomainT::queryInterval(post, postVal);
      if (desired.isBottom())
        return domain_.bottom();
      if (!llvm::isa<llvm::Constant>(targetVar) && targetVar != postVal) {
        State preimage = post;
        if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                      std::is_same_v<DomainT, PackedZoneDomain>) {
          DomainT::preimageAffine(preimage, postVal, targetVar, 1, 0,
                                  domain_.getMaxPackSize());
        } else {
          DomainT::preimageAffine(preimage, postVal, targetVar, 1, 0);
        }
        state = domain_.meet(state, preimage);
        if (domain_.isBottom(state))
          return domain_.bottom();
      }
      DomainT::refineInterval(state, targetVar, desired);
      return state;
    } else {
      const Interval desired = DomainT::queryInterval(post, postVal);
      if (desired.isBottom())
        return domain_.bottom();
      DomainT::refineInterval(state, targetVar, desired);
      return state;
    }
  }

  State backwardPhis(const llvm::BasicBlock *srcBB,
                     const llvm::BasicBlock *dstBB, const State &endFwd,
                     State post) const {
    std::vector<std::pair<const llvm::PHINode *, const llvm::Value *>> phis;
    for (const llvm::Instruction &I : *dstBB) {
      const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
      if (!phi)
        break;
      const int idx =
          phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(srcBB));
      const llvm::Value *inc =
          idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                   : nullptr;
      phis.emplace_back(phi, inc);
    }
    if (phis.empty())
      return post;

    State postWithoutPhis = post;
    for (const auto &entry : phis)
      backward_detail::forgetVar<DomainT>(postWithoutPhis, entry.first);

    State result = meetStates(endFwd, postWithoutPhis);
    if (domain_.isBottom(result))
      return domain_.bottom();

    for (const auto &entry : phis) {
      if (!entry.second || !entry.first->getType()->isIntegerTy())
        continue;
      result = refineEqualToPostValue(std::move(result), entry.second, post,
                                      entry.first);
      if (domain_.isBottom(result))
        return domain_.bottom();
    }
    return result;
  }

  State backwardSwitchGuard(const llvm::SwitchInst &sw,
                            const llvm::BasicBlock *target, const State &endFwd,
                            State post) const {
    State cur = meetStates(endFwd, post);
    if (domain_.isBottom(cur))
      return domain_.bottom();
    const llvm::Value *cond = sw.getCondition();
    if (!cond || !cond->getType()->isIntegerTy() ||
        llvm::isa<llvm::Constant>(cond))
      return cur;
    const unsigned cw = cond->getType()->getIntegerBitWidth();
    const bool isDefault = (sw.getDefaultDest() == target);
    if (isDefault)
      return cur;

    if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
      if (cw == 0 || cw > 64)
        return cur;
      SplitWrappedInterval matched = SplitWrappedInterval::bottom(cw);
      for (const auto &c : sw.cases()) {
        if (c.getCaseSuccessor() == target)
          matched = matched.join(SplitWrappedInterval::point(
              c.getCaseValue()->getZExtValue(), cw));
      }
      if (matched.isBottom())
        return domain_.bottom();
      const SplitWrappedInterval met =
          SplitWrappedIntervalDomain::querySplitWrapped(cur, cond)
              .meet(matched);
      if (met.isBottom())
        return domain_.bottom();
      cur.set(cond, met);
      return cur;
    } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      if (cw == 0 || cw > 64)
        return cur;
      WrappedInterval matched = WrappedInterval::bottom(cw);
      for (const auto &c : sw.cases()) {
        if (c.getCaseSuccessor() == target)
          matched = matched.join(
              WrappedInterval::point(c.getCaseValue()->getZExtValue(), cw));
      }
      if (matched.isBottom())
        return domain_.bottom();
      const WrappedInterval met =
          WrappedIntervalDomain::queryWrapped(cur, cond).meet(matched);
      if (met.isBottom())
        return domain_.bottom();
      cur.set(cond, met);
      return cur;
    } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
      KnownBitsValue matched = KnownBitsValue::bottom(cw);
      for (const auto &c : sw.cases()) {
        if (c.getCaseSuccessor() == target)
          matched =
              matched.join(KnownBitsValue::constant(c.getCaseValue()->getValue()));
      }
      if (matched.isBottom())
        return domain_.bottom();
      const KnownBitsValue met =
          KnownBitsDomain::queryKnownBits(cur, cond).meet(matched);
      if (met.isBottom())
        return domain_.bottom();
      cur.set(cond, met);
      return cur;
    } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
      if (cw == 0 || cw > backward_detail::kMaxCongruenceWidth)
        return cur;
      Congruence matched = Congruence::bottom();
      for (const auto &c : sw.cases()) {
        if (c.getCaseSuccessor() == target) {
          const Congruence ci =
              cw == 1 ? Congruence::constant(c.getCaseValue()->isZero() ? 0 : 1)
                      : Congruence::constant(c.getCaseValue()->getValue(), true);
          matched = matched.isBottom() ? ci : matched.join(ci);
        }
      }
      if (matched.isBottom())
        return domain_.bottom();
      const Congruence met =
          CongruenceDomain::queryCongruence(cur, cond).meet(matched);
      if (met.isBottom())
        return domain_.bottom();
      cur.set(cond, met);
      return cur;
    } else {
      if (cw == 0 || cw > 64)
        return cur;
      Interval matched = Interval::bottom();
      for (const auto &c : sw.cases()) {
        if (c.getCaseSuccessor() == target) {
          const int64_t v = cw == 1 ? (c.getCaseValue()->isZero() ? 0 : 1)
                                    : c.getCaseValue()->getSExtValue();
          matched = matched.join(Interval::point(v));
        }
      }
      if (matched.isBottom())
        return domain_.bottom();
      DomainT::refineInterval(cur, cond, matched);
      return cur;
    }
  }

  //===--------------------------------------------------------------------===//
  // SplitWrappedIntervalDomain backward transfers
  //===--------------------------------------------------------------------===//
  State backwardApplySplitWrapped(unsigned opc,
                                  const SplitWrappedInterval &dstPost,
                                  const llvm::Value *lhs,
                                  const llvm::Value *rhs, unsigned w,
                                  unsigned noWrapFlags, bool sameOp,
                                  State pre) const {
    if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
      auto refineSW = [&](const llvm::Value *v,
                          const SplitWrappedInterval &cand) -> bool {
        const SplitWrappedInterval cur =
            SplitWrappedIntervalDomain::querySplitWrapped(pre, v);
        const SplitWrappedInterval met = cur.meet(cand);
        if (met.isBottom()) {
          pre.setBottom(true);
          return false;
        }
        if (!llvm::isa<llvm::Constant>(v))
          pre.set(v, met);
        return true;
      };

      const SplitWrappedInterval lhsPre =
          SplitWrappedIntervalDomain::querySplitWrapped(pre, lhs);
      const SplitWrappedInterval rhsPre =
          SplitWrappedIntervalDomain::querySplitWrapped(pre, rhs);
      if (lhsPre.isBottom() || rhsPre.isBottom())
        return domain_.bottom();

      switch (opc) {
      case llvm::Instruction::Add: {
        if (sameOp) {
          const SplitWrappedInterval mulPre =
              backward_detail::backwardMulSplitWrapped(
                  dstPost, SplitWrappedInterval::point(2, w), lhsPre,
                  noWrapFlags);
          refineSW(lhs, mulPre);
          return pre;
        }
        if (!refineSW(lhs, dstPost.sub(rhsPre)))
          return domain_.bottom();
        const SplitWrappedInterval lhsUpdated =
            SplitWrappedIntervalDomain::querySplitWrapped(pre, lhs);
        refineSW(rhs, dstPost.sub(lhsUpdated));
        return pre;
      }
      case llvm::Instruction::Sub: {
        if (sameOp) {
          if (!dstPost.containsZero())
            return domain_.bottom();
          return pre;
        }
        if (!refineSW(lhs, dstPost.add(rhsPre)))
          return domain_.bottom();
        const SplitWrappedInterval lhsUpdated =
            SplitWrappedIntervalDomain::querySplitWrapped(pre, lhs);
        refineSW(rhs, lhsUpdated.sub(dstPost));
        return pre;
      }
      case llvm::Instruction::Mul: {
        if (!refineSW(lhs, backward_detail::backwardMulSplitWrapped(
                               dstPost, rhsPre, lhsPre, noWrapFlags)))
          return domain_.bottom();
        if (!sameOp) {
          const SplitWrappedInterval lhsUpdated =
              SplitWrappedIntervalDomain::querySplitWrapped(pre, lhs);
          refineSW(rhs, backward_detail::backwardMulSplitWrapped(
                            dstPost, lhsUpdated, rhsPre, noWrapFlags));
        }
        return pre;
      }
      case llvm::Instruction::UDiv: {
        const SplitWrappedInterval lhsCand =
            backward_detail::exactUDivLhsPreimageSW(dstPost, rhsPre, w);
        refineSW(lhs, lhsCand);
        return pre;
      }
      case llvm::Instruction::SDiv: {
        const Interval lhsIv = backward_detail::exactSDivLhsPreimage(
            dstPost.toSignedInterval(), rhsPre.toSignedInterval(), w);
        if (lhsIv.isBottom())
          return domain_.bottom();
        refineSW(lhs, backward_detail::intervalToSplitWrapped(lhsIv, w));
        return pre;
      }
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor: {
        KnownBitsValue dstKB = dstPost.toKnownBits();
        KnownBitsValue lhsKB = lhsPre.toKnownBits();
        KnownBitsValue rhsKB = rhsPre.toKnownBits();
        if (!backward_detail::backwardBitwiseKnownBits(opc, dstKB, lhsKB, rhsKB,
                                                       sameOp))
          return domain_.bottom();

        SplitWrappedInterval newL = lhsPre;
        SplitWrappedInterval newR = rhsPre;
        SplitWrappedInterval::reduceWithKnownBits(newL, lhsKB);
        SplitWrappedInterval::reduceWithKnownBits(newR, rhsKB);
        if (newL.isBottom() || newR.isBottom())
          return domain_.bottom();

        if (opc == llvm::Instruction::Xor && !sameOp) {
          newL = newL.meet(dstPost.bitXor(newR));
          if (newL.isBottom())
            return domain_.bottom();
          newR = newR.meet(dstPost.bitXor(newL));
          if (newR.isBottom())
            return domain_.bottom();
        } else if (opc == llvm::Instruction::And) {
          auto [lRef, dRef1] = SplitWrappedInterval::refineComparison(
              llvm::CmpInst::ICMP_UGE, newL, dstPost);
          auto [rRef, dRef2] = SplitWrappedInterval::refineComparison(
              llvm::CmpInst::ICMP_UGE, newR, dstPost);
          (void)dRef1;
          (void)dRef2;
          newL = lRef;
          newR = rRef;
        } else if (opc == llvm::Instruction::Or) {
          auto [lRef, dRef1] = SplitWrappedInterval::refineComparison(
              llvm::CmpInst::ICMP_ULE, newL, dstPost);
          auto [rRef, dRef2] = SplitWrappedInterval::refineComparison(
              llvm::CmpInst::ICMP_ULE, newR, dstPost);
          (void)dRef1;
          (void)dRef2;
          newL = lRef;
          newR = rRef;
        }
        if (!refineSW(lhs, newL))
          return domain_.bottom();
        if (!sameOp)
          refineSW(rhs, newR);
        return pre;
      }
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr: {
        if (rhsPre.isSingleton()) {
          const uint64_t s = rhsPre.singletonBits();
          if (s < w) {
            refineSW(lhs, backward_detail::backwardShiftSplitWrappedConst(
                              opc, dstPost, lhsPre, static_cast<unsigned>(s),
                              noWrapFlags));
          }
          return pre;
        }
        if (rhsPre.unsignedMaxBits() < w) {
          SplitWrappedInterval joinedL = SplitWrappedInterval::bottom(w);
          SplitWrappedInterval joinedR = SplitWrappedInterval::bottom(w);
          for (unsigned s = 0; s < w; ++s) {
            if (!rhsPre.contains(s))
              continue;
            const SplitWrappedInterval cand =
                backward_detail::backwardShiftSplitWrappedConst(
                    opc, dstPost, lhsPre, s, noWrapFlags);
            if (!cand.isBottom()) {
              joinedL = joinedL.join(cand);
              joinedR = joinedR.join(SplitWrappedInterval::point(s, w));
            }
          }
          if (joinedL.isBottom())
            return domain_.bottom();
          if (!refineSW(lhs, joinedL))
            return domain_.bottom();
          if (!sameOp)
            refineSW(rhs, joinedR);
        }
        return pre;
      }
      default:
        return pre;
      }
    }
    return pre;
  }

  State backwardCastSplitWrapped(unsigned opc,
                                 const SplitWrappedInterval &dstPost,
                                 const llvm::Value *src, unsigned srcW,
                                 unsigned dstW, State pre) const {
    if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
      auto refineSW = [&](const SplitWrappedInterval &cand) -> State {
        const SplitWrappedInterval cur =
            SplitWrappedIntervalDomain::querySplitWrapped(pre, src);
        const SplitWrappedInterval met = cur.meet(cand);
        if (met.isBottom())
          return domain_.bottom();
        if (!llvm::isa<llvm::Constant>(src))
          pre.set(src, met);
        return pre;
      };

      const SplitWrappedInterval srcPre =
          SplitWrappedIntervalDomain::querySplitWrapped(pre, src);
      if (srcPre.isBottom())
        return domain_.bottom();

      if (opc == llvm::Instruction::BitCast) {
        return srcW == dstW ? refineSW(dstPost) : pre;
      }
      if (opc == llvm::Instruction::ZExt) {
        const SplitWrappedInterval validDst = dstPost.meet(
            SplitWrappedInterval::fromUnsignedRange(
                0, SplitWrappedInterval::maskForWidth(srcW), dstW));
        if (validDst.isBottom())
          return domain_.bottom();
        return refineSW(validDst.truncTo(srcW));
      }
      if (opc == llvm::Instruction::SExt) {
        if (srcW == 1) {
          const bool has0 = dstPost.contains(0);
          const bool hasAllOnes =
              dstPost.contains(SplitWrappedInterval::maskForWidth(dstW));
          if (!has0 && !hasAllOnes)
            return domain_.bottom();
          if (has0 && !hasAllOnes)
            return refineSW(SplitWrappedInterval::point(0, 1));
          if (!has0 && hasAllOnes)
            return refineSW(SplitWrappedInterval::point(1, 1));
          return pre;
        }
        const SplitWrappedInterval validRange =
            SplitWrappedInterval::fromSignedRange(
                SplitWrappedInterval::minSigned(srcW),
                SplitWrappedInterval::maxSigned(srcW), dstW);
        const SplitWrappedInterval validDst = dstPost.meet(validRange);
        if (validDst.isBottom())
          return domain_.bottom();
        return refineSW(validDst.truncTo(srcW));
      }
      if (opc == llvm::Instruction::Trunc) {
        if (srcPre.truncTo(dstW).meet(dstPost).isBottom())
          return domain_.bottom();
        SplitWrappedInterval refined = srcPre;
        const KnownBitsValue dstKB = dstPost.toKnownBits();
        llvm::KnownBits ext(srcW);
        ext.Zero = dstKB.knownZero().zext(srcW);
        ext.One = dstKB.knownOne().zext(srcW);
        KnownBitsValue srcKB =
            srcPre.toKnownBits().meet(KnownBitsValue::fromKnownBits(std::move(ext)));
        if (srcKB.isBottom())
          return domain_.bottom();
        SplitWrappedInterval::reduceWithKnownBits(refined, srcKB);
        if (refined.isBottom())
          return domain_.bottom();
        // If srcPre fits inside unsigned [0, 2^dstW - 1], trunc is injective.
        const SplitWrappedInterval uFit =
            SplitWrappedInterval::fromUnsignedRange(
                0, SplitWrappedInterval::maskForWidth(dstW), srcW);
        if (refined.leq(uFit))
          refined = refined.meet(dstPost.zextTo(srcW));
        if (dstW > 1) {
          const SplitWrappedInterval sFit =
              SplitWrappedInterval::fromSignedRange(
                  SplitWrappedInterval::minSigned(dstW),
                  SplitWrappedInterval::maxSigned(dstW), srcW);
          if (refined.leq(sFit))
            refined = refined.meet(dstPost.sextTo(srcW));
        }
        return refineSW(refined);
      }
    }
    return pre;
  }

  //===--------------------------------------------------------------------===//
  // WrappedIntervalDomain backward transfers
  //===--------------------------------------------------------------------===//
  State backwardApplyWrapped(unsigned opc, const WrappedInterval &dstPost,
                             const llvm::Value *lhs, const llvm::Value *rhs,
                             unsigned w, unsigned noWrapFlags, bool sameOp,
                             State pre) const {
    if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      auto refineWI = [&](const llvm::Value *v,
                          const WrappedInterval &cand) -> bool {
        const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(pre, v);
        const WrappedInterval met = cur.meet(cand);
        if (met.isBottom()) {
          pre.setBottom(true);
          return false;
        }
        if (!llvm::isa<llvm::Constant>(v))
          pre.set(v, met);
        return true;
      };

      const WrappedInterval lhsPre =
          WrappedIntervalDomain::queryWrapped(pre, lhs);
      const WrappedInterval rhsPre =
          WrappedIntervalDomain::queryWrapped(pre, rhs);
      if (lhsPre.isBottom() || rhsPre.isBottom())
        return domain_.bottom();

      auto swToWI = [w](const SplitWrappedInterval &sw) -> WrappedInterval {
        if (sw.isBottom())
          return WrappedInterval::bottom(w);
        if (sw.isTop())
          return WrappedInterval::top(w);
        WrappedInterval acc = WrappedInterval::bottom(w);
        if (sw.hasH0())
          acc = acc.join(WrappedInterval::makeRange(sw.lo0(), sw.hi0(), w));
        if (sw.hasH1())
          acc = acc.join(WrappedInterval::makeRange(sw.lo1(), sw.hi1(), w));
        return acc;
      };

      switch (opc) {
      case llvm::Instruction::Add: {
        if (sameOp) {
          const SplitWrappedInterval mulPre =
              backward_detail::backwardMulSplitWrapped(
                  SplitWrappedInterval::fromWrappedInterval(dstPost),
                  SplitWrappedInterval::point(2, w),
                  SplitWrappedInterval::fromWrappedInterval(lhsPre),
                  noWrapFlags);
          refineWI(lhs, swToWI(mulPre));
          return pre;
        }
        if (!refineWI(lhs, dstPost.sub(rhsPre)))
          return domain_.bottom();
        const WrappedInterval lhsUpdated =
            WrappedIntervalDomain::queryWrapped(pre, lhs);
        refineWI(rhs, dstPost.sub(lhsUpdated));
        return pre;
      }
      case llvm::Instruction::Sub: {
        if (sameOp) {
          if (!dstPost.containsZero())
            return domain_.bottom();
          return pre;
        }
        if (!refineWI(lhs, dstPost.add(rhsPre)))
          return domain_.bottom();
        const WrappedInterval lhsUpdated =
            WrappedIntervalDomain::queryWrapped(pre, lhs);
        refineWI(rhs, lhsUpdated.sub(dstPost));
        return pre;
      }
      case llvm::Instruction::Mul: {
        const SplitWrappedInterval dstSW =
            SplitWrappedInterval::fromWrappedInterval(dstPost);
        const SplitWrappedInterval lhsSW =
            SplitWrappedInterval::fromWrappedInterval(lhsPre);
        const SplitWrappedInterval rhsSW =
            SplitWrappedInterval::fromWrappedInterval(rhsPre);
        if (!refineWI(lhs, swToWI(backward_detail::backwardMulSplitWrapped(
                               dstSW, rhsSW, lhsSW, noWrapFlags))))
          return domain_.bottom();
        if (!sameOp) {
          const SplitWrappedInterval lhsUpdatedSW =
              SplitWrappedInterval::fromWrappedInterval(
                  WrappedIntervalDomain::queryWrapped(pre, lhs));
          refineWI(rhs, swToWI(backward_detail::backwardMulSplitWrapped(
                            dstSW, lhsUpdatedSW, rhsSW, noWrapFlags)));
        }
        return pre;
      }
      case llvm::Instruction::UDiv: {
        const SplitWrappedInterval lhsCand =
            backward_detail::exactUDivLhsPreimageSW(
                SplitWrappedInterval::fromWrappedInterval(dstPost),
                SplitWrappedInterval::fromWrappedInterval(rhsPre), w);
        refineWI(lhs, swToWI(lhsCand));
        return pre;
      }
      case llvm::Instruction::SDiv: {
        const Interval lhsIv = backward_detail::exactSDivLhsPreimage(
            dstPost.toSignedInterval(), rhsPre.toSignedInterval(), w);
        if (lhsIv.isBottom())
          return domain_.bottom();
        refineWI(lhs, backward_detail::intervalToWrapped(lhsIv, w));
        return pre;
      }
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor: {
        SplitWrappedInterval dstSW =
            SplitWrappedInterval::fromWrappedInterval(dstPost);
        SplitWrappedInterval lhsSW =
            SplitWrappedInterval::fromWrappedInterval(lhsPre);
        SplitWrappedInterval rhsSW =
            SplitWrappedInterval::fromWrappedInterval(rhsPre);
        KnownBitsValue dstKB = dstSW.toKnownBits();
        KnownBitsValue lhsKB = lhsSW.toKnownBits();
        KnownBitsValue rhsKB = rhsSW.toKnownBits();
        if (!backward_detail::backwardBitwiseKnownBits(opc, dstKB, lhsKB, rhsKB,
                                                       sameOp))
          return domain_.bottom();
        SplitWrappedInterval::reduceWithKnownBits(lhsSW, lhsKB);
        SplitWrappedInterval::reduceWithKnownBits(rhsSW, rhsKB);
        if (lhsSW.isBottom() || rhsSW.isBottom())
          return domain_.bottom();
        if (opc == llvm::Instruction::Xor && !sameOp) {
          if (!refineWI(lhs, dstPost.binary(llvm::Instruction::Xor, rhsPre)
                                 .meet(swToWI(lhsSW))))
            return domain_.bottom();
          const WrappedInterval lhsUpdated =
              WrappedIntervalDomain::queryWrapped(pre, lhs);
          refineWI(rhs, dstPost.binary(llvm::Instruction::Xor, lhsUpdated)
                            .meet(swToWI(rhsSW)));
          return pre;
        }
        if (!refineWI(lhs, swToWI(lhsSW)))
          return domain_.bottom();
        if (!sameOp)
          refineWI(rhs, swToWI(rhsSW));
        return pre;
      }
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr: {
        const SplitWrappedInterval dstSW =
            SplitWrappedInterval::fromWrappedInterval(dstPost);
        const SplitWrappedInterval lhsSW =
            SplitWrappedInterval::fromWrappedInterval(lhsPre);
        const SplitWrappedInterval rhsSW =
            SplitWrappedInterval::fromWrappedInterval(rhsPre);
        if (rhsSW.isSingleton() && rhsSW.singletonBits() < w) {
          refineWI(lhs,
                   swToWI(backward_detail::backwardShiftSplitWrappedConst(
                       opc, dstSW, lhsSW,
                       static_cast<unsigned>(rhsSW.singletonBits()),
                       noWrapFlags)));
        } else if (rhsSW.unsignedMaxBits() < w) {
          SplitWrappedInterval joinedL = SplitWrappedInterval::bottom(w);
          SplitWrappedInterval joinedR = SplitWrappedInterval::bottom(w);
          for (unsigned s = 0; s < w; ++s) {
            if (!rhsSW.contains(s))
              continue;
            const SplitWrappedInterval cand =
                backward_detail::backwardShiftSplitWrappedConst(
                    opc, dstSW, lhsSW, s, noWrapFlags);
            if (!cand.isBottom()) {
              joinedL = joinedL.join(cand);
              joinedR = joinedR.join(SplitWrappedInterval::point(s, w));
            }
          }
          if (joinedL.isBottom())
            return domain_.bottom();
          if (!refineWI(lhs, swToWI(joinedL)))
            return domain_.bottom();
          if (!sameOp)
            refineWI(rhs, swToWI(joinedR));
        }
        return pre;
      }
      default:
        return pre;
      }
    }
    return pre;
  }

  State backwardCastWrapped(unsigned opc, const WrappedInterval &dstPost,
                            const llvm::Value *src, unsigned srcW,
                            unsigned dstW, State pre) const {
    if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
      auto refineWI = [&](const WrappedInterval &cand) -> State {
        const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(pre, src);
        const WrappedInterval met = cur.meet(cand);
        if (met.isBottom())
          return domain_.bottom();
        if (!llvm::isa<llvm::Constant>(src))
          pre.set(src, met);
        return pre;
      };
      const WrappedInterval srcPre =
          WrappedIntervalDomain::queryWrapped(pre, src);
      if (srcPre.isBottom())
        return domain_.bottom();
      if (opc == llvm::Instruction::BitCast)
        return srcW == dstW ? refineWI(dstPost) : pre;
      if (opc == llvm::Instruction::ZExt) {
        const WrappedInterval validDst = dstPost.meet(
            WrappedInterval::makeRange(0, WrappedInterval::maskForWidth(srcW),
                                       dstW));
        if (validDst.isBottom())
          return domain_.bottom();
        return refineWI(validDst.truncTo(srcW));
      }
      if (opc == llvm::Instruction::SExt) {
        if (srcW == 1) {
          const bool has0 = dstPost.contains(0);
          const bool hasAllOnes =
              dstPost.contains(WrappedInterval::maskForWidth(dstW));
          if (!has0 && !hasAllOnes)
            return domain_.bottom();
          if (has0 && !hasAllOnes)
            return refineWI(WrappedInterval::point(0, 1));
          if (!has0 && hasAllOnes)
            return refineWI(WrappedInterval::point(1, 1));
          return pre;
        }
        const uint64_t m = WrappedInterval::maskForWidth(dstW);
        const WrappedInterval validRange = WrappedInterval::makeRange(
            static_cast<uint64_t>(WrappedInterval::minSigned(srcW)) & m,
            static_cast<uint64_t>(WrappedInterval::maxSigned(srcW)) & m, dstW);
        const WrappedInterval validDst = dstPost.meet(validRange);
        if (validDst.isBottom())
          return domain_.bottom();
        return refineWI(validDst.truncTo(srcW));
      }
      if (opc == llvm::Instruction::Trunc) {
        if (srcPre.truncTo(dstW).meet(dstPost).isBottom())
          return domain_.bottom();
        const WrappedInterval uFit = WrappedInterval::makeRange(
            0, WrappedInterval::maskForWidth(dstW), srcW);
        if (srcPre.leq(uFit))
          return refineWI(dstPost.zextTo(srcW));
        if (dstW > 1) {
          const uint64_t m = WrappedInterval::maskForWidth(srcW);
          const WrappedInterval sFit = WrappedInterval::makeRange(
              static_cast<uint64_t>(WrappedInterval::minSigned(dstW)) & m,
              static_cast<uint64_t>(WrappedInterval::maxSigned(dstW)) & m,
              srcW);
          if (srcPre.leq(sFit))
            return refineWI(dstPost.sextTo(srcW));
        }
      }
    }
    return pre;
  }

  //===--------------------------------------------------------------------===//
  // KnownBitsDomain backward transfers
  //===--------------------------------------------------------------------===//
  State backwardApplyKnownBits(unsigned opc, const KnownBitsValue &dstPost,
                               const llvm::Value *lhs, const llvm::Value *rhs,
                               unsigned w, bool sameOp, State pre) const {
    if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
      auto refineKB = [&](const llvm::Value *v,
                          const KnownBitsValue &cand) -> bool {
        const KnownBitsValue cur = KnownBitsDomain::queryKnownBits(pre, v);
        const KnownBitsValue met = cur.meet(cand);
        if (met.isBottom()) {
          pre.setBottom(true);
          return false;
        }
        if (!llvm::isa<llvm::Constant>(v))
          pre.set(v, met);
        return true;
      };

      const KnownBitsValue lhsPre = KnownBitsDomain::queryKnownBits(pre, lhs);
      const KnownBitsValue rhsPre = KnownBitsDomain::queryKnownBits(pre, rhs);
      if (lhsPre.isBottom() || rhsPre.isBottom())
        return domain_.bottom();

      switch (opc) {
      case llvm::Instruction::Add: {
        if (sameOp) {
          refineKB(lhs, backward_detail::backwardMulKnownBits(
                            dstPost, KnownBitsValue::constant(2, w), lhsPre));
          return pre;
        }
        if (!refineKB(lhs, dstPost.sub(rhsPre)))
          return domain_.bottom();
        const KnownBitsValue lhsUpdated =
            KnownBitsDomain::queryKnownBits(pre, lhs);
        refineKB(rhs, dstPost.sub(lhsUpdated));
        return pre;
      }
      case llvm::Instruction::Sub: {
        if (sameOp) {
          if (!dstPost.contains(llvm::APInt(w, 0)))
            return domain_.bottom();
          return pre;
        }
        if (!refineKB(lhs, dstPost.add(rhsPre)))
          return domain_.bottom();
        const KnownBitsValue lhsUpdated =
            KnownBitsDomain::queryKnownBits(pre, lhs);
        refineKB(rhs, lhsUpdated.sub(dstPost));
        return pre;
      }
      case llvm::Instruction::Mul: {
        if (!refineKB(lhs, backward_detail::backwardMulKnownBits(
                               dstPost, rhsPre, lhsPre)))
          return domain_.bottom();
        if (!sameOp) {
          const KnownBitsValue lhsUpdated =
              KnownBitsDomain::queryKnownBits(pre, lhs);
          refineKB(rhs, backward_detail::backwardMulKnownBits(
                            dstPost, lhsUpdated, rhsPre));
        }
        return pre;
      }
      case llvm::Instruction::UDiv: {
        if (w <= 64) {
          const SplitWrappedInterval lhsCand =
              backward_detail::exactUDivLhsPreimageSW(
                  SplitWrappedInterval::fromKnownBits(dstPost),
                  SplitWrappedInterval::fromKnownBits(rhsPre), w);
          if (lhsCand.isBottom())
            return domain_.bottom();
          refineKB(lhs, lhsCand.toKnownBits());
        }
        return pre;
      }
      case llvm::Instruction::SDiv: {
        if (w >= 2 && w <= 64) {
          const Interval lhsIv = backward_detail::exactSDivLhsPreimage(
              dstPost.toSignedInterval(), rhsPre.toSignedInterval(), w);
          if (lhsIv.isBottom())
            return domain_.bottom();
          const SplitWrappedInterval sw =
              backward_detail::intervalToSplitWrapped(lhsIv, w);
          refineKB(lhs, sw.toKnownBits());
        }
        return pre;
      }
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor: {
        KnownBitsValue newL = lhsPre;
        KnownBitsValue newR = rhsPre;
        if (!backward_detail::backwardBitwiseKnownBits(opc, dstPost, newL, newR,
                                                       sameOp))
          return domain_.bottom();
        if (!refineKB(lhs, newL))
          return domain_.bottom();
        if (!sameOp)
          refineKB(rhs, newR);
        return pre;
      }
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr: {
        if (rhsPre.isConstant()) {
          const llvm::APInt s = rhsPre.constantValue();
          if (s.ult(w)) {
            refineKB(lhs, backward_detail::backwardShiftKnownBitsConst(
                              opc, dstPost, lhsPre,
                              static_cast<unsigned>(s.getZExtValue())));
          }
          return pre;
        }
        if (w <= 64) {
          const llvm::APInt maxAmt = rhsPre.raw().getMaxValue();
          if (maxAmt.ult(w)) {
            KnownBitsValue joinedL = KnownBitsValue::bottom(w);
            KnownBitsValue joinedR = KnownBitsValue::bottom(w);
            for (unsigned s = 0; s < w; ++s) {
              if (!rhsPre.contains(s))
                continue;
              const KnownBitsValue cand =
                  backward_detail::backwardShiftKnownBitsConst(opc, dstPost,
                                                               lhsPre, s);
              if (!cand.isBottom()) {
                joinedL = joinedL.join(cand);
                joinedR = joinedR.join(KnownBitsValue::constant(s, w));
              }
            }
            if (joinedL.isBottom())
              return domain_.bottom();
            if (!refineKB(lhs, joinedL))
              return domain_.bottom();
            if (!sameOp)
              refineKB(rhs, joinedR);
          }
        }
        return pre;
      }
      default:
        return pre;
      }
    }
    return pre;
  }

  State backwardCastKnownBits(unsigned opc, const KnownBitsValue &dstPost,
                              const llvm::Value *src, unsigned srcW,
                              unsigned dstW, State pre) const {
    if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
      auto refineKB = [&](const KnownBitsValue &cand) -> State {
        const KnownBitsValue cur = KnownBitsDomain::queryKnownBits(pre, src);
        const KnownBitsValue met = cur.meet(cand);
        if (met.isBottom())
          return domain_.bottom();
        if (!llvm::isa<llvm::Constant>(src))
          pre.set(src, met);
        return pre;
      };
      if (opc == llvm::Instruction::BitCast)
        return srcW == dstW ? refineKB(dstPost) : pre;
      if (opc == llvm::Instruction::Trunc) {
        llvm::KnownBits cand(srcW);
        cand.Zero = dstPost.knownZero().zext(srcW);
        cand.One = dstPost.knownOne().zext(srcW);
        return refineKB(KnownBitsValue::fromKnownBits(std::move(cand)));
      }
      if (opc == llvm::Instruction::ZExt) {
        const llvm::APInt highMask =
            llvm::APInt::getHighBitsSet(dstW, dstW - srcW);
        if (!(dstPost.knownOne() & highMask).isZero())
          return domain_.bottom();
        return refineKB(dstPost.trunc(srcW));
      }
      if (opc == llvm::Instruction::SExt) {
        const llvm::APInt signMask =
            llvm::APInt::getHighBitsSet(dstW, dstW - srcW + 1);
        const bool has0 = !(dstPost.knownZero() & signMask).isZero();
        const bool has1 = !(dstPost.knownOne() & signMask).isZero();
        if (has0 && has1)
          return domain_.bottom();
        llvm::KnownBits cand = dstPost.trunc(srcW).raw();
        if (has0)
          cand.Zero.setSignBit();
        if (has1)
          cand.One.setSignBit();
        return refineKB(KnownBitsValue::fromKnownBits(std::move(cand)));
      }
    }
    return pre;
  }

  //===--------------------------------------------------------------------===//
  // CongruenceDomain backward transfers
  //===--------------------------------------------------------------------===//
  State backwardApplyCongruence(unsigned opc, const Congruence &dstPost,
                                const llvm::Value *lhs, const llvm::Value *rhs,
                                unsigned w, unsigned noWrapFlags, bool sameOp,
                                State pre) const {
    if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
      auto refineCong = [&](const llvm::Value *v, const Congruence &cand) -> bool {
        const Congruence cur = CongruenceDomain::queryCongruence(pre, v);
        Congruence met = cur.meet(cand);
        if (met.isBottom()) {
          pre.setBottom(true);
          return false;
        }
        if (v->getType()->isIntegerTy() &&
            v->getType()->getIntegerBitWidth() <= 64) {
          const Interval iv = met.refineInterval(
              machine_integer::range(v->getType()->getIntegerBitWidth()));
          if (iv.isBottom()) {
            pre.setBottom(true);
            return false;
          }
          if (iv.isPoint())
            met = Congruence::constant(*iv.lo);
        }
        if (!llvm::isa<llvm::Constant>(v))
          pre.set(v, met);
        return true;
      };

      const Congruence lhsPre = CongruenceDomain::queryCongruence(pre, lhs);
      const Congruence rhsPre = CongruenceDomain::queryCongruence(pre, rhs);
      if (lhsPre.isBottom() || rhsPre.isBottom())
        return domain_.bottom();

      const bool hasNSW =
          (noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap) != 0;
      auto targetForWrap = [&](bool noWrap) {
        return noWrap ? dstPost : backward_detail::liftCongruenceMod2W(dstPost, w);
      };

      switch (opc) {
      case llvm::Instruction::Add: {
        bool noWrap = hasNSW;
        if (!noWrap && w <= 64) {
          const Interval sum =
              CongruenceDomain::queryInterval(pre, lhs).add(
                  CongruenceDomain::queryInterval(pre, rhs));
          noWrap = !sum.isBottom() && sum.lo && sum.hi &&
                   IntervalDomain::intervalLeq(sum, machine_integer::range(w));
        }
        const Congruence target = targetForWrap(noWrap);
        if (sameOp) {
          refineCong(lhs, target.preimageMultiply(Integer(2)));
          return pre;
        }
        if (!refineCong(lhs, target.sub(rhsPre)))
          return domain_.bottom();
        const Congruence lhsUpdated =
            CongruenceDomain::queryCongruence(pre, lhs);
        refineCong(rhs, target.sub(lhsUpdated));
        return pre;
      }
      case llvm::Instruction::Sub: {
        if (sameOp) {
          if (!dstPost.contains(0))
            return domain_.bottom();
          return pre;
        }
        bool noWrap = hasNSW;
        if (!noWrap && w <= 64) {
          const Interval diff =
              CongruenceDomain::queryInterval(pre, lhs).subtract(
                  CongruenceDomain::queryInterval(pre, rhs));
          noWrap = !diff.isBottom() && diff.lo && diff.hi &&
                   IntervalDomain::intervalLeq(diff, machine_integer::range(w));
        }
        const Congruence target = targetForWrap(noWrap);
        if (!refineCong(lhs, target.add(rhsPre)))
          return domain_.bottom();
        const Congruence lhsUpdated =
            CongruenceDomain::queryCongruence(pre, lhs);
        refineCong(rhs, lhsUpdated.sub(target));
        return pre;
      }
      case llvm::Instruction::Mul: {
        bool noWrap = hasNSW;
        if (!noWrap && w <= 64) {
          const Interval prod =
              CongruenceDomain::queryInterval(pre, lhs).multiply(
                  CongruenceDomain::queryInterval(pre, rhs));
          noWrap = !prod.isBottom() && prod.lo && prod.hi &&
                   IntervalDomain::intervalLeq(prod, machine_integer::range(w));
        }
        const Congruence target = targetForWrap(noWrap);
        if (rhsPre.isExactConstant()) {
          if (!refineCong(lhs, target.preimageMultiply(rhsPre.rem())))
            return domain_.bottom();
        }
        if (!sameOp) {
          const Congruence lhsUpdated =
              CongruenceDomain::queryCongruence(pre, lhs);
          if (lhsUpdated.isExactConstant())
            refineCong(rhs, target.preimageMultiply(lhsUpdated.rem()));
        }
        return pre;
      }
      case llvm::Instruction::SDiv: {
        if (w >= 2 && w <= 64) {
          const Interval lhsIv = backward_detail::exactSDivLhsPreimage(
              dstPost.refineInterval(machine_integer::range(w)),
              CongruenceDomain::queryInterval(pre, rhs), w);
          if (lhsIv.isBottom())
            return domain_.bottom();
          CongruenceDomain::refineInterval(pre, lhs, lhsIv);
        }
        return pre;
      }
      case llvm::Instruction::UDiv: {
        if (w <= 64) {
          const SplitWrappedInterval dstSW =
              backward_detail::intervalToSplitWrapped(
                  dstPost.refineInterval(machine_integer::range(w)), w);
          const SplitWrappedInterval rhsSW =
              backward_detail::intervalToSplitWrapped(
                  CongruenceDomain::queryInterval(pre, rhs), w);
          const SplitWrappedInterval lhsSW =
              backward_detail::exactUDivLhsPreimageSW(dstSW, rhsSW, w);
          if (lhsSW.isBottom())
            return domain_.bottom();
          CongruenceDomain::refineInterval(pre, lhs, lhsSW.toSignedInterval());
        }
        return pre;
      }
      case llvm::Instruction::Xor: {
        if (sameOp) {
          if (!dstPost.contains(0))
            return domain_.bottom();
          return pre;
        }
        if (!refineCong(lhs, dstPost.bitwise(llvm::Instruction::Xor, rhsPre, w)))
          return domain_.bottom();
        const Congruence lhsUpdated =
            CongruenceDomain::queryCongruence(pre, lhs);
        refineCong(rhs, dstPost.bitwise(llvm::Instruction::Xor, lhsUpdated, w));
        return pre;
      }
      case llvm::Instruction::And: {
        if (sameOp) {
          refineCong(lhs, dstPost);
          return pre;
        }
        auto tryMask = [&](const llvm::Value *xOp, const Congruence &mC) -> bool {
          if (!mC.isExactConstant())
            return true;
          const llvm::APInt mBits = mC.rem().bits(w);
          if (!mBits.isMask())
            return true;
          const unsigned k = mBits.countTrailingOnes();
          if (dstPost.isExactConstant()) {
            const llvm::APInt rBits = dstPost.rem().bits(w);
            if (!(rBits & ~mBits).isZero()) {
              pre.setBottom(true);
              return false;
            }
            if (k == w) {
              return refineCong(xOp, dstPost);
            }
            Integer rVal = 0;
            if (rBits.getActiveBits() <= 64)
              rVal = Integer::unsignedValue(rBits.getZExtValue());
            else
              rVal = Congruence::constant(rBits, false).rem();
            return refineCong(
                xOp, Congruence::fromModRem(Integer::powerOfTwo(k), rVal));
          }
          if (!dstPost.isTop()) {
            return refineCong(
                xOp, Congruence::fromModRem(
                         gcd(Integer::powerOfTwo(k), dstPost.mod()),
                         dstPost.rem()));
          }
          return true;
        };
        if (!tryMask(lhs, rhsPre))
          return domain_.bottom();
        tryMask(rhs, CongruenceDomain::queryCongruence(pre, lhs));
        return pre;
      }
      case llvm::Instruction::Or: {
        if (sameOp) {
          refineCong(lhs, dstPost);
          return pre;
        }
        if (dstPost.isExactConstant() && dstPost.rem() == 0) {
          if (!refineCong(lhs, Congruence::constant(0)))
            return domain_.bottom();
          refineCong(rhs, Congruence::constant(0));
        }
        return pre;
      }
      case llvm::Instruction::Shl: {
        if (rhsPre.isExactConstant() && rhsPre.rem() >= 0 &&
            rhsPre.rem() < Integer(w)) {
          const unsigned s = static_cast<unsigned>(rhsPre.rem().int64());
          const Congruence target = targetForWrap(hasNSW);
          refineCong(lhs, target.preimageMultiply(Integer::powerOfTwo(s)));
        }
        return pre;
      }
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr: {
        if (w <= 64 && rhsPre.isExactConstant() && rhsPre.rem() >= 0 &&
            rhsPre.rem() < Integer(w)) {
          const unsigned s = static_cast<unsigned>(rhsPre.rem().int64());
          const SplitWrappedInterval dstSW =
              backward_detail::intervalToSplitWrapped(
                  dstPost.refineInterval(machine_integer::range(w)), w);
          const SplitWrappedInterval lhsSW =
              backward_detail::intervalToSplitWrapped(
                  CongruenceDomain::queryInterval(pre, lhs), w);
          const SplitWrappedInterval refined =
              backward_detail::backwardShiftSplitWrappedConst(
                  opc, dstSW, lhsSW, s, noWrapFlags);
          if (refined.isBottom())
            return domain_.bottom();
          CongruenceDomain::refineInterval(pre, lhs, refined.toSignedInterval());
        }
        return pre;
      }
      default:
        return pre;
      }
    }
    return pre;
  }

  State backwardCastCongruence(unsigned opc, const Congruence &dstPost,
                               const llvm::Value *src, unsigned srcW,
                               unsigned dstW, State pre) const {
    if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
      auto refineCong = [&](const Congruence &cand) -> State {
        const Congruence cur = CongruenceDomain::queryCongruence(pre, src);
        Congruence met = cur.meet(cand);
        if (met.isBottom())
          return domain_.bottom();
        if (srcW <= 64) {
          const Interval iv = met.refineInterval(machine_integer::range(srcW));
          if (iv.isBottom())
            return domain_.bottom();
          if (iv.isPoint())
            met = Congruence::constant(*iv.lo);
        }
        if (!llvm::isa<llvm::Constant>(src))
          pre.set(src, met);
        return pre;
      };
      if (opc == llvm::Instruction::BitCast)
        return srcW == dstW ? refineCong(dstPost) : pre;
      if (opc == llvm::Instruction::Trunc)
        return refineCong(backward_detail::liftCongruenceMod2W(dstPost, dstW));
      if (opc == llvm::Instruction::ZExt) {
        if (srcW <= 64) {
          const Interval valid =
              dstPost.refineInterval(machine_integer::unsignedRange(srcW));
          if (valid.isBottom())
            return domain_.bottom();
        }
        if (dstPost.isExactConstant()) {
          const llvm::APInt bits = dstPost.rem().bits(srcW);
          return refineCong(srcW == 1
                                ? Congruence::constant(bits.isZero() ? 0 : 1)
                                : Congruence::constant(bits, true));
        }
        return refineCong(backward_detail::liftCongruenceMod2W(dstPost, srcW));
      }
      if (opc == llvm::Instruction::SExt) {
        if (srcW == 1) {
          const bool has0 = dstPost.contains(0);
          const bool hasNeg1 = dstPost.contains(-1);
          if (!has0 && !hasNeg1)
            return domain_.bottom();
          if (has0 && !hasNeg1)
            return refineCong(Congruence::constant(0));
          if (!has0 && hasNeg1)
            return refineCong(Congruence::constant(1));
          return pre;
        }
        if (srcW <= 64) {
          const Interval valid =
              dstPost.refineInterval(machine_integer::range(srcW));
          if (valid.isBottom())
            return domain_.bottom();
        }
        return refineCong(dstPost);
      }
    }
    return pre;
  }

  //===--------------------------------------------------------------------===//
  // IntervalDomain & OctagonDomain backward transfers
  //===--------------------------------------------------------------------===//
  State backwardApplyIntervalOrOctagon(unsigned opc, const llvm::Value *dst,
                                       const Interval &dstPost,
                                       const llvm::Value *lhs,
                                       const llvm::Value *rhs, unsigned w,
                                       unsigned noWrapFlags, bool sameOp,
                                       State pre,
                                       const State *postForOctagon) const {
    const Interval rangeW = machine_integer::range(w);
    const Interval dstBounded = dstPost.intersect(rangeW);
    if (dstBounded.isBottom())
      return domain_.bottom();

    const Interval lhsPre = DomainT::queryInterval(pre, lhs).intersect(rangeW);
    const Interval rhsPre = DomainT::queryInterval(pre, rhs).intersect(rangeW);
    if (lhsPre.isBottom() || rhsPre.isBottom())
      return domain_.bottom();

    const bool hasNSW =
        (noWrapFlags & llvm::OverflowingBinaryOperator::NoSignedWrap) != 0;

    auto refineVar = [&](const llvm::Value *v, const Interval &iv) -> bool {
      DomainT::refineInterval(pre, v, iv);
      return !domain_.isBottom(pre);
    };

    switch (opc) {
    case llvm::Instruction::Add: {
      const Interval sum = lhsPre.add(rhsPre);
      const bool noWrap =
          hasNSW ||
          (!sum.isBottom() && sum.lo && sum.hi &&
           IntervalDomain::intervalLeq(sum, rangeW));
      if (noWrap) {
        if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                      std::is_same_v<DomainT, PackedOctagonDomain> ||
                      std::is_same_v<DomainT, ZoneDomain> ||
                      std::is_same_v<DomainT, PackedZoneDomain>) {
          if (postForOctagon && !sameOp) {
            if (rhsPre.isPoint() && !llvm::isa<llvm::Constant>(lhs)) {
              State preimage = *postForOctagon;
              if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                            std::is_same_v<DomainT, PackedZoneDomain>) {
                DomainT::preimageAffine(preimage, dst, lhs, 1, *rhsPre.lo,
                                        domain_.getMaxPackSize());
              } else {
                DomainT::preimageAffine(preimage, dst, lhs, 1, *rhsPre.lo);
              }
              pre = domain_.meet(pre, preimage);
              if (domain_.isBottom(pre))
                return domain_.bottom();
            } else if (lhsPre.isPoint() && !llvm::isa<llvm::Constant>(rhs)) {
              State preimage = *postForOctagon;
              if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                            std::is_same_v<DomainT, PackedZoneDomain>) {
                DomainT::preimageAffine(preimage, dst, rhs, 1, *lhsPre.lo,
                                        domain_.getMaxPackSize());
              } else {
                DomainT::preimageAffine(preimage, dst, rhs, 1, *lhsPre.lo);
              }
              pre = domain_.meet(pre, preimage);
              if (domain_.isBottom(pre))
                return domain_.bottom();
            } else {
              std::vector<LinearConstraint> cs;
              if (dstBounded.hi) {
                LinearExpression e;
                e.terms[lhs] = 1;
                e.terms[rhs] = 1;
                e.constant = -Integer(*dstBounded.hi);
                cs.push_back({e, LinearRelation::LessEqual});
              }
              if (dstBounded.lo) {
                LinearExpression e;
                e.terms[lhs] = -1;
                e.terms[rhs] = -1;
                e.constant = Integer(*dstBounded.lo);
                cs.push_back({e, LinearRelation::LessEqual});
              }
              if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                            std::is_same_v<DomainT, PackedZoneDomain>) {
                DomainT::addConstraints(pre, cs, domain_.getMaxPackSize());
              } else {
                DomainT::addConstraints(pre, cs, domain_.getMaxRelationalVars());
              }
              if (domain_.isBottom(pre))
                return domain_.bottom();
            }
          }
        }
        if (sameOp) {
          const Interval half =
              backward_detail::exactSignedMulDivPreimage(dstBounded,
                                                         Interval::point(2));
          refineVar(lhs, half);
          return pre;
        }
        if (!refineVar(lhs, dstBounded.subtract(rhsPre)))
          return domain_.bottom();
        const Interval lhsUpdated =
            DomainT::queryInterval(pre, lhs).intersect(rangeW);
        refineVar(rhs, dstBounded.subtract(lhsUpdated));
        return pre;
      }
      // Modular fallback via SplitWrappedInterval (sound across wraparound!).
      const SplitWrappedInterval dstSW =
          backward_detail::intervalToSplitWrapped(dstBounded, w);
      const SplitWrappedInterval lhsSW =
          backward_detail::intervalToSplitWrapped(lhsPre, w);
      const SplitWrappedInterval rhsSW =
          backward_detail::intervalToSplitWrapped(rhsPre, w);
      if (sameOp) {
        const SplitWrappedInterval cand =
            backward_detail::backwardMulSplitWrapped(
                dstSW, SplitWrappedInterval::point(2, w), lhsSW, noWrapFlags);
        refineVar(lhs, cand.toSignedInterval());
        return pre;
      }
      if (!refineVar(lhs, dstSW.sub(rhsSW).toSignedInterval()))
        return domain_.bottom();
      const SplitWrappedInterval lhsUpSW =
          backward_detail::intervalToSplitWrapped(
              DomainT::queryInterval(pre, lhs), w);
      refineVar(rhs, dstSW.sub(lhsUpSW).toSignedInterval());
      return pre;
    }
    case llvm::Instruction::Sub: {
      if (sameOp) {
        if (!dstBounded.containsZero())
          return domain_.bottom();
        return pre;
      }
      const Interval diff = lhsPre.subtract(rhsPre);
      const bool noWrap =
          hasNSW ||
          (!diff.isBottom() && diff.lo && diff.hi &&
           IntervalDomain::intervalLeq(diff, rangeW));
      if (noWrap) {
        if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                      std::is_same_v<DomainT, PackedOctagonDomain> ||
                      std::is_same_v<DomainT, ZoneDomain> ||
                      std::is_same_v<DomainT, PackedZoneDomain>) {
          if (postForOctagon) {
            if (rhsPre.isPoint() && *rhsPre.lo != std::numeric_limits<int64_t>::min() &&
                !llvm::isa<llvm::Constant>(lhs)) {
              State preimage = *postForOctagon;
              if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                            std::is_same_v<DomainT, PackedZoneDomain>) {
                DomainT::preimageAffine(preimage, dst, lhs, 1, -*rhsPre.lo,
                                        domain_.getMaxPackSize());
              } else {
                DomainT::preimageAffine(preimage, dst, lhs, 1, -*rhsPre.lo);
              }
              pre = domain_.meet(pre, preimage);
              if (domain_.isBottom(pre))
                return domain_.bottom();
            } else if (lhsPre.isPoint() && !llvm::isa<llvm::Constant>(rhs)) {
              State preimage = *postForOctagon;
              if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                            std::is_same_v<DomainT, PackedZoneDomain>) {
                DomainT::preimageAffine(preimage, dst, rhs, -1, *lhsPre.lo,
                                        domain_.getMaxPackSize());
              } else {
                DomainT::preimageAffine(preimage, dst, rhs, -1, *lhsPre.lo);
              }
              pre = domain_.meet(pre, preimage);
              if (domain_.isBottom(pre))
                return domain_.bottom();
            } else {
              std::vector<LinearConstraint> cs;
              if (dstBounded.hi) {
                LinearExpression e;
                e.terms[lhs] = 1;
                e.terms[rhs] = -1;
                e.constant = -Integer(*dstBounded.hi);
                cs.push_back({e, LinearRelation::LessEqual});
              }
              if (dstBounded.lo) {
                LinearExpression e;
                e.terms[lhs] = -1;
                e.terms[rhs] = 1;
                e.constant = Integer(*dstBounded.lo);
                cs.push_back({e, LinearRelation::LessEqual});
              }
              if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                            std::is_same_v<DomainT, PackedZoneDomain>) {
                DomainT::addConstraints(pre, cs, domain_.getMaxPackSize());
              } else {
                DomainT::addConstraints(pre, cs, domain_.getMaxRelationalVars());
              }
              if (domain_.isBottom(pre))
                return domain_.bottom();
            }
          }
        }
        if (!refineVar(lhs, dstBounded.add(rhsPre)))
          return domain_.bottom();
        const Interval lhsUpdated =
            DomainT::queryInterval(pre, lhs).intersect(rangeW);
        refineVar(rhs, lhsUpdated.subtract(dstBounded));
        return pre;
      }
      const SplitWrappedInterval dstSW =
          backward_detail::intervalToSplitWrapped(dstBounded, w);
      const SplitWrappedInterval rhsSW =
          backward_detail::intervalToSplitWrapped(rhsPre, w);
      if (!refineVar(lhs, dstSW.add(rhsSW).toSignedInterval()))
        return domain_.bottom();
      const SplitWrappedInterval lhsUpSW =
          backward_detail::intervalToSplitWrapped(
              DomainT::queryInterval(pre, lhs), w);
      refineVar(rhs, lhsUpSW.sub(dstSW).toSignedInterval());
      return pre;
    }
    case llvm::Instruction::Mul: {
      const SplitWrappedInterval dstSW =
          backward_detail::intervalToSplitWrapped(dstBounded, w);
      const SplitWrappedInterval lhsSW =
          backward_detail::intervalToSplitWrapped(lhsPre, w);
      const SplitWrappedInterval rhsSW =
          backward_detail::intervalToSplitWrapped(rhsPre, w);
      const SplitWrappedInterval newL =
          backward_detail::backwardMulSplitWrapped(dstSW, rhsSW, lhsSW,
                                                   noWrapFlags);
      if (!refineVar(lhs, newL.toSignedInterval()))
        return domain_.bottom();
      if (!sameOp) {
        const SplitWrappedInterval lhsUpSW =
            backward_detail::intervalToSplitWrapped(
                DomainT::queryInterval(pre, lhs), w);
        const SplitWrappedInterval newR =
            backward_detail::backwardMulSplitWrapped(dstSW, lhsUpSW, rhsSW,
                                                     noWrapFlags);
        refineVar(rhs, newR.toSignedInterval());
      }
      return pre;
    }
    case llvm::Instruction::SDiv: {
      const Interval lhsIv =
          backward_detail::exactSDivLhsPreimage(dstBounded, rhsPre, w);
      refineVar(lhs, lhsIv);
      return pre;
    }
    case llvm::Instruction::UDiv: {
      const SplitWrappedInterval lhsSW =
          backward_detail::exactUDivLhsPreimageSW(
              backward_detail::intervalToSplitWrapped(dstBounded, w),
              backward_detail::intervalToSplitWrapped(rhsPre, w), w);
      if (lhsSW.isBottom())
        return domain_.bottom();
      refineVar(lhs, lhsSW.toSignedInterval());
      return pre;
    }
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor: {
      SplitWrappedInterval dstSW =
          backward_detail::intervalToSplitWrapped(dstBounded, w);
      SplitWrappedInterval lhsSW =
          backward_detail::intervalToSplitWrapped(lhsPre, w);
      SplitWrappedInterval rhsSW =
          backward_detail::intervalToSplitWrapped(rhsPre, w);
      KnownBitsValue dstKB = dstSW.toKnownBits();
      KnownBitsValue lhsKB = lhsSW.toKnownBits();
      KnownBitsValue rhsKB = rhsSW.toKnownBits();
      if (!backward_detail::backwardBitwiseKnownBits(opc, dstKB, lhsKB, rhsKB,
                                                     sameOp))
        return domain_.bottom();
      SplitWrappedInterval::reduceWithKnownBits(lhsSW, lhsKB);
      SplitWrappedInterval::reduceWithKnownBits(rhsSW, rhsKB);
      if (lhsSW.isBottom() || rhsSW.isBottom())
        return domain_.bottom();
      if (opc == llvm::Instruction::Xor && !sameOp) {
        lhsSW = lhsSW.meet(dstSW.bitXor(rhsSW));
        if (lhsSW.isBottom())
          return domain_.bottom();
        rhsSW = rhsSW.meet(dstSW.bitXor(lhsSW));
        if (rhsSW.isBottom())
          return domain_.bottom();
      }
      if (!refineVar(lhs, lhsSW.toSignedInterval()))
        return domain_.bottom();
      if (!sameOp)
        refineVar(rhs, rhsSW.toSignedInterval());
      return pre;
    }
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr: {
      const SplitWrappedInterval dstSW =
          backward_detail::intervalToSplitWrapped(dstBounded, w);
      const SplitWrappedInterval lhsSW =
          backward_detail::intervalToSplitWrapped(lhsPre, w);
      const SplitWrappedInterval rhsSW =
          backward_detail::intervalToSplitWrapped(rhsPre, w);
      if (rhsSW.isSingleton() && rhsSW.singletonBits() < w) {
        const SplitWrappedInterval cand =
            backward_detail::backwardShiftSplitWrappedConst(
                opc, dstSW, lhsSW, static_cast<unsigned>(rhsSW.singletonBits()),
                noWrapFlags);
        if (cand.isBottom())
          return domain_.bottom();
        refineVar(lhs, cand.toSignedInterval());
      } else if (rhsSW.unsignedMaxBits() < w) {
        SplitWrappedInterval joinedL = SplitWrappedInterval::bottom(w);
        SplitWrappedInterval joinedR = SplitWrappedInterval::bottom(w);
        for (unsigned s = 0; s < w; ++s) {
          if (!rhsSW.contains(s))
            continue;
          const SplitWrappedInterval cand =
              backward_detail::backwardShiftSplitWrappedConst(
                  opc, dstSW, lhsSW, s, noWrapFlags);
          if (!cand.isBottom()) {
            joinedL = joinedL.join(cand);
            joinedR = joinedR.join(SplitWrappedInterval::point(s, w));
          }
        }
        if (joinedL.isBottom())
          return domain_.bottom();
        if (!refineVar(lhs, joinedL.toSignedInterval()))
          return domain_.bottom();
        if (!sameOp)
          refineVar(rhs, joinedR.toSignedInterval());
      }
      return pre;
    }
    default:
      return pre;
    }
  }

  State backwardCastIntervalOrOctagon(unsigned opc, const llvm::Value *dst,
                                      const Interval &dstPost,
                                      const llvm::Value *src, unsigned srcW,
                                      unsigned dstW, State pre,
                                      const State *postForOctagon) const {
    const Interval dstBounded = dstPost.intersect(machine_integer::range(dstW));
    if (dstBounded.isBottom())
      return domain_.bottom();
    const Interval srcPre =
        DomainT::queryInterval(pre, src).intersect(machine_integer::range(srcW));
    if (srcPre.isBottom())
      return domain_.bottom();

    if (opc == llvm::Instruction::BitCast) {
      if (srcW != dstW)
        return pre;
      if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                    std::is_same_v<DomainT, PackedOctagonDomain> ||
                    std::is_same_v<DomainT, ZoneDomain> ||
                    std::is_same_v<DomainT, PackedZoneDomain>) {
        if (postForOctagon && !llvm::isa<llvm::Constant>(src)) {
          State preimage = *postForOctagon;
          if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                        std::is_same_v<DomainT, PackedZoneDomain>) {
            DomainT::preimageAffine(preimage, dst, src, 1, 0,
                                    domain_.getMaxPackSize());
          } else {
            DomainT::preimageAffine(preimage, dst, src, 1, 0);
          }
          pre = domain_.meet(pre, preimage);
          if (domain_.isBottom(pre))
            return domain_.bottom();
        }
      }
      DomainT::refineInterval(pre, src, dstBounded);
      return pre;
    }
    if (opc == llvm::Instruction::ZExt) {
      const SplitWrappedInterval dstSW =
          backward_detail::intervalToSplitWrapped(dstBounded, dstW);
      const SplitWrappedInterval validDst = dstSW.meet(
          SplitWrappedInterval::fromUnsignedRange(
              0, SplitWrappedInterval::maskForWidth(srcW), dstW));
      if (validDst.isBottom())
        return domain_.bottom();
      if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                    std::is_same_v<DomainT, PackedOctagonDomain> ||
                    std::is_same_v<DomainT, ZoneDomain> ||
                    std::is_same_v<DomainT, PackedZoneDomain>) {
        if (postForOctagon && srcW > 1 && validDst.hasH0() && !validDst.hasH1() &&
            validDst.hi0() <= SplitWrappedInterval::maxH0(srcW) &&
            !llvm::isa<llvm::Constant>(src)) {
          State preimage = *postForOctagon;
          if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                        std::is_same_v<DomainT, PackedZoneDomain>) {
            DomainT::preimageAffine(preimage, dst, src, 1, 0,
                                    domain_.getMaxPackSize());
          } else {
            DomainT::preimageAffine(preimage, dst, src, 1, 0);
          }
          pre = domain_.meet(pre, preimage);
          if (domain_.isBottom(pre))
            return domain_.bottom();
        }
      }
      DomainT::refineInterval(pre, src, validDst.truncTo(srcW).toSignedInterval());
      return pre;
    }
    if (opc == llvm::Instruction::SExt) {
      if (srcW == 1) {
        const bool has0 = dstBounded.containsZero();
        const bool hasNeg1 = !dstBounded.intersect(Interval::point(-1)).isBottom();
        if (!has0 && !hasNeg1)
          return domain_.bottom();
        if (has0 && !hasNeg1)
          DomainT::refineInterval(pre, src, Interval::point(0));
        else if (!has0 && hasNeg1)
          DomainT::refineInterval(pre, src, Interval::point(1));
        return pre;
      }
      const Interval validDst =
          dstBounded.intersect(machine_integer::range(srcW));
      if (validDst.isBottom())
        return domain_.bottom();
      if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                    std::is_same_v<DomainT, PackedOctagonDomain> ||
                    std::is_same_v<DomainT, ZoneDomain> ||
                    std::is_same_v<DomainT, PackedZoneDomain>) {
        if (postForOctagon && !llvm::isa<llvm::Constant>(src)) {
          State preimage = *postForOctagon;
          if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                        std::is_same_v<DomainT, PackedZoneDomain>) {
            DomainT::preimageAffine(preimage, dst, src, 1, 0,
                                    domain_.getMaxPackSize());
          } else {
            DomainT::preimageAffine(preimage, dst, src, 1, 0);
          }
          pre = domain_.meet(pre, preimage);
          if (domain_.isBottom(pre))
            return domain_.bottom();
        }
      }
      DomainT::refineInterval(pre, src, validDst);
      return pre;
    }
    if (opc == llvm::Instruction::Trunc) {
      const SplitWrappedInterval dstSW =
          backward_detail::intervalToSplitWrapped(dstBounded, dstW);
      SplitWrappedInterval srcSW =
          backward_detail::intervalToSplitWrapped(srcPre, srcW);
      if (srcSW.truncTo(dstW).meet(dstSW).isBottom())
        return domain_.bottom();
      const KnownBitsValue dstKB = dstSW.toKnownBits();
      llvm::KnownBits ext(srcW);
      ext.Zero = dstKB.knownZero().zext(srcW);
      ext.One = dstKB.knownOne().zext(srcW);
      KnownBitsValue srcKB = srcSW.toKnownBits().meet(
          KnownBitsValue::fromKnownBits(std::move(ext)));
      if (srcKB.isBottom())
        return domain_.bottom();
      SplitWrappedInterval::reduceWithKnownBits(srcSW, srcKB);
      if (srcSW.isBottom())
        return domain_.bottom();
      const SplitWrappedInterval uFit = SplitWrappedInterval::fromUnsignedRange(
          0, SplitWrappedInterval::maskForWidth(dstW), srcW);
      if (srcSW.leq(uFit))
        srcSW = srcSW.meet(dstSW.zextTo(srcW));
      if (dstW > 1) {
        const SplitWrappedInterval sFit = SplitWrappedInterval::fromSignedRange(
            SplitWrappedInterval::minSigned(dstW),
            SplitWrappedInterval::maxSigned(dstW), srcW);
        if (srcSW.leq(sFit))
          srcSW = srcSW.meet(dstSW.sextTo(srcW));
      }
      if (srcSW.isBottom())
        return domain_.bottom();
      DomainT::refineInterval(pre, src, srcSW.toSignedInterval());
      return pre;
    }
    return pre;
  }
};

} // namespace plasma
} // namespace lotus
