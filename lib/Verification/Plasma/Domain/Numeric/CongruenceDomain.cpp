//===-- Verification/Plasma/Domain/CongruenceDomain.cpp ---------------------===//
//
// Implementation of the Congruence abstract domain (mZ + r).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"

// #include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <algorithm>
#include <array>
#include <limits>
#include <set>

using namespace lotus::plasma;

namespace {

constexpr unsigned kMaxCongruenceBitWidth = 1024;

const Integer &cachedPowerOfTwoSmall(unsigned bits) {
  static const auto *const kTable = []() {
    auto *arr = new std::array<Integer, 65>();
    for (unsigned i = 0; i <= 64; ++i)
      (*arr)[i] = Integer::powerOfTwo(i);
    return arr;
  }();
  return (*kTable)[bits];
}

Integer integerFromAPIntUnsigned(const llvm::APInt &v) {
  if (v.getActiveBits() <= 64)
    return Integer::unsignedValue(v.getZExtValue());
  Integer result = 0;
  const uint64_t *words = v.getRawData();
  const unsigned numWords = v.getNumWords();
  const Integer &two64 = cachedPowerOfTwoSmall(64);
  for (unsigned i = numWords; i > 0; --i) {
    result = result * two64 + Integer::unsignedValue(words[i - 1]);
  }
  return result;
}

Integer integerFromAPIntSigned(const llvm::APInt &v) {
  if (v.getMinSignedBits() <= 64)
    return Integer(v.getSExtValue());
  if (v.isNegative())
    return integerFromAPIntUnsigned(v) - Integer::powerOfTwo(v.getBitWidth());
  return integerFromAPIntUnsigned(v);
}

std::pair<Integer, Integer> signedRangeBounds(unsigned width) {
  if (width == 1)
    return {Integer(0), Integer(1)};
  if (width < 64) {
    const int64_t half = int64_t{1} << (width - 1);
    return {Integer(-half), Integer(half - 1)};
  }
  if (width == 64) {
    return {Integer(std::numeric_limits<int64_t>::min()),
            Integer(std::numeric_limits<int64_t>::max())};
  }
  const Integer half = Integer::powerOfTwo(width - 1);
  return {-half, half - 1};
}

std::optional<std::pair<Integer, Integer>>
feasibleRangeIn(const Congruence &c, const Integer &lo, const Integer &hi) {
  if (c.isBottom() || lo > hi)
    return std::nullopt;
  if (c.isExactConstant()) {
    if (c.rem() < lo || c.rem() > hi)
      return std::nullopt;
    return std::make_pair(c.rem(), c.rem());
  }
  const Integer first = lo + modulo(c.rem() - lo, c.mod());
  const Integer last = hi - modulo(hi - c.rem(), c.mod());
  if (first > last)
    return std::nullopt;
  return std::make_pair(first, last);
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

} // namespace

Congruence Congruence::fromIntegers(Integer mod, Integer rem) {
  Congruence result;
  result.mod_ = abs(mod);
  result.rem_ = mod == 0 ? rem : modulo(rem, result.mod_);
  return result;
}
Congruence Congruence::constant(const MachineInt &val) {
  if (val.fitsInt64())
    return constant(val.toInt64());
  if (val.isUnsigned() && val.fitsUInt64())
    return constant(Integer::unsignedValue(val.toUInt64()));
  return constant(val.toAPInt(), val.isSigned());
}
Congruence Congruence::constant(const llvm::APInt &val, bool isSigned) {
  return constant(isSigned ? integerFromAPIntSigned(val)
                           : integerFromAPIntUnsigned(val));
}
Congruence Congruence::create(uint64_t mod, int64_t rem) {
  return fromIntegers(Integer::unsignedValue(mod), Integer(rem));
}
bool Congruence::contains(const Integer &value) const {
  if (isBottom_)
    return false;
  return mod_ == 0 ? rem_ == value : modulo(value, mod_) == rem_;
}
bool Congruence::contains(int64_t value) const {
  return contains(Integer(value));
}
bool Congruence::leq(const Congruence &other) const {
  if (isBottom_ || other.isTop())
    return true;
  if (other.isBottom_)
    return false;
  if (other.mod_ == 0)
    return mod_ == 0 && rem_ == other.rem_;
  return mod_ % other.mod_ == 0 && modulo(rem_ - other.rem_, other.mod_) == 0;
}
Congruence Congruence::join(const Congruence &other) const {
  if (isBottom_)
    return other;
  if (other.isBottom_)
    return *this;
  return fromIntegers(gcd(gcd(mod_, other.mod_), rem_ - other.rem_), rem_);
}
Congruence Congruence::meet(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (isTop())
    return other;
  if (other.isTop())
    return *this;
  if (mod_ == 0)
    return leq(other) ? *this : bottom();
  if (other.mod_ == 0)
    return other.leq(*this) ? other : bottom();
  // Extended Euclid and CRT use unbounded coefficients, including the LCM.
  Integer a = mod_, b = other.mod_, x = 1, y = 0;
  while (b != 0) {
    Integer q = a / b;
    Integer remainder = a - q * b;
    Integer coefficient = x - q * y;
    a = b;
    b = remainder;
    x = y;
    y = coefficient;
  }
  Integer difference = other.rem_ - rem_;
  if (difference % a != 0)
    return bottom();
  return fromIntegers((mod_ / a) * other.mod_,
                      rem_ + (difference / a) * x * mod_);
}
Congruence Congruence::add(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  return fromIntegers(gcd(mod_, other.mod_), rem_ + other.rem_);
}
Congruence Congruence::sub(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  return fromIntegers(gcd(mod_, other.mod_), rem_ - other.rem_);
}
Congruence Congruence::mul(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  return fromIntegers(
      gcd(mod_ * other.mod_, gcd(mod_ * other.rem_, other.mod_ * rem_)),
      rem_ * other.rem_);
}
Congruence Congruence::scale(const Integer &factor) const {
  return isBottom_ ? bottom() : fromIntegers(mod_ * factor, rem_ * factor);
}
Congruence Congruence::preimageMultiply(const Integer &factor) const {
  if (isBottom_)
    return bottom();
  if (factor == 0)
    return contains(0) ? top() : bottom();
  if (mod_ == 0) {
    if (rem_ % factor != 0)
      return bottom();
    return fromIntegers(0, rem_ / factor);
  }
  Integer a = abs(factor), b = mod_, x = 1, y = 0;
  while (b != 0) {
    Integer q = a / b, r = a - q * b, c = x - q * y;
    a = b;
    b = r;
    x = y;
    y = c;
  }
  if (rem_ % a != 0)
    return bottom();
  if (factor < 0)
    x = -x;
  return fromIntegers(mod_ / a, x * (rem_ / a));
}
Congruence Congruence::divide(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (other.mod_ == 0 && other.rem_ == 0)
    return top();
  if (mod_ == 0 && rem_ == 0)
    return constant(0);
  if (other.mod_ != 0) {
    if (mod_ != 0)
      return top();
    const Integer magnitude = abs(rem_);
    // Large divisors give quotient zero. If the divisor progression has two
    // or more steps in [0, |numerator|], a quotient +/-1 also occurs.
    if (other.mod_ <= magnitude / 2)
      return top();
    Congruence result = constant(0);
    Integer positive = other.rem_ == 0 ? other.mod_ : other.rem_;
    for (; positive <= magnitude; positive = positive + other.mod_)
      result = result.join(fromIntegers(0, rem_ / positive));
    for (Integer negative = other.rem_ - other.mod_; -negative <= magnitude;
         negative = negative - other.mod_)
      result = result.join(fromIntegers(0, rem_ / negative));
    return result;
  }
  if (mod_ == 0)
    return fromIntegers(0, rem_ / other.rem_);
  // Exact divisibility avoids the extra residue class from truncating
  // negative and positive quotients towards zero.
  if (mod_ % other.rem_ != 0 || rem_ % other.rem_ != 0)
    return top();
  return fromIntegers(mod_ / other.rem_, rem_ / other.rem_);
}
Congruence Congruence::remainder(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (other.mod_ == 0 && other.rem_ == 0)
    return top();
  if (mod_ == 0 && rem_ == 0)
    return constant(0);
  if (other.mod_ != 0) {
    if (mod_ != 0)
      return fromIntegers(gcd(mod_, gcd(other.mod_, other.rem_)), rem_);
    const Integer magnitude = abs(rem_);
    // Two consecutive divisors in (|n|/2, |n|] force the gcd of the
    // progression. Otherwise at most eight finite divisors need inspection.
    if (other.mod_ <= magnitude / 4)
      return fromIntegers(gcd(other.mod_, other.rem_), rem_);
    Congruence result = *this;
    Integer positive = other.rem_ == 0 ? other.mod_ : other.rem_;
    for (; positive <= magnitude; positive = positive + other.mod_)
      result = result.join(fromIntegers(0, rem_ % positive));
    for (Integer negative = other.rem_ - other.mod_; -negative <= magnitude;
         negative = negative - other.mod_)
      result = result.join(fromIntegers(0, rem_ % negative));
    return result;
  }
  if (mod_ == 0)
    return fromIntegers(0, rem_ % other.rem_);
  if (mod_ % other.rem_ == 0 && rem_ % other.rem_ == 0)
    return constant(0);
  return fromIntegers(gcd(mod_, other.rem_), rem_);
}
Congruence Congruence::bitwise(unsigned opcode, const Congruence &other,
                               unsigned width) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!width || width > kMaxCongruenceBitWidth)
    return top();
  auto isBits = [width](const Congruence &value, bool allOnes) {
    if (value.mod_ != 0)
      return false;
    auto bits = value.rem_.bits(width);
    return allOnes ? bits.isAllOnes() : bits.isZero();
  };
  if (opcode == llvm::Instruction::And) {
    if (isBits(*this, false) || isBits(other, false))
      return constant(0);
    if (isBits(other, true))
      return *this;
    if (isBits(*this, true))
      return other;
  } else if (opcode == llvm::Instruction::Or) {
    if (isBits(other, false))
      return *this;
    if (isBits(*this, false))
      return other;
  } else if (opcode == llvm::Instruction::Xor) {
    if (isBits(other, false))
      return *this;
    if (isBits(*this, false))
      return other;
    const Integer intercept = width == 1 ? 1 : -1;
    if (isBits(other, true))
      return fromIntegers(mod_, intercept - rem_);
    if (isBits(*this, true))
      return fromIntegers(other.mod_, intercept - other.rem_);
  }
  unsigned leftKnown =
      mod_ == 0 ? width
                : std::min(width, mod_.bits(width + 1).countTrailingZeros());
  unsigned rightKnown =
      other.mod_ == 0
          ? width
          : std::min(width, other.mod_.bits(width + 1).countTrailingZeros());
  auto a = rem_.bits(width), b = other.rem_.bits(width);
  llvm::APInt residue(width, 0);
  unsigned count = 0;
  for (; count < width; ++count) {
    bool ak = count < leftKnown, bk = count < rightKnown, bit = false;
    if (opcode == llvm::Instruction::And) {
      if ((ak && !a[count]) || (bk && !b[count]))
        bit = false;
      else if (ak && bk)
        bit = true;
      else
        break;
    } else if (opcode == llvm::Instruction::Or) {
      if ((ak && a[count]) || (bk && b[count]))
        bit = true;
      else if (ak && bk)
        bit = false;
      else
        break;
    } else {
      if (!ak || !bk)
        break;
      bit = a[count] != b[count];
    }
    if (bit)
      residue.setBit(count);
  }
  if (count == width) {
    return width == 1 ? constant(residue.isZero() ? 0 : 1)
                      : constant(residue, /*isSigned=*/true);
  }
  return fromIntegers(Integer::powerOfTwo(count),
                      integerFromAPIntUnsigned(residue));
}
Congruence Congruence::ashr(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!other.isExactConstant() || other.rem_ < 0 ||
      other.rem_ >= Integer(kMaxCongruenceBitWidth))
    return top();
  const unsigned shift = static_cast<unsigned>(other.rem_.int64());
  if (shift == 0)
    return *this;
  Integer scale = Integer::powerOfTwo(shift);
  if (mod_ % scale != 0)
    return top();
  Integer residue = rem_ / scale;
  if (rem_ < 0 && rem_ % scale != 0)
    residue = residue - 1;
  return fromIntegers(mod_ / scale, residue);
}
Congruence Congruence::shl(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (mod_ == 0 && rem_ == 0)
    return constant(0);
  if (other.mod_ == 0) {
    if (other.rem_ < 0 || other.rem_ >= Integer(kMaxCongruenceBitWidth))
      return top();
    const unsigned shift = static_cast<unsigned>(other.rem_.int64());
    if (shift == 0)
      return *this;
    const Integer scale = Integer::powerOfTwo(shift);
    return fromIntegers(mod_ * scale, rem_ * scale);
  }
  // Bygde's closed-form formula for non-negative shifts s = a'*k + b' (k >= 0):
  // (aZ + b) << (a'Z + b') ⊆ (gcd(a, b*(2^{a'}-1)) * 2^{b'})Z + b * 2^{b'}.
  if (other.rem_ < 0 || other.rem_ >= Integer(kMaxCongruenceBitWidth))
    return top();
  const unsigned bPrime = static_cast<unsigned>(other.rem_.int64());
  const Integer twoBPrime = Integer::powerOfTwo(bPrime);
  if (rem_ == 0)
    return fromIntegers(mod_ * twoBPrime, 0);
  if (other.mod_ > Integer(kMaxCongruenceBitWidth))
    return fromIntegers(gcd(mod_, rem_) * twoBPrime, rem_ * twoBPrime);
  const unsigned aPrime = static_cast<unsigned>(other.mod_.int64());
  const Integer factor = Integer::powerOfTwo(aPrime) - 1;
  return fromIntegers(gcd(mod_, rem_ * factor) * twoBPrime, rem_ * twoBPrime);
}
Congruence Congruence::logicalShiftRight(unsigned amount,
                                         unsigned width) const {
  if (isBottom_)
    return bottom();
  if (!width || width > kMaxCongruenceBitWidth || amount >= width)
    return top();
  if (amount == 0)
    return *this;
  if (mod_ == 0) {
    auto bits = rem_.bits(width).lshr(amount);
    return width == 1 ? constant(bits.isZero() ? 0 : 1)
                      : constant(bits, /*isSigned=*/true);
  }
  // Unsigned reinterpretation may add 2^width to negative values. Reduce
  // modulo that translation before taking the quotient by 2^amount.
  const Integer modulus =
      gcd(mod_, width <= 64 ? cachedPowerOfTwoSmall(width)
                            : Integer::powerOfTwo(width));
  const Integer divisor =
      amount <= 64 ? cachedPowerOfTwoSmall(amount) : Integer::powerOfTwo(amount);
  if (modulus % divisor != 0)
    return top();
  return fromIntegers(modulus / divisor, modulo(rem_, modulus) / divisor);
}

Congruence Congruence::shift(unsigned opcode, const Congruence &amount,
                             unsigned width, bool noSignedWrap) const {
  if (isBottom_ || amount.isBottom_)
    return bottom();
  if (!width || width > kMaxCongruenceBitWidth)
    return top();
  if (width > 64) {
    if (amount.isExactConstant()) {
      if (amount.rem_ < 0 || amount.rem_ >= Integer(width))
        return top();
      const unsigned count = static_cast<unsigned>(amount.rem_.int64());
      if (count == 0)
        return *this;
      if (opcode == llvm::Instruction::LShr)
        return logicalShiftRight(count, width);
      if (opcode == llvm::Instruction::AShr)
        return ashr(amount);
      return shl(amount).wrapToBitWidth(width, noSignedWrap);
    }
    if (opcode == llvm::Instruction::Shl)
      return shl(amount).wrapToBitWidth(width, noSignedWrap);
    return top();
  }
  Congruence result = bottom();
  // There are at most 64 defined shift counts, even if the abstract count is
  // non-singleton. Join only defined results, matching ConstantRange transfer.
  for (unsigned count = 0; count < width; ++count) {
    if (!amount.contains(count))
      continue;
    Congruence shifted;
    if (count == 0)
      shifted = *this;
    else if (opcode == llvm::Instruction::LShr)
      shifted = logicalShiftRight(count, width);
    else if (opcode == llvm::Instruction::AShr)
      shifted = ashr(constant(count));
    else
      shifted = shl(constant(count)).wrapToBitWidth(width, noSignedWrap);
    result = result.join(shifted);
    if (result.isTop())
      break;
  }
  return result.isBottom() ? top() : result;
}

Congruence Congruence::toUnsigned(unsigned width) const {
  if (isBottom_)
    return bottom();
  if (!width || width > kMaxCongruenceBitWidth)
    return top();
  if (mod_ == 0)
    return constant(integerFromAPIntUnsigned(rem_.bits(width)));
  if (width == 1) {
    const bool has0 = contains(0);
    const bool has1 = contains(1);
    if (has0 && !has1)
      return constant(0);
    if (!has0 && has1)
      return constant(1);
    return top();
  }
  const Integer &twoWRef = cachedPowerOfTwoSmall(width);
  const Integer twoWStorage = width <= 64 ? Integer() : Integer::powerOfTwo(width);
  const Integer &twoW = width <= 64 ? twoWRef : twoWStorage;
  const auto [minS, maxS] = signedRangeBounds(width);
  const auto pos = feasibleRangeIn(*this, Integer(0), maxS);
  const auto neg = feasibleRangeIn(*this, minS, Integer(-1));
  if (!pos && !neg)
    return top();
  if (pos && !neg) {
    if (pos->first == pos->second)
      return constant(pos->first);
    return *this;
  }
  if (!pos && neg) {
    if (neg->first == neg->second)
      return constant(neg->first + twoW);
    return fromIntegers(mod_, rem_ + twoW);
  }
  if (pos->first == pos->second && neg->first == neg->second)
    return constant(pos->first).join(constant(neg->first + twoW));
  return fromIntegers(gcd(mod_, twoW), rem_);
}

Congruence Congruence::unsignedDivide(const Congruence &other,
                                      unsigned width) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!width || width > kMaxCongruenceBitWidth)
    return top();
  const auto [minS, maxS] = signedRangeBounds(width);
  Congruence lhs = *this;
  Congruence rhs = other;
  if (lhs.mod_ != 0) {
    const auto values = feasibleRangeIn(lhs, minS, maxS);
    if (!values)
      return top();
    if (values->first == values->second)
      lhs = constant(values->first);
  }
  if (rhs.mod_ != 0) {
    const auto values = feasibleRangeIn(rhs, minS, maxS);
    if (!values)
      return top();
    if (values->first == values->second)
      rhs = constant(values->first);
  }
  if (rhs.mod_ != 0)
    return lhs.mod_ == 0 && lhs.rem_ == 0 ? constant(0) : top();
  const auto divisor = rhs.rem_.bits(width);
  if (divisor.isZero())
    return top();
  if (divisor.isOne())
    return lhs;
  if (lhs.mod_ == 0) {
    auto quotient = lhs.rem_.bits(width).udiv(divisor);
    return width == 1 ? constant(quotient.isZero() ? 0 : 1)
                      : constant(quotient, /*isSigned=*/true);
  }
  if (divisor.isPowerOf2())
    return lhs.logicalShiftRight(divisor.logBase2(), width);
  // General non-zero constant divisor d > 1:
  const Integer d = integerFromAPIntUnsigned(divisor);
  if (lhs.mod_ % d == 0) {
    // Partition signed representatives into non-negative [0, 2^{w-1}-1] and
    // negative [-2^{w-1}, -1] (shifted by +2^w into unsigned [2^{w-1}, 2^w-1]).
    // Since d >= 2, all quotients lie in [0, 2^{w-1}-1] so signed == unsigned.
    const Integer half = Integer::powerOfTwo(width - 1);
    const Integer twoW = Integer::powerOfTwo(width);
    const auto pos = feasibleRangeIn(lhs, Integer(0), half - 1);
    const auto neg = feasibleRangeIn(lhs, -half, Integer(-1));
    Congruence result = bottom();
    if (pos)
      result = result.join(fromIntegers(lhs.mod_ / d, lhs.rem_ / d));
    if (neg) {
      const Integer rNeg = modulo(lhs.rem_ + twoW, lhs.mod_);
      result = result.join(fromIntegers(lhs.mod_ / d, rNeg / d));
    }
    if (!result.isBottom())
      return result;
  }
  // Exact unsigned canonical quotient when d divides the wrapped unsigned mod.
  const Congruence uLhs = lhs.toUnsigned(width);
  if (uLhs.mod_ == 0) {
    auto quotient = uLhs.rem_.bits(width).udiv(divisor);
    return width == 1 ? constant(quotient.isZero() ? 0 : 1)
                      : constant(quotient, /*isSigned=*/true);
  }
  if (uLhs.mod_ % d == 0)
    return fromIntegers(uLhs.mod_ / d, uLhs.rem_ / d);
  // Small finite enumeration when at most 4 values of lhs lie in signed range.
  const auto values = feasibleRangeIn(lhs, minS, maxS);
  if (values && (values->second - values->first) / lhs.mod_ <= Integer(3)) {
    Congruence result = bottom();
    for (Integer v = values->first; v <= values->second; v = v + lhs.mod_) {
      auto quotient = v.bits(width).udiv(divisor);
      result = result.join(width == 1 ? constant(quotient.isZero() ? 0 : 1)
                                      : constant(quotient, /*isSigned=*/true));
    }
    return result.isBottom() ? top() : result;
  }
  return top();
}

Congruence Congruence::unsignedRemainder(const Congruence &other,
                                         unsigned width) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!width || width > kMaxCongruenceBitWidth)
    return top();
  const auto [minS, maxS] = signedRangeBounds(width);
  Congruence lhs = *this;
  Congruence rhs = other;
  if (lhs.mod_ != 0) {
    const auto values = feasibleRangeIn(lhs, minS, maxS);
    if (!values)
      return top();
    if (values->first == values->second)
      lhs = constant(values->first);
  }
  if (rhs.mod_ != 0) {
    const auto values = feasibleRangeIn(rhs, minS, maxS);
    if (!values)
      return top();
    if (values->first == values->second)
      rhs = constant(values->first);
  }
  if (rhs.mod_ != 0) {
    const auto uLhs = lhs.toUnsigned(width);
    return uLhs.remainder(rhs.wrapToBitWidth(width, false))
        .wrapToBitWidth(width, false);
  }
  const auto divisorBits = rhs.rem_.bits(width);
  if (divisorBits.isZero())
    return top();
  if (lhs.mod_ == 0) {
    auto result = lhs.rem_.bits(width).urem(divisorBits);
    return width == 1 ? constant(result.isZero() ? 0 : 1)
                      : constant(result, /*isSigned=*/true);
  }
  const Integer divisor = integerFromAPIntUnsigned(divisorBits);
  const Congruence unsignedValue = lhs.wrapToBitWidth(width, false);
  if (unsignedValue.mod_ % divisor == 0)
    return fromIntegers(0, modulo(unsignedValue.rem_, divisor))
        .wrapToBitWidth(width);
  return unsignedValue.remainder(fromIntegers(0, divisor))
      .wrapToBitWidth(width);
}

Congruence Congruence::wrapToBitWidth(unsigned w, bool noSignedWrap,
                                      bool noUnsignedWrap) const {
  if (isBottom_)
    return bottom();
  if (!w || w > kMaxCongruenceBitWidth)
    return top();
  if (mod_ == 1)
    return *this;
  if (mod_ == 0) {
    if (w <= 64 && rem_.fitsInt64()) {
      const int64_t r = rem_.int64();
      if (w == 1)
        return constant((static_cast<uint64_t>(r) & 1u) ? 1 : 0);
      if (w == 64)
        return *this;
      const uint64_t mask = (uint64_t{1} << w) - 1;
      return constant(llvm::SignExtend64(static_cast<uint64_t>(r) & mask, w));
    }
    auto bits = rem_.bits(w);
    return w == 1 ? constant(bits.isZero() ? 0 : 1)
                  : constant(bits, /*isSigned=*/true);
  }
  if (!noSignedWrap && !noUnsignedWrap && w <= 64 && mod_.fitsInt64()) {
    const uint64_t m = static_cast<uint64_t>(mod_.int64());
    const unsigned tz = llvm::countTrailingZeros(m);
    const unsigned k = std::min(tz, w);
    if (k == 0)
      return top();
    if (k < w && k < 63) {
      const int64_t newMod = int64_t{1} << k;
      if (rem_.fitsInt64()) {
        int64_t newRem = rem_.int64() % newMod;
        if (newRem < 0)
          newRem += newMod;
        return create(static_cast<uint64_t>(newMod), newRem);
      }
      return fromIntegers(Integer(newMod), rem_);
    }
    if (k == w && rem_.fitsInt64()) {
      // w < 64 here since m <= INT64_MAX implies tz <= 62 < 64.
      const uint64_t u =
          static_cast<uint64_t>(rem_.int64()) & ((uint64_t{1} << w) - 1);
      return w == 1 ? constant(u ? 1 : 0)
                    : constant(llvm::SignExtend64(u, w));
    }
  }
  const auto [minS, maxS] = signedRangeBounds(w);
  if (noSignedWrap && w > 1) {
    // Machine-width bounds keep native transfers from growing coefficients
    // exponentially (e.g. repeated nsw squaring). At most one representative
    // can survive once the modulus exceeds the size of the machine range.
    const auto feasible = feasibleRangeIn(*this, minS, maxS);
    if (!feasible)
      return top();
    if (feasible->first == feasible->second)
      return constant(feasible->first);
    return *this;
  }
  if (noUnsignedWrap && w > 1) {
    const Integer &twoW =
        w <= 64 ? cachedPowerOfTwoSmall(w) : Integer::powerOfTwo(w);
    const auto feasible = feasibleRangeIn(*this, Integer(0), twoW - 1);
    if (!feasible)
      return top();
    if (feasible->first == feasible->second)
      return constant(feasible->first.bits(w), /*isSigned=*/true);
    if (feasible->second <= maxS)
      return *this;
    if (feasible->first > maxS)
      return fromIntegers(mod_, rem_ - twoW);
  }
  const Integer &twoW =
      w <= 64 ? cachedPowerOfTwoSmall(w) : Integer::powerOfTwo(w);
  const auto wrapped = fromIntegers(gcd(mod_, twoW), rem_);
  const auto represented = feasibleRangeIn(wrapped, minS, maxS);
  if (represented && represented->first == represented->second)
    return constant(represented->first);
  return wrapped;
}
Interval Congruence::refineInterval(const Interval &iv) const {
  if (isBottom_ || iv.isBottom())
    return Interval::bottom();
  if (mod_ == 1)
    return iv;
  if (mod_ == 0) {
    if (!rem_.fitsInt64()) {
      if ((iv.lo && rem_ < Integer(*iv.lo)) ||
          (iv.hi && rem_ > Integer(*iv.hi)))
        return Interval::bottom();
      return iv;
    }
    return iv.intersect(Interval::point(rem_.int64()));
  }
  std::optional<int64_t> lo = iv.lo, hi = iv.hi;
  if (mod_.fitsInt64() && rem_.fitsInt64()) {
    const __int128 m = mod_.int64();
    const __int128 r = rem_.int64();
    if (lo) {
      __int128 remLo = static_cast<__int128>(*lo) % m;
      if (remLo < 0)
        remLo += m;
      const __int128 delta = (r >= remLo) ? (r - remLo) : (m - (remLo - r));
      const __int128 n = static_cast<__int128>(*lo) + delta;
      if (n > std::numeric_limits<int64_t>::max()) {
        if (hi && n > *hi)
          return Interval::bottom();
      } else {
        lo = static_cast<int64_t>(n);
      }
    }
    if (hi) {
      __int128 remHi = static_cast<__int128>(*hi) % m;
      if (remHi < 0)
        remHi += m;
      const __int128 delta = (remHi >= r) ? (remHi - r) : (m - (r - remHi));
      const __int128 n = static_cast<__int128>(*hi) - delta;
      if (n < std::numeric_limits<int64_t>::min()) {
        if (lo && n < *lo)
          return Interval::bottom();
      } else {
        hi = static_cast<int64_t>(n);
      }
    }
    if (lo && hi && *lo > *hi)
      return Interval::bottom();
    return {lo, hi, false};
  }
  if (lo) {
    Integer n = Integer(*lo) + modulo(rem_ - Integer(*lo), mod_);
    if (!n.fitsInt64()) {
      if (hi && n > Integer(*hi))
        return Interval::bottom();
    } else
      lo = n.int64();
  }
  if (hi) {
    Integer n = Integer(*hi) - modulo(Integer(*hi) - rem_, mod_);
    if (!n.fitsInt64()) {
      if (lo && n < Integer(*lo))
        return Interval::bottom();
    } else
      hi = n.int64();
  }
  if (lo && hi && *lo > *hi)
    return Interval::bottom();
  return {lo, hi, false};
}

namespace {

Congruence queryScalar(const CongruenceState &state, const llvm::Value *V) {
  if (!V)
    return Congruence::top();
  if (state.isBottom())
    return Congruence::bottom();
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    const unsigned w = C->getBitWidth();
    if (w > kMaxCongruenceBitWidth)
      return Congruence::top();
    if (w == 1)
      return Congruence::constant(C->isZero() ? 0 : 1);
    if (w <= 64)
      return Congruence::constant(C->getSExtValue());
    return Congruence::constant(C->getValue(), /*isSigned=*/true);
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return Congruence::constant(0);
  }
  return state.get(V);
}

Congruence resolveAlignment(const CongruenceState &state, const llvm::Value *V,
                            const llvm::DataLayout *dl) {
  if (!V || !V->getType()->isPointerTy())
    return Congruence::top();
  if (state.isBottom())
    return Congruence::bottom();
  Congruence stored = state.getPtrAlignment(V);
  if (!stored.isTop())
    return stored;
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return Congruence::constant(0);
  }
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    if (dl) {
      llvm::Align align = GV->getAlign().valueOrOne();
      if (!GV->getAlign() && GV->getValueType()->isSized())
        align = dl->getABITypeAlign(GV->getValueType());
      if (align.value() > 1)
        return Congruence::create(align.value(), 0);
    }
  }
  return Congruence::top();
}

Congruence computeGepAlignDelta(const llvm::GEPOperator &GEP,
                                const llvm::DataLayout &DL,
                                const CongruenceState &state) {
  Congruence total = Congruence::constant(0);
  const unsigned indexWidth =
      DL.getIndexSizeInBits(GEP.getPointerAddressSpace());
  if (indexWidth > 64)
    return Congruence::top();
  auto indexValue = [&](const llvm::Value *value) {
    auto c = queryScalar(state, value);
    if (value->getType()->isIntegerTy(1)) {
      // GEP sign-extends indices; the scalar domain stores i1 as 0/1.
      if (c.isConstant())
        c = Congruence::constant(c.constantValue() ? -1 : 0);
      else
        c = Congruence::top();
    }
    return c.wrapToBitWidth(indexWidth, false);
  };
  llvm::Type *curTy = GEP.getSourceElementType();
  for (unsigned idxPos = 0, idxEnd = GEP.getNumIndices(); idxPos < idxEnd;
       ++idxPos) {
    const llvm::Value *idxVal = GEP.getOperand(1 + idxPos);
    if (idxPos == 0) {
      if (!curTy || !curTy->isSized())
        return Congruence::top();
      const auto ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() ||
          ts.getFixedSize() > std::numeric_limits<int64_t>::max())
        return Congruence::top();
      total = total.add(indexValue(idxVal).mul(
          Congruence::constant(static_cast<int64_t>(ts.getFixedSize()))));
      continue;
    }
    if (auto *ST = llvm::dyn_cast<llvm::StructType>(curTy)) {
      auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal);
      if (!CI || !ST->isSized())
        return Congruence::top();
      const unsigned fi = static_cast<unsigned>(CI->getZExtValue());
      if (fi >= ST->getNumElements())
        return Congruence::top();
      const uint64_t off = DL.getStructLayout(ST)->getElementOffset(fi);
      if (off > std::numeric_limits<int64_t>::max())
        return Congruence::top();
      total = total.add(Congruence::constant(static_cast<int64_t>(off)));
      curTy = ST->getElementType(fi);
    } else if (auto *AT = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
      curTy = AT->getElementType();
      if (!curTy || !curTy->isSized())
        return Congruence::top();
      const auto ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() ||
          ts.getFixedSize() > std::numeric_limits<int64_t>::max())
        return Congruence::top();
      total = total.add(indexValue(idxVal).mul(
          Congruence::constant(static_cast<int64_t>(ts.getFixedSize()))));
    } else {
      return Congruence::top();
    }
  }
  return total.wrapToBitWidth(indexWidth, false);
}

bool isKnownNonNegative(const CongruenceState &state, const llvm::Value *v) {
  if (!v || !v->getType()->isIntegerTy())
    return false;
  const unsigned w = v->getType()->getIntegerBitWidth();
  if (w == 1)
    return true;
  if (w <= 64) {
    const Interval iv = CongruenceDomain::queryInterval(state, v);
    if (iv.lo && *iv.lo >= 0)
      return true;
  } else {
    const Congruence c = queryScalar(state, v);
    if (c.isExactConstant() && c.rem() >= 0)
      return true;
  }
  if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(v))
    return zext->getDestTy()->getIntegerBitWidth() >
           zext->getSrcTy()->getIntegerBitWidth();
  if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(v)) {
    if (bo->getOpcode() == llvm::Instruction::And) {
      for (unsigned i = 0; i < 2; ++i)
        if (const auto *ci =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(i)))
          if (!ci->getValue().isNegative())
            return true;
    } else if (bo->getOpcode() == llvm::Instruction::LShr) {
      if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1)))
        if (ci->getValue().ugt(0))
          return true;
    }
  }
  return false;
}

void refineModularGuard(CongruenceState &out, const llvm::Value *expr,
                        const llvm::Value *rhsVal,
                        llvm::CmpInst::Predicate pred) {
  if (out.isBottom())
    return;
  if (pred != llvm::CmpInst::ICMP_EQ && pred != llvm::CmpInst::ICMP_NE)
    return;
  const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(expr);
  if (!bo || !bo->getType()->isIntegerTy())
    return;
  const unsigned w = bo->getType()->getIntegerBitWidth();
  if (!w || w > kMaxCongruenceBitWidth)
    return;
  const Congruence cR = queryScalar(out, rhsVal);
  if (cR.isBottom()) {
    out.setBottom(true);
    return;
  }

  auto meetScalar = [&](const llvm::Value *x, const Congruence &fact) {
    if (!x || out.isBottom())
      return;
    Congruence m = queryScalar(out, x).meet(fact);
    if (m.isBottom()) {
      out.setBottom(true);
      return;
    }
    if (!llvm::isa<llvm::Constant>(x))
      out.set(x, m);
  };

  if (bo->getOpcode() == llvm::Instruction::And) {
    auto tryMask = [&](const llvm::Value *xOp, const llvm::Value *maskOp) {
      if (out.isBottom())
        return;
      const Congruence cM = queryScalar(out, maskOp);
      if (!cM.isExactConstant())
        return;
      const llvm::APInt mBits = cM.rem().bits(w);
      if (!mBits.isMask())
        return;
      const unsigned k = mBits.countTrailingOnes();
      if (pred == llvm::CmpInst::ICMP_EQ) {
        if (cR.isExactConstant()) {
          const llvm::APInt rBits = cR.rem().bits(w);
          if (!(rBits & ~mBits).isZero()) {
            out.setBottom(true);
            return;
          }
          if (k == w) {
            meetScalar(xOp, w == 1 ? Congruence::constant(rBits.isZero() ? 0 : 1)
                                   : Congruence::constant(rBits, true));
          } else {
            meetScalar(xOp,
                       Congruence::fromModRem(Integer::powerOfTwo(k),
                                              integerFromAPIntUnsigned(rBits)));
          }
        } else if (!cR.isTop()) {
          meetScalar(xOp, Congruence::fromModRem(
                              gcd(Integer::powerOfTwo(k), cR.mod()), cR.rem()));
        }
      } else if (pred == llvm::CmpInst::ICMP_NE && k == 1 &&
                 cR.isExactConstant()) {
        const llvm::APInt rBits = cR.rem().bits(w);
        if (rBits.isZero())
          meetScalar(xOp, Congruence::create(2, 1));
        else if (rBits.isOne())
          meetScalar(xOp, Congruence::create(2, 0));
      }
    };
    tryMask(bo->getOperand(0), bo->getOperand(1));
    tryMask(bo->getOperand(1), bo->getOperand(0));
  } else if (bo->getOpcode() == llvm::Instruction::URem) {
    const llvm::Value *xOp = bo->getOperand(0);
    const Congruence cK = queryScalar(out, bo->getOperand(1));
    if (!cK.isExactConstant())
      return;
    const llvm::APInt kBits = cK.rem().bits(w);
    if (kBits.isZero())
      return;
    const Integer k = integerFromAPIntUnsigned(kBits);
    if (pred == llvm::CmpInst::ICMP_EQ) {
      if (cR.isExactConstant()) {
        const llvm::APInt rBits = cR.rem().bits(w);
        if (rBits.uge(kBits)) {
          out.setBottom(true);
          return;
        }
        const Integer r = integerFromAPIntUnsigned(rBits);
        const Integer effMod =
            (kBits.isPowerOf2() || isKnownNonNegative(out, xOp))
                ? k
                : gcd(k, Integer::powerOfTwo(w));
        meetScalar(xOp, Congruence::fromModRem(effMod, r));
      } else if (!cR.isTop()) {
        const Integer effMod =
            (kBits.isPowerOf2() || isKnownNonNegative(out, xOp))
                ? gcd(k, cR.mod())
                : gcd(gcd(k, Integer::powerOfTwo(w)), cR.mod());
        meetScalar(xOp, Congruence::fromModRem(effMod, cR.rem()));
      }
    } else if (pred == llvm::CmpInst::ICMP_NE && k == Integer(2) &&
               cR.isExactConstant()) {
      const llvm::APInt rBits = cR.rem().bits(w);
      if (rBits.isZero())
        meetScalar(xOp, Congruence::create(2, 1));
      else if (rBits.isOne())
        meetScalar(xOp, Congruence::create(2, 0));
    }
  } else if (bo->getOpcode() == llvm::Instruction::SRem) {
    const llvm::Value *xOp = bo->getOperand(0);
    const Congruence cK = queryScalar(out, bo->getOperand(1));
    if (!cK.isExactConstant())
      return;
    const llvm::APInt kBits = cK.rem().bits(w);
    if (kBits.isZero())
      return;
    const Integer k = (w == 1) ? Integer(kBits.isZero() ? 0 : 1)
                               : integerFromAPIntSigned(kBits);
    const Integer absK = abs(k);
    if (pred == llvm::CmpInst::ICMP_EQ) {
      if (cR.isExactConstant()) {
        const llvm::APInt rBits = cR.rem().bits(w);
        const Integer r = (w == 1) ? Integer(rBits.isZero() ? 0 : 1)
                                   : integerFromAPIntSigned(rBits);
        if (abs(r) >= absK) {
          out.setBottom(true);
          return;
        }
        // In C/LLVM srem, x = q * k + r holds in Z regardless of signs.
        meetScalar(xOp, Congruence::fromModRem(absK, r));
      } else if (!cR.isTop()) {
        meetScalar(xOp, Congruence::fromModRem(gcd(absK, cR.mod()), cR.rem()));
      }
    } else if (pred == llvm::CmpInst::ICMP_NE && absK == Integer(2) &&
               cR.isExactConstant()) {
      const llvm::APInt rBits = cR.rem().bits(w);
      if (rBits.isZero())
        meetScalar(xOp, Congruence::create(2, 1));
    }
  }
}

CongruenceState refineForPredicate(CongruenceState out,
                                   const llvm::ICmpInst &cmp, bool truthy,
                                   const llvm::DataLayout *dl = nullptr) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();
  if (lhs == rhs && !llvm::isa<llvm::UndefValue>(lhs) &&
      !llvm::isa<llvm::PoisonValue>(lhs)) {
    switch (pred) {
    case llvm::CmpInst::ICMP_NE:
    case llvm::CmpInst::ICMP_SLT:
    case llvm::CmpInst::ICMP_SGT:
    case llvm::CmpInst::ICMP_ULT:
    case llvm::CmpInst::ICMP_UGT:
      return CongruenceState(true);
    case llvm::CmpInst::ICMP_EQ:
    case llvm::CmpInst::ICMP_SLE:
    case llvm::CmpInst::ICMP_SGE:
    case llvm::CmpInst::ICMP_ULE:
    case llvm::CmpInst::ICMP_UGE:
      return out;
    default:
      break;
    }
  }
  if (lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy()) {
    if (pred == llvm::CmpInst::ICMP_EQ) {
      const Congruence aL = resolveAlignment(out, lhs, dl);
      const Congruence aR = resolveAlignment(out, rhs, dl);
      const Congruence m = aL.meet(aR);
      if (m.isBottom())
        return CongruenceState(true);
      if (!llvm::isa<llvm::Constant>(lhs))
        out.setPtrAlignment(lhs, m);
      if (!llvm::isa<llvm::Constant>(rhs) && !out.isBottom())
        out.setPtrAlignment(rhs, m);
    }
    return out;
  }
  if (lhs->getType()->isIntegerTy() &&
      lhs->getType()->getIntegerBitWidth() <= kMaxCongruenceBitWidth) {
    const Congruence cL = queryScalar(out, lhs);
    const Congruence cR = queryScalar(out, rhs);
    if (cL.isExactConstant() && cR.isExactConstant()) {
      const unsigned width = lhs->getType()->getIntegerBitWidth();
      return llvm::ICmpInst::compare(cL.rem().bits(width), cR.rem().bits(width),
                                     pred)
                 ? out
                 : CongruenceState(true);
    }
    if (pred == llvm::CmpInst::ICMP_EQ) {
      Congruence m = cL.meet(cR);
      if (m.isBottom())
        return CongruenceState(true);
      if (!llvm::isa<llvm::Constant>(lhs))
        out.set(lhs, m);
      if (!llvm::isa<llvm::Constant>(rhs) && !out.isBottom())
        out.set(rhs, m);
    }
    refineModularGuard(out, lhs, rhs, pred);
    refineModularGuard(out, rhs, lhs, pred);
  }
  return out;
}

CongruenceState refineForCondition(CongruenceState out, const llvm::Value *cond,
                                   bool truthy,
                                   const llvm::DataLayout *dl = nullptr,
                                   unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : CongruenceState(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy, dl);
    if (out.isBottom())
      return out;
    auto constraint =
        comparisonConstraint(*cmp, truthy, [&](const llvm::Value *v) {
          return CongruenceDomain::queryInterval(out, v);
        });
    if (constraint)
      CongruenceDomain::addConstraints(out, {*constraint});
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond);
             bo && bo->getType()->isIntegerTy(1) && depth < 8) {
    if (bo->getOpcode() == llvm::Instruction::And && truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), true, dl,
                               depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), true, dl,
                               depth + 1);
    } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), false, dl,
                               depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), false, dl,
                               depth + 1);
    } else if (bo->getOpcode() == llvm::Instruction::Xor) {
      auto isConstBool = [](const llvm::Value *v, bool val) {
        const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v);
        return ci && ci->getBitWidth() == 1 && (!ci->isZero()) == val;
      };
      if (isConstBool(bo->getOperand(1), true)) {
        out = refineForCondition(std::move(out), bo->getOperand(0), !truthy, dl,
                                 depth + 1);
      } else if (isConstBool(bo->getOperand(0), true)) {
        out = refineForCondition(std::move(out), bo->getOperand(1), !truthy, dl,
                                 depth + 1);
      } else if (isConstBool(bo->getOperand(1), false)) {
        out = refineForCondition(std::move(out), bo->getOperand(0), truthy, dl,
                                 depth + 1);
      } else if (isConstBool(bo->getOperand(0), false)) {
        out = refineForCondition(std::move(out), bo->getOperand(1), truthy, dl,
                                 depth + 1);
      }
    }
  }
  if (!out.isBottom() && cond->getType()->isIntegerTy(1)) {
    Congruence req =
        queryScalar(out, cond).meet(Congruence::constant(truthy ? 1 : 0));
    if (req.isBottom())
      return CongruenceState(true);
    if (!llvm::isa<llvm::Constant>(cond))
      out.set(cond, req);
  }
  return out;
}

} // namespace

const HeapRegionOracle *
CongruenceDomain::resolveOracle(const llvm::Module *M) const {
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

bool CongruenceDomain::leq(const State &a, const State &b) const {
  if (&a == &b || a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  if (!a.values_.sameBacking(b.values_)) {
    if (a.values().size() < b.values().size())
      return false;
    for (const auto &kv : b.values()) {
      if (!a.get(kv.first).leq(kv.second))
        return false;
    }
  }
  if (!a.ptrAligns_.sameBacking(b.ptrAligns_)) {
    if (a.ptrAligns().size() < b.ptrAligns().size())
      return false;
    for (const auto &kv : b.ptrAligns()) {
      if (!a.getPtrAlignment(kv.first).leq(kv.second))
        return false;
    }
  }
  return a.regionMemory_.sameBacking(b.regionMemory_) ||
         a.regionMemory().leq(b.regionMemory());
}

CongruenceState CongruenceDomain::join(const State &a, const State &b) const {
  if (&a == &b)
    return a;
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  if (a.values_.sameBacking(b.values_) &&
      a.ptrAligns_.sameBacking(b.ptrAligns_) &&
      a.regionMemory_.sameBacking(b.regionMemory_))
    return a;
  State r(false);
  if (a.values_.sameBacking(b.values_)) {
    r.values_ = a.values_;
  } else if (!a.values_.empty() && !b.values_.empty()) {
    const auto &av = a.values();
    const auto &bv = b.values();
    const auto &smallV = (av.size() <= bv.size()) ? av : bv;
    const auto &largeV = (av.size() <= bv.size()) ? bv : av;
    auto &rv = r.values_.write();
    rv.reserve(smallV.size());
    for (const auto &kv : smallV) {
      auto it = largeV.find(kv.first);
      if (it == largeV.end())
        continue;
      Congruence joined = kv.second.join(it->second);
      if (!joined.isTop())
        rv.try_emplace(kv.first, std::move(joined));
    }
    if (rv.empty())
      r.values_.clear();
  }
  if (a.ptrAligns_.sameBacking(b.ptrAligns_)) {
    r.ptrAligns_ = a.ptrAligns_;
  } else if (!a.ptrAligns_.empty() && !b.ptrAligns_.empty()) {
    const auto &ap = a.ptrAligns();
    const auto &bp = b.ptrAligns();
    const auto &smallP = (ap.size() <= bp.size()) ? ap : bp;
    const auto &largeP = (ap.size() <= bp.size()) ? bp : ap;
    auto &rp = r.ptrAligns_.write();
    rp.reserve(smallP.size());
    for (const auto &kv : smallP) {
      auto it = largeP.find(kv.first);
      if (it == largeP.end())
        continue;
      Congruence joined = kv.second.join(it->second);
      if (!joined.isTop())
        rp.try_emplace(kv.first, std::move(joined));
    }
    if (rp.empty())
      r.ptrAligns_.clear();
  }
  if (a.regionMemory_.sameBacking(b.regionMemory_)) {
    r.regionMemory_ = a.regionMemory_;
  } else if (!a.regionMemory_.empty() && !b.regionMemory_.empty()) {
    r.regionMemory_ = a.regionMemory_;
    r.regionMemory().joinWith(b.regionMemory());
  }
  return r;
}

CongruenceState CongruenceDomain::meet(const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  if (a.values_.sameBacking(b.values_) &&
      a.ptrAligns_.sameBacking(b.ptrAligns_) &&
      a.regionMemory_.sameBacking(b.regionMemory_))
    return a;
  State r = a;
  if (!a.values_.sameBacking(b.values_)) {
    if (a.values_.empty()) {
      r.values_ = b.values_;
    } else if (!b.values_.empty()) {
      for (const auto &kv : b.values()) {
        Congruence m = r.get(kv.first).meet(kv.second);
        if (m.isBottom())
          return bottom();
        r.set(kv.first, m);
      }
    }
  }
  if (!a.ptrAligns_.sameBacking(b.ptrAligns_)) {
    if (a.ptrAligns_.empty()) {
      r.ptrAligns_ = b.ptrAligns_;
    } else if (!b.ptrAligns_.empty()) {
      for (const auto &kv : b.ptrAligns()) {
        Congruence m = r.getPtrAlignment(kv.first).meet(kv.second);
        if (m.isBottom())
          return bottom();
        r.setPtrAlignment(kv.first, m);
      }
    }
  }
  if (!a.regionMemory_.sameBacking(b.regionMemory_)) {
    if (a.regionMemory_.empty()) {
      r.regionMemory_ = b.regionMemory_;
    } else if (!b.regionMemory_.empty()) {
      bool inconsistent = false;
      r.regionMemory().meetWithFn(
          b.regionMemory(), [&](const Congruence &left, const Congruence &right) {
            const auto value = left.meet(right);
            inconsistent |= value.isBottom();
            return value;
          });
      if (inconsistent)
        return bottom();
    }
  }
  return r;
}

CongruenceState CongruenceDomain::narrow(const State &prev,
                                         const State &next) const {
  if (prev.isBottom() || next.isBottom())
    return bottom();
  if (prev.values_.sameBacking(next.values_) &&
      prev.ptrAligns_.sameBacking(next.ptrAligns_) &&
      prev.regionMemory_.sameBacking(next.regionMemory_))
    return prev;
  State r = prev;
  if (!prev.values_.sameBacking(next.values_)) {
    if (prev.values_.empty()) {
      r.values_ = next.values_;
    } else if (!next.values_.empty()) {
      for (const auto &kv : next.values()) {
        Congruence n = r.get(kv.first).narrowDescending(kv.second);
        if (n.isBottom())
          return bottom();
        r.set(kv.first, n);
      }
    }
  }
  if (!prev.ptrAligns_.sameBacking(next.ptrAligns_)) {
    if (prev.ptrAligns_.empty()) {
      r.ptrAligns_ = next.ptrAligns_;
    } else if (!next.ptrAligns_.empty()) {
      for (const auto &kv : next.ptrAligns()) {
        Congruence n = r.getPtrAlignment(kv.first).narrowDescending(kv.second);
        if (n.isBottom())
          return bottom();
        r.setPtrAlignment(kv.first, n);
      }
    }
  }
  if (!prev.regionMemory_.sameBacking(next.regionMemory_)) {
    if (prev.regionMemory_.empty()) {
      r.regionMemory_ = next.regionMemory_;
    } else if (!next.regionMemory_.empty()) {
      bool inconsistent = false;
      r.regionMemory().narrowWithFn(
          next.regionMemory(),
          [&](const Congruence &left, const Congruence &right) {
            const auto value = left.narrowDescending(right);
            inconsistent |= value.isBottom();
            return value;
          });
      if (inconsistent)
        return bottom();
    }
  }
  return r;
}

CongruenceState CongruenceDomain::post(const Transition &t,
                                       const State &in) const {
  if (in.isBottom() || t.kind != TransitionKind::Edge || !t.source)
    return in;
  State out = in;
  const llvm::Function &F = *t.source->getParent();
  const llvm::Module *M = F.getParent();
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  auto havocNonConfined = [&]() {
    if (!O) {
      out.regionMemory().clear();
      return;
    }
    out.regionMemory().eraseIf([&](const RegionKey &k) {
      return !O->isStrictlyLocalTo(k.regionId, F);
    });
  };
  auto isHandledAtomicWrite = [&](const llvm::Instruction &I) -> bool {
    if (!O || !dl)
      return false;
    if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      llvm::Type *valTy = RMW->getValOperand()->getType();
      return valTy && valTy->isSized() &&
             !dl->getTypeStoreSize(valTy).isScalable();
    }
    if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      llvm::Type *valTy = CX->getNewValOperand()->getType();
      return valTy && valTy->isSized() &&
             !dl->getTypeStoreSize(valTy).isScalable();
    }
    return false;
  };

  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    const bool handledAtomic = isHandledAtomicWrite(I);
    if (!handledAtomic && needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.regionMemory().clear();
    }
    // SSA instructions execute again on loop backedges. Forget the old result
    // before processing calls, casts, and unsupported instructions.
    if (I.getType()->isIntegerTy())
      out.set(&I, Congruence::top());
    if (I.getType()->isPointerTy())
      out.setPtrAlignment(&I, Congruence::top());
    if (handledAtomic) {
      const llvm::Value *ptrOp = nullptr;
      llvm::Type *valTy = nullptr;
      if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
        ptrOp = RMW->getPointerOperand();
        valTy = RMW->getValOperand()->getType();
      } else {
        const auto *CX = llvm::cast<llvm::AtomicCmpXchgInst>(&I);
        ptrOp = CX->getPointerOperand();
        valTy = CX->getNewValOperand()->getType();
      }
      const uint64_t accessBytes = dl->getTypeStoreSize(valTy).getFixedSize();
      ResolvedAccess ra = O->resolveAccess(F, &I, ptrOp, accessBytes, valTy);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          !ra.targets.empty()) {
        out.regionMemory().havocRegions(ra.targets);
      } else if (ra.kind != AccessResolutionKind::NullOnly) {
        havocNonConfined();
      }
      continue;
    }
    if (I.getType()->isVoidTy()) {
      if (O && dl && llvm::isa<llvm::StoreInst>(&I)) {
        const auto *SI = llvm::cast<llvm::StoreInst>(&I);
        llvm::Type *valTy = SI->getValueOperand()->getType();
        const auto ts = dl->getTypeStoreSize(valTy);
        if (!ts.isScalable()) {
          ResolvedAccess ra = O->resolveAccess(F, &I, SI->getPointerOperand(),
                                               ts.getFixedSize(), valTy);
          recoverExactAccessOffsets(ra, SI->getPointerOperand(), O, dl);
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            if (!SI->isVolatile() && valTy->isIntegerTy() &&
                valTy->getIntegerBitWidth() <= kMaxCongruenceBitWidth) {
              out.regionMemory().store(ra.targets,
                                       queryScalar(out, SI->getValueOperand()));
            } else {
              out.regionMemory().havocRegions(ra.targets);
            }
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          }
        }
      } else if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        if (O && dl && !MSI->isVolatile()) {
          std::optional<uint64_t> setLen;
          if (const auto *CI =
                  llvm::dyn_cast<llvm::ConstantInt>(MSI->getLength())) {
            if (!CI->isNegative() && CI->getValue().getActiveBits() <= 63)
              setLen = CI->getZExtValue();
          } else {
            const Congruence lenC = queryScalar(out, MSI->getLength());
            if (lenC.isConstant() && lenC.constantValue() >= 0)
              setLen = static_cast<uint64_t>(lenC.constantValue());
          }
          ResolvedAccess ra = O->resolveAccess(
              F, &I, MSI->getRawDest(), setLen.value_or(0), nullptr);
          if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          } else if (ra.kind == AccessResolutionKind::ExactTargets &&
                     !ra.targets.empty()) {
            for (const RegionKey &rk : ra.targets)
              out.regionMemory().havocRegionId(rk.regionId);
            if (ra.targets.size() == 1 && ra.targets.front().isValid() &&
                ra.targets.front().offset == 0 && setLen) {
              const uint32_t rid = ra.targets.front().regionId;
              if (O->isSingleLiveObjectRegion(rid)) {
                if (auto objSz = O->getConstantObjectSizeBytes(rid);
                    objSz && *setLen >= *objSz) {
                  const Congruence bc = queryScalar(out, MSI->getValue());
                  if (bc.isConstant() && (bc.constantValue() & 0xff) == 0) {
                    out.regionMemory().setSmashed(rid, Congruence::constant(0),
                                                  0);
                  }
                }
              }
            }
          }
        } else if (O) {
          const CallModRefEffect eff = O->resolveModRef(*MSI);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty())
            out.regionMemory().havocRegions(eff.modifiedRegions);
        }
      } else if (const auto *MTI = llvm::dyn_cast<llvm::MemTransferInst>(&I)) {
        bool handled = false;
        if (O && dl && !MTI->isVolatile()) {
          std::optional<uint64_t> copyLen;
          if (const auto *CI =
                  llvm::dyn_cast<llvm::ConstantInt>(MTI->getLength())) {
            if (!CI->isNegative() && CI->getValue().getActiveBits() <= 63 &&
                !CI->isZero())
              copyLen = CI->getZExtValue();
          } else {
            const Congruence lenC = queryScalar(out, MTI->getLength());
            if (lenC.isConstant() && lenC.constantValue() > 0)
              copyLen = static_cast<uint64_t>(lenC.constantValue());
          }
          if (copyLen && *copyLen > 0) {
            const uint64_t N = *copyLen;
            ResolvedAccess dstRA =
                O->resolveAccess(F, &I, MTI->getRawDest(), N, nullptr);
            ResolvedAccess srcRA =
                O->resolveAccess(F, &I, MTI->getRawSource(), N, nullptr);
            recoverExactAccessOffsets(dstRA, MTI->getRawDest(), O, dl);
            recoverExactAccessOffsets(srcRA, MTI->getRawSource(), O, dl);
            if (dstRA.kind == AccessResolutionKind::ExactTargets &&
                srcRA.kind == AccessResolutionKind::ExactTargets &&
                dstRA.targets.size() == 1 && srcRA.targets.size() == 1) {
              const RegionKey &dstKey = dstRA.targets.front();
              const RegionKey &srcKey = srcRA.targets.front();
              if (dstKey.isValid() && srcKey.isValid() && dstKey.offset >= 0 &&
                  srcKey.offset >= 0) {
                const uint32_t dstRegion = dstKey.regionId;
                const int64_t dstOff = dstKey.offset;
                const uint32_t srcRegion = srcKey.regionId;
                const int64_t srcOff = srcKey.offset;
                const bool dstMustAlias = !dstKey.isSummary;
                const __int128 srcLo = srcOff;
                const __int128 srcHi = srcLo + static_cast<__int128>(N);

                std::vector<std::pair<RegionKey, Congruence>> snapped;
                for (const auto &entry : out.regionMemory().entries()) {
                  const RegionKey &k = entry.first;
                  if (k.regionId != srcRegion || k.isWholeObject())
                    continue;
                  const __int128 cLo = k.offset;
                  const __int128 cHi = cLo + static_cast<__int128>(k.size);
                  if (cLo >= srcLo && cHi <= srcHi) {
                    const Congruence v = out.regionMemory().lookup(k);
                    if (!v.isTop())
                      snapped.emplace_back(k, v);
                  }
                }
                const Congruence srcAnyWidth =
                    out.regionMemory().lookupSmashed(srcRegion, 0);

                std::vector<std::pair<RegionKey, Congruence>> dstWeak;
                if (!dstMustAlias) {
                  for (const auto &item : snapped) {
                    const __int128 newOff128 =
                        static_cast<__int128>(dstOff) +
                        (static_cast<__int128>(item.first.offset) - srcLo);
                    if (newOff128 < 0 ||
                        newOff128 > static_cast<__int128>(
                                        std::numeric_limits<int64_t>::max()))
                      continue;
                    RegionKey dk{dstRegion, static_cast<int64_t>(newOff128),
                                 item.first.size, true};
                    Congruence joined =
                        out.regionMemory().lookup(dk).join(item.second);
                    if (!joined.isTop())
                      dstWeak.emplace_back(dk, joined);
                  }
                }

                const RegionKey dstRange{dstRegion, dstOff, N, !dstMustAlias};
                out.regionMemory().havocRegions({dstRange});

                if (!srcAnyWidth.isTop() && dstMustAlias && dstOff == 0 &&
                    O->isSingleLiveObjectRegion(dstRegion)) {
                  if (auto objSz = O->getConstantObjectSizeBytes(dstRegion);
                      objSz && N >= *objSz) {
                    out.regionMemory().setSmashed(dstRegion, srcAnyWidth, 0);
                  }
                }

                if (dstMustAlias) {
                  for (const auto &item : snapped) {
                    const __int128 newOff128 =
                        static_cast<__int128>(dstOff) +
                        (static_cast<__int128>(item.first.offset) - srcLo);
                    if (newOff128 < 0 ||
                        newOff128 > static_cast<__int128>(
                                        std::numeric_limits<int64_t>::max()))
                      continue;
                    RegionKey dk{dstRegion, static_cast<int64_t>(newOff128),
                                 item.first.size, false};
                    out.regionMemory().strongUpdate(dk, item.second);
                  }
                } else {
                  for (const auto &item : dstWeak)
                    out.regionMemory().strongUpdate(item.first, item.second);
                }
                handled = true;
              }
            }
          }
        }
        if (!handled && O) {
          const CallModRefEffect eff = O->resolveModRef(*MTI);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty())
            out.regionMemory().havocRegions(eff.modifiedRegions);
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
                                   dl);
          if (out.isBottom())
            return out;
        } else if (O) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty())
            out.regionMemory().havocRegions(eff.modifiedRegions);
        }
      }
      continue;
    }

    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      uint64_t alignVal = AI->getAlign().value();
      // An explicit under-alignment is legal in LLVM IR. Do not strengthen it
      // to the type's ABI alignment.
      out.setPtrAlignment(AI, (alignVal > 1) ? Congruence::create(alignVal, 0)
                                             : Congruence::top());
    } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      Congruence ba = resolveAlignment(out, GEP->getPointerOperand(), dl);
      if (dl)
        ba = ba.add(computeGepAlignDelta(*llvm::cast<llvm::GEPOperator>(GEP),
                                         *dl, out));
      out.setPtrAlignment(&I, ba);
    } else if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
      if (BC->getType()->isPointerTy())
        out.setPtrAlignment(&I, resolveAlignment(out, BC->getOperand(0), dl));
    } else if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
      if (ASC->getType()->isPointerTy() && ASC->getSrcAddressSpace() == 0 &&
          ASC->getDestAddressSpace() == 0)
        out.setPtrAlignment(&I, resolveAlignment(out, ASC->getOperand(0), dl));
    } else if (const auto *I2P = llvm::dyn_cast<llvm::IntToPtrInst>(&I)) {
      if (I2P->getType()->isPointerTy() &&
          I2P->getOperand(0)->getType()->isIntegerTy()) {
        const unsigned srcW =
            I2P->getOperand(0)->getType()->getIntegerBitWidth();
        Congruence scalar = queryScalar(out, I2P->getOperand(0));
        if (dl) {
          const unsigned ptrWidth =
              dl->getPointerSizeInBits(I2P->getAddressSpace());
          if (srcW < ptrWidth)
            scalar = scalar.toUnsigned(srcW);
          else if (srcW > ptrWidth)
            scalar = scalar.wrapToBitWidth(ptrWidth, false);
        }
        out.setPtrAlignment(&I, scalar);
      }
    } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I);
               SI && SI->getType()->isPointerTy()) {
      if (SI->getType()->isPointerTy()) {
        Congruence cc = queryScalar(out, SI->getCondition());
        Congruence tp = resolveAlignment(out, SI->getTrueValue(), dl);
        Congruence fp = resolveAlignment(out, SI->getFalseValue(), dl);
        Congruence res = cc.isConstant() ? ((cc.constantValue() != 0) ? tp : fp)
                                         : tp.join(fp);
        out.setPtrAlignment(&I, res);
      }
    } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (O) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory)
          out.regionMemory().eraseIf([&](const RegionKey &k) {
            return !O->isStrictlyLocalTo(k.regionId, F);
          });
        else if (!eff.modifiedRegions.empty())
          out.regionMemory().havocRegions(eff.modifiedRegions);
        if (CB->getType()->isPointerTy() && eff.returnsFreshAllocation) {
          uint64_t alignBytes = CB->getRetAlign().valueOrOne().value();
          if (const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(
                  CB->getCalledOperand()
                      ? CB->getCalledOperand()->stripPointerCasts()
                      : nullptr)) {
            if ((callee->getName() == "aligned_alloc" ||
                 callee->getName() == "memalign") &&
                CB->arg_size() >= 1) {
              Congruence ac = queryScalar(out, CB->getArgOperand(0));
              if (ac.isConstant() && ac.constantValue() > 0 &&
                  llvm::isPowerOf2_64(
                      static_cast<uint64_t>(ac.constantValue())))
                alignBytes = std::max(
                    alignBytes, static_cast<uint64_t>(ac.constantValue()));
            }
          }
          out.setPtrAlignment(CB, Congruence::create(alignBytes, 0));
        } else if (CB->getType()->isPointerTy() && eff.returnsAliasToArg0 &&
                   !eff.returnsAliasSubpointer && CB->arg_size() >= 1) {
          out.setPtrAlignment(CB,
                              resolveAlignment(out, CB->getArgOperand(0), dl));
        } else if (CB->getType()->isIntegerTy() &&
                   CB->getType()->getIntegerBitWidth() <= 64 &&
                   eff.returnIntMin.has_value() &&
                   eff.returnIntMax.has_value() &&
                   *eff.returnIntMin == *eff.returnIntMax) {
          out.set(CB, Congruence::constant(*eff.returnIntMin));
        }
      }
      if (CB->getType()->isPointerTy()) {
        const auto alignment = CB->getRetAlign();
        if (alignment)
          out.setPtrAlignment(CB,
                              out.getPtrAlignment(CB).meet(
                                  Congruence::create(alignment->value(), 0)));
      }
    } else if (I.getType()->isIntegerTy() &&
               I.getType()->getIntegerBitWidth() <= kMaxCongruenceBitWidth) {
      const unsigned w = I.getType()->getIntegerBitWidth();
      Congruence c = Congruence::top();
      const auto *op0 = I.getNumOperands() >= 1 ? I.getOperand(0) : nullptr;
      const auto *op1 = I.getNumOperands() >= 2 ? I.getOperand(1) : nullptr;
      const bool allowNoWrap = wrapPolicy_ == WrapPolicy::AssumeNoUB;
      const bool nsw =
          allowNoWrap && llvm::isa<llvm::OverflowingBinaryOperator>(&I) &&
          llvm::cast<llvm::OverflowingBinaryOperator>(&I)->hasNoSignedWrap();
      const bool nuw =
          allowNoWrap && llvm::isa<llvm::OverflowingBinaryOperator>(&I) &&
          llvm::cast<llvm::OverflowingBinaryOperator>(&I)->hasNoUnsignedWrap();
      switch (I.getOpcode()) {
      case llvm::Instruction::Add: {
        const Congruence c0 = queryScalar(out, op0);
        const Congruence c1 = queryScalar(out, op1);
        c = c0.add(c1).wrapToBitWidth(w, nsw);
        if (nuw && w > 1) {
          const Congruence cNuw = c0.toUnsigned(w)
                                      .add(c1.toUnsigned(w))
                                      .wrapToBitWidth(w, false, true);
          const Congruence met = c.meet(cNuw);
          c = met.isBottom() ? Congruence::top() : met;
        }
        break;
      }
      case llvm::Instruction::Sub: {
        const Congruence c0 = queryScalar(out, op0);
        const Congruence c1 = queryScalar(out, op1);
        c = c0.sub(c1).wrapToBitWidth(w, nsw);
        if (nuw && w > 1) {
          const Congruence cNuw = c0.toUnsigned(w)
                                      .sub(c1.toUnsigned(w))
                                      .wrapToBitWidth(w, false, true);
          const Congruence met = c.meet(cNuw);
          c = met.isBottom() ? Congruence::top() : met;
        }
        break;
      }
      case llvm::Instruction::Mul: {
        const Congruence c0 = queryScalar(out, op0);
        const Congruence c1 = queryScalar(out, op1);
        c = c0.mul(c1).wrapToBitWidth(w, nsw);
        if (nuw && w > 1) {
          const Congruence cNuw = c0.toUnsigned(w)
                                      .mul(c1.toUnsigned(w))
                                      .wrapToBitWidth(w, false, true);
          const Congruence met = c.meet(cNuw);
          c = met.isBottom() ? Congruence::top() : met;
        }
        break;
      }
      case llvm::Instruction::Shl: {
        const Congruence c0 = queryScalar(out, op0);
        const Congruence c1 = queryScalar(out, op1);
        c = c0.shift(I.getOpcode(), c1, w, nsw);
        if (nuw && w > 1 && c1.isExactConstant() && c1.rem() >= 0 &&
            c1.rem() < Integer(w)) {
          const Congruence cNuw =
              c0.toUnsigned(w).shl(c1).wrapToBitWidth(w, false, true);
          const Congruence met = c.meet(cNuw);
          c = met.isBottom() ? Congruence::top() : met;
        }
        break;
      }
      case llvm::Instruction::SDiv:
      case llvm::Instruction::UDiv: {
        Congruence c0 = queryScalar(out, op0);
        Congruence c1 = queryScalar(out, op1);
        c = I.getOpcode() == llvm::Instruction::SDiv ? c0.divide(c1)
                                                     : c0.unsignedDivide(c1, w);
        if (c0.isExactConstant() && c1.isExactConstant()) {
          const llvm::APInt a = c0.rem().bits(w);
          const llvm::APInt b = c1.rem().bits(w);
          if (b.isZero()) {
            c = Congruence::top();
          } else if (I.getOpcode() == llvm::Instruction::UDiv) {
            const llvm::APInt q = a.udiv(b);
            c = w == 1 ? Congruence::constant(q.isZero() ? 0 : 1)
                       : Congruence::constant(q, /*isSigned=*/true);
          } else {
            if (a.isMinSignedValue() && b.isAllOnes()) {
              c = Congruence::top();
            } else {
              const llvm::APInt q = a.sdiv(b);
              c = w == 1 ? Congruence::constant(q.isZero() ? 0 : 1)
                         : Congruence::constant(q, /*isSigned=*/true);
            }
          }
        }
        break;
      }
      case llvm::Instruction::URem:
      case llvm::Instruction::SRem: {
        auto dividend = queryScalar(out, op0), divisor = queryScalar(out, op1);
        c = I.getOpcode() == llvm::Instruction::URem
                ? dividend.unsignedRemainder(divisor, w)
                : dividend.remainder(divisor);
        if (dividend.isExactConstant() && divisor.isExactConstant()) {
          const llvm::APInt a = dividend.rem().bits(w);
          const llvm::APInt b = divisor.rem().bits(w);
          if (b.isZero()) {
            c = Congruence::top();
          } else if (I.getOpcode() == llvm::Instruction::URem) {
            const llvm::APInt r = a.urem(b);
            c = w == 1 ? Congruence::constant(r.isZero() ? 0 : 1)
                       : Congruence::constant(r, /*isSigned=*/true);
          } else if (a.isMinSignedValue() && b.isAllOnes()) {
            c = Congruence::top();
          } else {
            const llvm::APInt r = a.srem(b);
            c = w == 1 ? Congruence::constant(r.isZero() ? 0 : 1)
                       : Congruence::constant(r, /*isSigned=*/true);
          }
        }
        break;
      }
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr:
        c = queryScalar(out, op0).shift(I.getOpcode(), queryScalar(out, op1),
                                        w);
        break;
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
        c = queryScalar(out, op0).bitwise(I.getOpcode(), queryScalar(out, op1),
                                          w);
        break;
      case llvm::Instruction::Trunc:
        c = queryScalar(out, op0).wrapToBitWidth(w, false);
        break;
      case llvm::Instruction::ZExt: {
        const unsigned srcW = op0->getType()->getIntegerBitWidth();
        c = queryScalar(out, op0).toUnsigned(srcW);
        break;
      }
      case llvm::Instruction::SExt: {
        const unsigned srcW = op0->getType()->getIntegerBitWidth();
        Congruence src = queryScalar(out, op0);
        if (srcW == 1) {
          const bool has0 = src.contains(0);
          const bool has1 = src.contains(1);
          if (has0 && !has1)
            c = Congruence::constant(0);
          else if (!has0 && has1)
            c = Congruence::constant(-1);
          else
            c = Congruence::top();
        } else if (src.isExactConstant()) {
          c = Congruence::constant(src.rem().bits(srcW).sext(w),
                                   /*isSigned=*/true);
        } else {
          c = src;
        }
        break;
      }
      case llvm::Instruction::BitCast:
        if (op0 && op0->getType()->isIntegerTy())
          c = queryScalar(out, op0);
        break;
      case llvm::Instruction::PtrToInt: {
        Congruence align = resolveAlignment(out, op0, dl);
        if (dl && op0 && op0->getType()->isPointerTy()) {
          const unsigned ptrWidth =
              dl->getPointerSizeInBits(op0->getType()->getPointerAddressSpace());
          if (ptrWidth < w)
            c = align.toUnsigned(ptrWidth);
          else
            c = align.wrapToBitWidth(w, false);
        } else {
          c = align.wrapToBitWidth(w, false);
        }
        break;
      }
      case llvm::Instruction::Load: {
        const auto *LI = llvm::cast<llvm::LoadInst>(&I);
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra =
                O->resolveAccess(F, &I, LI->getPointerOperand(),
                                 ts.getFixedSize(), LI->getType());
            recoverExactAccessOffsets(ra, LI->getPointerOperand(), O, dl);
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              c = out.regionMemory().load(ra.targets);
            }
          }
        }
        break;
      }
      case llvm::Instruction::Select: {
        Congruence cc = queryScalar(out, I.getOperand(0));
        Congruence tc = queryScalar(out, I.getOperand(1));
        Congruence fc = queryScalar(out, I.getOperand(2));
        if (cc.isConstant())
          c = (cc.constantValue() != 0) ? tc : fc;
        else
          c = tc.join(fc);
        break;
      }
      case llvm::Instruction::ICmp: {
        const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
        CongruenceState tSt = refineForPredicate(out, *Cmp, true, dl);
        CongruenceState fSt = refineForPredicate(out, *Cmp, false, dl);
        if (tSt.isBottom() && fSt.isBottom())
          return bottom();
        if (fSt.isBottom())
          c = Congruence::constant(1);
        else if (tSt.isBottom())
          c = Congruence::constant(0);
        break;
      }
      default:
        break;
      }
      if (op0 && op1) {
        auto left = queryScalar(out, op0), right = queryScalar(out, op1);
        if ((I.getOpcode() == llvm::Instruction::Add ||
             I.getOpcode() == llvm::Instruction::Sub) &&
            right.isExactConstant() && right.rem() == 0)
          c = left;
        if (I.getOpcode() == llvm::Instruction::Add && left.isExactConstant() &&
            left.rem() == 0)
          c = right;
        if (I.getOpcode() == llvm::Instruction::Mul) {
          if (right.isExactConstant() && right.rem() == 1)
            c = left;
          if (left.isExactConstant() && left.rem() == 1)
            c = right;
        }
      }
      if (op0 && op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
          !llvm::isa<llvm::PoisonValue>(op0)) {
        if (I.getOpcode() == llvm::Instruction::Xor ||
            I.getOpcode() == llvm::Instruction::Sub)
          c = Congruence::constant(0);
        else if (I.getOpcode() == llvm::Instruction::And ||
                 I.getOpcode() == llvm::Instruction::Or)
          c = queryScalar(out, op0);
      }
      if (I.isShift()) {
        auto amount = queryScalar(out, op1);
        if (amount.isExactConstant() &&
            (amount.rem() < 0 || amount.rem() >= Integer(w)))
          c = Congruence::top();
      }
      // The interval projection can discover a singleton even when the
      // congruence operand is not one (notably small-width nsw/nuw operations).
      // Only run on <= 64-bit operands/results so > 64-bit transfers are not
      // downgraded to Top.
      const bool operandsFit64 =
          (!op0 || !op0->getType()->isIntegerTy() ||
           op0->getType()->getIntegerBitWidth() <= 64) &&
          (!op1 || !op1->getType()->isIntegerTy() ||
           op1->getType()->getIntegerBitWidth() <= 64);
      if (w <= 64 && operandsFit64) {
        if (auto scalar = machine_integer::transfer(
                I,
                [&](const llvm::Value *v) {
                  return CongruenceDomain::queryInterval(out, v);
                },
                wrapPolicy_)) {
          if (scalar->isPoint())
            c = Congruence::constant(*scalar->lo);
          else if (op0 && queryScalar(out, op0).isConstant() &&
                   (!llvm::isa<llvm::BinaryOperator>(I) ||
                    (op1 && queryScalar(out, op1).isConstant())))
            c = Congruence::top();
        }
      }
      out.set(&I, c);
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
        out = refineForCondition(std::move(out), br->getCondition(), true, dl);
      } else if (br->getSuccessor(1) == t.target) {
        out = refineForCondition(std::move(out), br->getCondition(), false, dl);
      } else {
        return bottom();
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      if (cond && cond->getType()->isIntegerTy() &&
          cond->getType()->getIntegerBitWidth() <= kMaxCongruenceBitWidth &&
          !llvm::isa<llvm::Constant>(cond)) {
        const unsigned cw = cond->getType()->getIntegerBitWidth();
        Congruence matched = Congruence::bottom();
        const bool isDefault = (sw->getDefaultDest() == t.target);
        for (const auto &c : sw->cases()) {
          if (c.getCaseSuccessor() == t.target) {
            Congruence ci =
                cw == 1 ? Congruence::constant(c.getCaseValue()->isZero() ? 0
                                                                          : 1)
                        : Congruence::constant(c.getCaseValue()->getValue(),
                                               /*isSigned=*/true);
            matched = matched.isBottom() ? ci : matched.join(ci);
          }
        }
        if (!matched.isBottom() && !isDefault) {
          Congruence met = queryScalar(out, cond).meet(matched);
          if (met.isBottom())
            return bottom();
          out.set(cond, met);
        }
      }
    }
    if (out.isBottom())
      return out;
    if (t.target) {
      std::vector<std::pair<const llvm::PHINode *, Congruence>> valUps;
      std::vector<std::pair<const llvm::PHINode *, Congruence>> ptrUps;
      for (const llvm::Instruction &I : *t.target) {
        const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
        if (!phi)
          break;
        const int idx =
            phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
        const llvm::Value *inc =
            idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                     : nullptr;
        if (phi->getType()->isPointerTy())
          ptrUps.emplace_back(phi, resolveAlignment(out, inc, dl));
        else if (phi->getType()->isIntegerTy() &&
                 phi->getType()->getIntegerBitWidth() <= kMaxCongruenceBitWidth)
          valUps.emplace_back(phi, queryScalar(out, inc));
      }
      for (const auto &u : valUps)
        out.set(u.first, u.second);
      for (const auto &u : ptrUps)
        out.setPtrAlignment(u.first, u.second);
    }
  }
  return out;
}

CongruenceState CongruenceDomain::backwardPost(const Transition &t,
                                               const State &preInvariant,
                                               const State &postState) const {
  return BackwardTransfer<CongruenceDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

CongruenceState CongruenceDomain::postCall(const Transition &t,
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
  if (!callerState.ptrAligns().empty()) {
    auto &pp = projected.ptrAligns_.write();
    pp.reserve(callerState.ptrAligns().size() + t.callee->arg_size());
    for (const auto &kv : callerState.ptrAligns()) {
      if (!isFunctionLocalValue(caller, kv.first))
        pp.try_emplace(kv.first, kv.second);
    }
    if (pp.empty())
      projected.ptrAligns_.clear();
  }
  projected.regionMemory_ = callerState.regionMemory_;
  if (O && !projected.regionMemory_.empty()) {
    projected.regionMemory().eraseIf([&](const RegionKey &k) {
      return (caller && O->isStrictlyLocalTo(k.regionId, *caller)) ||
             O->isLocalAllocaOf(k.regionId, *t.callee);
    });
  }
  unsigned ai = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (ai >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(ai);
    if (formal.getType()->isPointerTy())
      projected.setPtrAlignment(&formal,
                                resolveAlignment(callerState, actual, dl));
    else if (formal.getType()->isIntegerTy() &&
             formal.getType()->getIntegerBitWidth() <= kMaxCongruenceBitWidth)
      projected.set(&formal, queryScalar(callerState, actual));
    ++ai;
  }
  return projected;
}

CongruenceState CongruenceDomain::postReturn(const Transition &t,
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
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  out.regionMemory_ = calleeSummary.regionMemory_;
  if (O)
    out.regionMemory().eraseIf([&](const RegionKey &key) {
      return (callee && O->isLocalAllocaOf(key.regionId, *callee)) ||
             (caller && O->isStrictlyLocalTo(key.regionId, *caller));
    });
  if (O && caller) {
    std::set<uint32_t> privateRegions;
    for (const auto &kv : callerState.regionMemory().entries())
      if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
        privateRegions.insert(kv.first.regionId);
    for (const auto &kv : callerState.regionMemory().smashedEntries())
      if (O->isStrictlyLocalTo(kv.first, *caller))
        privateRegions.insert(kv.first);
    for (uint32_t region : privateRegions)
      out.regionMemory().copyRegionFrom(callerState.regionMemory(), region);
  }
  if (t.call) {
    out.set(t.call, Congruence::top());
    out.setPtrAlignment(t.call, Congruence::top());
  }
  if (t.call && callee && t.call->getType()->isPointerTy()) {
    Congruence acc = Congruence::bottom();
    for (const llvm::BasicBlock &bb : *callee) {
      if (const auto *ret =
              llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
          ret && ret->getReturnValue())
        acc = acc.join(
            resolveAlignment(calleeSummary, ret->getReturnValue(), dl));
    }
    out.setPtrAlignment(t.call, acc.isBottom() ? Congruence::top() : acc);
  } else if (t.call && callee && !t.call->getType()->isVoidTy() &&
             t.call->getType()->isIntegerTy() &&
             t.call->getType()->getIntegerBitWidth() <=
                 kMaxCongruenceBitWidth) {
    Congruence acc = Congruence::bottom();
    for (const llvm::BasicBlock &bb : *callee) {
      if (const auto *ret =
              llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
          ret && ret->getNumOperands() > 0) {
        acc = acc.isBottom()
                  ? queryScalar(calleeSummary, ret->getReturnValue())
                  : acc.join(queryScalar(calleeSummary, ret->getReturnValue()));
      }
    }
    out.set(t.call, acc.isBottom() ? Congruence::top() : acc);
  }
  return out;
}

Congruence CongruenceDomain::queryCongruence(const State &state,
                                             const llvm::Value *v) {
  return queryScalar(state, v);
}

Congruence CongruenceDomain::queryPointerAlignment(
    const State &state, const llvm::Value *v, const HeapRegionOracle *oracle) {
  const llvm::DataLayout *dl = oracle ? &oracle->getDataLayout() : nullptr;
  return resolveAlignment(state, v, dl);
}

CongruenceState CongruenceDomain::assumeCondition(const State &in,
                                                  const llvm::Value *condition,
                                                  bool truthy) const {
  const llvm::DataLayout *dl = oracle_ ? &oracle_->getDataLayout() : nullptr;
  if (!dl) {
    if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition)) {
      if (const llvm::Module *M = I->getModule())
        dl = &M->getDataLayout();
    }
  }
  return refineForCondition(in, condition, truthy, dl);
}

void CongruenceState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  if (values_.empty() && ptrAligns_.empty()) {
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
    if (kv.second.isExactConstant())
      out << kv.second.rem();
    else
      out << kv.second.mod() << "Z + " << kv.second.rem();
    out << "\n";
  }
  for (const auto &kv : ptrAligns_.read()) {
    out << "  align(";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << ") : " << kv.second.mod() << "Z + " << kv.second.rem() << "\n";
  }
}

namespace {

struct ExtendedGcdResult {
  Integer g;
  Integer p;
  Integer q;
};

// Exact arbitrary-precision Extended Euclid: returns (g, p, q) with
// g = gcd(|a|, |b|) > 0 and p * a + q * b == g.
ExtendedGcdResult extendedGcd(const Integer &a, const Integer &b) {
  Integer oldR = abs(a), r = abs(b);
  Integer oldS = (a < 0) ? Integer(-1) : Integer(1), s = 0;
  Integer oldT = 0, t = (b < 0) ? Integer(-1) : Integer(1);
  while (r != 0) {
    Integer q = oldR / r;
    Integer nextR = oldR - q * r;
    oldR = std::move(r);
    r = std::move(nextR);
    Integer nextS = oldS - q * s;
    oldS = std::move(s);
    s = std::move(nextS);
    Integer nextT = oldT - q * t;
    oldT = std::move(t);
    t = std::move(nextT);
  }
  return {std::move(oldR), std::move(oldS), std::move(oldT)};
}

} // namespace

void CongruenceDomain::solveCoupledLinearCongruences(
    State &state, const std::vector<LinearConstraint> &constraints) {
  if (state.isBottom() || constraints.empty())
    return;

  constexpr std::size_t kMaxCoupledVars = 64;
  constexpr std::size_t kMaxCoupledRows = 64;

  struct RawEq {
    std::vector<std::pair<std::size_t, Integer>> terms;
    Integer rhs = 0; // sum_k coeff_k * x_k == rhs
  };
  std::vector<const llvm::Value *> realVars;
  std::unordered_map<const llvm::Value *, std::size_t> varToCol;
  std::vector<RawEq> rawEqs;

  // 1. Collect Equal constraints and substitute exact constants (mod == 0).
  for (const auto &constraint : constraints) {
    if (constraint.relation != LinearRelation::Equal)
      continue;
    RawEq eq;
    eq.rhs = -constraint.expression.constant;
    for (const auto &term : constraint.expression.terms) {
      if (term.second == 0)
        continue;
      const Congruence cur = queryScalar(state, term.first);
      if (cur.isBottom()) {
        state.setBottom(true);
        return;
      }
      if (cur.isExactConstant()) {
        eq.rhs = eq.rhs - term.second * cur.rem();
        continue;
      }
      auto [it, inserted] = varToCol.emplace(term.first, realVars.size());
      if (inserted) {
        if (realVars.size() >= kMaxCoupledVars)
          return; // Exceeds coupled solver budget; caller falls back cleanly.
        realVars.push_back(term.first);
      }
      eq.terms.emplace_back(it->second, term.second);
    }
    if (eq.terms.empty()) {
      if (eq.rhs != 0) {
        state.setBottom(true);
        return;
      }
      continue;
    }
    if (rawEqs.size() >= kMaxCoupledRows)
      return;
    rawEqs.push_back(std::move(eq));
  }

  if (rawEqs.empty() || realVars.empty())
    return;

  const std::size_t numRealVars = realVars.size();
  std::size_t totalCols = numRealVars;

  // 2. Augment with slack equations x_j - m_j * k_j == r_j for non-trivial
  //    unary congruences m_j > 1 when within the column/row budget.
  struct SlackEq {
    std::size_t varCol;
    std::size_t slackCol;
    Integer mod;
    Integer rem;
  };
  std::vector<SlackEq> slackEqs;
  for (std::size_t c = 0; c < numRealVars; ++c) {
    const Congruence cur = queryScalar(state, realVars[c]);
    if (cur.mod() > 1 && totalCols < kMaxCoupledVars &&
        rawEqs.size() + slackEqs.size() < kMaxCoupledRows) {
      slackEqs.push_back({c, totalCols++, cur.mod(), cur.rem()});
    }
  }

  const std::size_t numRows = rawEqs.size() + slackEqs.size();
  std::vector<std::vector<Integer>> mat(numRows,
                                        std::vector<Integer>(totalCols, 0));
  std::vector<Integer> rhs(numRows, 0);

  for (std::size_t r = 0; r < rawEqs.size(); ++r) {
    rhs[r] = rawEqs[r].rhs;
    for (const auto &entry : rawEqs[r].terms)
      mat[r][entry.first] = mat[r][entry.first] + entry.second;
  }
  for (std::size_t i = 0; i < slackEqs.size(); ++i) {
    const std::size_t r = rawEqs.size() + i;
    mat[r][slackEqs[i].varCol] = 1;
    mat[r][slackEqs[i].slackCol] = -slackEqs[i].mod;
    rhs[r] = slackEqs[i].rem;
  }

  // Divide a row by the GCD of its variable coefficients; returns false iff
  // the row proves an integer contradiction (0 == c != 0 or gcd ∤ rhs).
  auto normalizeRow = [&](std::size_t r) -> bool {
    Integer g = 0;
    for (std::size_t c = 0; c < totalCols; ++c) {
      if (mat[r][c] != 0) {
        g = (g == 0) ? abs(mat[r][c]) : gcd(g, mat[r][c]);
        if (g == 1)
          break;
      }
    }
    if (g == 0)
      return rhs[r] == 0;
    if (g > 1) {
      if (rhs[r] % g != 0)
        return false;
      for (std::size_t c = 0; c < totalCols; ++c)
        if (mat[r][c] != 0)
          mat[r][c] = mat[r][c] / g;
      rhs[r] = rhs[r] / g;
    }
    return true;
  };

  for (std::size_t r = 0; r < numRows; ++r) {
    if (!normalizeRow(r)) {
      state.setBottom(true);
      return;
    }
  }

  // 3. Exact integer Gaussian elimination using unimodular 2x2 Extended-Euclid
  //    row operations (det = +1, zero rational rounding, arbitrary precision).
  std::size_t pivotRow = 0;
  std::vector<std::size_t> pivotCols;
  pivotCols.reserve(numRows);

  for (std::size_t col = 0; col < totalCols && pivotRow < numRows; ++col) {
    std::size_t bestRow = numRows;
    for (std::size_t r = pivotRow; r < numRows; ++r) {
      if (mat[r][col] == 0)
        continue;
      if (bestRow == numRows || abs(mat[r][col]) < abs(mat[bestRow][col]))
        bestRow = r;
    }
    if (bestRow == numRows)
      continue;

    if (bestRow != pivotRow) {
      std::swap(mat[pivotRow], mat[bestRow]);
      std::swap(rhs[pivotRow], rhs[bestRow]);
    }
    if (mat[pivotRow][col] < 0) {
      for (std::size_t c = col; c < totalCols; ++c)
        mat[pivotRow][c] = -mat[pivotRow][c];
      rhs[pivotRow] = -rhs[pivotRow];
    }

    for (std::size_t r = pivotRow + 1; r < numRows; ++r) {
      if (mat[r][col] == 0)
        continue;
      const Integer a = mat[pivotRow][col];
      const Integer b = mat[r][col];
      if (b % a == 0) {
        const Integer q = b / a;
        for (std::size_t c = col; c < totalCols; ++c)
          mat[r][c] = mat[r][c] - q * mat[pivotRow][c];
        rhs[r] = rhs[r] - q * rhs[pivotRow];
      } else {
        const ExtendedGcdResult eg = extendedGcd(a, b);
        const Integer aDiv = a / eg.g;
        const Integer bDiv = b / eg.g;
        for (std::size_t c = col; c < totalCols; ++c) {
          const Integer pivVal = mat[pivotRow][c];
          const Integer rowVal = mat[r][c];
          mat[pivotRow][c] = eg.p * pivVal + eg.q * rowVal;
          mat[r][c] = -bDiv * pivVal + aDiv * rowVal;
        }
        const Integer pivRhs = rhs[pivotRow];
        const Integer rowRhs = rhs[r];
        rhs[pivotRow] = eg.p * pivRhs + eg.q * rowRhs;
        rhs[r] = -bDiv * pivRhs + aDiv * rowRhs;
      }
      if (!normalizeRow(pivotRow) || !normalizeRow(r)) {
        state.setBottom(true);
        return;
      }
      if (mat[pivotRow][col] < 0) {
        for (std::size_t c = col; c < totalCols; ++c)
          mat[pivotRow][c] = -mat[pivotRow][c];
        rhs[pivotRow] = -rhs[pivotRow];
      }
    }

    pivotCols.push_back(col);
    ++pivotRow;
  }

  for (std::size_t r = pivotRow; r < numRows; ++r) {
    if (rhs[r] != 0) {
      state.setBottom(true);
      return;
    }
  }

  const std::size_t rank = pivotRow;

  // 4. Upward exact elimination (back-elimination when pivot divides an entry
  //    above) so unit/exact-multiple pivots simplify all upper rows cleanly.
  for (std::size_t ri = rank; ri > 0; --ri) {
    const std::size_t r = ri - 1;
    const std::size_t pCol = pivotCols[r];
    const Integer piv = mat[r][pCol];
    if (piv == 0)
      continue;
    for (std::size_t u = 0; u < r; ++u) {
      if (mat[u][pCol] != 0 && mat[u][pCol] % piv == 0) {
        const Integer q = mat[u][pCol] / piv;
        for (std::size_t c = pCol; c < totalCols; ++c)
          mat[u][c] = mat[u][c] - q * mat[r][c];
        rhs[u] = rhs[u] - q * rhs[r];
        if (!normalizeRow(u)) {
          state.setBottom(true);
          return;
        }
      }
    }
  }

  // 5. Bottom-up back-substitution and modular congruence extraction across
  //    both real and slack variables.
  std::vector<Congruence> colCong(totalCols, Congruence::top());
  for (std::size_t c = 0; c < numRealVars; ++c)
    colCong[c] = queryScalar(state, realVars[c]);

  for (unsigned pass = 0; pass < 4; ++pass) {
    bool changed = false;
    for (std::size_t ri = rank; ri > 0; --ri) {
      const std::size_t r = ri - 1;
      std::vector<std::size_t> nzCols;
      for (std::size_t c = 0; c < totalCols; ++c)
        if (mat[r][c] != 0)
          nzCols.push_back(c);

      if (nzCols.empty()) {
        if (rhs[r] != 0) {
          state.setBottom(true);
          return;
        }
        continue;
      }

      if (nzCols.size() == 1) {
        const std::size_t c = nzCols[0];
        const Integer a = mat[r][c];
        if (rhs[r] % a != 0) {
          state.setBottom(true);
          return;
        }
        const Congruence met = colCong[c].meet(Congruence::constant(rhs[r] / a));
        if (met.isBottom()) {
          state.setBottom(true);
          return;
        }
        if (met != colCong[c]) {
          colCong[c] = met;
          changed = true;
        }
        continue;
      }

      for (const std::size_t p : nzCols) {
        Congruence target = Congruence::constant(rhs[r]);
        for (const std::size_t k : nzCols) {
          if (k == p)
            continue;
          target = target.sub(colCong[k].scale(mat[r][k]));
        }
        const Congruence met =
            colCong[p].meet(target.preimageMultiply(mat[r][p]));
        if (met.isBottom()) {
          state.setBottom(true);
          return;
        }
        if (met != colCong[p]) {
          colCong[p] = met;
          changed = true;
        }
      }
    }
    if (!changed)
      break;
  }

  // 6. Write refined congruences back to state for all real variables.
  for (std::size_t c = 0; c < numRealVars; ++c) {
    const llvm::Value *v = realVars[c];
    if (colCong[c].isBottom()) {
      state.setBottom(true);
      return;
    }
    if (!llvm::isa<llvm::Constant>(v) && colCong[c] != queryScalar(state, v))
      state.set(v, colCong[c]);
  }
}

void CongruenceDomain::addConstraints(
    State &state, const std::vector<LinearConstraint> &constraints) {
  if (state.isBottom() || constraints.empty())
    return;
  for (unsigned outer = 0; outer < 4; ++outer) {
    solveCoupledLinearCongruences(state, constraints);
    if (state.isBottom())
      return;
    for (unsigned cycle = 0; cycle < 8; ++cycle) {
      bool changed = false;
      for (const auto &constraint : constraints) {
        if (constraint.relation != LinearRelation::Equal)
          continue;
        if (constraint.expression.terms.empty() &&
            constraint.expression.constant != 0) {
          state.setBottom(true);
          return;
        }
        for (const auto &pivot : constraint.expression.terms) {
          if (pivot.second == 0)
            continue;
          Congruence rest =
              Congruence::constant(1).scale(constraint.expression.constant);
          for (const auto &term : constraint.expression.terms)
            if (term.first != pivot.first && term.second != 0)
              rest =
                  rest.add(queryScalar(state, term.first).scale(term.second));
          auto before = queryScalar(state, pivot.first);
          auto after =
              before.meet(rest.scale(-1).preimageMultiply(pivot.second));
          if (after.isBottom()) {
            state.setBottom(true);
            return;
          }
          if (after != before && !llvm::isa<llvm::Constant>(pivot.first)) {
            state.set(pivot.first, after);
            changed = true;
          }
        }
      }
      if (!changed)
        break;
    }
    bool linearChanged = false;
    if (!solveLinearConstraints(
            constraints,
            [&](const llvm::Value *v) { return queryInterval(state, v); },
            [&](const llvm::Value *v, const Interval &iv) {
              const Congruence before = queryScalar(state, v);
              refineInterval(state, v, iv);
              if (state.isBottom())
                return false;
              if (queryScalar(state, v) != before)
                linearChanged = true;
              return true;
            })) {
      state.setBottom(true);
      return;
    }
    if (!linearChanged)
      break;
  }
}

CongruenceState CongruenceDomain::forget(State s, const llvm::Value *v) const {
  if (s.isBottom() || !v)
    return s;
  s.set(v, Congruence::top());
  s.setPtrAlignment(v, Congruence::top());
  return s;
}

CongruenceState
CongruenceDomain::forget(State s,
                         const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom())
    return s;
  for (const llvm::Value *v : vars) {
    if (!v)
      continue;
    s.set(v, Congruence::top());
    s.setPtrAlignment(v, Congruence::top());
  }
  return s;
}

CongruenceState
CongruenceDomain::project(State s,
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
      s.set(v, Congruence::top());
  }
  if (!s.ptrAligns().empty()) {
    std::vector<const llvm::Value *> drop;
    for (const auto &kv : s.ptrAligns()) {
      if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
        drop.push_back(kv.first);
    }
    for (const llvm::Value *v : drop)
      s.setPtrAlignment(v, Congruence::top());
  }
  return s;
}

CongruenceState CongruenceDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;
  const State before = s;
  for (const auto &entry : names) {
    s.set(entry.first, Congruence::top());
    s.set(entry.second, Congruence::top());
    s.setPtrAlignment(entry.first, Congruence::top());
    s.setPtrAlignment(entry.second, Congruence::top());
  }
  for (const auto &entry : names) {
    const Congruence c = before.get(entry.first);
    if (!c.isTop())
      s.set(entry.second, c);
    const Congruence p = before.getPtrAlignment(entry.first);
    if (!p.isTop())
      s.setPtrAlignment(entry.second, p);
  }
  return s;
}

CongruenceState CongruenceDomain::expand(State s, const llvm::Value *var,
                                         const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s = forget(std::move(s), newVar);
  const Congruence c = s.get(var);
  if (!c.isTop())
    s.set(newVar, c);
  const Congruence p = s.getPtrAlignment(var);
  if (!p.isTop())
    s.setPtrAlignment(newVar, p);
  return s;
}

CongruenceState CongruenceDomain::minimize(State s) const {
  if (s.isBottom())
    return bottom();
  if (!s.values_.empty()) {
    auto &m = s.values_.write();
    domain_transform::pruneExplicitTop(
        m, [](const Congruence &c) { return c.isTop(); });
    if (m.empty())
      s.values_.clear();
  }
  if (!s.ptrAligns_.empty()) {
    auto &m = s.ptrAligns_.write();
    domain_transform::pruneExplicitTop(
        m, [](const Congruence &c) { return c.isTop(); });
    if (m.empty())
      s.ptrAligns_.clear();
  }
  return s;
}
