//===-- Verification/Plasma/Domain/Numeric/ZoneDomain.h -----------*- C++ -*-===//
//
// Monolithic Split-DBM Zone Domain:
//   v_j - v_i <= c, lb_i <= v_i <= ub_i backed by ZoneMatrix with COW storage
//   and pointer/memory tracking.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Domain/Primitives/ZoneMatrix.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <atomic>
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

/// Monolithic Split-DBM Zone state with copy-on-write storage.
class ZoneState {
public:
  friend class ZoneDomain;
  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  struct Storage {
    static std::uint64_t nextStorageId() noexcept {
      static std::atomic<std::uint64_t> counter{1};
      return counter.fetch_add(1, std::memory_order_relaxed);
    }

    std::uint64_t storageId = nextStorageId();
    bool isBottom = false;
    bool isMatrixClosed = false;
    std::unordered_map<const llvm::Value *, std::size_t> varToIndex;
    std::map<RegionKey, std::size_t> regionToIndex;
    std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex;
    std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex;
    ZoneMatrix matrix;
    std::unordered_map<const llvm::Value *, Interval> overflowIntervals;
    std::unordered_map<const llvm::Value *, Interval> memory;
    RegionMap regionMemory;
    std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers;
    PointerRegionMap pointerRegionMemory;
    std::set<uint32_t> zeroInitRegions;
    std::set<uint32_t> foldedRecentRegions;
    mutable std::shared_ptr<const ZoneMatrix> closureCache;
    mutable std::atomic<int8_t> infeasibleCache{-1};

    Storage() = default;
    Storage(bool bottom, bool closed)
        : isBottom(bottom), isMatrixClosed(closed) {
      if (bottom)
        infeasibleCache.store(1, std::memory_order_relaxed);
    }
    Storage(const Storage &o)
        : isBottom(o.isBottom), isMatrixClosed(o.isMatrixClosed),
          varToIndex(o.varToIndex), regionToIndex(o.regionToIndex),
          ptrOffsetToIndex(o.ptrOffsetToIndex),
          allocSizeToIndex(o.allocSizeToIndex), matrix(o.matrix),
          overflowIntervals(o.overflowIntervals), memory(o.memory),
          regionMemory(o.regionMemory), pointers(o.pointers),
          pointerRegionMemory(o.pointerRegionMemory),
          zeroInitRegions(o.zeroInitRegions),
          foldedRecentRegions(o.foldedRecentRegions),
          closureCache(o.closureCache),
          infeasibleCache(o.infeasibleCache.load(std::memory_order_relaxed)) {}
  };

  ZoneState() : storage_(sharedTopStorage()) {}
  explicit ZoneState(bool isBottom)
      : storage_(isBottom ? sharedBottomStorage() : sharedTopStorage()) {}

  static ZoneState fromStorage(std::shared_ptr<Storage> s) {
    if (!s || s->isBottom)
      return ZoneState(true);
    return ZoneState(std::shared_ptr<const Storage>(std::move(s)));
  }

  ZoneState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
            ZoneMatrix matrix, bool isBottom = false, bool isClosed = false) {
    if (isBottom) {
      storage_ = sharedBottomStorage();
      return;
    }
    auto s = std::make_shared<Storage>(false, isClosed);
    s->varToIndex = std::move(varToIndex);
    s->matrix = std::move(matrix);
    storage_ = std::move(s);
  }

  ZoneState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
            std::map<RegionKey, std::size_t> regionToIndex, ZoneMatrix matrix,
            bool isBottom = false, bool isClosed = false) {
    if (isBottom) {
      storage_ = sharedBottomStorage();
      return;
    }
    auto s = std::make_shared<Storage>(false, isClosed);
    s->varToIndex = std::move(varToIndex);
    s->regionToIndex = std::move(regionToIndex);
    s->matrix = std::move(matrix);
    storage_ = std::move(s);
  }

  bool isBottom() const { return storage_->isBottom; }
  std::uint64_t storageId() const noexcept { return storage_->storageId; }
  bool isMatrixClosed() const noexcept { return storage_->isMatrixClosed; }
  void setBottom(bool b) {
    if (b)
      storage_ = sharedBottomStorage();
    else if (storage_->isBottom)
      storage_ = sharedTopStorage();
  }

  const std::unordered_map<const llvm::Value *, std::size_t> &
  varToIndex() const {
    return storage_->varToIndex;
  }
  const std::unordered_map<const llvm::Value *, Interval> &
  overflowIntervals() const {
    return storage_->overflowIntervals;
  }
  std::optional<Interval> getOverflowInterval(const llvm::Value *v) const {
    auto it = storage_->overflowIntervals.find(v);
    if (it == storage_->overflowIntervals.end())
      return std::nullopt;
    return it->second;
  }
  void setOverflowInterval(const llvm::Value *v, Interval iv) {
    if (!v)
      return;
    if (iv.isBottom()) {
      canonicalizeBottom();
      return;
    }
    if (iv.isTop()) {
      if (storage_->overflowIntervals.find(v) ==
          storage_->overflowIntervals.end())
        return;
      ensureMutable().overflowIntervals.erase(v);
    } else {
      ensureMutable().overflowIntervals[v] = std::move(iv);
    }
  }
  const std::map<RegionKey, std::size_t> &regionToIndex() const {
    return storage_->regionToIndex;
  }
  const std::unordered_map<const llvm::Value *, std::size_t> &
  ptrOffsetToIndex() const {
    return storage_->ptrOffsetToIndex;
  }
  const std::unordered_map<const llvm::Value *, std::size_t> &
  allocSizeToIndex() const {
    return storage_->allocSizeToIndex;
  }
  const ZoneMatrix &matrix() const { return storage_->matrix; }

  const std::unordered_map<const llvm::Value *, Interval> &memory() const {
    return storage_->memory;
  }
  RegionMap &regionMemory() { return ensureMutable().regionMemory; }
  const RegionMap &regionMemory() const { return storage_->regionMemory; }
  PointerRegionMap &pointerRegionMemory() {
    return ensureMutable().pointerRegionMemory;
  }
  const PointerRegionMap &pointerRegionMemory() const {
    return storage_->pointerRegionMemory;
  }
  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    auto it = storage_->pointers.find(v);
    if (it == storage_->pointers.end())
      return std::nullopt;
    return it->second;
  }
  void setPointer(const llvm::Value *v, PointerAbstractValue p) {
    if (p.isTop()) {
      if (storage_->pointers.find(v) == storage_->pointers.end())
        return;
      ensureMutable().pointers.erase(v);
    } else {
      ensureMutable().pointers[v] = std::move(p);
    }
  }
  std::unordered_map<const llvm::Value *, PointerAbstractValue> &pointers() {
    return ensureMutable().pointers;
  }
  const std::unordered_map<const llvm::Value *, PointerAbstractValue> &
  pointers() const {
    return storage_->pointers;
  }
  std::set<uint32_t> &zeroInitRegions() {
    return ensureMutable().zeroInitRegions;
  }
  const std::set<uint32_t> &zeroInitRegions() const {
    return storage_->zeroInitRegions;
  }
  std::set<uint32_t> &foldedRecentRegions() {
    return ensureMutable().foldedRecentRegions;
  }
  const std::set<uint32_t> &foldedRecentRegions() const {
    return storage_->foldedRecentRegions;
  }
  void clearRegionMemory() {
    if (storage_->regionMemory.empty() &&
        storage_->pointerRegionMemory.empty() &&
        storage_->zeroInitRegions.empty())
      return;
    Storage &s = ensureMutable();
    s.regionMemory.clear();
    s.pointerRegionMemory.clear();
    s.zeroInitRegions.clear();
  }

  ZoneState join(const ZoneState &other) const;
  ZoneState widen(const ZoneState &other) const;
  ZoneState widenWithThresholds(const ZoneState &other,
                                const std::vector<int64_t> &thresholds) const;
  ZoneState narrow(const ZoneState &other) const;
  ZoneState narrowWithThresholds(const ZoneState &other,
                                 const std::vector<int64_t> &thresholds) const;
  ZoneState narrowDescending(const ZoneState &other) const;

  bool isContainedIn(const ZoneState &b) const;
  bool operator==(const ZoneState &o) const;
  bool operator!=(const ZoneState &o) const { return !(*this == o); }

  std::vector<std::vector<const llvm::Value *>> connectedVariablePacks() const;
  std::size_t packCount() const {
    return storage_->matrix.connectedComponents().size();
  }

  void print(llvm::raw_ostream &out) const;

  const ZoneMatrix &closedMatrix() const;
  bool isInfeasible() const;
  void compactUnconstrainedVars();
  void forgetScalar(const llvm::Value *v);
  void renameScalars(
      const std::map<const llvm::Value *, const llvm::Value *> &renaming);
  void clearAllMemory();
  bool tightenDiffEdge(std::size_t fromIdx, std::size_t toIdx, int64_t bound);

  void invalidateClosureCache() {
    Storage &s = ensureMutable();
    s.isMatrixClosed = false;
    s.closureCache.reset();
    s.infeasibleCache.store(-1, std::memory_order_relaxed);
  }

private:
  explicit ZoneState(std::shared_ptr<const Storage> storage)
      : storage_(std::move(storage)) {}

  static const std::shared_ptr<const Storage> &sharedTopStorage() {
    static const std::shared_ptr<const Storage> kTop =
        std::make_shared<const Storage>(false, true);
    return kTop;
  }
  static const std::shared_ptr<const Storage> &sharedBottomStorage() {
    static const std::shared_ptr<const Storage> kBottom =
        std::make_shared<const Storage>(true, false);
    return kBottom;
  }

  Storage &ensureMutable() {
    if (storage_.use_count() != 1 || storage_ == sharedTopStorage() ||
        storage_ == sharedBottomStorage()) {
      storage_ = std::make_shared<Storage>(*storage_);
    } else {
      const_cast<Storage *>(storage_.get())->storageId =
          Storage::nextStorageId();
    }
    return *const_cast<Storage *>(storage_.get());
  }

  void canonicalizeBottom();
  std::shared_ptr<const Storage> storage_;
};

/// Monolithic Split-DBM Zone domain implementing `AbstractDomain<Transition, ZoneState>`.
class ZoneDomain final : public AbstractDomain<Transition, ZoneState> {
public:
  static constexpr std::size_t kDefaultMaxRelationalVars = 512;

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    result.reserve(state.varToIndex().size() + state.overflowIntervals().size());
    for (const auto &entry : state.varToIndex())
      result.push_back(entry.first);
    for (const auto &entry : state.overflowIntervals())
      result.push_back(entry.first);
    return result;
  }
  static std::vector<RegionKey> trackedRegionMemory(const State &state);
  static Interval queryRegionMemory(const State &state, const RegionKey &key);
  static void refineRegionMemory(State &state, const RegionKey &key,
                                 const Interval &interval);

  ZoneDomain() = default;
  explicit ZoneDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  ZoneDomain(const BlockTransferPolicy *policy,
             lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  ZoneDomain(const BlockTransferPolicy *policy,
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
  void setMaxRelationalVars(std::size_t maxVars) {
    maxRelationalVars_ = std::max<std::size_t>(1, maxVars);
  }
  std::size_t getMaxRelationalVars() const { return maxRelationalVars_; }

  ZoneState top() const override { return ZoneState(false); }
  ZoneState bottom() const override { return ZoneState(true); }
  bool isBottom(const ZoneState &s) const override {
    return s.isBottom() || s.isInfeasible();
  }
  bool leq(const ZoneState &a, const ZoneState &b) const override {
    return a.isContainedIn(b);
  }
  bool equal(const ZoneState &a, const ZoneState &b) const override {
    return a == b;
  }
  ZoneState join(const ZoneState &a, const ZoneState &b) const override {
    return a.join(b);
  }
  ZoneState widen(const ZoneState &prev,
                  const ZoneState &next) const override {
    return prev.widen(next);
  }
  ZoneState
  widenWithThresholds(const ZoneState &prev, const ZoneState &next,
                      const std::vector<int64_t> &thresholds) const override {
    return prev.widenWithThresholds(next, thresholds);
  }
  ZoneState narrow(const ZoneState &prev,
                   const ZoneState &next) const override {
    return prev.narrow(next);
  }
  ZoneState
  narrowWithThresholds(const ZoneState &prev, const ZoneState &next,
                       const std::vector<int64_t> &thresholds) const override {
    return prev.narrowWithThresholds(next, thresholds);
  }
  ZoneState narrowDescending(const State &prev, const State &next) const {
    return prev.narrowDescending(next);
  }
  bool supportsNarrowing() const override { return true; }
  State meet(const State &a, const State &b) const override {
    return a.narrow(b);
  }
  bool supportsMeet() const override { return true; }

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

  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);
  static void
  assignLinear(State &state, const llvm::Value *destination,
               const LinearExpression &expression,
               std::size_t maxRelationalVars = kDefaultMaxRelationalVars);
  static void addConstraints(
      State &state, const std::vector<LinearConstraint> &constraints,
      std::size_t maxRelationalVars = kDefaultMaxRelationalVars);
  static void preimageAffine(State &post, const llvm::Value *destination,
                             const llvm::Value *source, int sign,
                             int64_t offset);

  ZoneState applyBlockTransfer(llvm::BasicBlock *bb, const ZoneState &in) const;
  ZoneState applyBlockTransfer(llvm::BasicBlock *bb, const ZoneState &in,
                               const llvm::Instruction *segmentStart,
                               const llvm::Instruction *stopBefore) const;
  ZoneState applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                const ZoneState &in) const;
  ZoneState applyBlockWiseHavoc(llvm::BasicBlock *bb, const ZoneState &in,
                                const llvm::Instruction *segmentStart,
                                const llvm::Instruction *stopBefore) const;

  ZoneState post(const Transition &t, const ZoneState &in) const override;
  bool supportsBackwardPost() const override { return true; }
  ZoneState backwardPost(const Transition &t, const ZoneState &preInvariant,
                         const ZoneState &postState) const override;
  ZoneState postCall(const Transition &t,
                     const ZoneState &callerState) const override;
  ZoneState postReturn(const Transition &t, const ZoneState &callerState,
                       const ZoneState &calleeSummary) const override;

  ZoneState assumeCondition(const ZoneState &in, const llvm::Value *condition,
                            bool truthy = true) const;

  static Interval queryInterval(const ZoneState &state, const llvm::Value *v);
  static Interval queryIntervalUnchecked(const ZoneState &state,
                                         const llvm::Value *v);
  static std::optional<int64_t> queryDiffBound(const ZoneState &state,
                                               const llvm::Value *v1,
                                               const llvm::Value *v2);
  static PointerAbstractValue
  queryPointer(const ZoneState &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);
  static Interval
  queryPtrRemainingBytes(const ZoneState &state, const llvm::Value *v,
                         const HeapRegionOracle *oracle = nullptr);

private:
  static State forgetVarsImpl(State s, const llvm::Value *const *vars,
                              std::size_t count);

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  std::size_t maxRelationalVars_ = kDefaultMaxRelationalVars;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
