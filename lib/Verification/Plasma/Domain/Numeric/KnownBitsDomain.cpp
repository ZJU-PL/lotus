//===-- Verification/Plasma/Domain/Numeric/KnownBitsDomain.cpp --------------===//
//
// Bit-level KnownBits / tristate-number (tnum) abstract domain for Plasma.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

// #include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <algorithm>
#include <limits>
#include <utility>

using namespace lotus::plasma;

//===----------------------------------------------------------------------===//
// KnownBitsValue implementation
//===----------------------------------------------------------------------===//

KnownBitsValue
KnownBitsValue::fromConstantRange(const llvm::ConstantRange &cr) {
  const unsigned w = normalizeWidth(cr.getBitWidth());
  if (cr.isEmptySet())
    return bottom(w);
  if (cr.isFullSet())
    return top(w);
  if (const llvm::APInt *single = cr.getSingleElement())
    return constant(*single);
  // A wrapped ConstantRange contains both 0 and allOnes (Lower > Upper &&
  // Upper != 0), so every bit can be either 0 or 1.
  if (cr.isWrappedSet())
    return top(w);
  if (w <= 64) {
    const uint64_t lo = cr.getLower().getZExtValue();
    const uint64_t hi = (cr.getUpper() - 1).getZExtValue();
    const uint64_t diff = lo ^ hi;
    const unsigned varyingLowBits = 64u - llvm::countLeadingZeros(diff);
    if (varyingLowBits >= w)
      return top(w);
    const uint64_t widthMask =
        (w == 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1);
    const uint64_t commonMask = (~uint64_t{0} << varyingLowBits) & widthMask;
    return fromWordsKnownValid(w, (~lo) & commonMask, lo & commonMask);
  }
  const llvm::APInt lo = cr.getLower();
  const llvm::APInt hi = cr.getUpper() - 1;
  const llvm::APInt diff = lo ^ hi;
  const unsigned varyingLowBits = diff.getActiveBits();
  if (varyingLowBits >= w)
    return top(w);
  const llvm::APInt commonMask =
      llvm::APInt::getHighBitsSet(w, w - varyingLowBits);
  llvm::KnownBits kb(w);
  kb.One = lo & commonMask;
  kb.Zero = (~lo) & commonMask;
  return fromKnownBits(std::move(kb));
}

bool KnownBitsValue::leq(const KnownBitsValue &other) const {
  if (isBottom() || other.isTop())
    return true;
  if (other.isBottom() || isTop())
    return false;
  const unsigned w = bitWidth();
  if (w != other.bitWidth())
    return false;
  if (w <= 64) {
    const uint64_t oz = other.zeroWord64();
    const uint64_t oo = other.oneWord64();
    return (oz & zeroWord64()) == oz && (oo & oneWord64()) == oo;
  }
  return (other.bits_.Zero & bits_.Zero) == other.bits_.Zero &&
         (other.bits_.One & bits_.One) == other.bits_.One;
}

KnownBitsValue KnownBitsValue::join(const KnownBitsValue &other) const {
  if (isBottom())
    return other;
  if (other.isBottom())
    return *this;
  const unsigned w = std::max(bitWidth(), other.bitWidth());
  if (isTop() || other.isTop() || bitWidth() != other.bitWidth())
    return top(w);
  if (w <= 64) {
    const uint64_t z = zeroWord64() & other.zeroWord64();
    const uint64_t o = oneWord64() & other.oneWord64();
    return fromWordsKnownValid(w, z, o);
  }
  return fromKnownBits(llvm::KnownBits::commonBits(bits_, other.bits_));
}

KnownBitsValue KnownBitsValue::meet(const KnownBitsValue &other) const {
  if (isBottom() || other.isBottom())
    return bottom(std::max(bitWidth(), other.bitWidth()));
  if (isTop())
    return other;
  if (other.isTop())
    return *this;
  const unsigned w = bitWidth();
  if (w != other.bitWidth())
    return *this;
  if (w <= 64) {
    const uint64_t z = zeroWord64() | other.zeroWord64();
    const uint64_t o = oneWord64() | other.oneWord64();
    if ((z & o) != 0)
      return bottom(w);
    return fromWordsKnownValid(w, z, o);
  }
  llvm::KnownBits res(w);
  res.Zero = bits_.Zero | other.bits_.Zero;
  res.One = bits_.One | other.bits_.One;
  if (res.hasConflict())
    return bottom(w);
  return fromKnownBits(std::move(res));
}

namespace {

constexpr uint64_t kbMask(unsigned w) noexcept {
  return (w >= 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1);
}

int64_t kbSignExtend64(uint64_t v, unsigned w) noexcept {
  v &= kbMask(w);
  if (w == 0 || w >= 64)
    return static_cast<int64_t>(v);
  const uint64_t signBit = uint64_t{1} << (w - 1);
  if (v & signBit)
    v |= ~kbMask(w);
  return static_cast<int64_t>(v);
}

KnownBitsValue commonPrefixKnownBits64(uint64_t lo, uint64_t hi,
                                       unsigned w) noexcept {
  if (lo == hi)
    return KnownBitsValue::fromWordsKnownValid(w, (~lo) & kbMask(w), lo & kbMask(w));
  const uint64_t diff = (lo ^ hi) & kbMask(w);
  const unsigned varyingLowBits = 64u - llvm::countLeadingZeros(diff);
  if (varyingLowBits >= w)
    return KnownBitsValue::top(w);
  const uint64_t commonMask = (~uint64_t{0} << varyingLowBits) & kbMask(w);
  return KnownBitsValue::fromWordsKnownValid(w, (~lo) & commonMask,
                                             lo & commonMask);
}

KnownBitsValue computeAddSubWords64(bool isAdd, bool nsw, bool nuw, unsigned w,
                                    uint64_t lz, uint64_t lo, uint64_t rz,
                                    uint64_t ro) {
  const uint64_t m = kbMask(w);
  const uint64_t rhsZ = isAdd ? rz : ro;
  const uint64_t rhsO = isAdd ? ro : rz;
  const uint64_t lMax = (~lz) & m;
  const uint64_t rMax = (~rhsZ) & m;
  const uint64_t c = isAdd ? uint64_t{0} : uint64_t{1};
  const uint64_t sumZero = (lMax + rMax + c) & m;
  const uint64_t sumOne = (lo + rhsO + c) & m;
  const uint64_t carryKnownZero = ~(sumZero ^ lz ^ rhsZ);
  const uint64_t carryKnownOne = sumOne ^ lo ^ rhsO;
  const uint64_t known =
      (lz | lo) & (rhsZ | rhsO) & (carryKnownZero | carryKnownOne) & m;
  uint64_t outZ = (~sumZero) & known;
  uint64_t outO = sumOne & known;

  const uint64_t signBit = uint64_t{1} << (w - 1);
  if (nsw && ((outZ | outO) & signBit) == 0) {
    if ((lz & signBit) != 0 && (rhsZ & signBit) != 0)
      outZ |= signBit;
    else if ((lo & signBit) != 0 && (rhsO & signBit) != 0)
      outO |= signBit;
  }

  KnownBitsValue res = KnownBitsValue::fromWordsKnownValid(w, outZ, outO);
  if (res.isConstant())
    return res;

  if (nuw && !nsw) {
    const __uint128_t uMin1 = lo;
    const __uint128_t uMax1 = lMax;
    const __uint128_t uMin2 = ro;
    const __uint128_t uMax2 = (~rz) & m;
    if (isAdd) {
      const __uint128_t sumLo = uMin1 + uMin2;
      if (sumLo > m)
        return KnownBitsValue::bottom(w);
      const __uint128_t sumHi = std::min<__uint128_t>(uMax1 + uMax2, m);
      res = res.meet(commonPrefixKnownBits64(static_cast<uint64_t>(sumLo),
                                             static_cast<uint64_t>(sumHi), w));
    } else {
      if (uMax1 < uMin2)
        return KnownBitsValue::bottom(w);
      const uint64_t diffLo =
          (uMin1 > uMax2) ? static_cast<uint64_t>(uMin1 - uMax2) : 0;
      const uint64_t diffHi = static_cast<uint64_t>(uMax1 - uMin2);
      res = res.meet(commonPrefixKnownBits64(diffLo, diffHi, w));
    }
  } else if (nsw && !nuw && w > 1) {
    const __int128 minS = kbSignExtend64(signBit, w);
    const __int128 maxS = static_cast<__int128>(signBit - 1);
    const __int128 sMin1 = kbSignExtend64((lo & ~signBit) | (lMax & signBit), w);
    const __int128 sMax1 = kbSignExtend64((lMax & ~signBit) | (lo & signBit), w);
    const __int128 rMin = kbSignExtend64((ro & ~signBit) | (((~rz) & m) & signBit), w);
    const __int128 rMax = kbSignExtend64((((~rz) & m) & ~signBit) | (ro & signBit), w);
    const __int128 rawLo = isAdd ? (sMin1 + rMin) : (sMin1 - rMax);
    const __int128 rawHi = isAdd ? (sMax1 + rMax) : (sMax1 - rMin);
    const __int128 cLo = std::max(rawLo, minS);
    const __int128 cHi = std::min(rawHi, maxS);
    if (cLo > cHi)
      return KnownBitsValue::bottom(w);
    // Common bits only exist if endpoints share the same sign.
    if ((cLo < 0) == (cHi < 0)) {
      res = res.meet(commonPrefixKnownBits64(
          static_cast<uint64_t>(static_cast<int64_t>(cLo)) & m,
          static_cast<uint64_t>(static_cast<int64_t>(cHi)) & m, w));
    }
  }
  return res;
}

} // namespace

KnownBitsValue KnownBitsValue::add(const KnownBitsValue &rhs, bool nsw,
                                   bool nuw) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (isTop() && rhs.isTop())
    return top(w);
  if (w <= 64 && !(nsw && nuw))
    return computeAddSubWords64(true, nsw, nuw, w, zeroWord64(), oneWord64(),
                                rhs.zeroWord64(), rhs.oneWord64());
  llvm::KnownBits kb =
      llvm::KnownBits::computeForAddSub(/*Add=*/true, nsw, bits_, rhs.bits_);
  KnownBitsValue res = fromKnownBits(std::move(kb));
  if (res.isBottom() || res.isConstant())
    return res;
  if (nuw || nsw) {
    unsigned flags = 0;
    if (nsw)
      flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
    if (nuw)
      flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
    const llvm::ConstantRange cr = toConstantRange(nsw && !nuw)
                                       .overflowingBinaryOp(
                                           llvm::Instruction::Add,
                                           rhs.toConstantRange(nsw && !nuw),
                                           flags);
    if (cr.isEmptySet())
      return bottom(w);
    if (!cr.isFullSet())
      res = res.meet(fromConstantRange(cr));
  }
  return res;
}

KnownBitsValue KnownBitsValue::sub(const KnownBitsValue &rhs, bool nsw,
                                   bool nuw) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (isTop() && rhs.isTop())
    return top(w);
  if (w <= 64 && !(nsw && nuw))
    return computeAddSubWords64(false, nsw, nuw, w, zeroWord64(), oneWord64(),
                                rhs.zeroWord64(), rhs.oneWord64());
  llvm::KnownBits kb =
      llvm::KnownBits::computeForAddSub(/*Add=*/false, nsw, bits_, rhs.bits_);
  KnownBitsValue res = fromKnownBits(std::move(kb));
  if (res.isBottom() || res.isConstant())
    return res;
  if (nuw || nsw) {
    unsigned flags = 0;
    if (nsw)
      flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
    if (nuw)
      flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
    const llvm::ConstantRange cr = toConstantRange(nsw && !nuw)
                                       .overflowingBinaryOp(
                                           llvm::Instruction::Sub,
                                           rhs.toConstantRange(nsw && !nuw),
                                           flags);
    if (cr.isEmptySet())
      return bottom(w);
    if (!cr.isFullSet())
      res = res.meet(fromConstantRange(cr));
  }
  return res;
}

KnownBitsValue KnownBitsValue::mul(const KnownBitsValue &rhs,
                                   bool selfMul) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  return fromKnownBits(llvm::KnownBits::mul(bits_, rhs.bits_, selfMul));
}

KnownBitsValue KnownBitsValue::udiv(const KnownBitsValue &rhs) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (rhs.isZero())
    return bottom(w);
  return fromKnownBits(llvm::KnownBits::udiv(bits_, rhs.bits_));
}

KnownBitsValue KnownBitsValue::sdiv(const KnownBitsValue &rhs) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (rhs.isZero())
    return bottom(w);
  if (isConstant() && rhs.isConstant()) {
    if (constantValue().isMinSignedValue() && rhs.constantValue().isAllOnes())
      return bottom(w);
    return constant(constantValue().sdiv(rhs.constantValue()));
  }
  const llvm::ConstantRange cr = toConstantRange(true).binaryOp(
      llvm::Instruction::SDiv, rhs.toConstantRange(true));
  if (cr.isEmptySet())
    return bottom(w);
  KnownBitsValue res = fromConstantRange(cr);
  if (isNonNegative() && rhs.isNonNegative()) {
    res = res.meet(fromKnownBits(llvm::KnownBits::udiv(bits_, rhs.bits_)));
  }
  return res;
}

KnownBitsValue KnownBitsValue::urem(const KnownBitsValue &rhs) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (rhs.isZero())
    return bottom(w);
  return fromKnownBits(llvm::KnownBits::urem(bits_, rhs.bits_));
}

KnownBitsValue KnownBitsValue::srem(const KnownBitsValue &rhs) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (rhs.isZero())
    return bottom(w);
  if (isConstant() && rhs.isConstant() && constantValue().isMinSignedValue() &&
      rhs.constantValue().isAllOnes())
    return bottom(w);
  return fromKnownBits(llvm::KnownBits::srem(bits_, rhs.bits_));
}

KnownBitsValue KnownBitsValue::and_(const KnownBitsValue &rhs) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (w <= 64) {
    return fromWordsKnownValid(w, zeroWord64() | rhs.zeroWord64(),
                               oneWord64() & rhs.oneWord64());
  }
  return fromKnownBits(bits_ & rhs.bits_);
}

KnownBitsValue KnownBitsValue::or_(const KnownBitsValue &rhs) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (w <= 64) {
    return fromWordsKnownValid(w, zeroWord64() & rhs.zeroWord64(),
                               oneWord64() | rhs.oneWord64());
  }
  return fromKnownBits(bits_ | rhs.bits_);
}

KnownBitsValue KnownBitsValue::xor_(const KnownBitsValue &rhs) const {
  const unsigned w = std::max(bitWidth(), rhs.bitWidth());
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (bitWidth() != rhs.bitWidth())
    return top(w);
  if (w <= 64) {
    const uint64_t z1 = zeroWord64(), o1 = oneWord64();
    const uint64_t z2 = rhs.zeroWord64(), o2 = rhs.oneWord64();
    return fromWordsKnownValid(w, (z1 & z2) | (o1 & o2), (z1 & o2) | (o1 & z2));
  }
  return fromKnownBits(bits_ ^ rhs.bits_);
}

KnownBitsValue KnownBitsValue::bitNot() const {
  if (isBottom() || isTop())
    return *this;
  if (bitWidth() <= 64)
    return fromWordsKnownValid(bitWidth(), oneWord64(), zeroWord64());
  llvm::KnownBits res(bitWidth());
  res.Zero = bits_.One;
  res.One = bits_.Zero;
  return fromKnownBits(std::move(res));
}

KnownBitsValue KnownBitsValue::negate() const {
  if (isBottom() || isTop())
    return *this;
  return constant(llvm::APInt(bitWidth(), 0)).sub(*this);
}

KnownBitsValue KnownBitsValue::shl(const KnownBitsValue &rhs) const {
  const unsigned w = bitWidth();
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (w <= 64 && rhs.bitWidth() <= 64) {
    const uint64_t m = kbMask(w);
    const uint64_t rm = kbMask(rhs.bitWidth());
    const uint64_t rMin = rhs.oneWord64();
    if (rMin >= w)
      return bottom(w);
    const uint64_t rMax = (~rhs.zeroWord64()) & rm;
    if (rMin == rMax) {
      const unsigned k = static_cast<unsigned>(rMin);
      const uint64_t fill = (k == 0) ? 0 : ((uint64_t{1} << k) - 1);
      const uint64_t oz = ((zeroWord64() << k) | fill) & m;
      const uint64_t oo = (oneWord64() << k) & m;
      return fromWordsKnownValid(w, oz, oo);
    }
  }
  if (rhs.bits_.getMinValue().uge(w))
    return bottom(w);
  return fromKnownBits(llvm::KnownBits::shl(bits_, rhs.bits_));
}

KnownBitsValue KnownBitsValue::lshr(const KnownBitsValue &rhs) const {
  const unsigned w = bitWidth();
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (w <= 64 && rhs.bitWidth() <= 64) {
    const uint64_t m = kbMask(w);
    const uint64_t rm = kbMask(rhs.bitWidth());
    const uint64_t rMin = rhs.oneWord64();
    if (rMin >= w)
      return bottom(w);
    const uint64_t rMax = (~rhs.zeroWord64()) & rm;
    if (rMin == rMax) {
      const unsigned k = static_cast<unsigned>(rMin);
      const uint64_t fill = (k == 0) ? 0 : (m ^ (m >> k));
      const uint64_t oz = ((zeroWord64() >> k) | fill) & m;
      const uint64_t oo = (oneWord64() >> k) & m;
      return fromWordsKnownValid(w, oz, oo);
    }
  }
  if (rhs.bits_.getMinValue().uge(w))
    return bottom(w);
  return fromKnownBits(llvm::KnownBits::lshr(bits_, rhs.bits_));
}

KnownBitsValue KnownBitsValue::ashr(const KnownBitsValue &rhs) const {
  const unsigned w = bitWidth();
  if (isBottom() || rhs.isBottom())
    return bottom(w);
  if (w <= 64 && rhs.bitWidth() <= 64) {
    const uint64_t m = kbMask(w);
    const uint64_t rm = kbMask(rhs.bitWidth());
    const uint64_t rMin = rhs.oneWord64();
    if (rMin >= w)
      return bottom(w);
    const uint64_t rMax = (~rhs.zeroWord64()) & rm;
    if (rMin == rMax) {
      const unsigned k = static_cast<unsigned>(rMin);
      const uint64_t signBit = uint64_t{1} << (w - 1);
      const uint64_t highFill = (k == 0) ? 0 : (m ^ (m >> k));
      uint64_t oz = (zeroWord64() >> k) & m;
      uint64_t oo = (oneWord64() >> k) & m;
      if (zeroWord64() & signBit)
        oz |= highFill;
      if (oneWord64() & signBit)
        oo |= highFill;
      return fromWordsKnownValid(w, oz, oo);
    }
  }
  if (rhs.bits_.getMinValue().uge(w))
    return bottom(w);
  return fromKnownBits(llvm::KnownBits::ashr(bits_, rhs.bits_));
}

KnownBitsValue KnownBitsValue::trunc(unsigned dstWidth) const {
  dstWidth = normalizeWidth(dstWidth);
  if (isBottom())
    return bottom(dstWidth);
  const unsigned srcWidth = bitWidth();
  if (dstWidth == srcWidth)
    return *this;
  if (dstWidth <= 64 && srcWidth <= 64) {
    const uint64_t m = kbMask(dstWidth);
    return fromWordsKnownValid(dstWidth, zeroWord64() & m, oneWord64() & m);
  }
  if (dstWidth > srcWidth)
    return fromKnownBits(bits_.anyext(dstWidth));
  return fromKnownBits(bits_.trunc(dstWidth));
}

KnownBitsValue KnownBitsValue::zext(unsigned dstWidth) const {
  dstWidth = normalizeWidth(dstWidth);
  if (isBottom())
    return bottom(dstWidth);
  const unsigned srcWidth = bitWidth();
  if (dstWidth == srcWidth)
    return *this;
  if (dstWidth <= 64 && srcWidth <= 64) {
    if (dstWidth < srcWidth) {
      const uint64_t m = kbMask(dstWidth);
      return fromWordsKnownValid(dstWidth, zeroWord64() & m, oneWord64() & m);
    }
    const uint64_t dm = kbMask(dstWidth);
    const uint64_t sm = kbMask(srcWidth);
    return fromWordsKnownValid(dstWidth, zeroWord64() | (dm ^ sm), oneWord64());
  }
  if (dstWidth < srcWidth)
    return fromKnownBits(bits_.trunc(dstWidth));
  return fromKnownBits(bits_.zext(dstWidth));
}

KnownBitsValue KnownBitsValue::sext(unsigned dstWidth) const {
  dstWidth = normalizeWidth(dstWidth);
  if (isBottom())
    return bottom(dstWidth);
  const unsigned srcWidth = bitWidth();
  if (dstWidth == srcWidth)
    return *this;
  if (dstWidth <= 64 && srcWidth <= 64) {
    if (dstWidth < srcWidth) {
      const uint64_t m = kbMask(dstWidth);
      return fromWordsKnownValid(dstWidth, zeroWord64() & m, oneWord64() & m);
    }
    const uint64_t dm = kbMask(dstWidth);
    const uint64_t sm = kbMask(srcWidth);
    const uint64_t signBit = uint64_t{1} << (srcWidth - 1);
    uint64_t oz = zeroWord64();
    uint64_t oo = oneWord64();
    if (oz & signBit)
      oz |= (dm ^ sm);
    if (oo & signBit)
      oo |= (dm ^ sm);
    return fromWordsKnownValid(dstWidth, oz, oo);
  }
  if (dstWidth < srcWidth)
    return fromKnownBits(bits_.trunc(dstWidth));
  return fromKnownBits(bits_.sext(dstWidth));
}

namespace {
std::optional<bool> fromLLVMOptional(llvm::Optional<bool> v) {
  if (!v.hasValue())
    return std::nullopt;
  return v.getValue();
}
} // namespace

std::optional<bool> KnownBitsValue::eq(const KnownBitsValue &rhs) const {
  if (isBottom() || rhs.isBottom() || bitWidth() != rhs.bitWidth())
    return std::nullopt;
  const unsigned w = bitWidth();
  if (w <= 64) {
    const uint64_t z1 = zeroWord64(), o1 = oneWord64();
    const uint64_t z2 = rhs.zeroWord64(), o2 = rhs.oneWord64();
    if ((z1 & o2) != 0 || (o1 & z2) != 0)
      return false;
    if ((z1 | o1) == kbMask(w) && z1 == z2 && o1 == o2)
      return true;
    return std::nullopt;
  }
  return fromLLVMOptional(llvm::KnownBits::eq(bits_, rhs.bits_));
}

std::optional<bool> KnownBitsValue::ne(const KnownBitsValue &rhs) const {
  if (isBottom() || rhs.isBottom() || bitWidth() != rhs.bitWidth())
    return std::nullopt;
  if (bitWidth() <= 64) {
    if (auto e = eq(rhs))
      return !*e;
    return std::nullopt;
  }
  return fromLLVMOptional(llvm::KnownBits::ne(bits_, rhs.bits_));
}

std::optional<bool> KnownBitsValue::ult(const KnownBitsValue &rhs) const {
  if (isBottom() || rhs.isBottom() || bitWidth() != rhs.bitWidth())
    return std::nullopt;
  const unsigned w = bitWidth();
  if (w <= 64) {
    const uint64_t m = kbMask(w);
    const uint64_t lMin = oneWord64();
    const uint64_t lMax = (~zeroWord64()) & m;
    const uint64_t rMin = rhs.oneWord64();
    const uint64_t rMax = (~rhs.zeroWord64()) & m;
    if (lMax < rMin)
      return true;
    if (lMin >= rMax)
      return false;
    return std::nullopt;
  }
  return fromLLVMOptional(llvm::KnownBits::ult(bits_, rhs.bits_));
}

std::optional<bool> KnownBitsValue::ule(const KnownBitsValue &rhs) const {
  if (isBottom() || rhs.isBottom() || bitWidth() != rhs.bitWidth())
    return std::nullopt;
  const unsigned w = bitWidth();
  if (w <= 64) {
    const uint64_t m = kbMask(w);
    const uint64_t lMin = oneWord64();
    const uint64_t lMax = (~zeroWord64()) & m;
    const uint64_t rMin = rhs.oneWord64();
    const uint64_t rMax = (~rhs.zeroWord64()) & m;
    if (lMax <= rMin)
      return true;
    if (lMin > rMax)
      return false;
    return std::nullopt;
  }
  return fromLLVMOptional(llvm::KnownBits::ule(bits_, rhs.bits_));
}

std::optional<bool> KnownBitsValue::ugt(const KnownBitsValue &rhs) const {
  return rhs.ult(*this);
}

std::optional<bool> KnownBitsValue::uge(const KnownBitsValue &rhs) const {
  return rhs.ule(*this);
}

std::optional<bool> KnownBitsValue::slt(const KnownBitsValue &rhs) const {
  if (isBottom() || rhs.isBottom() || bitWidth() != rhs.bitWidth())
    return std::nullopt;
  const unsigned w = bitWidth();
  if (w <= 64) {
    const uint64_t m = kbMask(w);
    const uint64_t signBit = uint64_t{1} << (w - 1);
    const uint64_t lMaxU = (~zeroWord64()) & m;
    const uint64_t rMaxU = (~rhs.zeroWord64()) & m;
    const int64_t lMin = kbSignExtend64((oneWord64() & ~signBit) | (lMaxU & signBit), w);
    const int64_t lMax = kbSignExtend64((lMaxU & ~signBit) | (oneWord64() & signBit), w);
    const int64_t rMin = kbSignExtend64((rhs.oneWord64() & ~signBit) | (rMaxU & signBit), w);
    const int64_t rMax = kbSignExtend64((rMaxU & ~signBit) | (rhs.oneWord64() & signBit), w);
    if (lMax < rMin)
      return true;
    if (lMin >= rMax)
      return false;
    return std::nullopt;
  }
  return fromLLVMOptional(llvm::KnownBits::slt(bits_, rhs.bits_));
}

std::optional<bool> KnownBitsValue::sle(const KnownBitsValue &rhs) const {
  if (isBottom() || rhs.isBottom() || bitWidth() != rhs.bitWidth())
    return std::nullopt;
  const unsigned w = bitWidth();
  if (w <= 64) {
    const uint64_t m = kbMask(w);
    const uint64_t signBit = uint64_t{1} << (w - 1);
    const uint64_t lMaxU = (~zeroWord64()) & m;
    const uint64_t rMaxU = (~rhs.zeroWord64()) & m;
    const int64_t lMin = kbSignExtend64((oneWord64() & ~signBit) | (lMaxU & signBit), w);
    const int64_t lMax = kbSignExtend64((lMaxU & ~signBit) | (oneWord64() & signBit), w);
    const int64_t rMin = kbSignExtend64((rhs.oneWord64() & ~signBit) | (rMaxU & signBit), w);
    const int64_t rMax = kbSignExtend64((rMaxU & ~signBit) | (rhs.oneWord64() & signBit), w);
    if (lMax <= rMin)
      return true;
    if (lMin > rMax)
      return false;
    return std::nullopt;
  }
  return fromLLVMOptional(llvm::KnownBits::sle(bits_, rhs.bits_));
}

std::optional<bool> KnownBitsValue::sgt(const KnownBitsValue &rhs) const {
  return rhs.slt(*this);
}

std::optional<bool> KnownBitsValue::sge(const KnownBitsValue &rhs) const {
  return rhs.sle(*this);
}

std::optional<bool> KnownBitsValue::icmp(llvm::CmpInst::Predicate pred,
                                         const KnownBitsValue &rhs) const {
  switch (pred) {
  case llvm::CmpInst::ICMP_EQ:
    return eq(rhs);
  case llvm::CmpInst::ICMP_NE:
    return ne(rhs);
  case llvm::CmpInst::ICMP_ULT:
    return ult(rhs);
  case llvm::CmpInst::ICMP_ULE:
    return ule(rhs);
  case llvm::CmpInst::ICMP_UGT:
    return ugt(rhs);
  case llvm::CmpInst::ICMP_UGE:
    return uge(rhs);
  case llvm::CmpInst::ICMP_SLT:
    return slt(rhs);
  case llvm::CmpInst::ICMP_SLE:
    return sle(rhs);
  case llvm::CmpInst::ICMP_SGT:
    return sgt(rhs);
  case llvm::CmpInst::ICMP_SGE:
    return sge(rhs);
  default:
    return std::nullopt;
  }
}

llvm::ConstantRange KnownBitsValue::toConstantRange(bool isSigned) const {
  if (isBottom())
    return llvm::ConstantRange::getEmpty(bitWidth());
  if (isTop())
    return llvm::ConstantRange::getFull(bitWidth());
  return llvm::ConstantRange::fromKnownBits(bits_, isSigned);
}

Interval KnownBitsValue::toSignedInterval() const {
  if (isBottom())
    return Interval::bottom();
  const unsigned w = bitWidth();
  if (w == 1) {
    return Interval{static_cast<int64_t>(bits_.getMinValue().getZExtValue()),
                    static_cast<int64_t>(bits_.getMaxValue().getZExtValue()),
                    false};
  }
  const llvm::APInt sMin = bits_.getSignedMinValue();
  const llvm::APInt sMax = bits_.getSignedMaxValue();
  std::optional<int64_t> lo;
  std::optional<int64_t> hi;
  if (sMin.getMinSignedBits() <= 64)
    lo = sMin.getSExtValue();
  if (sMax.getMinSignedBits() <= 64)
    hi = sMax.getSExtValue();
  return Interval{lo, hi, false};
}

Interval KnownBitsValue::toUnsignedInterval() const {
  if (isBottom())
    return Interval::bottom();
  const llvm::APInt uMin = bits_.getMinValue();
  const llvm::APInt uMax = bits_.getMaxValue();
  std::optional<int64_t> lo;
  std::optional<int64_t> hi;
  if (uMin.getActiveBits() <= 63)
    lo = static_cast<int64_t>(uMin.getZExtValue());
  else
    lo = std::numeric_limits<int64_t>::max();
  if (uMax.getActiveBits() <= 63)
    hi = static_cast<int64_t>(uMax.getZExtValue());
  return Interval{lo, hi, false};
}

void KnownBitsValue::print(llvm::raw_ostream &out) const {
  if (isBottom()) {
    out << "bottom";
    return;
  }
  const unsigned w = bitWidth();
  out << "0b";
  for (unsigned i = w; i > 0; --i) {
    const unsigned bit = i - 1;
    if (bits_.Zero[bit])
      out << '0';
    else if (bits_.One[bit])
      out << '1';
    else
      out << '?';
  }
  out << "_i" << w;
}

//===----------------------------------------------------------------------===//
// KnownBitsDomain helpers & LLVM IR transfer
//===----------------------------------------------------------------------===//

namespace {

unsigned kbBitWidth(const llvm::Value *V) {
  if (V && V->getType()->isIntegerTy())
    return std::max(1u, V->getType()->getIntegerBitWidth());
  return 64;
}

KnownBitsValue getKnownBits(const KnownBitsState &state, const llvm::Value *V) {
  if (!V)
    return KnownBitsValue::top(64);
  const unsigned w = kbBitWidth(V);
  if (state.isBottom())
    return KnownBitsValue::bottom(w);
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(V))
    return KnownBitsValue::constant(CI->getValue());
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return KnownBitsValue::constant(llvm::APInt(64, 0));
  }
  if (auto opt = state.get(V)) {
    if (opt->bitWidth() == w)
      return *opt;
  }
  return KnownBitsValue::top(w);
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

void tightenKnownBits(KnownBitsState &state, const llvm::Value *V,
                      const KnownBitsValue &req) {
  if (state.isBottom() || !V)
    return;
  const KnownBitsValue cur = getKnownBits(state, V);
  const KnownBitsValue met = cur.meet(req);
  if (met.isBottom()) {
    state.setBottom(true);
    return;
  }
  if (llvm::isa<llvm::Constant>(V))
    return;
  if (met != cur)
    state.set(V, met);
}

/// Backward-propagate a required KnownBitsValue on an expression (e.g. from
/// `(x & mask) == val`, `(x | mask) == val`, `(x ^ mask) == val`, shifts,
/// trunc/zext/sext) to its source operand(s).
void backPropagateKnownBits(KnownBitsState &state, const llvm::Value *expr,
                            const KnownBitsValue &required,
                            unsigned depth = 0) {
  if (state.isBottom() || !expr || depth >= 6)
    return;
  tightenKnownBits(state, expr, required);
  if (state.isBottom())
    return;

  const KnownBitsValue target = getKnownBits(state, expr);
  if (target.isBottom()) {
    state.setBottom(true);
    return;
  }

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(expr)) {
    if (!BO->getType()->isIntegerTy())
      return;
    const unsigned w = kbBitWidth(BO);
    const llvm::Value *lhsVal = BO->getOperand(0);
    const llvm::Value *rhsVal = BO->getOperand(1);
    const KnownBitsValue lhsKB = getKnownBits(state, lhsVal);
    const KnownBitsValue rhsKB = getKnownBits(state, rhsVal);

    switch (BO->getOpcode()) {
    case llvm::Instruction::And: {
      // (a & b) == target:
      // - Where target is 1, BOTH a and b must be 1.
      // - Where target is 0 and b is 1, a must be 0 (and symmetrically).
      llvm::KnownBits reqL(w);
      reqL.One = target.knownOne();
      reqL.Zero = target.knownZero() & rhsKB.knownOne();
      llvm::KnownBits reqR(w);
      reqR.One = target.knownOne();
      reqR.Zero = target.knownZero() & lhsKB.knownOne();
      // Contradiction check: target bit 1 where operand is known 0.
      if (reqL.hasConflict() || reqR.hasConflict()) {
        state.setBottom(true);
        return;
      }
      if (!reqL.isUnknown())
        backPropagateKnownBits(state, lhsVal,
                               KnownBitsValue::fromKnownBits(reqL), depth + 1);
      if (!state.isBottom() && !reqR.isUnknown())
        backPropagateKnownBits(state, rhsVal,
                               KnownBitsValue::fromKnownBits(reqR), depth + 1);
      return;
    }
    case llvm::Instruction::Or: {
      // (a | b) == target:
      // - Where target is 0, BOTH a and b must be 0.
      // - Where target is 1 and b is 0, a must be 1 (and symmetrically).
      llvm::KnownBits reqL(w);
      reqL.Zero = target.knownZero();
      reqL.One = target.knownOne() & rhsKB.knownZero();
      llvm::KnownBits reqR(w);
      reqR.Zero = target.knownZero();
      reqR.One = target.knownOne() & lhsKB.knownZero();
      if (reqL.hasConflict() || reqR.hasConflict()) {
        state.setBottom(true);
        return;
      }
      if (!reqL.isUnknown())
        backPropagateKnownBits(state, lhsVal,
                               KnownBitsValue::fromKnownBits(reqL), depth + 1);
      if (!state.isBottom() && !reqR.isUnknown())
        backPropagateKnownBits(state, rhsVal,
                               KnownBitsValue::fromKnownBits(reqR), depth + 1);
      return;
    }
    case llvm::Instruction::Xor: {
      // a ^ b == target  <=>  a == target ^ b  and  b == target ^ a.
      const KnownBitsValue reqL = target.xor_(rhsKB);
      const KnownBitsValue reqR = target.xor_(lhsKB);
      if (!reqL.isTop())
        backPropagateKnownBits(state, lhsVal, reqL, depth + 1);
      if (!state.isBottom() && !reqR.isTop())
        backPropagateKnownBits(state, rhsVal, reqR, depth + 1);
      return;
    }
    case llvm::Instruction::Shl: {
      if (rhsKB.isConstant()) {
        const llvm::APInt &sh = rhsKB.constantValue();
        if (sh.ult(w)) {
          const unsigned k = static_cast<unsigned>(sh.getZExtValue());
          // Low k bits of target must be 0; bits [k..w-1] of target come from
          // bits [0..w-1-k] of lhs.
          const llvm::APInt lowMask = llvm::APInt::getLowBitsSet(w, k);
          if (!(target.knownOne() & lowMask).isZero()) {
            state.setBottom(true);
            return;
          }
          llvm::KnownBits reqL(w);
          reqL.Zero = target.knownZero().lshr(k);
          reqL.One = target.knownOne().lshr(k);
          if (!reqL.isUnknown())
            backPropagateKnownBits(state, lhsVal,
                                   KnownBitsValue::fromKnownBits(reqL),
                                   depth + 1);
        }
      }
      return;
    }
    case llvm::Instruction::LShr: {
      if (rhsKB.isConstant()) {
        const llvm::APInt &sh = rhsKB.constantValue();
        if (sh.ult(w)) {
          const unsigned k = static_cast<unsigned>(sh.getZExtValue());
          const llvm::APInt highMask = llvm::APInt::getHighBitsSet(w, k);
          if (!(target.knownOne() & highMask).isZero()) {
            state.setBottom(true);
            return;
          }
          llvm::KnownBits reqL(w);
          reqL.Zero = target.knownZero().shl(k);
          reqL.One = target.knownOne().shl(k);
          if (!reqL.isUnknown())
            backPropagateKnownBits(state, lhsVal,
                                   KnownBitsValue::fromKnownBits(reqL),
                                   depth + 1);
        }
      }
      return;
    }
    case llvm::Instruction::AShr: {
      if (rhsKB.isConstant()) {
        const llvm::APInt &sh = rhsKB.constantValue();
        if (sh.ult(w)) {
          const unsigned k = static_cast<unsigned>(sh.getZExtValue());
          const llvm::APInt highMask = llvm::APInt::getHighBitsSet(w, k + 1);
          const bool anyHighZero = !(target.knownZero() & highMask).isZero();
          const bool anyHighOne = !(target.knownOne() & highMask).isZero();
          if (anyHighZero && anyHighOne) {
            state.setBottom(true);
            return;
          }
          llvm::KnownBits reqL(w);
          reqL.Zero = target.knownZero().shl(k);
          reqL.One = target.knownOne().shl(k);
          if (anyHighZero)
            reqL.Zero.setSignBit();
          if (anyHighOne)
            reqL.One.setSignBit();
          if (!reqL.isUnknown())
            backPropagateKnownBits(state, lhsVal,
                                   KnownBitsValue::fromKnownBits(reqL),
                                   depth + 1);
        }
      }
      return;
    }
    case llvm::Instruction::Add: {
      if (rhsKB.isConstant()) {
        const KnownBitsValue reqL = target.sub(rhsKB);
        if (!reqL.isTop())
          backPropagateKnownBits(state, lhsVal, reqL, depth + 1);
      } else if (lhsKB.isConstant()) {
        const KnownBitsValue reqR = target.sub(lhsKB);
        if (!reqR.isTop())
          backPropagateKnownBits(state, rhsVal, reqR, depth + 1);
      }
      return;
    }
    case llvm::Instruction::Sub: {
      if (rhsKB.isConstant()) {
        const KnownBitsValue reqL = target.add(rhsKB);
        if (!reqL.isTop())
          backPropagateKnownBits(state, lhsVal, reqL, depth + 1);
      } else if (lhsKB.isConstant()) {
        const KnownBitsValue reqR = lhsKB.sub(target);
        if (!reqR.isTop())
          backPropagateKnownBits(state, rhsVal, reqR, depth + 1);
      }
      return;
    }
    default:
      return;
    }
  }

  if (const auto *TR = llvm::dyn_cast<llvm::TruncInst>(expr)) {
    if (TR->getSrcTy()->isIntegerTy()) {
      const unsigned srcW = TR->getSrcTy()->getIntegerBitWidth();
      llvm::KnownBits reqSrc(srcW);
      reqSrc.Zero = target.knownZero().zext(srcW);
      reqSrc.One = target.knownOne().zext(srcW);
      if (!reqSrc.isUnknown())
        backPropagateKnownBits(state, TR->getOperand(0),
                               KnownBitsValue::fromKnownBits(reqSrc),
                               depth + 1);
    }
    return;
  }

  if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(expr)) {
    if (ZE->getSrcTy()->isIntegerTy()) {
      const unsigned srcW = ZE->getSrcTy()->getIntegerBitWidth();
      const unsigned dstW = kbBitWidth(ZE);
      const llvm::APInt upperMask = llvm::APInt::getHighBitsSet(dstW, dstW - srcW);
      if (!(target.knownOne() & upperMask).isZero()) {
        state.setBottom(true);
        return;
      }
      const KnownBitsValue reqSrc = target.trunc(srcW);
      if (!reqSrc.isTop())
        backPropagateKnownBits(state, ZE->getOperand(0), reqSrc, depth + 1);
    }
    return;
  }

  if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(expr)) {
    if (SE->getSrcTy()->isIntegerTy()) {
      const unsigned srcW = SE->getSrcTy()->getIntegerBitWidth();
      const unsigned dstW = kbBitWidth(SE);
      const llvm::APInt signMask =
          llvm::APInt::getHighBitsSet(dstW, dstW - srcW + 1);
      const bool anySignZero = !(target.knownZero() & signMask).isZero();
      const bool anySignOne = !(target.knownOne() & signMask).isZero();
      if (anySignZero && anySignOne) {
        state.setBottom(true);
        return;
      }
      llvm::KnownBits reqSrc = target.raw().trunc(srcW);
      if (anySignZero)
        reqSrc.Zero.setSignBit();
      if (anySignOne)
        reqSrc.One.setSignBit();
      if (reqSrc.hasConflict()) {
        state.setBottom(true);
        return;
      }
      if (!reqSrc.isUnknown())
        backPropagateKnownBits(state, SE->getOperand(0),
                               KnownBitsValue::fromKnownBits(reqSrc),
                               depth + 1);
    }
    return;
  }
}

/// If `val != c` (where `c` is a constant) and `val` has at most 1 unknown bit
/// while all known bits agree with `c`, flip that single bit to the opposite
/// of `c`'s bit (or mark bottom if 0 unknown bits).
void refineNotEqualConstant(KnownBitsState &state, const llvm::Value *V,
                            const llvm::APInt &c) {
  if (state.isBottom() || !V)
    return;
  const KnownBitsValue cur = getKnownBits(state, V);
  if (cur.isBottom() || cur.bitWidth() != c.getBitWidth())
    return;
  // If cur cannot equal c at all, nothing to refine.
  if (!cur.contains(c))
    return;
  const llvm::APInt unk = cur.unknownMask();
  const unsigned unkCount = unk.countPopulation();
  if (unkCount == 0) {
    state.setBottom(true);
    return;
  }
  if (unkCount == 1) {
    llvm::KnownBits refined = cur.raw();
    if ((c & unk).isZero())
      refined.One |= unk;
    else
      refined.Zero |= unk;
    backPropagateKnownBits(state, V, KnownBitsValue::fromKnownBits(refined));
    return;
  }
  // Special case: (x & singleBitMask) != 0  =>  that bit of x is 1!
  // Also (x & singleBitMask) != singleBitMask => that bit of x is 0!
  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(V)) {
    if (BO->getOpcode() == llvm::Instruction::And) {
      const KnownBitsValue lKB = getKnownBits(state, BO->getOperand(0));
      const KnownBitsValue rKB = getKnownBits(state, BO->getOperand(1));
      auto checkBit = [&](const llvm::Value *xVal, const KnownBitsValue &mKB) {
        if (!mKB.isConstant())
          return;
        const llvm::APInt &mask = mKB.constantValue();
        if (mask.countPopulation() == 1) {
          if (c.isZero()) {
            // (x & (1 << k)) != 0  =>  bit k of x is 1.
            llvm::KnownBits req(c.getBitWidth());
            req.One = mask;
            backPropagateKnownBits(state, xVal,
                                   KnownBitsValue::fromKnownBits(req));
          } else if (c == mask) {
            // (x & (1 << k)) != (1 << k)  =>  bit k of x is 0.
            llvm::KnownBits req(c.getBitWidth());
            req.Zero = mask;
            backPropagateKnownBits(state, xVal,
                                   KnownBitsValue::fromKnownBits(req));
          }
        }
      };
      checkBit(BO->getOperand(0), rKB);
      if (!state.isBottom())
        checkBit(BO->getOperand(1), lKB);
    }
  }
}

KnownBitsState refineForPredicate(KnownBitsState out, const llvm::ICmpInst &cmp,
                                  bool truthy) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  if (!lhs->getType()->isIntegerTy())
    return out;
  const unsigned w = kbBitWidth(lhs);
  const llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhs == rhs && !llvm::isa<llvm::UndefValue>(lhs) &&
      !llvm::isa<llvm::PoisonValue>(lhs)) {
    return llvm::ICmpInst::compare(llvm::APInt(w, 0), llvm::APInt(w, 0), pred)
               ? out
               : KnownBitsState(true);
  }

  const KnownBitsValue lKB = getKnownBits(out, lhs);
  const KnownBitsValue rKB = getKnownBits(out, rhs);
  if (lKB.isBottom() || rKB.isBottom())
    return KnownBitsState(true);

  if (auto eval = lKB.icmp(pred, rKB)) {
    if (!*eval)
      return KnownBitsState(true);
    if (pred != llvm::CmpInst::ICMP_EQ)
      return out;
  }

  if (pred == llvm::CmpInst::ICMP_EQ) {
    const KnownBitsValue met = lKB.meet(rKB);
    if (met.isBottom())
      return KnownBitsState(true);
    backPropagateKnownBits(out, lhs, met);
    if (!out.isBottom())
      backPropagateKnownBits(out, rhs, met);
    return out;
  }

  if (pred == llvm::CmpInst::ICMP_NE) {
    if (rKB.isConstant())
      refineNotEqualConstant(out, lhs, rKB.constantValue());
    if (!out.isBottom() && lKB.isConstant())
      refineNotEqualConstant(out, rhs, lKB.constantValue());
    return out;
  }

  // Ordered comparisons: derive range-allowed regions and extract KnownBits.
  const bool isSigned = llvm::CmpInst::isSigned(pred);
  const llvm::ConstantRange lCR = lKB.toConstantRange(isSigned);
  const llvm::ConstantRange rCR = rKB.toConstantRange(isSigned);
  const llvm::ConstantRange lAllowed =
      llvm::ConstantRange::makeAllowedICmpRegion(pred, rCR);
  const llvm::ConstantRange rAllowed =
      llvm::ConstantRange::makeAllowedICmpRegion(
          llvm::CmpInst::getSwappedPredicate(pred), lCR);
  const llvm::ConstantRange lRef = lCR.intersectWith(lAllowed);
  const llvm::ConstantRange rRef = rCR.intersectWith(rAllowed);
  if (lRef.isEmptySet() || rRef.isEmptySet())
    return KnownBitsState(true);

  KnownBitsValue reqL = KnownBitsValue::fromConstantRange(lRef);
  KnownBitsValue reqR = KnownBitsValue::fromConstantRange(rRef);
  // Also leverage llvm::KnownBits::makeGE for unsigned >= / >.
  if (pred == llvm::CmpInst::ICMP_UGE && !rKB.isBottom()) {
    reqL = reqL.meet(
        KnownBitsValue::fromKnownBits(lKB.raw().makeGE(rKB.raw().getMinValue())));
  } else if (pred == llvm::CmpInst::ICMP_UGT && !rKB.isBottom() &&
             !rKB.raw().getMinValue().isAllOnes()) {
    reqL = reqL.meet(KnownBitsValue::fromKnownBits(
        lKB.raw().makeGE(rKB.raw().getMinValue() + 1)));
  } else if (pred == llvm::CmpInst::ICMP_ULE && !lKB.isBottom()) {
    reqR = reqR.meet(
        KnownBitsValue::fromKnownBits(rKB.raw().makeGE(lKB.raw().getMinValue())));
  } else if (pred == llvm::CmpInst::ICMP_ULT && !lKB.isBottom() &&
             !lKB.raw().getMinValue().isAllOnes()) {
    reqR = reqR.meet(KnownBitsValue::fromKnownBits(
        rKB.raw().makeGE(lKB.raw().getMinValue() + 1)));
  }
  backPropagateKnownBits(out, lhs, reqL);
  if (!out.isBottom())
    backPropagateKnownBits(out, rhs, reqR);
  return out;
}

KnownBitsState refineForCondition(KnownBitsState out, const llvm::Value *cond,
                                  bool truthy, unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!CI->isZero()) == truthy) ? out : KnownBitsState(true);

  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy);
    if (out.isBottom())
      return out;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if ((bo->getOpcode() == llvm::Instruction::And && truthy) ||
          (bo->getOpcode() == llvm::Instruction::Or && !truthy)) {
        tightenKnownBits(out, bo, KnownBitsValue::constant(truthy ? 1 : 0, 1));
        out = refineForCondition(std::move(out), bo->getOperand(0), truthy,
                                 depth + 1);
        out = refineForCondition(std::move(out), bo->getOperand(1), truthy,
                                 depth + 1);
        return out;
      }
      if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0));
            c0 && c0->getBitWidth() == 1) {
          return refineForCondition(std::move(out), bo->getOperand(1),
                                    c0->isOne() ? !truthy : truthy, depth + 1);
        }
        if (const auto *c1 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1));
            c1 && c1->getBitWidth() == 1) {
          return refineForCondition(std::move(out), bo->getOperand(0),
                                    c1->isOne() ? !truthy : truthy, depth + 1);
        }
      }
    }
  } else if (const auto *z = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
    if (z->getSrcTy()->isIntegerTy(1) && depth < 8) {
      tightenKnownBits(
          out, z, KnownBitsValue::constant(truthy ? 1 : 0, kbBitWidth(z)));
      return refineForCondition(std::move(out), z->getOperand(0), truthy,
                                depth + 1);
    }
  } else if (const auto *s = llvm::dyn_cast<llvm::SExtInst>(cond)) {
    if (s->getSrcTy()->isIntegerTy(1) && depth < 8) {
      const unsigned sw = kbBitWidth(s);
      const llvm::APInt val =
          truthy ? llvm::APInt::getAllOnes(sw) : llvm::APInt(sw, 0);
      tightenKnownBits(out, s, KnownBitsValue::constant(val));
      return refineForCondition(std::move(out), s->getOperand(0), truthy,
                                depth + 1);
    }
  }

  if (cond->getType()->isIntegerTy()) {
    const unsigned w = kbBitWidth(cond);
    if (!truthy) {
      backPropagateKnownBits(out, cond,
                             KnownBitsValue::constant(llvm::APInt(w, 0)));
    } else if (w == 1) {
      backPropagateKnownBits(out, cond,
                             KnownBitsValue::constant(llvm::APInt(1, 1)));
    } else {
      refineNotEqualConstant(out, cond, llvm::APInt(w, 0));
    }
  }
  return out;
}

KnownBitsValue transferKnownBitsScalar(const llvm::Instruction &I,
                                       const KnownBitsState &state,
                                       WrapPolicy wrapPolicy) {
  const unsigned w = kbBitWidth(&I);
  const llvm::Value *op0 = I.getNumOperands() >= 1 ? I.getOperand(0) : nullptr;
  const llvm::Value *op1 = I.getNumOperands() >= 2 ? I.getOperand(1) : nullptr;

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
    const bool sameOp = op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
                        !llvm::isa<llvm::PoisonValue>(op0);
    if (sameOp) {
      if (BO->getOpcode() == llvm::Instruction::Sub ||
          BO->getOpcode() == llvm::Instruction::Xor)
        return KnownBitsValue::constant(llvm::APInt(w, 0));
      if (BO->getOpcode() == llvm::Instruction::And ||
          BO->getOpcode() == llvm::Instruction::Or)
        return getKnownBits(state, op0);
    }
    const KnownBitsValue lhs = getKnownBits(state, op0);
    const KnownBitsValue rhs = getKnownBits(state, op1);
    bool nsw = false;
    bool nuw = false;
    if (wrapPolicy == WrapPolicy::AssumeNoUB) {
      if (const auto *ob = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(BO)) {
        nsw = ob->hasNoSignedWrap();
        nuw = ob->hasNoUnsignedWrap();
      }
    }
    KnownBitsValue res = KnownBitsValue::top(w);
    switch (BO->getOpcode()) {
    case llvm::Instruction::Add:
      res = lhs.add(rhs, nsw, nuw);
      break;
    case llvm::Instruction::Sub:
      res = lhs.sub(rhs, nsw, nuw);
      break;
    case llvm::Instruction::Mul:
      res = lhs.mul(rhs, sameOp);
      break;
    case llvm::Instruction::UDiv:
      res = lhs.udiv(rhs);
      break;
    case llvm::Instruction::SDiv:
      res = lhs.sdiv(rhs);
      break;
    case llvm::Instruction::URem:
      res = lhs.urem(rhs);
      break;
    case llvm::Instruction::SRem:
      res = lhs.srem(rhs);
      break;
    case llvm::Instruction::And:
      res = lhs.and_(rhs);
      break;
    case llvm::Instruction::Or:
      res = lhs.or_(rhs);
      break;
    case llvm::Instruction::Xor:
      res = lhs.xor_(rhs);
      break;
    case llvm::Instruction::Shl:
      res = lhs.shl(rhs);
      break;
    case llvm::Instruction::LShr:
      res = lhs.lshr(rhs);
      break;
    case llvm::Instruction::AShr:
      res = lhs.ashr(rhs);
      break;
    default:
      return KnownBitsValue::top(w);
    }
    // Keep poison/undefined results as top rather than pruning unconditionally.
    return res.isBottom() ? KnownBitsValue::top(w) : res;
  }

  switch (I.getOpcode()) {
  case llvm::Instruction::Trunc:
    return getKnownBits(state, op0).trunc(w);
  case llvm::Instruction::ZExt:
    return getKnownBits(state, op0).zext(w);
  case llvm::Instruction::SExt:
    return getKnownBits(state, op0).sext(w);
  case llvm::Instruction::BitCast:
    if (op0->getType()->isIntegerTy() && kbBitWidth(op0) == w)
      return getKnownBits(state, op0);
    return KnownBitsValue::top(w);
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
    if (llvm::isa<llvm::ConstantPointerNull>(op0))
      return KnownBitsValue::constant(llvm::APInt(w, 0));
    return KnownBitsValue::top(w);
  case llvm::Instruction::Select: {
    const KnownBitsValue cond = getKnownBits(state, I.getOperand(0));
    const KnownBitsValue tv = getKnownBits(state, I.getOperand(1));
    const KnownBitsValue fv = getKnownBits(state, I.getOperand(2));
    if (cond.isNonZero())
      return tv;
    if (cond.isZero())
      return fv;
    return tv.join(fv);
  }
  case llvm::Instruction::ICmp: {
    const auto *cmp = llvm::cast<llvm::ICmpInst>(&I);
    if (!op0->getType()->isIntegerTy())
      return KnownBitsValue::top(1);
    const KnownBitsValue lKB = getKnownBits(state, op0);
    const KnownBitsValue rKB = getKnownBits(state, op1);
    if (op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
        !llvm::isa<llvm::PoisonValue>(op0)) {
      const unsigned opW = kbBitWidth(op0);
      const bool res = llvm::ICmpInst::compare(
          llvm::APInt(opW, 0), llvm::APInt(opW, 0), cmp->getPredicate());
      return KnownBitsValue::constant(res ? 1 : 0, 1);
    }
    if (auto eval = lKB.icmp(cmp->getPredicate(), rKB))
      return KnownBitsValue::constant(*eval ? 1 : 0, 1);
    return KnownBitsValue::top(1);
  }
  default:
    return KnownBitsValue::top(w);
  }
}

KnownBitsValue knownBitsFromInterval(const Interval &iv, unsigned bw) {
  if (iv.isBottom())
    return KnownBitsValue::bottom(bw);
  if (iv.isTop() || bw > 64)
    return KnownBitsValue::top(bw);
  const llvm::ConstantRange cr = machine_integer::toRange(iv, bw);
  return KnownBitsValue::fromConstantRange(cr);
}

} // namespace

//===----------------------------------------------------------------------===//
// KnownBitsDomain methods
//===----------------------------------------------------------------------===//

const HeapRegionOracle *
KnownBitsDomain::resolveOracle(const llvm::Module *M) const {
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

bool KnownBitsDomain::leq(const State &a, const State &b) const {
  if (&a == &b || a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  const auto &av = a.values();
  const auto &bv = b.values();
  if (!a.sameValuesBacking(b)) {
    if (bv.size() > av.size())
      return false;
    for (const auto &kv : bv) {
      auto it = av.find(kv.first);
      if (it == av.end() || !it->second.leq(kv.second))
        return false;
    }
  }
  if (!a.regionMemory_.sameBacking(b.regionMemory_) &&
      !a.regionMemory().leq(b.regionMemory()))
    return false;
  if (!a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
    for (uint32_t z : b.zeroInitRegions()) {
      if (a.zeroInitRegions().count(z) == 0)
        return false;
    }
  }
  return true;
}

KnownBitsState KnownBitsDomain::join(const State &a, const State &b) const {
  if (&a == &b)
    return a;
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  const bool sameVals = a.sameValuesBacking(b);
  const bool sameMem = a.regionMemory_ == b.regionMemory_;
  const bool sameZero = a.zeroInitRegions_ == b.zeroInitRegions_;
  if (sameVals && sameMem && sameZero)
    return a;

  State r(false);
  if (sameVals) {
    r.values_ = a.values_;
  } else {
    const auto &av = a.values();
    const auto &bv = b.values();
    const auto &smaller = (av.size() <= bv.size()) ? av : bv;
    const auto &larger = (av.size() <= bv.size()) ? bv : av;
    auto &rv = r.values();
    rv.reserve(smaller.size());
    for (const auto &kv : smaller) {
      auto it = larger.find(kv.first);
      if (it == larger.end())
        continue;
      if (reduced_product_detail::VarTouchScope::current() != nullptr &&
          !(kv.second == it->second)) {
        reduced_product_detail::recordTouchedVar(kv.first);
      }
      KnownBitsValue j = kv.second.join(it->second);
      if (!j.isTop())
        rv.try_emplace(kv.first, std::move(j));
    }
    if (rv.empty())
      r.values_.clear();
  }
  if (sameMem) {
    r.regionMemory_ = a.regionMemory_;
  } else if (!a.regionMemory_.empty() && !b.regionMemory_.empty()) {
    r.regionMemory_ = a.regionMemory_;
    r.regionMemory().joinWith(b.regionMemory());
  }
  if (sameZero) {
    r.zeroInitRegions_ = a.zeroInitRegions_;
  } else if (!a.zeroInitRegions_.empty() && !b.zeroInitRegions_.empty()) {
    for (uint32_t z : a.zeroInitRegions()) {
      if (b.zeroInitRegions().count(z) != 0)
        r.zeroInitRegions().insert(z);
    }
  }
  return r;
}

KnownBitsState KnownBitsDomain::meet(const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  if (&a == &b)
    return a;
  if (a.sameValuesBacking(b) && a.regionMemory_ == b.regionMemory_ &&
      a.zeroInitRegions_ == b.zeroInitRegions_)
    return a;

  bool hitBottom = false;
  State r(false);
  if (a.sameValuesBacking(b)) {
    r.values_ = a.values_;
  } else {
    const auto &av = a.values();
    const auto &bv = b.values();
    auto &rv = r.values();
    rv.reserve(av.size() + bv.size());
    for (const auto &kv : av) {
      auto it = bv.find(kv.first);
      if (it == bv.end()) {
        if (!kv.second.isTop())
          rv.try_emplace(kv.first, kv.second);
      } else {
        KnownBitsValue m = kv.second.meet(it->second);
        if (m.isBottom())
          return bottom();
        if (!m.isTop())
          rv.try_emplace(kv.first, std::move(m));
      }
    }
    for (const auto &kv : bv) {
      if (av.find(kv.first) == av.end() && !kv.second.isTop())
        rv.try_emplace(kv.first, kv.second);
    }
    if (rv.empty())
      r.values_.clear();
  }

  if (a.regionMemory_ == b.regionMemory_) {
    r.regionMemory_ = a.regionMemory_;
  } else {
    r.regionMemory_ = a.regionMemory_;
    r.regionMemory().meetWithFn(
        b.regionMemory(), [&](const KnownBitsValue &va, const KnownBitsValue &vb) {
          KnownBitsValue m = va.meet(vb);
          if (m.isBottom())
            hitBottom = true;
          return m;
        });
    if (hitBottom)
      return bottom();
  }

  if (a.zeroInitRegions_ == b.zeroInitRegions_) {
    r.zeroInitRegions_ = a.zeroInitRegions_;
  } else {
    if (!a.zeroInitRegions_.empty())
      r.zeroInitRegions_ = a.zeroInitRegions_;
    if (!b.zeroInitRegions_.empty())
      r.zeroInitRegions().insert(b.zeroInitRegions().begin(),
                                 b.zeroInitRegions().end());
  }
  return r;
}

KnownBitsState KnownBitsDomain::post(const Transition &t,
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
    if (!out.regionMemory_.empty()) {
      auto notConfined = [&](const RegionKey &k) {
        return !O->isStrictlyLocalTo(k.regionId, F);
      };
      out.regionMemory().eraseIf(notConfined);
    }
    if (!out.zeroInitRegions_.empty()) {
      for (auto zit = out.zeroInitRegions().begin();
           zit != out.zeroInitRegions().end();) {
        if (!O->isStrictlyLocalTo(*zit, F))
          zit = out.zeroInitRegions().erase(zit);
        else
          ++zit;
      }
    }
  };

  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O) {
      if (CB.getType()->isIntegerTy())
        out.set(&CB, KnownBitsValue::top(kbBitWidth(&CB)));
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
      if (!out.regionMemory_.empty())
        out.regionMemory().havocRegions(expanded);
      if (!out.zeroInitRegions_.empty()) {
        for (const RegionKey &mk : expanded)
          out.eraseZeroInitRegion(mk.regionId);
      }
    }
    if (eff.updatesOptind && eff.optindRegion && !out.regionMemory_.empty()) {
      out.regionMemory().havocRegions({*eff.optindRegion});
    }
    if (CB.getType()->isPointerTy() && eff.returnsFreshAllocation) {
      if (auto summaryId = O->getCanonicalAllocationRegionId(F, CB)) {
        uint32_t effId = *summaryId;
        const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
        if (recentId != 0) {
          if (!out.regionMemory_.empty())
            out.regionMemory().foldRecentToSummary(recentId, *summaryId);
          out.eraseZeroInitRegion(recentId);
          effId = recentId;
        }
        if (!out.regionMemory_.empty())
          out.regionMemory().havocRegionId(effId);
        out.eraseZeroInitRegion(effId);
        if (eff.returnsZeroInitialized) {
          out.zeroInitRegions().insert(effId);
        }
      }
    } else if (CB.getType()->isIntegerTy()) {
      const unsigned bw = kbBitWidth(&CB);
      Interval retIv = Interval::top();
      if (eff.returnIntMin.has_value())
        retIv.lo = *eff.returnIntMin;
      if (eff.returnIntMax.has_value())
        retIv.hi = *eff.returnIntMax;
      if (eff.returnIntMaxArgIdx >= 0 &&
          static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB.arg_size()) {
        const Interval argIv =
            getKnownBits(
                out,
                CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)))
                .toSignedInterval();
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
        }
      }
      out.set(&CB, knownBitsFromInterval(retIv, bw));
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
              if (!out.regionMemory_.empty())
                out.regionMemory().havocRegions(ra.targets);
              for (const RegionKey &rk : ra.targets)
                out.eraseZeroInitRegion(rk.regionId);
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              havocNonConfined();
            }
          }
        } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
          if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
            if (!out.regionMemory_.empty())
              out.regionMemory().havocRegionId(*rid);
            out.eraseZeroInitRegion(*rid);
          }
        } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty()) {
            if (!out.regionMemory_.empty())
              out.regionMemory().havocRegions(eff.modifiedRegions);
            for (const RegionKey &mk : eff.modifiedRegions)
              out.eraseZeroInitRegion(mk.regionId);
          }
        }
      }
      if (I.getType()->isIntegerTy())
        out.set(&I, KnownBitsValue::top(kbBitWidth(&I)));
    }
  } else {
    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        const KnownBitsValue lenKB = getKnownBits(out, MSI->getLength());
        if (lenKB.isZero())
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
              for (const RegionKey &rk : ra.targets)
                out.eraseZeroInitRegion(rk.regionId);
              if (!SI->isVolatile() && valTy->isIntegerTy()) {
                out.regionMemory().store(ra.targets,
                                         getKnownBits(out, SI->getValueOperand()));
              } else if (!out.regionMemory_.empty()) {
                out.regionMemory().havocRegions(ra.targets);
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
            out = refineForCondition(std::move(out), CB->getArgOperand(0), true);
            if (out.isBottom())
              return out;
          } else if (O && llvm::isa<llvm::MemSetInst>(&I)) {
            const auto *MSI = llvm::cast<llvm::MemSetInst>(&I);
            uint64_t lenConst = 0;
            if (const auto *LCI =
                    llvm::dyn_cast<llvm::ConstantInt>(MSI->getLength())) {
              if (LCI->getBitWidth() <= 64)
                lenConst = LCI->getZExtValue();
            }
            ResolvedAccess ra =
                O->resolveAccess(F, &I, MSI->getRawDest(), lenConst, nullptr);
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets) {
                out.eraseZeroInitRegion(rk.regionId);
                if (!out.regionMemory_.empty())
                  out.regionMemory().havocRegionId(rk.regionId);
                if (auto recent = O->findRecentRegion(rk.regionId)) {
                  out.eraseZeroInitRegion(*recent);
                  if (!out.regionMemory_.empty())
                    out.regionMemory().havocRegionId(*recent);
                }
              }
              const auto *ValCI =
                  llvm::dyn_cast<llvm::ConstantInt>(MSI->getValue());
              if (ValCI && ValCI->isZero() && !MSI->isVolatile() &&
                  ra.targets.size() == 1 && ra.targets.front().isValid() &&
                  O->isSingleLiveObjectRegion(ra.targets.front().regionId)) {
                const uint32_t region = ra.targets.front().regionId;
                if (auto bytes = O->getConstantObjectSizeBytes(region)) {
                  const Interval lenIv =
                      getKnownBits(out, MSI->getLength()).toSignedInterval();
                  if (lenIv.lo && *lenIv.lo >= 0 &&
                      static_cast<uint64_t>(*lenIv.lo) >= *bytes) {
                    out.zeroInitRegions().insert(region);
                  }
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
        if (O) {
          if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
            if (!out.regionMemory_.empty())
              out.regionMemory().havocRegionId(*rid);
            out.eraseZeroInitRegion(*rid);
          }
        }
        continue;
      }

      if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (LI->getType()->isIntegerTy()) {
          const unsigned bw = kbBitWidth(&I);
          KnownBitsValue loaded = KnownBitsValue::top(bw);
          if (O && dl && !LI->isVolatile() &&
              (!out.regionMemory_.empty() || !out.zeroInitRegions_.empty())) {
            const auto ts = dl->getTypeStoreSize(LI->getType());
            if (!ts.isScalable()) {
              ResolvedAccess ra =
                  O->resolveAccess(F, &I, LI->getPointerOperand(),
                                   ts.getFixedSize(), LI->getType());
              if (ra.kind == AccessResolutionKind::ExactTargets &&
                  !ra.targets.empty()) {
                KnownBitsValue raw = out.regionMemoryRead().load(ra.targets);
                if (!raw.isTop() && raw.bitWidth() == bw) {
                  loaded = raw;
                } else if (!out.zeroInitRegions_.empty()) {
                  bool allZeroInit = true;
                  for (const RegionKey &rk : ra.targets) {
                    if (!rk.isValid() ||
                        out.zeroInitRegionsRead().count(rk.regionId) == 0) {
                      allZeroInit = false;
                      break;
                    }
                  }
                  if (allZeroInit)
                    loaded = KnownBitsValue::constant(llvm::APInt(bw, 0));
                }
              }
            }
          }
          out.set(&I, loaded);
        }
        continue;
      }

      if (I.getType()->isIntegerTy()) {
        out.set(&I, transferKnownBitsScalar(I, out, wrapPolicy_));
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
        out = refineForCondition(std::move(out), br->getCondition(), true);
      } else if (br->getSuccessor(1) == t.target) {
        out = refineForCondition(std::move(out), br->getCondition(), false);
      } else {
        return bottom();
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      if (cond && cond->getType()->isIntegerTy()) {
        const unsigned cw = kbBitWidth(cond);
        const bool isDefault = (sw->getDefaultDest() == t.target);
        if (isDefault) {
          for (const auto &c : sw->cases()) {
            if (c.getCaseSuccessor() == t.target)
              continue;
            refineNotEqualConstant(out, cond, c.getCaseValue()->getValue());
            if (out.isBottom())
              return out;
          }
        } else {
          KnownBitsValue matched = KnownBitsValue::bottom(cw);
          bool targetIsCase = false;
          for (const auto &c : sw->cases()) {
            if (c.getCaseSuccessor() == t.target) {
              targetIsCase = true;
              matched = matched.join(
                  KnownBitsValue::constant(c.getCaseValue()->getValue()));
            }
          }
          if (!targetIsCase)
            return bottom();
          backPropagateKnownBits(out, cond, matched);
        }
      }
    }
    if (out.isBottom())
      return out;

    if (t.target) {
      llvm::SmallVector<std::pair<const llvm::PHINode *, KnownBitsValue>, 8>
          updates;
      for (const llvm::Instruction &I : *t.target) {
        const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
        if (!phi)
          break;
        if (!phi->getType()->isIntegerTy())
          continue;
        const int idx =
            phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
        const llvm::Value *inc =
            idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                     : nullptr;
        updates.emplace_back(phi, getKnownBits(out, inc));
      }
      for (const auto &u : updates)
        out.set(u.first, u.second);
    } else if (t.targetOrdinal == 0 && !F.empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          const llvm::Value *retVal = ret->getReturnValue();
          if (retVal->getType()->isIntegerTy()) {
            out.set(&F.getEntryBlock(), getKnownBits(out, retVal));
          }
        }
      }
    }
  }

  return out;
}

KnownBitsState KnownBitsDomain::postCall(const Transition &t,
                                         const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller =
      t.source ? t.source->getParent() : t.call->getFunction();
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;

  const auto &cv = callerState.values();
  if (!cv.empty()) {
    auto &pv = projected.values();
    pv.reserve(cv.size());
    for (const auto &kv : cv) {
      if (!isFunctionLocalValue(caller, kv.first) && !kv.second.isTop())
        pv.try_emplace(kv.first, kv.second);
    }
    if (pv.empty())
      projected.values_.clear();
  }
  projected.regionMemory_ = callerState.regionMemory_;
  projected.zeroInitRegions_ = callerState.zeroInitRegions_;
  if (O) {
    auto inaccessible = [&](uint32_t id) {
      return (caller && O->isStrictlyLocalTo(id, *caller)) ||
             O->isLocalAllocaOf(id, *t.callee);
    };
    if (!projected.regionMemory_.empty()) {
      projected.regionMemory().eraseIf(
          [&](const RegionKey &k) { return inaccessible(k.regionId); });
    }
    if (!projected.zeroInitRegions_.empty()) {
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
    if (formal.getType()->isIntegerTy())
      projected.set(&formal, getKnownBits(callerState, actual));
    ++actualIdx;
  }
  return projected;
}

KnownBitsState KnownBitsDomain::postReturn(const Transition &t,
                                           const State &callerState,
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

  out.regionMemory_ = calleeSummary.regionMemory_;
  out.zeroInitRegions_ = calleeSummary.zeroInitRegions_;
  if (O) {
    auto inaccessible = [&](uint32_t id) {
      return (callee && O->isLocalAllocaOf(id, *callee)) ||
             (caller && O->isStrictlyLocalTo(id, *caller));
    };
    if (!out.regionMemory_.empty()) {
      out.regionMemory().eraseIf(
          [&](const RegionKey &k) { return inaccessible(k.regionId); });
    }
    if (!out.zeroInitRegions_.empty()) {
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
  if (O && caller &&
      (!callerState.regionMemory_.empty() ||
       !callerState.zeroInitRegions_.empty())) {
    llvm::SmallVector<uint32_t, 8> privateRegions;
    auto addPrivate = [&](uint32_t id) {
      if (llvm::find(privateRegions, id) == privateRegions.end())
        privateRegions.push_back(id);
    };
    for (const auto &kv : callerState.regionMemory().entries()) {
      if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
        addPrivate(kv.first.regionId);
    }
    for (const auto &kv : callerState.regionMemory().smashedEntries()) {
      if (O->isStrictlyLocalTo(kv.first, *caller))
        addPrivate(kv.first);
    }
    for (uint32_t region : callerState.zeroInitRegions()) {
      if (O->isStrictlyLocalTo(region, *caller)) {
        addPrivate(region);
        out.zeroInitRegions().insert(region);
      }
    }
    for (uint32_t region : privateRegions)
      out.regionMemory().copyRegionFrom(callerState.regionMemory(), region);
  }

  if (t.call && t.call->getType()->isIntegerTy() && callee) {
    const unsigned bw = kbBitWidth(t.call);
    if (!callee->empty()) {
      if (const auto retSlot = calleeSummary.get(&callee->getEntryBlock());
          retSlot && retSlot->bitWidth() == bw) {
        out.set(t.call, *retSlot);
        return out;
      }
    }
    KnownBitsValue acc = KnownBitsValue::bottom(bw);
    for (const llvm::BasicBlock &bb : *callee) {
      if (const auto *ret =
              llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
          ret && ret->getNumOperands() > 0) {
        const KnownBitsValue rv =
            getKnownBits(calleeSummary, ret->getReturnValue());
        acc = acc.isBottom() ? rv : acc.join(rv);
      }
    }
    out.set(t.call, acc.isBottom() ? KnownBitsValue::top(bw) : acc);
  }
  return out;
}

KnownBitsValue KnownBitsDomain::queryKnownBits(const State &state,
                                               const llvm::Value *v) {
  return getKnownBits(state, v);
}

Interval KnownBitsDomain::queryInterval(const State &state,
                                        const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (state.isBottom())
    return Interval::bottom();
  if (!v->getType()->isIntegerTy())
    return Interval::top();
  return getKnownBits(state, v).toSignedInterval();
}

void KnownBitsDomain::refineKnownBits(State &state, const llvm::Value *v,
                                      const KnownBitsValue &kb) {
  if (kb.isBottom()) {
    state.setBottom(true);
    return;
  }
  backPropagateKnownBits(state, v, kb);
}

void KnownBitsDomain::refineInterval(State &state, const llvm::Value *v,
                                     const Interval &iv) {
  if (iv.isBottom()) {
    state.setBottom(true);
    return;
  }
  if (!v || !v->getType()->isIntegerTy() ||
      v->getType()->getIntegerBitWidth() > 64)
    return;
  const unsigned bw = kbBitWidth(v);
  backPropagateKnownBits(state, v, knownBitsFromInterval(iv, bw));
}

KnownBitsState KnownBitsDomain::assumeCondition(const State &in,
                                                const llvm::Value *condition,
                                                bool truthy) const {
  return refineForCondition(in, condition, truthy);
}

KnownBitsState KnownBitsDomain::backwardPost(const Transition &t,
                                             const State &preInvariant,
                                             const State &postState) const {
  return BackwardTransfer<KnownBitsDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

KnownBitsState KnownBitsDomain::forget(State s, const llvm::Value *v) const {
  if (s.isBottom() || !v)
    return s;
  s.set(v, KnownBitsValue::top(kbBitWidth(v)));
  return s;
}

KnownBitsState
KnownBitsDomain::forget(State s,
                        const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom())
    return s;
  for (const llvm::Value *v : vars) {
    if (v)
      s.set(v, KnownBitsValue::top(kbBitWidth(v)));
  }
  return s;
}

KnownBitsState
KnownBitsDomain::project(State s,
                         const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom())
    return s;
  if (!s.values().empty()) {
    std::vector<const llvm::Value *> drop;
    for (const auto &kv : s.values()) {
      if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
        drop.push_back(kv.first);
    }
    for (const llvm::Value *v : drop)
      s.set(v, KnownBitsValue::top(kbBitWidth(v)));
  }
  return s;
}

KnownBitsState KnownBitsDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;
  const State before = s;
  for (const auto &entry : names) {
    s.set(entry.first, KnownBitsValue::top(kbBitWidth(entry.first)));
    s.set(entry.second, KnownBitsValue::top(kbBitWidth(entry.second)));
  }
  for (const auto &entry : names) {
    if (auto kb = before.get(entry.first))
      s.set(entry.second, *kb);
  }
  return s;
}

KnownBitsState KnownBitsDomain::expand(State s, const llvm::Value *var,
                                       const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s = forget(std::move(s), newVar);
  if (auto kb = s.get(var))
    s.set(newVar, *kb);
  return s;
}

KnownBitsState KnownBitsDomain::minimize(State s) const {
  if (s.isBottom())
    return bottom();
  if (!s.values_.empty()) {
    auto &m = s.values_.write();
    domain_transform::pruneExplicitTop(
        m, [](const KnownBitsValue &kb) { return kb.isTop(); });
    if (m.empty())
      s.values_.clear();
  }
  return s;
}

void KnownBitsState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  if (values_.empty()) {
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
    kv.second.print(out);
    out << "\n";
  }
}
