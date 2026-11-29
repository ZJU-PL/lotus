//===-- MemorySafetyTracker.h - Shared RegionLifetime & InitState tracker -===//
//
// Self-contained RegionLifetime (Alive/Freed/DeadStack/MayInvalid) and
// InitState (MustInit/MustUninit/MayUninit + StructLayout field padding
// exclusion) abstract state & instruction transfer shared across Sifa native
// domains, PropertyChecker, and SymAbsAI Checks.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <set>
#include <vector>

namespace llvm {
class BasicBlock;
class CallBase;
class DataLayout;
class Function;
class Instruction;
class Type;
class Value;
} // namespace llvm

namespace symabs_ai {

/// Abstract lifetime of objects occupying a backing regionId.
/// Lattice:
///   Unknown (Top / absent default)
///     |
///   MayInvalid (join of Allocated with Freed or DeadStack)
///    /      |       \
/// Allocated Freed DeadStack
enum class RegionLifetime : uint8_t {
  Unknown = 0,
  MayInvalid = 1,
  Allocated = 2,
  Freed = 3,
  DeadStack = 4,
};

/// Abstract initialization state for a memory slot or smashed region.
/// Lattice:
///   Unknown (Top / absent default)
///     |
///   MayUninit
///    /      \
/// MustInit  MustUninit
enum class InitState : uint8_t {
  Unknown = 0,
  MayUninit = 1,
  MustInit = 2,
  MustUninit = 3,
};

inline RegionLifetime joinLifetime(RegionLifetime a, RegionLifetime b) {
  if (a == RegionLifetime::Unknown || b == RegionLifetime::Unknown)
    return RegionLifetime::Unknown;
  if (a == b)
    return a;
  return RegionLifetime::MayInvalid;
}

inline bool lifetimeLeq(RegionLifetime a, RegionLifetime b) {
  if (b == RegionLifetime::Unknown || a == b)
    return true;
  if (b == RegionLifetime::MayInvalid) {
    return a == RegionLifetime::Allocated || a == RegionLifetime::Freed ||
           a == RegionLifetime::DeadStack;
  }
  return false;
}

inline InitState joinInit(InitState a, InitState b) {
  if (a == InitState::Unknown || b == InitState::Unknown)
    return InitState::Unknown;
  if (a == b)
    return a;
  return InitState::MayUninit;
}

inline bool initLeq(InitState a, InitState b) {
  if (b == InitState::Unknown || a == b)
    return true;
  if (b == InitState::MayUninit)
    return a == InitState::MustInit || a == InitState::MustUninit;
  return false;
}

class MemorySafetyState {
public:
  static constexpr std::size_t kMaxTrackedSlots = 256;

  MemorySafetyState() = default;
  explicit MemorySafetyState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (b) {
      lifetimes_.clear();
      slotInits_.clear();
      smashedInits_.clear();
    }
  }

  RegionLifetime getLifetime(uint32_t regionId) const {
    if (isBottom_ || regionId == 0)
      return RegionLifetime::Unknown;
    auto it = lifetimes_.find(regionId);
    return (it == lifetimes_.end()) ? RegionLifetime::Unknown : it->second;
  }

  void setLifetime(uint32_t regionId, RegionLifetime l) {
    if (isBottom_ || regionId == 0)
      return;
    if (l == RegionLifetime::Unknown)
      lifetimes_.erase(regionId);
    else
      lifetimes_[regionId] = l;
  }

  void weakUpdateLifetime(uint32_t regionId, RegionLifetime l) {
    if (isBottom_ || regionId == 0)
      return;
    const RegionLifetime cur = getLifetime(regionId);
    setLifetime(regionId, joinLifetime(cur, l));
  }

  InitState getSmashedInit(uint32_t regionId) const {
    if (isBottom_ || regionId == 0)
      return InitState::Unknown;
    auto it = smashedInits_.find(regionId);
    return (it == smashedInits_.end()) ? InitState::Unknown : it->second;
  }

  void setSmashedInit(uint32_t regionId, InitState st) {
    if (isBottom_ || regionId == 0)
      return;
    for (auto it = slotInits_.begin(); it != slotInits_.end();) {
      if (it->first.regionId == regionId)
        it = slotInits_.erase(it);
      else
        ++it;
    }
    if (st == InitState::Unknown)
      smashedInits_.erase(regionId);
    else
      smashedInits_[regionId] = st;
  }

  InitState lookupSlotRaw(const RegionKey &rk) const;
  void strongUpdateSlotInit(const RegionKey &rk, InitState st);
  void weakUpdateSlotInit(const RegionKey &rk, InitState st);

  void havocInitRegion(uint32_t regionId, InitState smashedFallback = InitState::Unknown);
  void foldRecency(uint32_t summaryId, uint32_t recentId);

  const std::map<uint32_t, RegionLifetime> &lifetimes() const {
    return lifetimes_;
  }
  const std::map<RegionKey, InitState> &slotInits() const { return slotInits_; }
  const std::map<uint32_t, InitState> &smashedInits() const {
    return smashedInits_;
  }

  bool leq(const MemorySafetyState &other) const;
  MemorySafetyState join(const MemorySafetyState &other) const;

  bool operator==(const MemorySafetyState &other) const {
    return isBottom_ == other.isBottom_ && lifetimes_ == other.lifetimes_ &&
           slotInits_ == other.slotInits_ &&
           smashedInits_ == other.smashedInits_;
  }
  bool operator!=(const MemorySafetyState &other) const {
    return !(*this == other);
  }

  /// Query abstract lifetime across all target regions of \p ptr in \p F.
  RegionLifetime queryPointerLifetime(const llvm::Function &F,
                                      const llvm::Instruction *ctxInst,
                                      const llvm::Value *ptr,
                                      const HeapRegionOracle *oracle) const;

  /// Query abstract initialization state for reading \p readBytes (optionally
  /// typed as \p readType so StructLayout padding bytes are ignored).
  InitState queryPointerInit(const llvm::Function &F,
                             const llvm::Instruction *ctxInst,
                             const llvm::Value *ptr, uint64_t readBytes,
                             llvm::Type *readType,
                             const HeapRegionOracle *oracle,
                             const llvm::DataLayout &DL) const;

  /// Update state after stepping non-PHI instruction \p I (handles AllocaInst,
  /// StoreInst, MemSetInst, MemTransferInst, CallBase/malloc/calloc/realloc/free).
  void applyInstruction(const llvm::Function &F, const llvm::Instruction &I,
                        const HeapRegionOracle *oracle,
                        const llvm::DataLayout &DL);

  /// Update state across a direct/external/intrinsic call (without body summary).
  void applyCallEffect(const llvm::Function &F, const llvm::CallBase &CB,
                       const HeapRegionOracle *oracle,
                       const llvm::DataLayout &DL);

  /// Interprocedural call projection (strips caller strictly-local regions &
  /// callee local allocas).
  static MemorySafetyState projectCall(const llvm::Function *caller,
                                       const llvm::Function *callee,
                                       const MemorySafetyState &callerState,
                                       const HeapRegionOracle *oracle);

  /// Interprocedural call return merge (marks escaped callee allocas DeadStack
  /// and restores caller strictly-local regions).
  static MemorySafetyState combineReturn(const llvm::Function *caller,
                                         const llvm::Function *callee,
                                         const MemorySafetyState &callerState,
                                         const MemorySafetyState &calleeSummary,
                                         const HeapRegionOracle *oracle);

private:
  bool isBottom_ = false;
  std::map<uint32_t, RegionLifetime> lifetimes_;
  std::map<RegionKey, InitState> slotInits_;
  std::map<uint32_t, InitState> smashedInits_;

  void eraseOverlappingSlots(const RegionKey &key, bool keepExact);
  void enforceSlotCap();
};

/// Compute fast intraprocedural post-PHI entry MemorySafetyState per block of
/// \p F in RPO/worklist fixpoint order (used by SymAbsAI Checks).
std::map<const llvm::BasicBlock *, MemorySafetyState>
computeFunctionMemorySafetyStates(const llvm::Function &F,
                                  const HeapRegionOracle *oracle,
                                  const llvm::DataLayout &DL);

} // namespace symabs_ai
