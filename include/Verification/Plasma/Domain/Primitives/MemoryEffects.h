#pragma once

#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"

#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <cstdint>
#include <optional>

namespace lotus {
namespace plasma {

/// Describes a targeted memory write whose pointer and fixed byte width are
/// directly extractable from the instruction (e.g. atomicrmw, cmpxchg).
struct TargetedMemoryWrite {
  const llvm::Value *pointer = nullptr;
  uint64_t accessBytes = 0;
  llvm::Type *accessType = nullptr;
  bool isAtomic = false;
};

/// Extract targeted pointer/width metadata for non-scalable atomic memory
/// read-modify-write instructions (`atomicrmw` and `cmpxchg`) so oracle-aware
/// domains can invalidate ONLY the targeted region(s) instead of wiping all
/// memory.
inline std::optional<TargetedMemoryWrite>
getTargetedAtomicWrite(const llvm::Instruction &inst,
                       const llvm::DataLayout &dl) {
  if (const auto *armw = llvm::dyn_cast<llvm::AtomicRMWInst>(&inst)) {
    llvm::Type *valTy = armw->getValOperand()->getType();
    if (!valTy || !valTy->isSized())
      return std::nullopt;
    const llvm::TypeSize ts = dl.getTypeStoreSize(valTy);
    if (ts.isScalable())
      return std::nullopt;
    return TargetedMemoryWrite{armw->getPointerOperand(), ts.getFixedSize(),
                               valTy, true};
  }
  if (const auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&inst)) {
    llvm::Type *valTy = cmpxchg->getNewValOperand()->getType();
    if (!valTy || !valTy->isSized())
      return std::nullopt;
    const llvm::TypeSize ts = dl.getTypeStoreSize(valTy);
    if (ts.isScalable())
      return std::nullopt;
    return TargetedMemoryWrite{cmpxchg->getPointerOperand(), ts.getFixedSize(),
                               valTy, true};
  }
  return std::nullopt;
}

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

/// Variant of `needsConservativeMemoryHavoc` for domains that handle
/// non-scalable `AtomicRMWInst` and `AtomicCmpXchgInst` via
/// `getTargetedAtomicWrite` when an oracle is available.
inline bool
needsConservativeMemoryHavocWithTargetedAtomics(const llvm::Instruction &inst,
                                                bool hasOracle) {
  if (!inst.mayWriteToMemory())
    return false;
  if (!hasOracle)
    return true;
  if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst))
    return llvm::isa<llvm::ScalableVectorType>(
        store->getValueOperand()->getType());
  if (const auto *armw = llvm::dyn_cast<llvm::AtomicRMWInst>(&inst))
    return llvm::isa<llvm::ScalableVectorType>(
        armw->getValOperand()->getType());
  if (const auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&inst))
    return llvm::isa<llvm::ScalableVectorType>(
        cmpxchg->getNewValOperand()->getType());
  return !llvm::isa<llvm::CallBase>(inst);
}

/// When SeaDSA collapses a field-sensitive node (e.g. due to a `bitcast` to
/// `i8*` for `memcpy`/`memset` or partial-byte writes), `resolveAccess` marks
/// `rk.offset = -1`. Whenever `ptr` itself peels via constant-offset GEPs and
/// casts directly to `rk`'s canonical allocation object, recover the exact
/// non-negative byte offset soundly.
inline void recoverExactAccessOffsets(ResolvedAccess &ra,
                                      const llvm::Value *ptr,
                                      const HeapRegionOracle *oracle,
                                      const llvm::DataLayout *dl) {
  if (ra.kind != AccessResolutionKind::ExactTargets || ra.targets.size() != 1 ||
      !ptr || !oracle || !dl || !ptr->getType()->isPointerTy())
    return;
  symabs_ai::RegionKey &rk = ra.targets.front();
  if (!rk.isValid() || rk.offset >= 0)
    return;
  const unsigned ptrBits = dl->getIndexTypeSizeInBits(ptr->getType());
  if (ptrBits == 0 || ptrBits > 64)
    return;
  llvm::APInt apOff(ptrBits, 0);
  const llvm::Value *base = ptr->stripAndAccumulateConstantOffsets(
      *dl, apOff, /*AllowNonInbounds=*/true);
  if (!base)
    return;
  base = base->stripPointerCasts();
  const auto *meta = oracle->getRegionMeta(rk.regionId);
  const llvm::Value *canonical = meta ? meta->canonicalAlloc : nullptr;
  if (canonical && canonical->stripPointerCasts() == base &&
      apOff.isNonNegative() && apOff.getActiveBits() <= 63) {
    rk.offset = apOff.getSExtValue();
    if (oracle->isSingleLiveObjectRegion(rk.regionId))
      rk.isSummary = false;
  }
}

inline void recoverExactAccessOffsets(ResolvedAccess &ra,
                                      const llvm::Value *ptr,
                                      const HeapRegionOracle *oracle,
                                      const llvm::DataLayout &dl) {
  recoverExactAccessOffsets(ra, ptr, oracle, &dl);
}

} // namespace plasma
} // namespace lotus
