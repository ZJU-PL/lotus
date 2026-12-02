//===-- Verification/Sifa/Domain/OctagonDomain.h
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

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Numeric/IntervalDomain.h"
#include "Verification/Sifa/Domain/Primitives/LinearConstraints.h"
#include "Verification/Sifa/Domain/Primitives/OctagonMatrix.h"
#include "Verification/Sifa/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemoryMap.h"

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
namespace sifa {

/// Octagon state: varToIndex (Value* -> block index), matrix
class OctagonState {
public:
  OctagonState() = default;
  explicit OctagonState(bool isBottom) : isBottom_(isBottom) {}

  /// Build state from explicit varToIndex and matrix (for block transfer).
  OctagonState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
               OctagonMatrix matrix, bool isBottom = false,
               bool isClosed = false)
      : isBottom_(isBottom), isMatrixClosed_(isClosed),
        varToIndex_(std::move(varToIndex)), matrix_(std::move(matrix)) {
    if (isBottom_)
      canonicalizeBottom();
  }

  OctagonState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
               std::map<RegionKey, std::size_t> regionToIndex,
               OctagonMatrix matrix, bool isBottom = false,
               bool isClosed = false)
      : isBottom_(isBottom), isMatrixClosed_(isClosed),
        varToIndex_(std::move(varToIndex)),
        regionToIndex_(std::move(regionToIndex)), matrix_(std::move(matrix)) {
    if (isBottom_)
      canonicalizeBottom();
  }

  OctagonState(
      std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
      std::map<RegionKey, std::size_t> regionToIndex,
      std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex,
      std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex,
      OctagonMatrix matrix, bool isBottom = false, bool isClosed = false)
      : isBottom_(isBottom), isMatrixClosed_(isClosed),
        varToIndex_(std::move(varToIndex)),
        regionToIndex_(std::move(regionToIndex)),
        ptrOffsetToIndex_(std::move(ptrOffsetToIndex)),
        allocSizeToIndex_(std::move(allocSizeToIndex)),
        matrix_(std::move(matrix)) {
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

  const std::unordered_map<const llvm::Value *, std::size_t> &
  varToIndex() const {
    return varToIndex_;
  }
  const std::unordered_map<const llvm::Value *, Interval> &
  overflowIntervals() const {
    return overflowIntervals_;
  }
  std::optional<Interval> getOverflowInterval(const llvm::Value *v) const {
    auto it = overflowIntervals_.find(v);
    if (it == overflowIntervals_.end())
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
    if (iv.isTop())
      overflowIntervals_.erase(v);
    else
      overflowIntervals_[v] = std::move(iv);
  }
  const std::map<RegionKey, std::size_t> &regionToIndex() const {
    return regionToIndex_;
  }
  const std::unordered_map<const llvm::Value *, std::size_t> &
  ptrOffsetToIndex() const {
    return ptrOffsetToIndex_;
  }
  const std::unordered_map<const llvm::Value *, std::size_t> &
  allocSizeToIndex() const {
    return allocSizeToIndex_;
  }
  const OctagonMatrix &matrix() const { return matrix_; }

  std::optional<Interval> getMemory(const llvm::Value *region) const {
    auto it = memory_.find(region);
    if (it == memory_.end())
      return std::nullopt;
    return it->second;
  }
  void setMemory(const llvm::Value *region, Interval i) {
    if (i.isTop())
      memory_.erase(region);
    else
      memory_[region] = std::move(i);
  }
  const std::unordered_map<const llvm::Value *, Interval> &memory() const {
    return memory_;
  }

  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;
  PointerRegionMap &pointerRegionMemory() { return pointerRegionMemory_; }
  const PointerRegionMap &pointerRegionMemory() const {
    return pointerRegionMemory_;
  }
  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    auto it = pointers_.find(v);
    if (it == pointers_.end())
      return std::nullopt;
    return it->second;
  }
  void setPointer(const llvm::Value *v, PointerAbstractValue p) {
    if (p.isTop())
      pointers_.erase(v);
    else
      pointers_[v] = std::move(p);
  }
  std::unordered_map<const llvm::Value *, PointerAbstractValue> &pointers() {
    return pointers_;
  }
  const std::unordered_map<const llvm::Value *, PointerAbstractValue> &
  pointers() const {
    return pointers_;
  }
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
  std::size_t packCount() const { return matrix_.connectedComponents().size(); }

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
    isMatrixClosed_ = false;
    closureCache_ = std::nullopt;
  }

private:
  void canonicalizeBottom();
  static OctagonMatrix expandAndRearrange(const OctagonMatrix &m,
                                          const std::vector<std::size_t> &copy,
                                          std::size_t n);

  bool isBottom_ = false;
  bool isMatrixClosed_ = false;
  std::unordered_map<const llvm::Value *, std::size_t> varToIndex_;
  std::map<RegionKey, std::size_t> regionToIndex_;
  std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex_;
  std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex_;
  OctagonMatrix matrix_;
  /// Unary interval fallback for scalar variables beyond the relational budget.
  /// Disjoint from varToIndex_; never loses unary precision on large functions.
  std::unordered_map<const llvm::Value *, Interval> overflowIntervals_;
  std::unordered_map<const llvm::Value *, Interval> memory_;
  RegionMap regionMemory_;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers_;
  PointerRegionMap pointerRegionMemory_;
  std::set<uint32_t> zeroInitRegions_;
  std::set<uint32_t> foldedRecentRegions_;
  /// Lazily computed strong closure cache. Mutable so hasNegativeSelfLoop() is
  /// const.
  mutable std::optional<OctagonMatrix> closureCache_;
};

/// Octagon domain implementing AbstractDomain<Transition, OctagonState>.
/// When BlockTransferPolicy marks a block as block-wise, post(Edge) uses
/// applyBlockWiseHavoc (add all defined values as unconstrained).
class OctagonDomain final : public AbstractDomain<Transition, OctagonState> {
public:
  static constexpr std::size_t kDefaultMaxRelationalVars = 256;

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
    maxRelationalVars_ = maxVars;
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
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);
  static void assignLinear(State &state, const llvm::Value *destination,
                           const LinearExpression &expression);
  /// Substitute destination = sign*source+offset in a post-state. The caller
  /// establishes non-wrapping semantics before intersecting with a pre-state.
  static void preimageAffine(State &post, const llvm::Value *destination,
                             const llvm::Value *source, int sign,
                             int64_t offset);
  static void addConstraints(State &state,
                             const std::vector<LinearConstraint> &constraints);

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
  OctagonState postCall(const Transition &t,
                        const OctagonState &callerState) const override;
  OctagonState postReturn(const Transition &t, const OctagonState &callerState,
                          const OctagonState &calleeSummary) const override;

  /// Query the sound interval for \p v in \p state via octagon closure.
  static Interval queryInterval(const OctagonState &state,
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
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  std::size_t maxRelationalVars_ = kDefaultMaxRelationalVars;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus
