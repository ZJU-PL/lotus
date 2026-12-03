//===-- Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h ------------===//
//
// Copy-on-Write Variable-Packed Octagon Domain.
//
// Decomposes relational octagonal constraints into independent connected
// equivalence classes ("packs") managed by VarPackMap<const llvm::Value *,
// OctagonPack, Interval>. Isolated unary variables live in a persistent AVL
// interval map with zero matrix overhead.
//
// Key properties:
//   - No monolithic 128/256-variable relational cliff: hundreds of unrelated
//     variables in small packs remain fully relational within each pack.
//   - O(1) copy of untouched packs across CFG edges (shared_ptr refcount).
//   - O(1) pointer-equality short-circuiting on operator==, leq, join, widen,
//     meet, narrow, and narrowDescending whenever packs share identity.
//   - Full LLVM IR transfer parity with OctagonDomain.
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
#include "Verification/Plasma/Domain/Primitives/OctagonMatrix.h"
#include "Verification/Plasma/Domain/Primitives/PersistentMap.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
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

/// Self-contained relational octagon over a small connected subset of
/// variables. Stored behind std::shared_ptr<const OctagonPack> inside
/// VarPackMap for O(1) sharing and pointer-equality short-circuiting.
struct OctagonPack {
  llvm::SmallDenseMap<const llvm::Value *, std::size_t, 8> varToIndex;
  llvm::SmallVector<const llvm::Value *, 8> indexToVar;
  OctagonMatrix matrix;
  bool isClosed = false;
  mutable std::shared_ptr<const OctagonMatrix> closureCache;
  mutable std::atomic<int8_t> negLoopCache_{-1}; // -1=unknown, 0=false, 1=true

  OctagonPack() = default;
  explicit OctagonPack(std::size_t nVars)
      : indexToVar(nVars, nullptr), matrix(nVars) {}
  OctagonPack(const OctagonPack &other)
      : varToIndex(other.varToIndex), indexToVar(other.indexToVar),
        matrix(other.matrix), isClosed(other.isClosed),
        closureCache(other.closureCache),
        negLoopCache_(other.negLoopCache_.load(std::memory_order_relaxed)) {}
  OctagonPack(OctagonPack &&other) noexcept
      : varToIndex(std::move(other.varToIndex)),
        indexToVar(std::move(other.indexToVar)),
        matrix(std::move(other.matrix)), isClosed(other.isClosed),
        closureCache(std::move(other.closureCache)),
        negLoopCache_(other.negLoopCache_.load(std::memory_order_relaxed)) {}
  OctagonPack &operator=(const OctagonPack &other) {
    if (this != &other) {
      varToIndex = other.varToIndex;
      indexToVar = other.indexToVar;
      matrix = other.matrix;
      isClosed = other.isClosed;
      closureCache = other.closureCache;
      negLoopCache_.store(other.negLoopCache_.load(std::memory_order_relaxed),
                          std::memory_order_relaxed);
    }
    return *this;
  }
  OctagonPack &operator=(OctagonPack &&other) noexcept {
    if (this != &other) {
      varToIndex = std::move(other.varToIndex);
      indexToVar = std::move(other.indexToVar);
      matrix = std::move(other.matrix);
      isClosed = other.isClosed;
      closureCache = std::move(other.closureCache);
      negLoopCache_.store(other.negLoopCache_.load(std::memory_order_relaxed),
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
    negLoopCache_.store(-1, std::memory_order_relaxed);
  }

  void invalidateClosureCache() {
    isClosed = false;
    clearClosureCache();
  }

  const OctagonMatrix &closedMatrix() const;
  bool hasNegativeSelfLoop() const;
  bool isTop() const;

  Interval queryInterval(const llvm::Value *v) const;
  /// Tightest upper bound `c` for `v1 - v2 <= c` within this pack.
  std::optional<int64_t> queryDiffBound(const llvm::Value *v1,
                                        const llvm::Value *v2) const;

  /// Combine two variable-disjoint packs into a single block-diagonal pack
  /// (optionally preserving closure when both inputs are closed).
  static OctagonPack mergeDisjoint(const OctagonPack &a, const OctagonPack &b,
                                   bool preserveClosureIfBothClosed = false);
  static OctagonPack join(const OctagonPack &a, const OctagonPack &b);
  static OctagonPack widen(const OctagonPack &prev, const OctagonPack &next);
  static OctagonPack
  widenWithThresholds(const OctagonPack &prev, const OctagonPack &next,
                      const std::vector<int64_t> &thresholds);
  static OctagonPack meet(const OctagonPack &a, const OctagonPack &b);
  static OctagonPack narrow(const OctagonPack &a, const OctagonPack &b);
  static OctagonPack
  narrowWithThresholds(const OctagonPack &a, const OctagonPack &b,
                       const std::vector<int64_t> &thresholds);
  static OctagonPack narrowDescending(const OctagonPack &a,
                                      const OctagonPack &b);

  bool isContainedIn(const OctagonPack &other) const;
  bool operator==(const OctagonPack &other) const;
  bool operator!=(const OctagonPack &other) const { return !(*this == other); }
};

/// State of the Copy-on-Write Variable-Packed Octagon domain.
class PackedOctagonState {
public:
  using PackMap = VarPackMap<const llvm::Value *, OctagonPack, Interval>;
  using PackId = PackMap::PackId;
  using PackPtr = PackMap::PackPtr;
  using UnaryMap = PackMap::UnaryMap;
  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;
  using PointerMap = PersistentMap<const llvm::Value *, PointerAbstractValue>;

  PackedOctagonState() = default;
  explicit PackedOctagonState(bool isBottom) : isBottom_(isBottom) {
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
    if (const auto *p = pointers_.find(v))
      return *p;
    return std::nullopt;
  }
  void setPointer(const llvm::Value *v, PointerAbstractValue p) {
    if (p.isBottom()) {
      canonicalizeBottom();
      return;
    }
    if (p.isTop())
      pointers_ = pointers_.erase(v);
    else
      pointers_ = pointers_.set(v, std::move(p));
  }
  const PointerMap &pointers() const { return pointers_; }
  PointerMap &pointers() { return pointers_; }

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

  bool hasAnyNegativeSelfLoop() const;

  PackedOctagonState join(const PackedOctagonState &other) const;
  PackedOctagonState widen(const PackedOctagonState &other) const;
  PackedOctagonState
  widenWithThresholds(const PackedOctagonState &other,
                      const std::vector<int64_t> &thresholds) const;
  PackedOctagonState meet(const PackedOctagonState &other) const;
  PackedOctagonState narrow(const PackedOctagonState &other) const;
  PackedOctagonState
  narrowWithThresholds(const PackedOctagonState &other,
                       const std::vector<int64_t> &thresholds) const;
  PackedOctagonState narrowDescending(const PackedOctagonState &other) const;

  bool isContainedIn(const PackedOctagonState &b) const;
  bool operator==(const PackedOctagonState &o) const;
  bool operator!=(const PackedOctagonState &o) const { return !(*this == o); }

  void print(llvm::raw_ostream &out) const;

private:
  void canonicalizeBottom();

  bool isBottom_ = false;
  PackMap packs_;
  RegionMap regionMemory_;
  PointerMap pointers_;
  PointerRegionMap pointerRegionMemory_;
  std::set<uint32_t> zeroInitRegions_;
  std::set<uint32_t> foldedRecentRegions_;
};

/// Variable-packed Octagon abstract domain implementing
/// AbstractDomain<Transition, PackedOctagonState>.
class PackedOctagonDomain final
    : public AbstractDomain<Transition, PackedOctagonState> {
public:
  /// Maximum size of a single connected relational pack. Independent packs
  /// are unbounded in count (no global 128/256-variable cliff).
  static constexpr std::size_t kDefaultMaxPackSize = 128;

  PackedOctagonDomain() = default;
  explicit PackedOctagonDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  PackedOctagonDomain(const BlockTransferPolicy *policy,
                      lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  PackedOctagonDomain(const BlockTransferPolicy *policy,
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

  void setMaxPackSize(std::size_t maxPackSize) {
    maxPackSize_ = std::max<std::size_t>(2, maxPackSize);
  }
  std::size_t getMaxPackSize() const { return maxPackSize_; }

  //===--------------------------------------------------------------------===//
  // AbstractDomain interface
  //===--------------------------------------------------------------------===//

  PackedOctagonState top() const override { return PackedOctagonState(false); }
  PackedOctagonState bottom() const override {
    return PackedOctagonState(true);
  }
  bool isBottom(const PackedOctagonState &s) const override {
    return s.isBottom() || s.hasAnyNegativeSelfLoop();
  }
  bool leq(const PackedOctagonState &a,
           const PackedOctagonState &b) const override {
    return a.isContainedIn(b);
  }
  bool equal(const PackedOctagonState &a,
             const PackedOctagonState &b) const override {
    return a == b;
  }
  PackedOctagonState join(const PackedOctagonState &a,
                          const PackedOctagonState &b) const override {
    return a.join(b);
  }
  PackedOctagonState widen(const PackedOctagonState &prev,
                           const PackedOctagonState &next) const override {
    return prev.widen(next);
  }
  PackedOctagonState
  widenWithThresholds(const PackedOctagonState &prev,
                      const PackedOctagonState &next,
                      const std::vector<int64_t> &thresholds) const override {
    return prev.widenWithThresholds(next, thresholds);
  }
  PackedOctagonState narrow(const PackedOctagonState &prev,
                            const PackedOctagonState &next) const override {
    return prev.narrow(next);
  }
  PackedOctagonState
  narrowWithThresholds(const PackedOctagonState &prev,
                       const PackedOctagonState &next,
                       const std::vector<int64_t> &thresholds) const override {
    return prev.narrowWithThresholds(next, thresholds);
  }
  PackedOctagonState narrowDescending(const State &prev,
                                      const State &next) const {
    return prev.narrowDescending(next);
  }
  bool supportsNarrowing() const override { return true; }
  PackedOctagonState meet(const PackedOctagonState &a,
                          const PackedOctagonState &b) const override {
    return a.meet(b);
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

  PackedOctagonState post(const Transition &t,
                          const PackedOctagonState &in) const override;
  bool supportsBackwardPost() const override { return true; }
  PackedOctagonState
  backwardPost(const Transition &t, const PackedOctagonState &preInvariant,
               const PackedOctagonState &postState) const override;
  PackedOctagonState
  postCall(const Transition &t,
           const PackedOctagonState &callerState) const override;
  PackedOctagonState
  postReturn(const Transition &t, const PackedOctagonState &callerState,
             const PackedOctagonState &calleeSummary) const override;

  //===--------------------------------------------------------------------===//
  // Block transfer & assumption helpers
  //===--------------------------------------------------------------------===//

  PackedOctagonState applyBlockTransfer(llvm::BasicBlock *bb,
                                        const PackedOctagonState &in) const;
  PackedOctagonState
  applyBlockTransfer(llvm::BasicBlock *bb, const PackedOctagonState &in,
                     const llvm::Instruction *segmentStart,
                     const llvm::Instruction *stopBefore) const;
  PackedOctagonState applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                         const PackedOctagonState &in) const;
  PackedOctagonState
  applyBlockWiseHavoc(llvm::BasicBlock *bb, const PackedOctagonState &in,
                      const llvm::Instruction *segmentStart,
                      const llvm::Instruction *stopBefore) const;

  PackedOctagonState assumeCondition(const PackedOctagonState &in,
                                     const llvm::Value *condition,
                                     bool truthy = true) const;

  //===--------------------------------------------------------------------===//
  // Static Query & Refinement Interface (OctagonDomain-compatible)
  //===--------------------------------------------------------------------===//

  static Interval queryInterval(const PackedOctagonState &state,
                                const llvm::Value *v);
  /// Fast interval query when caller has already verified `!state.isBottom()
  /// && !state.hasAnyNegativeSelfLoop()` (avoids O(P) global pack scans).
  static Interval queryIntervalUnchecked(const PackedOctagonState &state,
                                         const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const PackedOctagonState &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);
  static Interval
  queryPtrRemainingBytes(const PackedOctagonState &state, const llvm::Value *v,
                         const HeapRegionOracle *oracle = nullptr);
  /// Query the tightest known upper bound `c` for `v1 - v2 <= c`.
  static std::optional<int64_t>
  queryDiffBound(const PackedOctagonState &state, const llvm::Value *v1,
                 const llvm::Value *v2);
  static std::size_t packCount(const PackedOctagonState &state) {
    return state.packCount();
  }
  static std::vector<const llvm::Value *>
  trackedVariables(const PackedOctagonState &state) {
    return state.isBottom() ? std::vector<const llvm::Value *>{}
                            : state.packs().trackedVariables();
  }
  static void refineInterval(PackedOctagonState &state, const llvm::Value *v,
                             const Interval &iv);
  static void forgetScalar(PackedOctagonState &state, const llvm::Value *v);
  static void renameScalars(
      PackedOctagonState &state,
      const std::map<const llvm::Value *, const llvm::Value *> &renaming);
  static void addConstraints(PackedOctagonState &state,
                             const std::vector<LinearConstraint> &constraints,
                             std::size_t maxPackSize = kDefaultMaxPackSize);
  static void assignLinear(PackedOctagonState &state,
                           const llvm::Value *destination,
                           const LinearExpression &expression,
                           std::size_t maxPackSize = kDefaultMaxPackSize);
  static void preimageAffine(PackedOctagonState &post,
                             const llvm::Value *destination,
                             const llvm::Value *source, int sign,
                             int64_t offset,
                             std::size_t maxPackSize = kDefaultMaxPackSize);

  static std::vector<RegionKey>
  trackedRegionMemory(const PackedOctagonState &state);
  static Interval queryRegionMemory(const PackedOctagonState &state,
                                    const RegionKey &key);
  static void refineRegionMemory(PackedOctagonState &state,
                                 const RegionKey &key,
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
