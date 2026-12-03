//===-- Verification/Plasma/Domain/Numeric/ZoneDomain.cpp -------------------===//
//
// Implementation of ZoneState and ZoneDomain (monolithic Split-DBM Zone).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "Verification/Plasma/Domain/Numeric/ZoneTransfer.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

namespace {

constexpr std::size_t kMaxZoneVars = ZoneDomain::kDefaultMaxRelationalVars;

Interval intervalForZoneMatrixVar(const ZoneMatrix &m, std::size_t idx) {
  const auto lo = m.getLo(idx);
  const auto hi = m.getHi(idx);
  if (lo && hi && *lo > *hi)
    return Interval::bottom();
  return Interval{lo, hi, false};
}

} // namespace

//===----------------------------------------------------------------------===//
// ZoneState Implementation
//===----------------------------------------------------------------------===//

void ZoneState::canonicalizeBottom() { storage_ = sharedBottomStorage(); }

const ZoneMatrix &ZoneState::closedMatrix() const {
  if (storage_->isMatrixClosed)
    return storage_->matrix;
  if (!storage_->closureCache) {
    storage_->closureCache =
        std::make_shared<const ZoneMatrix>(storage_->matrix.strongClosure());
  }
  return *storage_->closureCache;
}

bool ZoneState::isInfeasible() const {
  const int8_t cached =
      storage_->infeasibleCache.load(std::memory_order_relaxed);
  if (cached >= 0)
    return cached != 0;
  bool inf = false;
  if (storage_->isBottom) {
    inf = true;
  } else if (storage_->matrix.numVars() == 0) {
    inf = false;
  } else if (storage_->isMatrixClosed) {
    inf = storage_->matrix.isInfeasible();
  } else if (storage_->matrix.isInfeasible()) {
    inf = true;
  } else {
    inf = closedMatrix().isInfeasible();
  }
  storage_->infeasibleCache.store(inf ? 1 : 0, std::memory_order_relaxed);
  return inf;
}

void ZoneState::compactUnconstrainedVars() {
  if (isBottom() || isInfeasible()) {
    canonicalizeBottom();
    return;
  }
  const std::size_t totalVars = storage_->matrix.numVars();
  if (totalVars == 0)
    return;

  std::vector<const llvm::Value *> idxToVar(totalVars, nullptr);
  std::vector<std::optional<RegionKey>> idxToReg(totalVars);
  std::vector<const llvm::Value *> idxToPtrOff(totalVars, nullptr);
  std::vector<const llvm::Value *> idxToAllocSize(totalVars, nullptr);
  for (const auto &kv : storage_->varToIndex) {
    if (kv.second < totalVars)
      idxToVar[kv.second] = kv.first;
  }
  for (const auto &kv : storage_->regionToIndex) {
    if (kv.second < totalVars)
      idxToReg[kv.second] = kv.first;
  }
  for (const auto &kv : storage_->ptrOffsetToIndex) {
    if (kv.second < totalVars)
      idxToPtrOff[kv.second] = kv.first;
  }
  for (const auto &kv : storage_->allocSizeToIndex) {
    if (kv.second < totalVars)
      idxToAllocSize[kv.second] = kv.first;
  }

  std::vector<std::size_t> keptOldIndices;
  keptOldIndices.reserve(totalVars);
  for (std::size_t i = 0; i < totalVars; ++i) {
    if ((idxToVar[i] || idxToReg[i].has_value() || idxToPtrOff[i] ||
         idxToAllocSize[i]) &&
        storage_->matrix.hasAnyConstraintOnVar(i)) {
      keptOldIndices.push_back(i);
    }
  }
  if (keptOldIndices.size() == totalVars)
    return;

  Storage &s = ensureMutable();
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
  }
  s.matrix = s.matrix.rearrange(keptOldIndices);
  s.varToIndex = std::move(nextVarMap);
  s.regionToIndex = std::move(nextRegMap);
  s.ptrOffsetToIndex = std::move(nextPtrOffMap);
  s.allocSizeToIndex = std::move(nextAllocSizeMap);
  s.closureCache.reset();
  s.infeasibleCache.store(-1, std::memory_order_relaxed);
  if (s.closureCache) {
    s.closureCache = std::make_shared<const ZoneMatrix>(
        s.closureCache->rearrange(keptOldIndices));
  }
}

void ZoneState::forgetScalar(const llvm::Value *v) {
  if (!v || isBottom())
    return;
  if (storage_->overflowIntervals.find(v) == storage_->overflowIntervals.end() &&
      storage_->varToIndex.find(v) == storage_->varToIndex.end())
    return;
  Storage &s = ensureMutable();
  s.overflowIntervals.erase(v);
  auto it = s.varToIndex.find(v);
  if (it != s.varToIndex.end()) {
    if (!s.isMatrixClosed) {
      if (s.closureCache) {
        s.matrix = *s.closureCache;
        s.closureCache.reset();
      } else {
        s.matrix.strongClosureInPlace();
      }
      s.isMatrixClosed = true;
    }
    if (s.matrix.isInfeasible()) {
      canonicalizeBottom();
      return;
    }
    s.matrix.relaxVarInPlace(it->second);
    s.varToIndex.erase(it);
    s.closureCache.reset();
    s.infeasibleCache.store(0, std::memory_order_relaxed);
    compactUnconstrainedVars();
  }
}

void ZoneState::renameScalars(
    const std::map<const llvm::Value *, const llvm::Value *> &renaming) {
  if (renaming.empty() || isBottom() || isInfeasible())
    return;

  struct SavedScalarSrc {
    const llvm::Value *dst = nullptr;
    std::optional<std::size_t> varIdx;
    std::optional<Interval> overflow;
  };
  std::vector<SavedScalarSrc> saved;
  saved.reserve(renaming.size());
  bool touchesMatrix = false;
  bool touchesAny = false;
  {
    const Storage &cur = *storage_;
    for (const auto &entry : renaming) {
      SavedScalarSrc s;
      s.dst = entry.second;
      if (auto it = cur.varToIndex.find(entry.first);
          it != cur.varToIndex.end()) {
        s.varIdx = it->second;
        touchesMatrix = true;
        touchesAny = true;
      } else if (auto oit = cur.overflowIntervals.find(entry.first);
                 oit != cur.overflowIntervals.end()) {
        s.overflow = oit->second;
        touchesAny = true;
      }
      if (!renaming.count(entry.second)) {
        if (cur.varToIndex.count(entry.second) != 0) {
          touchesMatrix = true;
          touchesAny = true;
        } else if (cur.overflowIntervals.count(entry.second) != 0) {
          touchesAny = true;
        }
      }
      if (s.varIdx || s.overflow)
        saved.push_back(std::move(s));
    }
  }
  if (!touchesAny)
    return;

  {
    Storage &s = ensureMutable();
    if (touchesMatrix) {
      if (!s.isMatrixClosed) {
        if (s.closureCache) {
          s.matrix = *s.closureCache;
          s.closureCache.reset();
        } else {
          s.matrix.strongClosureInPlace();
        }
        s.isMatrixClosed = true;
      }
      if (s.matrix.isInfeasible()) {
        canonicalizeBottom();
        return;
      }
      s.closureCache.reset();
      s.infeasibleCache.store(0, std::memory_order_relaxed);
    }
    for (const auto &entry : renaming) {
      if (!renaming.count(entry.second)) {
        if (touchesMatrix) {
          auto target = s.varToIndex.find(entry.second);
          if (target != s.varToIndex.end()) {
            s.matrix.relaxVarInPlace(target->second);
            s.varToIndex.erase(target);
          }
        }
        s.overflowIntervals.erase(entry.second);
      }
      if (touchesMatrix)
        s.varToIndex.erase(entry.first);
      s.overflowIntervals.erase(entry.first);
    }
    for (const auto &item : saved) {
      if (item.varIdx) {
        s.varToIndex[item.dst] = *item.varIdx;
        s.overflowIntervals.erase(item.dst);
      } else if (item.overflow) {
        s.overflowIntervals[item.dst] = *item.overflow;
      }
    }
  }
  if (touchesMatrix)
    compactUnconstrainedVars();
}

void ZoneState::clearAllMemory() {
  if (isBottom())
    return;
  if (storage_->regionToIndex.empty() && storage_->memory.empty() &&
      storage_->regionMemory.empty() &&
      storage_->pointerRegionMemory.empty() &&
      storage_->zeroInitRegions.empty())
    return;
  Storage &s = ensureMutable();
  if (!s.regionToIndex.empty()) {
    if (!s.isMatrixClosed) {
      if (s.closureCache) {
        s.matrix = *s.closureCache;
        s.closureCache.reset();
      } else {
        s.matrix.strongClosureInPlace();
      }
      s.isMatrixClosed = true;
    }
    if (s.matrix.isInfeasible()) {
      canonicalizeBottom();
      return;
    }
    for (const auto &entry : s.regionToIndex)
      s.matrix.relaxVarInPlace(entry.second);
    s.regionToIndex.clear();
    s.closureCache.reset();
    s.infeasibleCache.store(0, std::memory_order_relaxed);
  }
  s.memory.clear();
  s.regionMemory.clear();
  s.pointerRegionMemory.clear();
  s.zeroInitRegions.clear();
  compactUnconstrainedVars();
}

bool ZoneState::tightenDiffEdge(std::size_t fromIdx, std::size_t toIdx,
                                int64_t bound) {
  if (isBottom() || isInfeasible())
    return false;
  if (fromIdx == toIdx) {
    if (bound < 0) {
      canonicalizeBottom();
      return true;
    }
    return false;
  }
  Storage &s = ensureMutable();
  if (!s.isMatrixClosed) {
    if (s.closureCache) {
      s.matrix = *s.closureCache;
      s.closureCache.reset();
    } else {
      s.matrix.strongClosureInPlace();
    }
    s.isMatrixClosed = true;
  }
  if (s.matrix.isInfeasible()) {
    canonicalizeBottom();
    return true;
  }
  const auto update = s.matrix.tightenDiffAndClose(fromIdx, toIdx, bound);
  s.closureCache.reset();
  if (s.matrix.isInfeasible()) {
    canonicalizeBottom();
    return true;
  }
  s.infeasibleCache.store(0, std::memory_order_relaxed);
  return update != ZoneMatrix::ClosureUpdate::Unchanged;
}

std::vector<std::vector<const llvm::Value *>>
ZoneState::connectedVariablePacks() const {
  std::vector<std::vector<const llvm::Value *>> packs;
  if (isBottom() || isInfeasible())
    return packs;
  const std::size_t totalVars = storage_->matrix.numVars();
  std::vector<const llvm::Value *> idxToVar(totalVars, nullptr);
  for (const auto &kv : storage_->varToIndex) {
    if (kv.second < totalVars)
      idxToVar[kv.second] = kv.first;
  }
  for (const auto &comp : storage_->matrix.connectedComponents()) {
    std::vector<const llvm::Value *> pack;
    for (std::size_t idx : comp) {
      if (idx < totalVars && idxToVar[idx])
        pack.push_back(idxToVar[idx]);
    }
    if (!pack.empty())
      packs.push_back(std::move(pack));
  }
  return packs;
}

ZoneState ZoneState::join(const ZoneState &other) const {
  const bool b1 = isBottom() || isInfeasible();
  const bool b2 = other.isBottom() || other.isInfeasible();
  if (b1 && b2)
    return ZoneState(true);
  if (b1)
    return other;
  if (b2)
    return *this;
  if (storage_.get() == other.storage_.get())
    return *this;

  const Storage &s1 = *storage_;
  const Storage &s2 = *other.storage_;
  std::vector<const llvm::Value *> sharedVars;
  std::vector<RegionKey> sharedRegs;
  std::vector<const llvm::Value *> sharedPtrOffs;
  std::vector<const llvm::Value *> sharedAllocSizes;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  const std::size_t limit =
      std::min(s1.varToIndex.size(), s2.varToIndex.size()) +
      std::min(s1.regionToIndex.size(), s2.regionToIndex.size()) +
      std::min(s1.ptrOffsetToIndex.size(), s2.ptrOffsetToIndex.size()) +
      std::min(s1.allocSizeToIndex.size(), s2.allocSizeToIndex.size());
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
  collectSharedValMap(s1.varToIndex, s2.varToIndex, sharedVars);
  for (const auto &kv : s1.regionToIndex) {
    auto it = s2.regionToIndex.find(kv.first);
    if (it == s2.regionToIndex.end())
      continue;
    sharedRegs.push_back(kv.first);
    sharedPairs.emplace_back(kv.second, it->second);
  }
  collectSharedValMap(s1.ptrOffsetToIndex, s2.ptrOffsetToIndex,
                      sharedPtrOffs);
  collectSharedValMap(s1.allocSizeToIndex, s2.allocSizeToIndex,
                      sharedAllocSizes);

  const ZoneMatrix &c1 = closedMatrix();
  const ZoneMatrix &c2 = other.closedMatrix();
  std::vector<std::size_t> keptPositions;
  ZoneMatrix joinedMat =
      ZoneMatrix::fusedJoin(c1, c2, sharedPairs, keptPositions);

  auto out = std::make_shared<Storage>(false, joinedMat.isSparseClosed());
  if (joinedMat.isSparseClosed() && !joinedMat.isInfeasible())
    out->infeasibleCache.store(0, std::memory_order_relaxed);
  out->varToIndex.reserve(keptPositions.size());
  const std::size_t bReg = sharedVars.size();
  const std::size_t bPtrOff = bReg + sharedRegs.size();
  const std::size_t bAlloc = bPtrOff + sharedPtrOffs.size();
  for (std::size_t a = 0; a < keptPositions.size(); ++a) {
    const std::size_t pos = keptPositions[a];
    if (pos < bReg)
      out->varToIndex[sharedVars[pos]] = a;
    else if (pos < bPtrOff)
      out->regionToIndex[sharedRegs[pos - bReg]] = a;
    else if (pos < bAlloc)
      out->ptrOffsetToIndex[sharedPtrOffs[pos - bPtrOff]] = a;
    else
      out->allocSizeToIndex[sharedAllocSizes[pos - bAlloc]] = a;
  }
  out->matrix = std::move(joinedMat);

  auto setOv = [&](const llvm::Value *v, const Interval &iv) {
    if (!iv.isTop())
      out->overflowIntervals[v] = iv;
  };
  for (const auto &kv : s1.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0)
      continue;
    auto oit = s2.overflowIntervals.find(kv.first);
    if (oit != s2.overflowIntervals.end()) {
      setOv(kv.first, kv.second.join(oit->second));
    } else {
      auto vit = s2.varToIndex.find(kv.first);
      if (vit != s2.varToIndex.end())
        setOv(kv.first,
              kv.second.join(intervalForZoneMatrixVar(c2, vit->second)));
    }
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0 ||
        s1.overflowIntervals.count(kv.first) != 0)
      continue;
    auto vit = s1.varToIndex.find(kv.first);
    if (vit != s1.varToIndex.end())
      setOv(kv.first,
            intervalForZoneMatrixVar(c1, vit->second).join(kv.second));
  }

  for (const auto &kv : s1.memory) {
    auto it = s2.memory.find(kv.first);
    if (it == s2.memory.end())
      continue;
    Interval joined = kv.second.join(it->second);
    if (!joined.isTop())
      out->memory[kv.first] = std::move(joined);
  }
  out->regionMemory = s1.regionMemory;
  out->regionMemory.joinWith(s2.regionMemory);
  out->pointerRegionMemory = s1.pointerRegionMemory;
  out->pointerRegionMemory.joinWith(s2.pointerRegionMemory);
  for (const auto &kv : s1.pointers) {
    auto it = s2.pointers.find(kv.first);
    if (it == s2.pointers.end())
      continue;
    PointerAbstractValue joined = kv.second.join(it->second);
    if (!joined.isTop())
      out->pointers[kv.first] = std::move(joined);
  }
  for (uint32_t z : s1.zeroInitRegions) {
    if (s2.zeroInitRegions.count(z) != 0)
      out->zeroInitRegions.insert(z);
  }
  out->foldedRecentRegions = s1.foldedRecentRegions;
  out->foldedRecentRegions.insert(s2.foldedRecentRegions.begin(),
                                  s2.foldedRecentRegions.end());
  return fromStorage(std::move(out));
}

ZoneState ZoneState::widenWithThresholds(
    const ZoneState &other, const std::vector<int64_t> &thresholds) const {
  const bool b1 = isBottom() || isInfeasible();
  const bool b2 = other.isBottom() || other.isInfeasible();
  if (b1 && b2)
    return ZoneState(true);
  if (b1)
    return other;
  if (b2)
    return *this;
  if (storage_.get() == other.storage_.get())
    return *this;

  const Storage &s1 = *storage_;
  const Storage &s2 = *other.storage_;
  const ZoneMatrix &otherClosed = other.closedMatrix();
  std::vector<const llvm::Value *> sharedVars;
  std::vector<RegionKey> sharedRegs;
  std::vector<const llvm::Value *> sharedPtrOffs;
  std::vector<const llvm::Value *> sharedAllocSizes;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  sharedVars.reserve(s1.varToIndex.size());
  sharedPairs.reserve(s1.varToIndex.size() + s1.regionToIndex.size() +
                      s1.ptrOffsetToIndex.size() + s1.allocSizeToIndex.size());
  for (const auto &kv : s1.varToIndex) {
    auto it = s2.varToIndex.find(kv.first);
    if (it != s2.varToIndex.end()) {
      sharedVars.push_back(kv.first);
      sharedPairs.emplace_back(kv.second, it->second);
    }
  }
  for (const auto &kv : s1.regionToIndex) {
    auto it = s2.regionToIndex.find(kv.first);
    if (it != s2.regionToIndex.end()) {
      sharedRegs.push_back(kv.first);
      sharedPairs.emplace_back(kv.second, it->second);
    }
  }
  for (const auto &kv : s1.ptrOffsetToIndex) {
    auto it = s2.ptrOffsetToIndex.find(kv.first);
    if (it != s2.ptrOffsetToIndex.end()) {
      sharedPtrOffs.push_back(kv.first);
      sharedPairs.emplace_back(kv.second, it->second);
    }
  }
  for (const auto &kv : s1.allocSizeToIndex) {
    auto it = s2.allocSizeToIndex.find(kv.first);
    if (it != s2.allocSizeToIndex.end()) {
      sharedAllocSizes.push_back(kv.first);
      sharedPairs.emplace_back(kv.second, it->second);
    }
  }

  std::vector<std::size_t> keptPositions;
  ZoneMatrix widenedMat =
      thresholds.empty()
          ? ZoneMatrix::fusedWiden(s1.matrix, otherClosed, sharedPairs,
                                   keptPositions)
          : ZoneMatrix::fusedWidenWithThresholds(
                s1.matrix, otherClosed, sharedPairs, keptPositions, thresholds);

  auto out = std::make_shared<Storage>();
  out->varToIndex.reserve(keptPositions.size());
  const std::size_t bReg = sharedVars.size();
  const std::size_t bPtrOff = bReg + sharedRegs.size();
  const std::size_t bAlloc = bPtrOff + sharedPtrOffs.size();
  for (std::size_t a = 0; a < keptPositions.size(); ++a) {
    const std::size_t pos = keptPositions[a];
    if (pos < bReg)
      out->varToIndex[sharedVars[pos]] = a;
    else if (pos < bPtrOff)
      out->regionToIndex[sharedRegs[pos - bReg]] = a;
    else if (pos < bAlloc)
      out->ptrOffsetToIndex[sharedPtrOffs[pos - bPtrOff]] = a;
    else
      out->allocSizeToIndex[sharedAllocSizes[pos - bAlloc]] = a;
  }
  out->matrix = std::move(widenedMat);

  auto widenIv = [&](const Interval &x, const Interval &y) -> Interval {
    return thresholds.empty() ? x.widen(y) : x.widenWithThresholds(y, thresholds);
  };
  auto setOv = [&](const llvm::Value *v, const Interval &iv) {
    if (!iv.isTop())
      out->overflowIntervals[v] = iv;
  };
  for (const auto &kv : s1.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0)
      continue;
    auto oit = s2.overflowIntervals.find(kv.first);
    if (oit != s2.overflowIntervals.end()) {
      setOv(kv.first, widenIv(kv.second, oit->second));
    } else {
      auto vit = s2.varToIndex.find(kv.first);
      if (vit != s2.varToIndex.end())
        setOv(kv.first,
              widenIv(kv.second,
                      intervalForZoneMatrixVar(otherClosed, vit->second)));
    }
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0 ||
        s1.overflowIntervals.count(kv.first) != 0)
      continue;
    auto vit = s1.varToIndex.find(kv.first);
    if (vit != s1.varToIndex.end())
      setOv(kv.first,
            widenIv(intervalForZoneMatrixVar(s1.matrix, vit->second),
                    kv.second));
  }

  for (const auto &kv : s1.memory) {
    auto it = s2.memory.find(kv.first);
    if (it == s2.memory.end())
      continue;
    Interval w = widenIv(kv.second, it->second);
    if (!w.isTop())
      out->memory[kv.first] = std::move(w);
  }
  out->regionMemory = s1.regionMemory;
  out->pointerRegionMemory = s1.pointerRegionMemory;
  if (thresholds.empty()) {
    out->regionMemory.widenWith(s2.regionMemory);
    out->pointerRegionMemory.widenWith(s2.pointerRegionMemory);
  } else {
    out->regionMemory.widenWithFn(
        s2.regionMemory, [&](const Interval &a, const Interval &b) {
          return a.widenWithThresholds(b, thresholds);
        });
    out->pointerRegionMemory.widenWithFn(
        s2.pointerRegionMemory,
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return a.widenWithThresholds(b, thresholds);
        });
  }
  for (const auto &kv : s2.pointers) {
    auto it = s1.pointers.find(kv.first);
    if (it == s1.pointers.end())
      continue;
    PointerAbstractValue w =
        thresholds.empty()
            ? it->second.widen(kv.second)
            : it->second.widenWithThresholds(kv.second, thresholds);
    if (!w.isTop())
      out->pointers[kv.first] = std::move(w);
  }
  for (uint32_t z : s1.zeroInitRegions) {
    if (s2.zeroInitRegions.count(z) != 0)
      out->zeroInitRegions.insert(z);
  }
  out->foldedRecentRegions = s1.foldedRecentRegions;
  out->foldedRecentRegions.insert(s2.foldedRecentRegions.begin(),
                                  s2.foldedRecentRegions.end());
  return fromStorage(std::move(out));
}

ZoneState ZoneState::widen(const ZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return widenWithThresholds(other, kEmpty);
}

namespace {

enum class ZoneMeetKind { Narrow, NarrowThresholds, NarrowDescending };

ZoneState zoneMeetImpl(const ZoneState &lhs, const ZoneState &rhs,
                       ZoneMeetKind kind,
                       const std::vector<int64_t> &thresholds) {
  if (lhs.isBottom() || lhs.isInfeasible() || rhs.isBottom() ||
      rhs.isInfeasible())
    return ZoneState(true);
  if (lhs.storageId() == rhs.storageId())
    return lhs;

  const auto &v1 = lhs.varToIndex();
  const auto &v2 = rhs.varToIndex();
  const auto &r1 = lhs.regionToIndex();
  const auto &r2 = rhs.regionToIndex();
  const auto &p1 = lhs.ptrOffsetToIndex();
  const auto &p2 = rhs.ptrOffsetToIndex();
  const auto &a1 = lhs.allocSizeToIndex();
  const auto &a2 = rhs.allocSizeToIndex();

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
  collectUnion(v1, v2, unionVars);
  collectUnion(r1, r2, unionRegs);
  collectUnion(p1, p2, unionPtrOffs);
  collectUnion(a1, a2, unionAllocSizes);

  const ZoneMatrix &c1 = lhs.closedMatrix();
  const ZoneMatrix &c2 = rhs.closedMatrix();
  std::vector<std::size_t> keptPositions;
  ZoneMatrix narrowedMat =
      (kind == ZoneMeetKind::Narrow)
          ? ZoneMatrix::fusedNarrow(c1, c2, unionPairs, keptPositions)
          : (kind == ZoneMeetKind::NarrowThresholds
                 ? ZoneMatrix::fusedNarrowWithThresholds(
                       c1, c2, unionPairs, keptPositions, thresholds)
                 : ZoneMatrix::fusedNarrowDescending(c1, c2, unionPairs,
                                                     keptPositions));

  auto out = std::make_shared<ZoneState::Storage>();
  out->varToIndex.reserve(keptPositions.size());
  const std::size_t bReg = unionVars.size();
  const std::size_t bPtrOff = bReg + unionRegs.size();
  const std::size_t bAlloc = bPtrOff + unionPtrOffs.size();
  for (std::size_t a = 0; a < keptPositions.size(); ++a) {
    const std::size_t pos = keptPositions[a];
    if (pos < bReg)
      out->varToIndex[unionVars[pos]] = a;
    else if (pos < bPtrOff)
      out->regionToIndex[unionRegs[pos - bReg]] = a;
    else if (pos < bAlloc)
      out->ptrOffsetToIndex[unionPtrOffs[pos - bPtrOff]] = a;
    else
      out->allocSizeToIndex[unionAllocSizes[pos - bAlloc]] = a;
  }
  out->matrix = std::move(narrowedMat);

  auto combineIv = [&](const Interval &x, const Interval &y) -> Interval {
    if (kind == ZoneMeetKind::Narrow)
      return x.narrow(y);
    if (kind == ZoneMeetKind::NarrowThresholds)
      return x.narrowWithThresholds(y, thresholds);
    return x.narrowDescending(y);
  };
  auto combinePtr = [&](const PointerAbstractValue &x,
                        const PointerAbstractValue &y) -> PointerAbstractValue {
    if (kind == ZoneMeetKind::Narrow)
      return x.narrow(y);
    if (kind == ZoneMeetKind::NarrowThresholds)
      return zone_detail::narrowPointerWithThresholds(x, y, thresholds);
    return zone_detail::narrowDescendingPointer(x, y);
  };

  auto mergeOverflowVar = [&](const llvm::Value *v) -> bool {
    auto ov1 = lhs.getOverflowInterval(v);
    Interval ivA = ov1.value_or(Interval::top());
    if (!ov1) {
      auto vit = v1.find(v);
      if (vit != v1.end())
        ivA = intervalForZoneMatrixVar(c1, vit->second);
    }
    auto ov2 = rhs.getOverflowInterval(v);
    Interval ivB = ov2.value_or(Interval::top());
    if (!ov2) {
      auto vit = v2.find(v);
      if (vit != v2.end())
        ivB = intervalForZoneMatrixVar(c2, vit->second);
    }
    const Interval n = combineIv(ivA, ivB);
    if (n.isBottom())
      return false;
    auto outIt = out->varToIndex.find(v);
    if (outIt != out->varToIndex.end()) {
      const std::size_t r = outIt->second;
      if (kind == ZoneMeetKind::NarrowDescending) {
        std::optional<int64_t> addLo, addHi;
        if (n.lo && !out->matrix.getLo(r))
          addLo = n.lo;
        if (n.hi && !out->matrix.getHi(r))
          addHi = n.hi;
        if (addLo || addHi)
          out->matrix.tightenUnaryRaw(r, addLo, addHi);
      } else {
        out->matrix.tightenUnaryRaw(r, n.lo, n.hi);
      }
      out->isMatrixClosed = false;
      out->closureCache.reset();
      out->infeasibleCache.store(-1, std::memory_order_relaxed);
    } else if (!n.isTop()) {
      out->overflowIntervals[v] = n;
    }
    return true;
  };
  for (const auto &kv : lhs.overflowIntervals()) {
    if (!mergeOverflowVar(kv.first))
      return ZoneState(true);
  }
  for (const auto &kv : rhs.overflowIntervals()) {
    if (lhs.overflowIntervals().count(kv.first) == 0) {
      if (!mergeOverflowVar(kv.first))
        return ZoneState(true);
    }
  }

  for (const auto &kv : lhs.memory()) {
    auto oit = rhs.memory().find(kv.first);
    const Interval iv =
        (oit != rhs.memory().end()) ? combineIv(kv.second, oit->second)
                                    : kv.second;
    if (iv.isBottom())
      return ZoneState(true);
    if (!iv.isTop())
      out->memory[kv.first] = iv;
  }
  for (const auto &kv : rhs.memory()) {
    if (lhs.memory().count(kv.first) == 0 && !kv.second.isTop())
      out->memory[kv.first] = kv.second;
  }
  bool hitBottom = false;
  out->regionMemory = lhs.regionMemory();
  out->regionMemory.narrowWithFn(
      rhs.regionMemory(), [&](const Interval &a, const Interval &b) {
        Interval n = combineIv(a, b);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return ZoneState(true);

  out->pointerRegionMemory = lhs.pointerRegionMemory();
  out->pointerRegionMemory.narrowWithFn(
      rhs.pointerRegionMemory(),
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        PointerAbstractValue n = combinePtr(a, b);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return ZoneState(true);

  for (const auto &kv : lhs.pointers()) {
    auto oit = rhs.pointers().find(kv.first);
    const PointerAbstractValue pv =
        (oit != rhs.pointers().end()) ? combinePtr(kv.second, oit->second)
                                      : kv.second;
    if (pv.isBottom())
      return ZoneState(true);
    if (!pv.isTop())
      out->pointers[kv.first] = pv;
  }
  for (const auto &kv : rhs.pointers()) {
    if (lhs.pointers().count(kv.first) == 0 && !kv.second.isTop())
      out->pointers[kv.first] = kv.second;
  }
  out->zeroInitRegions = lhs.zeroInitRegions();
  out->zeroInitRegions.insert(rhs.zeroInitRegions().begin(),
                              rhs.zeroInitRegions().end());
  out->foldedRecentRegions = lhs.foldedRecentRegions();
  out->foldedRecentRegions.insert(rhs.foldedRecentRegions().begin(),
                                  rhs.foldedRecentRegions().end());

  ZoneState res = ZoneState::fromStorage(std::move(out));
  if (res.isInfeasible())
    return ZoneState(true);
  return res;
}

} // namespace

ZoneState ZoneState::narrow(const ZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return zoneMeetImpl(*this, other, ZoneMeetKind::Narrow, kEmpty);
}

ZoneState ZoneState::narrowWithThresholds(
    const ZoneState &other, const std::vector<int64_t> &thresholds) const {
  return zoneMeetImpl(*this, other, ZoneMeetKind::NarrowThresholds, thresholds);
}

ZoneState ZoneState::narrowDescending(const ZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return zoneMeetImpl(*this, other, ZoneMeetKind::NarrowDescending, kEmpty);
}

bool ZoneState::isContainedIn(const ZoneState &b) const {
  if (isBottom() || isInfeasible())
    return true;
  if (b.isBottom() || b.isInfeasible())
    return false;
  if (storage_.get() == b.storage_.get())
    return true;

  const Storage &s1 = *storage_;
  const Storage &s2 = *b.storage_;
  const ZoneMatrix &aClosed = closedMatrix();
  const ZoneMatrix &bClosed = b.closedMatrix();

  const std::size_t bNumVars = bClosed.numVars();
  std::vector<std::uint8_t> bPresent(bNumVars, 0);
  std::vector<std::optional<std::size_t>> bIdxToA(bNumVars, std::nullopt);
  std::vector<const llvm::Value *> bVarForIdx(bNumVars, nullptr);
  auto mapTable = [&](const auto &mapB, const auto &mapA) {
    for (const auto &kv : mapB) {
      if (kv.second >= bNumVars)
        continue;
      bPresent[kv.second] = 1;
      auto itA = mapA.find(kv.first);
      if (itA != mapA.end())
        bIdxToA[kv.second] = itA->second;
    }
  };
  mapTable(s2.varToIndex, s1.varToIndex);
  for (const auto &kv : s2.varToIndex) {
    if (kv.second < bNumVars)
      bVarForIdx[kv.second] = kv.first;
  }
  mapTable(s2.regionToIndex, s1.regionToIndex);
  mapTable(s2.ptrOffsetToIndex, s1.ptrOffsetToIndex);
  mapTable(s2.allocSizeToIndex, s1.allocSizeToIndex);

  auto aIntervalForBVar = [&](std::size_t bVar) -> Interval {
    if (bIdxToA[bVar])
      return intervalForZoneMatrixVar(aClosed, *bIdxToA[bVar]);
    if (bVarForIdx[bVar] != nullptr) {
      auto it = s1.overflowIntervals.find(bVarForIdx[bVar]);
      if (it != s1.overflowIntervals.end())
        return it->second;
    }
    return Interval::top();
  };

  // 1) Unary bounds on `b`.
  for (std::size_t v = 0; v < bNumVars; ++v) {
    if (!bPresent[v])
      continue;
    const Interval bIv = intervalForZoneMatrixVar(bClosed, v);
    if (bIv.isTop())
      continue;
    if (!IntervalDomain::intervalLeq(aIntervalForBVar(v), bIv))
      return false;
  }

  // 2) Binary difference constraints on `b`: v_col - v_row <= cb.
  const bool edgesContained = bClosed.forEachExplicitEdgeWhile(
      [&](std::size_t rowB, std::size_t colB, int64_t cb) {
        if (!bPresent[rowB] || !bPresent[colB])
          return true;
        if (bIdxToA[rowB] && bIdxToA[colB]) {
          auto da = aClosed.getDiff(*bIdxToA[rowB], *bIdxToA[colB]);
          return da && *da <= cb;
        }
        if (rowB != colB) {
          const Interval ivFrom = aIntervalForBVar(rowB);
          const Interval ivTo = aIntervalForBVar(colB);
          if (ivTo.hi && ivFrom.lo) {
            const __int128 d = static_cast<__int128>(*ivTo.hi) - *ivFrom.lo;
            return d <= static_cast<__int128>(cb);
          }
        }
        return false;
      });
  if (!edgesContained)
    return false;

  for (const auto &kv : s2.overflowIntervals) {
    Interval ia = Interval::top();
    auto oit = s1.overflowIntervals.find(kv.first);
    if (oit != s1.overflowIntervals.end()) {
      ia = oit->second;
    } else {
      auto vit = s1.varToIndex.find(kv.first);
      if (vit != s1.varToIndex.end())
        ia = intervalForZoneMatrixVar(aClosed, vit->second);
    }
    if (!IntervalDomain::intervalLeq(ia, kv.second))
      return false;
  }
  for (const auto &kv : s2.memory) {
    auto itA = s1.memory.find(kv.first);
    const Interval ia =
        (itA == s1.memory.end()) ? Interval::top() : itA->second;
    if (!IntervalDomain::intervalLeq(ia, kv.second))
      return false;
  }
  if (!s1.regionMemory.leq(s2.regionMemory))
    return false;
  if (!s1.pointerRegionMemory.leq(s2.pointerRegionMemory))
    return false;
  for (const auto &kv : s2.pointers) {
    auto pa = getPointer(kv.first).value_or(PointerAbstractValue::top());
    if (!pa.leq(kv.second))
      return false;
  }
  for (uint32_t z : s2.zeroInitRegions) {
    if (s1.zeroInitRegions.count(z) == 0)
      return false;
  }
  for (uint32_t f : s1.foldedRecentRegions) {
    if (s2.foldedRecentRegions.count(f) == 0)
      return false;
  }
  return true;
}

bool ZoneState::operator==(const ZoneState &o) const {
  if (storage_.get() == o.storage_.get())
    return true;
  const bool b1 = isBottom() || isInfeasible();
  const bool b2 = o.isBottom() || o.isInfeasible();
  if (b1 != b2)
    return false;
  if (b1)
    return true;
  return isContainedIn(o) && o.isContainedIn(*this);
}

void ZoneState::print(llvm::raw_ostream &out) const {
  if (isBottom() || isInfeasible()) {
    out << "  (bottom)\n";
    return;
  }
  const Storage &s = *storage_;
  out << "  variables: " << s.varToIndex.size();
  if (!s.overflowIntervals.empty())
    out << ", overflow intervals: " << s.overflowIntervals.size();
  if (!s.regionToIndex.empty())
    out << ", promoted regions: " << s.regionToIndex.size();
  if (!s.pointers.empty() || !s.ptrOffsetToIndex.empty())
    out << ", pointers: "
        << std::max(s.pointers.size(), s.ptrOffsetToIndex.size());
  const std::size_t regCount =
      s.memory.size() + s.regionMemory.size() + s.pointerRegionMemory.size();
  if (regCount > 0)
    out << ", memory regions: " << regCount;
  out << "\n";
}

//===----------------------------------------------------------------------===//
// WorkingZone (Monolithic Split-DBM Transfer Engine)
//===----------------------------------------------------------------------===//

namespace {

struct WorkingZone final : public zone_detail::ZoneTransferEnv {
  bool isClosed = false;
  std::size_t maxRelationalVars = kMaxZoneVars;
  std::unordered_map<const llvm::Value *, std::size_t> varToIndex;
  std::map<RegionKey, std::size_t> regionToIndex;
  std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex;
  std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex;
  ZoneMatrix matrix;
  std::unordered_map<const llvm::Value *, Interval> overflowIntervals;
  std::unordered_map<const llvm::Value *, Interval> memory;
  ZoneState::RegionMap regionMemory;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers;
  ZoneState::PointerRegionMap pointerRegionMemory;
  std::set<uint32_t> zeroInitRegions;
  std::set<uint32_t> foldedRecentRegions;
  llvm::SmallVector<const llvm::Value *, 4> opaqueKeys;

  explicit WorkingZone(const ZoneState &s,
                       std::size_t maxVars = kMaxZoneVars)
      : maxRelationalVars(maxVars) {
    isBottom = s.isBottom() || s.isInfeasible();
    isClosed = !isBottom;
    if (!isBottom) {
      varToIndex = s.varToIndex();
      regionToIndex = s.regionToIndex();
      ptrOffsetToIndex = s.ptrOffsetToIndex();
      allocSizeToIndex = s.allocSizeToIndex();
      matrix = s.closedMatrix();
      overflowIntervals = s.overflowIntervals();
      memory = s.memory();
      regionMemory = s.regionMemory();
      pointers = s.pointers();
      pointerRegionMemory = s.pointerRegionMemory();
      zeroInitRegions = s.zeroInitRegions();
      foldedRecentRegions = s.foldedRecentRegions();
    }
  }

  bool isOpaqueKey(const llvm::Value *v) const {
    return std::find(opaqueKeys.begin(), opaqueKeys.end(), v) !=
           opaqueKeys.end();
  }
  bool isNonTrackableConstant(const llvm::Value *v) const {
    return !v || (!isOpaqueKey(v) && llvm::isa<llvm::Constant>(v));
  }

  void ensureClosed() {
    if (isBottom || isClosed)
      return;
    if (matrix.numVars() == 0) {
      isClosed = true;
      return;
    }
    matrix.strongClosureInPlace();
    isClosed = true;
    if (matrix.isInfeasible())
      isBottom = true;
  }

  void ensureClosedForVar(const llvm::Value *) override { ensureClosed(); }

  void tightenMatrixIndexInterval(std::size_t r, const Interval &interval) {
    if (interval.isBottom()) {
      isBottom = true;
      return;
    }
    if (interval.isTop() || isBottom)
      return;
    if (isClosed && matrix.isSparseClosed() &&
        !matrix.hasBinaryConstraintOnVar(r)) {
      std::optional<int64_t> mergedLo = interval.lo;
      if (auto curLo = matrix.getLo(r);
          curLo && (!mergedLo || *curLo > *mergedLo))
        mergedLo = curLo;
      std::optional<int64_t> mergedHi = interval.hi;
      if (auto curHi = matrix.getHi(r);
          curHi && (!mergedHi || *curHi < *mergedHi))
        mergedHi = curHi;
      if (!matrix.setIsolatedUnaryClosed(r, mergedLo, mergedHi))
        isBottom = true;
      return;
    }
    if (isClosed) {
      if (matrix.tightenUnaryAndClose(r, interval.lo, interval.hi) ==
              ZoneMatrix::ClosureUpdate::Bottom ||
          matrix.isInfeasible())
        isBottom = true;
    } else {
      matrix.tightenUnaryRaw(r, interval.lo, interval.hi);
      if (matrix.isInfeasible())
        isBottom = true;
    }
  }

  void relaxVarEnsuringClosure(std::size_t idx) {
    if (isBottom || !matrix.hasAnyConstraintOnVar(idx))
      return;
    if (!isClosed) {
      ensureClosed();
      if (isBottom)
        return;
    }
    matrix.relaxVarInPlace(idx);
  }

  void setIndexConstant(std::size_t r, int64_t c) {
    if (isBottom)
      return;
    relaxVarEnsuringClosure(r);
    if (isBottom)
      return;
    if (isClosed && matrix.isSparseClosed()) {
      if (!matrix.setIsolatedUnaryClosed(r, c, c))
        isBottom = true;
      return;
    }
    matrix.tightenUnaryRaw(r, c, c);
  }

  void setIndexInterval(std::size_t r, const Interval &interval) {
    if (isBottom)
      return;
    if (interval.isBottom()) {
      isBottom = true;
      return;
    }
    if (interval.isPoint() && interval.lo) {
      setIndexConstant(r, *interval.lo);
      return;
    }
    relaxVarEnsuringClosure(r);
    if (isBottom || interval.isTop())
      return;
    if (isClosed && matrix.isSparseClosed()) {
      if (!matrix.setIsolatedUnaryClosed(r, interval.lo, interval.hi))
        isBottom = true;
      return;
    }
    matrix.tightenUnaryRaw(r, interval.lo, interval.hi);
  }

  std::optional<std::size_t> getVarIndex(const llvm::Value *v) const {
    auto it = varToIndex.find(v);
    return it == varToIndex.end() ? std::nullopt
                                  : std::optional<std::size_t>(it->second);
  }
  std::optional<std::size_t> getRegionIndex(const RegionKey &k) const {
    auto it = regionToIndex.find(k);
    return it == regionToIndex.end() ? std::nullopt
                                     : std::optional<std::size_t>(it->second);
  }
  std::optional<std::size_t> getPtrOffsetIndex(const llvm::Value *v) const {
    auto it = ptrOffsetToIndex.find(v);
    return it == ptrOffsetToIndex.end() ? std::nullopt
                                        : std::optional<std::size_t>(it->second);
  }
  std::optional<std::size_t> getAllocSizeIndex(const llvm::Value *v) const {
    auto it = allocSizeToIndex.find(v);
    return it == allocSizeToIndex.end() ? std::nullopt
                                        : std::optional<std::size_t>(it->second);
  }

  std::optional<std::size_t> ensureVar(const llvm::Value *v) {
    if (isNonTrackableConstant(v))
      return std::nullopt;
    auto it = varToIndex.find(v);
    if (it != varToIndex.end())
      return it->second;
    const std::size_t n = matrix.numVars();
    if (n >= maxRelationalVars)
      return std::nullopt;
    varToIndex[v] = n;
    if (isClosed)
      matrix.appendVarPreservingClosureInPlace();
    else
      matrix.appendVarInPlace();
    auto oit = overflowIntervals.find(v);
    if (oit != overflowIntervals.end()) {
      const Interval prev = oit->second;
      overflowIntervals.erase(oit);
      setIndexInterval(n, prev);
    }
    return n;
  }

  std::optional<std::size_t> ensureRegionVar(const RegionKey &k) {
    if (!k.isSingletonScalar())
      return std::nullopt;
    auto it = regionToIndex.find(k);
    if (it != regionToIndex.end())
      return it->second;
    const std::size_t n = matrix.numVars();
    // Reserve headroom for scalar / pointer / alloc-size variables while
    // scaling proportionally when maxRelationalVars is configured higher.
    const std::size_t regionCap =
        std::max<std::size_t>(1, (maxRelationalVars * 3) / 4);
    if (n >= regionCap)
      return std::nullopt;
    regionToIndex[k] = n;
    if (isClosed)
      matrix.appendVarPreservingClosureInPlace();
    else
      matrix.appendVarInPlace();
    return n;
  }

  std::optional<std::size_t> ensurePtrOffsetVar(const llvm::Value *v) {
    if (isNonTrackableConstant(v))
      return std::nullopt;
    auto it = ptrOffsetToIndex.find(v);
    if (it != ptrOffsetToIndex.end())
      return it->second;
    const std::size_t n = matrix.numVars();
    if (n >= maxRelationalVars)
      return std::nullopt;
    ptrOffsetToIndex[v] = n;
    if (isClosed)
      matrix.appendVarPreservingClosureInPlace();
    else
      matrix.appendVarInPlace();
    return n;
  }

  std::optional<std::size_t> ensureAllocSizeVar(const llvm::Value *v) {
    if (isNonTrackableConstant(v))
      return std::nullopt;
    auto it = allocSizeToIndex.find(v);
    if (it != allocSizeToIndex.end())
      return it->second;
    const std::size_t n = matrix.numVars();
    if (n >= maxRelationalVars)
      return std::nullopt;
    allocSizeToIndex[v] = n;
    if (isClosed)
      matrix.appendVarPreservingClosureInPlace();
    else
      matrix.appendVarInPlace();
    return n;
  }

  void compactUnconstrained(bool demoteIsolatedUnary = false) {
    if (isBottom)
      return;
    const std::size_t totalVars = matrix.numVars();
    if (totalVars == 0)
      return;
    if (demoteIsolatedUnary && !isClosed) {
      ensureClosed();
      if (isBottom)
        return;
    }
    std::vector<const llvm::Value *> idxToVar(totalVars, nullptr);
    std::vector<std::optional<RegionKey>> idxToReg(totalVars);
    std::vector<const llvm::Value *> idxToPtrOff(totalVars, nullptr);
    std::vector<const llvm::Value *> idxToAllocSize(totalVars, nullptr);
    for (const auto &kv : varToIndex) {
      if (kv.second < totalVars)
        idxToVar[kv.second] = kv.first;
    }
    for (const auto &kv : regionToIndex) {
      if (kv.second < totalVars)
        idxToReg[kv.second] = kv.first;
    }
    for (const auto &kv : ptrOffsetToIndex) {
      if (kv.second < totalVars)
        idxToPtrOff[kv.second] = kv.first;
    }
    for (const auto &kv : allocSizeToIndex) {
      if (kv.second < totalVars)
        idxToAllocSize[kv.second] = kv.first;
    }
    std::vector<std::size_t> keptOldIndices;
    keptOldIndices.reserve(totalVars);
    for (std::size_t i = 0; i < totalVars; ++i) {
      const bool mapped = idxToVar[i] || idxToReg[i].has_value() ||
                          idxToPtrOff[i] || idxToAllocSize[i];
      if (!mapped || !matrix.hasAnyConstraintOnVar(i))
        continue;
      if (demoteIsolatedUnary && idxToVar[i] &&
          !matrix.hasBinaryConstraintOnVar(i)) {
        const Interval iv = intervalForZoneMatrixVar(matrix, i);
        if (iv.isBottom()) {
          isBottom = true;
          return;
        }
        if (!iv.isTop())
          overflowIntervals[idxToVar[i]] = iv;
        continue;
      }
      keptOldIndices.push_back(i);
    }
    if (keptOldIndices.size() == totalVars)
      return;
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
    }
    matrix = matrix.rearrange(keptOldIndices);
    varToIndex = std::move(nextVarMap);
    regionToIndex = std::move(nextRegMap);
    ptrOffsetToIndex = std::move(nextPtrOffMap);
    allocSizeToIndex = std::move(nextAllocSizeMap);
  }

  void compactIfNearCapacity(std::size_t headroom = 8) {
    if (isBottom || matrix.numVars() + headroom < maxRelationalVars)
      return;
    compactUnconstrained(false);
    if (!isBottom && matrix.numVars() + headroom >= maxRelationalVars)
      compactUnconstrained(true);
  }

  void beforeInstruction() override { compactIfNearCapacity(); }

  Interval queryInterval(const llvm::Value *v) override {
    if (!v)
      return Interval::top();
    if (!isOpaqueKey(v)) {
      if (auto c = zone_detail::getConstant(v))
        return Interval::point(*c);
    }
    if (isBottom)
      return Interval::bottom();
    auto idx = getVarIndex(v);
    if (!idx) {
      auto oit = overflowIntervals.find(v);
      return oit != overflowIntervals.end() ? oit->second : Interval::top();
    }
    ensureClosed();
    if (isBottom)
      return Interval::bottom();
    return intervalForZoneMatrixVar(matrix, *idx);
  }

  std::optional<int64_t> queryDiffBound(const llvm::Value *v1,
                                        const llvm::Value *v2) override {
    if (isBottom || !v1 || !v2)
      return std::nullopt;
    if (v1 == v2)
      return int64_t{0};
    auto i1 = getVarIndex(v1);
    auto i2 = getVarIndex(v2);
    if (i1 && i2) {
      ensureClosed();
      if (isBottom)
        return std::nullopt;
      return matrix.getDiff(*i2, *i1);
    }
    const Interval iv1 = queryInterval(v1);
    const Interval iv2 = queryInterval(v2);
    if (iv1.isBottom() || iv2.isBottom())
      return std::nullopt;
    if (iv1.hi && iv2.lo) {
      const __int128 d = static_cast<__int128>(*iv1.hi) - *iv2.lo;
      if (d >= std::numeric_limits<int64_t>::min() &&
          d <= std::numeric_limits<int64_t>::max())
        return static_cast<int64_t>(d);
    }
    return std::nullopt;
  }

  /// Tighten `v_lhs - v_rhs <= bound` (`from = rhsIdx`, `to = lhsIdx`).
  void tightenDiffByIndices(std::size_t lhsIdx, std::size_t rhsIdx,
                            int64_t bound) {
    if (isBottom)
      return;
    if (lhsIdx == rhsIdx) {
      if (bound < 0)
        isBottom = true;
      return;
    }
    if (isClosed) {
      if (matrix.tightenDiffAndClose(rhsIdx, lhsIdx, bound) ==
              ZoneMatrix::ClosureUpdate::Bottom ||
          matrix.isInfeasible())
        isBottom = true;
    } else {
      matrix.setMinDiff(rhsIdx, lhsIdx, bound);
    }
  }

  void addDifferenceConstraint(const llvm::Value *lhs, const llvm::Value *rhs,
                               int64_t bound) override {
    if (isBottom || !lhs || !rhs)
      return;
    if (lhs == rhs) {
      if (bound < 0)
        isBottom = true;
      return;
    }
    auto li = ensureVar(lhs);
    auto ri = ensureVar(rhs);
    if (!li || !ri) {
      // Relational cap reached: propagate sound unary bounds via
      // lhs <= hi(rhs) + bound and rhs >= lo(lhs) - bound.
      const Interval rhsIv = queryInterval(rhs);
      const Interval lhsIv = queryInterval(lhs);
      if (rhsIv.hi) {
        int64_t hi = 0;
        if (!__builtin_add_overflow(*rhsIv.hi, bound, &hi))
          tightenInterval(lhs, Interval{std::nullopt, hi, false});
      }
      if (!isBottom && lhsIv.lo) {
        int64_t lo = 0;
        if (!__builtin_sub_overflow(*lhsIv.lo, bound, &lo))
          tightenInterval(rhs, Interval{lo, std::nullopt, false});
      }
      return;
    }
    tightenDiffByIndices(*li, *ri, bound);
  }

  void forgetVar(const llvm::Value *v) override {
    if (!v)
      return;
    overflowIntervals.erase(v);
    auto it = varToIndex.find(v);
    if (it != varToIndex.end())
      relaxVarEnsuringClosure(it->second);
  }

  void assignConstant(const llvm::Value *res, int64_t c) override {
    if (isNonTrackableConstant(res) || isBottom)
      return;
    auto ri = ensureVar(res);
    if (!ri) {
      overflowIntervals[res] = Interval::point(c);
      return;
    }
    overflowIntervals.erase(res);
    setIndexConstant(*ri, c);
  }

  void assignInterval(const llvm::Value *res,
                      const Interval &interval) override {
    if (isNonTrackableConstant(res) || isBottom)
      return;
    if (interval.isBottom()) {
      isBottom = true;
      return;
    }
    if (interval.isTop()) {
      forgetVar(res);
      return;
    }
    if (auto ri = ensureVar(res)) {
      overflowIntervals.erase(res);
      setIndexInterval(*ri, interval);
    } else {
      overflowIntervals[res] = interval;
    }
  }

  void tightenInterval(const llvm::Value *v,
                       const Interval &interval) override {
    if (isNonTrackableConstant(v) || isBottom)
      return;
    if (interval.isBottom()) {
      isBottom = true;
      return;
    }
    if (interval.isTop())
      return;
    auto ri = ensureVar(v);
    if (!ri) {
      auto oit = overflowIntervals.find(v);
      Interval cur =
          (oit != overflowIntervals.end()) ? oit->second : Interval::top();
      const Interval next = cur.intersect(interval);
      if (next.isBottom()) {
        isBottom = true;
        return;
      }
      if (!next.isTop())
        overflowIntervals[v] = next;
      return;
    }
    tightenMatrixIndexInterval(*ri, interval);
  }

  void assignIndexCopy(std::size_t dst, std::size_t src) {
    if (dst == src || isBottom)
      return;
    relaxVarEnsuringClosure(dst);
    if (isBottom)
      return;
    if (isClosed && matrix.assignVarOffsetFromClosed(dst, src, 0))
      return;
    matrix.setMinDiff(src, dst, 0);
    matrix.setMinDiff(dst, src, 0);
    isClosed = false;
  }

  void assignIndexOffset(std::size_t dst, std::size_t src, int64_t k) {
    if (isBottom)
      return;
    if (dst == src) {
      if (k != 0) {
        ensureClosed();
        if (isBottom)
          return;
        matrix.shiftVarInPlaceFromClosed(dst, k);
      }
      return;
    }
    relaxVarEnsuringClosure(dst);
    if (isBottom)
      return;
    if (isClosed && matrix.assignVarOffsetFromClosed(dst, src, k))
      return;
    int64_t negK = 0;
    if (__builtin_sub_overflow(int64_t{0}, k, &negK))
      return;
    matrix.setMinDiff(src, dst, k);
    matrix.setMinDiff(dst, src, negK);
    isClosed = false;
  }

  void assignCopy(const llvm::Value *res, const llvm::Value *src) override {
    if (isNonTrackableConstant(res) || isBottom)
      return;
    if (res == src)
      return;
    if (!isOpaqueKey(src)) {
      if (auto c = zone_detail::getConstant(src)) {
        assignConstant(res, *c);
        return;
      }
    }
    if (!src) {
      forgetVar(res);
      return;
    }
    auto ri = ensureVar(res);
    if (!ri) {
      assignInterval(res, queryInterval(src));
      return;
    }
    overflowIntervals.erase(res);
    relaxVarEnsuringClosure(*ri);
    if (isBottom)
      return;
    auto si = ensureVar(src);
    if (!si) {
      setIndexInterval(*ri, queryInterval(src));
      return;
    }
    assignIndexCopy(*ri, *si);
  }

  void assignOffset(const llvm::Value *res, const llvm::Value *src,
                    int64_t k) override {
    if (isNonTrackableConstant(res) || isBottom)
      return;
    if (res == src) {
      if (k == 0)
        return;
      if (auto ri = getVarIndex(res)) {
        ensureClosed();
        if (isBottom)
          return;
        matrix.shiftVarInPlaceFromClosed(*ri, k);
      } else {
        auto oit = overflowIntervals.find(res);
        if (oit != overflowIntervals.end()) {
          Interval shifted = oit->second.add(Interval::point(k));
          if (shifted.isTop())
            overflowIntervals.erase(oit);
          else
            oit->second = shifted;
        }
      }
      return;
    }
    if (!isOpaqueKey(src)) {
      if (auto c = zone_detail::getConstant(src)) {
        int64_t sum = 0;
        if (__builtin_add_overflow(*c, k, &sum))
          forgetVar(res);
        else
          assignConstant(res, sum);
        return;
      }
    }
    auto ri = ensureVar(res);
    if (!ri) {
      assignInterval(res, queryInterval(src).add(Interval::point(k)));
      return;
    }
    overflowIntervals.erase(res);
    relaxVarEnsuringClosure(*ri);
    if (isBottom)
      return;
    auto si = ensureVar(src);
    if (!si) {
      setIndexInterval(*ri, queryInterval(src).add(Interval::point(k)));
      return;
    }
    assignIndexOffset(*ri, *si, k);
  }

  void assignOpaqueTempFrom(const llvm::Value *tmpKey,
                            const llvm::Value *src) override {
    opaqueKeys.push_back(tmpKey);
    assignCopy(tmpKey, src);
  }

  void assignFromOpaqueTemp(const llvm::Value *dst, const llvm::Value *tmpKey,
                            const Interval &fallbackIv) override {
    assignCopy(dst, tmpKey);
    (void)fallbackIv;
  }

  void forgetOpaqueTemp(const llvm::Value *tmpKey) override {
    auto it = varToIndex.find(tmpKey);
    if (it != varToIndex.end()) {
      relaxVarEnsuringClosure(it->second);
      varToIndex.erase(it);
    }
    overflowIntervals.erase(tmpKey);
    auto *oit = std::find(opaqueKeys.begin(), opaqueKeys.end(), tmpKey);
    if (oit != opaqueKeys.end())
      opaqueKeys.erase(oit);
  }

  PointerAbstractValue resolvePointer(const llvm::Value *V,
                                      const HeapRegionOracle *oracle,
                                      const llvm::DataLayout *dl,
                                      const llvm::Function *F) override {
    if (isBottom)
      return PointerAbstractValue::bottom();
    return zone_detail::resolvePointerBase(
        V, oracle, dl, F,
        [&](const llvm::Value *k) -> std::optional<PointerAbstractValue> {
          auto it = pointers.find(k);
          if (it == pointers.end())
            return std::nullopt;
          return it->second;
        },
        [&](const llvm::Value *idx) { return queryInterval(idx); },
        [&](const llvm::Value *k, PointerAbstractValue &p) {
          if (p.isDefinitelyNull())
            return;
          if (auto oi = getPtrOffsetIndex(k)) {
            ensureClosed();
            if (isBottom) {
              p = PointerAbstractValue::bottom();
              return;
            }
            p.offset = p.offset.intersect(intervalForZoneMatrixVar(matrix, *oi));
          }
          if (auto ai = getAllocSizeIndex(k)) {
            ensureClosed();
            if (isBottom) {
              p = PointerAbstractValue::bottom();
              return;
            }
            p.allocBytes =
                p.allocBytes.intersect(intervalForZoneMatrixVar(matrix, *ai));
          }
        });
  }

  void setPointerValue(const llvm::Value *res,
                       const PointerAbstractValue &pv) override {
    if (!res || llvm::isa<llvm::Constant>(res))
      return;
    if (pv.isBottom()) {
      isBottom = true;
      return;
    }
    if (pv.isTop())
      pointers.erase(res);
    else
      pointers[res] = pv;
    if (!pv.isDefinitelyNull()) {
      if (!pv.offset.isTop()) {
        if (auto oi = ensurePtrOffsetVar(res))
          tightenMatrixIndexInterval(*oi, pv.offset);
      }
      if (!pv.allocBytes.isTop()) {
        if (auto ai = ensureAllocSizeVar(res))
          tightenMatrixIndexInterval(*ai, pv.allocBytes);
      }
    }
  }

  void havocPtrVars(const llvm::Value *v) override {
    if (!v)
      return;
    pointers.erase(v);
    if (auto oi = getPtrOffsetIndex(v))
      relaxVarEnsuringClosure(*oi);
    if (auto ai = getAllocSizeIndex(v))
      relaxVarEnsuringClosure(*ai);
  }

  void syncPointerIntervalsToMatrix(const llvm::Value *res,
                                    const PointerAbstractValue &pv) {
    if (!res || llvm::isa<llvm::Constant>(res))
      return;
    if (pv.isBottom()) {
      isBottom = true;
      return;
    }
    if (!pv.offset.isTop()) {
      if (auto oi = ensurePtrOffsetVar(res))
        setIndexInterval(*oi, pv.offset);
    } else if (auto oi = getPtrOffsetIndex(res)) {
      relaxVarEnsuringClosure(*oi);
    }
    if (!pv.allocBytes.isTop()) {
      if (auto ai = ensureAllocSizeVar(res))
        setIndexInterval(*ai, pv.allocBytes);
    } else if (auto ai = getAllocSizeIndex(res)) {
      relaxVarEnsuringClosure(*ai);
    }
  }

  void onRelaxOverlappingRegion(const RegionKey &k) override {
    for (const auto &kv : regionToIndex) {
      if (k.overlaps(kv.first)) {
        relaxVarEnsuringClosure(kv.second);
        if (isBottom)
          return;
      }
    }
  }

  void havocAllMemory() override {
    if (!regionToIndex.empty()) {
      ensureClosed();
      for (const auto &entry : regionToIndex)
        matrix.relaxVarInPlace(entry.second);
    }
    memory.clear();
    regionMemory.clear();
    pointerRegionMemory.clear();
    zeroInitRegions.clear();
  }

  void havocRegionId(uint32_t regionId) override {
    regionMemory.havocRegionId(regionId);
    pointerRegionMemory.havocRegionId(regionId);
    zeroInitRegions.erase(regionId);
    for (const auto &kv : regionToIndex) {
      if (kv.first.regionId == regionId) {
        relaxVarEnsuringClosure(kv.second);
        if (isBottom)
          return;
      }
    }
  }

  void havocNonConfinedRegions(const llvm::Function &F,
                               const HeapRegionOracle *O) override {
    if (!O) {
      havocAllMemory();
      return;
    }
    auto notConfined = [&](const RegionKey &k) {
      return !O->isStrictlyLocalTo(k.regionId, F);
    };
    regionMemory.eraseIf(notConfined);
    pointerRegionMemory.eraseIf(notConfined);
    for (auto zit = zeroInitRegions.begin(); zit != zeroInitRegions.end();) {
      if (!O->isStrictlyLocalTo(*zit, F))
        zit = zeroInitRegions.erase(zit);
      else
        ++zit;
    }
    for (const auto &kv : regionToIndex) {
      if (!O->isStrictlyLocalTo(kv.first.regionId, F)) {
        relaxVarEnsuringClosure(kv.second);
        if (isBottom)
          return;
      }
    }
  }

  void foldRecencyRegion(uint32_t summaryId, uint32_t recentId) override {
    if (summaryId == 0 || recentId == 0 || summaryId == recentId)
      return;
    const bool recentWasZeroInit = zeroInitRegions.count(recentId) != 0;
    regionMemory.foldRecentToSummary(recentId, summaryId);
    pointerRegionMemory.foldRecentToSummary(recentId, summaryId);
    if (!recentWasZeroInit)
      zeroInitRegions.erase(summaryId);
    zeroInitRegions.erase(recentId);
    foldedRecentRegions.insert(recentId);
    for (auto &kv : pointers)
      kv.second.replaceRegionId(recentId, summaryId);
    pointerRegionMemory.transformValues([&](PointerAbstractValue &pv) {
      pv.replaceRegionId(recentId, summaryId);
    });
    for (const auto &kv : regionToIndex) {
      if (kv.first.regionId == recentId) {
        relaxVarEnsuringClosure(kv.second);
        if (isBottom)
          return;
      }
    }
  }

  RegionMap &regionMemoryMap() override { return regionMemory; }
  PointerRegionMap &pointerRegionMemoryMap() override {
    return pointerRegionMemory;
  }
  std::set<uint32_t> &zeroInitRegionSet() override { return zeroInitRegions; }

  void onUpdateOptind(const RegionKey &rk, const Interval &optIv) override {
    regionMemory.strongUpdate(rk, optIv);
    if (auto ri = ensureRegionVar(rk))
      setIndexInterval(*ri, optIv);
  }

  void onFreshAllocResult(const llvm::CallBase *CB,
                          const PointerAbstractValue &pv,
                          const Interval &allocIv,
                          const llvm::Value *directSzVar) override {
    pointers[CB] = pv;
    if (directSzVar) {
      if (auto oi = ensurePtrOffsetVar(CB))
        setIndexConstant(*oi, 0);
      if (auto ai = ensureAllocSizeVar(CB)) {
        if (!allocIv.isTop())
          setIndexInterval(*ai, allocIv);
        else
          relaxVarEnsuringClosure(*ai);
        if (auto sv = ensureVar(directSzVar)) {
          tightenDiffByIndices(*ai, *sv, 0);
          tightenDiffByIndices(*sv, *ai, 0);
        }
      }
    } else {
      havocPtrVars(CB);
      pointers[CB] = pv;
    }
  }

  void onAllocaResult(const llvm::Value *res, const PointerAbstractValue &pv,
                      const Interval &allocIv,
                      const llvm::Value *dynByteVar) override {
    pointers[res] = pv;
    if (dynByteVar) {
      if (auto oi = ensurePtrOffsetVar(res))
        setIndexConstant(*oi, 0);
      if (auto ai = ensureAllocSizeVar(res)) {
        if (!allocIv.isTop())
          setIndexInterval(*ai, allocIv);
        else
          relaxVarEnsuringClosure(*ai);
        if (auto sv = ensureVar(dynByteVar)) {
          tightenDiffByIndices(*ai, *sv, 0);
          tightenDiffByIndices(*sv, *ai, 0);
        }
      }
    } else {
      havocPtrVars(res);
      pointers[res] = pv;
    }
  }

  void onPtrCopy(const llvm::Value *res, const llvm::Value *src,
                 const PointerAbstractValue &resolvedSrc) override {
    if (!res || llvm::isa<llvm::Constant>(res))
      return;
    if (res == src && !resolvedSrc.isBottom()) {
      if (resolvedSrc.isTop())
        pointers.erase(res);
      else
        pointers[res] = resolvedSrc;
      return;
    }
    if (resolvedSrc.isBottom()) {
      isBottom = true;
      return;
    }
    if (resolvedSrc.isTop())
      pointers.erase(res);
    else
      pointers[res] = resolvedSrc;

    if (resolvedSrc.isDefinitelyNull()) {
      havocPtrVars(res);
      pointers[res] = PointerAbstractValue::nullPtr();
      return;
    }

    auto srcOff = src ? getPtrOffsetIndex(src) : std::nullopt;
    if (srcOff) {
      if (auto dstOff = ensurePtrOffsetVar(res))
        assignIndexCopy(*dstOff, *srcOff);
    } else if (!resolvedSrc.offset.isTop()) {
      if (auto dstOff = ensurePtrOffsetVar(res))
        setIndexInterval(*dstOff, resolvedSrc.offset);
    } else if (auto dstOff = getPtrOffsetIndex(res)) {
      relaxVarEnsuringClosure(*dstOff);
    }

    auto srcAlloc = src ? getAllocSizeIndex(src) : std::nullopt;
    if (srcAlloc) {
      if (auto dstAlloc = ensureAllocSizeVar(res))
        assignIndexCopy(*dstAlloc, *srcAlloc);
    } else if (!resolvedSrc.allocBytes.isTop()) {
      if (auto dstAlloc = ensureAllocSizeVar(res))
        setIndexInterval(*dstAlloc, resolvedSrc.allocBytes);
    } else if (auto dstAlloc = getAllocSizeIndex(res)) {
      relaxVarEnsuringClosure(*dstAlloc);
    }
  }

  void onStoreNullPtr(const RegionKey &k, const Interval &valIv) override {
    regionMemory.strongUpdate(k, valIv);
    if (auto ri = ensureRegionVar(k))
      setIndexInterval(*ri, valIv);
  }

  void onStoreScalarSingleton(const RegionKey &k, const llvm::Value *valOp,
                              const Interval &valIv) override {
    regionMemory.strongUpdate(k, valIv);
    if (auto ri = ensureRegionVar(k)) {
      setIndexInterval(*ri, valIv);
      if (valOp && !llvm::isa<llvm::Constant>(valOp)) {
        if (auto si = ensureVar(valOp)) {
          tightenDiffByIndices(*ri, *si, 0);
          tightenDiffByIndices(*si, *ri, 0);
        }
      }
    }
  }

  void onLoadScalarSingleton(const llvm::Value *res, const RegionKey &k,
                             const Interval &lv) override {
    assignInterval(res, lv);
    if (isBottom)
      return;
    if (!lv.isPoint()) {
      if (auto ki = ensureRegionVar(k)) {
        if (!lv.isTop())
          tightenMatrixIndexInterval(*ki, lv);
        if (auto ri = ensureVar(res)) {
          tightenDiffByIndices(*ri, *ki, 0);
          tightenDiffByIndices(*ki, *ri, 0);
        }
      }
    }
  }

  void onGepResult(const llvm::Value *res, const llvm::GetElementPtrInst &GEP,
                   const PointerAbstractValue &basePtr, const Interval &delta,
                   const PointerAbstractValue &gepPtr,
                   const llvm::DataLayout &dl) override {
    const llvm::Value *srcPtr = GEP.getPointerOperand();
    if (basePtr.isDefinitelyNull() ||
        (basePtr.mayBeNull && !GEP.isInBounds() &&
         !(delta.isPoint() && delta.lo && *delta.lo == 0))) {
      havocPtrVars(res);
      if (!gepPtr.isTop())
        pointers[res] = gepPtr;
      if (gepPtr.isDefinitelyNull())
        assignConstant(res, 0);
      else
        forgetVar(res);
      return;
    }
    if (gepPtr.isTop())
      pointers.erase(res);
    else
      pointers[res] = gepPtr;

    if (auto srcAlloc = getAllocSizeIndex(srcPtr)) {
      if (auto dstAlloc = ensureAllocSizeVar(res)) {
        assignIndexCopy(*dstAlloc, *srcAlloc);
        tightenMatrixIndexInterval(*dstAlloc, gepPtr.allocBytes);
      }
    } else if (auto dstAlloc = getAllocSizeIndex(res)) {
      relaxVarEnsuringClosure(*dstAlloc);
    }

    const llvm::Value *unitIdxVar = nullptr;
    auto preservesIndex = [&](const llvm::Value *index, const Interval &iv) {
      const unsigned width = index->getType()->getIntegerBitWidth();
      const unsigned indexWidth =
          dl.getIndexSizeInBits(GEP.getPointerAddressSpace());
      if (width == 1 || indexWidth > 64)
        return false;
      return width <= indexWidth ||
             (iv.lo && iv.hi &&
              *iv.lo >=
                  llvm::APInt::getSignedMinValue(indexWidth).getSExtValue() &&
              *iv.hi <=
                  llvm::APInt::getSignedMaxValue(indexWidth).getSExtValue());
    };
    if (basePtr.offset.isPoint() && basePtr.offset.lo &&
        *basePtr.offset.lo == 0) {
      if (GEP.getNumIndices() == 1) {
        llvm::Type *srcTy = GEP.getSourceElementType();
        if (srcTy && srcTy->isSized()) {
          const auto ets = dl.getTypeAllocSize(srcTy);
          if (!ets.isScalable() && ets.getFixedSize() == 1) {
            const llvm::Value *idx = GEP.getOperand(1);
            if (idx && !llvm::isa<llvm::Constant>(idx) &&
                idx->getType()->isIntegerTy() &&
                idx->getType()->getIntegerBitWidth() <= 64) {
              const Interval iv = queryInterval(idx);
              if (!iv.isBottom() && iv.lo && *iv.lo >= 0 &&
                  preservesIndex(idx, iv))
                unitIdxVar = idx;
            }
          }
        }
      } else if (GEP.getNumIndices() == 2) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(GEP.getOperand(1));
            c0 && c0->isZero()) {
          if (const auto *AT = llvm::dyn_cast<llvm::ArrayType>(
                  GEP.getSourceElementType())) {
            llvm::Type *elTy = AT->getElementType();
            if (elTy && elTy->isSized()) {
              const auto ets = dl.getTypeAllocSize(elTy);
              if (!ets.isScalable() && ets.getFixedSize() == 1) {
                const llvm::Value *idx = GEP.getOperand(2);
                if (idx && !llvm::isa<llvm::Constant>(idx) &&
                    idx->getType()->isIntegerTy() &&
                    idx->getType()->getIntegerBitWidth() <= 64) {
                  const Interval iv = queryInterval(idx);
                  if (!iv.isBottom() && iv.lo && *iv.lo >= 0 &&
                      preservesIndex(idx, iv))
                    unitIdxVar = idx;
                }
              }
            }
          }
        }
      }
    }

    if (!gepPtr.offset.isPoint() &&
        (unitIdxVar || getPtrOffsetIndex(srcPtr) || basePtr.offset.isPoint())) {
      if (auto dstOff = ensurePtrOffsetVar(res)) {
        if (unitIdxVar) {
          if (auto iv = ensureVar(unitIdxVar)) {
            assignIndexCopy(*dstOff, *iv);
            tightenMatrixIndexInterval(*dstOff, gepPtr.offset);
          } else if (!gepPtr.offset.isTop()) {
            setIndexInterval(*dstOff, gepPtr.offset);
          }
        } else if (delta.isPoint() && delta.lo) {
          auto srcOff = getPtrOffsetIndex(srcPtr);
          if (!srcOff && basePtr.offset.isPoint() && basePtr.offset.lo) {
            if ((srcOff = ensurePtrOffsetVar(srcPtr)))
              setIndexConstant(*srcOff, *basePtr.offset.lo);
          }
          if (srcOff) {
            assignIndexOffset(*dstOff, *srcOff, *delta.lo);
            tightenMatrixIndexInterval(*dstOff, gepPtr.offset);
          } else if (!gepPtr.offset.isTop()) {
            setIndexInterval(*dstOff, gepPtr.offset);
          }
        } else {
          setIndexInterval(*dstOff, gepPtr.offset);
          if (delta.lo) {
            auto srcOff = getPtrOffsetIndex(srcPtr);
            if (!srcOff && basePtr.offset.isPoint() && basePtr.offset.lo) {
              if ((srcOff = ensurePtrOffsetVar(srcPtr)))
                setIndexConstant(*srcOff, *basePtr.offset.lo);
            }
            if (srcOff) {
              int64_t negLo = 0;
              if (!__builtin_sub_overflow(int64_t{0}, *delta.lo, &negLo)) {
                matrix.setMinDiff(*dstOff, *srcOff, negLo);
                isClosed = false;
              }
              if (delta.hi) {
                matrix.setMinDiff(*srcOff, *dstOff, *delta.hi);
                isClosed = false;
              }
            }
          }
        }
      }
    } else if (auto dstOff = getPtrOffsetIndex(res)) {
      relaxVarEnsuringClosure(*dstOff);
    }
    forgetVar(res);
  }

  Interval lookupRegionCell(const RegionKey &k) override {
    if (!k.isValid())
      return Interval::top();
    if (isBottom)
      return Interval::bottom();
    Interval res = regionMemory.lookup(k);
    auto idx = getRegionIndex(k);
    if (!idx)
      return res;
    ensureClosed();
    if (isBottom)
      return Interval::bottom();
    const Interval zIv = intervalForZoneMatrixVar(matrix, *idx);
    return res.isTop() ? zIv : (zIv.isTop() ? res : res.intersect(zIv));
  }

  ZoneState toState(bool closeAndCheck = true) && {
    if (isBottom)
      return ZoneState(true);
    if (closeAndCheck) {
      ensureClosed();
      if (isBottom)
        return ZoneState(true);
    }
    auto out = std::make_shared<ZoneState::Storage>(false, isClosed);
    out->varToIndex = std::move(varToIndex);
    out->regionToIndex = std::move(regionToIndex);
    out->ptrOffsetToIndex = std::move(ptrOffsetToIndex);
    out->allocSizeToIndex = std::move(allocSizeToIndex);
    out->matrix = std::move(matrix);
    for (auto it = overflowIntervals.begin(); it != overflowIntervals.end();) {
      if (out->varToIndex.count(it->first) != 0 || it->second.isTop())
        it = overflowIntervals.erase(it);
      else
        ++it;
    }
    out->overflowIntervals = std::move(overflowIntervals);
    for (auto it = memory.begin(); it != memory.end();) {
      if (it->second.isTop())
        it = memory.erase(it);
      else
        ++it;
    }
    out->memory = std::move(memory);
    out->regionMemory = std::move(regionMemory);
    for (auto it = pointers.begin(); it != pointers.end();) {
      if (it->second.isTop())
        it = pointers.erase(it);
      else
        ++it;
    }
    out->pointers = std::move(pointers);
    out->pointerRegionMemory = std::move(pointerRegionMemory);
    out->zeroInitRegions = std::move(zeroInitRegions);
    out->foldedRecentRegions = std::move(foldedRecentRegions);
    ZoneState state = ZoneState::fromStorage(std::move(out));
    state.compactUnconstrainedVars();
    return state;
  }
};

//===----------------------------------------------------------------------===//
// State-level Helpers & Interprocedural Projection / Return Merging
//===----------------------------------------------------------------------===//

PointerAbstractValue resolveStatePointerValue(const ZoneState &s,
                                              const llvm::Value *V,
                                              const HeapRegionOracle *oracle,
                                              const llvm::DataLayout *dl,
                                              const llvm::Function *F) {
  if (s.isBottom())
    return PointerAbstractValue::bottom();
  return zone_detail::resolvePointerBase(
      V, oracle, dl, F,
      [&](const llvm::Value *k) { return s.getPointer(k); },
      [&](const llvm::Value *idx) { return ZoneDomain::queryInterval(s, idx); },
      [&](const llvm::Value *k, PointerAbstractValue &p) {
        if (p.isDefinitelyNull())
          return;
        auto oIt = s.ptrOffsetToIndex().find(k);
        auto aIt = s.allocSizeToIndex().find(k);
        if (oIt == s.ptrOffsetToIndex().end() &&
            aIt == s.allocSizeToIndex().end())
          return;
        const ZoneMatrix &closed = s.closedMatrix();
        if (closed.isInfeasible()) {
          p = PointerAbstractValue::bottom();
          return;
        }
        if (oIt != s.ptrOffsetToIndex().end())
          p.offset =
              p.offset.intersect(intervalForZoneMatrixVar(closed, oIt->second));
        if (aIt != s.allocSizeToIndex().end())
          p.allocBytes = p.allocBytes.intersect(
              intervalForZoneMatrixVar(closed, aIt->second));
      });
}

ZoneState projectCallState(const Transition &t, const ZoneState &callerState,
                           const HeapRegionOracle *oracle,
                           const llvm::DataLayout *dl,
                           std::size_t maxRelationalVars) {
  if (callerState.isBottom() || callerState.isInfeasible() || !t.call ||
      !t.callee)
    return (callerState.isBottom() || callerState.isInfeasible())
               ? ZoneState(true)
               : callerState;

  WorkingZone projected{ZoneState(false), maxRelationalVars};
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const ZoneMatrix &callerClosed = callerState.closedMatrix();

  auto isLocalToEither = [&](const llvm::Value *v) {
    return zone_detail::isFunctionLocalValue(caller, v) ||
           zone_detail::isFunctionLocalValue(t.callee, v);
  };

  std::vector<std::pair<std::size_t, std::size_t>> copiedPairs;
  for (const auto &kv : callerState.varToIndex()) {
    if (!isLocalToEither(kv.first)) {
      if (auto dst = projected.ensureVar(kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
      else
        projected.overflowIntervals[kv.first] =
            intervalForZoneMatrixVar(callerClosed, kv.second);
    }
  }
  for (const auto &kv : callerState.overflowIntervals()) {
    if (!isLocalToEither(kv.first) &&
        projected.varToIndex.count(kv.first) == 0 && !kv.second.isTop())
      projected.overflowIntervals[kv.first] = kv.second;
  }
  for (const auto &kv : callerState.regionToIndex()) {
    if (oracle &&
        ((caller && oracle->isStrictlyLocalTo(kv.first.regionId, *caller)) ||
         oracle->isLocalAllocaOf(kv.first.regionId, *t.callee)))
      continue;
    if (auto dst = projected.ensureRegionVar(kv.first))
      copiedPairs.emplace_back(kv.second, *dst);
  }
  for (const auto &kv : callerState.ptrOffsetToIndex()) {
    if (!isLocalToEither(kv.first)) {
      if (auto dst = projected.ensurePtrOffsetVar(kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
    }
  }
  for (const auto &kv : callerState.allocSizeToIndex()) {
    if (!isLocalToEither(kv.first)) {
      if (auto dst = projected.ensureAllocSizeVar(kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
    }
  }

  for (const auto &kv : callerState.memory())
    projected.memory[kv.first] = kv.second;
  for (const auto &kv : callerState.pointers()) {
    if (!isLocalToEither(kv.first))
      projected.pointers[kv.first] = kv.second;
  }
  projected.regionMemory = callerState.regionMemory();
  projected.pointerRegionMemory = callerState.pointerRegionMemory();
  projected.zeroInitRegions = callerState.zeroInitRegions();
  if (oracle) {
    const symabs_ai::FunctionMemoryFootprint *fp =
        t.callee ? &oracle->getTransitiveFunctionFootprint(*t.callee) : nullptr;
    const bool filterByFootprint =
        fp && !fp->readsUnknownMemory && !fp->modifiesUnknownMemory;
    auto shouldDropRegionId = [&](uint32_t rid) {
      if ((caller && oracle->isStrictlyLocalTo(rid, *caller)) ||
          oracle->isLocalAllocaOf(rid, *t.callee))
        return true;
      if (filterByFootprint) {
        const uint32_t canon = oracle->canonicalizeRegionId(rid);
        return fp->readRegions.count(canon) == 0 &&
               fp->modifiedRegions.count(canon) == 0;
      }
      return false;
    };
    auto shouldDrop = [&](const RegionKey &k) {
      return shouldDropRegionId(k.regionId);
    };
    projected.regionMemory.eraseIf(shouldDrop);
    projected.pointerRegionMemory.eraseIf(shouldDrop);
    for (auto zit = projected.zeroInitRegions.begin();
         zit != projected.zeroInitRegions.end();) {
      if (shouldDropRegionId(*zit))
        zit = projected.zeroInitRegions.erase(zit);
      else
        ++zit;
    }
  }

  std::vector<std::pair<std::size_t, Interval>> postTighten;
  unsigned actualIndex = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIndex >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(actualIndex);
    if (formal.getType()->isPointerTy()) {
      const PointerAbstractValue pv =
          resolveStatePointerValue(callerState, actual, oracle, dl, caller);
      if (pv.isTop())
        projected.pointers.erase(&formal);
      else
        projected.pointers[&formal] = pv;
      if (pv.isDefinitelyNull()) {
        projected.assignConstant(&formal, 0);
      } else {
        auto srcOffIt = actual ? callerState.ptrOffsetToIndex().find(actual)
                               : callerState.ptrOffsetToIndex().end();
        if (srcOffIt != callerState.ptrOffsetToIndex().end()) {
          if (auto oi = projected.ensurePtrOffsetVar(&formal)) {
            copiedPairs.emplace_back(srcOffIt->second, *oi);
            if (!pv.offset.isTop())
              postTighten.emplace_back(*oi, pv.offset);
          }
        } else if (!pv.offset.isTop()) {
          if (auto oi = projected.ensurePtrOffsetVar(&formal))
            postTighten.emplace_back(*oi, pv.offset);
        }
        auto srcAllocIt = actual ? callerState.allocSizeToIndex().find(actual)
                                 : callerState.allocSizeToIndex().end();
        if (srcAllocIt != callerState.allocSizeToIndex().end()) {
          if (auto ai = projected.ensureAllocSizeVar(&formal)) {
            copiedPairs.emplace_back(srcAllocIt->second, *ai);
            if (!pv.allocBytes.isTop())
              postTighten.emplace_back(*ai, pv.allocBytes);
          }
        } else if (!pv.allocBytes.isTop()) {
          if (auto ai = projected.ensureAllocSizeVar(&formal))
            postTighten.emplace_back(*ai, pv.allocBytes);
        }
      }
    } else if (actual && !llvm::isa<llvm::Constant>(actual)) {
      auto srcIt = callerState.varToIndex().find(actual);
      if (srcIt != callerState.varToIndex().end()) {
        if (auto dst = projected.ensureVar(&formal)) {
          copiedPairs.emplace_back(srcIt->second, *dst);
        } else {
          projected.assignInterval(&formal,
                                   ZoneDomain::queryInterval(callerState, actual));
        }
      } else {
        projected.assignInterval(&formal,
                                 ZoneDomain::queryInterval(callerState, actual));
      }
    } else {
      projected.assignInterval(&formal,
                               ZoneDomain::queryInterval(callerState, actual));
    }
    ++actualIndex;
  }

  if (!copiedPairs.empty() && callerClosed.numVars() > 0) {
    std::vector<std::vector<std::size_t>> callerToDsts(callerClosed.numVars());
    for (const auto &p : copiedPairs) {
      if (p.first < callerClosed.numVars())
        callerToDsts[p.first].push_back(p.second);
    }
    for (std::size_t src = 0; src < callerClosed.numVars(); ++src) {
      const auto &dsts = callerToDsts[src];
      if (dsts.empty())
        continue;
      const auto lo = callerClosed.getLo(src);
      const auto hi = callerClosed.getHi(src);
      if (lo || hi) {
        for (std::size_t d : dsts)
          projected.matrix.tightenUnaryRaw(d, lo, hi);
      }
      if (dsts.size() > 1) {
        for (std::size_t d1 : dsts) {
          for (std::size_t d2 : dsts) {
            if (d1 != d2)
              projected.matrix.setMinDiff(d1, d2, 0);
          }
        }
      }
      callerClosed.forEachRowEdge(src, [&](std::size_t col, int64_t val) {
        if (col >= callerToDsts.size())
          return;
        const auto &dstCols = callerToDsts[col];
        for (std::size_t dRow : dsts) {
          for (std::size_t dCol : dstCols) {
            if (dRow != dCol)
              projected.matrix.setMinDiff(dRow, dCol, val);
          }
        }
      });
    }
    projected.isClosed = false;
  }

  for (const auto &kv : postTighten) {
    projected.tightenMatrixIndexInterval(kv.first, kv.second);
    if (projected.isBottom)
      return ZoneState(true);
  }
  return std::move(projected).toState(/*closeAndCheck=*/true);
}

Interval returnedInterval(const llvm::Function &callee,
                          const ZoneState &calleeSummary) {
  if (!callee.empty()) {
    const llvm::Value *retSlot = &callee.getEntryBlock();
    if (calleeSummary.varToIndex().count(retSlot) > 0 ||
        calleeSummary.overflowIntervals().count(retSlot) > 0)
      return ZoneDomain::queryInterval(calleeSummary, retSlot);
  }
  Interval result = Interval::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const Interval value =
        ZoneDomain::queryInterval(calleeSummary, ret->getReturnValue());
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : Interval::top();
}

PointerAbstractValue returnedPointer(const llvm::Function &callee,
                                     const ZoneState &calleeSummary,
                                     const HeapRegionOracle *oracle,
                                     const llvm::DataLayout *dl) {
  if (!callee.empty()) {
    const llvm::Value *retSlot = &callee.getEntryBlock();
    if (calleeSummary.pointers().count(retSlot) > 0 ||
        calleeSummary.ptrOffsetToIndex().count(retSlot) > 0 ||
        calleeSummary.allocSizeToIndex().count(retSlot) > 0) {
      return resolveStatePointerValue(calleeSummary, retSlot, oracle, dl,
                                      &callee);
    }
  }
  PointerAbstractValue result = PointerAbstractValue::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const PointerAbstractValue value = resolveStatePointerValue(
        calleeSummary, ret->getReturnValue(), oracle, dl, &callee);
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : PointerAbstractValue::top();
}

ZoneState mergeReturnState(const Transition &t, const ZoneState &callerState,
                           const ZoneState &calleeSummary,
                           const HeapRegionOracle *oracle,
                           const llvm::DataLayout *dl,
                           std::size_t maxRelationalVars) {
  if (callerState.isBottom() || callerState.isInfeasible() ||
      calleeSummary.isBottom() || calleeSummary.isInfeasible())
    return ZoneState(true);

  WorkingZone out(callerState, maxRelationalVars);
  out.ensureClosed();
  if (out.isBottom)
    return ZoneState(true);

  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  for (const auto &kv : calleeSummary.varToIndex()) {
    if (!zone_detail::isFunctionLocalValue(callee, kv.first))
      out.assignInterval(kv.first,
                         ZoneDomain::queryInterval(calleeSummary, kv.first));
  }
  for (const auto &kv : calleeSummary.overflowIntervals()) {
    if (!zone_detail::isFunctionLocalValue(callee, kv.first))
      out.assignInterval(kv.first, kv.second);
  }
  for (const auto &kv : calleeSummary.pointers()) {
    if (!zone_detail::isFunctionLocalValue(callee, kv.first)) {
      const PointerAbstractValue pv = resolveStatePointerValue(
          calleeSummary, kv.first, oracle, dl, callee);
      out.onPtrCopy(kv.first, nullptr, pv);
    }
  }
  out.memory.clear();
  for (const auto &kv : calleeSummary.memory()) {
    if (!zone_detail::isFunctionLocalValue(callee, kv.first) &&
        !kv.second.isTop())
      out.memory[kv.first] = kv.second;
  }

  const symabs_ai::FunctionMemoryFootprint *fp =
      (oracle && callee) ? &oracle->getTransitiveFunctionFootprint(*callee)
                         : nullptr;
  auto isPreservedFromCaller = [&](uint32_t regionId) {
    if (!oracle)
      return false;
    if (caller && oracle->isStrictlyLocalTo(regionId, *caller))
      return true;
    if (callee && oracle->isLocalAllocaOf(regionId, *callee))
      return false;
    if (fp && !fp->modifiesUnknownMemory) {
      const uint32_t canon = oracle->canonicalizeRegionId(regionId);
      return fp->modifiedRegions.count(canon) == 0;
    }
    return false;
  };
  std::set<uint32_t> strictlyLocalRegions;
  if (oracle) {
    for (const auto &kv : callerState.regionMemory().entries()) {
      if (isPreservedFromCaller(kv.first.regionId))
        strictlyLocalRegions.insert(kv.first.regionId);
    }
    for (const auto &kv : callerState.regionMemory().smashedEntries()) {
      if (isPreservedFromCaller(kv.first))
        strictlyLocalRegions.insert(kv.first);
    }
    for (const auto &kv : callerState.pointerRegionMemory().entries()) {
      if (isPreservedFromCaller(kv.first.regionId))
        strictlyLocalRegions.insert(kv.first.regionId);
    }
    for (const auto &kv : callerState.pointerRegionMemory().smashedEntries()) {
      if (isPreservedFromCaller(kv.first))
        strictlyLocalRegions.insert(kv.first);
    }
    for (uint32_t zid : callerState.zeroInitRegions()) {
      if (isPreservedFromCaller(zid))
        strictlyLocalRegions.insert(zid);
    }
  }

  for (const auto &kv : out.regionToIndex) {
    if (!isPreservedFromCaller(kv.first.regionId))
      out.matrix.relaxVarInPlace(kv.second);
  }

  out.regionMemory = calleeSummary.regionMemory();
  out.pointerRegionMemory = calleeSummary.pointerRegionMemory();
  out.zeroInitRegions = calleeSummary.zeroInitRegions();
  if (oracle) {
    auto isPrivateFrameRegion = [&](uint32_t regionId) {
      return (callee && oracle->isLocalAllocaOf(regionId, *callee)) ||
             isPreservedFromCaller(regionId);
    };
    auto isPrivateFrameMemory = [&](const RegionKey &key) {
      return isPrivateFrameRegion(key.regionId);
    };
    out.regionMemory.eraseIf(isPrivateFrameMemory);
    out.pointerRegionMemory.eraseIf(isPrivateFrameMemory);
    for (auto zit = out.zeroInitRegions.begin();
         zit != out.zeroInitRegions.end();) {
      if (isPrivateFrameRegion(*zit))
        zit = out.zeroInitRegions.erase(zit);
      else
        ++zit;
    }
  }
  for (uint32_t regionId : strictlyLocalRegions) {
    out.regionMemory.copyRegionFrom(callerState.regionMemory(), regionId);
    out.pointerRegionMemory.copyRegionFrom(callerState.pointerRegionMemory(),
                                           regionId);
    out.zeroInitRegions.erase(regionId);
    if (callerState.zeroInitRegions().count(regionId))
      out.zeroInitRegions.insert(regionId);
  }
  const auto &calleeFolded = calleeSummary.foldedRecentRegions();
  if (!calleeFolded.empty()) {
    out.foldedRecentRegions.insert(calleeFolded.begin(), calleeFolded.end());
    if (oracle) {
      std::vector<std::pair<uint32_t, uint32_t>> foldPairs;
      foldPairs.reserve(calleeFolded.size());
      for (uint32_t recentId : calleeFolded) {
        if (const RegionMeta *rm = oracle->getRegionMeta(recentId)) {
          if (rm->isRecentInstance && rm->pairedSummaryRegionId != 0)
            foldPairs.emplace_back(recentId, rm->pairedSummaryRegionId);
        }
      }
      if (!foldPairs.empty()) {
        for (auto &kv : out.pointers) {
          for (const auto &fp : foldPairs)
            kv.second.includeRegionId(fp.first, fp.second);
        }
        out.pointerRegionMemory.transformValues(
            [&](PointerAbstractValue &pv) {
              for (const auto &fp : foldPairs)
                pv.includeRegionId(fp.first, fp.second);
            });
      }
    }
  }

  const ZoneMatrix &sumClosed = calleeSummary.closedMatrix();
  std::vector<std::pair<std::size_t, std::size_t>> importedPairs;
  for (const auto &kv : calleeSummary.regionToIndex()) {
    if (oracle && callee && oracle->isLocalAllocaOf(kv.first.regionId, *callee))
      continue;
    if (oracle && caller &&
        oracle->isStrictlyLocalTo(kv.first.regionId, *caller))
      continue;
    if (auto dstIdx = out.ensureRegionVar(kv.first)) {
      out.setIndexInterval(*dstIdx,
                           intervalForZoneMatrixVar(sumClosed, kv.second));
      importedPairs.emplace_back(kv.second, *dstIdx);
    }
  }
  for (const auto &p1 : importedPairs) {
    for (const auto &p2 : importedPairs) {
      if (p1.first == p2.first || p1.second == p2.second)
        continue;
      if (auto c = sumClosed.getExplicitDiff(p1.first, p2.first)) {
        out.matrix.setMinDiff(p1.second, p2.second, *c);
        out.isClosed = false;
      }
    }
  }

  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    if (t.call->getType()->isPointerTy()) {
      const PointerAbstractValue rp =
          returnedPointer(*callee, calleeSummary, oracle, dl);
      out.onPtrCopy(t.call, nullptr, rp);
      if (rp.isDefinitelyNull())
        out.assignConstant(t.call, 0);
      else
        out.forgetVar(t.call);
    } else {
      out.assignInterval(t.call, returnedInterval(*callee, calleeSummary));
    }
  }
  return std::move(out).toState(/*closeAndCheck=*/true);
}

} // namespace

//===----------------------------------------------------------------------===//
// ZoneDomain Public Methods
//===----------------------------------------------------------------------===//

const HeapRegionOracle *ZoneDomain::resolveOracle(const llvm::Module *M) const {
  if (oracle_)
    return oracle_;
  if (!aliasAnalysis_ || !M)
    return nullptr;
  if (!ownedOracle_ || ownedOracleModule_ != M) {
    ownedOracle_ =
        std::make_shared<const HeapRegionOracle>(*M, aliasAnalysis_);
    ownedOracleModule_ = M;
  }
  return ownedOracle_.get();
}

ZoneState ZoneDomain::applyBlockTransfer(llvm::BasicBlock *bb,
                                         const ZoneState &in) const {
  return applyBlockTransfer(bb, in, nullptr, nullptr);
}

ZoneState ZoneDomain::applyBlockTransfer(
    llvm::BasicBlock *bb, const ZoneState &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.isInfeasible())
    return ZoneState(true);
  WorkingZone out(in, maxRelationalVars_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  zone_detail::applyBlockTransferInto(out, bb, segmentStart, stopBefore,
                                      resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/true);
}

ZoneState ZoneDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                          const ZoneState &in) const {
  return applyBlockWiseHavoc(bb, in, nullptr, nullptr);
}

ZoneState ZoneDomain::applyBlockWiseHavoc(
    llvm::BasicBlock *bb, const ZoneState &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.isInfeasible())
    return ZoneState(true);
  WorkingZone out(in, maxRelationalVars_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  zone_detail::applyBlockWiseHavocInto(out, bb, segmentStart, stopBefore,
                                       resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/false);
}

ZoneState ZoneDomain::post(const Transition &t, const ZoneState &in) const {
  if (in.isBottom() || in.isInfeasible())
    return ZoneState(true);
  if (t.kind == TransitionKind::Marker ||
      t.kind == TransitionKind::EnterCall ||
      t.kind == TransitionKind::ReturnSummary)
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;
  WorkingZone out(in, maxRelationalVars_);
  const llvm::Module *M =
      t.source->getParent() ? t.source->getParent()->getParent() : nullptr;
  const HeapRegionOracle *O = resolveOracle(M);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source))
    zone_detail::applyBlockWiseHavocInto(out, t.source, t.segmentStart,
                                         t.stopBefore, O);
  else
    zone_detail::applyBlockTransferInto(out, t.source, t.segmentStart,
                                        t.stopBefore, O);
  zone_detail::refineForTakenEdgeInto(t, out, O, dl);
  zone_detail::applyIncomingPhisInto(t, out, O, dl);
  return std::move(out).toState(/*closeAndCheck=*/true);
}

ZoneState ZoneDomain::backwardPost(const Transition &t,
                                   const ZoneState &preInvariant,
                                   const ZoneState &postState) const {
  return BackwardTransfer<ZoneDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

ZoneState ZoneDomain::postCall(const Transition &t,
                               const ZoneState &callerState) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return projectCallState(t, callerState, O, dl, maxRelationalVars_);
}

ZoneState ZoneDomain::postReturn(const Transition &t,
                                 const ZoneState &callerState,
                                 const ZoneState &calleeSummary) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return mergeReturnState(t, callerState, calleeSummary, O, dl,
                          maxRelationalVars_);
}

ZoneState ZoneDomain::assumeCondition(const ZoneState &in,
                                      const llvm::Value *condition,
                                      bool truthy) const {
  if (in.isBottom() || in.isInfeasible())
    return ZoneState(true);
  WorkingZone out(in, maxRelationalVars_);
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  zone_detail::refineForConditionInto(out, condition, truthy, O, dl);
  return std::move(out).toState(/*closeAndCheck=*/true);
}

Interval ZoneDomain::queryInterval(const ZoneState &state,
                                   const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (const auto constant = zone_detail::getConstant(v))
    return Interval::point(*constant);
  if (state.isBottom())
    return Interval::bottom();
  auto it = state.varToIndex().find(v);
  if (it == state.varToIndex().end()) {
    if (state.isInfeasible())
      return Interval::bottom();
    if (auto ov = state.getOverflowInterval(v))
      return *ov;
    return Interval::top();
  }
  const ZoneMatrix &closed = state.closedMatrix();
  if (closed.isInfeasible())
    return Interval::bottom();
  return intervalForZoneMatrixVar(closed, it->second);
}

Interval ZoneDomain::queryIntervalUnchecked(const ZoneState &state,
                                            const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (const auto constant = zone_detail::getConstant(v))
    return Interval::point(*constant);
  if (state.isBottom())
    return Interval::bottom();
  auto it = state.varToIndex().find(v);
  if (it == state.varToIndex().end()) {
    if (auto ov = state.getOverflowInterval(v))
      return *ov;
    return Interval::top();
  }
  const ZoneMatrix &closed = state.closedMatrix();
  if (closed.isInfeasible())
    return Interval::bottom();
  return intervalForZoneMatrixVar(closed, it->second);
}

std::optional<int64_t> ZoneDomain::queryDiffBound(const ZoneState &state,
                                                  const llvm::Value *v1,
                                                  const llvm::Value *v2) {
  if (!v1 || !v2 || state.isBottom() || state.isInfeasible())
    return std::nullopt;
  if (v1 == v2)
    return int64_t{0};
  auto it1 = state.varToIndex().find(v1);
  auto it2 = state.varToIndex().find(v2);
  if (it1 != state.varToIndex().end() && it2 != state.varToIndex().end()) {
    const ZoneMatrix &closed = state.closedMatrix();
    if (closed.isInfeasible())
      return std::nullopt;
    return closed.getDiff(it2->second, it1->second);
  }
  const Interval iv1 = queryInterval(state, v1);
  const Interval iv2 = queryInterval(state, v2);
  if (iv1.isBottom() || iv2.isBottom())
    return std::nullopt;
  if (iv1.hi && iv2.lo) {
    const __int128 d = static_cast<__int128>(*iv1.hi) - *iv2.lo;
    if (d >= std::numeric_limits<int64_t>::min() &&
        d <= std::numeric_limits<int64_t>::max())
      return static_cast<int64_t>(d);
  }
  return std::nullopt;
}

PointerAbstractValue ZoneDomain::queryPointer(const ZoneState &state,
                                              const llvm::Value *v,
                                              const HeapRegionOracle *oracle) {
  const llvm::Module *M = nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(v)) {
    F = I->getFunction();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(v)) {
    F = Arg->getParent();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalValue>(v)) {
    M = GV->getParent();
  }
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return resolveStatePointerValue(state, v, oracle, dl, F);
}

Interval ZoneDomain::queryPtrRemainingBytes(const ZoneState &state,
                                            const llvm::Value *v,
                                            const HeapRegionOracle *oracle) {
  if (state.isBottom() || state.isInfeasible())
    return Interval::bottom();
  const PointerAbstractValue pv = queryPointer(state, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);

  Interval rem = pv.allocBytes.subtract(pv.offset);
  auto oIt = state.ptrOffsetToIndex().find(v);
  auto aIt = state.allocSizeToIndex().find(v);
  if (oIt != state.ptrOffsetToIndex().end() &&
      aIt != state.allocSizeToIndex().end()) {
    const ZoneMatrix &closed = state.closedMatrix();
    if (closed.isInfeasible())
      return Interval::bottom();
    // remaining = allocSize - ptrOffset
    // max(alloc - off) = getDiff(off, alloc)
    // max(off - alloc) = getDiff(alloc, off)  =>  min(alloc - off) = -max(off - alloc)
    const auto upperAllocMinusOff = closed.getDiff(oIt->second, aIt->second);
    const auto upperOffMinusAlloc = closed.getDiff(aIt->second, oIt->second);
    std::optional<int64_t> minRem;
    if (upperOffMinusAlloc &&
        *upperOffMinusAlloc != std::numeric_limits<int64_t>::min())
      minRem = -(*upperOffMinusAlloc);
    rem = rem.intersect(Interval{minRem, upperAllocMinusOff, false});
  }
  return rem;
}

void ZoneDomain::refineInterval(State &state, const llvm::Value *v,
                                const Interval &iv) {
  if (state.isBottom() || iv.isBottom() || state.isInfeasible()) {
    state = State(true);
    return;
  }
  if (!v || llvm::isa<llvm::Constant>(v) || iv.isTop())
    return;

  if (state.matrix().numVars() + 8 < kMaxZoneVars) {
    auto vIt = state.varToIndex().find(v);
    if (vIt != state.varToIndex().end()) {
      const std::size_t idx = vIt->second;
      if (state.isMatrixClosed() && state.matrix().isSparseClosed()) {
        const auto curLo = state.matrix().rawLo(idx);
        const auto curHi = state.matrix().rawHi(idx);
        const bool loTightened =
            iv.lo.has_value() && (!curLo.first || *iv.lo > curLo.second);
        const bool hiTightened =
            iv.hi.has_value() && (!curHi.first || *iv.hi < curHi.second);
        if (!loTightened && !hiTightened)
          return;
      }
      ZoneState::Storage &s = state.ensureMutable();
      if (!s.isMatrixClosed) {
        if (s.closureCache) {
          s.matrix = *s.closureCache;
          s.closureCache.reset();
        } else {
          s.matrix.strongClosureInPlace();
        }
        s.isMatrixClosed = true;
        if (s.matrix.isInfeasible()) {
          state = State(true);
          return;
        }
      }
      if (s.matrix.isSparseClosed() && !s.matrix.hasBinaryConstraintOnVar(idx)) {
        const auto curLo = s.matrix.rawLo(idx);
        const auto curHi = s.matrix.rawHi(idx);
        std::optional<int64_t> mergedLo = iv.lo;
        if (curLo.first && (!mergedLo || curLo.second > *mergedLo))
          mergedLo = curLo.second;
        std::optional<int64_t> mergedHi = iv.hi;
        if (curHi.first && (!mergedHi || curHi.second < *mergedHi))
          mergedHi = curHi.second;
        if (!s.matrix.setIsolatedUnaryClosed(idx, mergedLo, mergedHi)) {
          state = State(true);
          return;
        }
        s.closureCache.reset();
        s.infeasibleCache.store(0, std::memory_order_relaxed);
        return;
      }
      if (s.matrix.tightenUnaryAndClose(idx, iv.lo, iv.hi) ==
              ZoneMatrix::ClosureUpdate::Bottom ||
          s.matrix.isInfeasible()) {
        state = State(true);
        return;
      }
      s.closureCache.reset();
      s.infeasibleCache.store(0, std::memory_order_relaxed);
      state.compactUnconstrainedVars();
      return;
    }

    Interval combined = iv;
    if (auto ov = state.getOverflowInterval(v)) {
      combined = ov->intersect(iv);
      if (combined.isBottom()) {
        state = State(true);
        return;
      }
    }
    if (combined.isTop())
      return;
    ZoneState::Storage &s = state.ensureMutable();
    if (!s.isMatrixClosed) {
      if (s.closureCache) {
        s.matrix = *s.closureCache;
        s.closureCache.reset();
      } else {
        s.matrix.strongClosureInPlace();
      }
      s.isMatrixClosed = true;
      if (s.matrix.isInfeasible()) {
        state = State(true);
        return;
      }
    }
    const std::size_t newIdx = s.matrix.numVars();
    s.varToIndex[v] = newIdx;
    s.overflowIntervals.erase(v);
    s.matrix.appendVarPreservingClosureInPlace();
    if (!s.matrix.setIsolatedUnaryClosed(newIdx, combined.lo, combined.hi)) {
      state = State(true);
      return;
    }
    s.closureCache.reset();
    s.infeasibleCache.store(0, std::memory_order_relaxed);
    return;
  }

  WorkingZone work(state);
  if (work.isBottom) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  work.tightenInterval(v, iv);
  state = std::move(work).toState();
}

void ZoneDomain::addConstraints(
    State &state, const std::vector<LinearConstraint> &constraints,
    std::size_t maxRelationalVars) {
  WorkingZone work(state, std::max<std::size_t>(1, maxRelationalVars));
  if (work.isBottom) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  zone_detail::addConstraintsInto(work, constraints);
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void ZoneDomain::assignLinear(State &state, const llvm::Value *destination,
                              const LinearExpression &inputExpression,
                              std::size_t maxRelationalVars) {
  WorkingZone work(state, std::max<std::size_t>(1, maxRelationalVars));
  if (work.isBottom) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  zone_detail::assignLinearInto(work, destination, inputExpression);
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void ZoneDomain::preimageAffine(State &post, const llvm::Value *destination,
                                const llvm::Value *source, int sign,
                                int64_t offset) {
  WorkingZone work(post);
  if (work.isBottom) {
    post = State(true);
    return;
  }
  const auto destinationIndex = work.getVarIndex(destination);
  if (!destinationIndex) {
    auto oit = work.overflowIntervals.find(destination);
    if (oit == work.overflowIntervals.end())
      return;
    const Interval dstIv = oit->second;
    work.overflowIntervals.erase(oit);
    const Interval projIv = (sign == 1)
                                ? dstIv.subtract(Interval::point(offset))
                                : Interval::point(offset).subtract(dstIv);
    work.tightenInterval(source, projIv);
    post = std::move(work).toState();
    return;
  }
  const auto sourceIndex = work.ensureVar(source);
  if (!sourceIndex) {
    work.forgetVar(destination);
    post = std::move(work).toState();
    return;
  }
  work.isClosed = false;
  work.ensureClosed();
  if (work.isBottom) {
    post = State(true);
    return;
  }
  const ZoneMatrix before = work.matrix;
  work.matrix.relaxVarInPlace(*destinationIndex);
  if (sign == 1) {
    const auto dstLo = before.getLo(*destinationIndex);
    const auto dstHi = before.getHi(*destinationIndex);
    std::optional<int64_t> projLo, projHi;
    if (dstLo) {
      const __int128 lo128 = static_cast<__int128>(*dstLo) - offset;
      if (lo128 >= std::numeric_limits<int64_t>::min() &&
          lo128 <= std::numeric_limits<int64_t>::max())
        projLo = static_cast<int64_t>(lo128);
    }
    if (dstHi) {
      const __int128 hi128 = static_cast<__int128>(*dstHi) - offset;
      if (hi128 >= std::numeric_limits<int64_t>::min() &&
          hi128 <= std::numeric_limits<int64_t>::max())
        projHi = static_cast<int64_t>(hi128);
    }
    work.matrix.tightenUnaryRaw(*sourceIndex, projLo, projHi);

    // Outgoing edges from dst: v_j - dst <= c  =>  v_j - src <= c + offset
    before.forEachRowEdge(*destinationIndex, [&](std::size_t col, int64_t c) {
      if (col == *destinationIndex || col == *sourceIndex)
        return;
      const __int128 val = static_cast<__int128>(c) + offset;
      if (val <= std::numeric_limits<int64_t>::max()) {
        work.matrix.setMinDiff(
            *sourceIndex, col,
            val < std::numeric_limits<int64_t>::min()
                ? std::numeric_limits<int64_t>::min()
                : static_cast<int64_t>(val));
      }
    });
    // Incoming edges to dst: dst - v_i <= c  =>  src - v_i <= c - offset
    for (std::size_t p : before.preds(*destinationIndex)) {
      if (p == *destinationIndex || p == *sourceIndex)
        continue;
      if (auto c = before.getExplicitDiff(p, *destinationIndex)) {
        const __int128 val = static_cast<__int128>(*c) - offset;
        if (val <= std::numeric_limits<int64_t>::max()) {
          work.matrix.setMinDiff(
              p, *sourceIndex,
              val < std::numeric_limits<int64_t>::min()
                  ? std::numeric_limits<int64_t>::min()
                  : static_cast<int64_t>(val));
        }
      }
    }
  } else {
    // dst = -src + offset: project unary bounds only (`src = offset - dst`).
    const auto dstLo = before.getLo(*destinationIndex);
    const auto dstHi = before.getHi(*destinationIndex);
    std::optional<int64_t> projLo, projHi;
    if (dstHi) {
      const __int128 lo128 = static_cast<__int128>(offset) - *dstHi;
      if (lo128 >= std::numeric_limits<int64_t>::min() &&
          lo128 <= std::numeric_limits<int64_t>::max())
        projLo = static_cast<int64_t>(lo128);
    }
    if (dstLo) {
      const __int128 hi128 = static_cast<__int128>(offset) - *dstLo;
      if (hi128 >= std::numeric_limits<int64_t>::min() &&
          hi128 <= std::numeric_limits<int64_t>::max())
        projHi = static_cast<int64_t>(hi128);
    }
    work.matrix.tightenUnaryRaw(*sourceIndex, projLo, projHi);
  }
  if (destination != source)
    work.varToIndex.erase(destination);
  work.isClosed = false;
  post = std::move(work).toState();
}

std::vector<RegionKey>
ZoneDomain::trackedRegionMemory(const State &state) {
  std::set<RegionKey> keys;
  for (const auto &entry : state.regionMemory().entries())
    keys.insert(entry.first);
  for (const auto &entry : state.regionToIndex())
    keys.insert(entry.first);
  return {keys.begin(), keys.end()};
}

Interval ZoneDomain::queryRegionMemory(const State &state,
                                      const RegionKey &key) {
  if (state.isBottom() || state.isInfeasible())
    return Interval::bottom();
  if (!key.isValid())
    return Interval::top();
  Interval result = state.regionMemory().lookup(key);
  const auto cell = state.regionToIndex().find(key);
  if (cell != state.regionToIndex().end())
    result = result.intersect(
        intervalForZoneMatrixVar(state.closedMatrix(), cell->second));
  return result;
}

void ZoneDomain::refineRegionMemory(State &state, const RegionKey &key,
                                    const Interval &interval) {
  if (!key.isValid() || interval.isTop())
    return;
  WorkingZone work(state);
  if (work.isBottom || interval.isBottom()) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  const Interval refined = work.lookupRegionCell(key).intersect(interval);
  if (refined.isBottom()) {
    state = State(true);
    return;
  }
  work.regionMemory.refineCellWithFn(
      key, refined,
      [](const Interval &a, const Interval &b) { return a.intersect(b); });
  if (auto index = work.ensureRegionVar(key))
    work.tightenMatrixIndexInterval(*index, refined);
  state = std::move(work).toState();
}

namespace {

void copyZoneMatrixVarWithoutEquating(ZoneMatrix &mat, std::size_t dstIdx,
                                      std::size_t srcIdx) {
  const ZoneMatrix before = mat;
  mat.tightenUnaryRaw(dstIdx, before.getLo(srcIdx), before.getHi(srcIdx));
  before.forEachRowEdge(srcIdx, [&](std::size_t col, int64_t c) {
    if (col != srcIdx && col != dstIdx)
      mat.setMinDiff(dstIdx, col, c);
  });
  for (std::size_t pred : before.preds(srcIdx)) {
    if (pred == srcIdx || pred == dstIdx)
      continue;
    if (auto c = before.getExplicitDiff(pred, srcIdx))
      mat.setMinDiff(pred, dstIdx, *c);
  }
}

} // namespace

ZoneState ZoneDomain::forgetVarsImpl(State s, const llvm::Value *const *vars,
                                     std::size_t count) {
  if (s.isBottom() || s.isInfeasible())
    return ZoneState(true);
  if (count == 0)
    return s;

  bool touchesMatrix = false;
  bool touchesAny = false;
  for (std::size_t i = 0; i < count; ++i) {
    const llvm::Value *v = vars[i];
    if (!v)
      continue;
    if (s.varToIndex().count(v) != 0 || s.ptrOffsetToIndex().count(v) != 0 ||
        s.allocSizeToIndex().count(v) != 0) {
      touchesMatrix = true;
      touchesAny = true;
    } else if (s.overflowIntervals().count(v) != 0 ||
               s.pointers().count(v) != 0) {
      touchesAny = true;
    }
  }
  if (!touchesAny)
    return s;

  {
    ZoneState::Storage &st = s.ensureMutable();
    if (touchesMatrix) {
      if (!st.isMatrixClosed) {
        if (st.closureCache) {
          st.matrix = *st.closureCache;
          st.closureCache.reset();
        } else {
          st.matrix.strongClosureInPlace();
        }
        st.isMatrixClosed = true;
      }
      if (st.matrix.isInfeasible())
        return ZoneState(true);
      for (std::size_t i = 0; i < count; ++i) {
        const llvm::Value *v = vars[i];
        if (!v)
          continue;
        st.overflowIntervals.erase(v);
        st.pointers.erase(v);
        if (auto it = st.varToIndex.find(v); it != st.varToIndex.end()) {
          st.matrix.relaxVarInPlace(it->second);
          st.varToIndex.erase(it);
        }
        if (auto it = st.ptrOffsetToIndex.find(v);
            it != st.ptrOffsetToIndex.end()) {
          st.matrix.relaxVarInPlace(it->second);
          st.ptrOffsetToIndex.erase(it);
        }
        if (auto it = st.allocSizeToIndex.find(v);
            it != st.allocSizeToIndex.end()) {
          st.matrix.relaxVarInPlace(it->second);
          st.allocSizeToIndex.erase(it);
        }
      }
      st.closureCache.reset();
      st.infeasibleCache.store(0, std::memory_order_relaxed);
    } else {
      for (std::size_t i = 0; i < count; ++i) {
        const llvm::Value *v = vars[i];
        if (!v)
          continue;
        st.overflowIntervals.erase(v);
        st.pointers.erase(v);
      }
    }
  }
  if (touchesMatrix)
    s.compactUnconstrainedVars();
  return s;
}

ZoneState ZoneDomain::forget(State s, const llvm::Value *v) const {
  return forgetVarsImpl(std::move(s), &v, v ? 1 : 0);
}

ZoneState
ZoneDomain::forget(State s,
                   const std::vector<const llvm::Value *> &vars) const {
  return forgetVarsImpl(std::move(s), vars.data(), vars.size());
}

ZoneState
ZoneDomain::project(State s, const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom() || s.isInfeasible())
    return ZoneState(true);
  std::vector<const llvm::Value *> drop;
  auto collect = [&](const auto &m) {
    for (const auto &kv : m) {
      if (kv.first && !llvm::isa<llvm::Constant>(kv.first) &&
          keep.count(kv.first) == 0)
        drop.push_back(kv.first);
    }
  };
  collect(s.varToIndex());
  collect(s.overflowIntervals());
  collect(s.ptrOffsetToIndex());
  collect(s.allocSizeToIndex());
  collect(s.pointers());
  return forget(std::move(s), drop);
}

ZoneState ZoneDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || s.isInfeasible())
    return ZoneState(true);
  if (names.empty())
    return s;

  struct SavedRenameSrc {
    const llvm::Value *dst = nullptr;
    std::optional<std::size_t> varIdx;
    std::optional<Interval> overflow;
    std::optional<std::size_t> ptrOffIdx;
    std::optional<std::size_t> allocIdx;
    std::optional<PointerAbstractValue> ptrVal;
  };
  std::vector<SavedRenameSrc> saved;
  saved.reserve(names.size());
  bool touchesMatrix = false;
  bool touchesAny = false;
  {
    const ZoneState::Storage &cur = *s.storage_;
    for (const auto &entry : names) {
      const llvm::Value *src = entry.first;
      const llvm::Value *dst = entry.second;
      SavedRenameSrc item;
      item.dst = dst;
      bool hasSrc = false;
      if (auto it = cur.varToIndex.find(src); it != cur.varToIndex.end()) {
        item.varIdx = it->second;
        touchesMatrix = true;
        hasSrc = true;
      } else if (auto oit = cur.overflowIntervals.find(src);
                 oit != cur.overflowIntervals.end()) {
        item.overflow = oit->second;
        hasSrc = true;
      }
      if (auto it = cur.ptrOffsetToIndex.find(src);
          it != cur.ptrOffsetToIndex.end()) {
        item.ptrOffIdx = it->second;
        touchesMatrix = true;
        hasSrc = true;
      }
      if (auto it = cur.allocSizeToIndex.find(src);
          it != cur.allocSizeToIndex.end()) {
        item.allocIdx = it->second;
        touchesMatrix = true;
        hasSrc = true;
      }
      if (auto it = cur.pointers.find(src); it != cur.pointers.end()) {
        item.ptrVal = it->second;
        hasSrc = true;
      }
      if (hasSrc) {
        touchesAny = true;
        saved.push_back(std::move(item));
      }
      if (!names.count(dst)) {
        if (cur.varToIndex.count(dst) != 0 ||
            cur.ptrOffsetToIndex.count(dst) != 0 ||
            cur.allocSizeToIndex.count(dst) != 0) {
          touchesMatrix = true;
          touchesAny = true;
        } else if (cur.overflowIntervals.count(dst) != 0 ||
                   cur.pointers.count(dst) != 0) {
          touchesAny = true;
        }
      }
    }
  }
  if (!touchesAny)
    return s;

  {
    ZoneState::Storage &st = s.ensureMutable();
    if (touchesMatrix) {
      if (!st.isMatrixClosed) {
        if (st.closureCache) {
          st.matrix = *st.closureCache;
          st.closureCache.reset();
        } else {
          st.matrix.strongClosureInPlace();
        }
        st.isMatrixClosed = true;
      }
      if (st.matrix.isInfeasible())
        return ZoneState(true);
      st.closureCache.reset();
      st.infeasibleCache.store(0, std::memory_order_relaxed);
    }

    for (const auto &entry : names) {
      const llvm::Value *src = entry.first;
      const llvm::Value *dst = entry.second;
      if (!names.count(dst)) {
        if (touchesMatrix) {
          if (auto it = st.varToIndex.find(dst); it != st.varToIndex.end()) {
            st.matrix.relaxVarInPlace(it->second);
            st.varToIndex.erase(it);
          }
          if (auto it = st.ptrOffsetToIndex.find(dst);
              it != st.ptrOffsetToIndex.end()) {
            st.matrix.relaxVarInPlace(it->second);
            st.ptrOffsetToIndex.erase(it);
          }
          if (auto it = st.allocSizeToIndex.find(dst);
              it != st.allocSizeToIndex.end()) {
            st.matrix.relaxVarInPlace(it->second);
            st.allocSizeToIndex.erase(it);
          }
        }
        st.overflowIntervals.erase(dst);
        st.pointers.erase(dst);
      }
      if (touchesMatrix) {
        st.varToIndex.erase(src);
        st.ptrOffsetToIndex.erase(src);
        st.allocSizeToIndex.erase(src);
      }
      st.overflowIntervals.erase(src);
      st.pointers.erase(src);
    }

    for (const auto &item : saved) {
      if (item.varIdx) {
        st.varToIndex[item.dst] = *item.varIdx;
        st.overflowIntervals.erase(item.dst);
      } else if (item.overflow) {
        st.overflowIntervals[item.dst] = *item.overflow;
      }
      if (item.ptrOffIdx)
        st.ptrOffsetToIndex[item.dst] = *item.ptrOffIdx;
      if (item.allocIdx)
        st.allocSizeToIndex[item.dst] = *item.allocIdx;
      if (item.ptrVal)
        st.pointers[item.dst] = *item.ptrVal;
    }
  }

  if (touchesMatrix)
    s.compactUnconstrainedVars();
  return s;
}

ZoneState ZoneDomain::expand(State s, const llvm::Value *var,
                             const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || s.isInfeasible())
    return ZoneState(true);
  if (var == newVar)
    return s;

  s = forget(std::move(s), newVar);
  if (auto pv = s.getPointer(var))
    s.setPointer(newVar, *pv);

  const bool hasScalar =
      s.varToIndex().count(var) != 0 || s.overflowIntervals().count(var) != 0;
  const bool hasPtrOff = s.ptrOffsetToIndex().count(var) != 0;
  const bool hasAlloc = s.allocSizeToIndex().count(var) != 0;
  if (!hasScalar && !hasPtrOff && !hasAlloc)
    return s;

  WorkingZone work(s, maxRelationalVars_);
  if (work.isBottom)
    return ZoneState(true);
  work.compactIfNearCapacity(2);
  if (work.isBottom)
    return ZoneState(true);

  if (hasScalar) {
    if (auto srcIdx = work.getVarIndex(var)) {
      if (auto dstIdx = work.ensureVar(newVar)) {
        work.ensureClosed();
        if (!work.isBottom) {
          copyZoneMatrixVarWithoutEquating(work.matrix, *dstIdx, *srcIdx);
          work.isClosed = false;
        }
      } else {
        work.tightenInterval(newVar,
                             intervalForZoneMatrixVar(work.matrix, *srcIdx));
      }
    } else if (auto oit = work.overflowIntervals.find(var);
               oit != work.overflowIntervals.end()) {
      work.tightenInterval(newVar, oit->second);
    }
  }
  if (!work.isBottom && hasPtrOff) {
    if (auto srcIdx = work.getPtrOffsetIndex(var)) {
      if (auto dstIdx = work.ensurePtrOffsetVar(newVar)) {
        work.ensureClosed();
        if (!work.isBottom) {
          copyZoneMatrixVarWithoutEquating(work.matrix, *dstIdx, *srcIdx);
          work.isClosed = false;
        }
      }
    }
  }
  if (!work.isBottom && hasAlloc) {
    if (auto srcIdx = work.getAllocSizeIndex(var)) {
      if (auto dstIdx = work.ensureAllocSizeVar(newVar)) {
        work.ensureClosed();
        if (!work.isBottom) {
          copyZoneMatrixVarWithoutEquating(work.matrix, *dstIdx, *srcIdx);
          work.isClosed = false;
        }
      }
    }
  }
  return std::move(work).toState(/*closeAndCheck=*/true);
}

ZoneState ZoneDomain::minimize(State s) const {
  if (s.isBottom() || s.isInfeasible())
    return ZoneState(true);
  {
    ZoneState::Storage &st = s.ensureMutable();
    if (!st.isMatrixClosed) {
      if (st.closureCache) {
        st.matrix = *st.closureCache;
        st.closureCache.reset();
      } else {
        st.matrix.strongClosureInPlace();
      }
      st.isMatrixClosed = true;
    }
    if (st.matrix.isInfeasible())
      return ZoneState(true);
    st.closureCache.reset();
    st.infeasibleCache.store(0, std::memory_order_relaxed);
    domain_transform::pruneExplicitTop(
        st.overflowIntervals, [](const Interval &iv) { return iv.isTop(); });
    domain_transform::pruneExplicitTop(
        st.memory, [](const Interval &iv) { return iv.isTop(); });
    domain_transform::pruneExplicitTop(
        st.pointers, [](const PointerAbstractValue &pv) { return pv.isTop(); });
  }
  s.compactUnconstrainedVars();
  if (!s.isBottom())
    s.ensureMutable().matrix.shrinkToFit();
  return s;
}

} // namespace plasma
} // namespace lotus
