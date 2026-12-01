#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"

#include "Verification/Sifa/Domain/Primitives/IntervalValue.h"

namespace lotus {
namespace sifa {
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
// Empty results denote exclusively poison/undefined executions. Until Sifa
// models poison separately, keep these as top rather than pruning a path.
template <typename Query>
std::optional<Interval> transfer(const llvm::Instruction &inst, Query query) {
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
    if (const auto *overflow =
            llvm::dyn_cast<llvm::OverflowingBinaryOperator>(binary)) {
      if (overflow->hasNoSignedWrap())
        flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
      if (overflow->hasNoUnsignedWrap())
        flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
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

} // namespace machine_integer
} // namespace sifa
} // namespace lotus
