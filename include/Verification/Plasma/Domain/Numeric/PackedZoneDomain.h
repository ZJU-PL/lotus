//===-- Verification/Plasma/Domain/Numeric/PackedZoneDomain.h -----*- C++ -*-===//
//
// Copy-on-Write Variable-Packed Zone (Split-DBM) Domain.
//
// Decomposes relational difference constraints (x - y <= c) into independent
// connected equivalence classes ("packs") managed by VarPackMap<const Value *,
// ZonePack, Interval>. Isolated unary variables live in a persistent AVL
// interval map with zero graph overhead.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Core/VarPackingDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/PersistentMap.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Domain/Primitives/ZoneMatrix.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

/// Self-contained Split-DBM relational zone pack over a small connected subset
/// of variables. Stored behind `std::shared_ptr<const ZonePack>` inside
/// `VarPackMap` for O(1) sharing and pointer-equality short-circuiting.
struct ZonePack {
  llvm::SmallDenseMap<const llvm::Value *, std::size_t, 8> varToIndex;
  llvm::SmallVector<const llvm::Value *, 8> indexToVar;
  ZoneMatrix matrix;
  bool isClosed = false;
  mutable std::shared_ptr<const ZoneMatrix> closureCache;
  mutable std::atomic<int8_t> infeasibleCache_{-1}; // -1=unknown, 0=false, 1=true

  ZonePack() = default;
  explicit ZonePack(std::size_t nVars)
      : indexToVar(nVars, nullptr), matrix(nVars) {}
  ZonePack(const ZonePack &other)
      : varToIndex(other.varToIndex), indexToVar(other.indexToVar),
        matrix(other.matrix), isClosed(other.isClosed),
        closureCache(other.closureCache),
        infeasibleCache_(
            other.infeasibleCache_.load(std::memory_order_relaxed)) {}
  ZonePack(ZonePack &&other) noexcept
      : varToIndex(std::move(other.varToIndex)),
        indexToVar(std::move(other.indexToVar)),
        matrix(std::move(other.matrix)), isClosed(other.isClosed),
        closureCache(std::move(other.closureCache)),
        infeasibleCache_(
            other.infeasibleCache_.load(std::memory_order_relaxed)) {}
  ZonePack &operator=(const ZonePack &other) {
    if (this != &other) {
      varToIndex = other.varToIndex;
      indexToVar = other.indexToVar;
      matrix = other.matrix;
      isClosed = other.isClosed;
      closureCache = other.closureCache;
      infeasibleCache_.store(
          other.infeasibleCache_.load(std::memory_order_relaxed),
          std::memory_order_relaxed);
    }
    return *this;
  }
  ZonePack &operator=(ZonePack &&other) noexcept {
    if (this != &other) {
      varToIndex = std::move(other.varToIndex);
      indexToVar = std::move(other.indexToVar);
      matrix = std::move(other.matrix);
      isClosed = other.isClosed;
      closureCache = std::move(other.closureCache);
      infeasibleCache_.store(
          other.infeasibleCache_.load(std::memory_order_relaxed),
          std::memory_order_relaxed);
    }
    return *this;
  }

  std::size_t numVars() const { return varToIndex.size(); }
  bool empty() const { return varToIndex.empty(); }

  std::optional<std::size_t> findIndex(const llvm::Value *v) const {
    auto it = varToIndex.find(v);
    if (it == varToIndex.end())
      return std::nullopt;
    return it->second;
  }

  void clearClosureCache() {
    closureCache.reset();
    infeasibleCache_.store(-1, std::memory_order_relaxed);
  }

  void invalidateClosureCache() {
    isClosed = false;
    clearClosureCache();
  }

  const ZoneMatrix &closedMatrix() const;
  bool isInfeasible() const;
  bool isTop() const;

  Interval queryInterval(const llvm::Value *v) const;
  /// Tightest upper bound `c` for `v1 - v2 <= c` within this pack.
  std::optional<int64_t> queryDiffBound(const llvm::Value *v1,
                                        const llvm::Value *v2) const;

  static ZonePack mergeDisjoint(const ZonePack &a, const ZonePack &b,
                                bool preserveClosureIfBothClosed = false);
  static ZonePack join(const ZonePack &a, const ZonePack &b);
  static ZonePack widen(const ZonePack &prev, const ZonePack &next);
  static ZonePack
  widenWithThresholds(const ZonePack &prev, const ZonePack &next,
                      const std::vector<int64_t> &thresholds);
  static ZonePack meet(const ZonePack &a, const ZonePack &b);
  static ZonePack narrow(const ZonePack &a, const ZonePack &b);
  static ZonePack
  narrowWithThresholds(const ZonePack &a, const ZonePack &b,
                       const std::vector<int64_t> &thresholds);
  static ZonePack narrowDescending(const ZonePack &a, const ZonePack &b);

  bool isContainedIn(const ZonePack &other) const;
  bool operator==(const ZonePack &other) const;
  bool operator!=(const ZonePack &other) const { return !(*this == other); }
};

/// State of the Copy-on-Write Variable-Packed Zone (Split-DBM) domain.
class PackedZoneState {
public:
  using PackMap = VarPackMap<const llvm::Value *, ZonePack, Interval>;
  using PackId = PackMap::PackId;
  using PackPtr = PackMap::PackPtr;
  using UnaryMap = PackMap::UnaryMap;
  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;
  using PointerMap = PersistentMap<const llvm::Value *, PointerAbstractValue>;

  PackedZoneState() = default;
  explicit PackedZoneState(bool isBottom) : isBottom_(isBottom) {
    if (isBottom_)
      canonicalizeBottom();
  }

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    if (b)
      canonicalizeBottom();
    else
      isBottom_ = false;
  }

  const PackMap &packs() const { return packs_; }
  PackMap &packs() { return packs_; }

  const UnaryMap &unaryIntervals() const { return packs_.unaryMap(); }
  UnaryMap &unaryIntervals() { return packs_.unaryMap(); }

  std::size_t packCount() const { return isBottom_ ? 0 : packs_.packCount(); }
  std::vector<std::vector<const llvm::Value *>> connectedVariablePacks() const;

  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  PointerRegionMap &pointerRegionMemory() { return pointerRegionMemory_; }
  const PointerRegionMap &pointerRegionMemory() const {
    return pointerRegionMemory_;
  }

  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    const PointerAbstractValue *p = pointers_.find(v);
    return p ? std::optional<PointerAbstractValue>(*p) : std::nullopt;
  }
  void setPointer(const llvm::Value *v, PointerAbstractValue p) {
    if (p.isTop())
      pointers_ = pointers_.erase(v);
    else
      pointers_ = pointers_.set(v, std::move(p));
  }
  PointerMap &pointers() { return pointers_; }
  const PointerMap &pointers() const { return pointers_; }

  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const { return zeroInitRegions_; }
  std::set<uint32_t> &foldedRecentRegions() { return foldedRecentRegions_; }
  const std::set<uint32_t> &foldedRecentRegions() const {
    return foldedRecentRegions_;
  }
  void clearRegionMemory() {
    regionMemory_.clear();
    pointerRegionMemory_.clear();
    zeroInitRegions_.clear();
  }

  bool hasAnyInfeasiblePack() const;

  PackedZoneState join(const PackedZoneState &other) const;
  PackedZoneState widen(const PackedZoneState &other) const;
  PackedZoneState
  widenWithThresholds(const PackedZoneState &other,
                      const std::vector<int64_t> &thresholds) const;
  PackedZoneState meet(const PackedZoneState &other) const;
  PackedZoneState narrow(const PackedZoneState &other) const;
  PackedZoneState
  narrowWithThresholds(const PackedZoneState &other,
                       const std::vector<int64_t> &thresholds) const;
  PackedZoneState narrowDescending(const PackedZoneState &other) const;

  bool isContainedIn(const PackedZoneState &b) const;
  bool operator==(const PackedZoneState &o) const;
  bool operator!=(const PackedZoneState &o) const { return !(*this == o); }

  void print(llvm::raw_ostream &out) const;

private:
  void canonicalizeBottom();

  bool isBottom_ = false;
  PackMap packs_;
  RegionMap regionMemory_;
  PointerRegionMap pointerRegionMemory_;
  PointerMap pointers_;
  std::set<uint32_t> zeroInitRegions_;
  std::set<uint32_t> foldedRecentRegions_;
};

/// Packed Zone domain implementing `AbstractDomain<Transition, PackedZoneState>`.
class PackedZoneDomain final
    : public AbstractDomain<Transition, PackedZoneState> {
public:
  static constexpr std::size_t kDefaultMaxPackSize = 128;

  PackedZoneDomain() = default;
  explicit PackedZoneDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  PackedZoneDomain(const BlockTransferPolicy *policy,
                   lotus::AliasAnalysisWrapper *aa)
      : blockTransferPolicy_(policy), aliasAnalysis_(aa) {}
  PackedZoneDomain(const BlockTransferPolicy *policy,
                   lotus::AliasAnalysisWrapper *aa,
                   const HeapRegionOracle *oracle)
      : blockTransferPolicy_(policy), aliasAnalysis_(aa), oracle_(oracle) {}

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
  void setMaxPackSize(std::size_t maxVars) {
    maxPackSize_ = std::max<std::size_t>(2, maxVars);
  }
  std::size_t getMaxPackSize() const { return maxPackSize_; }

  PackedZoneState top() const override { return PackedZoneState(false); }
  PackedZoneState bottom() const override { return PackedZoneState(true); }
  bool isBottom(const PackedZoneState &s) const override {
    return s.isBottom() || s.hasAnyInfeasiblePack();
  }
  bool leq(const PackedZoneState &a,
           const PackedZoneState &b) const override {
    return a.isContainedIn(b);
  }
  bool equal(const PackedZoneState &a,
             const PackedZoneState &b) const override {
    return a == b;
  }
  PackedZoneState join(const PackedZoneState &a,
                       const PackedZoneState &b) const override {
    return a.join(b);
  }
  PackedZoneState widen(const PackedZoneState &prev,
                        const PackedZoneState &next) const override {
    return prev.widen(next);
  }
  PackedZoneState
  widenWithThresholds(const PackedZoneState &prev, const PackedZoneState &next,
                      const std::vector<int64_t> &thresholds) const override {
    return prev.widenWithThresholds(next, thresholds);
  }
  PackedZoneState meet(const PackedZoneState &a,
                       const PackedZoneState &b) const override {
    return a.meet(b);
  }
  bool supportsMeet() const override { return true; }
  PackedZoneState narrow(const PackedZoneState &prev,
                         const PackedZoneState &next) const override {
    return prev.narrow(next);
  }
  PackedZoneState
  narrowWithThresholds(const PackedZoneState &prev, const PackedZoneState &next,
                       const std::vector<int64_t> &thresholds) const override {
    return prev.narrowWithThresholds(next, thresholds);
  }
  PackedZoneState narrowDescending(const State &prev, const State &next) const {
    return prev.narrowDescending(next);
  }
  bool supportsNarrowing() const override { return true; }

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

  PackedZoneState applyBlockTransfer(llvm::BasicBlock *bb,
                                     const PackedZoneState &in) const;
  PackedZoneState applyBlockTransfer(llvm::BasicBlock *bb,
                                     const PackedZoneState &in,
                                     const llvm::Instruction *segmentStart,
                                     const llvm::Instruction *stopBefore) const;
  PackedZoneState applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                      const PackedZoneState &in) const;
  PackedZoneState applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                      const PackedZoneState &in,
                                      const llvm::Instruction *segmentStart,
                                      const llvm::Instruction *stopBefore) const;

  PackedZoneState post(const Transition &t,
                       const PackedZoneState &in) const override;
  bool supportsBackwardPost() const override { return true; }
  PackedZoneState backwardPost(const Transition &t,
                               const PackedZoneState &preInvariant,
                               const PackedZoneState &postState) const override;
  PackedZoneState postCall(const Transition &t,
                           const PackedZoneState &callerState) const override;
  PackedZoneState
  postReturn(const Transition &t, const PackedZoneState &callerState,
             const PackedZoneState &calleeSummary) const override;

  PackedZoneState assumeCondition(const PackedZoneState &in,
                                  const llvm::Value *condition,
                                  bool truthy = true) const;

  static std::vector<const llvm::Value *> trackedVariables(const State &state);
  static Interval queryInterval(const PackedZoneState &state,
                                const llvm::Value *v);
  static Interval queryIntervalUnchecked(const PackedZoneState &state,
                                         const llvm::Value *v);
  static std::optional<int64_t> queryDiffBound(const PackedZoneState &state,
                                               const llvm::Value *v1,
                                               const llvm::Value *v2);
  static PointerAbstractValue
  queryPointer(const PackedZoneState &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);
  static Interval
  queryPtrRemainingBytes(const PackedZoneState &state, const llvm::Value *v,
                         const HeapRegionOracle *oracle = nullptr);

  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);
  static void forgetScalar(State &state, const llvm::Value *v);
  static void renameScalars(
      State &state,
      const std::map<const llvm::Value *, const llvm::Value *> &renaming);
  static void addConstraints(State &state,
                             const std::vector<LinearConstraint> &constraints,
                             std::size_t maxPackSize = kDefaultMaxPackSize);
  static void assignLinear(State &state, const llvm::Value *destination,
                           const LinearExpression &expression,
                           std::size_t maxPackSize = kDefaultMaxPackSize);
  static void preimageAffine(State &post, const llvm::Value *destination,
                             const llvm::Value *source, int sign,
                             int64_t offset,
                             std::size_t maxPackSize = kDefaultMaxPackSize);
  static std::vector<RegionKey> trackedRegionMemory(const State &state);
  static Interval queryRegionMemory(const State &state, const RegionKey &key);
  static void refineRegionMemory(State &state, const RegionKey &key,
                                 const Interval &interval);

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  std::size_t maxPackSize_ = kDefaultMaxPackSize;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
