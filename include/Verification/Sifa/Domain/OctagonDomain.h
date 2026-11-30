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
#include "Verification/Sifa/Domain/LinearConstraints.h"
#include "Verification/Sifa/Domain/OctagonMatrix.h"
#include "Verification/Sifa/Domain/PointerAbstractValue.h"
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
        matrix_(std::move(matrix)) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) { isBottom_ = b; }

  const std::unordered_map<const llvm::Value *, std::size_t> &
  varToIndex() const {
    return varToIndex_;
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
  void clearRegionMemory() {
    regionMemory_.clear();
    pointerRegionMemory_.clear();
    zeroInitRegions_.clear();
  }

  OctagonState join(const OctagonState &other) const {
    if (isBottom_ || hasNegativeSelfLoop())
      return other;
    if (other.isBottom_ || other.hasNegativeSelfLoop())
      return *this;

    std::vector<const llvm::Value *> sharedVars;
    std::vector<RegionKey> sharedRegs;
    std::vector<const llvm::Value *> sharedPtrOffs;
    std::vector<const llvm::Value *> sharedAllocSizes;
    std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
    const std::size_t limit =
        std::min(varToIndex_.size(), other.varToIndex_.size()) +
        std::min(regionToIndex_.size(), other.regionToIndex_.size()) +
        std::min(ptrOffsetToIndex_.size(), other.ptrOffsetToIndex_.size()) +
        std::min(allocSizeToIndex_.size(), other.allocSizeToIndex_.size());
    sharedVars.reserve(limit);
    sharedPairs.reserve(limit);
    auto collectSharedValMap = [&](const auto &m1, const auto &m2,
                                   std::vector<const llvm::Value *> &keys) {
      const auto &smaller = (m1.size() <= m2.size()) ? m1 : m2;
      const auto &larger = (m1.size() <= m2.size()) ? m2 : m1;
      const bool thisSmaller = (m1.size() <= m2.size());
      for (const auto &kv : smaller) {
        auto it = larger.find(kv.first);
        if (it == larger.end())
          continue;
        keys.push_back(kv.first);
        sharedPairs.emplace_back(thisSmaller ? kv.second : it->second,
                                 thisSmaller ? it->second : kv.second);
      }
    };
    collectSharedValMap(varToIndex_, other.varToIndex_, sharedVars);
    for (const auto &kv : regionToIndex_) {
      auto it = other.regionToIndex_.find(kv.first);
      if (it == other.regionToIndex_.end())
        continue;
      sharedRegs.push_back(kv.first);
      sharedPairs.emplace_back(kv.second, it->second);
    }
    collectSharedValMap(ptrOffsetToIndex_, other.ptrOffsetToIndex_,
                        sharedPtrOffs);
    collectSharedValMap(allocSizeToIndex_, other.allocSizeToIndex_,
                        sharedAllocSizes);

    const OctagonMatrix &c1 = closedMatrix();
    const OctagonMatrix &c2 = other.closedMatrix();
    std::vector<std::size_t> keptPositions;
    OctagonMatrix joinedMat =
        OctagonMatrix::fusedJoin(c1, c2, sharedPairs, keptPositions);

    OctagonState out;
    out.varToIndex_.reserve(keptPositions.size());
    const std::size_t bReg = sharedVars.size();
    const std::size_t bPtrOff = bReg + sharedRegs.size();
    const std::size_t bAlloc = bPtrOff + sharedPtrOffs.size();
    for (std::size_t a = 0; a < keptPositions.size(); ++a) {
      const std::size_t pos = keptPositions[a];
      if (pos < bReg)
        out.varToIndex_[sharedVars[pos]] = a;
      else if (pos < bPtrOff)
        out.regionToIndex_[sharedRegs[pos - bReg]] = a;
      else if (pos < bAlloc)
        out.ptrOffsetToIndex_[sharedPtrOffs[pos - bPtrOff]] = a;
      else
        out.allocSizeToIndex_[sharedAllocSizes[pos - bAlloc]] = a;
    }
    out.matrix_ = std::move(joinedMat);
    for (const auto &kv : memory_) {
      auto it = other.memory_.find(kv.first);
      if (it == other.memory_.end())
        continue;
      out.setMemory(kv.first, kv.second.join(it->second));
    }
    out.regionMemory_ = regionMemory_;
    out.regionMemory_.joinWith(other.regionMemory_);
    out.pointerRegionMemory_ = pointerRegionMemory_;
    out.pointerRegionMemory_.joinWith(other.pointerRegionMemory_);
    for (const auto &kv : pointers_) {
      auto it = other.pointers_.find(kv.first);
      if (it == other.pointers_.end())
        continue;
      out.setPointer(kv.first, kv.second.join(it->second));
    }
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
    std::vector<const llvm::Value *> sharedPtrOffs;
    std::vector<const llvm::Value *> sharedAllocSizes;
    std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
    sharedVars.reserve(varToIndex_.size());
    sharedPairs.reserve(varToIndex_.size() + regionToIndex_.size() +
                        ptrOffsetToIndex_.size() + allocSizeToIndex_.size());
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
    for (const auto &kv : ptrOffsetToIndex_) {
      auto it = other.ptrOffsetToIndex_.find(kv.first);
      if (it != other.ptrOffsetToIndex_.end()) {
        sharedPtrOffs.push_back(kv.first);
        sharedPairs.emplace_back(kv.second, it->second);
      }
    }
    for (const auto &kv : allocSizeToIndex_) {
      auto it = other.allocSizeToIndex_.find(kv.first);
      if (it != other.allocSizeToIndex_.end()) {
        sharedAllocSizes.push_back(kv.first);
        sharedPairs.emplace_back(kv.second, it->second);
      }
    }

    // Keep LHS unclosed per Miné's octagon widening to ensure termination.
    std::vector<std::size_t> keptPositions;
    OctagonMatrix widenedMat = OctagonMatrix::fusedWiden(
        matrix_, otherClosed, sharedPairs, keptPositions);

    OctagonState out;
    out.varToIndex_.reserve(keptPositions.size());
    const std::size_t bReg = sharedVars.size();
    const std::size_t bPtrOff = bReg + sharedRegs.size();
    const std::size_t bAlloc = bPtrOff + sharedPtrOffs.size();
    for (std::size_t a = 0; a < keptPositions.size(); ++a) {
      const std::size_t pos = keptPositions[a];
      if (pos < bReg)
        out.varToIndex_[sharedVars[pos]] = a;
      else if (pos < bPtrOff)
        out.regionToIndex_[sharedRegs[pos - bReg]] = a;
      else if (pos < bAlloc)
        out.ptrOffsetToIndex_[sharedPtrOffs[pos - bPtrOff]] = a;
      else
        out.allocSizeToIndex_[sharedAllocSizes[pos - bAlloc]] = a;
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
    out.pointerRegionMemory_ = pointerRegionMemory_;
    out.pointerRegionMemory_.widenWith(other.pointerRegionMemory_);
    for (const auto &kv : other.pointers_) {
      auto it = pointers_.find(kv.first);
      if (it == pointers_.end())
        continue;
      out.setPointer(kv.first, it->second.widen(kv.second));
    }
    for (uint32_t z : zeroInitRegions_) {
      if (other.zeroInitRegions_.count(z) != 0)
        out.zeroInitRegions_.insert(z);
    }
    return out;
  }

  OctagonState
  widenWithThresholds(const OctagonState &other,
                      const std::vector<int64_t> &thresholds) const {
    if (thresholds.empty())
      return widen(other);
    if (isBottom_ || hasNegativeSelfLoop())
      return other;
    if (other.isBottom_ || other.hasNegativeSelfLoop())
      return *this;

    const OctagonMatrix &otherClosed = other.closedMatrix();
    std::vector<const llvm::Value *> sharedVars;
    std::vector<RegionKey> sharedRegs;
    std::vector<const llvm::Value *> sharedPtrOffs;
    std::vector<const llvm::Value *> sharedAllocSizes;
    std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
    sharedVars.reserve(varToIndex_.size());
    sharedPairs.reserve(varToIndex_.size() + regionToIndex_.size() +
                        ptrOffsetToIndex_.size() + allocSizeToIndex_.size());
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
    for (const auto &kv : ptrOffsetToIndex_) {
      auto it = other.ptrOffsetToIndex_.find(kv.first);
      if (it != other.ptrOffsetToIndex_.end()) {
        sharedPtrOffs.push_back(kv.first);
        sharedPairs.emplace_back(kv.second, it->second);
      }
    }
    for (const auto &kv : allocSizeToIndex_) {
      auto it = other.allocSizeToIndex_.find(kv.first);
      if (it != other.allocSizeToIndex_.end()) {
        sharedAllocSizes.push_back(kv.first);
        sharedPairs.emplace_back(kv.second, it->second);
      }
    }

    std::vector<std::size_t> keptPositions;
    OctagonMatrix widenedMat = OctagonMatrix::fusedWidenWithThresholds(
        matrix_, otherClosed, sharedPairs, keptPositions, thresholds);

    OctagonState out;
    out.varToIndex_.reserve(keptPositions.size());
    const std::size_t bReg = sharedVars.size();
    const std::size_t bPtrOff = bReg + sharedRegs.size();
    const std::size_t bAlloc = bPtrOff + sharedPtrOffs.size();
    for (std::size_t a = 0; a < keptPositions.size(); ++a) {
      const std::size_t pos = keptPositions[a];
      if (pos < bReg)
        out.varToIndex_[sharedVars[pos]] = a;
      else if (pos < bPtrOff)
        out.regionToIndex_[sharedRegs[pos - bReg]] = a;
      else if (pos < bAlloc)
        out.ptrOffsetToIndex_[sharedPtrOffs[pos - bPtrOff]] = a;
      else
        out.allocSizeToIndex_[sharedAllocSizes[pos - bAlloc]] = a;
    }
    out.matrix_ = std::move(widenedMat);
    for (const auto &kv : memory_) {
      auto it = other.memory_.find(kv.first);
      if (it == other.memory_.end())
        continue;
      out.setMemory(kv.first,
                    kv.second.widenWithThresholds(it->second, thresholds));
    }
    out.regionMemory_ = regionMemory_;
    out.regionMemory_.widenWithFn(other.regionMemory_,
                                  [&](const Interval &a, const Interval &b) {
                                    return a.widenWithThresholds(b, thresholds);
                                  });
    out.pointerRegionMemory_ = pointerRegionMemory_;
    out.pointerRegionMemory().widenWithFn(
        other.pointerRegionMemory_,
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return a.widenWithThresholds(b, thresholds);
        });
    for (const auto &kv : other.pointers_) {
      auto it = pointers_.find(kv.first);
      if (it == pointers_.end())
        continue;
      out.setPointer(kv.first,
                     it->second.widenWithThresholds(kv.second, thresholds));
    }
    for (uint32_t z : zeroInitRegions_) {
      if (other.zeroInitRegions_.count(z) != 0)
        out.zeroInitRegions_.insert(z);
    }
    return out;
  }

  OctagonState narrow(const OctagonState &other) const {
    if (isBottom_ || hasNegativeSelfLoop() || other.isBottom_ ||
        other.hasNegativeSelfLoop())
      return OctagonState(true);

    constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
    std::vector<const llvm::Value *> unionVars;
    std::vector<RegionKey> unionRegs;
    std::vector<const llvm::Value *> unionPtrOffs;
    std::vector<const llvm::Value *> unionAllocSizes;
    std::vector<std::pair<std::size_t, std::size_t>> unionPairs;

    auto collectUnion = [&](const auto &m1, const auto &m2, auto &keys) {
      for (const auto &kv : m1) {
        auto it2 = m2.find(kv.first);
        keys.push_back(kv.first);
        unionPairs.emplace_back(kv.second,
                                (it2 != m2.end()) ? it2->second : kNone);
      }
      for (const auto &kv : m2) {
        if (m1.count(kv.first) == 0) {
          keys.push_back(kv.first);
          unionPairs.emplace_back(kNone, kv.second);
        }
      }
    };
    collectUnion(varToIndex_, other.varToIndex_, unionVars);
    collectUnion(regionToIndex_, other.regionToIndex_, unionRegs);
    collectUnion(ptrOffsetToIndex_, other.ptrOffsetToIndex_, unionPtrOffs);
    collectUnion(allocSizeToIndex_, other.allocSizeToIndex_, unionAllocSizes);

    const OctagonMatrix &c1 = closedMatrix();
    const OctagonMatrix &c2 = other.closedMatrix();
    std::vector<std::size_t> keptPositions;
    OctagonMatrix narrowedMat =
        OctagonMatrix::fusedNarrow(c1, c2, unionPairs, keptPositions);

    OctagonState out;
    out.varToIndex_.reserve(keptPositions.size());
    const std::size_t bReg = unionVars.size();
    const std::size_t bPtrOff = bReg + unionRegs.size();
    const std::size_t bAlloc = bPtrOff + unionPtrOffs.size();
    for (std::size_t a = 0; a < keptPositions.size(); ++a) {
      const std::size_t pos = keptPositions[a];
      if (pos < bReg)
        out.varToIndex_[unionVars[pos]] = a;
      else if (pos < bPtrOff)
        out.regionToIndex_[unionRegs[pos - bReg]] = a;
      else if (pos < bAlloc)
        out.ptrOffsetToIndex_[unionPtrOffs[pos - bPtrOff]] = a;
      else
        out.allocSizeToIndex_[unionAllocSizes[pos - bAlloc]] = a;
    }
    out.matrix_ = std::move(narrowedMat);
    if (out.hasNegativeSelfLoop())
      return OctagonState(true);

    for (const auto &kv : memory_) {
      auto oit = other.memory_.find(kv.first);
      Interval iv = (oit != other.memory_.end()) ? kv.second.narrow(oit->second)
                                                 : kv.second;
      if (iv.isBottom())
        return OctagonState(true);
      out.setMemory(kv.first, iv);
    }
    for (const auto &kv : other.memory_) {
      if (memory_.count(kv.first) == 0)
        out.setMemory(kv.first, kv.second);
    }
    bool hitBottom = false;
    out.regionMemory_ = regionMemory_;
    out.regionMemory_.narrowWithFn(other.regionMemory_,
                                   [&](const Interval &a, const Interval &b) {
                                     Interval n = a.narrow(b);
                                     if (n.isBottom())
                                       hitBottom = true;
                                     return n;
                                   });
    if (hitBottom)
      return OctagonState(true);
    out.pointerRegionMemory_ = pointerRegionMemory_;
    out.pointerRegionMemory_.narrowWithFn(
        other.pointerRegionMemory_,
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          PointerAbstractValue n = a.narrow(b);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return OctagonState(true);
    for (const auto &kv : pointers_) {
      auto oit = other.pointers_.find(kv.first);
      PointerAbstractValue pv = (oit != other.pointers_.end())
                                    ? kv.second.narrow(oit->second)
                                    : kv.second;
      if (pv.isBottom())
        return OctagonState(true);
      out.setPointer(kv.first, pv);
    }
    for (const auto &kv : other.pointers_) {
      if (pointers_.count(kv.first) == 0)
        out.setPointer(kv.first, kv.second);
    }
    out.zeroInitRegions_ = zeroInitRegions_;
    out.zeroInitRegions_.insert(other.zeroInitRegions_.begin(),
                                other.zeroInitRegions_.end());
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
    bVars.reserve(b.varToIndex_.size() + b.regionToIndex_.size() +
                  b.ptrOffsetToIndex_.size() + b.allocSizeToIndex_.size());
    for (const auto &kv : b.varToIndex_) {
      auto itA = varToIndex_.find(kv.first);
      bVars.push_back({itA != varToIndex_.end(),
                       itA != varToIndex_.end() ? itA->second : 0, kv.second});
    }
    for (const auto &kv : b.regionToIndex_) {
      auto itA = regionToIndex_.find(kv.first);
      bVars.push_back({itA != regionToIndex_.end(),
                       itA != regionToIndex_.end() ? itA->second : 0,
                       kv.second});
    }
    for (const auto &kv : b.ptrOffsetToIndex_) {
      auto itA = ptrOffsetToIndex_.find(kv.first);
      bVars.push_back({itA != ptrOffsetToIndex_.end(),
                       itA != ptrOffsetToIndex_.end() ? itA->second : 0,
                       kv.second});
    }
    for (const auto &kv : b.allocSizeToIndex_) {
      auto itA = allocSizeToIndex_.find(kv.first);
      bVars.push_back({itA != allocSizeToIndex_.end(),
                       itA != allocSizeToIndex_.end() ? itA->second : 0,
                       kv.second});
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
      const Interval ia =
          (itA == memory_.end()) ? Interval::top() : itA->second;
      if (!IntervalDomain::intervalLeq(ia, kv.second))
        return false;
    }
    if (!regionMemory_.leq(b.regionMemory_))
      return false;
    if (!pointerRegionMemory_.leq(b.pointerRegionMemory_))
      return false;
    for (const auto &kv : b.pointers_) {
      auto pa = getPointer(kv.first).value_or(PointerAbstractValue::top());
      if (!pa.leq(kv.second))
        return false;
    }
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
    if (isBottom_)
      return;
    // Projection and parallel renaming can leave holes in the index maps.
    const std::size_t totalVars = matrix_.numVars();
    std::vector<const llvm::Value *> idxToVar(totalVars, nullptr);
    std::vector<std::optional<RegionKey>> idxToReg(totalVars);
    std::vector<const llvm::Value *> idxToPtrOff(totalVars, nullptr);
    std::vector<const llvm::Value *> idxToAllocSize(totalVars, nullptr);
    for (const auto &kv : varToIndex_) {
      if (kv.second < totalVars)
        idxToVar[kv.second] = kv.first;
    }
    for (const auto &kv : regionToIndex_) {
      if (kv.second < totalVars)
        idxToReg[kv.second] = kv.first;
    }
    for (const auto &kv : ptrOffsetToIndex_) {
      if (kv.second < totalVars)
        idxToPtrOff[kv.second] = kv.first;
    }
    for (const auto &kv : allocSizeToIndex_) {
      if (kv.second < totalVars)
        idxToAllocSize[kv.second] = kv.first;
    }
    std::vector<std::size_t> keptOldIndices;
    keptOldIndices.reserve(totalVars);
    for (std::size_t i = 0; i < totalVars; ++i) {
      if ((idxToVar[i] || idxToReg[i].has_value() || idxToPtrOff[i] ||
           idxToAllocSize[i]) &&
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
    std::unordered_map<const llvm::Value *, std::size_t> nextPtrOffMap;
    std::unordered_map<const llvm::Value *, std::size_t> nextAllocSizeMap;
    nextVarMap.reserve(keptOldIndices.size());
    for (std::size_t newIdx = 0; newIdx < keptOldIndices.size(); ++newIdx) {
      const std::size_t oldIdx = keptOldIndices[newIdx];
      if (idxToVar[oldIdx])
        nextVarMap[idxToVar[oldIdx]] = newIdx;
      else if (idxToReg[oldIdx].has_value())
        nextRegMap[*idxToReg[oldIdx]] = newIdx;
      else if (idxToPtrOff[oldIdx])
        nextPtrOffMap[idxToPtrOff[oldIdx]] = newIdx;
      else if (idxToAllocSize[oldIdx])
        nextAllocSizeMap[idxToAllocSize[oldIdx]] = newIdx;
      copy[2 * newIdx] = 2 * oldIdx;
      copy[2 * newIdx + 1] = 2 * oldIdx + 1;
    }
    matrix_ = matrix_.rearrange(copy);
    varToIndex_ = std::move(nextVarMap);
    regionToIndex_ = std::move(nextRegMap);
    ptrOffsetToIndex_ = std::move(nextPtrOffMap);
    allocSizeToIndex_ = std::move(nextAllocSizeMap);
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
  std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex_;
  std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex_;
  OctagonMatrix matrix_;
  std::unordered_map<const llvm::Value *, Interval> memory_;
  RegionMap regionMemory_;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers_;
  PointerRegionMap pointerRegionMemory_;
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
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &entry : state.varToIndex())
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
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus
