//===-- Verification/Sifa/Domain/Numeric/OctagonState.cpp -----------------===//
//
// Out-of-line implementations for OctagonState lattice, projection, and print.
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/Numeric/OctagonDomain.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <limits>
#include <string>

namespace lotus {
namespace sifa {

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
  isBottom_ = true;
  isMatrixClosed_ = false;
  varToIndex_.clear();
  regionToIndex_.clear();
  ptrOffsetToIndex_.clear();
  allocSizeToIndex_.clear();
  matrix_ = OctagonMatrix();
  overflowIntervals_.clear();
  memory_.clear();
  regionMemory_.clear();
  pointers_.clear();
  pointerRegionMemory_.clear();
  zeroInitRegions_.clear();
  foldedRecentRegions_.clear();
  closureCache_ = std::nullopt;
}

OctagonState OctagonState::join(const OctagonState &other) const {
  const bool b1 = isBottom_ || hasNegativeSelfLoop();
  const bool b2 = other.isBottom_ || other.hasNegativeSelfLoop();
  if (b1 && b2)
    return OctagonState(true);
  if (b1)
    return other;
  if (b2)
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

  // Join overflow intervals (including cross-boundary varToIndex <-> overflow).
  for (const auto &kv : overflowIntervals_) {
    if (out.varToIndex_.count(kv.first) != 0)
      continue;
    auto oit = other.overflowIntervals_.find(kv.first);
    if (oit != other.overflowIntervals_.end()) {
      out.setOverflowInterval(kv.first, kv.second.join(oit->second));
    } else {
      auto vit = other.varToIndex_.find(kv.first);
      if (vit != other.varToIndex_.end()) {
        out.setOverflowInterval(
            kv.first, kv.second.join(intervalFromMatrixVar(c2, vit->second)));
      }
    }
  }
  for (const auto &kv : other.overflowIntervals_) {
    if (out.varToIndex_.count(kv.first) != 0 ||
        overflowIntervals_.count(kv.first) != 0)
      continue;
    auto vit = varToIndex_.find(kv.first);
    if (vit != varToIndex_.end()) {
      out.setOverflowInterval(
          kv.first, intervalFromMatrixVar(c1, vit->second).join(kv.second));
    }
  }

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
  out.foldedRecentRegions_ = foldedRecentRegions_;
  out.foldedRecentRegions_.insert(other.foldedRecentRegions_.begin(),
                                  other.foldedRecentRegions_.end());
  return out;
}

OctagonState OctagonState::widen(const OctagonState &other) const {
  const bool b1 = isBottom_ || hasNegativeSelfLoop();
  const bool b2 = other.isBottom_ || other.hasNegativeSelfLoop();
  if (b1 && b2)
    return OctagonState(true);
  if (b1)
    return other;
  if (b2)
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

  for (const auto &kv : overflowIntervals_) {
    if (out.varToIndex_.count(kv.first) != 0)
      continue;
    auto oit = other.overflowIntervals_.find(kv.first);
    if (oit != other.overflowIntervals_.end()) {
      out.setOverflowInterval(kv.first, kv.second.widen(oit->second));
    } else {
      auto vit = other.varToIndex_.find(kv.first);
      if (vit != other.varToIndex_.end()) {
        out.setOverflowInterval(
            kv.first,
            kv.second.widen(intervalFromMatrixVar(otherClosed, vit->second)));
      }
    }
  }
  for (const auto &kv : other.overflowIntervals_) {
    if (out.varToIndex_.count(kv.first) != 0 ||
        overflowIntervals_.count(kv.first) != 0)
      continue;
    auto vit = varToIndex_.find(kv.first);
    if (vit != varToIndex_.end()) {
      // Query unclosed LHS unary entries to preserve widening termination.
      out.setOverflowInterval(
          kv.first, intervalFromMatrixVar(matrix_, vit->second).widen(kv.second));
    }
  }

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
  out.foldedRecentRegions_ = foldedRecentRegions_;
  out.foldedRecentRegions_.insert(other.foldedRecentRegions_.begin(),
                                  other.foldedRecentRegions_.end());
  return out;
}

OctagonState OctagonState::widenWithThresholds(const OctagonState &other,
                    const std::vector<int64_t> &thresholds) const {
  if (thresholds.empty())
    return widen(other);
  const bool b1 = isBottom_ || hasNegativeSelfLoop();
  const bool b2 = other.isBottom_ || other.hasNegativeSelfLoop();
  if (b1 && b2)
    return OctagonState(true);
  if (b1)
    return other;
  if (b2)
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

  for (const auto &kv : overflowIntervals_) {
    if (out.varToIndex_.count(kv.first) != 0)
      continue;
    auto oit = other.overflowIntervals_.find(kv.first);
    if (oit != other.overflowIntervals_.end()) {
      out.setOverflowInterval(
          kv.first, kv.second.widenWithThresholds(oit->second, thresholds));
    } else {
      auto vit = other.varToIndex_.find(kv.first);
      if (vit != other.varToIndex_.end()) {
        out.setOverflowInterval(
            kv.first,
            kv.second.widenWithThresholds(
                intervalFromMatrixVar(otherClosed, vit->second), thresholds));
      }
    }
  }
  for (const auto &kv : other.overflowIntervals_) {
    if (out.varToIndex_.count(kv.first) != 0 ||
        overflowIntervals_.count(kv.first) != 0)
      continue;
    auto vit = varToIndex_.find(kv.first);
    if (vit != varToIndex_.end()) {
      out.setOverflowInterval(
          kv.first,
          intervalFromMatrixVar(matrix_, vit->second)
              .widenWithThresholds(kv.second, thresholds));
    }
  }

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
  out.foldedRecentRegions_ = foldedRecentRegions_;
  out.foldedRecentRegions_.insert(other.foldedRecentRegions_.begin(),
                                  other.foldedRecentRegions_.end());
  return out;
}

OctagonState OctagonState::narrow(const OctagonState &other) const {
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

  auto mergeOverflowVar = [&](const llvm::Value *v) -> bool {
    auto itA = overflowIntervals_.find(v);
    Interval ivA = (itA != overflowIntervals_.end()) ? itA->second
                                                     : Interval::top();
    if (itA == overflowIntervals_.end()) {
      auto vit = varToIndex_.find(v);
      if (vit != varToIndex_.end())
        ivA = intervalFromMatrixVar(c1, vit->second);
    }
    auto itB = other.overflowIntervals_.find(v);
    Interval ivB = (itB != other.overflowIntervals_.end()) ? itB->second
                                                           : Interval::top();
    if (itB == other.overflowIntervals_.end()) {
      auto vit = other.varToIndex_.find(v);
      if (vit != other.varToIndex_.end())
        ivB = intervalFromMatrixVar(c2, vit->second);
    }
    Interval n = ivA.narrow(ivB);
    if (n.isBottom())
      return false;
    auto outIt = out.varToIndex_.find(v);
    if (outIt != out.varToIndex_.end()) {
      const std::size_t r = outIt->second;
      if (n.hi) {
        if (auto upper = outwardBoundState(2 * static_cast<__int128>(*n.hi)))
          out.matrix_.setMin(2 * r + 1, 2 * r, *upper);
      }
      if (n.lo) {
        if (auto lower = outwardBoundState(-2 * static_cast<__int128>(*n.lo)))
          out.matrix_.setMin(2 * r, 2 * r + 1, *lower);
      }
      out.invalidateClosureCache();
    } else if (!n.isTop()) {
      out.overflowIntervals_[v] = n;
    }
    return true;
  };
  for (const auto &kv : overflowIntervals_) {
    if (!mergeOverflowVar(kv.first))
      return OctagonState(true);
  }
  for (const auto &kv : other.overflowIntervals_) {
    if (overflowIntervals_.count(kv.first) == 0) {
      if (!mergeOverflowVar(kv.first))
        return OctagonState(true);
    }
  }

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
  out.foldedRecentRegions_ = foldedRecentRegions_;
  out.foldedRecentRegions_.insert(other.foldedRecentRegions_.begin(),
                                  other.foldedRecentRegions_.end());
  return out;
}

OctagonState OctagonState::narrowWithThresholds(
    const OctagonState &other, const std::vector<int64_t> &thresholds) const {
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
  OctagonMatrix narrowedMat = OctagonMatrix::fusedNarrowWithThresholds(
      c1, c2, unionPairs, keptPositions, thresholds);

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

  auto mergeOverflowVar = [&](const llvm::Value *v) -> bool {
    auto itA = overflowIntervals_.find(v);
    Interval ivA = (itA != overflowIntervals_.end()) ? itA->second
                                                     : Interval::top();
    if (itA == overflowIntervals_.end()) {
      auto vit = varToIndex_.find(v);
      if (vit != varToIndex_.end())
        ivA = intervalFromMatrixVar(c1, vit->second);
    }
    auto itB = other.overflowIntervals_.find(v);
    Interval ivB = (itB != other.overflowIntervals_.end()) ? itB->second
                                                           : Interval::top();
    if (itB == other.overflowIntervals_.end()) {
      auto vit = other.varToIndex_.find(v);
      if (vit != other.varToIndex_.end())
        ivB = intervalFromMatrixVar(c2, vit->second);
    }
    Interval n = ivA.narrowWithThresholds(ivB, thresholds);
    if (n.isBottom())
      return false;
    auto outIt = out.varToIndex_.find(v);
    if (outIt != out.varToIndex_.end()) {
      const std::size_t r = outIt->second;
      if (n.hi) {
        if (auto upper = outwardBoundState(2 * static_cast<__int128>(*n.hi)))
          out.matrix_.setMin(2 * r + 1, 2 * r, *upper);
      }
      if (n.lo) {
        if (auto lower = outwardBoundState(-2 * static_cast<__int128>(*n.lo)))
          out.matrix_.setMin(2 * r, 2 * r + 1, *lower);
      }
      out.invalidateClosureCache();
    } else if (!n.isTop()) {
      out.overflowIntervals_[v] = n;
    }
    return true;
  };
  for (const auto &kv : overflowIntervals_) {
    if (!mergeOverflowVar(kv.first))
      return OctagonState(true);
  }
  for (const auto &kv : other.overflowIntervals_) {
    if (overflowIntervals_.count(kv.first) == 0) {
      if (!mergeOverflowVar(kv.first))
        return OctagonState(true);
    }
  }

  if (out.hasNegativeSelfLoop())
    return OctagonState(true);

  for (const auto &kv : memory_) {
    auto oit = other.memory_.find(kv.first);
    Interval iv = (oit != other.memory_.end())
                      ? kv.second.narrowWithThresholds(oit->second, thresholds)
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
  out.regionMemory_.narrowWithFn(
      other.regionMemory_, [&](const Interval &a, const Interval &b) {
        Interval n = a.narrowWithThresholds(b, thresholds);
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
        PointerAbstractValue n = narrowPointerWithThresholds(a, b, thresholds);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return OctagonState(true);
  for (const auto &kv : pointers_) {
    auto oit = other.pointers_.find(kv.first);
    PointerAbstractValue pv =
        (oit != other.pointers_.end())
            ? narrowPointerWithThresholds(kv.second, oit->second, thresholds)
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
  out.foldedRecentRegions_ = foldedRecentRegions_;
  out.foldedRecentRegions_.insert(other.foldedRecentRegions_.begin(),
                                  other.foldedRecentRegions_.end());
  return out;
}

OctagonState OctagonState::narrowDescending(const OctagonState &other) const {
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
      OctagonMatrix::fusedNarrowDescending(c1, c2, unionPairs, keptPositions);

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

  auto mergeOverflowVar = [&](const llvm::Value *v) -> bool {
    auto itA = overflowIntervals_.find(v);
    Interval ivA =
        (itA != overflowIntervals_.end()) ? itA->second : Interval::top();
    if (itA == overflowIntervals_.end()) {
      auto vit = varToIndex_.find(v);
      if (vit != varToIndex_.end())
        ivA = intervalFromMatrixVar(c1, vit->second);
    }
    auto itB = other.overflowIntervals_.find(v);
    Interval ivB =
        (itB != other.overflowIntervals_.end()) ? itB->second : Interval::top();
    if (itB == other.overflowIntervals_.end()) {
      auto vit = other.varToIndex_.find(v);
      if (vit != other.varToIndex_.end())
        ivB = intervalFromMatrixVar(c2, vit->second);
    }
    Interval n = ivA.narrowDescending(ivB);
    if (n.isBottom())
      return false;
    auto outIt = out.varToIndex_.find(v);
    if (outIt != out.varToIndex_.end()) {
      const std::size_t r = outIt->second;
      if (n.hi && !out.matrix_.get(2 * r + 1, 2 * r).has_value()) {
        if (auto upper = outwardBoundState(2 * static_cast<__int128>(*n.hi)))
          out.matrix_.setMin(2 * r + 1, 2 * r, *upper);
      }
      if (n.lo && !out.matrix_.get(2 * r, 2 * r + 1).has_value()) {
        if (auto lower = outwardBoundState(-2 * static_cast<__int128>(*n.lo)))
          out.matrix_.setMin(2 * r, 2 * r + 1, *lower);
      }
      out.invalidateClosureCache();
    } else if (!n.isTop()) {
      out.overflowIntervals_[v] = n;
    }
    return true;
  };
  for (const auto &kv : overflowIntervals_) {
    if (!mergeOverflowVar(kv.first))
      return OctagonState(true);
  }
  for (const auto &kv : other.overflowIntervals_) {
    if (overflowIntervals_.count(kv.first) == 0) {
      if (!mergeOverflowVar(kv.first))
        return OctagonState(true);
    }
  }

  if (out.hasNegativeSelfLoop())
    return OctagonState(true);

  for (const auto &kv : memory_) {
    auto oit = other.memory_.find(kv.first);
    Interval iv = (oit != other.memory_.end())
                      ? kv.second.narrowDescending(oit->second)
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
  out.regionMemory_.narrowWithFn(
      other.regionMemory_, [&](const Interval &a, const Interval &b) {
        Interval n = a.narrowDescending(b);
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
        PointerAbstractValue n = narrowDescendingPointer(a, b);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return OctagonState(true);
  for (const auto &kv : pointers_) {
    auto oit = other.pointers_.find(kv.first);
    PointerAbstractValue pv =
        (oit != other.pointers_.end())
            ? narrowDescendingPointer(kv.second, oit->second)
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
  out.foldedRecentRegions_ = foldedRecentRegions_;
  out.foldedRecentRegions_.insert(other.foldedRecentRegions_.begin(),
                                  other.foldedRecentRegions_.end());
  return out;
}

bool OctagonState::isContainedIn(const OctagonState &b) const {
  if (isBottom_ || hasNegativeSelfLoop())
    return true;
  if (b.isBottom_ || b.hasNegativeSelfLoop())
    return false;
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
  mapTable(b.varToIndex_, varToIndex_);
  for (const auto &kv : b.varToIndex_) {
    if (kv.second < bNumVars)
      bVarForIdx[kv.second] = kv.first;
  }
  mapTable(b.regionToIndex_, regionToIndex_);
  mapTable(b.ptrOffsetToIndex_, ptrOffsetToIndex_);
  mapTable(b.allocSizeToIndex_, allocSizeToIndex_);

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
      auto it = overflowIntervals_.find(bVarForIdx[bVar]);
      if (it == overflowIntervals_.end())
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

  bool contained = true;
  bClosed.forEachExplicitEntry(
      [&](std::size_t rowB, std::size_t colB, int64_t cb) {
        if (!contained)
          return;
        if (rowB == colB && cb >= 0)
          return;
        const std::size_t v1 = rowB / 2;
        const std::size_t v2 = colB / 2;
        if (!bPresent[v1] || !bPresent[v2])
          return;
        if (bIdxToA[v1] && bIdxToA[v2]) {
          auto ca = aClosed.get(2 * (*bIdxToA[v1]) + (rowB & 1),
                                2 * (*bIdxToA[v2]) + (colB & 1));
          if (!ca || *ca > cb)
            contained = false;
          return;
        }
        // Cross-boundary check against overflowIntervals_.
        if (v1 == v2 && rowB != colB) {
          auto ua = aUnaryBound(v1, static_cast<int>(rowB & 1));
          if (!ua || *ua > static_cast<__int128>(cb))
            contained = false;
          return;
        }
        if (v1 != v2) {
          auto u1 = aUnaryBound(v1, static_cast<int>(rowB & 1));
          auto u2 = aUnaryBound(v2, static_cast<int>((colB ^ 1) & 1));
          if (!u1 || !u2 ||
              floorHalf128State(*u1) + floorHalf128State(*u2) >
                  static_cast<__int128>(cb))
            contained = false;
          return;
        }
        contained = false;
      });
  if (!contained)
    return false;
  for (const auto &kv : b.overflowIntervals_) {
    Interval ia = Interval::top();
    auto oit = overflowIntervals_.find(kv.first);
    if (oit != overflowIntervals_.end()) {
      ia = oit->second;
    } else {
      auto vit = varToIndex_.find(kv.first);
      if (vit != varToIndex_.end())
        ia = intervalFromMatrixVar(aClosed, vit->second);
    }
    if (!IntervalDomain::intervalLeq(ia, kv.second))
      return false;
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
  for (uint32_t f : foldedRecentRegions_) {
    if (b.foldedRecentRegions_.count(f) == 0)
      return false;
  }
  return true;
}

bool OctagonState::operator==(const OctagonState &o) const {
  const bool b1 = isBottom_ || hasNegativeSelfLoop();
  const bool b2 = o.isBottom_ || o.hasNegativeSelfLoop();
  if (b1 != b2)
    return false;
  if (b1)
    return true;
  return isContainedIn(o) && o.isContainedIn(*this);
}

std::vector<std::vector<const llvm::Value *>>
OctagonState::connectedVariablePacks() const {
  std::vector<std::vector<const llvm::Value *>> packs;
  if (isBottom_ || hasNegativeSelfLoop())
    return packs;
  const std::size_t totalVars = matrix_.numVars();
  std::vector<const llvm::Value *> idxToVar(totalVars, nullptr);
  for (const auto &kv : varToIndex_) {
    if (kv.second < totalVars)
      idxToVar[kv.second] = kv.first;
  }
  for (const auto &comp : matrix_.connectedComponents()) {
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
  if (isMatrixClosed_) {
    return matrix_;
  }
  if (!closureCache_) {
    closureCache_ = matrix_.strongClosure();
  }
  return *closureCache_;
}

bool OctagonState::hasNegativeSelfLoop() const {
  if (matrix_.dim() == 0)
    return false;
  if (isMatrixClosed_)
    return matrix_.hasNegativeSelfLoop();
  if (!closureCache_ && !matrix_.hasAnyNegativeEntry())
    return false;
  return closedMatrix().hasNegativeSelfLoop();
}

void OctagonState::compactUnconstrainedVars() {
  if (isBottom_ || hasNegativeSelfLoop()) {
    canonicalizeBottom();
    return;
  }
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

bool OctagonState::tightenEdge(std::size_t row, std::size_t col, int64_t bound) {
  if (isBottom_)
    return false;
  if (!isMatrixClosed_) {
    if (closureCache_) {
      matrix_ = std::move(*closureCache_);
      closureCache_ = std::nullopt;
    } else {
      matrix_.strongClosureInPlace();
    }
    isMatrixClosed_ = true;
  }
  const auto update = matrix_.tightenAndClose(row, col, bound);
  if (matrix_.hasNegativeSelfLoop()) {
    canonicalizeBottom();
    return true;
  }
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
  if (isBottom_ || hasNegativeSelfLoop()) {
    out << "  (bottom)\n";
    return;
  }
  out << "  variables: " << varToIndex_.size();
  if (!overflowIntervals_.empty())
    out << ", overflow intervals: " << overflowIntervals_.size();
  if (!regionToIndex_.empty())
    out << ", promoted regions: " << regionToIndex_.size();
  if (!pointers_.empty() || !ptrOffsetToIndex_.empty())
    out << ", pointers: "
        << std::max(pointers_.size(), ptrOffsetToIndex_.size());
  const std::size_t regCount =
      memory_.size() + regionMemory_.size() + pointerRegionMemory_.size();
  if (regCount > 0)
    out << ", memory regions: " << regCount;
  out << "\n";
}

} // namespace sifa
} // namespace lotus
