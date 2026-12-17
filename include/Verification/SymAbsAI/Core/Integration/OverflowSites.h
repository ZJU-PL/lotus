#pragma once

#include "llvm/IR/Operator.h"

namespace symabs_ai {

// Keep PLASMA's block selection, unreachable reports and both checking
// backends in sync. OverflowingBinaryOperator covers add, sub, mul and shl.
inline bool isSignedOverflowSite(const llvm::Instruction &I) {
  if (const auto *op = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(&I))
    return op->hasNoSignedWrap();
  return I.getOpcode() == llvm::Instruction::SDiv ||
         I.getOpcode() == llvm::Instruction::SRem;
}

inline bool isUnsignedOverflowSite(const llvm::Instruction &I) {
  // The explicit unsigned checker also audits unflagged add/sub/mul.
  // Plain shifts, however, may intentionally discard high bits.
  const auto *op = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(&I);
  return op && (I.getOpcode() != llvm::Instruction::Shl ||
                op->hasNoUnsignedWrap());
}

} // namespace symabs_ai
