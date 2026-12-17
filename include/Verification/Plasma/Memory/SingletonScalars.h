//===-- SingletonScalars.h - SSA names of unique global cells ----*- C++ -*-===//
#pragma once

#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include "llvm/ADT/DenseMap.h"

namespace lotus::plasma {

/// Native scalar domains use mathematical Booleans, never -1 for i1 true.
/// Callers have already restricted integer initializers to at most 64 bits.
inline int64_t nativeScalarValue(const llvm::APInt &value) {
  return value.getBitWidth() == 1 ? int64_t(!value.isZero())
                                  : value.getSExtValue();
}

/// Register view of integer and Boolean SeaDSA singleton regions. The names
/// are existing SSA values, not synthetic instructions in the user's module.
/// No match means that the ordinary flow-sensitive region state must be used.
class SingletonScalars {
public:
  explicit SingletonScalars(const HeapRegionOracle &oracle);

  const llvm::Value *forwardedValue(const llvm::LoadInst &load) const {
    return sources_.lookup(&load);
  }

private:
  llvm::DenseMap<const llvm::LoadInst *, const llvm::Value *> sources_;
};

inline const llvm::Value *singletonLoadSource(const HeapRegionOracle *oracle,
                                              const llvm::LoadInst &load) {
  if (!oracle || !load.isSimple() || !load.getType()->isIntegerTy() ||
      load.getType()->getIntegerBitWidth() > 64)
    return nullptr;
  const auto *view = oracle->singletonScalars();
  return view ? view->forwardedValue(load) : nullptr;
}

} // namespace lotus::plasma
