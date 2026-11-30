#pragma once

#include "llvm/IR/Instructions.h"

namespace lotus {
namespace sifa {

// Every memory-writing instruction must either have a transfer or invalidate
// memory facts. In particular, an atomic result being unknown does not account
// for the write performed by atomicrmw/cmpxchg. Without an oracle, even
// ordinary stores and calls cannot preserve a manually supplied memory
// environment.
inline bool needsConservativeMemoryHavoc(const llvm::Instruction &inst,
                                         bool hasOracle) {
  if (!inst.mayWriteToMemory())
    return false;
  if (!hasOracle)
    return true;
  if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst))
    return llvm::isa<llvm::ScalableVectorType>(
        store->getValueOperand()->getType());
  return !llvm::isa<llvm::CallBase>(inst);
}

} // namespace sifa
} // namespace lotus
