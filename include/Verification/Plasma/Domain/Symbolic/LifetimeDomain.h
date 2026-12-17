//===-- Verification/Plasma/Domain/Symbolic/LifetimeDomain.h ----------------===//
//
// 4-element Lifetime abstract domain for detecting Use-After-Free (UAF),
// Double-Free, and Use-After-Return (escaping callee stack allocas).
//
// Lattice per allocated object (all of its field offsets share a lifetime):
//   Bottom (0) < { Allocated (1), Deallocated (2) } < Top (3)
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/PersistentMap.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace llvm {
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;

namespace plasma {

/// 4-element region lifetime lattice encoded as a 2-bit mask:
///   bit 0 (1): may be Allocated
///   bit 1 (2): may be Deallocated
///   0 -> Bottom, 1 -> Allocated, 2 -> Deallocated, 3 -> Top.
class LifetimeValue {
public:
  enum class Kind : uint8_t {
    Bottom = 0,
    Allocated = 1,
    Deallocated = 2,
    Top = 3,
  };

  constexpr LifetimeValue() noexcept : kind_(Kind::Top) {}
  explicit constexpr LifetimeValue(Kind k) noexcept : kind_(k) {}

  static constexpr LifetimeValue bottom() noexcept {
    return LifetimeValue(Kind::Bottom);
  }
  static constexpr LifetimeValue allocated() noexcept {
    return LifetimeValue(Kind::Allocated);
  }
  static constexpr LifetimeValue deallocated() noexcept {
    return LifetimeValue(Kind::Deallocated);
  }
  static constexpr LifetimeValue top() noexcept {
    return LifetimeValue(Kind::Top);
  }

  constexpr Kind kind() const noexcept { return kind_; }
  constexpr uint8_t mask() const noexcept {
    return static_cast<uint8_t>(kind_);
  }

  constexpr bool isBottom() const noexcept { return kind_ == Kind::Bottom; }
  constexpr bool isTop() const noexcept { return kind_ == Kind::Top; }
  constexpr bool isDefinitelyAllocated() const noexcept {
    return kind_ == Kind::Allocated;
  }
  constexpr bool isDefinitelyDeallocated() const noexcept {
    return kind_ == Kind::Deallocated;
  }
  constexpr bool mayBeDeallocated() const noexcept {
    return (mask() & static_cast<uint8_t>(Kind::Deallocated)) != 0;
  }
  constexpr bool mayBeAllocated() const noexcept {
    return (mask() & static_cast<uint8_t>(Kind::Allocated)) != 0;
  }

  constexpr bool leq(LifetimeValue other) const noexcept {
    return (mask() & static_cast<uint8_t>(~other.mask())) == 0;
  }
  constexpr LifetimeValue join(LifetimeValue other) const noexcept {
    return LifetimeValue(static_cast<Kind>(mask() | other.mask()));
  }
  constexpr LifetimeValue meet(LifetimeValue other) const noexcept {
    return LifetimeValue(static_cast<Kind>(mask() & other.mask()));
  }
  constexpr LifetimeValue widen(LifetimeValue other) const noexcept {
    return join(other);
  }
  constexpr LifetimeValue narrow(LifetimeValue other) const noexcept {
    return meet(other);
  }

  constexpr bool operator==(LifetimeValue other) const noexcept {
    return kind_ == other.kind_;
  }
  constexpr bool operator!=(LifetimeValue other) const noexcept {
    return kind_ != other.kind_;
  }

  const char *name() const noexcept {
    switch (kind_) {
    case Kind::Bottom:
      return "bottom";
    case Kind::Allocated:
      return "allocated";
    case Kind::Deallocated:
      return "deallocated";
    case Kind::Top:
      return "top";
    }
    return "top";
  }

  void print(llvm::raw_ostream &os) const { os << name(); }

private:
  Kind kind_ = Kind::Top;
};

/// Abstract state for LifetimeDomain.
class LifetimeState {
public:
  using LifetimeMap = PersistentMap<uint32_t, LifetimeValue>;
  using PointerMap = PersistentMap<const llvm::Value *, PointerAbstractValue>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  LifetimeState() = default;
  explicit LifetimeState(bool isBottom) : isBottom_(isBottom) {}

  static LifetimeState top() { return LifetimeState(false); }
  static LifetimeState bottom() { return LifetimeState(true); }

  bool isBottom() const noexcept { return isBottom_; }
  bool isTop() const noexcept {
    return !isBottom_ && regionLifetimes_.empty() && pointers_.empty() &&
           pointerRegionMemory_.empty() && unchangedRecent_.empty();
  }
  void setBottom(bool b);

  LifetimeValue getRegionLifetime(uint32_t regionId) const;
  void setRegionLifetime(uint32_t regionId, LifetimeValue val);
  void weakUpdateRegionLifetime(uint32_t regionId, LifetimeValue val);
  void forgetRegionLifetime(uint32_t regionId);

  const LifetimeMap &regionLifetimes() const noexcept {
    return regionLifetimes_;
  }
  LifetimeMap &regionLifetimes() noexcept { return regionLifetimes_; }

  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const;
  void setPointer(const llvm::Value *v, PointerAbstractValue pv);
  void forgetPointer(const llvm::Value *v);

  const PointerMap &pointers() const noexcept { return pointers_; }
  PointerMap &pointers() noexcept { return pointers_; }

  const PointerRegionMap &pointerRegionMemory() const noexcept {
    return pointerRegionMemory_;
  }
  PointerRegionMap &pointerRegionMemory() noexcept {
    return pointerRegionMemory_;
  }

  bool operator==(const LifetimeState &other) const;
  bool operator!=(const LifetimeState &other) const {
    return !(*this == other);
  }

  bool leq(const LifetimeState &other) const;
  LifetimeState join(const LifetimeState &other) const;
  LifetimeState meet(const LifetimeState &other) const;
  LifetimeState widen(const LifetimeState &other) const;
  LifetimeState narrow(const LifetimeState &other) const;

  void print(llvm::raw_ostream &os) const;

private:
  friend class LifetimeDomain;
  // Must facts, local to a call frame. An id is present only if the most
  // recent allocation at entry is still the same generation at this point.
  // A missing fact on return prevents rebinding old aliases to a new object.
  std::set<uint32_t> unchangedRecent_;
  bool isBottom_ = false;
  LifetimeMap regionLifetimes_;
  PointerMap pointers_;
  PointerRegionMap pointerRegionMemory_;
};

/// Lifetime abstract domain implementing AbstractDomain<Transition, LifetimeState>.
class LifetimeDomain final : public AbstractDomain<Transition, LifetimeState> {
public:
  using State = LifetimeState;

  LifetimeDomain() = default;
  explicit LifetimeDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  LifetimeDomain(const BlockTransferPolicy *policy,
                 lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  LifetimeDomain(const BlockTransferPolicy *policy,
                 lotus::AliasAnalysisWrapper *aliasAnalysis,
                 const HeapRegionOracle *oracle)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis),
        oracle_(oracle) {}

  void setBlockTransferPolicy(const BlockTransferPolicy *policy) {
    blockTransferPolicy_ = policy;
  }
  const BlockTransferPolicy *getBlockTransferPolicy() const {
    return blockTransferPolicy_;
  }
  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    aliasAnalysis_ = aa;
    ownedOracle_.reset();
    ownedOracleModule_ = nullptr;
  }
  lotus::AliasAnalysisWrapper *getAliasAnalysis() const {
    return aliasAnalysis_;
  }
  void setRegionOracle(const HeapRegionOracle *oracle) { oracle_ = oracle; }
  const HeapRegionOracle *getRegionOracle() const { return oracle_; }
  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  State top() const override { return State::top(); }
  State bottom() const override { return State::bottom(); }
  bool isBottom(const State &s) const override { return s.isBottom(); }
  bool isTop(const State &s) const override { return s.isTop(); }

  bool leq(const State &a, const State &b) const override { return a.leq(b); }
  bool equal(const State &a, const State &b) const override { return a == b; }
  State join(const State &a, const State &b) const override {
    return a.join(b);
  }
  State widen(const State &prev, const State &next) const override {
    return prev.widen(next);
  }
  State meet(const State &a, const State &b) const override {
    return a.meet(b);
  }
  bool supportsMeet() const override { return true; }
  State narrow(const State &prev, const State &next) const override {
    return prev.narrow(next);
  }
  bool supportsNarrowing() const override { return true; }

  static std::vector<const llvm::Value *> trackedVariables(const State &s);
  State forget(State s, const llvm::Value *v) const;
  State forget(State s, const std::vector<const llvm::Value *> &vars) const;
  State project(State s, const std::set<const llvm::Value *> &keep) const;
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const;
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const;
  State minimize(State s) const;
  bool supportsForget() const override { return true; }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    return forget(std::move(s), vars);
  }
  bool supportsProject() const override { return true; }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    return project(std::move(s), keep);
  }
  bool supportsRename() const override { return true; }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    return rename(std::move(s), names);
  }
  bool supportsExpand() const override { return true; }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    return expand(std::move(s), var, newVar);
  }
  bool supportsMinimize() const override { return true; }
  State minimizeState(State s) const override { return minimize(std::move(s)); }

  /// Seed global variables as Allocated in \p state.
  static void seedGlobals(State &state, const llvm::Module &M,
                          const HeapRegionOracle *oracle);

  /// Query the lifetime status of a specific region id.
  static LifetimeValue queryRegionLifetime(const State &s, uint32_t regionId);

  /// Query the lifetime status of all target regions of \p ptr:
  /// - `Allocated` -> Safe
  /// - `Deallocated` -> Error (Use-After-Free / Double-Free / Use-After-Return)
  /// - `Top` -> Warning
  static LifetimeValue queryPointerLifetime(const State &s,
                                            const llvm::Value *ptr,
                                            const HeapRegionOracle *oracle);

  /// Query abstract pointer (base regions, nullability, offset, allocBytes).
  static PointerAbstractValue queryPointer(const State &s,
                                           const llvm::Value *ptr,
                                           const HeapRegionOracle *oracle);

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

  State applyBlockTransfer(llvm::BasicBlock *bb, const State &in,
                           const llvm::Instruction *segmentStart = nullptr,
                           const llvm::Instruction *stopBefore = nullptr) const;
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in,
                            const llvm::Instruction *segmentStart = nullptr,
                            const llvm::Instruction *stopBefore = nullptr) const;

  State post(const Transition &t, const State &in) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postCall(const State &callerState) const override {
    return callerState;
  }
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    return join(callerState, calleeSummary);
  }

private:
  static bool isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V);
  static PointerAbstractValue
  resolvePointerValue(const State &state, const llvm::Value *ptr,
                      const HeapRegionOracle *oracle,
                      const llvm::DataLayout *dl, const llvm::Function *F,
                      unsigned depth = 0);
  static State refineForCondition(State out, const llvm::Value *cond,
                                  bool truthy, const HeapRegionOracle *oracle,
                                  const llvm::DataLayout *dl,
                                  unsigned depth = 0);
  static State refineForTakenEdge(const Transition &t, State out,
                                  const HeapRegionOracle *oracle,
                                  const llvm::DataLayout *dl);
  static State applyIncomingPhis(const Transition &t, State out,
                                 const HeapRegionOracle *oracle,
                                 const llvm::DataLayout *dl);
  static PointerAbstractValue returnedPointer(const llvm::Function &callee,
                                              const State &calleeSummary,
                                              const HeapRegionOracle *oracle,
                                              const llvm::DataLayout *dl);

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
