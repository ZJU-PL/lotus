#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"

#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MachineInt.h"

namespace lotus {
namespace plasma {
namespace machine_integer {

// Native scalar states use signed values, except i1 which uses 0/1. Wider
// integers are deliberately approximated by top, never silently truncated.
inline Interval range(unsigned bits) {
  if (!bits || bits > 64)
    return Interval::top();
  if (bits == 1)
    return {0, 1, false};
  return {llvm::APInt::getSignedMinValue(bits).getSExtValue(),
          llvm::APInt::getSignedMaxValue(bits).getSExtValue(), false};
}

/// Unsigned value range for an integer bit-width, represented in the native
/// signed interval carrier.  Width 64 cannot represent the upper half in an
/// int64_t endpoint, so it deliberately remains half-unbounded.
inline Interval unsignedRange(unsigned bits) {
  if (!bits || bits > 64)
    return Interval::top();
  if (bits == 1)
    return {0, 1, false};
  if (bits == 64)
    return {0, std::nullopt, false};
  return {0, static_cast<int64_t>((uint64_t{1} << bits) - 1), false};
}

/// Project a signed interval to the corresponding unsigned bit-pattern
/// interval.  This is a hull projection when the signed interval crosses zero
/// or when the unsigned endpoint is not representable by int64_t.
inline Interval toUnsignedInterval(const Interval &value, unsigned bits) {
  if (value.isBottom() || !bits || bits > 64)
    return value.isBottom() ? Interval::bottom() : Interval::top();
  if (bits == 1)
    return value.intersect(unsignedRange(bits));
  if (value.lo && *value.lo >= 0)
    return value.intersect(unsignedRange(bits));
  if (value.hi && *value.hi < 0 && bits < 64) {
    const int64_t modulus = static_cast<int64_t>(uint64_t{1} << bits);
    return {modulus + *value.lo, modulus + *value.hi, false};
  }
  return unsignedRange(bits);
}

inline llvm::ConstantRange toRange(const Interval &value, unsigned bits) {
  if (value.isBottom())
    return llvm::ConstantRange::getEmpty(bits);
  if (!bits || bits > 64)
    return llvm::ConstantRange::getFull(bits);
  const Interval bounded = value.intersect(range(bits));
  if (bounded.isBottom())
    return llvm::ConstantRange::getEmpty(bits);
  llvm::APInt lo(bits, static_cast<uint64_t>(*bounded.lo));
  llvm::APInt hi(bits, static_cast<uint64_t>(*bounded.hi));
  return llvm::ConstantRange::getNonEmpty(lo, hi + 1);
}

inline Interval fromRange(const llvm::ConstantRange &value) {
  if (value.isEmptySet())
    return Interval::bottom();
  if (value.getBitWidth() > 64)
    return Interval::top();
  if (value.getBitWidth() == 1)
    return {static_cast<int64_t>(value.getUnsignedMin().getZExtValue()),
            static_cast<int64_t>(value.getUnsignedMax().getZExtValue()), false};
  return {value.getSignedMin().getSExtValue(),
          value.getSignedMax().getSExtValue(), false};
}

// Return nullopt for instructions outside the scalar integer vocabulary.
// Empty results denote exclusively poison/undefined executions. Until Plasma
// models poison separately, keep these as top rather than pruning a path.
template <typename Query>
std::optional<Interval> transfer(const llvm::Instruction &inst, Query query,
                                 WrapPolicy policy = WrapPolicy::AssumeNoUB) {
  if (!inst.getType()->isIntegerTy())
    return std::nullopt;
  const unsigned bits = inst.getType()->getIntegerBitWidth();
  if (bits > 64)
    return Interval::top();
  std::optional<llvm::ConstantRange> result;
  if (const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
    if (inst.getOperand(0) == inst.getOperand(1) &&
        !llvm::isa<llvm::UndefValue>(inst.getOperand(0)) &&
        !llvm::isa<llvm::PoisonValue>(inst.getOperand(0))) {
      if (binary->getOpcode() == llvm::Instruction::Sub ||
          binary->getOpcode() == llvm::Instruction::Xor)
        return Interval::point(0);
      if (binary->getOpcode() == llvm::Instruction::And ||
          binary->getOpcode() == llvm::Instruction::Or)
        return query(inst.getOperand(0));
    }
    const auto lhs = toRange(query(inst.getOperand(0)), bits);
    const auto rhs = toRange(query(inst.getOperand(1)), bits);
    unsigned flags = 0;
    if (policy == WrapPolicy::AssumeNoUB) {
      if (const auto *overflow =
              llvm::dyn_cast<llvm::OverflowingBinaryOperator>(binary)) {
        if (overflow->hasNoSignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
        if (overflow->hasNoUnsignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
      }
    }
    result = flags ? lhs.overflowingBinaryOp(binary->getOpcode(), rhs, flags)
                   : lhs.binaryOp(binary->getOpcode(), rhs);
  } else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(&inst)) {
    if (!cast->getSrcTy()->isIntegerTy())
      return std::nullopt;
    result = toRange(query(inst.getOperand(0)),
                     cast->getSrcTy()->getIntegerBitWidth())
                 .castOp(cast->getOpcode(), bits);
  }
  if (!result)
    return std::nullopt;
  return result->isEmptySet() ? range(bits) : fromRange(*result);
}

/// Strict variant of `transfer` that returns Interval::bottom() on empty
/// inputs or guaranteed UB (division/remainder by zero, signed MIN / -1,
/// shift amount >= bitwidth, or empty ConstantRange under the chosen policy).
template <typename Query>
std::optional<Interval>
transferStrict(const llvm::Instruction &inst, Query query,
               WrapPolicy policy = WrapPolicy::StrictWrapping) {
  if (!inst.getType()->isIntegerTy())
    return std::nullopt;
  const unsigned bits = inst.getType()->getIntegerBitWidth();
  if (bits > 64)
    return Interval::top();
  std::optional<llvm::ConstantRange> result;
  if (const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
    const Interval lhsIv = query(inst.getOperand(0));
    const Interval rhsIv = query(inst.getOperand(1));
    if (lhsIv.isBottom() || rhsIv.isBottom())
      return Interval::bottom();
    if (inst.getOperand(0) == inst.getOperand(1) &&
        !llvm::isa<llvm::UndefValue>(inst.getOperand(0)) &&
        !llvm::isa<llvm::PoisonValue>(inst.getOperand(0))) {
      if (binary->getOpcode() == llvm::Instruction::Sub ||
          binary->getOpcode() == llvm::Instruction::Xor)
        return Interval::point(0);
      if (binary->getOpcode() == llvm::Instruction::And ||
          binary->getOpcode() == llvm::Instruction::Or)
        return lhsIv;
    }
    const auto lhs = toRange(lhsIv, bits);
    const auto rhs = toRange(rhsIv, bits);
    if (lhs.isEmptySet() || rhs.isEmptySet())
      return Interval::bottom();
    const unsigned opc = binary->getOpcode();
    if (opc == llvm::Instruction::UDiv || opc == llvm::Instruction::URem) {
      if (rhs.isSingleElement() && rhs.getSingleElement()->isZero())
        return Interval::bottom();
    } else if (opc == llvm::Instruction::SDiv ||
               opc == llvm::Instruction::SRem) {
      if (rhs.isSingleElement() && rhs.getSingleElement()->isZero())
        return Interval::bottom();
      if (lhs.isSingleElement() && lhs.getSingleElement()->isMinSignedValue() &&
          rhs.isSingleElement() && rhs.getSingleElement()->isAllOnes())
        return Interval::bottom();
    } else if (opc == llvm::Instruction::Shl ||
               opc == llvm::Instruction::LShr ||
               opc == llvm::Instruction::AShr) {
      if (rhs.getUnsignedMin().uge(bits))
        return Interval::bottom();
    }
    unsigned flags = 0;
    if (policy == WrapPolicy::AssumeNoUB) {
      if (const auto *overflow =
              llvm::dyn_cast<llvm::OverflowingBinaryOperator>(binary)) {
        if (overflow->hasNoSignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
        if (overflow->hasNoUnsignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
      }
    }
    result = flags ? lhs.overflowingBinaryOp(binary->getOpcode(), rhs, flags)
                   : lhs.binaryOp(binary->getOpcode(), rhs);
  } else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(&inst)) {
    if (!cast->getSrcTy()->isIntegerTy())
      return std::nullopt;
    const Interval srcIv = query(inst.getOperand(0));
    if (srcIv.isBottom())
      return Interval::bottom();
    const auto src = toRange(srcIv, cast->getSrcTy()->getIntegerBitWidth());
    if (src.isEmptySet())
      return Interval::bottom();
    result = src.castOp(cast->getOpcode(), bits);
  }
  if (!result)
    return std::nullopt;
  return result->isEmptySet() ? Interval::bottom() : fromRange(*result);
}

} // namespace machine_integer
} // namespace plasma
} // namespace lotus
