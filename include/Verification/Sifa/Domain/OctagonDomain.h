//===-- Verification/Sifa/Domain/OctagonDomain.h
//---------------------------===//
//
// Octagon domain (ported from Ultimate Library-Sifa). Miné's octagon:
// ±vi ± vj ≤ c; OctagonState holds varToIndex + OctagonMatrix; join = max,
// widen = widenSimple, isBottom = strongClosure then hasNegativeSelfLoop.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Value.h"

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Domain/IntervalDomain.h"
#include "Verification/Sifa/Domain/OctagonMatrix.h"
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
/// (Ultimate-aligned).
class OctagonState {
public:
  OctagonState() = default;
  explicit OctagonState(bool isBottom) : isBottom_(isBottom) {}

  /// Build state from explicit varToIndex and matrix (for block transfer).
  OctagonState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
               OctagonMatrix matrix, bool isBottom = false,
               bool isClosed = false)
      : isBottom_(isBottom), isMatrixClosed_(isClosed),
        varToIndex_(std::move(varToIndex)), matrix_(std::move(matrix)) {}

  OctagonState(std::unordered_map<const llvm::Value *, std::size_t> varToIndex,
               std::map<RegionKey, std::size_t> regionToIndex,
               OctagonMatrix matrix, bool isBottom = false,
               bool isClosed = false)
      : isBottom_(isBottom), isMatrixClosed_(isClosed),
        varToIndex_(std::move(varToIndex)),
        regionToIndex_(std::move(regionToIndex)), matrix_(std::move(matrix)) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) { isBottom_ = b; }

  const std::unordered_map<const llvm::Value *, std::size_t> &
  varToIndex() const {
    return varToIndex_;
  }
  const std::map<RegionKey, std::size_t> &regionToIndex() const {
    return regionToIndex_;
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
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_;
  }
  void clearRegionMemory() {
    regionMemory_.clear();
    zeroInitRegions_.clear();
  }

  OctagonState join(const OctagonState &other) const {
    if (isBottom_ || hasNegativeSelfLoop())
      return other;
    if (other.isBottom_ || other.hasNegativeSelfLoop())
      return *this;

    // Absent variables denote +inf (top). Element-wise max with +inf leaves
    // a variable completely unconstrained, so only variables present in BOTH
    // states can retain finite bounds after join.
    std::vector<const llvm::Value *> sharedVars;
    std::vector<RegionKey> sharedRegs;
    std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
    const std::size_t limit =
        std::min(varToIndex_.size(), other.varToIndex_.size()) +
        std::min(regionToIndex_.size(), other.regionToIndex_.size());
    sharedVars.reserve(limit);
    sharedPairs.reserve(limit);
    const auto &smaller = (varToIndex_.size() <= other.varToIndex_.size())
                              ? varToIndex_
                              : other.varToIndex_;
    const auto &larger = (varToIndex_.size() <= other.varToIndex_.size())
                             ? other.varToIndex_
                             : varToIndex_;
    const bool thisSmaller = (varToIndex_.size() <= other.varToIndex_.size());
    for (const auto &kv : smaller) {
      auto it = larger.find(kv.first);
      if (it == larger.end())
        continue;
      sharedVars.push_back(kv.first);
      sharedPairs.emplace_back(thisSmaller ? kv.second : it->second,
                               thisSmaller ? it->second : kv.second);
    }
    for (const auto &kv : regionToIndex_) {
      auto it = other.regionToIndex_.find(kv.first);
      if (it == other.regionToIndex_.end())
        continue;
      sharedRegs.push_back(kv.first);
      sharedPairs.emplace_back(kv.second, it->second);
    }

    const OctagonMatrix &c1 = closedMatrix();
    const OctagonMatrix &c2 = other.closedMatrix();
    std::vector<std::size_t> keptPositions;
    OctagonMatrix joinedMat =
        OctagonMatrix::fusedJoin(c1, c2, sharedPairs, keptPositions);

    OctagonState out;
    out.varToIndex_.reserve(keptPositions.size());
    const std::size_t numVars = sharedVars.size();
    for (std::size_t a = 0; a < keptPositions.size(); ++a) {
      const std::size_t pos = keptPositions[a];
      if (pos < numVars)
        out.varToIndex_[sharedVars[pos]] = a;
      else
        out.regionToIndex_[sharedRegs[pos - numVars]] = a;
    }
    out.matrix_ = std::move(joinedMat);
    // Absent memory region denotes top; join only intersects regions present in
    // both states.
    for (const auto &kv : memory_) {
      auto it = other.memory_.find(kv.first);
      if (it == other.memory_.end())
        continue;
      out.setMemory(kv.first, kv.second.join(it->second));
    }
    out.regionMemory_ = regionMemory_;
    out.regionMemory_.joinWith(other.regionMemory_);
    for (uint32_t z : zeroInitRegions_) {
      if (other.zeroInitRegions_.count(z) != 0)
        out.zeroInitRegions_.insert(z);
    }
    return out;
  }

  OctagonState widen(const OctagonState &other) const {
    if (isBottom_ || hasNegativeSelfLoop())
      return other;
    if (other.isBottom_ || other.hasNegativeSelfLoop())
      return *this;

    const OctagonMatrix &otherClosed = other.closedMatrix();
    std::vector<const llvm::Value *> sharedVars;
    std::vector<RegionKey> sharedRegs;
    std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
    sharedVars.reserve(varToIndex_.size());
    sharedPairs.reserve(varToIndex_.size() + regionToIndex_.size());
    for (const auto &kv : varToIndex_) {
      auto it = other.varToIndex_.find(kv.first);
      if (it != other.varToIndex_.end()) {
        sharedVars.push_back(kv.first);
        sharedPairs.emplace_back(kv.second, it->second);
      }
    }
    for (const auto &kv : regionToIndex_) {
      auto it = other.regionToIndex_.find(kv.first);
      if (it != other.regionToIndex_.end()) {
        sharedRegs.push_back(kv.first);
        sharedPairs.emplace_back(kv.second, it->second);
      }
    }

    // Keep LHS unclosed per Miné's octagon widening to ensure termination.
    std::vector<std::size_t> keptPositions;
    OctagonMatrix widenedMat =
        OctagonMatrix::fusedWiden(matrix_, otherClosed, sharedPairs, keptPositions);

    OctagonState out;
    out.varToIndex_.reserve(keptPositions.size());
    const std::size_t numVars = sharedVars.size();
    for (std::size_t a = 0; a < keptPositions.size(); ++a) {
      const std::size_t pos = keptPositions[a];
      if (pos < numVars)
        out.varToIndex_[sharedVars[pos]] = a;
      else
        out.regionToIndex_[sharedRegs[pos - numVars]] = a;
    }
    out.matrix_ = std::move(widenedMat);
    for (const auto &kv : memory_) {
      auto it = other.memory_.find(kv.first);
      if (it == other.memory_.end())
        continue;
      out.setMemory(kv.first, kv.second.widen(it->second));
    }
    out.regionMemory_ = regionMemory_;
    out.regionMemory_.widenWith(other.regionMemory_);
    for (uint32_t z : zeroInitRegions_) {
      if (other.zeroInitRegions_.count(z) != 0)
        out.zeroInitRegions_.insert(z);
    }
    return out;
  }

  bool isContainedIn(const OctagonState &b) const {
    if (isBottom_ || hasNegativeSelfLoop())
      return true;
    if (b.isBottom_ || b.hasNegativeSelfLoop())
      return false;
    const OctagonMatrix &aClosed = closedMatrix();
    const OctagonMatrix &bClosed = b.closedMatrix();

    struct IndexPair {
      bool foundInA = false;
      std::size_t idxA = 0;
      std::size_t idxB = 0;
    };
    std::vector<IndexPair> bVars;
    bVars.reserve(b.varToIndex_.size() + b.regionToIndex_.size());
    for (const auto &kv : b.varToIndex_) {
      auto itA = varToIndex_.find(kv.first);
      bVars.push_back({itA != varToIndex_.end(),
                       itA != varToIndex_.end() ? itA->second : 0, kv.second});
    }
    for (const auto &kv : b.regionToIndex_) {
      auto itA = regionToIndex_.find(kv.first);
      bVars.push_back({itA != regionToIndex_.end(),
                       itA != regionToIndex_.end() ? itA->second : 0, kv.second});
    }
    for (const auto &p1 : bVars) {
      for (const auto &p2 : bVars) {
        for (int si = 0; si < 2; ++si) {
          for (int sj = 0; sj < 2; ++sj) {
            const std::size_t rowB = 2 * p1.idxB + si;
            const std::size_t colB = 2 * p2.idxB + sj;
            auto cb = bClosed.get(rowB, colB);
            if (!cb)
              continue;
            if (rowB == colB && *cb >= 0)
              continue;
            if (!p1.foundInA || !p2.foundInA)
              return false;
            auto ca = aClosed.get(2 * p1.idxA + si, 2 * p2.idxA + sj);
            if (!ca || *ca > *cb)
              return false;
          }
        }
      }
    }
    for (const auto &kv : b.memory_) {
      auto itA = memory_.find(kv.first);
      const Interval ia = (itA == memory_.end()) ? Interval::top() : itA->second;
      if (!IntervalDomain::intervalLeq(ia, kv.second))
        return false;
    }
    if (!regionMemory_.leq(b.regionMemory_))
      return false;
    for (uint32_t z : b.zeroInitRegions_) {
      if (zeroInitRegions_.count(z) == 0)
        return false;
    }
    return true;
  }

  bool operator==(const OctagonState &o) const {
    const bool b1 = isBottom_ || hasNegativeSelfLoop();
    const bool b2 = o.isBottom_ || o.hasNegativeSelfLoop();
    if (b1 != b2)
      return false;
    if (b1)
      return true;
    return isContainedIn(o) && o.isContainedIn(*this);
  }

  /// Print the state summary to an output stream.
  void print(llvm::raw_ostream &out) const;

  const OctagonMatrix &closedMatrix() const {
    if (isMatrixClosed_) {
      return matrix_;
    }
    if (!closureCache_) {
      closureCache_ = matrix_.strongClosure();
    }
    return *closureCache_;
  }

  /// True if strong closure has a negative self-loop.
  /// The strong closure is computed lazily and cached to avoid O(n³)
  /// recomputation on every isBottom() call in the hot path of the DAG
  /// interpreter.
  bool hasNegativeSelfLoop() const {
    if (matrix_.dim() == 0)
      return false;
    if (isMatrixClosed_)
      return matrix_.hasNegativeSelfLoop();
    if (!closureCache_ && !matrix_.hasAnyNegativeEntry())
      return false;
    return closedMatrix().hasNegativeSelfLoop();
  }

  /// Drop variables that carry no finite off-diagonal constraints (or negative
  /// self-loops) so unconstrained SSA temporaries do not bloat matrix_ dim.
  void compactUnconstrainedVars() {
    if (isBottom_ || (varToIndex_.empty() && regionToIndex_.empty()))
      return;
    const std::size_t totalVars = varToIndex_.size() + regionToIndex_.size();
    std::vector<const llvm::Value *> idxToVar(totalVars, nullptr);
    std::vector<std::optional<RegionKey>> idxToReg(totalVars);
    for (const auto &kv : varToIndex_) {
      if (kv.second < totalVars)
        idxToVar[kv.second] = kv.first;
    }
    for (const auto &kv : regionToIndex_) {
      if (kv.second < totalVars)
        idxToReg[kv.second] = kv.first;
    }
    std::vector<std::size_t> keptOldIndices;
    keptOldIndices.reserve(totalVars);
    for (std::size_t i = 0; i < totalVars; ++i) {
      if ((idxToVar[i] || idxToReg[i].has_value()) &&
          matrix_.hasAnyConstraintOnVar(i))
        keptOldIndices.push_back(i);
    }
    if (keptOldIndices.size() == totalVars) {
      matrix_.shrinkToFit();
      return;
    }
    std::vector<std::size_t> copy(2 * keptOldIndices.size(), matrix_.dim());
    std::unordered_map<const llvm::Value *, std::size_t> nextVarMap;
    std::map<RegionKey, std::size_t> nextRegMap;
    nextVarMap.reserve(keptOldIndices.size());
    for (std::size_t newIdx = 0; newIdx < keptOldIndices.size(); ++newIdx) {
      const std::size_t oldIdx = keptOldIndices[newIdx];
      if (idxToVar[oldIdx])
        nextVarMap[idxToVar[oldIdx]] = newIdx;
      else if (idxToReg[oldIdx].has_value())
        nextRegMap[*idxToReg[oldIdx]] = newIdx;
      copy[2 * newIdx] = 2 * oldIdx;
      copy[2 * newIdx + 1] = 2 * oldIdx + 1;
    }
    matrix_ = matrix_.rearrange(copy);
    varToIndex_ = std::move(nextVarMap);
    regionToIndex_ = std::move(nextRegMap);
    if (closureCache_) {
      closureCache_ = closureCache_->rearrange(copy);
    }
  }

  /// Invalidate the cached strong closure (call after mutating matrix_).
  void invalidateClosureCache() {
    isMatrixClosed_ = false;
    closureCache_ = std::nullopt;
  }

private:
  static OctagonMatrix expandAndRearrange(const OctagonMatrix &m,
                                          const std::vector<std::size_t> &copy,
                                          std::size_t n) {
    OctagonMatrix out(n);
    const std::size_t d = 2 * n;
    for (std::size_t i = 0; i < d; ++i)
      for (std::size_t j = 0; j < d; ++j) {
        std::size_t si = copy[i], sj = copy[j];
        if (si < m.dim() && sj < m.dim()) {
          auto c = m.get(si, sj);
          if (c)
            out.set(i, j, *c);
        }
      }
    return out;
  }

  bool isBottom_ = false;
  bool isMatrixClosed_ = false;
  std::unordered_map<const llvm::Value *, std::size_t> varToIndex_;
  std::map<RegionKey, std::size_t> regionToIndex_;
  OctagonMatrix matrix_;
  std::unordered_map<const llvm::Value *, Interval> memory_;
  RegionMap regionMemory_;
  std::set<uint32_t> zeroInitRegions_;
  /// Lazily computed strong closure cache. Mutable so hasNegativeSelfLoop() is
  /// const.
  mutable std::optional<OctagonMatrix> closureCache_;
};

/// Octagon domain implementing AbstractDomain<Transition, OctagonState>.
/// When BlockTransferPolicy marks a block as block-wise, post(Edge) uses
/// applyBlockWiseHavoc (add all defined values as unconstrained).
class OctagonDomain final : public AbstractDomain<Transition, OctagonState> {
public:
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

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  OctagonState assumeCondition(const OctagonState &in,
                               const llvm::Value *condition,
                               bool truthy = true) const;

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus

