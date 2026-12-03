//===-- Verification/Plasma/Domain/Symbolic/SignDomain.cpp ------------------===//
//
// Out-of-line implementations for SignValue, SignState, SignDomain, and
// ReducedSignExplicitValueDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"

#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include <limits>
#include <unordered_set>

namespace lotus {
namespace plasma {

namespace {

bool isUndefOrPoison(const llvm::Value *v) {
  return !v || llvm::isa<llvm::UndefValue>(v) ||
         llvm::isa<llvm::PoisonValue>(v);
}

bool isAllOnesConstant(const llvm::Value *v) {
  if (const auto *C = llvm::dyn_cast_or_null<llvm::ConstantInt>(v))
    return C->getValue().isAllOnes();
  return false;
}

bool isOneConstant(const llvm::Value *v) {
  if (const auto *C = llvm::dyn_cast_or_null<llvm::ConstantInt>(v))
    return C->isOne();
  return false;
}

const llvm::Module *moduleForInstruction(const llvm::Instruction &I) {
  if (const auto *BB = I.getParent())
    if (const auto *F = BB->getParent())
      return F->getParent();
  return nullptr;
}

// Signed rank of a single sign atom for bitWidth >= 2: Neg=0, Zero=1, Pos=2.
int signedRank(uint8_t atom) {
  if (atom == SignValue::kNegBit)
    return 0;
  if (atom == SignValue::kZeroBit)
    return 1;
  return 2;
}

// Unsigned rank of a single sign atom for bitWidth >= 2:
// Zero (0) <u Pos (1..2^(w-1)-1) <u Neg (2^(w-1)..2^w-1).
int unsignedRank(uint8_t atom) {
  if (atom == SignValue::kZeroBit)
    return 0;
  if (atom == SignValue::kPosBit)
    return 1;
  return 2;
}

// Can concrete values (x in atomA, y in atomB) satisfy predicate `pred`?
bool atomPairCanSatisfy(llvm::CmpInst::Predicate pred, uint8_t atomA,
                        uint8_t atomB, unsigned bitWidth) {
  if (bitWidth == 1) {
    // For i1, Zero represents 0 and Pos/Neg represent bit 1 (unsigned 1,
    // signed -1). Both 0 and 1 are singletons.
    const bool aIsOne = (atomA != SignValue::kZeroBit);
    const bool bIsOne = (atomB != SignValue::kZeroBit);
    const int sA = aIsOne ? -1 : 0;
    const int sB = bIsOne ? -1 : 0;
    const unsigned uA = aIsOne ? 1u : 0u;
    const unsigned uB = bIsOne ? 1u : 0u;
    switch (pred) {
    case llvm::CmpInst::ICMP_EQ:
      return uA == uB;
    case llvm::CmpInst::ICMP_NE:
      return uA != uB;
    case llvm::CmpInst::ICMP_SLT:
      return sA < sB;
    case llvm::CmpInst::ICMP_SLE:
      return sA <= sB;
    case llvm::CmpInst::ICMP_SGT:
      return sA > sB;
    case llvm::CmpInst::ICMP_SGE:
      return sA >= sB;
    case llvm::CmpInst::ICMP_ULT:
      return uA < uB;
    case llvm::CmpInst::ICMP_ULE:
      return uA <= uB;
    case llvm::CmpInst::ICMP_UGT:
      return uA > uB;
    case llvm::CmpInst::ICMP_UGE:
      return uA >= uB;
    default:
      return true;
    }
  }

  const int sA = signedRank(atomA);
  const int sB = signedRank(atomB);
  const int uA = unsignedRank(atomA);
  const int uB = unsignedRank(atomB);
  // Neg and Pos buckets each contain >1 concrete value for bitWidth >= 3;
  // for bitWidth == 2, Neg = {-2, -1} (2 values) and Pos = {1} (1 value),
  // Zero = {0} (1 value).
  const bool multiA =
      (atomA == SignValue::kNegBit) ||
      (atomA == SignValue::kPosBit && bitWidth != 2);

  switch (pred) {
  case llvm::CmpInst::ICMP_EQ:
    return atomA == atomB;
  case llvm::CmpInst::ICMP_NE:
    return (atomA != atomB) || multiA;
  case llvm::CmpInst::ICMP_SLT:
    return (sA < sB) || (atomA == atomB && multiA);
  case llvm::CmpInst::ICMP_SLE:
    return sA <= sB;
  case llvm::CmpInst::ICMP_SGT:
    return (sA > sB) || (atomA == atomB && multiA);
  case llvm::CmpInst::ICMP_SGE:
    return sA >= sB;
  case llvm::CmpInst::ICMP_ULT:
    return (uA < uB) || (atomA == atomB && multiA);
  case llvm::CmpInst::ICMP_ULE:
    return uA <= uB;
  case llvm::CmpInst::ICMP_UGT:
    return (uA > uB) || (atomA == atomB && multiA);
  case llvm::CmpInst::ICMP_UGE:
    return uA >= uB;
  default:
    return true;
  }
}

SignValue explicitToSign(const ExplicitValue &ev, const llvm::Type *ty) {
  if (ev.isBottom())
    return SignValue::bottom();
  if (!ev.isConstant())
    return SignValue::top();
  if (ty && ty->isPointerTy()) {
    if (ty->getPointerAddressSpace() == 0)
      return ev.isZero() ? SignValue::eqz() : SignValue::nez();
    return SignValue::top();
  }
  const unsigned bw =
      (ty && ty->isIntegerTy()) ? ty->getIntegerBitWidth() : ev.bitWidth();
  if (bw == 1)
    return ev.isZero() ? SignValue::eqz() : SignValue::gtz();
  if (auto ap = ev.toAPInt(bw > 0 ? bw : 64))
    return SignValue::fromAPInt(*ap);
  if (ev.value.has_value())
    return SignValue::fromConstant(*ev.value);
  return SignValue::top();
}

} // namespace

//===----------------------------------------------------------------------===//
// SignValue
//===----------------------------------------------------------------------===//

SignValue SignValue::fromInterval(const Interval &iv) {
  if (iv.isBottom())
    return bottom();
  uint8_t m = 0;
  if (!iv.lo.has_value() || *iv.lo < 0)
    m |= kNegBit;
  if (iv.containsZero())
    m |= kZeroBit;
  if (!iv.hi.has_value() || *iv.hi > 0)
    m |= kPosBit;
  return fromMask(m);
}

Interval SignValue::toInterval(unsigned bitWidth) const {
  if (isBottom())
    return Interval::bottom();
  if (bitWidth == 1) {
    if (isEQZ())
      return Interval::point(0);
    if (!containsZero())
      return Interval::point(1);
    return Interval{int64_t{0}, int64_t{1}, false};
  }
  std::optional<int64_t> minS;
  std::optional<int64_t> maxS;
  if (bitWidth >= 2 && bitWidth <= 64) {
    if (bitWidth == 64) {
      minS = std::numeric_limits<int64_t>::min();
      maxS = std::numeric_limits<int64_t>::max();
    } else {
      minS = -static_cast<int64_t>(uint64_t{1} << (bitWidth - 1));
      maxS = static_cast<int64_t>((uint64_t{1} << (bitWidth - 1)) - 1);
    }
  }
  switch (kind()) {
  case Kind::Bottom:
    return Interval::bottom();
  case Kind::EQZ:
    return Interval::point(0);
  case Kind::LTZ:
    return Interval{minS, int64_t{-1}, false};
  case Kind::LEZ:
    return Interval{minS, int64_t{0}, false};
  case Kind::GTZ:
    return Interval{int64_t{1}, maxS, false};
  case Kind::GEZ:
    return Interval{int64_t{0}, maxS, false};
  case Kind::NEZ:
  case Kind::Top:
    return Interval{minS, maxS, false};
  }
  return Interval::top();
}

SignValue SignValue::negate(unsigned bitWidth, bool nsw,
                            WrapPolicy policy) const {
  if (isBottom())
    return bottom();
  if (isEQZ())
    return eqz();
  if (bitWidth == 1)
    return *this;
  const bool noSignedWrap = (policy == WrapPolicy::AssumeNoUB) && nsw;
  uint8_t res = 0;
  if (containsZero())
    res |= kZeroBit;
  // -x for x > 0 never overflows two's complement (|INT_MIN| > INT_MAX).
  if (containsPositive())
    res |= kNegBit;
  // -x for x < 0 is > 0 unless x == INT_MIN, where wrapping yields INT_MIN (<0).
  if (containsNegative()) {
    res |= kPosBit;
    if (!noSignedWrap)
      res |= kNegBit;
  }
  return fromMask(res);
}

SignValue SignValue::add(const SignValue &rhs, unsigned bitWidth, bool nsw,
                         WrapPolicy policy) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ())
    return rhs;
  if (rhs.isEQZ())
    return *this;
  if (bitWidth <= 1)
    return gez();
  const bool noSignedWrap = (policy == WrapPolicy::AssumeNoUB) && nsw;
  if (!noSignedWrap)
    return top();

  uint8_t res = 0;
  static constexpr uint8_t kAtoms[3] = {kNegBit, kZeroBit, kPosBit};
  for (uint8_t a : kAtoms) {
    if (!(mask_ & a))
      continue;
    for (uint8_t b : kAtoms) {
      if (!(rhs.mask_ & b))
        continue;
      if (a == kZeroBit) {
        res |= b;
      } else if (b == kZeroBit) {
        res |= a;
      } else if (a == b) {
        res |= a;
      } else {
        res |= kAllBits;
      }
    }
  }
  return fromMask(res);
}

SignValue SignValue::sub(const SignValue &rhs, unsigned bitWidth, bool nsw,
                         WrapPolicy policy) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (rhs.isEQZ())
    return *this;
  if (isEQZ())
    return rhs.negate(bitWidth, nsw, policy);
  if (bitWidth <= 1)
    return gez();
  const bool noSignedWrap = (policy == WrapPolicy::AssumeNoUB) && nsw;
  if (!noSignedWrap)
    return top();
  return add(rhs.negate(bitWidth, /*nsw=*/true, WrapPolicy::AssumeNoUB),
             bitWidth, /*nsw=*/true, WrapPolicy::AssumeNoUB);
}

SignValue SignValue::mul(const SignValue &rhs, unsigned bitWidth, bool nsw,
                         bool nuw, WrapPolicy policy) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ() || rhs.isEQZ())
    return eqz();
  if (bitWidth == 1)
    return bitAnd(rhs);

  const bool assumeNoUB = (policy == WrapPolicy::AssumeNoUB);
  if (assumeNoUB && nsw) {
    uint8_t res = 0;
    if (containsZero() || rhs.containsZero())
      res |= kZeroBit;
    if ((containsNegative() && rhs.containsNegative()) ||
        (containsPositive() && rhs.containsPositive()))
      res |= kPosBit;
    if ((containsNegative() && rhs.containsPositive()) ||
        (containsPositive() && rhs.containsNegative()))
      res |= kNegBit;
    return fromMask(res);
  }
  if (assumeNoUB && nuw) {
    // Under nuw, non-zero * non-zero cannot wrap to zero, though it may set MSB.
    if (!containsZero() && !rhs.containsZero())
      return nez();
  }
  return top();
}

SignValue SignValue::sdiv(const SignValue &rhs, unsigned bitWidth,
                          WrapPolicy policy) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (rhs.isEQZ())
    return bottom();
  if (isEQZ())
    return eqz();
  if (bitWidth <= 1)
    return *this;

  // Exclude 0 from divisor (division by zero is UB).
  const SignValue nzRhs = rhs.meet(nez());
  if (nzRhs.isBottom())
    return bottom();

  // Integer division truncates toward zero, so e.g. 1 / 2 == 0!
  uint8_t res = kZeroBit; // Truncation can produce 0 for any non-zero pair.
  if ((containsPositive() && nzRhs.containsPositive()) ||
      (containsNegative() && nzRhs.containsNegative())) {
    res |= kPosBit;
    // Under StrictWrapping, INT_MIN / -1 wraps to INT_MIN (< 0).
    if (policy == WrapPolicy::StrictWrapping && containsNegative() &&
        nzRhs.containsNegative()) {
      res |= kNegBit;
    }
  }
  if ((containsPositive() && nzRhs.containsNegative()) ||
      (containsNegative() && nzRhs.containsPositive())) {
    res |= kNegBit;
  }
  return fromMask(res);
}

SignValue SignValue::udiv(const SignValue &rhs, unsigned bitWidth) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (rhs.isEQZ())
    return bottom();
  if (isEQZ())
    return eqz();
  if (bitWidth <= 1)
    return *this;
  const SignValue nzRhs = rhs.meet(nez());
  if (nzRhs.isBottom())
    return bottom();
  // If dividend has MSB==0 (<= GEZ), a u/ b <= a < 2^(w-1), so MSB==0 (GEZ).
  if (isDefinitelyNonNegative())
    return gez();
  // If divisor has MSB==1 (LTZ), b >=u 2^(w-1) so a u/ b in {0, 1} <= GEZ.
  if (nzRhs.isLTZ())
    return gez();
  return top();
}

SignValue SignValue::srem(const SignValue &rhs, unsigned bitWidth) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (rhs.isEQZ())
    return bottom();
  if (isEQZ())
    return eqz();
  if (bitWidth <= 1)
    return eqz();
  // Remainder in C/LLVM has the sign of the dividend (or is 0).
  uint8_t res = kZeroBit;
  if (containsNegative())
    res |= kNegBit;
  if (containsPositive())
    res |= kPosBit;
  return fromMask(res);
}

SignValue SignValue::urem(const SignValue &rhs, unsigned bitWidth) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (rhs.isEQZ())
    return bottom();
  if (isEQZ())
    return eqz();
  if (bitWidth <= 1)
    return eqz();
  const SignValue nzRhs = rhs.meet(nez());
  if (nzRhs.isBottom())
    return bottom();
  // a urem b <= a and a urem b < b; if either has MSB==0, result has MSB==0.
  if (isDefinitelyNonNegative() || nzRhs.isDefinitelyNonNegative())
    return gez();
  return top();
}

SignValue SignValue::bitAnd(const SignValue &rhs) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ() || rhs.isEQZ())
    return eqz();
  // MSB(a & b) = MSB(a) & MSB(b).
  if (isDefinitelyNonNegative() || rhs.isDefinitelyNonNegative())
    return gez();
  if (isLTZ() && rhs.isLTZ())
    return ltz();
  if (isDefinitelyNonPositive() && rhs.isDefinitelyNonPositive())
    return lez();
  return top();
}

SignValue SignValue::bitOr(const SignValue &rhs) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ())
    return rhs;
  if (rhs.isEQZ())
    return *this;

  uint8_t res = 0;
  // MSB(a | b) == 1 iff MSB(a) == 1 or MSB(b) == 1.
  if (containsNegative() || rhs.containsNegative())
    res |= kNegBit;
  // a | b == 0 iff a == 0 and b == 0.
  if (containsZero() && rhs.containsZero())
    res |= kZeroBit;
  // Positive iff both can have MSB == 0 and at least one can be positive.
  const bool aCanMsb0 = containsZero() || containsPositive();
  const bool bCanMsb0 = rhs.containsZero() || rhs.containsPositive();
  if (aCanMsb0 && bCanMsb0 && (containsPositive() || rhs.containsPositive()))
    res |= kPosBit;
  return fromMask(res);
}

SignValue SignValue::bitXor(const SignValue &rhs) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ())
    return rhs;
  if (rhs.isEQZ())
    return *this;
  // MSB(a ^ b) = MSB(a) ^ MSB(b).
  const bool aMsb0 = isDefinitelyNonNegative();
  const bool aMsb1 = isLTZ();
  const bool bMsb0 = rhs.isDefinitelyNonNegative();
  const bool bMsb1 = rhs.isLTZ();
  if ((aMsb0 && bMsb0) || (aMsb1 && bMsb1))
    return gez();
  if ((aMsb0 && bMsb1) || (aMsb1 && bMsb0))
    return ltz();
  return top();
}

SignValue SignValue::bitNot(unsigned bitWidth) const {
  if (isBottom())
    return bottom();
  if (bitWidth == 1) {
    if (isEQZ())
      return gtz();
    if (!containsZero())
      return eqz();
    return gez();
  }
  // ~x = -x - 1 (exact in two's complement, never wraps).
  uint8_t res = 0;
  if (containsZero() || containsPositive())
    res |= kNegBit;
  if (containsNegative())
    res |= (kZeroBit | kPosBit);
  return fromMask(res);
}

SignValue SignValue::shl(const SignValue &rhs, unsigned bitWidth, bool nsw,
                         WrapPolicy policy) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ())
    return eqz();
  if (rhs.isEQZ())
    return *this;
  if (policy == WrapPolicy::AssumeNoUB && nsw && bitWidth >= 2)
    return *this;
  return top();
}

SignValue SignValue::lshr(const SignValue &rhs, unsigned bitWidth) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ())
    return eqz();
  if (rhs.isEQZ())
    return *this;
  if (bitWidth <= 1)
    return gez();
  // Shifting right logically by >= 1 clears the MSB -> GEZ.
  if (isDefinitelyNonNegative() || rhs.isGTZ())
    return gez();
  return top();
}

SignValue SignValue::ashr(const SignValue &rhs, unsigned bitWidth) const {
  if (isBottom() || rhs.isBottom())
    return bottom();
  if (isEQZ())
    return eqz();
  if (rhs.isEQZ())
    return *this;
  if (bitWidth <= 1)
    return *this;
  // Arithmetic right shift preserves MSB; positive values may shift down to 0.
  uint8_t res = 0;
  if (containsNegative())
    res |= kNegBit;
  if (containsZero() || containsPositive())
    res |= kZeroBit;
  if (containsPositive())
    res |= kPosBit;
  return fromMask(res);
}

SignValue SignValue::trunc(unsigned /*srcWidth*/, unsigned dstWidth) const {
  if (isBottom())
    return bottom();
  if (isEQZ())
    return eqz();
  if (dstWidth == 1)
    return gez();
  return top();
}

SignValue SignValue::zext(unsigned srcWidth, unsigned dstWidth) const {
  if (isBottom())
    return bottom();
  if (dstWidth <= srcWidth)
    return *this;
  if (isEQZ())
    return eqz();
  if (!containsZero())
    return gtz();
  return gez();
}

SignValue SignValue::sext(unsigned srcWidth, unsigned dstWidth) const {
  if (isBottom())
    return bottom();
  if (dstWidth <= srcWidth)
    return *this;
  if (srcWidth == 1) {
    // i1: 0 -> 0 (EQZ), 1 -> -1 (LTZ).
    uint8_t res = 0;
    if (containsZero())
      res |= kZeroBit;
    if (containsPositive() || containsNegative())
      res |= kNegBit;
    return fromMask(res);
  }
  return *this;
}

std::optional<bool> SignValue::evaluatePredicate(llvm::CmpInst::Predicate pred,
                                                 const SignValue &rhs,
                                                 unsigned bitWidth) const {
  if (isBottom() || rhs.isBottom())
    return std::nullopt;
  const llvm::CmpInst::Predicate inv = llvm::CmpInst::getInversePredicate(pred);
  bool canTrue = false;
  bool canFalse = false;
  static constexpr uint8_t kAtoms[3] = {kNegBit, kZeroBit, kPosBit};
  for (uint8_t a : kAtoms) {
    if (!(mask_ & a))
      continue;
    for (uint8_t b : kAtoms) {
      if (!(rhs.mask_ & b))
        continue;
      if (atomPairCanSatisfy(pred, a, b, bitWidth))
        canTrue = true;
      if (atomPairCanSatisfy(inv, a, b, bitWidth))
        canFalse = true;
      if (canTrue && canFalse)
        return std::nullopt;
    }
  }
  if (!canTrue && canFalse)
    return false;
  if (canTrue && !canFalse)
    return true;
  return std::nullopt;
}

std::pair<SignValue, SignValue>
SignValue::refineComparison(llvm::CmpInst::Predicate pred, const SignValue &lhs,
                            const SignValue &rhs, unsigned bitWidth) {
  if (lhs.isBottom() || rhs.isBottom())
    return {bottom(), bottom()};
  uint8_t newL = 0;
  uint8_t newR = 0;
  static constexpr uint8_t kAtoms[3] = {kNegBit, kZeroBit, kPosBit};
  for (uint8_t a : kAtoms) {
    if (!(lhs.mask_ & a))
      continue;
    for (uint8_t b : kAtoms) {
      if (!(rhs.mask_ & b))
        continue;
      if (atomPairCanSatisfy(pred, a, b, bitWidth)) {
        newL |= a;
        newR |= b;
      }
    }
  }
  return {fromMask(newL), fromMask(newR)};
}

void SignValue::print(llvm::raw_ostream &out) const {
  switch (kind()) {
  case Kind::Bottom:
    out << "_|_";
    return;
  case Kind::LTZ:
    out << "<0";
    return;
  case Kind::EQZ:
    out << "==0";
    return;
  case Kind::LEZ:
    out << "<=0";
    return;
  case Kind::GTZ:
    out << ">0";
    return;
  case Kind::NEZ:
    out << "!=0";
    return;
  case Kind::GEZ:
    out << ">=0";
    return;
  case Kind::Top:
    out << "Top";
    return;
  }
}

//===----------------------------------------------------------------------===//
// SignState
//===----------------------------------------------------------------------===//

void SignState::setBottom(bool b) {
  isBottom_ = b;
  if (b) {
    values_ = ValueMap{};
    regionMemory_.clear();
    zeroInitRegions_.clear();
  }
}

SignValue SignState::literalSign(const llvm::Value *v) {
  if (!v)
    return SignValue::top();
  if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v))
    return SignValue::fromAPInt(ci->getValue());
  if (const auto *nullPtr = llvm::dyn_cast<llvm::ConstantPointerNull>(v))
    return nullPtr->getType()->getPointerAddressSpace() == 0
               ? SignValue::eqz()
               : SignValue::top();
  return SignValue::top();
}

SignValue SignState::get(const llvm::Value *v) const {
  if (isBottom_)
    return SignValue::bottom();
  if (!v)
    return SignValue::top();
  const SignValue *found = values_.find(v);
  return found ? *found : SignValue::top();
}

void SignState::set(const llvm::Value *v, SignValue sv) {
  if (!v || isBottom_)
    return;
  if (sv.isBottom()) {
    setBottom(true);
    return;
  }
  if (sv.isTop())
    values_ = values_.erase(v);
  else
    values_ = values_.set(v, sv);
}

SignState SignState::meet(const SignState &other) const {
  if (isBottom_ || other.isBottom_)
    return SignState(true);
  bool conflict = false;
  auto intersect = [&](SignValue a, SignValue b) -> SignValue {
    SignValue m = a.meet(b);
    if (m.isBottom())
      conflict = true;
    return m;
  };
  SignState out(false);
  out.values_ = values_.unionKeys(
      other.values_, [&](const SignValue &a, const SignValue &b)
                         -> std::optional<SignValue> {
        SignValue m = intersect(a, b);
        if (m.isTop())
          return std::nullopt;
        return m;
      });
  if (conflict)
    return SignState(true);
  out.regionMemory_ = regionMemory_;
  out.regionMemory_.meetWithFn(other.regionMemory_, intersect);
  if (conflict)
    return SignState(true);
  out.zeroInitRegions_ = zeroInitRegions_;
  out.zeroInitRegions_.insert(other.zeroInitRegions_.begin(),
                              other.zeroInitRegions_.end());
  for (const auto &entry : out.regionMemory_.entries()) {
    if (out.zeroInitRegions_.count(entry.first.regionId) != 0)
      intersect(entry.second, SignValue::eqz());
  }
  for (const auto &entry : out.regionMemory_.smashedEntries()) {
    if (out.zeroInitRegions_.count(entry.first) != 0)
      intersect(entry.second.val, SignValue::eqz());
  }
  return conflict ? SignState(true) : out;
}

void SignState::forget(const llvm::Value *v) {
  requireVariable(v);
  if (!isBottom_)
    values_ = values_.erase(v);
}

void SignState::forget(const std::vector<const llvm::Value *> &vars) {
  if (isBottom_)
    return;
  for (const llvm::Value *v : vars) {
    if (v) {
      requireVariable(v);
      values_ = values_.erase(v);
    }
  }
}

void SignState::project(const std::set<const llvm::Value *> &keep) {
  if (isBottom_)
    return;
  ValueMap next;
  values_.forEach([&](const llvm::Value *v, const SignValue &sv) {
    if (llvm::isa<llvm::Constant>(v) || keep.count(v) != 0)
      next = next.set(v, sv);
  });
  values_ = std::move(next);
}

void SignState::rename(
    const std::map<const llvm::Value *, const llvm::Value *> &names) {
  std::set<const llvm::Value *> targets;
  for (const auto &entry : names) {
    requireVariable(entry.first);
    requireVariable(entry.second);
    if (entry.first->getType() != entry.second->getType() ||
        !targets.insert(entry.second).second)
      throw std::invalid_argument(
          "Sign renaming must be injective and preserve types");
  }
  if (isBottom_)
    return;
  const ValueMap before = values_;
  for (const auto &entry : names) {
    values_ = values_.erase(entry.first);
    values_ = values_.erase(entry.second);
  }
  for (const auto &entry : names) {
    const SignValue *old = before.find(entry.first);
    set(entry.second, old ? *old : SignValue::top());
  }
}

void SignState::expand(const llvm::Value *var, const llvm::Value *newVar) {
  domain_transform::validateExpandPair(var, newVar, true);
  if (isBottom_ || var == newVar)
    return;
  forget(newVar);
  const SignValue sv = get(var);
  if (!sv.isTop())
    set(newVar, sv);
}

void SignState::minimize() {
  if (isBottom_) {
    values_ = ValueMap();
    regionMemory_.clear();
    zeroInitRegions_.clear();
    return;
  }
  ValueMap compact;
  values_.forEach([&](const llvm::Value *v, const SignValue &sv) {
    if (v && !sv.isTop())
      compact = compact.set(v, sv);
  });
  values_ = std::move(compact);
}

void SignState::assignCopy(const llvm::Value *destination,
                           const llvm::Value *source) {
  requireVariable(destination);
  if (!source || destination->getType() != source->getType())
    throw std::invalid_argument("Sign copy must preserve types");
  if (isBottom_)
    return;
  if (isUndefOrPoison(source)) {
    set(destination, SignValue::top());
    return;
  }
  const bool literal = llvm::isa<llvm::ConstantInt>(source) ||
                       llvm::isa<llvm::ConstantPointerNull>(source);
  set(destination, literal ? literalSign(source) : get(source));
}

void SignState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "SignState(Bottom)";
    return;
  }
  out << "SignState{";
  bool first = true;
  values_.forEach([&](const llvm::Value *v, const SignValue &sv) {
    if (!first)
      out << ", ";
    first = false;
    if (v->hasName())
      out << "%" << v->getName();
    else
      out << v;
    out << ": ";
    sv.print(out);
  });
  out << "}";
}

//===----------------------------------------------------------------------===//
// SignDomain
//===----------------------------------------------------------------------===//

std::vector<const llvm::Value *> SignDomain::trackedVariables(const State &s) {
  std::vector<const llvm::Value *> vars;
  s.values().forEach([&](const llvm::Value *v, const SignValue &) {
    if (!llvm::isa<llvm::Constant>(v))
      vars.push_back(v);
  });
  return vars;
}

bool SignDomain::leq(const State &a, const State &b) const {
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  if (!a.values().leq(b.values(), [](const SignValue &x, const SignValue &y) {
        return x.leq(y);
      }))
    return false;
  if (!a.regionMemory().leq(b.regionMemory()))
    return false;
  for (uint32_t z : b.zeroInitRegions()) {
    if (a.zeroInitRegions().count(z) == 0)
      return false;
  }
  return true;
}

SignDomain::State SignDomain::join(const State &a, const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State out(false);
  out.values() = a.values().intersectKeys(
      b.values(), [](const SignValue &x, const SignValue &y)
                      -> std::optional<SignValue> {
        SignValue j = x.join(y);
        return j.isTop() ? std::nullopt : std::optional<SignValue>(j);
      });
  out.regionMemory() = a.regionMemory();
  out.regionMemory().joinWith(b.regionMemory());
  for (uint32_t z : a.zeroInitRegions()) {
    if (b.zeroInitRegions().count(z) != 0)
      out.zeroInitRegions().insert(z);
  }
  return out;
}

SignValue SignDomain::intrinsicSign(const llvm::Value *v) {
  if (!v)
    return SignValue::top();
  const SignValue lit = SignState::literalSign(v);
  if (!lit.isTop())
    return lit;
  if (llvm::isa<llvm::AllocaInst>(v))
    return SignValue::nez();
  if (const auto *gv = llvm::dyn_cast<llvm::GlobalValue>(v))
    return gv->hasExternalWeakLinkage() ? SignValue::top() : SignValue::nez();
  if (const auto *arg = llvm::dyn_cast<llvm::Argument>(v)) {
    if (arg->getType()->isPointerTy() &&
        arg->getType()->getPointerAddressSpace() == 0 &&
        (arg->hasNonNullAttr() || arg->getDereferenceableBytes() > 0))
      return SignValue::nez();
  }
  return SignValue::top();
}

SignValue SignDomain::querySign(const State &state, const llvm::Value *v) {
  if (state.isBottom())
    return SignValue::bottom();
  if (!v)
    return SignValue::top();
  SignValue stored = state.get(v);
  SignValue intr = intrinsicSign(v);
  SignValue res = stored.meet(intr);
  if (v->getType()->isIntegerTy(1))
    res = res.meet(SignValue::gez());
  return res;
}

Interval SignDomain::queryInterval(const State &state, const llvm::Value *v) {
  if (state.isBottom())
    return Interval::bottom();
  if (!v || !v->getType()->isIntegerTy())
    return Interval::top();
  return querySign(state, v).toInterval(v->getType()->getIntegerBitWidth());
}

void SignDomain::refineSign(State &state, const llvm::Value *v,
                            const SignValue &sv) {
  if (state.isBottom() || !v || sv.isTop())
    return;
  const SignValue refined = querySign(state, v).meet(sv);
  if (refined.isBottom()) {
    state.setBottom(true);
    return;
  }
  if (!llvm::isa<llvm::Constant>(v))
    state.set(v, refined);
}

void SignDomain::refineInterval(State &state, const llvm::Value *v,
                                const Interval &iv) {
  if (state.isBottom() || !v)
    return;
  if (iv.isBottom()) {
    state.setBottom(true);
    return;
  }
  refineSign(state, v, SignValue::fromInterval(iv));
}

bool SignDomain::isFunctionLocalValue(const llvm::Function *F,
                                      const llvm::Value *V) {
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

SignValue SignDomain::transferInstruction(const llvm::Instruction &I,
                                          const State &state) const {
  if (llvm::isa<llvm::AllocaInst>(&I))
    return SignValue::nez();

  if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
    llvm::Type *srcTy = BC->getSrcTy();
    llvm::Type *dstTy = BC->getDestTy();
    if ((srcTy->isPointerTy() && dstTy->isPointerTy()) ||
        (srcTy->isIntegerTy() && dstTy->isIntegerTy() &&
         srcTy->getIntegerBitWidth() == dstTy->getIntegerBitWidth())) {
      return querySign(state, BC->getOperand(0));
    }
    return SignValue::top();
  }

  if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(&I)) {
    if (ZE->getSrcTy()->isIntegerTy() && ZE->getDestTy()->isIntegerTy()) {
      return querySign(state, ZE->getOperand(0))
          .zext(ZE->getSrcTy()->getIntegerBitWidth(),
                ZE->getDestTy()->getIntegerBitWidth());
    }
    return SignValue::top();
  }

  if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(&I)) {
    if (SE->getSrcTy()->isIntegerTy() && SE->getDestTy()->isIntegerTy()) {
      return querySign(state, SE->getOperand(0))
          .sext(SE->getSrcTy()->getIntegerBitWidth(),
                SE->getDestTy()->getIntegerBitWidth());
    }
    return SignValue::top();
  }

  if (const auto *TR = llvm::dyn_cast<llvm::TruncInst>(&I)) {
    if (TR->getSrcTy()->isIntegerTy() && TR->getDestTy()->isIntegerTy()) {
      return querySign(state, TR->getOperand(0))
          .trunc(TR->getSrcTy()->getIntegerBitWidth(),
                 TR->getDestTy()->getIntegerBitWidth());
    }
    return SignValue::top();
  }

  if (const auto *FI = llvm::dyn_cast<llvm::FreezeInst>(&I))
    return querySign(state, FI->getOperand(0));

  if (const auto *P2I = llvm::dyn_cast<llvm::PtrToIntInst>(&I)) {
    const llvm::Value *src = P2I->getOperand(0);
    const SignValue srcSign = querySign(state, src);
    if (srcSign.isEQZ())
      return SignValue::eqz();
    if (srcSign.isDefinitelyNonZero() && src->getType()->isPointerTy() &&
        src->getType()->getPointerAddressSpace() == 0 &&
        P2I->getType()->isIntegerTy()) {
      if (const llvm::Module *M = moduleForInstruction(I)) {
        const unsigned ptrW =
            M->getDataLayout().getPointerTypeSizeInBits(src->getType());
        if (P2I->getType()->getIntegerBitWidth() >= ptrW)
          return SignValue::nez();
      }
    }
    return SignValue::top();
  }

  if (const auto *I2P = llvm::dyn_cast<llvm::IntToPtrInst>(&I)) {
    const llvm::Value *src = I2P->getOperand(0);
    const SignValue srcSign = querySign(state, src);
    if (I2P->getType()->isPointerTy() &&
        I2P->getType()->getPointerAddressSpace() == 0) {
      if (srcSign.isEQZ())
        return SignValue::eqz();
      if (srcSign.isDefinitelyNonZero() && src->getType()->isIntegerTy()) {
        if (const llvm::Module *M = moduleForInstruction(I)) {
          const unsigned ptrW =
              M->getDataLayout().getPointerTypeSizeInBits(I2P->getType());
          if (src->getType()->getIntegerBitWidth() <= ptrW)
            return SignValue::nez();
        }
      }
    }
    return SignValue::top();
  }

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
    if (!BO->getType()->isIntegerTy())
      return SignValue::top();
    const unsigned bw = BO->getType()->getIntegerBitWidth();
    const llvm::Value *op0 = BO->getOperand(0);
    const llvm::Value *op1 = BO->getOperand(1);
    const SignValue s0 = querySign(state, op0);
    const SignValue s1 = querySign(state, op1);
    const bool sameOp = op0 == op1 && !isUndefOrPoison(op0);
    const auto *OBO = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(BO);
    const bool nsw = OBO && OBO->hasNoSignedWrap();
    const bool nuw = OBO && OBO->hasNoUnsignedWrap();

    switch (BO->getOpcode()) {
    case llvm::Instruction::Add:
      return s0.add(s1, bw, nsw, wrapPolicy_);
    case llvm::Instruction::Sub:
      if (sameOp)
        return SignValue::eqz();
      return s0.sub(s1, bw, nsw, wrapPolicy_);
    case llvm::Instruction::Mul:
      if (sameOp && wrapPolicy_ == WrapPolicy::AssumeNoUB && nsw && bw >= 2) {
        // x * x with nsw is >= 0 (and > 0 if x != 0).
        return s0.isDefinitelyNonZero() ? SignValue::gtz() : SignValue::gez();
      }
      return s0.mul(s1, bw, nsw, nuw, wrapPolicy_);
    case llvm::Instruction::SDiv:
      if (sameOp && s0.isDefinitelyNonZero())
        return SignValue::gtz();
      if (isOneConstant(op1) && bw > 1)
        return s0;
      return s0.sdiv(s1, bw, wrapPolicy_);
    case llvm::Instruction::UDiv:
      if (sameOp && s0.isDefinitelyNonZero())
        return SignValue::gtz();
      if (isOneConstant(op1))
        return s0;
      if (const auto *c1 = llvm::dyn_cast<llvm::ConstantInt>(op1)) {
        if (bw >= 2 && c1->getValue().uge(2))
          return SignValue::gez();
      }
      return s0.udiv(s1, bw);
    case llvm::Instruction::SRem:
      if (sameOp || (isOneConstant(op1) && bw > 1))
        return s1.isEQZ() ? SignValue::bottom() : SignValue::eqz();
      return s0.srem(s1, bw);
    case llvm::Instruction::URem:
      if (sameOp || isOneConstant(op1))
        return s1.isEQZ() ? SignValue::bottom() : SignValue::eqz();
      return s0.urem(s1, bw);
    case llvm::Instruction::And:
      if (sameOp)
        return s0;
      if (isAllOnesConstant(op0))
        return s1;
      if (isAllOnesConstant(op1))
        return s0;
      return s0.bitAnd(s1);
    case llvm::Instruction::Or:
      if (sameOp)
        return s0;
      if (isAllOnesConstant(op0) || isAllOnesConstant(op1))
        return bw == 1 ? SignValue::gtz() : SignValue::ltz();
      return s0.bitOr(s1);
    case llvm::Instruction::Xor:
      if (sameOp)
        return SignValue::eqz();
      if (isAllOnesConstant(op0))
        return s1.bitNot(bw);
      if (isAllOnesConstant(op1))
        return s0.bitNot(bw);
      return s0.bitXor(s1);
    case llvm::Instruction::Shl:
      return s0.shl(s1, bw, nsw, wrapPolicy_);
    case llvm::Instruction::LShr:
      return s0.lshr(s1, bw);
    case llvm::Instruction::AShr:
      return s0.ashr(s1, bw);
    default:
      return SignValue::top();
    }
  }

  if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
    const SignValue baseSign = querySign(state, GEP->getPointerOperand());
    if (GEP->isInBounds() && baseSign.isDefinitelyNonZero() &&
        GEP->getType()->getPointerAddressSpace() == 0) {
      return SignValue::nez();
    }
    if (GEP->hasAllZeroIndices())
      return baseSign;
    return SignValue::top();
  }

  if (const auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
    const SignValue cf = querySign(state, Sel->getCondition());
    const SignValue tf = querySign(state, Sel->getTrueValue());
    const SignValue ff = querySign(state, Sel->getFalseValue());
    if (cf.isDefinitelyNonZero())
      return tf;
    if (cf.isEQZ())
      return ff;
    return tf.join(ff);
  }

  if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
    if (Phi->getNumIncomingValues() == 0)
      return SignValue::top();
    SignValue acc = SignValue::bottom();
    for (unsigned i = 0, e = Phi->getNumIncomingValues(); i < e; ++i) {
      acc = acc.join(querySign(state, Phi->getIncomingValue(i)));
      if (acc.isTop())
        break;
    }
    return acc;
  }

  if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
    if (!Cmp->getType()->isIntegerTy(1))
      return SignValue::top();
    const llvm::Value *lhs = Cmp->getOperand(0);
    const llvm::Value *rhs = Cmp->getOperand(1);
    const llvm::CmpInst::Predicate pred = Cmp->getPredicate();
    if (lhs == rhs && !isUndefOrPoison(lhs)) {
      switch (pred) {
      case llvm::CmpInst::ICMP_EQ:
      case llvm::CmpInst::ICMP_SLE:
      case llvm::CmpInst::ICMP_SGE:
      case llvm::CmpInst::ICMP_ULE:
      case llvm::CmpInst::ICMP_UGE:
        return SignValue::gtz();
      case llvm::CmpInst::ICMP_NE:
      case llvm::CmpInst::ICMP_SLT:
      case llvm::CmpInst::ICMP_SGT:
      case llvm::CmpInst::ICMP_ULT:
      case llvm::CmpInst::ICMP_UGT:
        return SignValue::eqz();
      default:
        return SignValue::gez();
      }
    }
    const unsigned opW =
        lhs->getType()->isIntegerTy() ? lhs->getType()->getIntegerBitWidth()
                                      : 64;
    const SignValue ls = querySign(state, lhs);
    const SignValue rs = querySign(state, rhs);
    if (const auto eval = ls.evaluatePredicate(pred, rs, opW))
      return *eval ? SignValue::gtz() : SignValue::eqz();
    return SignValue::gez();
  }

  return SignValue::top();
}

SignDomain::State SignDomain::refineForPredicate(State out,
                                                 const llvm::ICmpInst &cmp,
                                                 bool truthy) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  const llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhs == rhs && !isUndefOrPoison(lhs)) {
    switch (pred) {
    case llvm::CmpInst::ICMP_EQ:
    case llvm::CmpInst::ICMP_SLE:
    case llvm::CmpInst::ICMP_SGE:
    case llvm::CmpInst::ICMP_ULE:
    case llvm::CmpInst::ICMP_UGE:
      return out;
    case llvm::CmpInst::ICMP_NE:
    case llvm::CmpInst::ICMP_SLT:
    case llvm::CmpInst::ICMP_SGT:
    case llvm::CmpInst::ICMP_ULT:
    case llvm::CmpInst::ICMP_UGT:
      return State(true);
    default:
      break;
    }
  }

  const unsigned opW =
      lhs->getType()->isIntegerTy() ? lhs->getType()->getIntegerBitWidth() : 64;
  const SignValue ls = querySign(out, lhs);
  const SignValue rs = querySign(out, rhs);

  auto [newL, newR] = SignValue::refineComparison(pred, ls, rs, opW);
  if (newL.isBottom() || newR.isBottom())
    return State(true);

  // Extra exact refinement when comparing an integer against a ConstantInt
  // (e.g., x <s 1 => LEZ, x >s -1 => GEZ, x >=s 1 => GTZ, x <=s -1 => LTZ).
  auto refineAgainstConst = [&](SignValue &varSign, const llvm::ConstantInt *c,
                                llvm::CmpInst::Predicate p) {
    if (!c || c->getBitWidth() < 2)
      return;
    const llvm::APInt &v = c->getValue();
    switch (p) {
    case llvm::CmpInst::ICMP_SLT:
      if (v.isOne())
        varSign = varSign.meet(SignValue::lez());
      else if (v.isNonPositive())
        varSign = varSign.meet(SignValue::ltz());
      break;
    case llvm::CmpInst::ICMP_SLE:
      if (v.isNegative())
        varSign = varSign.meet(SignValue::ltz());
      else if (v.isZero())
        varSign = varSign.meet(SignValue::lez());
      break;
    case llvm::CmpInst::ICMP_SGT:
      if (v.isAllOnes())
        varSign = varSign.meet(SignValue::gez());
      else if (v.isNonNegative())
        varSign = varSign.meet(SignValue::gtz());
      break;
    case llvm::CmpInst::ICMP_SGE:
      if (v.isStrictlyPositive())
        varSign = varSign.meet(SignValue::gtz());
      else if (v.isZero())
        varSign = varSign.meet(SignValue::gez());
      break;
    case llvm::CmpInst::ICMP_ULT:
      if (v.isOne())
        varSign = varSign.meet(SignValue::eqz());
      else if (v.isNonNegative() && !v.isZero())
        varSign = varSign.meet(SignValue::gez());
      break;
    case llvm::CmpInst::ICMP_ULE:
      if (v.isZero())
        varSign = varSign.meet(SignValue::eqz());
      else if (v.isNonNegative())
        varSign = varSign.meet(SignValue::gez());
      break;
    case llvm::CmpInst::ICMP_UGT:
      if (v.isZero())
        varSign = varSign.meet(SignValue::nez());
      else if (v.isNegative())
        varSign = varSign.meet(SignValue::ltz());
      break;
    case llvm::CmpInst::ICMP_UGE:
      if (!v.isZero())
        varSign = varSign.meet(SignValue::nez());
      if (v.isNegative())
        varSign = varSign.meet(SignValue::ltz());
      break;
    default:
      break;
    }
  };

  if (const auto *rc = llvm::dyn_cast<llvm::ConstantInt>(rhs))
    refineAgainstConst(newL, rc, pred);
  if (const auto *lc = llvm::dyn_cast<llvm::ConstantInt>(lhs))
    refineAgainstConst(newR, lc, llvm::CmpInst::getSwappedPredicate(pred));

  if (newL.isBottom() || newR.isBottom())
    return State(true);

  refineSign(out, lhs, newL);
  if (out.isBottom())
    return out;
  refineSign(out, rhs, newR);
  return out;
}

SignDomain::State SignDomain::refineForCondition(State out,
                                                 const llvm::Value *cond,
                                                 bool truthy, unsigned depth) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : State(true);

  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy);
    if (out.isBottom())
      return out;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      const llvm::Value *op0 = bo->getOperand(0);
      const llvm::Value *op1 = bo->getOperand(1);
      if (bo->getOpcode() == llvm::Instruction::And) {
        if (truthy) {
          out = refineForCondition(std::move(out), op0, true, depth + 1);
          out = refineForCondition(std::move(out), op1, true, depth + 1);
          if (out.isBottom())
            return out;
        } else {
          const SignValue s0 = querySign(out, op0);
          const SignValue s1 = querySign(out, op1);
          if (s0.isDefinitelyNonZero()) {
            out = refineForCondition(std::move(out), op1, false, depth + 1);
            if (out.isBottom())
              return out;
          } else if (s1.isDefinitelyNonZero()) {
            out = refineForCondition(std::move(out), op0, false, depth + 1);
            if (out.isBottom())
              return out;
          }
        }
      } else if (bo->getOpcode() == llvm::Instruction::Or) {
        if (!truthy) {
          out = refineForCondition(std::move(out), op0, false, depth + 1);
          out = refineForCondition(std::move(out), op1, false, depth + 1);
          if (out.isBottom())
            return out;
        } else {
          const SignValue s0 = querySign(out, op0);
          const SignValue s1 = querySign(out, op1);
          if (s0.isEQZ()) {
            out = refineForCondition(std::move(out), op1, true, depth + 1);
            if (out.isBottom())
              return out;
          } else if (s1.isEQZ()) {
            out = refineForCondition(std::move(out), op0, true, depth + 1);
            if (out.isBottom())
              return out;
          }
        }
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        const SignValue s0 = querySign(out, op0);
        const SignValue s1 = querySign(out, op1);
        if (s0.isEQZ() || s0.isDefinitelyNonZero()) {
          const bool flip = s0.isDefinitelyNonZero();
          out = refineForCondition(std::move(out), op1,
                                   flip ? !truthy : truthy, depth + 1);
          if (out.isBottom())
            return out;
        } else if (s1.isEQZ() || s1.isDefinitelyNonZero()) {
          const bool flip = s1.isDefinitelyNonZero();
          out = refineForCondition(std::move(out), op0,
                                   flip ? !truthy : truthy, depth + 1);
          if (out.isBottom())
            return out;
        } else if (op0 == op1 && !isUndefOrPoison(op0) && truthy) {
          return State(true);
        }
      }
    }
  } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
    if (zext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      out = refineForCondition(std::move(out), zext->getOperand(0), truthy,
                               depth + 1);
      if (out.isBottom())
        return out;
      refineSign(out, cond, truthy ? SignValue::gtz() : SignValue::eqz());
      return out;
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(cond)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      out = refineForCondition(std::move(out), sext->getOperand(0), truthy,
                               depth + 1);
      if (out.isBottom())
        return out;
      refineSign(out, cond, truthy ? SignValue::ltz() : SignValue::eqz());
      return out;
    }
  }

  if (cond->getType()->isIntegerTy(1)) {
    refineSign(out, cond, truthy ? SignValue::gtz() : SignValue::eqz());
  } else {
    refineSign(out, cond, truthy ? SignValue::nez() : SignValue::eqz());
  }
  return out;
}

SignDomain::State SignDomain::refineForSwitch(const Transition &t, State out,
                                              const llvm::SwitchInst &sw) {
  const llvm::Value *cond = sw.getCondition();
  const llvm::BasicBlock *target = t.target;
  if (!target || !cond)
    return out;
  if (sw.getDefaultDest() == target) {
    bool excludesZero = false;
    bool excludesOne = false;
    for (const auto &ch : sw.cases()) {
      if (ch.getCaseSuccessor() == target)
        continue;
      if (ch.getCaseValue()->isZero())
        excludesZero = true;
      else if (ch.getCaseValue()->isOne())
        excludesOne = true;
    }
    if (excludesZero)
      refineSign(out, cond, SignValue::nez());
    if (!out.isBottom() && cond->getType()->isIntegerTy(1) && excludesOne)
      refineSign(out, cond, SignValue::eqz());
    return out;
  }

  SignValue acc = SignValue::bottom();
  bool hasCases = false;
  for (const auto &ch : sw.cases()) {
    if (ch.getCaseSuccessor() != target)
      continue;
    acc = acc.join(SignValue::fromAPInt(ch.getCaseValue()->getValue()));
    hasCases = true;
  }
  if (hasCases)
    refineSign(out, cond, acc);
  return out;
}

SignDomain::State SignDomain::refineForTakenEdge(const Transition &t,
                                                 State out) {
  if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
      !t.landsAtBlockEntry())
    return out;
  const llvm::Instruction *term = t.source->getTerminator();
  if (const auto *br = llvm::dyn_cast<llvm::BranchInst>(term)) {
    if (!br->isConditional())
      return out;
    if (br->getSuccessor(0) == br->getSuccessor(1))
      return br->getSuccessor(0) == t.target ? out : State(true);
    if (br->getSuccessor(0) == t.target)
      return refineForCondition(std::move(out), br->getCondition(), true);
    if (br->getSuccessor(1) == t.target)
      return refineForCondition(std::move(out), br->getCondition(), false);
    return State(true);
  }
  if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term))
    return refineForSwitch(t, std::move(out), *sw);
  return out;
}

SignDomain::State SignDomain::applyIncomingPhis(const Transition &t,
                                                State out) {
  if (out.isBottom() || !t.source)
    return out;
  if (!t.target) {
    if (t.stopBefore == nullptr && t.targetOrdinal == 0 &&
        t.source->getParent() && !t.source->getParent()->empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          out.set(&t.source->getParent()->getEntryBlock(),
                  querySign(out, ret->getReturnValue()));
        }
      }
    }
    return out;
  }
  if (!t.landsAtBlockEntry())
    return out;
  std::vector<std::pair<const llvm::PHINode *, SignValue>> updates;
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    const int idx =
        phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
    const llvm::Value *inc =
        idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx)) : nullptr;
    updates.emplace_back(phi, querySign(out, inc));
  }
  for (const auto &u : updates)
    out.set(u.first, u.second);
  return out;
}

SignValue SignDomain::returnedSign(const llvm::Function &callee,
                                   const State &calleeSummary) {
  if (!callee.empty()) {
    const SignValue slot = calleeSummary.get(&callee.getEntryBlock());
    if (!slot.isTop())
      return slot;
  }
  SignValue result = SignValue::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    result = result.join(querySign(calleeSummary, ret->getReturnValue()));
    sawReturn = true;
    if (result.isTop())
      break;
  }
  return sawReturn ? result : SignValue::top();
}

SignDomain::State SignDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                                  const State &in) const {
  return applyBlockWiseHavoc(bb, in, nullptr, nullptr);
}

SignDomain::State
SignDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in,
                                const llvm::Instruction *segmentStart,
                                const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || !bb)
    return in;
  State out = in;
  const llvm::Function &F = *bb->getParent();
  const HeapRegionOracle *O = resolveOracle(F.getParent());
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();
  auto havocNonConfined = [&]() {
    out.regionMemory().eraseIf([&](const RegionKey &k) {
      return !O->isStrictlyLocalTo(k.regionId, F);
    });
    for (auto zit = out.zeroInitRegions().begin();
         zit != out.zeroInitRegions().end();) {
      if (!O->isStrictlyLocalTo(*zit, F))
        zit = out.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  };
  auto it = segmentStart ? segmentStart->getIterator() : bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;
  for (; it != bb->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.regionMemory().clear();
      out.zeroInitRegions().clear();
    }
    if (O) {
      if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
        if (ts.isScalable()) {
          havocNonConfined();
        } else {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(),
              SI->getValueOperand()->getType());
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            for (const RegionKey &rk : ra.targets)
              out.zeroInitRegions().erase(rk.regionId);
            out.regionMemory().havocRegions(ra.targets);
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          }
        }
      } else if (llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          out.regionMemory().havocRegionId(ra.targets.front().regionId);
          out.zeroInitRegions().erase(ra.targets.front().regionId);
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory) {
          havocNonConfined();
        } else if (!eff.modifiedRegions.empty()) {
          out.regionMemory().havocRegions(eff.modifiedRegions);
          for (const RegionKey &mk : eff.modifiedRegions)
            out.zeroInitRegions().erase(mk.regionId);
        }
      }
    }
    if (I.getType()->isVoidTy())
      continue;
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy())
      out.set(&I, SignValue::top());
  }
  return out;
}

SignDomain::State SignDomain::post(const Transition &t, const State &in) const {
  if (in.isBottom())
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;

  if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)) {
    State out = applyBlockWiseHavoc(t.source, in, t.segmentStart, t.stopBefore);
    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }

  State out = in;
  const llvm::Function &F = *t.source->getParent();
  const HeapRegionOracle *O = resolveOracle(F.getParent());
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();

  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O) {
      if (!CB.getType()->isVoidTy() &&
          (CB.getType()->isIntegerTy() || CB.getType()->isPointerTy()))
        out.set(&CB, SignValue::top());
      return;
    }
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      out.regionMemory().eraseIf([&](const RegionKey &k) {
        return !O->isStrictlyLocalTo(k.regionId, F);
      });
      for (auto zit = out.zeroInitRegions().begin();
           zit != out.zeroInitRegions().end();) {
        if (!O->isStrictlyLocalTo(*zit, F))
          zit = out.zeroInitRegions().erase(zit);
        else
          ++zit;
      }
    } else if (!eff.modifiedRegions.empty()) {
      out.regionMemory().havocRegions(eff.modifiedRegions);
      for (const RegionKey &mk : eff.modifiedRegions)
        out.zeroInitRegions().erase(mk.regionId);
    }
    if (eff.updatesOptind && eff.optindRegion) {
      out.regionMemory().strongUpdate(*eff.optindRegion, SignValue::gtz());
    }
    if (eff.returnsZeroInitialized && CB.getType()->isPointerTy()) {
      ResolvedAccess ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          ra.targets.size() == 1 && !ra.targets.front().isSummary)
        out.zeroInitRegions().insert(ra.targets.front().regionId);
    }
    if (CB.getType()->isPointerTy()) {
      const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
      if (!pof.mayBeNull) {
        out.set(&CB, SignValue::nez());
      } else if (eff.returnsAliasToArg0 && !eff.returnsArg0OrNull &&
                 CB.arg_size() >= 1) {
        out.set(&CB, querySign(out, CB.getArgOperand(0)));
      } else {
        out.set(&CB, SignValue::top());
      }
    } else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64) {
      Interval iv{eff.returnIntMin, eff.returnIntMax, false};
      out.set(&CB, SignValue::fromInterval(iv));
    }
  };

  auto it =
      t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.regionMemory().clear();
      out.zeroInitRegions().clear();
    }
    if (I.getType()->isVoidTy()) {
      if (O && llvm::isa<llvm::StoreInst>(&I)) {
        const auto *SI = llvm::cast<llvm::StoreInst>(&I);
        llvm::Type *valTy = SI->getValueOperand()->getType();
        const auto ts = dl.getTypeStoreSize(valTy);
        if (!ts.isScalable()) {
          const SignValue vf = SI->isVolatile()
                                   ? SignValue::top()
                                   : querySign(out, SI->getValueOperand());
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(), valTy);
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            for (const RegionKey &rk : ra.targets)
              out.zeroInitRegions().erase(rk.regionId);
            out.regionMemory().store(ra.targets, vf);
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            out.regionMemory().eraseIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
            for (auto zit = out.zeroInitRegions().begin();
                 zit != out.zeroInitRegions().end();) {
              if (!O->isStrictlyLocalTo(*zit, F))
                zit = out.zeroInitRegions().erase(zit);
              else
                ++zit;
            }
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        bool isAssume = false;
        const llvm::Value *calleeOp =
            CB->getCalledOperand()
                ? CB->getCalledOperand()->stripPointerCasts()
                : nullptr;
        if (const auto *callee =
                llvm::dyn_cast_or_null<llvm::Function>(calleeOp)) {
          llvm::StringRef cname = callee->getName();
          if ((cname == "llvm.assume" || cname == "__VERIFIER_assume" ||
               cname == "__CPROVER_assume") &&
              CB->arg_size() >= 1) {
            isAssume = true;
            out = refineForCondition(std::move(out), CB->getArgOperand(0), true);
            if (out.isBottom())
              return out;
          }
        }
        if (!isAssume)
          applyCallEffect(*CB);
      }
      continue;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      applyCallEffect(*CB);
      if (out.isBottom())
        return out;
      continue;
    }
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      if (O && llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          out.regionMemory().havocRegionId(ra.targets.front().regionId);
          out.zeroInitRegions().erase(ra.targets.front().regionId);
        }
        out.set(&I, SignValue::nez());
      } else if (O && llvm::isa<llvm::LoadInst>(&I)) {
        const auto *LI = llvm::cast<llvm::LoadInst>(&I);
        const auto ts = dl.getTypeStoreSize(LI->getType());
        SignValue loaded = SignValue::top();
        if (!LI->isVolatile() && !ts.isScalable()) {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, LI->getPointerOperand(), ts.getFixedSize(), LI->getType());
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            loaded = SignValue::bottom();
            for (const RegionKey &k : ra.targets) {
              if (!k.isValid()) {
                loaded = SignValue::top();
                break;
              }
              SignValue lf = out.regionMemory().lookup(k);
              if (lf.isTop() && k.offset >= 0 && k.size > 0) {
                if (out.zeroInitRegions().count(k.regionId) != 0) {
                  lf = SignValue::eqz();
                } else if (auto init = O->lookupGlobalInitForRegion(
                               k, /*atProgramEntry=*/false, LI->getType())) {
                  if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                    lf = SignValue::eqz();
                  } else if (init->kind == ConstantScalarInit::Kind::Pointer) {
                    const auto *GV =
                        llvm::dyn_cast_or_null<llvm::GlobalValue>(
                            init->ptrTarget);
                    if (GV && !GV->hasExternalWeakLinkage())
                      lf = SignValue::nez();
                  } else if (init->kind == ConstantScalarInit::Kind::Integer) {
                    lf = SignValue::fromAPInt(init->intVal);
                  }
                }
              }
              loaded = loaded.join(lf);
              if (loaded.isTop())
                break;
            }
          }
        }
        out.set(&I, loaded);
      } else {
        out.set(&I, transferInstruction(I, out));
      }
      if (out.isBottom())
        return out;
    }
  }

  out = refineForTakenEdge(t, std::move(out));
  return applyIncomingPhis(t, std::move(out));
}

SignDomain::State SignDomain::postCall(const Transition &t,
                                       const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Module *M =
      t.callee ? t.callee->getParent()
               : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  callerState.values().forEach([&](const llvm::Value *v, const SignValue &sv) {
    if (!isFunctionLocalValue(caller, v))
      projected.set(v, sv);
  });
  projected.regionMemory() = callerState.regionMemory();
  projected.zeroInitRegions() = callerState.zeroInitRegions();
  if (O) {
    projected.regionMemory().eraseIf([&](const RegionKey &k) {
      return (caller && O->isStrictlyLocalTo(k.regionId, *caller)) ||
             O->isLocalAllocaOf(k.regionId, *t.callee);
    });
    for (auto zit = projected.zeroInitRegions().begin();
         zit != projected.zeroInitRegions().end();) {
      if ((caller && O->isStrictlyLocalTo(*zit, *caller)) ||
          O->isLocalAllocaOf(*zit, *t.callee))
        zit = projected.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  }
  unsigned actualIdx = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIdx >= t.call->arg_size())
      break;
    const SignValue sv =
        querySign(callerState, t.call->getArgOperand(actualIdx));
    if (!sv.isTop())
      projected.set(&formal, sv);
    else if (formal.getType()->isPointerTy() &&
             (formal.hasNonNullAttr() ||
              formal.getDereferenceableBytes() > 0))
      projected.set(&formal, SignValue::nez());
    ++actualIdx;
  }
  return projected;
}

SignDomain::State SignDomain::postReturn(const Transition &t,
                                         const State &callerState,
                                         const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const HeapRegionOracle *O =
      callee ? resolveOracle(callee->getParent()) : oracle_;
  calleeSummary.values().forEach(
      [&](const llvm::Value *v, const SignValue &sv) {
        if (!isFunctionLocalValue(callee, v))
          out.set(v, sv);
      });
  out.regionMemory() = calleeSummary.regionMemory();
  out.zeroInitRegions() = calleeSummary.zeroInitRegions();
  if (O) {
    auto privateFrame = [&](uint32_t id) {
      return (callee && O->isLocalAllocaOf(id, *callee)) ||
             (caller && O->isStrictlyLocalTo(id, *caller));
    };
    out.regionMemory().eraseIf(
        [&](const RegionKey &k) { return privateFrame(k.regionId); });
    for (auto zit = out.zeroInitRegions().begin();
         zit != out.zeroInitRegions().end();) {
      if (privateFrame(*zit))
        zit = out.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  }
  if (O && caller) {
    std::set<uint32_t> privateRegions;
    for (const auto &kv : callerState.regionMemory().entries()) {
      if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
        privateRegions.insert(kv.first.regionId);
    }
    for (const auto &kv : callerState.regionMemory().smashedEntries()) {
      if (O->isStrictlyLocalTo(kv.first, *caller))
        privateRegions.insert(kv.first);
    }
    for (uint32_t zid : callerState.zeroInitRegions()) {
      if (O->isStrictlyLocalTo(zid, *caller)) {
        privateRegions.insert(zid);
        out.zeroInitRegions().insert(zid);
      }
    }
    for (uint32_t region : privateRegions)
      out.regionMemory().copyRegionFrom(callerState.regionMemory(), region);
  }
  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    out.set(t.call, returnedSign(*callee, calleeSummary));
  }
  return out;
}

const HeapRegionOracle *SignDomain::resolveOracle(const llvm::Module *M) const {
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

//===----------------------------------------------------------------------===//
// ReducedSignExplicitValueDomain (Crab sign_constant_domain analogue)
//===----------------------------------------------------------------------===//

void ReducedSignExplicitValueState::print(llvm::raw_ostream &out) const {
  if (isBottom()) {
    out << "ReducedSignExplicitValueState(Bottom)";
    return;
  }
  out << "ReducedSignExplicitValueState(";
  sign.print(out);
  out << ", explicitCount=" << explicitVal.map_.size() << ")";
}

void ReducedSignExplicitValueDomain::reduceVariable(State &state,
                                                    const llvm::Value *v) {
  if (state.isBottom() || !v || llvm::isa<llvm::Constant>(v))
    return;
  SignValue sv = SignDomain::querySign(state.sign, v);
  ExplicitValue ev =
      state.explicitVal.get(v).value_or(ExplicitValue::top());
  if (sv.isBottom() || ev.isBottom()) {
    state.setBottom(true);
    return;
  }

  // Constant -> Sign
  if (ev.isConstant()) {
    const SignValue cSign = explicitToSign(ev, v->getType());
    const SignValue tightened = sv.meet(cSign);
    if (tightened.isBottom()) {
      state.setBottom(true);
      return;
    }
    state.sign.set(v, tightened);
    sv = tightened;
  }

  // Sign EQZ -> Constant 0
  if (sv.isEQZ()) {
    ExplicitValue zeroVal = ExplicitValue::top();
    if (v->getType()->isIntegerTy()) {
      zeroVal = ExplicitValue::constant(
          llvm::APInt(v->getType()->getIntegerBitWidth(), 0));
    } else if (v->getType()->isPointerTy() &&
               v->getType()->getPointerAddressSpace() == 0) {
      zeroVal = ExplicitValue::constant(int64_t{0});
    }
    if (!zeroVal.isTop()) {
      const ExplicitValue tightenedEv = ev.meet(zeroVal);
      if (tightenedEv.isBottom()) {
        state.setBottom(true);
        return;
      }
      state.explicitVal.set(v, tightenedEv);
    }
  }
}

void ReducedSignExplicitValueDomain::reduce(State &state) {
  if (state.isBottom())
    return;

  std::unordered_set<const llvm::Value *> vars;
  state.sign.values().forEach([&](const llvm::Value *v, const SignValue &) {
    if (!llvm::isa<llvm::Constant>(v))
      vars.insert(v);
  });
  for (const auto &kv : state.explicitVal.map_) {
    if (kv.first && !llvm::isa<llvm::Constant>(kv.first))
      vars.insert(kv.first);
  }
  for (const llvm::Value *v : vars) {
    reduceVariable(state, v);
    if (state.isBottom())
      return;
  }

  // Bidirectional reduction on region memory entries.
  bool conflict = false;
  auto signMeet = [&](const SignValue &a, const SignValue &b) -> SignValue {
    SignValue m = a.meet(b);
    if (m.isBottom())
      conflict = true;
    return m;
  };
  auto evMeet = [&](const ExplicitValue &a,
                    const ExplicitValue &b) -> ExplicitValue {
    ExplicitValue m = a.meet(b);
    if (m.isBottom())
      conflict = true;
    return m;
  };

  for (const auto &kv : state.explicitVal.regionMemory().entries()) {
    if (!kv.second.isConstant())
      continue;
    const SignValue cSign = explicitToSign(kv.second, nullptr);
    state.sign.regionMemory().refineCellWithFn(kv.first, cSign, signMeet);
    if (conflict) {
      state.setBottom(true);
      return;
    }
  }

  for (const auto &kv : state.sign.regionMemory().entries()) {
    if (!kv.second.isEQZ())
      continue;
    state.explicitVal.regionMemory().refineCellWithFn(
        kv.first, ExplicitValue::constant(int64_t{0}), evMeet);
    if (conflict) {
      state.setBottom(true);
      return;
    }
  }
}

bool ReducedSignExplicitValueDomain::leq(const State &a, const State &b) const {
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  return signDomain_.leq(a.sign, b.sign) &&
         explicitDomain_.leq(a.explicitVal, b.explicitVal);
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::join(const State &a, const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State res(signDomain_.join(a.sign, b.sign),
            explicitDomain_.join(a.explicitVal, b.explicitVal));
  reduce(res);
  return res;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::meet(const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  State res(signDomain_.meet(a.sign, b.sign),
            explicitDomain_.meet(a.explicitVal, b.explicitVal));
  reduce(res);
  return res;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::post(const Transition &t,
                                     const State &in) const {
  if (in.isBottom())
    return bottom();
  State res(signDomain_.post(t, in.sign),
            explicitDomain_.post(t, in.explicitVal));
  reduce(res);
  return res;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::postCall(const Transition &t,
                                         const State &callerState) const {
  if (callerState.isBottom())
    return bottom();
  State res(signDomain_.postCall(t, callerState.sign),
            explicitDomain_.postCall(t, callerState.explicitVal));
  reduce(res);
  return res;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::postReturn(const Transition &t,
                                           const State &callerState,
                                           const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State res(
      signDomain_.postReturn(t, callerState.sign, calleeSummary.sign),
      explicitDomain_.postReturn(t, callerState.explicitVal,
                                 calleeSummary.explicitVal));
  reduce(res);
  return res;
}

SignValue ReducedSignExplicitValueDomain::querySign(const State &state,
                                                    const llvm::Value *v) {
  if (state.isBottom())
    return SignValue::bottom();
  SignValue sv = SignDomain::querySign(state.sign, v);
  if (const auto ev = state.explicitVal.get(v)) {
    if (ev->isConstant())
      sv = sv.meet(explicitToSign(*ev, v ? v->getType() : nullptr));
  }
  return sv;
}

std::optional<int64_t>
ReducedSignExplicitValueDomain::queryConstant(const State &state,
                                              const llvm::Value *v) {
  if (state.isBottom() || !v)
    return std::nullopt;
  if (auto c = ExplicitValueDomain::queryConstant(state.explicitVal, v))
    return c;
  if (SignDomain::querySign(state.sign, v).isEQZ())
    return int64_t{0};
  return std::nullopt;
}

std::optional<llvm::APInt>
ReducedSignExplicitValueDomain::queryAPIntConstant(const State &state,
                                                   const llvm::Value *v) {
  if (state.isBottom() || !v)
    return std::nullopt;
  if (auto ap = ExplicitValueDomain::queryAPIntConstant(state.explicitVal, v))
    return ap;
  if (v->getType()->isIntegerTy() &&
      SignDomain::querySign(state.sign, v).isEQZ())
    return llvm::APInt(v->getType()->getIntegerBitWidth(), 0);
  return std::nullopt;
}

Interval ReducedSignExplicitValueDomain::queryInterval(const State &state,
                                                       const llvm::Value *v) {
  if (state.isBottom())
    return Interval::bottom();
  if (auto c = queryConstant(state, v))
    return Interval::point(*c);
  return SignDomain::queryInterval(state.sign, v);
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::assumeCondition(const State &in,
                                                const llvm::Value *condition,
                                                bool truthy) const {
  if (in.isBottom())
    return bottom();
  State res(signDomain_.assumeCondition(in.sign, condition, truthy),
            explicitDomain_.assumeCondition(in.explicitVal, condition, truthy));
  reduce(res);
  return res;
}

std::vector<const llvm::Value *>
ReducedSignExplicitValueDomain::trackedVariables(const State &state) {
  std::set<const llvm::Value *, std::less<const llvm::Value *>> seen;
  for (const llvm::Value *v : SignDomain::trackedVariables(state.sign))
    seen.insert(v);
  for (const llvm::Value *v :
       ExplicitValueDomain::trackedVariables(state.explicitVal))
    seen.insert(v);
  return {seen.begin(), seen.end()};
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::forget(State s, const llvm::Value *v) const {
  if (isBottom(s))
    return bottom();
  s.sign = signDomain_.forget(std::move(s.sign), v);
  s.explicitVal = explicitDomain_.forget(std::move(s.explicitVal), v);
  return s;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::forget(
    State s, const std::vector<const llvm::Value *> &vars) const {
  if (isBottom(s))
    return bottom();
  s.sign = signDomain_.forget(std::move(s.sign), vars);
  s.explicitVal = explicitDomain_.forget(std::move(s.explicitVal), vars);
  return s;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::project(
    State s, const std::set<const llvm::Value *> &keep) const {
  if (isBottom(s))
    return bottom();
  s.sign = signDomain_.project(std::move(s.sign), keep);
  s.explicitVal = explicitDomain_.project(std::move(s.explicitVal), keep);
  return s;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (isBottom(s) || names.empty())
    return s;
  s.sign = signDomain_.rename(std::move(s.sign), names);
  s.explicitVal = explicitDomain_.rename(std::move(s.explicitVal), names);
  return s;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::expand(State s, const llvm::Value *var,
                                       const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (isBottom(s) || var == newVar)
    return s;
  s.sign = signDomain_.expand(std::move(s.sign), var, newVar);
  s.explicitVal = explicitDomain_.expand(std::move(s.explicitVal), var, newVar);
  reduceVariable(s, newVar);
  return s;
}

ReducedSignExplicitValueDomain::State
ReducedSignExplicitValueDomain::minimize(State s) const {
  if (isBottom(s))
    return bottom();
  s.sign = signDomain_.minimize(std::move(s.sign));
  s.explicitVal = explicitDomain_.minimize(std::move(s.explicitVal));
  reduce(s);
  return s;
}

} // namespace plasma
} // namespace lotus
