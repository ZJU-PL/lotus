//===-- Verification/Plasma/Domain/Symbolic/UninitializedDomain.h -----------===//
//
// 4-element Uninitialized abstract domain with byte-range memory cell splitting
// for detecting reads of uninitialized stack, heap, and aggregate memory.
//
// Lattice per value / byte:
//   Bottom (0) < { Initialized (1), Uninitialized (2) } < Top (3)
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
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstddef>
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

/// 4-element initialization lattice encoded as a 2-bit mask:
///   bit 0 (1): may be Initialized
///   bit 1 (2): may be Uninitialized
///   0 -> Bottom, 1 -> Initialized, 2 -> Uninitialized, 3 -> Top.
class UninitializedValue {
public:
  enum class Kind : uint8_t {
    Bottom = 0,
    Initialized = 1,
    Uninitialized = 2,
    Top = 3,
  };

  constexpr UninitializedValue() noexcept : kind_(Kind::Top) {}
  explicit constexpr UninitializedValue(Kind k) noexcept : kind_(k) {}

  static constexpr UninitializedValue bottom() noexcept {
    return UninitializedValue(Kind::Bottom);
  }
  static constexpr UninitializedValue initialized() noexcept {
    return UninitializedValue(Kind::Initialized);
  }
  static constexpr UninitializedValue uninitialized() noexcept {
    return UninitializedValue(Kind::Uninitialized);
  }
  static constexpr UninitializedValue top() noexcept {
    return UninitializedValue(Kind::Top);
  }

  constexpr Kind kind() const noexcept { return kind_; }
  constexpr uint8_t mask() const noexcept {
    return static_cast<uint8_t>(kind_);
  }

  constexpr bool isBottom() const noexcept { return kind_ == Kind::Bottom; }
  constexpr bool isTop() const noexcept { return kind_ == Kind::Top; }
  constexpr bool isDefinitelyInitialized() const noexcept {
    return kind_ == Kind::Initialized;
  }
  constexpr bool isDefinitelyUninitialized() const noexcept {
    return kind_ == Kind::Uninitialized;
  }
  constexpr bool mayBeUninitialized() const noexcept {
    return (mask() & static_cast<uint8_t>(Kind::Uninitialized)) != 0;
  }
  constexpr bool mayBeInitialized() const noexcept {
    return (mask() & static_cast<uint8_t>(Kind::Initialized)) != 0;
  }

  constexpr bool leq(UninitializedValue other) const noexcept {
    return (mask() & static_cast<uint8_t>(~other.mask())) == 0;
  }
  constexpr UninitializedValue join(UninitializedValue other) const noexcept {
    return UninitializedValue(static_cast<Kind>(mask() | other.mask()));
  }
  constexpr UninitializedValue meet(UninitializedValue other) const noexcept {
    return UninitializedValue(static_cast<Kind>(mask() & other.mask()));
  }
  constexpr UninitializedValue widen(UninitializedValue other) const noexcept {
    return join(other);
  }
  constexpr UninitializedValue narrow(UninitializedValue other) const noexcept {
    return meet(other);
  }

  constexpr bool operator==(UninitializedValue other) const noexcept {
    return kind_ == other.kind_;
  }
  constexpr bool operator!=(UninitializedValue other) const noexcept {
    return kind_ != other.kind_;
  }

  const char *name() const noexcept {
    switch (kind_) {
    case Kind::Bottom:
      return "bottom";
    case Kind::Initialized:
      return "initialized";
    case Kind::Uninitialized:
      return "uninitialized";
    case Kind::Top:
      return "top";
    }
    return "top";
  }

  void print(llvm::raw_ostream &os) const { os << name(); }

private:
  Kind kind_ = Kind::Top;
};

/// Half-open byte range [lo, hi) with initialization state `val`.
struct ByteRangeSlice {
  int64_t lo = 0;
  int64_t hi = 0;
  UninitializedValue val = UninitializedValue::top();

  bool operator==(const ByteRangeSlice &other) const noexcept {
    return lo == other.lo && hi == other.hi && val == other.val;
  }
  bool operator!=(const ByteRangeSlice &other) const noexcept {
    return !(*this == other);
  }
};

/// Canonical per-region byte-range initialization state.
///
/// Invariants:
/// - `defaultState` is never `Bottom`.
/// - `slices` are strictly ordered and disjoint (`slices[i].lo < slices[i].hi`
///   and `slices[i].hi <= slices[i+1].lo`).
/// - No slice has `val == defaultState` or `val.isBottom()`.
/// - No two adjacent slices (`slices[i].hi == slices[i+1].lo`) have equal `val`.
struct RegionInitState {
  static constexpr std::size_t kMaxSlices = 256;

  UninitializedValue defaultState = UninitializedValue::top();
  std::vector<ByteRangeSlice> slices;

  bool isTop() const noexcept { return defaultState.isTop() && slices.empty(); }

  /// Initialization state at byte offset \p off.
  UninitializedValue valueAt(int64_t off) const;

  /// Canonicalize slices: drop empty/default slices, coalesce adjacent
  /// identical slices, and soundly coarsen if `slices.size() > maxSlices`.
  void normalize(std::size_t maxSlices = kMaxSlices);

  bool operator==(const RegionInitState &other) const noexcept {
    return defaultState == other.defaultState && slices == other.slices;
  }
  bool operator!=(const RegionInitState &other) const noexcept {
    return !(*this == other);
  }

  static bool leq(const RegionInitState &a, const RegionInitState &b);
  static RegionInitState join(const RegionInitState &a,
                              const RegionInitState &b);
  /// Returns std::nullopt on lattice conflict (Bottom).
  static std::optional<RegionInitState> meet(const RegionInitState &a,
                                             const RegionInitState &b);
};

/// Byte-range memory cell map with partial-write cell splitting.
///
/// Backed by PersistentMap<uint32_t, RegionInitState> where absent regionIds
/// represent all-Top (`{defaultState = Top, slices = {}}`).
class ByteRangeInitMap {
public:
  using MapT = PersistentMap<uint32_t, RegionInitState>;

  ByteRangeInitMap() = default;

  bool empty() const noexcept { return regions_.empty(); }
  std::size_t size() const noexcept { return regions_.size(); }
  const MapT &regions() const noexcept { return regions_; }
  void clear() { regions_ = MapT(); }

  /// Lookup full region state (returns all-Top if absent).
  RegionInitState getRegion(uint32_t regionId) const;

  /// Replace entire region with a uniform default state (no slices).
  /// Top erases the region entry; Bottom is ignored (caller handles bottom).
  void setRegionDefault(uint32_t regionId, UninitializedValue val);

  /// Weakly join every byte of \p regionId with \p val.
  void weakWriteWholeRegion(uint32_t regionId, UninitializedValue val);

  /// Write \p val to byte range [off, off + size) of \p regionId.
  /// - `mustAlias == true`: strong write with exact cell splitting & coalescing.
  /// - `mustAlias == false`: weak write joining \p val across overlapping slices
  ///   (splitting boundaries so untouched bytes stay exact).
  void writeRange(uint32_t regionId, int64_t off, uint64_t size,
                  UninitializedValue val, bool mustAlias);

  /// Copy byte-range initialization slices from [srcOff, srcOff + numBytes) in
  /// \p srcRegion to [dstOff, dstOff + numBytes) in \p dstRegion (handles
  /// overlapping src/dst for memmove).
  void copyRange(uint32_t dstRegion, int64_t dstOff, uint32_t srcRegion,
                 int64_t srcOff, uint64_t numBytes, bool dstMustAlias);

  /// Query exact byte coverage over [off, off + size):
  /// - `Uninitialized` if ANY byte in [off, off + size) is definitely
  ///   `Uninitialized`.
  /// - `Initialized` ONLY if ALL bytes in [off, off + size) are definitely
  ///   `Initialized`.
  /// - `Top` otherwise.
  UninitializedValue queryRange(uint32_t regionId, int64_t off,
                                uint64_t size) const;

  /// Conservative query when the byte offset within \p regionId is unknown.
  UninitializedValue queryWholeRegion(uint32_t regionId) const;

  void havocRegion(uint32_t regionId);
  void copyRegionFrom(const ByteRangeInitMap &source, uint32_t regionId);

  template <typename Pred> void eraseIf(Pred &&pred) {
    std::vector<uint32_t> toErase;
    regions_.forEach([&](uint32_t rid, const RegionInitState &) {
      if (pred(rid))
        toErase.push_back(rid);
    });
    for (uint32_t rid : toErase)
      regions_ = regions_.erase(rid);
  }

  bool operator==(const ByteRangeInitMap &other) const {
    return regions_ == other.regions_;
  }
  bool operator!=(const ByteRangeInitMap &other) const {
    return !(*this == other);
  }

  bool leq(const ByteRangeInitMap &other) const;
  ByteRangeInitMap join(const ByteRangeInitMap &other) const;
  ByteRangeInitMap widen(const ByteRangeInitMap &other) const {
    return join(other);
  }
  /// Returns std::nullopt if meeting any byte produces Bottom.
  std::optional<ByteRangeInitMap> meet(const ByteRangeInitMap &other) const;
  std::optional<ByteRangeInitMap> narrow(const ByteRangeInitMap &other) const {
    return meet(other);
  }

  void print(llvm::raw_ostream &os) const;

private:
  void putRegion(uint32_t regionId, RegionInitState st);

  MapT regions_;
};

/// Abstract state for UninitializedDomain.
class UninitializedState {
public:
  using ScalarMap = PersistentMap<const llvm::Value *, UninitializedValue>;

  UninitializedState() = default;
  explicit UninitializedState(bool isBottom) : isBottom_(isBottom) {}

  static UninitializedState top() { return UninitializedState(false); }
  static UninitializedState bottom() { return UninitializedState(true); }

  bool isBottom() const noexcept { return isBottom_; }
  bool isTop() const noexcept {
    return !isBottom_ && scalars_.empty() && memory_.empty();
  }
  void setBottom(bool b);

  UninitializedValue getScalar(const llvm::Value *v) const;
  void setScalar(const llvm::Value *v, UninitializedValue val);
  void forgetScalar(const llvm::Value *v);

  const ScalarMap &scalars() const noexcept { return scalars_; }
  ScalarMap &scalars() noexcept { return scalars_; }

  const ByteRangeInitMap &memory() const noexcept { return memory_; }
  ByteRangeInitMap &memory() noexcept { return memory_; }

  bool operator==(const UninitializedState &other) const;
  bool operator!=(const UninitializedState &other) const {
    return !(*this == other);
  }

  bool leq(const UninitializedState &other) const;
  UninitializedState join(const UninitializedState &other) const;
  UninitializedState meet(const UninitializedState &other) const;
  UninitializedState widen(const UninitializedState &other) const {
    return join(other);
  }
  UninitializedState narrow(const UninitializedState &other) const {
    return meet(other);
  }

  void print(llvm::raw_ostream &os) const;

private:
  bool isBottom_ = false;
  ScalarMap scalars_;
  ByteRangeInitMap memory_;
};

/// Uninitialized abstract domain implementing
/// AbstractDomain<Transition, UninitializedState>.
class UninitializedDomain final
    : public AbstractDomain<Transition, UninitializedState> {
public:
  using State = UninitializedState;

  UninitializedDomain() = default;
  explicit UninitializedDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  UninitializedDomain(const BlockTransferPolicy *policy,
                      lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  UninitializedDomain(const BlockTransferPolicy *policy,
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

  /// Seed global variables with non-undef initializers into \p state (for entry
  /// states such as `main`).
  static void seedGlobalInitializers(State &state, const llvm::Module &M,
                                     const HeapRegionOracle *oracle);

  /// Query the initialization status of scalar/constant LLVM value \p v.
  static UninitializedValue queryValue(const State &s, const llvm::Value *v);

  /// Query the initialization status of memory loaded by \p LI:
  /// - `Initialized` -> Safe
  /// - `Uninitialized` -> Error
  /// - `Top` -> Warning
  static UninitializedValue queryLoadInit(const State &s,
                                          const llvm::LoadInst &LI,
                                          const HeapRegionOracle *oracle,
                                          const llvm::DataLayout &dl);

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
  static UninitializedValue propagateStrict(UninitializedValue a,
                                            UninitializedValue b);
  static UninitializedValue transferInstruction(const llvm::Instruction &I,
                                                const State &state,
                                                const HeapRegionOracle *oracle,
                                                const llvm::DataLayout &dl);
  static State applyIncomingPhis(const Transition &t, State out);
  static UninitializedValue returnedValue(const llvm::Function &callee,
                                          const State &calleeSummary);

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
