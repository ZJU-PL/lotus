//===-- Verification/Plasma/Domain/OctagonDomain.h
//---------------------------===//
//
// Octagon domain. Miné's octagon:
// ±vi ± vj ≤ c; OctagonState holds varToIndex + OctagonMatrix; join = max,
// widen = widenSimple, isBottom = strongClosure then hasNegativeSelfLoop.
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
#include "Verification/Plasma/Domain/Primitives/OctagonMatrix.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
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

/// Octagon state: varToIndex (Value* -> block index), matrix
class OctagonState {
public:
  friend class OctagonDomain;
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
    OctagonMatrix matrix;
    std::unordered_map<const llvm::Value *, Interval> overflowIntervals;
    std::unordered_map<const llvm::Value *, Interval> memory;
    RegionMap regionMemory;
    std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers;
    PointerRegionMap pointerRegionMemory;
    std::set<uint32_t> zeroInitRegions;
    std::set<uint32_t> foldedRecentRegions;
    mutable std::shared_ptr<const OctagonMatrix> closureCache;
    mutable std::atomic<int8_t> negLoopCache{-1};

    Storage() = default;
    Storage(bool bottom, bool closed)
        : isBottom(bottom), isMatrixClosed(closed) {
      if (bottom)
        negLoopCache.store(1, std::memory_order_relaxed);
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
          negLoopCache(o.negLoopCache.load(std::memory_order_relaxed)) {}
  };

  OctagonState() : storage_(sharedTopStorage()) {}
  explicit OctagonState(bool isBottom)
      : storage_(isBottom ? sharedBottomStorage() : sharedTopStorage()) {}

  /// Construct directly from a populated COW storage block (for internal
  /// transfer/join builders).
  static OctagonState fromStorage(std::shared_ptr<Storage> s) {
    if (!s || s->isBottom)
      return OctagonState(true);
    return OctagonState(std::shared_ptr<const Storage>(std::move(s)));
  }

  /// Build state from explicit varToIndex and matrix (for block transfer).
  OctagonState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
               OctagonMatrix matrix, bool isBottom = false,
               bool isClosed = false) {
    if (isBottom) {
      storage_ = sharedBottomStorage();
      return;
    }
    auto s = std::make_shared<Storage>(false, isClosed);
    s->varToIndex = std::move(varToIndex);
    s->matrix = std::move(matrix);
    storage_ = std::move(s);
  }

  OctagonState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
               std::map<RegionKey, std::size_t> regionToIndex,
               OctagonMatrix matrix, bool isBottom = false,
               bool isClosed = false) {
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

  OctagonState(
      std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
      std::map<RegionKey, std::size_t> regionToIndex,
      std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex,
      std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex,
      OctagonMatrix matrix, bool isBottom = false, bool isClosed = false) {
    if (isBottom) {
      storage_ = sharedBottomStorage();
      return;
    }
    auto s = std::make_shared<Storage>(false, isClosed);
    s->varToIndex = std::move(varToIndex);
    s->regionToIndex = std::move(regionToIndex);
    s->ptrOffsetToIndex = std::move(ptrOffsetToIndex);
    s->allocSizeToIndex = std::move(allocSizeToIndex);
    s->matrix = std::move(matrix);
    storage_ = std::move(s);
  }

  bool isBottom() const { return storage_->isBottom; }
  std::uint64_t storageId() const noexcept { return storage_->storageId; }
  bool isMatrixClosed() const noexcept { return storage_->isMatrixClosed; }
  void setBottom(bool b) {
    if (b) {
      storage_ = sharedBottomStorage();
    } else if (storage_->isBottom) {
      storage_ = sharedTopStorage();
    }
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
  const OctagonMatrix &matrix() const { return storage_->matrix; }

  std::optional<Interval> getMemory(const llvm::Value *region) const {
    auto it = storage_->memory.find(region);
    if (it == storage_->memory.end())
      return std::nullopt;
    return it->second;
  }
  void setMemory(const llvm::Value *region, Interval i) {
    if (i.isTop()) {
      if (storage_->memory.find(region) == storage_->memory.end())
        return;
      ensureMutable().memory.erase(region);
    } else {
      ensureMutable().memory[region] = std::move(i);
    }
  }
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

  OctagonState join(const OctagonState &other) const;

  OctagonState widen(const OctagonState &other) const;

  OctagonState
  widenWithThresholds(const OctagonState &other,
                      const std::vector<int64_t> &thresholds) const;

  OctagonState narrow(const OctagonState &other) const;

  OctagonState
  narrowWithThresholds(const OctagonState &other,
                       const std::vector<int64_t> &thresholds) const;

  /// Classical terminating descending narrowing: only tightens +inf bounds in
  /// `*this` to finite bounds in `other`.
  OctagonState narrowDescending(const OctagonState &other) const;

  bool isContainedIn(const OctagonState &b) const;

  bool operator==(const OctagonState &o) const;
  bool operator!=(const OctagonState &o) const { return !(*this == o); }

  /// Connected relational variable packs (connected components of matrix_).
  std::vector<std::vector<const llvm::Value *>> connectedVariablePacks() const;
  std::size_t packCount() const {
    return storage_->matrix.connectedComponents().size();
  }

  /// Print the state summary to an output stream.
  void print(llvm::raw_ostream &out) const;

  const OctagonMatrix &closedMatrix() const;

  /// True if strong closure has a negative self-loop.
  /// The strong closure is computed lazily and cached to avoid O(n³)
  /// recomputation on every isBottom() call in the hot path of the DAG
  /// interpreter.
  bool hasNegativeSelfLoop() const;

  /// Drop variables that carry no finite off-diagonal constraints (or negative
  /// self-loops) so unconstrained SSA temporaries do not bloat matrix_ dim.
  void compactUnconstrainedVars();

  /// Tighten term(col) - term(row) <= bound directly on this state's matrix,
  /// preserving closure incrementally. Returns true iff the matrix changed.
  bool tightenEdge(std::size_t row, std::size_t col, int64_t bound);

  /// Invalidate the cached strong closure (call after mutating matrix_).
  void invalidateClosureCache() {
    Storage &s = ensureMutable();
    s.isMatrixClosed = false;
    s.closureCache.reset();
    s.negLoopCache.store(-1, std::memory_order_relaxed);
  }

private:
  explicit OctagonState(std::shared_ptr<const Storage> storage)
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
  static OctagonMatrix expandAndRearrange(const OctagonMatrix &m,
                                          const std::vector<std::size_t> &copy,
                                          std::size_t n);

  std::shared_ptr<const Storage> storage_;
};

/// Octagon domain implementing AbstractDomain<Transition, OctagonState>.
/// When BlockTransferPolicy marks a block as block-wise, post(Edge) uses
/// applyBlockWiseHavoc (add all defined values as unconstrained).
class OctagonDomain final : public AbstractDomain<Transition, OctagonState> {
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
  /// Exact memory keys known either to the sparse map or the relational DBM.
  /// Width-specific smashed summaries remain available through regionMemory().
  static std::vector<RegionKey> trackedRegionMemory(const State &state);
  /// Intersect the sparse-memory fact with the closed DBM cell projection.
  static Interval queryRegionMemory(const State &state, const RegionKey &key);
  /// Conjoin a memory fact without store invalidation. Singleton cells also
  /// refine the DBM, propagating the bound through scalar and cell relations.
  static void refineRegionMemory(State &state, const RegionKey &key,
                                 const Interval &interval);
  OctagonDomain() = default;
  explicit OctagonDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  OctagonDomain(const BlockTransferPolicy *policy,
                lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  OctagonDomain(const BlockTransferPolicy *policy,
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

  OctagonState top() const override { return OctagonState(false); }
  OctagonState bottom() const override { return OctagonState(true); }
  bool isBottom(const OctagonState &s) const override {
    return s.isBottom() || s.hasNegativeSelfLoop();
  }
  bool leq(const OctagonState &a, const OctagonState &b) const override {
    return a.isContainedIn(b);
  }
  OctagonState join(const OctagonState &a,
                    const OctagonState &b) const override {
    return a.join(b);
  }
  OctagonState widen(const OctagonState &prev,
                     const OctagonState &next) const override {
    return prev.widen(next);
  }
  OctagonState
  widenWithThresholds(const OctagonState &prev, const OctagonState &next,
                      const std::vector<int64_t> &thresholds) const override {
    return prev.widenWithThresholds(next, thresholds);
  }
  OctagonState narrow(const OctagonState &prev,
                      const OctagonState &next) const override {
    return prev.narrow(next);
  }
  OctagonState
  narrowWithThresholds(const OctagonState &prev, const OctagonState &next,
                       const std::vector<int64_t> &thresholds) const override {
    return prev.narrowWithThresholds(next, thresholds);
  }
  OctagonState narrowDescending(const State &prev, const State &next) const {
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

  static void forgetScalar(State &state, const llvm::Value *v);
  static void renameScalars(
      State &state,
      const std::map<const llvm::Value *, const llvm::Value *> &renaming);
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);
  static void assignLinear(State &state, const llvm::Value *destination,
                           const LinearExpression &expression);
  /// Substitute destination = sign*source+offset in a post-state. The caller
  /// establishes non-wrapping semantics before intersecting with a pre-state.
  static void preimageAffine(State &post, const llvm::Value *destination,
                             const llvm::Value *source, int sign,
                             int64_t offset);
  static void addConstraints(
      State &state, const std::vector<LinearConstraint> &constraints,
      std::size_t maxRelationalVars = kDefaultMaxRelationalVars);

  /// Apply block transfer (copy/constant/affine; non-linear ops havoc).
  /// Implemented in OctagonDomain.cpp.
  OctagonState applyBlockTransfer(llvm::BasicBlock *bb,
                                  const OctagonState &in) const;
  OctagonState applyBlockTransfer(llvm::BasicBlock *bb, const OctagonState &in,
                                  const llvm::Instruction *segmentStart,
                                  const llvm::Instruction *stopBefore) const;
  /// Block-wise fast path: add all values defined in \p bb as unconstrained
  /// (top).
  OctagonState applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                   const OctagonState &in) const;
  OctagonState applyBlockWiseHavoc(llvm::BasicBlock *bb, const OctagonState &in,
                                   const llvm::Instruction *segmentStart,
                                   const llvm::Instruction *stopBefore) const;
  OctagonState post(const Transition &t, const OctagonState &in) const override;
  bool supportsBackwardPost() const override { return true; }
  OctagonState backwardPost(const Transition &t, const OctagonState &preInvariant,
                            const OctagonState &postState) const override;
  OctagonState postCall(const Transition &t,
                        const OctagonState &callerState) const override;
  OctagonState postReturn(const Transition &t, const OctagonState &callerState,
                          const OctagonState &calleeSummary) const override;

  /// Query the sound interval for \p v in \p state via octagon closure.
  static Interval queryInterval(const OctagonState &state,
                                const llvm::Value *v);
  /// Fast interval query when caller has already verified `!state.isBottom()
  /// && !state.hasNegativeSelfLoop()`.
  static Interval queryIntervalUnchecked(const OctagonState &state,
                                         const llvm::Value *v);

  /// Query abstract pointer (bases, nullability, offset, allocBytes) for \p v.
  static PointerAbstractValue
  queryPointer(const OctagonState &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);

  /// Query sound remaining bytes (`allocSize - ptrOffset`) via DBM closure.
  static Interval
  queryPtrRemainingBytes(const OctagonState &state, const llvm::Value *v,
                         const HeapRegionOracle *oracle = nullptr);

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  OctagonState assumeCondition(const OctagonState &in,
                               const llvm::Value *condition,
                               bool truthy = true) const;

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
