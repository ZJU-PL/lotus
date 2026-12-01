//===-- Verification/Sifa/Domain/CongruenceDomain.cpp ---------------------===//
//
// Implementation of the Congruence abstract domain (mZ + r).
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/Numeric/CongruenceDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/Domain/Primitives/LinearConstraints.h"
#include "Verification/Sifa/Domain/Primitives/MachineInteger.h"
#include "Verification/Sifa/Domain/Primitives/MemoryEffects.h"
#include "Verification/Sifa/HeapRegionOracle.h"

#include <algorithm>
#include <limits>
#include <set>

using namespace lotus::sifa;

namespace {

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
Congruence Congruence::create(uint64_t mod, int64_t rem) {
  return fromIntegers(Integer::unsignedValue(mod), Integer(rem));
}
bool Congruence::contains(int64_t value) const {
  if (isBottom_)
    return false;
  return mod_ == 0 ? rem_ == Integer(value)
                   : modulo(Integer(value), mod_) == rem_;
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
  if (!width || width > 64)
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
  uint64_t residue = 0;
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
      residue |= uint64_t{1} << count;
  }
  if (count == width) {
    llvm::APInt bits(width, residue);
    return constant(width == 1 ? static_cast<int64_t>(bits.getZExtValue())
                               : bits.getSExtValue());
  }
  return fromIntegers(Integer::powerOfTwo(count),
                      Integer::unsignedValue(residue));
}
Congruence Congruence::ashr(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!other.isConstant() || other.constantValue() < 0 ||
      other.constantValue() >= 64)
    return top();
  Integer scale = Integer::powerOfTwo(other.constantValue());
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
  if (!other.isConstant() || other.constantValue() < 0 ||
      other.constantValue() >= 64)
    return top();
  Integer scale = Integer::powerOfTwo(other.constantValue());
  return fromIntegers(mod_ * scale, rem_ * scale);
}
Congruence Congruence::logicalShiftRight(unsigned amount,
                                         unsigned width) const {
  if (isBottom_)
    return bottom();
  if (!width || width > 64 || amount >= width)
    return top();
  if (amount == 0)
    return *this;
  if (mod_ == 0) {
    auto bits = rem_.bits(width).lshr(amount);
    return constant(width == 1 ? static_cast<int64_t>(bits.getZExtValue())
                               : bits.getSExtValue());
  }
  // Unsigned reinterpretation may add 2^width to negative values. Reduce
  // modulo that translation before taking the quotient by 2^amount.
  const Integer modulus = gcd(mod_, Integer::powerOfTwo(width));
  const Integer divisor = Integer::powerOfTwo(amount);
  if (modulus % divisor != 0)
    return top();
  return fromIntegers(modulus / divisor, modulo(rem_, modulus) / divisor);
}

Congruence Congruence::shift(unsigned opcode, const Congruence &amount,
                             unsigned width, bool noSignedWrap) const {
  if (isBottom_ || amount.isBottom_)
    return bottom();
  if (!width || width > 64)
    return top();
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

Congruence Congruence::unsignedDivide(const Congruence &other,
                                      unsigned width) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!width || width > 64)
    return top();
  if (mod_ != 0) {
    const auto values = refineInterval(machine_integer::range(width));
    if (values.isBottom())
      return top();
    if (values.isPoint())
      return constant(*values.lo).unsignedDivide(other, width);
  }
  if (other.mod_ != 0) {
    const auto values = other.refineInterval(machine_integer::range(width));
    if (values.isBottom())
      return top();
    if (values.isPoint())
      return unsignedDivide(constant(*values.lo), width);
  }
  if (other.mod_ != 0)
    return mod_ == 0 && rem_ == 0 ? constant(0) : top();
  const auto divisor = other.rem_.bits(width);
  if (divisor.isZero())
    return top();
  if (divisor.isOne())
    return *this;
  if (mod_ == 0) {
    auto quotient = rem_.bits(width).udiv(divisor);
    return constant(width == 1 ? static_cast<int64_t>(quotient.getZExtValue())
                               : quotient.getSExtValue());
  }
  if (divisor.isPowerOf2())
    return logicalShiftRight(divisor.logBase2(), width);
  return top();
}

Congruence Congruence::unsignedRemainder(const Congruence &other,
                                         unsigned width) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!width || width > 64)
    return top();
  if (mod_ != 0) {
    const auto values = refineInterval(machine_integer::range(width));
    if (values.isBottom())
      return top();
    if (values.isPoint())
      return constant(*values.lo).unsignedRemainder(other, width);
  }
  if (other.mod_ != 0) {
    const auto values = other.refineInterval(machine_integer::range(width));
    if (values.isBottom())
      return top();
    if (values.isPoint())
      return unsignedRemainder(constant(*values.lo), width);
  }
  if (other.mod_ != 0) {
    const auto lhs = mod_ == 0
                         ? fromIntegers(0, Integer::unsignedValue(
                                               rem_.bits(width).getZExtValue()))
                         : wrapToBitWidth(width, false);
    return lhs.remainder(other.wrapToBitWidth(width, false))
        .wrapToBitWidth(width, false);
  }
  const auto divisorBits = other.rem_.bits(width);
  if (divisorBits.isZero())
    return top();
  if (mod_ == 0) {
    auto result = rem_.bits(width).urem(divisorBits);
    return constant(width == 1 ? static_cast<int64_t>(result.getZExtValue())
                               : result.getSExtValue());
  }
  const Integer divisor = Integer::unsignedValue(divisorBits.getZExtValue());
  const Congruence unsignedValue = wrapToBitWidth(width, false);
  if (unsignedValue.mod_ % divisor == 0)
    return fromIntegers(0, modulo(unsignedValue.rem_, divisor))
        .wrapToBitWidth(width);
  return unsignedValue.remainder(fromIntegers(0, divisor))
      .wrapToBitWidth(width);
}

Congruence Congruence::wrapToBitWidth(unsigned w, bool noSignedWrap) const {
  if (isBottom_)
    return bottom();
  if (!w || w > 64)
    return top();
  if (mod_ == 0) {
    auto bits = rem_.bits(w);
    return constant(w == 1 ? static_cast<int64_t>(bits.getZExtValue())
                           : bits.getSExtValue());
  }
  if (noSignedWrap && w > 1) {
    // Machine-width bounds keep native transfers from growing coefficients
    // exponentially (e.g. repeated nsw squaring). At most one representative
    // can survive once the modulus exceeds the size of the machine range.
    const Interval feasible = refineInterval(machine_integer::range(w));
    if (feasible.isBottom())
      return top();
    if (feasible.isPoint())
      return constant(*feasible.lo);
    return *this;
  }
  const auto wrapped = fromIntegers(gcd(mod_, Integer::powerOfTwo(w)), rem_);
  const auto represented = wrapped.refineInterval(machine_integer::range(w));
  return represented.isPoint() ? constant(*represented.lo) : wrapped;
}
Interval Congruence::refineInterval(const Interval &iv) const {
  if (isBottom_ || iv.isBottom())
    return Interval::bottom();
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
    if (C->getBitWidth() > 64)
      return Congruence::top();
    if (C->getBitWidth() == 1)
      return Congruence::constant(C->isZero() ? 0 : 1);
    return Congruence::constant(C->getSExtValue());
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

CongruenceState refineForPredicate(CongruenceState out,
                                   const llvm::ICmpInst &cmp, bool truthy) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();
  if (lhs->getType()->isIntegerTy() &&
      lhs->getType()->getIntegerBitWidth() <= 64) {
    const Congruence cL = queryScalar(out, lhs);
    const Congruence cR = queryScalar(out, rhs);
    if (cL.isConstant() && cR.isConstant()) {
      const unsigned width = lhs->getType()->getIntegerBitWidth();
      return llvm::ICmpInst::compare(llvm::APInt(width, cL.constantValue()),
                                     llvm::APInt(width, cR.constantValue()),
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
    } else if (pred == llvm::CmpInst::ICMP_NE) {
      if (cL.isConstant() && cR.isConstant() &&
          cL.constantValue() == cR.constantValue())
        return CongruenceState(true);
    }
  }
  return out;
}

CongruenceState refineForCondition(CongruenceState out, const llvm::Value *cond,
                                   bool truthy, unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : CongruenceState(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy);
    auto constraint =
        comparisonConstraint(*cmp, truthy, [&](const llvm::Value *v) {
          return queryScalar(out, v).toInterval();
        });
    if (constraint)
      CongruenceDomain::addConstraints(out, {*constraint});

  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond);
             bo && bo->getType()->isIntegerTy(1) && depth < 8) {
    if (bo->getOpcode() == llvm::Instruction::And && truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), true,
                               depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), true,
                               depth + 1);
    } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), false,
                               depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), false,
                               depth + 1);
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
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  for (const auto &kv : b.values()) {
    if (!a.get(kv.first).leq(kv.second))
      return false;
  }
  for (const auto &kv : b.ptrAligns()) {
    if (!a.getPtrAlignment(kv.first).leq(kv.second))
      return false;
  }
  return a.regionMemory().leq(b.regionMemory());
}

CongruenceState CongruenceDomain::join(const State &a, const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State r(false);
  for (const auto &kv : a.values()) {
    Congruence cb = b.get(kv.first);
    if (!cb.isTop())
      r.set(kv.first, kv.second.join(cb));
  }
  for (const auto &kv : a.ptrAligns()) {
    Congruence cb = b.getPtrAlignment(kv.first);
    if (!cb.isTop())
      r.setPtrAlignment(kv.first, kv.second.join(cb));
  }
  r.regionMemory() = a.regionMemory();
  r.regionMemory().joinWith(b.regionMemory());
  return r;
}

CongruenceState CongruenceDomain::meet(const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  State r = a;
  for (const auto &kv : b.values()) {
    Congruence m = r.get(kv.first).meet(kv.second);
    if (m.isBottom())
      return bottom();
    r.set(kv.first, m);
  }
  for (const auto &kv : b.ptrAligns()) {
    Congruence m = r.getPtrAlignment(kv.first).meet(kv.second);
    if (m.isBottom())
      return bottom();
    r.setPtrAlignment(kv.first, m);
  }
  bool inconsistent = false;
  r.regionMemory().meetWithFn(b.regionMemory(), [&](const Congruence &left, const Congruence &right) {
    const auto value = left.meet(right);
    inconsistent |= value.isBottom();
    return value;
  });
  if (inconsistent) return bottom();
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

  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.regionMemory().clear();
    }
    // SSA instructions execute again on loop backedges. Forget the old result
    // before processing calls, casts, and unsupported instructions.
    if (I.getType()->isIntegerTy())
      out.set(&I, Congruence::top());
    if (I.getType()->isPointerTy())
      out.setPtrAlignment(&I, Congruence::top());
    if (I.getType()->isVoidTy()) {
      if (O && dl && llvm::isa<llvm::StoreInst>(&I)) {
        const auto *SI = llvm::cast<llvm::StoreInst>(&I);
        llvm::Type *valTy = SI->getValueOperand()->getType();
        const auto ts = dl->getTypeStoreSize(valTy);
        if (!ts.isScalable()) {
          ResolvedAccess ra = O->resolveAccess(F, &I, SI->getPointerOperand(),
                                               ts.getFixedSize(), valTy);
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            if (!SI->isVolatile() && valTy->isIntegerTy() &&
                valTy->getIntegerBitWidth() <= 64) {
              out.regionMemory().store(ra.targets,
                                       queryScalar(out, SI->getValueOperand()));
            } else {
              out.regionMemory().havocRegions(ra.targets);
            }
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            out.regionMemory().eraseIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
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
          out = refineForCondition(std::move(out), CB->getArgOperand(0), true);
          if (out.isBottom())
            return out;
        } else if (O) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            out.regionMemory().eraseIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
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
               I.getType()->getIntegerBitWidth() <= 64) {
      const unsigned w = I.getType()->getIntegerBitWidth();
      Congruence c = Congruence::top();
      const auto *op0 = I.getNumOperands() >= 1 ? I.getOperand(0) : nullptr;
      const auto *op1 = I.getNumOperands() >= 2 ? I.getOperand(1) : nullptr;
      const bool nsw =
          llvm::isa<llvm::OverflowingBinaryOperator>(&I) &&
          llvm::cast<llvm::OverflowingBinaryOperator>(&I)->hasNoSignedWrap();
      switch (I.getOpcode()) {
      case llvm::Instruction::Add:
        c = queryScalar(out, op0)
                .add(queryScalar(out, op1))
                .wrapToBitWidth(w, nsw);
        break;
      case llvm::Instruction::Sub:
        c = queryScalar(out, op0)
                .sub(queryScalar(out, op1))
                .wrapToBitWidth(w, nsw);
        break;
      case llvm::Instruction::Mul:
        c = queryScalar(out, op0)
                .mul(queryScalar(out, op1))
                .wrapToBitWidth(w, nsw);
        break;
      case llvm::Instruction::Shl:
        c = queryScalar(out, op0).shift(I.getOpcode(), queryScalar(out, op1), w,
                                        nsw);
        break;
      case llvm::Instruction::SDiv:
      case llvm::Instruction::UDiv: {
        Congruence c0 = queryScalar(out, op0);
        Congruence c1 = queryScalar(out, op1);
        c = I.getOpcode() == llvm::Instruction::SDiv ? c0.divide(c1)
                                                     : c0.unsignedDivide(c1, w);
        if (c0.isConstant() && c1.isConstant() && c1.constantValue() != 0) {
          if (I.getOpcode() == llvm::Instruction::UDiv) {
            uint64_t mask = (w >= 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1);
            uint64_t u0 = static_cast<uint64_t>(c0.constantValue()) & mask;
            uint64_t u1 = static_cast<uint64_t>(c1.constantValue()) & mask;
            if (u1 != 0)
              c = Congruence::constant(static_cast<int64_t>(u0 / u1))
                      .wrapToBitWidth(w, false);
          } else {
            const int64_t d = c1.constantValue();
            if (!(d == -1 &&
                  c0.constantValue() == std::numeric_limits<int64_t>::min()))
              c = Congruence::constant(c0.constantValue() / d);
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
      case llvm::Instruction::ZExt:
        c = queryScalar(out, op0).wrapToBitWidth(
            op0->getType()->getIntegerBitWidth(), false);
        break;
      case llvm::Instruction::SExt:
      case llvm::Instruction::BitCast:
        c = queryScalar(out, op0);
        break;
      case llvm::Instruction::Load: {
        const auto *LI = llvm::cast<llvm::LoadInst>(&I);
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra =
                O->resolveAccess(F, &I, LI->getPointerOperand(),
                                 ts.getFixedSize(), LI->getType());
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
        CongruenceState tSt = refineForPredicate(out, *Cmp, true);
        CongruenceState fSt = refineForPredicate(out, *Cmp, false);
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
            right.isConstant() && right.constantValue() == 0)
          c = left;
        if (I.getOpcode() == llvm::Instruction::Add && left.isConstant() &&
            left.constantValue() == 0)
          c = right;
        if (I.getOpcode() == llvm::Instruction::Mul) {
          if (right.isConstant() && right.constantValue() == 1)
            c = left;
          if (left.isConstant() && left.constantValue() == 1)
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
        if (amount.isConstant() &&
            (amount.constantValue() < 0 ||
             static_cast<uint64_t>(amount.constantValue()) >= w))
          c = Congruence::top();
      }
      // The interval projection can discover a singleton even when the
      // congruence operand is not one (notably small-width nsw operations).
      if (auto scalar = machine_integer::transfer(I, [&](const llvm::Value *v) {
            return CongruenceDomain::queryInterval(out, v);
          })) {
        if (scalar->isPoint())
          c = Congruence::constant(*scalar->lo);
        else if (op0 && queryScalar(out, op0).isConstant() &&
                 (!llvm::isa<llvm::BinaryOperator>(I) ||
                  (op1 && queryScalar(out, op1).isConstant())))
          c = Congruence::top();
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
        out = refineForCondition(std::move(out), br->getCondition(), true);
      } else if (br->getSuccessor(1) == t.target) {
        out = refineForCondition(std::move(out), br->getCondition(), false);
      } else {
        return bottom();
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      if (cond && cond->getType()->isIntegerTy() &&
          cond->getType()->getIntegerBitWidth() <= 64 &&
          !llvm::isa<llvm::Constant>(cond)) {
        Congruence matched = Congruence::bottom();
        const bool isDefault = (sw->getDefaultDest() == t.target);
        for (const auto &c : sw->cases()) {
          if (c.getCaseSuccessor() == t.target) {
            Congruence ci =
                Congruence::constant(c.getCaseValue()->getSExtValue());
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
                 phi->getType()->getIntegerBitWidth() <= 64)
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
  for (const auto &kv : callerState.values()) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.set(kv.first, kv.second);
  }
  for (const auto &kv : callerState.ptrAligns()) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.setPtrAlignment(kv.first, kv.second);
  }
  projected.regionMemory() = callerState.regionMemory();
  if (O) {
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
             formal.getType()->getIntegerBitWidth() <= 64)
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
  out.regionMemory() = calleeSummary.regionMemory();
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
             t.call->getType()->getIntegerBitWidth() <= 64) {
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
  return refineForCondition(in, condition, truthy);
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
  for (const auto &kv : values_) {
    out << "  ";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << " : ";
    if (kv.second.isConstant())
      out << kv.second.constantValue();
    else
      out << kv.second.mod() << "Z + " << kv.second.rem();
    out << "\n";
  }
  for (const auto &kv : ptrAligns_) {
    out << "  align(";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << ") : " << kv.second.mod() << "Z + " << kv.second.rem() << "\n";
  }
}

void CongruenceDomain::addConstraints(
    State &state, const std::vector<LinearConstraint> &constraints) {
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
            rest = rest.add(queryScalar(state, term.first).scale(term.second));
        auto before = queryScalar(state, pivot.first);
        auto after = before.meet(rest.scale(-1).preimageMultiply(pivot.second));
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
  if (!solveLinearConstraints(
          constraints,
          [&](const llvm::Value *v) { return queryInterval(state, v); },
          [&](const llvm::Value *v, const Interval &iv) {
            refineInterval(state, v, iv);
            return !state.isBottom();
          }))
    state.setBottom(true);
}
