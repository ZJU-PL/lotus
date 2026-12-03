//===-- Verification/Plasma/Domain/Numeric/OctagonState.cpp -----------------===//
//
// Out-of-line implementations for OctagonState lattice, projection, and print.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <limits>
#include <string>

namespace lotus {
namespace plasma {

namespace {

int64_t floorHalf64State(int64_t x) {
  return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
}

__int128 floorHalf128State(__int128 x) {
  return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
}

std::optional<int64_t> outwardBoundState(__int128 bound) {
  if (bound > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return bound < std::numeric_limits<int64_t>::min()
             ? std::numeric_limits<int64_t>::min()
             : static_cast<int64_t>(bound);
}

Interval intervalFromMatrixVar(const OctagonMatrix &m, std::size_t idx) {
  std::optional<int64_t> lo, hi;
  if (auto l = m.get(2 * idx, 2 * idx + 1))
    lo = -floorHalf64State(*l);
  if (auto h = m.get(2 * idx + 1, 2 * idx))
    hi = floorHalf64State(*h);
  if (lo && hi && *lo > *hi)
    return Interval::bottom();
  return Interval{lo, hi, false};
}

PointerAbstractValue
narrowPointerWithThresholds(const PointerAbstractValue &a,
                            const PointerAbstractValue &b,
                            const std::vector<int64_t> &thresholds) {
  if (a.isBottom() || b.isBottom())
    return PointerAbstractValue::bottom();
  PointerAbstractValue res = a.narrow(b);
  if (res.isBottom() || res.isDefinitelyNull())
    return res;
  res.offset = a.offset.narrowWithThresholds(b.offset, thresholds);
  res.allocBytes = a.allocBytes.narrowWithThresholds(b.allocBytes, thresholds);
  if (res.offset.isBottom() || res.allocBytes.isBottom())
    return res.mayBeNull ? PointerAbstractValue::nullPtr()
                         : PointerAbstractValue::bottom();
  return res;
}

PointerAbstractValue narrowDescendingPointer(const PointerAbstractValue &a,
                                             const PointerAbstractValue &b) {
  if (a.isBottom() || b.isBottom())
    return PointerAbstractValue::bottom();
  PointerAbstractValue res = a.narrow(b);
  if (res.isBottom() || res.isDefinitelyNull())
    return res;
  res.offset = a.offset.narrowDescending(b.offset);
  res.allocBytes = a.allocBytes.narrowDescending(b.allocBytes);
  if (res.offset.isBottom() || res.allocBytes.isBottom())
    return res.mayBeNull ? PointerAbstractValue::nullPtr()
                         : PointerAbstractValue::bottom();
  return res;
}

} // namespace

void OctagonState::canonicalizeBottom() {
  storage_ = sharedBottomStorage();
}

OctagonState OctagonState::join(const OctagonState &other) const {
  const bool b1 = isBottom() || hasNegativeSelfLoop();
  const bool b2 = other.isBottom() || other.hasNegativeSelfLoop();
  if (b1 && b2)
    return OctagonState(true);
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

  const OctagonMatrix &c1 = closedMatrix();
  const OctagonMatrix &c2 = other.closedMatrix();
  std::vector<std::size_t> keptPositions;
  OctagonMatrix joinedMat =
      OctagonMatrix::fusedJoin(c1, c2, sharedPairs, keptPositions);

  auto out = std::make_shared<Storage>(false, joinedMat.isSparseClosed());
  if (joinedMat.isSparseClosed())
    out->negLoopCache.store(0, std::memory_order_relaxed);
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
  // Join overflow intervals (including cross-boundary varToIndex <-> overflow).
  for (const auto &kv : s1.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0)
      continue;
    auto oit = s2.overflowIntervals.find(kv.first);
    if (oit != s2.overflowIntervals.end()) {
      setOv(kv.first, kv.second.join(oit->second));
    } else {
      auto vit = s2.varToIndex.find(kv.first);
      if (vit != s2.varToIndex.end())
        setOv(kv.first, kv.second.join(intervalFromMatrixVar(c2, vit->second)));
    }
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0 ||
        s1.overflowIntervals.count(kv.first) != 0)
      continue;
    auto vit = s1.varToIndex.find(kv.first);
    if (vit != s1.varToIndex.end())
      setOv(kv.first, intervalFromMatrixVar(c1, vit->second).join(kv.second));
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

OctagonState OctagonState::widen(const OctagonState &other) const {
  const bool b1 = isBottom() || hasNegativeSelfLoop();
  const bool b2 = other.isBottom() || other.hasNegativeSelfLoop();
  if (b1 && b2)
    return OctagonState(true);
  if (b1)
    return other;
  if (b2)
    return *this;
  if (storage_.get() == other.storage_.get())
    return *this;

  const Storage &s1 = *storage_;
  const Storage &s2 = *other.storage_;
  const OctagonMatrix &otherClosed = other.closedMatrix();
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

  // Keep LHS unclosed per Miné's octagon widening to ensure termination.
  std::vector<std::size_t> keptPositions;
  OctagonMatrix widenedMat = OctagonMatrix::fusedWiden(
      s1.matrix, otherClosed, sharedPairs, keptPositions);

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

  auto setOv = [&](const llvm::Value *v, const Interval &iv) {
    if (!iv.isTop())
      out->overflowIntervals[v] = iv;
  };
  for (const auto &kv : s1.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0)
      continue;
    auto oit = s2.overflowIntervals.find(kv.first);
    if (oit != s2.overflowIntervals.end()) {
      setOv(kv.first, kv.second.widen(oit->second));
    } else {
      auto vit = s2.varToIndex.find(kv.first);
      if (vit != s2.varToIndex.end()) {
        setOv(kv.first,
              kv.second.widen(intervalFromMatrixVar(otherClosed, vit->second)));
      }
    }
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0 ||
        s1.overflowIntervals.count(kv.first) != 0)
      continue;
    auto vit = s1.varToIndex.find(kv.first);
    if (vit != s1.varToIndex.end()) {
      // Query unclosed LHS unary entries to preserve widening termination.
      setOv(kv.first,
            intervalFromMatrixVar(s1.matrix, vit->second).widen(kv.second));
    }
  }

  for (const auto &kv : s1.memory) {
    auto it = s2.memory.find(kv.first);
    if (it == s2.memory.end())
      continue;
    Interval w = kv.second.widen(it->second);
    if (!w.isTop())
      out->memory[kv.first] = std::move(w);
  }
  out->regionMemory = s1.regionMemory;
  out->regionMemory.widenWith(s2.regionMemory);
  out->pointerRegionMemory = s1.pointerRegionMemory;
  out->pointerRegionMemory.widenWith(s2.pointerRegionMemory);
  for (const auto &kv : s2.pointers) {
    auto it = s1.pointers.find(kv.first);
    if (it == s1.pointers.end())
      continue;
    PointerAbstractValue w = it->second.widen(kv.second);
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

OctagonState OctagonState::widenWithThresholds(const OctagonState &other,
                    const std::vector<int64_t> &thresholds) const {
  if (thresholds.empty())
    return widen(other);
  const bool b1 = isBottom() || hasNegativeSelfLoop();
  const bool b2 = other.isBottom() || other.hasNegativeSelfLoop();
  if (b1 && b2)
    return OctagonState(true);
  if (b1)
    return other;
  if (b2)
    return *this;
  if (storage_.get() == other.storage_.get())
    return *this;

  const Storage &s1 = *storage_;
  const Storage &s2 = *other.storage_;
  const OctagonMatrix &otherClosed = other.closedMatrix();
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
  OctagonMatrix widenedMat = OctagonMatrix::fusedWidenWithThresholds(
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

  auto setOv = [&](const llvm::Value *v, const Interval &iv) {
    if (!iv.isTop())
      out->overflowIntervals[v] = iv;
  };
  for (const auto &kv : s1.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0)
      continue;
    auto oit = s2.overflowIntervals.find(kv.first);
    if (oit != s2.overflowIntervals.end()) {
      setOv(kv.first, kv.second.widenWithThresholds(oit->second, thresholds));
    } else {
      auto vit = s2.varToIndex.find(kv.first);
      if (vit != s2.varToIndex.end()) {
        setOv(kv.first,
              kv.second.widenWithThresholds(
                  intervalFromMatrixVar(otherClosed, vit->second), thresholds));
      }
    }
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (out->varToIndex.count(kv.first) != 0 ||
        s1.overflowIntervals.count(kv.first) != 0)
      continue;
    auto vit = s1.varToIndex.find(kv.first);
    if (vit != s1.varToIndex.end()) {
      setOv(kv.first,
            intervalFromMatrixVar(s1.matrix, vit->second)
                .widenWithThresholds(kv.second, thresholds));
    }
  }

  for (const auto &kv : s1.memory) {
    auto it = s2.memory.find(kv.first);
    if (it == s2.memory.end())
      continue;
    Interval w = kv.second.widenWithThresholds(it->second, thresholds);
    if (!w.isTop())
      out->memory[kv.first] = std::move(w);
  }
  out->regionMemory = s1.regionMemory;
  out->regionMemory.widenWithFn(s2.regionMemory,
                                [&](const Interval &a, const Interval &b) {
                                  return a.widenWithThresholds(b, thresholds);
                                });
  out->pointerRegionMemory = s1.pointerRegionMemory;
  out->pointerRegionMemory.widenWithFn(
      s2.pointerRegionMemory,
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        return a.widenWithThresholds(b, thresholds);
      });
  for (const auto &kv : s2.pointers) {
    auto it = s1.pointers.find(kv.first);
    if (it == s1.pointers.end())
      continue;
    PointerAbstractValue w =
        it->second.widenWithThresholds(kv.second, thresholds);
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

OctagonState OctagonState::narrow(const OctagonState &other) const {
  if (isBottom() || hasNegativeSelfLoop() || other.isBottom() ||
      other.hasNegativeSelfLoop())
    return OctagonState(true);
  if (storage_.get() == other.storage_.get())
    return *this;

  const Storage &s1 = *storage_;
  const Storage &s2 = *other.storage_;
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
  collectUnion(s1.varToIndex, s2.varToIndex, unionVars);
  collectUnion(s1.regionToIndex, s2.regionToIndex, unionRegs);
  collectUnion(s1.ptrOffsetToIndex, s2.ptrOffsetToIndex, unionPtrOffs);
  collectUnion(s1.allocSizeToIndex, s2.allocSizeToIndex, unionAllocSizes);

  const OctagonMatrix &c1 = closedMatrix();
  const OctagonMatrix &c2 = other.closedMatrix();
  std::vector<std::size_t> keptPositions;
  OctagonMatrix narrowedMat =
      OctagonMatrix::fusedNarrow(c1, c2, unionPairs, keptPositions);

  auto out = std::make_shared<Storage>();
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

  auto mergeOverflowVar = [&](const llvm::Value *v) -> bool {
    auto itA = s1.overflowIntervals.find(v);
    Interval ivA = (itA != s1.overflowIntervals.end()) ? itA->second
                                                       : Interval::top();
    if (itA == s1.overflowIntervals.end()) {
      auto vit = s1.varToIndex.find(v);
      if (vit != s1.varToIndex.end())
        ivA = intervalFromMatrixVar(c1, vit->second);
    }
    auto itB = s2.overflowIntervals.find(v);
    Interval ivB = (itB != s2.overflowIntervals.end()) ? itB->second
                                                       : Interval::top();
    if (itB == s2.overflowIntervals.end()) {
      auto vit = s2.varToIndex.find(v);
      if (vit != s2.varToIndex.end())
        ivB = intervalFromMatrixVar(c2, vit->second);
    }
    Interval n = ivA.narrow(ivB);
    if (n.isBottom())
      return false;
    auto outIt = out->varToIndex.find(v);
    if (outIt != out->varToIndex.end()) {
      const std::size_t r = outIt->second;
      if (n.hi) {
        if (auto upper = outwardBoundState(2 * static_cast<__int128>(*n.hi)))
          out->matrix.setMin(2 * r + 1, 2 * r, *upper);
      }
      if (n.lo) {
        if (auto lower = outwardBoundState(-2 * static_cast<__int128>(*n.lo)))
          out->matrix.setMin(2 * r, 2 * r + 1, *lower);
      }
      out->isMatrixClosed = false;
      out->closureCache.reset();
      out->negLoopCache.store(-1, std::memory_order_relaxed);
    } else if (!n.isTop()) {
      out->overflowIntervals[v] = n;
    }
    return true;
  };
  for (const auto &kv : s1.overflowIntervals) {
    if (!mergeOverflowVar(kv.first))
      return OctagonState(true);
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (s1.overflowIntervals.count(kv.first) == 0) {
      if (!mergeOverflowVar(kv.first))
        return OctagonState(true);
    }
  }

  OctagonState res = fromStorage(std::move(out));
  if (res.hasNegativeSelfLoop())
    return OctagonState(true);

  Storage &rout = res.ensureMutable();
  for (const auto &kv : s1.memory) {
    auto oit = s2.memory.find(kv.first);
    Interval iv = (oit != s2.memory.end()) ? kv.second.narrow(oit->second)
                                           : kv.second;
    if (iv.isBottom())
      return OctagonState(true);
    if (!iv.isTop())
      rout.memory[kv.first] = std::move(iv);
  }
  for (const auto &kv : s2.memory) {
    if (s1.memory.count(kv.first) == 0 && !kv.second.isTop())
      rout.memory[kv.first] = kv.second;
  }
  bool hitBottom = false;
  rout.regionMemory = s1.regionMemory;
  rout.regionMemory.narrowWithFn(s2.regionMemory,
                                 [&](const Interval &a, const Interval &b) {
                                   Interval n = a.narrow(b);
                                   if (n.isBottom())
                                     hitBottom = true;
                                   return n;
                                 });
  if (hitBottom)
    return OctagonState(true);
  rout.pointerRegionMemory = s1.pointerRegionMemory;
  rout.pointerRegionMemory.narrowWithFn(
      s2.pointerRegionMemory,
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        PointerAbstractValue n = a.narrow(b);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return OctagonState(true);
  for (const auto &kv : s1.pointers) {
    auto oit = s2.pointers.find(kv.first);
    PointerAbstractValue pv = (oit != s2.pointers.end())
                                  ? kv.second.narrow(oit->second)
                                  : kv.second;
    if (pv.isBottom())
      return OctagonState(true);
    if (!pv.isTop())
      rout.pointers[kv.first] = std::move(pv);
  }
  for (const auto &kv : s2.pointers) {
    if (s1.pointers.count(kv.first) == 0 && !kv.second.isTop())
      rout.pointers[kv.first] = kv.second;
  }
  rout.zeroInitRegions = s1.zeroInitRegions;
  rout.zeroInitRegions.insert(s2.zeroInitRegions.begin(),
                              s2.zeroInitRegions.end());
  rout.foldedRecentRegions = s1.foldedRecentRegions;
  rout.foldedRecentRegions.insert(s2.foldedRecentRegions.begin(),
                                  s2.foldedRecentRegions.end());
  return res;
}

OctagonState OctagonState::narrowWithThresholds(
    const OctagonState &other, const std::vector<int64_t> &thresholds) const {
  if (isBottom() || hasNegativeSelfLoop() || other.isBottom() ||
      other.hasNegativeSelfLoop())
    return OctagonState(true);
  if (storage_.get() == other.storage_.get())
    return *this;

  const Storage &s1 = *storage_;
  const Storage &s2 = *other.storage_;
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
  collectUnion(s1.varToIndex, s2.varToIndex, unionVars);
  collectUnion(s1.regionToIndex, s2.regionToIndex, unionRegs);
  collectUnion(s1.ptrOffsetToIndex, s2.ptrOffsetToIndex, unionPtrOffs);
  collectUnion(s1.allocSizeToIndex, s2.allocSizeToIndex, unionAllocSizes);

  const OctagonMatrix &c1 = closedMatrix();
  const OctagonMatrix &c2 = other.closedMatrix();
  std::vector<std::size_t> keptPositions;
  OctagonMatrix narrowedMat = OctagonMatrix::fusedNarrowWithThresholds(
      c1, c2, unionPairs, keptPositions, thresholds);

  auto out = std::make_shared<Storage>();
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

  auto mergeOverflowVar = [&](const llvm::Value *v) -> bool {
    auto itA = s1.overflowIntervals.find(v);
    Interval ivA = (itA != s1.overflowIntervals.end()) ? itA->second
                                                       : Interval::top();
    if (itA == s1.overflowIntervals.end()) {
      auto vit = s1.varToIndex.find(v);
      if (vit != s1.varToIndex.end())
        ivA = intervalFromMatrixVar(c1, vit->second);
    }
    auto itB = s2.overflowIntervals.find(v);
    Interval ivB = (itB != s2.overflowIntervals.end()) ? itB->second
                                                       : Interval::top();
    if (itB == s2.overflowIntervals.end()) {
      auto vit = s2.varToIndex.find(v);
      if (vit != s2.varToIndex.end())
        ivB = intervalFromMatrixVar(c2, vit->second);
    }
    Interval n = ivA.narrowWithThresholds(ivB, thresholds);
    if (n.isBottom())
      return false;
    auto outIt = out->varToIndex.find(v);
    if (outIt != out->varToIndex.end()) {
      const std::size_t r = outIt->second;
      if (n.hi) {
        if (auto upper = outwardBoundState(2 * static_cast<__int128>(*n.hi)))
          out->matrix.setMin(2 * r + 1, 2 * r, *upper);
      }
      if (n.lo) {
        if (auto lower = outwardBoundState(-2 * static_cast<__int128>(*n.lo)))
          out->matrix.setMin(2 * r, 2 * r + 1, *lower);
      }
      out->isMatrixClosed = false;
      out->closureCache.reset();
      out->negLoopCache.store(-1, std::memory_order_relaxed);
    } else if (!n.isTop()) {
      out->overflowIntervals[v] = n;
    }
    return true;
  };
  for (const auto &kv : s1.overflowIntervals) {
    if (!mergeOverflowVar(kv.first))
      return OctagonState(true);
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (s1.overflowIntervals.count(kv.first) == 0) {
      if (!mergeOverflowVar(kv.first))
        return OctagonState(true);
    }
  }

  OctagonState res = fromStorage(std::move(out));
  if (res.hasNegativeSelfLoop())
    return OctagonState(true);

  Storage &rout = res.ensureMutable();
  for (const auto &kv : s1.memory) {
    auto oit = s2.memory.find(kv.first);
    Interval iv = (oit != s2.memory.end())
                      ? kv.second.narrowWithThresholds(oit->second, thresholds)
                      : kv.second;
    if (iv.isBottom())
      return OctagonState(true);
    if (!iv.isTop())
      rout.memory[kv.first] = std::move(iv);
  }
  for (const auto &kv : s2.memory) {
    if (s1.memory.count(kv.first) == 0 && !kv.second.isTop())
      rout.memory[kv.first] = kv.second;
  }
  bool hitBottom = false;
  rout.regionMemory = s1.regionMemory;
  rout.regionMemory.narrowWithFn(
      s2.regionMemory, [&](const Interval &a, const Interval &b) {
        Interval n = a.narrowWithThresholds(b, thresholds);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return OctagonState(true);
  rout.pointerRegionMemory = s1.pointerRegionMemory;
  rout.pointerRegionMemory.narrowWithFn(
      s2.pointerRegionMemory,
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        PointerAbstractValue n = narrowPointerWithThresholds(a, b, thresholds);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return OctagonState(true);
  for (const auto &kv : s1.pointers) {
    auto oit = s2.pointers.find(kv.first);
    PointerAbstractValue pv =
        (oit != s2.pointers.end())
            ? narrowPointerWithThresholds(kv.second, oit->second, thresholds)
            : kv.second;
    if (pv.isBottom())
      return OctagonState(true);
    if (!pv.isTop())
      rout.pointers[kv.first] = std::move(pv);
  }
  for (const auto &kv : s2.pointers) {
    if (s1.pointers.count(kv.first) == 0 && !kv.second.isTop())
      rout.pointers[kv.first] = kv.second;
  }
  rout.zeroInitRegions = s1.zeroInitRegions;
  rout.zeroInitRegions.insert(s2.zeroInitRegions.begin(),
                              s2.zeroInitRegions.end());
  rout.foldedRecentRegions = s1.foldedRecentRegions;
  rout.foldedRecentRegions.insert(s2.foldedRecentRegions.begin(),
                                  s2.foldedRecentRegions.end());
  return res;
}

OctagonState OctagonState::narrowDescending(const OctagonState &other) const {
  if (isBottom() || hasNegativeSelfLoop() || other.isBottom() ||
      other.hasNegativeSelfLoop())
    return OctagonState(true);
  if (storage_.get() == other.storage_.get())
    return *this;

  const Storage &s1 = *storage_;
  const Storage &s2 = *other.storage_;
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
  collectUnion(s1.varToIndex, s2.varToIndex, unionVars);
  collectUnion(s1.regionToIndex, s2.regionToIndex, unionRegs);
  collectUnion(s1.ptrOffsetToIndex, s2.ptrOffsetToIndex, unionPtrOffs);
  collectUnion(s1.allocSizeToIndex, s2.allocSizeToIndex, unionAllocSizes);

  const OctagonMatrix &c1 = closedMatrix();
  const OctagonMatrix &c2 = other.closedMatrix();
  std::vector<std::size_t> keptPositions;
  OctagonMatrix narrowedMat =
      OctagonMatrix::fusedNarrowDescending(c1, c2, unionPairs, keptPositions);

  auto out = std::make_shared<Storage>();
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

  auto mergeOverflowVar = [&](const llvm::Value *v) -> bool {
    auto itA = s1.overflowIntervals.find(v);
    Interval ivA =
        (itA != s1.overflowIntervals.end()) ? itA->second : Interval::top();
    if (itA == s1.overflowIntervals.end()) {
      auto vit = s1.varToIndex.find(v);
      if (vit != s1.varToIndex.end())
        ivA = intervalFromMatrixVar(c1, vit->second);
    }
    auto itB = s2.overflowIntervals.find(v);
    Interval ivB =
        (itB != s2.overflowIntervals.end()) ? itB->second : Interval::top();
    if (itB == s2.overflowIntervals.end()) {
      auto vit = s2.varToIndex.find(v);
      if (vit != s2.varToIndex.end())
        ivB = intervalFromMatrixVar(c2, vit->second);
    }
    Interval n = ivA.narrowDescending(ivB);
    if (n.isBottom())
      return false;
    auto outIt = out->varToIndex.find(v);
    if (outIt != out->varToIndex.end()) {
      const std::size_t r = outIt->second;
      if (n.hi && !out->matrix.get(2 * r + 1, 2 * r).has_value()) {
        if (auto upper = outwardBoundState(2 * static_cast<__int128>(*n.hi)))
          out->matrix.setMin(2 * r + 1, 2 * r, *upper);
      }
      if (n.lo && !out->matrix.get(2 * r, 2 * r + 1).has_value()) {
        if (auto lower = outwardBoundState(-2 * static_cast<__int128>(*n.lo)))
          out->matrix.setMin(2 * r, 2 * r + 1, *lower);
      }
      out->isMatrixClosed = false;
      out->closureCache.reset();
      out->negLoopCache.store(-1, std::memory_order_relaxed);
    } else if (!n.isTop()) {
      out->overflowIntervals[v] = n;
    }
    return true;
  };
  for (const auto &kv : s1.overflowIntervals) {
    if (!mergeOverflowVar(kv.first))
      return OctagonState(true);
  }
  for (const auto &kv : s2.overflowIntervals) {
    if (s1.overflowIntervals.count(kv.first) == 0) {
      if (!mergeOverflowVar(kv.first))
        return OctagonState(true);
    }
  }

  OctagonState res = fromStorage(std::move(out));
  if (res.hasNegativeSelfLoop())
    return OctagonState(true);

  Storage &rout = res.ensureMutable();
  for (const auto &kv : s1.memory) {
    auto oit = s2.memory.find(kv.first);
    Interval iv = (oit != s2.memory.end())
                      ? kv.second.narrowDescending(oit->second)
                      : kv.second;
    if (iv.isBottom())
      return OctagonState(true);
    if (!iv.isTop())
      rout.memory[kv.first] = std::move(iv);
  }
  for (const auto &kv : s2.memory) {
    if (s1.memory.count(kv.first) == 0 && !kv.second.isTop())
      rout.memory[kv.first] = kv.second;
  }
  bool hitBottom = false;
  rout.regionMemory = s1.regionMemory;
  rout.regionMemory.narrowWithFn(
      s2.regionMemory, [&](const Interval &a, const Interval &b) {
        Interval n = a.narrowDescending(b);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return OctagonState(true);
  rout.pointerRegionMemory = s1.pointerRegionMemory;
  rout.pointerRegionMemory.narrowWithFn(
      s2.pointerRegionMemory,
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        PointerAbstractValue n = narrowDescendingPointer(a, b);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return OctagonState(true);
  for (const auto &kv : s1.pointers) {
    auto oit = s2.pointers.find(kv.first);
    PointerAbstractValue pv =
        (oit != s2.pointers.end())
            ? narrowDescendingPointer(kv.second, oit->second)
            : kv.second;
    if (pv.isBottom())
      return OctagonState(true);
    if (!pv.isTop())
      rout.pointers[kv.first] = std::move(pv);
  }
  for (const auto &kv : s2.pointers) {
    if (s1.pointers.count(kv.first) == 0 && !kv.second.isTop())
      rout.pointers[kv.first] = kv.second;
  }
  rout.zeroInitRegions = s1.zeroInitRegions;
  rout.zeroInitRegions.insert(s2.zeroInitRegions.begin(),
                              s2.zeroInitRegions.end());
  rout.foldedRecentRegions = s1.foldedRecentRegions;
  rout.foldedRecentRegions.insert(s2.foldedRecentRegions.begin(),
                                  s2.foldedRecentRegions.end());
  return res;
}

bool OctagonState::isContainedIn(const OctagonState &b) const {
  if (isBottom() || hasNegativeSelfLoop())
    return true;
  if (b.isBottom() || b.hasNegativeSelfLoop())
    return false;
  if (storage_.get() == b.storage_.get())
    return true;

  const Storage &s1 = *storage_;
  const Storage &s2 = *b.storage_;
  const OctagonMatrix &aClosed = closedMatrix();
  const OctagonMatrix &bClosed = b.closedMatrix();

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

  auto aUnaryBound = [&](std::size_t bVar,
                         int sign) -> std::optional<__int128> {
    if (bIdxToA[bVar]) {
      auto u = aClosed.get(2 * (*bIdxToA[bVar]) + sign,
                           2 * (*bIdxToA[bVar]) + (sign ^ 1));
      if (!u)
        return std::nullopt;
      return static_cast<__int128>(*u);
    }
    if (bVarForIdx[bVar] != nullptr) {
      auto it = s1.overflowIntervals.find(bVarForIdx[bVar]);
      if (it == s1.overflowIntervals.end())
        return std::nullopt;
      if (sign == 1) {
        if (it->second.hi)
          return static_cast<__int128>(2) * (*it->second.hi);
      } else {
        if (it->second.lo)
          return static_cast<__int128>(-2) * (*it->second.lo);
      }
    }
    return std::nullopt;
  };

  bool contained = bClosed.forEachExplicitEntryWhile(
      [&](std::size_t rowB, std::size_t colB, int64_t cb) {
        if (rowB == colB && cb >= 0)
          return true;
        const std::size_t v1 = rowB / 2;
        const std::size_t v2 = colB / 2;
        if (!bPresent[v1] || !bPresent[v2])
          return true;
        if (bIdxToA[v1] && bIdxToA[v2]) {
          auto ca = aClosed.get(2 * (*bIdxToA[v1]) + (rowB & 1),
                                2 * (*bIdxToA[v2]) + (colB & 1));
          return ca && *ca <= cb;
        }
        // Cross-boundary check against overflowIntervals_.
        if (v1 == v2 && rowB != colB) {
          auto ua = aUnaryBound(v1, static_cast<int>(rowB & 1));
          return ua && *ua <= static_cast<__int128>(cb);
        }
        if (v1 != v2) {
          auto u1 = aUnaryBound(v1, static_cast<int>(rowB & 1));
          auto u2 = aUnaryBound(v2, static_cast<int>((colB ^ 1) & 1));
          return u1 && u2 &&
                 floorHalf128State(*u1) + floorHalf128State(*u2) <=
                     static_cast<__int128>(cb);
        }
        return false;
      });
  if (!contained)
    return false;
  for (const auto &kv : s2.overflowIntervals) {
    Interval ia = Interval::top();
    auto oit = s1.overflowIntervals.find(kv.first);
    if (oit != s1.overflowIntervals.end()) {
      ia = oit->second;
    } else {
      auto vit = s1.varToIndex.find(kv.first);
      if (vit != s1.varToIndex.end())
        ia = intervalFromMatrixVar(aClosed, vit->second);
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

bool OctagonState::operator==(const OctagonState &o) const {
  if (storage_.get() == o.storage_.get())
    return true;
  const bool b1 = isBottom() || hasNegativeSelfLoop();
  const bool b2 = o.isBottom() || o.hasNegativeSelfLoop();
  if (b1 != b2)
    return false;
  if (b1)
    return true;
  return isContainedIn(o) && o.isContainedIn(*this);
}

std::vector<std::vector<const llvm::Value *>>
OctagonState::connectedVariablePacks() const {
  std::vector<std::vector<const llvm::Value *>> packs;
  if (isBottom() || hasNegativeSelfLoop())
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

const OctagonMatrix &OctagonState::closedMatrix() const {
  if (storage_->isMatrixClosed)
    return storage_->matrix;
  if (!storage_->closureCache) {
    storage_->closureCache =
        std::make_shared<const OctagonMatrix>(storage_->matrix.strongClosure());
  }
  return *storage_->closureCache;
}

bool OctagonState::hasNegativeSelfLoop() const {
  const int8_t cached =
      storage_->negLoopCache.load(std::memory_order_relaxed);
  if (cached >= 0)
    return cached != 0;
  bool neg = false;
  if (storage_->isBottom) {
    neg = true;
  } else if (storage_->matrix.dim() == 0) {
    neg = false;
  } else if (storage_->isMatrixClosed) {
    neg = storage_->matrix.hasNegativeSelfLoop();
  } else if (!storage_->closureCache &&
             !storage_->matrix.hasAnyNegativeEntry()) {
    neg = false;
  } else {
    neg = closedMatrix().hasNegativeSelfLoop();
  }
  storage_->negLoopCache.store(neg ? 1 : 0, std::memory_order_relaxed);
  return neg;
}

void OctagonState::compactUnconstrainedVars() {
  if (isBottom() || hasNegativeSelfLoop()) {
    canonicalizeBottom();
    return;
  }
  const std::size_t totalVars = storage_->matrix.numVars();
  if (totalVars == 0)
    return;
  // Projection and parallel renaming can leave holes in the index maps.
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
        storage_->matrix.hasAnyConstraintOnVar(i))
      keptOldIndices.push_back(i);
  }
  if (keptOldIndices.size() == totalVars)
    return;

  Storage &s = ensureMutable();
  std::vector<std::size_t> copy(2 * keptOldIndices.size(), s.matrix.dim());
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
  s.matrix = s.matrix.rearrange(copy);
  s.varToIndex = std::move(nextVarMap);
  s.regionToIndex = std::move(nextRegMap);
  s.ptrOffsetToIndex = std::move(nextPtrOffMap);
  s.allocSizeToIndex = std::move(nextAllocSizeMap);
  if (s.closureCache)
    s.closureCache =
        std::make_shared<const OctagonMatrix>(s.closureCache->rearrange(copy));
}

bool OctagonState::tightenEdge(std::size_t row, std::size_t col, int64_t bound) {
  if (isBottom())
    return false;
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
  const auto update = s.matrix.tightenAndClose(row, col, bound);
  if (s.matrix.hasNegativeSelfLoop()) {
    canonicalizeBottom();
    return true;
  }
  s.negLoopCache.store(0, std::memory_order_relaxed);
  return update != OctagonMatrix::ClosureUpdate::Unchanged;
}

OctagonMatrix OctagonState::expandAndRearrange(const OctagonMatrix &m,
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

void OctagonState::print(llvm::raw_ostream &out) const {
  if (isBottom() || hasNegativeSelfLoop()) {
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

} // namespace plasma
} // namespace lotus
