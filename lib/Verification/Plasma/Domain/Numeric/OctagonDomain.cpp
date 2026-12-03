//===-- Verification/Plasma/Domain/OctagonDomain.cpp ------------------------===//
//
// Instruction-level block transfer for Plasma Octagon domain.
// Applies sound over-approximating transfer: copy/constant/affine assignments
// update octagon constraints; non-linear ops and memory havoc the result.
// When alias analysis is set, Load/Store use region-based memory (IKOS/CLAM
// style).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

// #include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemory.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>

using namespace lotus::plasma;

namespace {

constexpr std::size_t kMaxOctagonVars = OctagonDomain::kDefaultMaxRelationalVars;

std::optional<int64_t> getConstant(const llvm::Value *V);
bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *v);
int64_t floorDiv(int64_t numerator, int64_t denominator);
Interval intervalForClosedVar(const OctagonMatrix &closed, std::size_t idx);
struct WorkingOctagon;
void setIndexInterval(WorkingOctagon &w, std::size_t r,
                      const Interval &interval);
void tightenWorkingInterval(WorkingOctagon &w, const llvm::Value *value,
                            const Interval &interval);

struct WorkingOctagon {
  bool isBottom = false;
  bool isClosed = false;
  std::size_t maxRelationalVars = kMaxOctagonVars;
  std::unordered_map<const llvm::Value *, std::size_t> varToIndex;
  std::map<RegionKey, std::size_t> regionToIndex;
  std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex;
  std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex;
  OctagonMatrix matrix;
  std::unordered_map<const llvm::Value *, Interval> overflowIntervals;
  std::unordered_map<const llvm::Value *, Interval> memory;
  OctagonState::RegionMap regionMemory;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers;
  OctagonState::PointerRegionMap pointerRegionMemory;
  std::set<uint32_t> zeroInitRegions;
  std::set<uint32_t> foldedRecentRegions;

  explicit WorkingOctagon(const OctagonState &s,
                          std::size_t maxVars = kMaxOctagonVars)
      : isBottom(s.isBottom() || s.hasNegativeSelfLoop()), isClosed(!isBottom),
        maxRelationalVars(maxVars), varToIndex(s.varToIndex()),
        regionToIndex(s.regionToIndex()),
        ptrOffsetToIndex(s.ptrOffsetToIndex()),
        allocSizeToIndex(s.allocSizeToIndex()),
        matrix(isBottom ? OctagonMatrix() : s.closedMatrix()),
        overflowIntervals(s.overflowIntervals()), memory(s.memory()),
        regionMemory(s.regionMemory()), pointers(s.pointers()),
        pointerRegionMemory(s.pointerRegionMemory()),
        zeroInitRegions(s.zeroInitRegions()),
        foldedRecentRegions(s.foldedRecentRegions()) {}

  std::size_t totalMatrixVars() const {
    return varToIndex.size() + regionToIndex.size() + ptrOffsetToIndex.size() +
           allocSizeToIndex.size();
  }

  void ensureClosed() {
    if (isBottom || isClosed)
      return;
    if (matrix.dim() == 0) {
      isClosed = true;
      return;
    }
    matrix.strongClosureInPlace();
    isClosed = true;
    if (matrix.hasNegativeSelfLoop())
      isBottom = true;
  }

  /// Compact unconstrained / unmapped matrix slots. When demoteIsolatedUnary
  /// is true (only triggered near capacity), losslessly moves scalar variables
  /// that carry no binary relational constraints into overflowIntervals so
  /// relational slots remain available for coupled variables.
  /// Call ONLY at safe boundaries where no raw matrix indices are held live.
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
        const Interval iv = intervalForClosedVar(matrix, i);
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
    std::vector<std::size_t> copy(2 * keptOldIndices.size(), matrix.dim());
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
    matrix = matrix.rearrange(copy);
    varToIndex = std::move(nextVarMap);
    regionToIndex = std::move(nextRegMap);
    ptrOffsetToIndex = std::move(nextPtrOffMap);
    allocSizeToIndex = std::move(nextAllocSizeMap);
  }

  void compactIfNearCapacity(std::size_t headroom = 8) {
    if (isBottom || matrix.numVars() + headroom < maxRelationalVars)
      return;
    compactUnconstrained(/*demoteIsolatedUnary=*/false);
    if (!isBottom && matrix.numVars() + headroom >= maxRelationalVars)
      compactUnconstrained(/*demoteIsolatedUnary=*/true);
  }

  /// Preserve closure when adding an individual constraint to a closed state.
  /// An open matrix may contain a batch of assignments or imported relations;
  /// keep accumulating those until its next query requests full closure.
  void tightenConstraint(std::size_t row, std::size_t col, int64_t bound) {
    if (isBottom)
      return;
    if (isClosed) {
      matrix.tightenAndClose(row, col, bound);
      isBottom = matrix.hasNegativeSelfLoop();
      return;
    }
    matrix.setMin(row, col, bound);
    matrix.setMin(col ^ 1, row ^ 1, bound);
  }

  void relaxVarEnsuringClosure(std::size_t idx) {
    if (isBottom || !matrix.hasAnyConstraintOnVar(idx))
      return;
    if (!isClosed && matrix.hasAnyNegativeEntry()) {
      ensureClosed();
      if (isBottom)
        return;
    }
    matrix.relaxVarInPlace(idx);
  }

  OctagonState toState(bool closeAndCheck = true) && {
    if (isBottom)
      return OctagonState(true);
    if (closeAndCheck) {
      ensureClosed();
      if (isBottom)
        return OctagonState(true);
    }
    auto out = std::make_shared<OctagonState::Storage>(false, isClosed);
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
    OctagonState state = OctagonState::fromStorage(std::move(out));
    state.compactUnconstrainedVars();
    return state;
  }
};

std::optional<std::size_t> ensureVar(WorkingOctagon &w, const llvm::Value *v) {
  if (!v || llvm::isa<llvm::Constant>(v))
    return std::nullopt;
  auto it = w.varToIndex.find(v);
  if (it != w.varToIndex.end())
    return it->second;
  const std::size_t n = w.matrix.numVars();
  if (n >= w.maxRelationalVars)
    return std::nullopt;
  w.varToIndex[v] = n;
  if (w.isClosed)
    w.matrix.appendVarPreservingClosureInPlace();
  else
    w.matrix.appendVarInPlace();
  auto oit = w.overflowIntervals.find(v);
  if (oit != w.overflowIntervals.end()) {
    const Interval prev = oit->second;
    w.overflowIntervals.erase(oit);
    setIndexInterval(w, n, prev);
  }
  return n;
}

std::optional<std::size_t> ensureRegionVar(WorkingOctagon &w,
                                           const RegionKey &k) {
  if (!k.isSingletonScalar())
    return std::nullopt;
  auto it = w.regionToIndex.find(k);
  if (it != w.regionToIndex.end())
    return it->second;
  const std::size_t n = w.matrix.numVars();
  // Reserve headroom for scalar / pointer / alloc-size variables while
  // scaling proportionally when maxRelationalVars is configured higher.
  const std::size_t regionCap =
      std::max<std::size_t>(1, (w.maxRelationalVars * 3) / 4);
  if (n >= regionCap)
    return std::nullopt;
  w.regionToIndex[k] = n;
  if (w.isClosed)
    w.matrix.appendVarPreservingClosureInPlace();
  else
    w.matrix.appendVarInPlace();
  return n;
}

std::optional<std::size_t> ensurePtrOffsetVar(WorkingOctagon &w,
                                              const llvm::Value *v) {
  if (!v || llvm::isa<llvm::Constant>(v))
    return std::nullopt;
  auto it = w.ptrOffsetToIndex.find(v);
  if (it != w.ptrOffsetToIndex.end())
    return it->second;
  const std::size_t n = w.matrix.numVars();
  if (n >= w.maxRelationalVars)
    return std::nullopt;
  w.ptrOffsetToIndex[v] = n;
  if (w.isClosed)
    w.matrix.appendVarPreservingClosureInPlace();
  else
    w.matrix.appendVarInPlace();
  return n;
}

std::optional<std::size_t> ensureAllocSizeVar(WorkingOctagon &w,
                                              const llvm::Value *v) {
  if (!v || llvm::isa<llvm::Constant>(v))
    return std::nullopt;
  auto it = w.allocSizeToIndex.find(v);
  if (it != w.allocSizeToIndex.end())
    return it->second;
  const std::size_t n = w.matrix.numVars();
  if (n >= w.maxRelationalVars)
    return std::nullopt;
  w.allocSizeToIndex[v] = n;
  if (w.isClosed)
    w.matrix.appendVarPreservingClosureInPlace();
  else
    w.matrix.appendVarInPlace();
  return n;
}

std::optional<std::size_t> getVarIndex(const WorkingOctagon &w,
                                       const llvm::Value *v) {
  auto it = w.varToIndex.find(v);
  if (it == w.varToIndex.end())
    return std::nullopt;
  return it->second;
}

std::optional<std::size_t> getRegionIndex(const WorkingOctagon &w,
                                          const RegionKey &k) {
  auto it = w.regionToIndex.find(k);
  if (it == w.regionToIndex.end())
    return std::nullopt;
  return it->second;
}

std::optional<std::size_t> getPtrOffsetIndex(const WorkingOctagon &w,
                                             const llvm::Value *v) {
  auto it = w.ptrOffsetToIndex.find(v);
  if (it == w.ptrOffsetToIndex.end())
    return std::nullopt;
  return it->second;
}

std::optional<std::size_t> getAllocSizeIndex(const WorkingOctagon &w,
                                             const llvm::Value *v) {
  auto it = w.allocSizeToIndex.find(v);
  if (it == w.allocSizeToIndex.end())
    return std::nullopt;
  return it->second;
}

Interval intervalForWorkingRegion(WorkingOctagon &w, const RegionKey &k) {
  if (!k.isValid())
    return Interval::top();
  if (w.isBottom)
    return Interval::bottom();
  Interval res = w.regionMemory.lookup(k);
  auto idx = getRegionIndex(w, k);
  if (!idx)
    return res;
  w.ensureClosed();
  if (w.isBottom)
    return Interval::bottom();
  Interval octIv = intervalForClosedVar(w.matrix, *idx);
  return res.isTop() ? octIv : (octIv.isTop() ? res : res.intersect(octIv));
}

/// Encode an upper DBM bound without wrapping or strengthening it. A bound
/// below INT64_MIN can be weakened to INT64_MIN; one above INT64_MAX has no
/// finite outward representation. Unary doubling needs the wide intermediate
/// even when its final signed bound (notably -2 * 2^62) is representable.
std::optional<int64_t> outwardOctagonBound(__int128 bound) {
  if (bound > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return bound < std::numeric_limits<int64_t>::min()
             ? std::numeric_limits<int64_t>::min()
             : static_cast<int64_t>(bound);
}

void setIndexConstant(WorkingOctagon &w, std::size_t r, int64_t c) {
  if (w.isBottom)
    return;
  // Forgetting a variable preserves closure among the remaining variables.
  // An unconstrained variable needs no preliminary full closure.
  w.relaxVarEnsuringClosure(r);
  if (w.isBottom)
    return;
  auto upper = outwardOctagonBound(2 * static_cast<__int128>(c));
  auto lower = outwardOctagonBound(-2 * static_cast<__int128>(c));
  if (w.isClosed && w.matrix.isSparseClosed() &&
      w.matrix.isImplicitUnaryStrengthened()) {
    if (!w.matrix.setIsolatedUnaryClosed(r, lower, upper))
      w.isBottom = true;
    return;
  }
  if (upper)
    w.tightenConstraint(2 * r + 1, 2 * r, *upper);
  if (lower)
    w.tightenConstraint(2 * r, 2 * r + 1, *lower);
}

void setIndexInterval(WorkingOctagon &w, std::size_t r,
                      const Interval &interval) {
  if (w.isBottom)
    return;
  if (interval.isBottom()) {
    w.isBottom = true;
    return;
  }
  if (interval.isPoint() && interval.lo) {
    setIndexConstant(w, r, *interval.lo);
    return;
  }
  w.relaxVarEnsuringClosure(r);
  if (w.isBottom || interval.isTop())
    return;
  std::optional<int64_t> upper;
  std::optional<int64_t> lower;
  if (interval.hi)
    upper = outwardOctagonBound(2 * static_cast<__int128>(*interval.hi));
  if (interval.lo)
    lower = outwardOctagonBound(-2 * static_cast<__int128>(*interval.lo));
  if (w.isClosed && w.matrix.isSparseClosed() &&
      w.matrix.isImplicitUnaryStrengthened()) {
    if (!w.matrix.setIsolatedUnaryClosed(r, lower, upper))
      w.isBottom = true;
    return;
  }
  if (upper)
    w.tightenConstraint(2 * r + 1, 2 * r, *upper);
  if (lower)
    w.tightenConstraint(2 * r, 2 * r + 1, *lower);
}

void tightenIndexInterval(WorkingOctagon &w, std::size_t r,
                          const Interval &interval) {
  if (interval.isBottom()) {
    w.isBottom = true;
    return;
  }
  if (interval.isTop() || w.isBottom)
    return;
  std::optional<int64_t> upper;
  std::optional<int64_t> lower;
  if (interval.hi)
    upper = outwardOctagonBound(2 * static_cast<__int128>(*interval.hi));
  if (interval.lo)
    lower = outwardOctagonBound(-2 * static_cast<__int128>(*interval.lo));
  if (w.isClosed && w.matrix.isSparseClosed() &&
      w.matrix.isImplicitUnaryStrengthened() &&
      !w.matrix.hasBinaryConstraintOnVar(r)) {
    if (!w.matrix.setIsolatedUnaryClosed(r, lower, upper))
      w.isBottom = true;
    return;
  }
  if (upper)
    w.tightenConstraint(2 * r + 1, 2 * r, *upper);
  if (lower)
    w.tightenConstraint(2 * r, 2 * r + 1, *lower);
}

void relaxOverlappingRegionVars(WorkingOctagon &w, const RegionKey &k,
                                bool keepExact) {
  for (const auto &kv : w.regionToIndex) {
    if (keepExact && kv.first == k)
      continue;
    if (k.overlaps(kv.first)) {
      w.relaxVarEnsuringClosure(kv.second);
      if (w.isBottom)
        return;
    }
  }
}

void havocAllWorkingMemory(WorkingOctagon &w) {
  if (!w.regionToIndex.empty()) {
    w.ensureClosed();
    for (const auto &entry : w.regionToIndex)
      w.matrix.relaxVarInPlace(entry.second);
  }
  w.memory.clear();
  w.regionMemory.clear();
  w.pointerRegionMemory.clear();
  w.zeroInitRegions.clear();
}

void havocWorkingRegionId(WorkingOctagon &w, uint32_t regionId) {
  w.regionMemory.havocRegionId(regionId);
  w.pointerRegionMemory.havocRegionId(regionId);
  w.zeroInitRegions.erase(regionId);
  for (const auto &kv : w.regionToIndex) {
    if (kv.first.regionId == regionId) {
      w.relaxVarEnsuringClosure(kv.second);
      if (w.isBottom)
        return;
    }
  }
}

void havocNonConfinedWorkingRegions(WorkingOctagon &w, const llvm::Function &F,
                                    const HeapRegionOracle *O) {
  if (!O) {
    w.regionMemory.clear();
    w.pointerRegionMemory.clear();
    w.zeroInitRegions.clear();
    return;
  }
  auto notConfined = [&](const RegionKey &k) {
    return !O->isStrictlyLocalTo(k.regionId, F);
  };
  w.regionMemory.eraseIf(notConfined);
  w.pointerRegionMemory.eraseIf(notConfined);
  for (auto zit = w.zeroInitRegions.begin(); zit != w.zeroInitRegions.end();) {
    if (!O->isStrictlyLocalTo(*zit, F))
      zit = w.zeroInitRegions.erase(zit);
    else
      ++zit;
  }
  for (const auto &kv : w.regionToIndex) {
    if (!O->isStrictlyLocalTo(kv.first.regionId, F)) {
      w.relaxVarEnsuringClosure(kv.second);
      if (w.isBottom)
        return;
    }
  }
}

int64_t floorDiv(int64_t numerator, int64_t denominator) {
  int64_t quotient = numerator / denominator;
  int64_t remainder = numerator % denominator;
  if (remainder != 0 && ((remainder > 0) != (denominator > 0)))
    --quotient;
  return quotient;
}

Interval intervalForClosedVar(const OctagonMatrix &closed, std::size_t idx) {
  std::optional<int64_t> lower;
  std::optional<int64_t> upper;
  if (auto lo = closed.get(2 * idx, 2 * idx + 1))
    lower = -floorDiv(*lo, 2);
  if (auto hi = closed.get(2 * idx + 1, 2 * idx))
    upper = floorDiv(*hi, 2);
  if (lower && upper && *lower > *upper)
    return Interval::bottom();
  return Interval{lower, upper, false};
}

Interval intervalForValue(const OctagonState &s, const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (const auto constant = getConstant(v))
    return Interval::point(*constant);
  if (s.isBottom())
    return Interval::bottom();
  auto it = s.varToIndex().find(v);
  if (it == s.varToIndex().end()) {
    if (s.hasNegativeSelfLoop())
      return Interval::bottom();
    if (auto ov = s.getOverflowInterval(v))
      return *ov;
    return Interval::top();
  }
  const OctagonMatrix &closed = s.closedMatrix();
  if (closed.hasNegativeSelfLoop())
    return Interval::bottom();
  return intervalForClosedVar(closed, it->second);
}

Interval intervalForValueUnchecked(const OctagonState &s, const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (const auto constant = getConstant(v))
    return Interval::point(*constant);
  auto it = s.varToIndex().find(v);
  if (it == s.varToIndex().end()) {
    if (auto ov = s.getOverflowInterval(v))
      return *ov;
    return Interval::top();
  }
  const OctagonMatrix &closed = s.closedMatrix();
  if (closed.hasNegativeSelfLoop())
    return Interval::bottom();
  return intervalForClosedVar(closed, it->second);
}

Interval intervalForWorkingValue(WorkingOctagon &w, const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (const auto constant = getConstant(v))
    return Interval::point(*constant);
  if (w.isBottom)
    return Interval::bottom();
  auto idx = getVarIndex(w, v);
  if (!idx) {
    auto oit = w.overflowIntervals.find(v);
    if (oit != w.overflowIntervals.end())
      return oit->second;
    return Interval::top();
  }
  w.ensureClosed();
  if (w.isBottom)
    return Interval::bottom();
  return intervalForClosedVar(w.matrix, *idx);
}

/// Difference constraint v_lhs - v_rhs <= bound in DBM form:
///   (+v_lhs) - (+v_rhs) <= bound  ==> m[2*rhs, 2*lhs]     <= bound
///   (-v_rhs) - (-v_lhs) <= bound  ==> m[2*lhs+1, 2*rhs+1] <= bound
void setDifferenceMin(OctagonMatrix &m, std::size_t lhsIdx, std::size_t rhsIdx,
                      int64_t bound) {
  m.setMin(2 * rhsIdx, 2 * lhsIdx, bound);
  m.setMin(2 * lhsIdx + 1, 2 * rhsIdx + 1, bound);
}

void tightenDifference(WorkingOctagon &w, std::size_t lhsIdx,
                       std::size_t rhsIdx, int64_t bound) {
  w.tightenConstraint(2 * rhsIdx, 2 * lhsIdx, bound);
}

/// Sum upper constraint v_u + v_v <= bound:
///   (+v_v) - (-v_u) <= bound  ==> row = 2*u + 1, col = 2*v
void addSumUpperConstraintInto(WorkingOctagon &w, const llvm::Value *u,
                               const llvm::Value *v, int64_t bound) {
  auto ui = ensureVar(w, u);
  auto vi = ensureVar(w, v);
  if (!ui || !vi) {
    const Interval uIv = intervalForWorkingValue(w, u);
    const Interval vIv = intervalForWorkingValue(w, v);
    if (vIv.lo) {
      int64_t hi = 0;
      if (!__builtin_sub_overflow(bound, *vIv.lo, &hi))
        tightenWorkingInterval(w, u, Interval{std::nullopt, hi, false});
    }
    if (!w.isBottom && uIv.lo) {
      int64_t hi = 0;
      if (!__builtin_sub_overflow(bound, *uIv.lo, &hi))
        tightenWorkingInterval(w, v, Interval{std::nullopt, hi, false});
    }
    return;
  }
  w.tightenConstraint(2 * (*ui) + 1, 2 * (*vi), bound);
}

/// Sum lower constraint v_u + v_v >= bound  <==>  -v_u - v_v <= -bound:
///   (-v_v) - (+v_u) <= -bound ==> row = 2*u, col = 2*v + 1
void addSumLowerConstraintInto(WorkingOctagon &w, const llvm::Value *u,
                               const llvm::Value *v, int64_t bound) {
  int64_t negBound;
  if (__builtin_sub_overflow(int64_t{0}, bound, &negBound))
    return;
  auto ui = ensureVar(w, u);
  auto vi = ensureVar(w, v);
  if (!ui || !vi) {
    const Interval uIv = intervalForWorkingValue(w, u);
    const Interval vIv = intervalForWorkingValue(w, v);
    if (vIv.hi) {
      int64_t lo = 0;
      if (!__builtin_sub_overflow(bound, *vIv.hi, &lo))
        tightenWorkingInterval(w, u, Interval{lo, std::nullopt, false});
    }
    if (!w.isBottom && uIv.hi) {
      int64_t lo = 0;
      if (!__builtin_sub_overflow(bound, *uIv.hi, &lo))
        tightenWorkingInterval(w, v, Interval{lo, std::nullopt, false});
    }
    return;
  }
  w.tightenConstraint(2 * (*ui), 2 * (*vi) + 1, negBound);
}

void havocWorkingVar(WorkingOctagon &w, const llvm::Value *v) {
  if (!v)
    return;
  w.overflowIntervals.erase(v);
  auto it = w.varToIndex.find(v);
  if (it != w.varToIndex.end())
    w.relaxVarEnsuringClosure(it->second);
}

void assignWorkingConstant(WorkingOctagon &w, const llvm::Value *res,
                           int64_t c) {
  if (!res || llvm::isa<llvm::Constant>(res) || w.isBottom)
    return;
  auto ri = ensureVar(w, res);
  if (!ri) {
    w.overflowIntervals[res] = Interval::point(c);
    return;
  }
  w.overflowIntervals.erase(res);
  setIndexConstant(w, *ri, c);
}

void assignWorkingInterval(WorkingOctagon &w, const llvm::Value *res,
                           const Interval &interval);

void assignWorkingCopy(WorkingOctagon &w, const llvm::Value *res,
                       const llvm::Value *src) {
  if (!res || llvm::isa<llvm::Constant>(res) || w.isBottom)
    return;
  if (res == src)
    return;
  if (auto c = getConstant(src)) {
    assignWorkingConstant(w, res, *c);
    return;
  }
  if (!src) {
    havocWorkingVar(w, res);
    return;
  }
  auto ri = ensureVar(w, res);
  if (!ri) {
    assignWorkingInterval(w, res, intervalForWorkingValue(w, src));
    return;
  }
  w.overflowIntervals.erase(res);
  w.relaxVarEnsuringClosure(*ri);
  if (w.isBottom)
    return;
  auto si = ensureVar(w, src);
  if (!si) {
    // src lives in overflowIntervals (relational cap reached); preserve unary.
    const Interval srcIv = intervalForWorkingValue(w, src);
    setIndexInterval(w, *ri, srcIv);
    return;
  }
  if (w.isClosed && w.matrix.assignVarOffsetFromClosed(*ri, *si, 0))
    return;
  setDifferenceMin(w.matrix, *ri, *si, 0);
  setDifferenceMin(w.matrix, *si, *ri, 0);
  w.isClosed = false;
}

void assignWorkingAffine(WorkingOctagon &w, const llvm::Value *res,
                         const llvm::Value *src, int64_t k) {
  if (!res || llvm::isa<llvm::Constant>(res) || w.isBottom)
    return;
  if (res == src) {
    if (k == 0)
      return;
    if (auto ri = getVarIndex(w, res)) {
      w.ensureClosed();
      if (w.isBottom)
        return;
      w.matrix.assignAffineFromClosed(*ri, *ri, 1, k);
      w.isClosed = false;
    } else {
      auto oit = w.overflowIntervals.find(res);
      if (oit != w.overflowIntervals.end()) {
        Interval shifted = oit->second.add(Interval::point(k));
        if (shifted.isTop())
          w.overflowIntervals.erase(oit);
        else
          oit->second = shifted;
      }
    }
    return;
  }
  if (auto c = getConstant(src)) {
    int64_t sum;
    if (__builtin_add_overflow(*c, k, &sum))
      havocWorkingVar(w, res);
    else
      assignWorkingConstant(w, res, sum);
    return;
  }
  int64_t negK;
  if (__builtin_sub_overflow(int64_t{0}, k, &negK)) {
    assignWorkingInterval(w, res,
                          intervalForWorkingValue(w, src).add(Interval::point(k)));
    return;
  }
  auto ri = ensureVar(w, res);
  if (!ri) {
    assignWorkingInterval(w, res,
                          intervalForWorkingValue(w, src).add(Interval::point(k)));
    return;
  }
  w.overflowIntervals.erase(res);
  w.relaxVarEnsuringClosure(*ri);
  if (w.isBottom)
    return;
  auto si = ensureVar(w, src);
  if (!si) {
    const Interval shifted =
        intervalForWorkingValue(w, src).add(Interval::point(k));
    setIndexInterval(w, *ri, shifted);
    return;
  }
  if (w.isClosed && w.matrix.assignVarOffsetFromClosed(*ri, *si, k))
    return;
  setDifferenceMin(w.matrix, *ri, *si, k);
  setDifferenceMin(w.matrix, *si, *ri, negK);
  w.isClosed = false;
}

void assignWorkingInterval(WorkingOctagon &w, const llvm::Value *res,
                           const Interval &interval) {
  if (!res || llvm::isa<llvm::Constant>(res) || w.isBottom)
    return;
  if (interval.isBottom()) {
    w.isBottom = true;
    return;
  }
  if (interval.isTop()) {
    havocWorkingVar(w, res);
    return;
  }
  if (auto index = ensureVar(w, res)) {
    w.overflowIntervals.erase(res);
    setIndexInterval(w, *index, interval);
  } else {
    w.overflowIntervals[res] = interval;
  }
}

void tightenWorkingInterval(WorkingOctagon &w, const llvm::Value *value,
                            const Interval &interval) {
  if (!value || llvm::isa<llvm::Constant>(value) || w.isBottom)
    return;
  if (interval.isBottom()) {
    w.isBottom = true;
    return;
  }
  if (interval.isTop())
    return;
  auto ri = ensureVar(w, value);
  if (!ri) {
    auto oit = w.overflowIntervals.find(value);
    Interval cur =
        (oit != w.overflowIntervals.end()) ? oit->second : Interval::top();
    Interval next = cur.intersect(interval);
    if (next.isBottom()) {
      w.isBottom = true;
      return;
    }
    if (!next.isTop())
      w.overflowIntervals[value] = next;
    return;
  }
  tightenIndexInterval(w, *ri, interval);
}

/// Get constant from \p V if ConstantInt (fits in 64 bits) or nullptr
/// (addrspace 0), else None. Canonicalize i1 booleans to {0, 1} so ret i1 true
/// agrees with ICmp/br i1.
std::optional<int64_t> getConstant(const llvm::Value *V) {
  if (!V)
    return std::nullopt;
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return int64_t{0};
    return std::nullopt;
  }
  const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V);
  if (!C || C->getBitWidth() > 64)
    return std::nullopt;
  if (C->getBitWidth() == 1)
    return C->isZero() ? int64_t{0} : int64_t{1};
  return C->getSExtValue();
}

bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *v) {
  if (!F || !v)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(v))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(v))
    return A->getParent() == F;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(v))
    return BB->getParent() == F;
  return false;
}

llvm::BasicBlock::const_iterator
segmentBegin(const llvm::BasicBlock *bb,
             const llvm::Instruction *segmentStart) {
  if (segmentStart) {
    return segmentStart->getIterator();
  }
  auto it = bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it)) {
    ++it;
  }
  return it;
}

const llvm::Value *incomingValueForPredecessor(const llvm::PHINode &phi,
                                               const llvm::BasicBlock *pred) {
  if (!pred)
    return nullptr;
  const int index =
      phi.getBasicBlockIndex(const_cast<llvm::BasicBlock *>(pred));
  if (index < 0)
    return nullptr;
  return phi.getIncomingValue(static_cast<unsigned>(index));
}

void assignIndexCopy(WorkingOctagon &w, std::size_t dst, std::size_t src) {
  if (dst == src)
    return;
  w.relaxVarEnsuringClosure(dst);
  if (w.isBottom)
    return;
  if (w.isClosed && w.matrix.assignVarOffsetFromClosed(dst, src, 0))
    return;
  setDifferenceMin(w.matrix, dst, src, 0);
  setDifferenceMin(w.matrix, src, dst, 0);
  w.isClosed = false;
}

void assignIndexAffine(WorkingOctagon &w, std::size_t dst, std::size_t src,
                       int64_t k) {
  if (dst == src) {
    if (k != 0) {
      w.ensureClosed();
      if (w.isBottom)
        return;
      w.matrix.assignAffineFromClosed(dst, src, 1, k);
      w.isClosed = false;
    }
    return;
  }
  int64_t negK;
  if (__builtin_sub_overflow(int64_t{0}, k, &negK)) {
    w.relaxVarEnsuringClosure(dst);
    return;
  }
  w.relaxVarEnsuringClosure(dst);
  if (w.isBottom)
    return;
  if (w.isClosed && w.matrix.assignVarOffsetFromClosed(dst, src, k))
    return;
  setDifferenceMin(w.matrix, dst, src, k);
  setDifferenceMin(w.matrix, src, dst, negK);
  w.isClosed = false;
}

void havocWorkingPtrVars(WorkingOctagon &w, const llvm::Value *v) {
  if (!v)
    return;
  w.pointers.erase(v);
  if (auto oi = getPtrOffsetIndex(w, v))
    w.relaxVarEnsuringClosure(*oi);
  if (auto ai = getAllocSizeIndex(w, v))
    w.relaxVarEnsuringClosure(*ai);
}

void syncPointerIntervalsToMatrix(WorkingOctagon &w, const llvm::Value *res,
                                  const PointerAbstractValue &pv) {
  if (!res || llvm::isa<llvm::Constant>(res))
    return;
  if (pv.isBottom()) {
    w.isBottom = true;
    return;
  }
  if (!pv.offset.isTop()) {
    if (auto oi = ensurePtrOffsetVar(w, res))
      setIndexInterval(w, *oi, pv.offset);
  } else if (auto oi = getPtrOffsetIndex(w, res)) {
    w.relaxVarEnsuringClosure(*oi);
  }
  if (!pv.allocBytes.isTop()) {
    if (auto ai = ensureAllocSizeVar(w, res))
      setIndexInterval(w, *ai, pv.allocBytes);
  } else if (auto ai = getAllocSizeIndex(w, res)) {
    w.relaxVarEnsuringClosure(*ai);
  }
}

void foldRecencyForWorkingRegion(WorkingOctagon &w, uint32_t summaryId,
                                 uint32_t recentId) {
  if (summaryId == 0 || recentId == 0 || summaryId == recentId)
    return;
  const bool recentWasZeroInit = w.zeroInitRegions.count(recentId) != 0;
  w.regionMemory.foldRecentToSummary(recentId, summaryId);
  w.pointerRegionMemory.foldRecentToSummary(recentId, summaryId);
  if (!recentWasZeroInit)
    w.zeroInitRegions.erase(summaryId);
  w.zeroInitRegions.erase(recentId);
  w.foldedRecentRegions.insert(recentId);
  for (auto &kv : w.pointers)
    kv.second.replaceRegionId(recentId, summaryId);
  w.pointerRegionMemory.transformValues([&](PointerAbstractValue &pv) {
    pv.replaceRegionId(recentId, summaryId);
  });
  for (const auto &kv : w.regionToIndex) {
    if (kv.first.regionId == recentId) {
      w.relaxVarEnsuringClosure(kv.second);
      if (w.isBottom)
        return;
    }
  }
}

template <typename PtrLookupFn, typename IntLookupFn, typename MatCloseFn>
PointerAbstractValue
resolvePointerGeneric(const llvm::Value *V, const HeapRegionOracle *oracle,
                      const llvm::DataLayout *dl, const llvm::Function *F,
                      PtrLookupFn &&ptrLookup, IntLookupFn &&intLookup,
                      MatCloseFn &&intersectMatrix) {
  if (!dl && oracle)
    dl = &oracle->getDataLayout();
  if (!V || !V->getType()->isPointerTy())
    return PointerAbstractValue::top();
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return PointerAbstractValue::nullPtr();
    return PointerAbstractValue::top();
  }
  if (auto opt = ptrLookup(V)) {
    PointerAbstractValue p = *opt;
    intersectMatrix(V, p);
    return p;
  }
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    const bool nullable = GV->hasExternalWeakLinkage();
    if (oracle && !GV->isDeclaration()) {
      std::optional<uint32_t> rid;
      if (F) {
        ResolvedAccess ra = oracle->resolveAccess(*F, nullptr, GV, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && ra.targets.front().isValid()) {
          rid = ra.targets.front().regionId;
        }
      }
      if (!rid)
        rid = oracle->getGlobalRegionId(GV);
      if (rid) {
        Interval allocIv = Interval::top();
        if (auto sz = oracle->getConstantObjectSizeBytes(*rid)) {
          if (*sz <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            allocIv = Interval::point(static_cast<int64_t>(*sz));
        }
        return PointerAbstractValue::singleton(*rid, Interval::point(0),
                                               allocIv, nullable);
      }
    }
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull = nullable;
    return p;
  }
  if (const auto *Fn = llvm::dyn_cast<llvm::Function>(V)) {
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull = Fn->hasExternalWeakLinkage();
    return p;
  }
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V)) {
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull =
        !(Arg->hasNonNullAttr() || Arg->getDereferenceableBytes() > 0);
    const uint64_t deref = Arg->getDereferenceableBytes();
    if (deref > 0 &&
        deref <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      p.offset = Interval::point(0);
      p.allocBytes = Interval{static_cast<int64_t>(deref), std::nullopt, false};
    }
    intersectMatrix(V, p);
    return p;
  }
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast) {
      return resolvePointerGeneric(CE->getOperand(0), oracle, dl, F, ptrLookup,
                                   intLookup, intersectMatrix);
    }
    if (CE->getOpcode() == llvm::Instruction::AddrSpaceCast) {
      const auto *srcPT =
          llvm::dyn_cast<llvm::PointerType>(CE->getOperand(0)->getType());
      const auto *dstPT = llvm::dyn_cast<llvm::PointerType>(CE->getType());
      if (srcPT && dstPT && srcPT->getAddressSpace() == 0 &&
          dstPT->getAddressSpace() == 0) {
        return resolvePointerGeneric(CE->getOperand(0), oracle, dl, F,
                                     ptrLookup, intLookup, intersectMatrix);
      }
    }
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base =
          resolvePointerGeneric(GEP->getPointerOperand(), oracle, dl, F,
                                ptrLookup, intLookup, intersectMatrix);
      if (base.isBottom())
        return base;
      const Interval delta = computeGepByteDelta(*GEP, *dl, intLookup);
      return addPointerOffset(base, delta, GEP->isInBounds());
    }
    if (CE->getOpcode() == llvm::Instruction::IntToPtr) {
      if (const auto *CI =
              llvm::dyn_cast<llvm::ConstantInt>(CE->getOperand(0))) {
        if (CI->isZero())
          return PointerAbstractValue::nullPtr();
        PointerAbstractValue p = PointerAbstractValue::top();
        p.mayBeNull = false;
        return p;
      }
    }
  }
  PointerAbstractValue p = PointerAbstractValue::top();
  intersectMatrix(V, p);
  return p;
}

PointerAbstractValue resolveWorkingPointerValue(WorkingOctagon &w,
                                                const llvm::Value *V,
                                                const HeapRegionOracle *oracle,
                                                const llvm::DataLayout *dl,
                                                const llvm::Function *F) {
  if (w.isBottom)
    return PointerAbstractValue::bottom();
  return resolvePointerGeneric(
      V, oracle, dl, F,
      [&](const llvm::Value *k) -> std::optional<PointerAbstractValue> {
        auto it = w.pointers.find(k);
        if (it == w.pointers.end())
          return std::nullopt;
        return it->second;
      },
      [&](const llvm::Value *idx) { return intervalForWorkingValue(w, idx); },
      [&](const llvm::Value *k, PointerAbstractValue &p) {
        if (p.isDefinitelyNull())
          return;
        if (auto oi = getPtrOffsetIndex(w, k)) {
          w.ensureClosed();
          if (w.isBottom) {
            p = PointerAbstractValue::bottom();
            return;
          }
          p.offset = p.offset.intersect(intervalForClosedVar(w.matrix, *oi));
        }
        if (auto ai = getAllocSizeIndex(w, k)) {
          w.ensureClosed();
          if (w.isBottom) {
            p = PointerAbstractValue::bottom();
            return;
          }
          p.allocBytes =
              p.allocBytes.intersect(intervalForClosedVar(w.matrix, *ai));
        }
      });
}

PointerAbstractValue resolveStatePointerValue(const OctagonState &s,
                                              const llvm::Value *V,
                                              const HeapRegionOracle *oracle,
                                              const llvm::DataLayout *dl,
                                              const llvm::Function *F) {
  if (s.isBottom())
    return PointerAbstractValue::bottom();
  return resolvePointerGeneric(
      V, oracle, dl, F,
      [&](const llvm::Value *k) -> std::optional<PointerAbstractValue> {
        return s.getPointer(k);
      },
      [&](const llvm::Value *idx) { return intervalForValue(s, idx); },
      [&](const llvm::Value *k, PointerAbstractValue &p) {
        if (p.isDefinitelyNull())
          return;
        auto oIt = s.ptrOffsetToIndex().find(k);
        auto aIt = s.allocSizeToIndex().find(k);
        if (oIt == s.ptrOffsetToIndex().end() &&
            aIt == s.allocSizeToIndex().end())
          return;
        const OctagonMatrix &closed = s.closedMatrix();
        if (closed.hasNegativeSelfLoop()) {
          p = PointerAbstractValue::bottom();
          return;
        }
        if (oIt != s.ptrOffsetToIndex().end())
          p.offset =
              p.offset.intersect(intervalForClosedVar(closed, oIt->second));
        if (aIt != s.allocSizeToIndex().end())
          p.allocBytes =
              p.allocBytes.intersect(intervalForClosedVar(closed, aIt->second));
      });
}

void assignWorkingPtrCopy(WorkingOctagon &w, const llvm::Value *res,
                          const llvm::Value *src,
                          const PointerAbstractValue &resolvedSrc) {
  if (!res || llvm::isa<llvm::Constant>(res))
    return;
  if (res == src && !resolvedSrc.isBottom()) {
    w.pointers[res] = resolvedSrc;
    if (resolvedSrc.isTop())
      w.pointers.erase(res);
    return;
  }
  if (resolvedSrc.isBottom()) {
    w.isBottom = true;
    return;
  }
  if (resolvedSrc.isTop())
    w.pointers.erase(res);
  else
    w.pointers[res] = resolvedSrc;

  if (resolvedSrc.isDefinitelyNull()) {
    havocWorkingPtrVars(w, res);
    w.pointers[res] = PointerAbstractValue::nullPtr();
    return;
  }

  auto srcOff = src ? getPtrOffsetIndex(w, src) : std::nullopt;
  if (srcOff) {
    if (auto dstOff = ensurePtrOffsetVar(w, res))
      assignIndexCopy(w, *dstOff, *srcOff);
  } else if (!resolvedSrc.offset.isTop()) {
    if (auto dstOff = ensurePtrOffsetVar(w, res))
      setIndexInterval(w, *dstOff, resolvedSrc.offset);
  } else if (auto dstOff = getPtrOffsetIndex(w, res)) {
    w.relaxVarEnsuringClosure(*dstOff);
  }

  auto srcAlloc = src ? getAllocSizeIndex(w, src) : std::nullopt;
  if (srcAlloc) {
    if (auto dstAlloc = ensureAllocSizeVar(w, res))
      assignIndexCopy(w, *dstAlloc, *srcAlloc);
  } else if (!resolvedSrc.allocBytes.isTop()) {
    if (auto dstAlloc = ensureAllocSizeVar(w, res))
      setIndexInterval(w, *dstAlloc, resolvedSrc.allocBytes);
  } else if (auto dstAlloc = getAllocSizeIndex(w, res)) {
    w.relaxVarEnsuringClosure(*dstAlloc);
  }
}

void applyIncomingPhisInto(const Transition &t, WorkingOctagon &w,
                           const HeapRegionOracle *oracle,
                           const llvm::DataLayout *dl) {
  if (w.isBottom || !t.source)
    return;
  const llvm::Function *F = t.source->getParent();
  if (!t.target) {
    if (t.stopBefore == nullptr && t.targetOrdinal == 0 && F && !F->empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          const llvm::Value *retSlot = &F->getEntryBlock();
          const llvm::Value *retVal = ret->getReturnValue();
          if (retVal->getType()->isPointerTy()) {
            const PointerAbstractValue rp =
                resolveWorkingPointerValue(w, retVal, oracle, dl, F);
            assignWorkingPtrCopy(w, retSlot, retVal, rp);
            if (rp.isDefinitelyNull())
              assignWorkingConstant(w, retSlot, 0);
            else
              havocWorkingVar(w, retSlot);
          } else {
            const Interval retIv = intervalForWorkingValue(w, retVal);
            if (retIv.isBottom() || w.isBottom) {
              w.isBottom = true;
              return;
            }
            if (retVal && !llvm::isa<llvm::Constant>(retVal) &&
                w.varToIndex.count(retVal) > 0) {
              assignWorkingCopy(w, retSlot, retVal);
            } else if (!retIv.isTop()) {
              assignWorkingInterval(w, retSlot, retIv);
            } else {
              havocWorkingVar(w, retSlot);
            }
          }
        }
      }
    }
    return;
  }
  if (!t.landsAtBlockEntry())
    return;

  w.compactIfNearCapacity();
  if (w.isBottom)
    return;

  struct PhiUpdate {
    const llvm::PHINode *phi;
    const llvm::Value *incoming;
    Interval interval;
    std::optional<std::size_t> srcVarIdx;
    bool isPtr;
    PointerAbstractValue ptrVal;
    std::optional<std::size_t> srcPtrOff;
    std::optional<std::size_t> srcAllocSize;
  };
  std::vector<PhiUpdate> updates;
  const llvm::Function *targetF = t.target->getParent();
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    const llvm::Value *incoming = incomingValueForPredecessor(*phi, t.source);
    if (phi->getType()->isPointerTy()) {
      const PointerAbstractValue pv =
          resolveWorkingPointerValue(w, incoming, oracle, dl, targetF);
      if (pv.isBottom() || w.isBottom) {
        w.isBottom = true;
        return;
      }
      updates.push_back(PhiUpdate{
          phi, incoming,
          pv.isDefinitelyNull() ? Interval::point(0) : Interval::top(),
          std::nullopt, true, pv,
          incoming ? getPtrOffsetIndex(w, incoming) : std::nullopt,
          incoming ? getAllocSizeIndex(w, incoming) : std::nullopt});
    } else {
      const Interval incomingInterval = intervalForWorkingValue(w, incoming);
      if (incomingInterval.isBottom() || w.isBottom) {
        w.isBottom = true;
        return;
      }
      std::optional<std::size_t> srcIdx;
      if (incoming && !llvm::isa<llvm::Constant>(incoming))
        srcIdx = getVarIndex(w, incoming);
      updates.push_back(PhiUpdate{phi, incoming, incomingInterval, srcIdx,
                                  false, PointerAbstractValue::top(),
                                  std::nullopt, std::nullopt});
    }
  }
  if (updates.empty())
    return;

  // Detect parallel PHI read-after-write conflicts (e.g. swaps %a=phi %b;
  // %b=phi %a or chains %a=phi %b; %b=phi %c) across scalar and pointer
  // matrix indices, staging any live source index into a temporary octagon
  // slot before overwriting destinations.
  std::set<std::size_t> writtenIndices;
  for (const auto &upd : updates) {
    if (upd.phi == upd.incoming)
      continue;
    if (auto idx = getVarIndex(w, upd.phi))
      writtenIndices.insert(*idx);
    if (upd.isPtr) {
      if (auto idx = getPtrOffsetIndex(w, upd.phi))
        writtenIndices.insert(*idx);
      if (auto idx = getAllocSizeIndex(w, upd.phi))
        writtenIndices.insert(*idx);
    }
  }

  std::vector<std::size_t> stagedNeeded;
  auto maybeStage = [&](std::optional<std::size_t> idx) {
    if (idx && writtenIndices.count(*idx) != 0)
      stagedNeeded.push_back(*idx);
  };
  for (const auto &upd : updates) {
    if (upd.phi == upd.incoming)
      continue;
    if (upd.isPtr) {
      maybeStage(upd.srcPtrOff);
      maybeStage(upd.srcAllocSize);
    } else {
      maybeStage(upd.srcVarIdx);
    }
  }
  std::sort(stagedNeeded.begin(), stagedNeeded.end());
  stagedNeeded.erase(std::unique(stagedNeeded.begin(), stagedNeeded.end()),
                     stagedNeeded.end());

  std::vector<std::size_t> tempIndices;
  if (!stagedNeeded.empty()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
    std::unordered_map<std::size_t, std::size_t> stagedMap;
    stagedMap.reserve(stagedNeeded.size());
    tempIndices.reserve(stagedNeeded.size());
    for (std::size_t srcIdx : stagedNeeded) {
      const std::size_t tmpIdx = w.matrix.numVars();
      w.matrix.appendVarInPlace();
      w.matrix.assignAffineFromClosed(tmpIdx, srcIdx, 1, 0);
      if (!w.matrix.isImplicitUnaryStrengthened()) {
        w.isClosed = false;
        w.ensureClosed();
        if (w.isBottom)
          return;
      }
      stagedMap[srcIdx] = tmpIdx;
      tempIndices.push_back(tmpIdx);
    }
    auto remapIdx = [&](std::optional<std::size_t> &idx) {
      if (!idx)
        return;
      auto it = stagedMap.find(*idx);
      if (it != stagedMap.end())
        *idx = it->second;
    };
    for (auto &upd : updates) {
      if (upd.phi == upd.incoming)
        continue;
      remapIdx(upd.srcVarIdx);
      remapIdx(upd.srcPtrOff);
      remapIdx(upd.srcAllocSize);
    }
    // Relax all overwritten destinations while the matrix is still closed so
    // transitive constraints between staged temps and remaining vars survive.
    for (std::size_t dstIdx : writtenIndices)
      w.matrix.relaxVarInPlace(dstIdx);
  }

  for (const auto &upd : updates) {
    if (upd.phi == upd.incoming) {
      if (!upd.isPtr && !upd.interval.isTop())
        tightenWorkingInterval(w, upd.phi, upd.interval);
      if (w.isBottom)
        return;
      continue;
    }
    if (upd.isPtr) {
      if (upd.ptrVal.isTop())
        w.pointers.erase(upd.phi);
      else
        w.pointers[upd.phi] = upd.ptrVal;
      if (upd.ptrVal.isDefinitelyNull()) {
        havocWorkingPtrVars(w, upd.phi);
        w.pointers[upd.phi] = PointerAbstractValue::nullPtr();
        assignWorkingConstant(w, upd.phi, 0);
      } else {
        havocWorkingVar(w, upd.phi);
        if (upd.srcPtrOff) {
          if (auto dstOff = ensurePtrOffsetVar(w, upd.phi)) {
            assignIndexCopy(w, *dstOff, *upd.srcPtrOff);
            tightenIndexInterval(w, *dstOff, upd.ptrVal.offset);
          }
        } else if (!upd.ptrVal.offset.isTop()) {
          if (auto dstOff = ensurePtrOffsetVar(w, upd.phi))
            setIndexInterval(w, *dstOff, upd.ptrVal.offset);
        } else if (auto dstOff = getPtrOffsetIndex(w, upd.phi)) {
          if (!w.isClosed && w.matrix.hasAnyNegativeEntry())
            w.ensureClosed();
          if (!w.isBottom)
            w.matrix.relaxVarInPlace(*dstOff);
        }
        if (upd.srcAllocSize) {
          if (auto dstAlloc = ensureAllocSizeVar(w, upd.phi)) {
            assignIndexCopy(w, *dstAlloc, *upd.srcAllocSize);
            tightenIndexInterval(w, *dstAlloc, upd.ptrVal.allocBytes);
          }
        } else if (!upd.ptrVal.allocBytes.isTop()) {
          if (auto dstAlloc = ensureAllocSizeVar(w, upd.phi))
            setIndexInterval(w, *dstAlloc, upd.ptrVal.allocBytes);
        } else if (auto dstAlloc = getAllocSizeIndex(w, upd.phi)) {
          if (!w.isClosed && w.matrix.hasAnyNegativeEntry())
            w.ensureClosed();
          if (!w.isBottom)
            w.matrix.relaxVarInPlace(*dstAlloc);
        }
      }
    } else if (upd.srcVarIdx) {
      if (auto dst = ensureVar(w, upd.phi)) {
        w.overflowIntervals.erase(upd.phi);
        assignIndexCopy(w, *dst, *upd.srcVarIdx);
        if (!w.isBottom && !upd.interval.isTop())
          tightenIndexInterval(w, *dst, upd.interval);
      } else {
        assignWorkingInterval(w, upd.phi, upd.interval);
      }
    } else if (!upd.interval.isTop()) {
      assignWorkingInterval(w, upd.phi, upd.interval);
    } else {
      havocWorkingVar(w, upd.phi);
    }
    if (w.isBottom)
      return;
  }

  if (!tempIndices.empty()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
    for (std::size_t tmpIdx : tempIndices)
      w.matrix.relaxVarInPlace(tmpIdx);
    w.compactIfNearCapacity();
  }
}

bool evaluatePredicate(llvm::CmpInst::Predicate predicate, int64_t lhs,
                       int64_t rhs) {
  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    return lhs == rhs;
  case llvm::CmpInst::ICMP_NE:
    return lhs != rhs;
  case llvm::CmpInst::ICMP_SLT:
    return lhs < rhs;
  case llvm::CmpInst::ICMP_SLE:
    return lhs <= rhs;
  case llvm::CmpInst::ICMP_SGT:
    return lhs > rhs;
  case llvm::CmpInst::ICMP_SGE:
    return lhs >= rhs;
  case llvm::CmpInst::ICMP_ULT:
    return static_cast<uint64_t>(lhs) < static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_ULE:
    return static_cast<uint64_t>(lhs) <= static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_UGT:
    return static_cast<uint64_t>(lhs) > static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_UGE:
    return static_cast<uint64_t>(lhs) >= static_cast<uint64_t>(rhs);
  default:
    return false;
  }
}

void addDifferenceConstraintInto(WorkingOctagon &w, const llvm::Value *lhs,
                                 const llvm::Value *rhs, int64_t bound) {
  auto lhsIndex = ensureVar(w, lhs);
  auto rhsIndex = ensureVar(w, rhs);
  if (!lhsIndex || !rhsIndex) {
    const Interval rhsIv = intervalForWorkingValue(w, rhs);
    const Interval lhsIv = intervalForWorkingValue(w, lhs);
    if (rhsIv.hi) {
      int64_t hi = 0;
      if (!__builtin_add_overflow(*rhsIv.hi, bound, &hi))
        tightenWorkingInterval(w, lhs, Interval{std::nullopt, hi, false});
    }
    if (!w.isBottom && lhsIv.lo) {
      int64_t lo = 0;
      if (!__builtin_sub_overflow(*lhsIv.lo, bound, &lo))
        tightenWorkingInterval(w, rhs, Interval{lo, std::nullopt, false});
    }
    return;
  }
  tightenDifference(w, *lhsIndex, *rhsIndex, bound);
}

void refineForPredicateInto(WorkingOctagon &w, const llvm::ICmpInst &cmp,
                            bool truthy, const HeapRegionOracle *oracle,
                            const llvm::DataLayout *dl) {
  const llvm::Value *lhsValue = cmp.getOperand(0);
  const llvm::Value *rhsValue = cmp.getOperand(1);
  llvm::CmpInst::Predicate predicate = cmp.getPredicate();
  if (!truthy)
    predicate = cmp.getInversePredicate();

  if (lhsValue->getType()->isPointerTy() &&
      rhsValue->getType()->isPointerTy()) {
    const llvm::Function *F = cmp.getFunction();
    PointerAbstractValue pL =
        resolveWorkingPointerValue(w, lhsValue, oracle, dl, F);
    PointerAbstractValue pR =
        resolveWorkingPointerValue(w, rhsValue, oracle, dl, F);
    if (pL.isBottom() || pR.isBottom() || w.isBottom) {
      w.isBottom = true;
      return;
    }
    const bool lIsNull = pL.isDefinitelyNull();
    const bool rIsNull = pR.isDefinitelyNull();
    if (predicate == llvm::CmpInst::ICMP_EQ) {
      if (lIsNull && rIsNull)
        return;
      if (lIsNull) {
        if (pR.isDefinitelyNonNull()) {
          w.isBottom = true;
          return;
        }
        havocWorkingPtrVars(w, rhsValue);
        if (!llvm::isa<llvm::Constant>(rhsValue))
          w.pointers[rhsValue] = PointerAbstractValue::nullPtr();
        tightenWorkingInterval(w, rhsValue, Interval::point(0));
        return;
      }
      if (rIsNull) {
        if (pL.isDefinitelyNonNull()) {
          w.isBottom = true;
          return;
        }
        havocWorkingPtrVars(w, lhsValue);
        if (!llvm::isa<llvm::Constant>(lhsValue))
          w.pointers[lhsValue] = PointerAbstractValue::nullPtr();
        tightenWorkingInterval(w, lhsValue, Interval::point(0));
        return;
      }
      auto baseL = pL.singleKnownRegionId();
      auto baseR = pR.singleKnownRegionId();
      if (baseL && baseR && *baseL == *baseR) {
        const Interval off = pL.offset.intersect(pR.offset);
        const Interval sz = pL.allocBytes.intersect(pR.allocBytes);
        const bool bothMayBeNull = pL.mayBeNull && pR.mayBeNull;
        if (off.isBottom() || sz.isBottom()) {
          if (bothMayBeNull) {
            if (!llvm::isa<llvm::Constant>(lhsValue))
              w.pointers[lhsValue] = PointerAbstractValue::nullPtr();
            tightenWorkingInterval(w, lhsValue, Interval::point(0));
            if (!llvm::isa<llvm::Constant>(rhsValue))
              w.pointers[rhsValue] = PointerAbstractValue::nullPtr();
            tightenWorkingInterval(w, rhsValue, Interval::point(0));
            return;
          }
          w.isBottom = true;
          return;
        }
        pL.mayBeNull = bothMayBeNull;
        pR.mayBeNull = bothMayBeNull;
        pL.offset = off;
        pL.allocBytes = sz;
        pR.offset = off;
        pR.allocBytes = sz;
        if (!llvm::isa<llvm::Constant>(lhsValue)) {
          if (pL.isTop())
            w.pointers.erase(lhsValue);
          else
            w.pointers[lhsValue] = pL;
        }
        if (!llvm::isa<llvm::Constant>(rhsValue)) {
          if (pR.isTop())
            w.pointers.erase(rhsValue);
          else
            w.pointers[rhsValue] = pR;
        }
        if (!bothMayBeNull) {
          auto lOff = ensurePtrOffsetVar(w, lhsValue);
          auto rOff = ensurePtrOffsetVar(w, rhsValue);
          if (lOff && !off.isTop())
            tightenIndexInterval(w, *lOff, off);
          if (rOff && !off.isTop())
            tightenIndexInterval(w, *rOff, off);
          if (lOff && rOff) {
            tightenDifference(w, *lOff, *rOff, 0);
            tightenDifference(w, *rOff, *lOff, 0);
          }
        }
      }
      return;
    }

    auto isSingleLiveBase = [&](uint32_t rid) {
      return !oracle || !oracle->getRegionMeta(rid) ||
             oracle->isSingleLiveObjectRegion(rid);
    };
    if (predicate == llvm::CmpInst::ICMP_NE) {
      if (lIsNull && rIsNull) {
        w.isBottom = true;
        return;
      }
      if (lIsNull && !llvm::isa<llvm::Constant>(rhsValue)) {
        pR.mayBeNull = false;
        w.pointers[rhsValue] = pR;
      } else if (rIsNull && !llvm::isa<llvm::Constant>(lhsValue)) {
        pL.mayBeNull = false;
        w.pointers[lhsValue] = pL;
      } else {
        auto baseL = pL.singleKnownRegionId();
        auto baseR = pR.singleKnownRegionId();
        if (baseL && baseR && *baseL == *baseR && isSingleLiveBase(*baseL) &&
            !pL.mayBeNull && !pR.mayBeNull && pL.offset.isPoint() &&
            pR.offset.isPoint() && *pL.offset.lo == *pR.offset.lo) {
          w.isBottom = true;
        }
      }
      return;
    }

    if (llvm::CmpInst::isUnsigned(predicate)) {
      auto baseL = pL.singleKnownRegionId();
      auto baseR = pR.singleKnownRegionId();
      if (baseL && baseR && *baseL == *baseR && isSingleLiveBase(*baseL) &&
          !pL.mayBeNull && !pR.mayBeNull && pL.offset.lo.has_value() &&
          *pL.offset.lo >= 0 && pR.offset.lo.has_value() &&
          *pR.offset.lo >= 0) {
        auto lOff = ensurePtrOffsetVar(w, lhsValue);
        auto rOff = ensurePtrOffsetVar(w, rhsValue);
        if (lOff)
          tightenIndexInterval(w, *lOff, pL.offset);
        if (rOff)
          tightenIndexInterval(w, *rOff, pR.offset);
        if (lOff && rOff) {
          if (predicate == llvm::CmpInst::ICMP_ULT)
            tightenDifference(w, *lOff, *rOff, -1);
          else if (predicate == llvm::CmpInst::ICMP_ULE)
            tightenDifference(w, *lOff, *rOff, 0);
          else if (predicate == llvm::CmpInst::ICMP_UGT)
            tightenDifference(w, *rOff, *lOff, -1);
          else if (predicate == llvm::CmpInst::ICMP_UGE)
            tightenDifference(w, *rOff, *lOff, 0);
        }
        w.ensureClosed();
        if (w.isBottom)
          return;
        if (lOff && !llvm::isa<llvm::Constant>(lhsValue)) {
          pL.offset =
              pL.offset.intersect(intervalForClosedVar(w.matrix, *lOff));
          if (pL.offset.isBottom()) {
            w.isBottom = true;
            return;
          }
          w.pointers[lhsValue] = pL;
        }
        if (rOff && !llvm::isa<llvm::Constant>(rhsValue)) {
          pR.offset =
              pR.offset.intersect(intervalForClosedVar(w.matrix, *rOff));
          if (pR.offset.isBottom()) {
            w.isBottom = true;
            return;
          }
          w.pointers[rhsValue] = pR;
        }
      }
    }
    return;
  }

  w.compactIfNearCapacity();
  if (w.isBottom)
    return;

  const Interval lhs = intervalForWorkingValue(w, lhsValue);
  const Interval rhs = intervalForWorkingValue(w, rhsValue);
  if (lhs.isBottom() || rhs.isBottom() || w.isBottom) {
    w.isBottom = true;
    return;
  }
  const unsigned opBw =
      lhsValue->getType()->isIntegerTy()
          ? lhsValue->getType()->getIntegerBitWidth()
          : 0;
  if (opBw == 1 && llvm::CmpInst::isSigned(predicate)) {
    if (lhs.isPoint() && rhs.isPoint()) {
      const int64_t lSigned = (*lhs.lo & 1) ? int64_t{-1} : int64_t{0};
      const int64_t rSigned = (*rhs.lo & 1) ? int64_t{-1} : int64_t{0};
      if (!evaluatePredicate(predicate, lSigned, rSigned))
        w.isBottom = true;
    }
    return;
  }

  if (lhs.isPoint() && rhs.isPoint()) {
    if (!evaluatePredicate(predicate, *lhs.lo, *rhs.lo))
      w.isBottom = true;
    return;
  }

  auto refineNotEqualConst = [&](const llvm::Value *v, const Interval &iv,
                                 int64_t c) {
    if (iv.isPoint() && iv.lo && *iv.lo == c) {
      w.isBottom = true;
      return;
    }
    if (iv.lo && *iv.lo == c) {
      if (c == std::numeric_limits<int64_t>::max())
        w.isBottom = true;
      else
        tightenWorkingInterval(w, v, Interval{c + 1, std::nullopt, false});
    } else if (iv.hi && *iv.hi == c) {
      if (c == std::numeric_limits<int64_t>::min())
        w.isBottom = true;
      else
        tightenWorkingInterval(w, v, Interval{std::nullopt, c - 1, false});
    }
  };

  if (llvm::CmpInst::isUnsigned(predicate)) {
    // Handle comparisons against constants even when the other operand is
    // unconstrained (e.g., x <u c with c >= 0 => 0 <= x < c).
    auto handleUnsignedConst = [&](const llvm::Value *varVal,
                                   const Interval &varIv, int64_t c,
                                   llvm::CmpInst::Predicate p) -> bool {
      switch (p) {
      case llvm::CmpInst::ICMP_ULT:
        if (c == 0) {
          w.isBottom = true;
          return true;
        }
        if (c > 0) {
          tightenWorkingInterval(w, varVal, Interval{0, c - 1, false});
          return true;
        }
        if (opBw > 1 && c == -1) {
          refineNotEqualConst(varVal, varIv, -1);
          return true;
        }
        return false;
      case llvm::CmpInst::ICMP_ULE:
        if (c >= 0) {
          tightenWorkingInterval(w, varVal, Interval{0, c, false});
          return true;
        }
        if (opBw > 1 && c == -1)
          return true; // x <=u UINT_MAX is always true
        return false;
      case llvm::CmpInst::ICMP_UGT:
        if (c == 0) {
          refineNotEqualConst(varVal, varIv, 0);
          return true;
        }
        if (opBw > 1 && c == -1) {
          w.isBottom = true;
          return true;
        }
        if (opBw > 1 && c < 0) {
          tightenWorkingInterval(w, varVal, Interval{c + 1, -1, false});
          return true;
        }
        return false;
      case llvm::CmpInst::ICMP_UGE:
        if (c == 0)
          return true; // x >=u 0 is always true
        if (opBw > 1 && c < 0) {
          tightenWorkingInterval(w, varVal, Interval{c, -1, false});
          return true;
        }
        return false;
      default:
        return false;
      }
    };

    if (const auto c = getConstant(rhsValue)) {
      if (handleUnsignedConst(lhsValue, lhs, *c, predicate))
        return;
    } else if (const auto c = getConstant(lhsValue)) {
      if (handleUnsignedConst(
              rhsValue, rhs, *c,
              llvm::CmpInst::getSwappedPredicate(predicate)))
        return;
    }

    const bool bothNonNeg =
        lhs.lo.has_value() && *lhs.lo >= 0 && rhs.lo.has_value() && *rhs.lo >= 0;
    const bool bothNeg = (opBw != 1) && lhs.hi.has_value() && *lhs.hi < 0 &&
                         rhs.hi.has_value() && *rhs.hi < 0;
    const bool lhsNonNegRhsNeg = (opBw != 1) && lhs.lo.has_value() &&
                                 *lhs.lo >= 0 && rhs.hi.has_value() &&
                                 *rhs.hi < 0;
    const bool lhsNegRhsNonNeg = (opBw != 1) && lhs.hi.has_value() &&
                                 *lhs.hi < 0 && rhs.lo.has_value() &&
                                 *rhs.lo >= 0;
    if (lhsNonNegRhsNeg) {
      if (predicate == llvm::CmpInst::ICMP_UGT ||
          predicate == llvm::CmpInst::ICMP_UGE)
        w.isBottom = true;
      return;
    }
    if (lhsNegRhsNonNeg) {
      if (predicate == llvm::CmpInst::ICMP_ULT ||
          predicate == llvm::CmpInst::ICMP_ULE)
        w.isBottom = true;
      return;
    }
    if (!bothNonNeg && !bothNeg) {
      // One-sided sign propagation: e.g. i <u n with n >= 0 implies 0 <= i < n.
      if (rhs.lo.has_value() && *rhs.lo >= 0 &&
          (predicate == llvm::CmpInst::ICMP_ULT ||
           predicate == llvm::CmpInst::ICMP_ULE)) {
        tightenWorkingInterval(w, lhsValue, Interval{0, std::nullopt, false});
        if (w.isBottom)
          return;
      } else if (lhs.lo.has_value() && *lhs.lo >= 0 &&
                 (predicate == llvm::CmpInst::ICMP_UGT ||
                  predicate == llvm::CmpInst::ICMP_UGE)) {
        tightenWorkingInterval(w, rhsValue, Interval{0, std::nullopt, false});
        if (w.isBottom)
          return;
      } else if (opBw != 1 && rhs.hi.has_value() && *rhs.hi < 0 &&
                 (predicate == llvm::CmpInst::ICMP_UGT ||
                  predicate == llvm::CmpInst::ICMP_UGE)) {
        tightenWorkingInterval(w, lhsValue, Interval{std::nullopt, -1, false});
        if (w.isBottom)
          return;
      } else if (opBw != 1 && lhs.hi.has_value() && *lhs.hi < 0 &&
                 (predicate == llvm::CmpInst::ICMP_ULT ||
                  predicate == llvm::CmpInst::ICMP_ULE)) {
        tightenWorkingInterval(w, rhsValue, Interval{std::nullopt, -1, false});
        if (w.isBottom)
          return;
      } else {
        return;
      }
    }
  }

  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    if (const auto c = getConstant(lhsValue)) {
      tightenWorkingInterval(w, rhsValue, Interval::point(*c));
      return;
    }
    if (const auto c = getConstant(rhsValue)) {
      tightenWorkingInterval(w, lhsValue, Interval::point(*c));
      return;
    }
    {
      auto l = ensureVar(w, lhsValue);
      auto r = ensureVar(w, rhsValue);
      if (l && r) {
        tightenDifference(w, *l, *r, 0);
        tightenDifference(w, *r, *l, 0);
      }
      return;
    }
  case llvm::CmpInst::ICMP_NE:
    if (lhsValue == rhsValue && !llvm::isa<llvm::UndefValue>(lhsValue) &&
        !llvm::isa<llvm::PoisonValue>(lhsValue)) {
      w.isBottom = true;
      return;
    }
    if (const auto c = getConstant(rhsValue)) {
      refineNotEqualConst(lhsValue, lhs, *c);
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      refineNotEqualConst(rhsValue, rhs, *c);
      return;
    }
    {
      auto l = getVarIndex(w, lhsValue);
      auto r = getVarIndex(w, rhsValue);
      if (l && r) {
        w.ensureClosed();
        if (w.isBottom)
          return;
        auto upperLMinusR = w.matrix.get(2 * (*r), 2 * (*l));
        auto upperRMinusL = w.matrix.get(2 * (*l), 2 * (*r));
        const bool lLeR = upperLMinusR && *upperLMinusR <= 0;
        const bool rLeL = upperRMinusL && *upperRMinusL <= 0;
        if (lLeR && rLeL) {
          w.isBottom = true;
        } else if (lLeR) {
          tightenDifference(w, *l, *r, -1);
        } else if (rLeL) {
          tightenDifference(w, *r, *l, -1);
        }
      }
      return;
    }
  case llvm::CmpInst::ICMP_SLT:
  case llvm::CmpInst::ICMP_ULT:
    if (const auto c = getConstant(rhsValue)) {
      if (*c == std::numeric_limits<int64_t>::min()) {
        w.isBottom = true;
        return;
      }
      tightenWorkingInterval(w, lhsValue,
                             Interval{std::nullopt, *c - 1, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      if (*c == std::numeric_limits<int64_t>::max()) {
        w.isBottom = true;
        return;
      }
      tightenWorkingInterval(w, rhsValue,
                             Interval{*c + 1, std::nullopt, false});
      return;
    }
    addDifferenceConstraintInto(w, lhsValue, rhsValue, -1);
    return;
  case llvm::CmpInst::ICMP_SLE:
  case llvm::CmpInst::ICMP_ULE:
    if (const auto c = getConstant(rhsValue)) {
      tightenWorkingInterval(w, lhsValue, Interval{std::nullopt, *c, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      tightenWorkingInterval(w, rhsValue, Interval{*c, std::nullopt, false});
      return;
    }
    addDifferenceConstraintInto(w, lhsValue, rhsValue, 0);
    return;
  case llvm::CmpInst::ICMP_SGT:
  case llvm::CmpInst::ICMP_UGT:
    if (const auto c = getConstant(rhsValue)) {
      if (*c == std::numeric_limits<int64_t>::max()) {
        w.isBottom = true;
        return;
      }
      tightenWorkingInterval(w, lhsValue,
                             Interval{*c + 1, std::nullopt, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      if (*c == std::numeric_limits<int64_t>::min()) {
        w.isBottom = true;
        return;
      }
      tightenWorkingInterval(w, rhsValue,
                             Interval{std::nullopt, *c - 1, false});
      return;
    }
    addDifferenceConstraintInto(w, rhsValue, lhsValue, -1);
    return;
  case llvm::CmpInst::ICMP_SGE:
  case llvm::CmpInst::ICMP_UGE:
    if (const auto c = getConstant(rhsValue)) {
      tightenWorkingInterval(w, lhsValue, Interval{*c, std::nullopt, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      tightenWorkingInterval(w, rhsValue, Interval{std::nullopt, *c, false});
      return;
    }
    addDifferenceConstraintInto(w, rhsValue, lhsValue, 0);
    return;
  default:
    return;
  }
}

void refineForConditionInto(WorkingOctagon &w, const llvm::Value *condition,
                            bool truthy,
                            const HeapRegionOracle *oracle = nullptr,
                            const llvm::DataLayout *dl = nullptr,
                            unsigned depth = 0) {
  if (w.isBottom || !condition)
    return;
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
    if ((!constant->isZero()) != truthy)
      w.isBottom = true;
    return;
  }
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
    refineForPredicateInto(w, *cmp, truthy, oracle, dl);
    if (!w.isBottom &&
        !propagateComparison(
            *cmp, truthy,
            [&](const llvm::Value *v) { return intervalForWorkingValue(w, v); },
            [&](const llvm::Value *v, const Interval &iv) {
              tightenWorkingInterval(w, v, iv);
              w.ensureClosed();
              return !w.isBottom;
            }))
      w.isBottom = true;
    if (w.isBottom)
      return;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(condition)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if (bo->getOpcode() == llvm::Instruction::And && truthy) {
        refineForConditionInto(w, bo->getOperand(0), true, oracle, dl,
                               depth + 1);
        refineForConditionInto(w, bo->getOperand(1), true, oracle, dl,
                               depth + 1);
        if (w.isBottom)
          return;
      } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
        refineForConditionInto(w, bo->getOperand(0), false, oracle, dl,
                               depth + 1);
        refineForConditionInto(w, bo->getOperand(1), false, oracle, dl,
                               depth + 1);
        if (w.isBottom)
          return;
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0))) {
          if (c0->getBitWidth() == 1) {
            refineForConditionInto(w, bo->getOperand(1),
                                   c0->isOne() ? !truthy : truthy, oracle, dl,
                                   depth + 1);
            if (w.isBottom)
              return;
          }
        } else if (const auto *c1 =
                       llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
          if (c1->getBitWidth() == 1) {
            refineForConditionInto(w, bo->getOperand(0),
                                   c1->isOne() ? !truthy : truthy, oracle, dl,
                                   depth + 1);
            if (w.isBottom)
              return;
          }
        }
      }
    }
  } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(condition)) {
    if (zext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      refineForConditionInto(w, zext->getOperand(0), truthy, oracle, dl,
                             depth + 1);
      if (!w.isBottom)
        tightenWorkingInterval(w, condition, Interval::point(truthy ? 1 : 0));
      return;
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      refineForConditionInto(w, sext->getOperand(0), truthy, oracle, dl,
                             depth + 1);
      if (!w.isBottom)
        tightenWorkingInterval(w, condition, Interval::point(truthy ? -1 : 0));
      return;
    }
  }

  if (!truthy || condition->getType()->isIntegerTy(1)) {
    tightenWorkingInterval(w, condition, Interval::point(truthy ? 1 : 0));
    return;
  }

  const Interval cur = intervalForWorkingValue(w, condition);
  if (cur.isPoint() && cur.lo && *cur.lo == 0)
    w.isBottom = true;
}

void refineForSwitchInto(const Transition &t, WorkingOctagon &w,
                         const llvm::SwitchInst &switchInst) {
  const Interval condition =
      intervalForWorkingValue(w, switchInst.getCondition());
  if (w.isBottom)
    return;
  const llvm::BasicBlock *target = t.target;
  if (!target)
    return;

  if (switchInst.getDefaultDest() == target) {
    if (condition.isPoint() && condition.lo.has_value()) {
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        const auto val = getConstant(caseHandle.getCaseValue());
        if (!val.has_value())
          continue;
        if (*condition.lo == *val) {
          w.isBottom = true;
          return;
        }
      }
    } else if (condition.lo.has_value() && condition.hi.has_value() &&
               static_cast<uint64_t>(*condition.hi) -
                       static_cast<uint64_t>(*condition.lo) <=
                   256) {
      std::vector<int64_t> nonDefaultVals;
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        if (const auto val = getConstant(caseHandle.getCaseValue()))
          nonDefaultVals.push_back(*val);
      }
      if (!nonDefaultVals.empty()) {
        std::sort(nonDefaultVals.begin(), nonDefaultVals.end());
        nonDefaultVals.erase(
            std::unique(nonDefaultVals.begin(), nonDefaultVals.end()),
            nonDefaultVals.end());
        std::optional<int64_t> minMiss, maxMiss;
        for (int64_t v = *condition.lo;; ++v) {
          if (!std::binary_search(nonDefaultVals.begin(), nonDefaultVals.end(),
                                  v)) {
            if (!minMiss)
              minMiss = v;
            maxMiss = v;
          }
          if (v == *condition.hi)
            break;
        }
        if (!minMiss) {
          w.isBottom = true;
          return;
        }
        if (*minMiss != *condition.lo || *maxMiss != *condition.hi) {
          tightenWorkingInterval(w, switchInst.getCondition(),
                                 Interval{*minMiss, *maxMiss, false});
        }
      }
    }
    return;
  }

  Interval hull = Interval::bottom();
  bool targetIsCase = false;
  bool hasPointMatch = false;
  for (const auto &caseHandle : switchInst.cases()) {
    if (caseHandle.getCaseSuccessor() != target)
      continue;
    targetIsCase = true;
    const auto val = getConstant(caseHandle.getCaseValue());
    if (!val.has_value())
      return;
    hull = hull.join(Interval::point(*val));
    if (condition.isPoint() && condition.lo.has_value() &&
        *condition.lo == *val)
      hasPointMatch = true;
  }

  if (!targetIsCase)
    return;
  if (condition.isPoint() && condition.lo.has_value() && !hasPointMatch) {
    w.isBottom = true;
    return;
  }
  const Interval refined = condition.intersect(hull);
  if (refined.isBottom()) {
    w.isBottom = true;
    return;
  }
  tightenWorkingInterval(w, switchInst.getCondition(), refined);
}

void refineForTakenEdgeInto(const Transition &t, WorkingOctagon &w,
                            const HeapRegionOracle *oracle,
                            const llvm::DataLayout *dl) {
  if (w.isBottom || !t.source || t.stopBefore != nullptr ||
      !t.landsAtBlockEntry())
    return;
  const llvm::Instruction *terminator = t.source->getTerminator();
  if (const auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator)) {
    if (!branch->isConditional())
      return;
    if (branch->getSuccessor(0) == branch->getSuccessor(1)) {
      if (branch->getSuccessor(0) != t.target)
        w.isBottom = true;
      return;
    }
    if (branch->getSuccessor(0) == t.target)
      refineForConditionInto(w, branch->getCondition(), true, oracle, dl);
    else if (branch->getSuccessor(1) == t.target)
      refineForConditionInto(w, branch->getCondition(), false, oracle, dl);
    else
      w.isBottom = true;
    return;
  }
  if (const auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(terminator))
    refineForSwitchInto(t, w, *switchInst);
}

OctagonState projectCallState(const Transition &t,
                              const OctagonState &callerState,
                              const HeapRegionOracle *oracle,
                              const llvm::DataLayout *dl,
                              std::size_t maxRelationalVars = kMaxOctagonVars) {
  if (callerState.isBottom() || callerState.hasNegativeSelfLoop() || !t.call ||
      !t.callee)
    return callerState.isBottom() || callerState.hasNegativeSelfLoop()
               ? OctagonState(true)
               : callerState;
  WorkingOctagon projected{OctagonState(false), maxRelationalVars};
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const OctagonMatrix &callerClosed = callerState.closedMatrix();

  auto isLocalToEither = [&](const llvm::Value *v) {
    return isFunctionLocalValue(caller, v) ||
           isFunctionLocalValue(t.callee, v);
  };

  std::vector<std::pair<std::size_t, std::size_t>> copiedPairs;
  for (const auto &kv : callerState.varToIndex()) {
    if (!isLocalToEither(kv.first)) {
      if (auto dst = ensureVar(projected, kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
      else
        projected.overflowIntervals[kv.first] =
            intervalForClosedVar(callerClosed, kv.second);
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
    if (auto dst = ensureRegionVar(projected, kv.first))
      copiedPairs.emplace_back(kv.second, *dst);
  }
  for (const auto &kv : callerState.ptrOffsetToIndex()) {
    if (!isLocalToEither(kv.first)) {
      if (auto dst = ensurePtrOffsetVar(projected, kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
    }
  }
  for (const auto &kv : callerState.allocSizeToIndex()) {
    if (!isLocalToEither(kv.first)) {
      if (auto dst = ensureAllocSizeVar(projected, kv.first))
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

  // Bind formal arguments before copying caller octagonal relations so
  // pairwise constraints (±arg_i ± arg_j <= c, formal_p.offset vs formal_i,
  // formal vs non-local region cells, and duplicate actuals foo(x, x)) are
  // preserved into the callee entry state.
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
        assignWorkingConstant(projected, &formal, 0);
      } else {
        auto srcOffIt = actual ? callerState.ptrOffsetToIndex().find(actual)
                               : callerState.ptrOffsetToIndex().end();
        if (srcOffIt != callerState.ptrOffsetToIndex().end()) {
          if (auto oi = ensurePtrOffsetVar(projected, &formal)) {
            copiedPairs.emplace_back(srcOffIt->second, *oi);
            if (!pv.offset.isTop())
              postTighten.emplace_back(*oi, pv.offset);
          }
        } else if (!pv.offset.isTop()) {
          if (auto oi = ensurePtrOffsetVar(projected, &formal))
            postTighten.emplace_back(*oi, pv.offset);
        }
        auto srcAllocIt = actual ? callerState.allocSizeToIndex().find(actual)
                                 : callerState.allocSizeToIndex().end();
        if (srcAllocIt != callerState.allocSizeToIndex().end()) {
          if (auto ai = ensureAllocSizeVar(projected, &formal)) {
            copiedPairs.emplace_back(srcAllocIt->second, *ai);
            if (!pv.allocBytes.isTop())
              postTighten.emplace_back(*ai, pv.allocBytes);
          }
        } else if (!pv.allocBytes.isTop()) {
          if (auto ai = ensureAllocSizeVar(projected, &formal))
            postTighten.emplace_back(*ai, pv.allocBytes);
        }
      }
    } else if (actual && !llvm::isa<llvm::Constant>(actual)) {
      auto srcIt = callerState.varToIndex().find(actual);
      if (srcIt != callerState.varToIndex().end()) {
        if (auto dst = ensureVar(projected, &formal)) {
          copiedPairs.emplace_back(srcIt->second, *dst);
        } else {
          assignWorkingInterval(projected, &formal,
                                intervalForValue(callerState, actual));
        }
      } else {
        assignWorkingInterval(projected, &formal,
                              intervalForValue(callerState, actual));
      }
    } else {
      assignWorkingInterval(projected, &formal,
                            intervalForValue(callerState, actual));
    }
    ++actualIndex;
  }

  if (!copiedPairs.empty() && callerClosed.dim() > 0) {
    std::vector<std::vector<std::size_t>> callerNodeToDsts(callerClosed.dim());
    for (const auto &p : copiedPairs) {
      if (2 * p.first + 1 < callerClosed.dim()) {
        callerNodeToDsts[2 * p.first].push_back(2 * p.second);
        callerNodeToDsts[2 * p.first + 1].push_back(2 * p.second + 1);
      }
    }
    for (std::size_t srcNode = 0; srcNode < callerClosed.dim(); ++srcNode) {
      const auto &dstRows = callerNodeToDsts[srcNode];
      if (dstRows.empty())
        continue;
      if (dstRows.size() > 1) {
        for (std::size_t d1 : dstRows) {
          for (std::size_t d2 : dstRows) {
            if (d1 != d2)
              projected.matrix.setMin(d1, d2, 0);
          }
        }
      }
      callerClosed.forEachRowEntry(
          srcNode, [&](std::size_t col, int64_t val) {
            if (col >= callerNodeToDsts.size())
              return;
            const auto &dstCols = callerNodeToDsts[col];
            if (dstCols.empty())
              return;
            for (std::size_t dRow : dstRows) {
              for (std::size_t dCol : dstCols)
                projected.matrix.setMin(dRow, dCol, val);
            }
          });
    }
    projected.isClosed = false;
  }

  for (const auto &kv : postTighten) {
    tightenIndexInterval(projected, kv.first, kv.second);
    if (projected.isBottom)
      return OctagonState(true);
  }
  return std::move(projected).toState(/*closeAndCheck=*/true);
}

Interval returnedInterval(const llvm::Function &callee,
                          const OctagonState &calleeSummary) {
  if (!callee.empty()) {
    const llvm::Value *retSlot = &callee.getEntryBlock();
    if (calleeSummary.varToIndex().count(retSlot) > 0 ||
        calleeSummary.overflowIntervals().count(retSlot) > 0)
      return intervalForValue(calleeSummary, retSlot);
  }
  Interval result = Interval::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const Interval value =
        intervalForValue(calleeSummary, ret->getReturnValue());
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : Interval::top();
}

PointerAbstractValue returnedPointer(const llvm::Function &callee,
                                     const OctagonState &calleeSummary,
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

OctagonState mergeReturnState(const Transition &t,
                              const OctagonState &callerState,
                              const OctagonState &calleeSummary,
                              const HeapRegionOracle *oracle,
                              const llvm::DataLayout *dl,
                              std::size_t maxRelationalVars = kMaxOctagonVars) {
  if (callerState.isBottom() || callerState.hasNegativeSelfLoop() ||
      calleeSummary.isBottom() || calleeSummary.hasNegativeSelfLoop())
    return OctagonState(true);
  WorkingOctagon out(callerState, maxRelationalVars);
  out.ensureClosed();
  if (out.isBottom)
    return OctagonState(true);

  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  for (const auto &kv : calleeSummary.varToIndex()) {
    if (!isFunctionLocalValue(callee, kv.first))
      assignWorkingInterval(out, kv.first,
                            intervalForValue(calleeSummary, kv.first));
  }
  for (const auto &kv : calleeSummary.overflowIntervals()) {
    if (!isFunctionLocalValue(callee, kv.first))
      assignWorkingInterval(out, kv.first, kv.second);
  }
  for (const auto &kv : calleeSummary.pointers()) {
    if (!isFunctionLocalValue(callee, kv.first)) {
      const PointerAbstractValue pv =
          resolveStatePointerValue(calleeSummary, kv.first, oracle, dl, callee);
      assignWorkingPtrCopy(out, kv.first, nullptr, pv);
    }
  }
  out.memory.clear();
  for (const auto &kv : calleeSummary.memory()) {
    if (!isFunctionLocalValue(callee, kv.first) && !kv.second.isTop())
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
    // A summary cannot establish caller-private facts even when the caller
    // has no saved entry for that region. Filter both private frames first,
    // then restore only facts actually present in the caller's original state.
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
  // Restore the entire conjunction for a private region. Replaying stores
  // would erase exact cells and previous summaries of other element widths.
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

  const OctagonMatrix &sumClosed = calleeSummary.closedMatrix();
  std::vector<std::pair<std::size_t, std::size_t>> importedPairs;
  for (const auto &kv : calleeSummary.regionToIndex()) {
    if (oracle && callee && oracle->isLocalAllocaOf(kv.first.regionId, *callee))
      continue;
    if (oracle && caller &&
        oracle->isStrictlyLocalTo(kv.first.regionId, *caller))
      continue;
    if (auto dstIdx = ensureRegionVar(out, kv.first)) {
      setIndexInterval(out, *dstIdx,
                       intervalForClosedVar(sumClosed, kv.second));
      importedPairs.emplace_back(kv.second, *dstIdx);
    }
  }
  for (const auto &p1 : importedPairs) {
    for (const auto &p2 : importedPairs) {
      for (int s1 = 0; s1 < 2; ++s1) {
        for (int s2 = 0; s2 < 2; ++s2) {
          if (auto c = sumClosed.get(2 * p1.first + s1, 2 * p2.first + s2)) {
            out.matrix.setMin(2 * p1.second + s1, 2 * p2.second + s2, *c);
            out.isClosed = false;
          }
        }
      }
    }
  }

  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    if (t.call->getType()->isPointerTy()) {
      const PointerAbstractValue rp =
          returnedPointer(*callee, calleeSummary, oracle, dl);
      assignWorkingPtrCopy(out, t.call, nullptr, rp);
      if (rp.isDefinitelyNull())
        assignWorkingConstant(out, t.call, 0);
      else
        havocWorkingVar(out, t.call);
    } else {
      assignWorkingInterval(out, t.call,
                            returnedInterval(*callee, calleeSummary));
    }
  }
  return std::move(out).toState(/*closeAndCheck=*/true);
}

} // namespace

const HeapRegionOracle *
OctagonDomain::resolveOracle(const llvm::Module *M) const {
  if (oracle_)
    return oracle_;
  if (!aliasAnalysis_ || !M)
    return nullptr;
  if (!ownedOracle_ || ownedOracleModule_ != M) {
    ownedOracle_ = std::make_shared<HeapRegionOracle>(*M, aliasAnalysis_);
    ownedOracleModule_ = M;
  }
  return ownedOracle_.get();
}

OctagonState OctagonDomain::applyBlockTransfer(llvm::BasicBlock *bb,
                                               const OctagonState &in) const {
  return applyBlockTransfer(bb, in, nullptr, nullptr);
}

void applyBlockTransferInto(WorkingOctagon &out, llvm::BasicBlock *bb,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore,
                            const HeapRegionOracle *O) {
  if (out.isBottom)
    return;

  const llvm::Function &F = *bb->getParent();
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();

  auto resolveMemoryTargets = [&](const llvm::Instruction *ctxInst,
                                  const llvm::Value *ptr, uint64_t accessBytes,
                                  llvm::Type *accessType, bool /*isWrite*/,
                                  std::vector<RegionKey> &targetsOut) -> bool {
    if (!O)
      return false;
    const PointerAbstractValue pv =
        resolveWorkingPointerValue(out, ptr, O, &dl, &F);
    ResolvedAccess ra =
        O->resolveAccess(F, ctxInst, ptr, accessBytes, accessType);
    if (ra.kind == AccessResolutionKind::NullOnly || pv.isDefinitelyNull()) {
      targetsOut.clear();
      return true;
    }
    if (ra.kind == AccessResolutionKind::ExactTargets && !ra.targets.empty()) {
      targetsOut.reserve(ra.targets.size() * 2);
      for (RegionKey rk : ra.targets) {
        if (pv.kind == PointerAbstractValue::BaseKind::KnownSet &&
            !pv.regionIds.empty()) {
          uint32_t matchedRecent = 0;
          bool hasSummaryItself = pv.regionIds.count(rk.regionId) > 0;
          bool hasMultipleMatching = false;
          for (uint32_t prid : pv.regionIds) {
            if (const RegionMeta *rm = O->getRegionMeta(prid)) {
              if (rm->isRecentInstance &&
                  rm->pairedSummaryRegionId == rk.regionId) {
                if (matchedRecent == 0)
                  matchedRecent = prid;
                else
                  hasMultipleMatching = true;
              }
            }
          }
          if (!hasSummaryItself && matchedRecent != 0 && !hasMultipleMatching) {
            const bool singleLiveRecent =
                (pv.regionIds.size() == 1 && !pv.mayBeNull &&
                 *pv.regionIds.begin() == matchedRecent);
            rk.regionId = matchedRecent;
            if (rk.offset < 0 && singleLiveRecent && pv.offset.isPoint() &&
                pv.offset.lo && *pv.offset.lo >= 0 && accessBytes > 0) {
              rk.offset = *pv.offset.lo;
              rk.size = accessBytes;
            }
            rk.isSummary = (!singleLiveRecent || rk.offset < 0 || rk.size == 0);
            targetsOut.push_back(rk);
          } else {
            if (hasSummaryItself && rk.offset < 0 && pv.regionIds.size() == 1 &&
                !pv.mayBeNull && *pv.regionIds.begin() == rk.regionId &&
                pv.offset.isPoint() && pv.offset.lo && *pv.offset.lo >= 0 &&
                accessBytes > 0) {
              rk.offset = *pv.offset.lo;
              rk.size = accessBytes;
            }
            if (hasSummaryItself || matchedRecent == 0)
              targetsOut.push_back(rk);
            for (uint32_t prid : pv.regionIds) {
              if (const RegionMeta *rm = O->getRegionMeta(prid)) {
                if (rm->isRecentInstance &&
                    rm->pairedSummaryRegionId == rk.regionId) {
                  RegionKey rkRecent = rk;
                  rkRecent.regionId = prid;
                  rkRecent.isSummary = true;
                  targetsOut.push_back(rkRecent);
                }
              }
            }
          }
        } else {
          targetsOut.push_back(rk);
          if (auto rId = O->findRecentRegion(rk.regionId)) {
            RegionKey rkRecent = rk;
            rkRecent.regionId = *rId;
            rkRecent.isSummary = true;
            targetsOut.push_back(rkRecent);
          }
        }
      }
      return true;
    }
    if (pv.kind == PointerAbstractValue::BaseKind::KnownSet &&
        !pv.regionIds.empty()) {
      const bool singleBase = pv.regionIds.size() == 1 && !pv.mayBeNull;
      const bool constOff = pv.offset.isPoint() && pv.offset.lo &&
                            *pv.offset.lo >= 0 && accessBytes > 0;
      for (uint32_t rid : pv.regionIds) {
        const RegionMeta *rm = O->getRegionMeta(rid);
        RegionKey rk;
        rk.regionId = rid;
        if (singleBase && constOff) {
          rk.offset = *pv.offset.lo;
          rk.size = accessBytes;
          rk.isSummary = rm && rm->isRecentInstance
                             ? false
                             : !O->isSingleLiveObjectRegion(rid);
        } else {
          rk.offset = -1;
          rk.size = 0;
          rk.isSummary = true;
        }
        targetsOut.push_back(rk);
      }
      return true;
    }
    return false;
  };

  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O) {
      if (CB.getType()->isPointerTy())
        havocWorkingPtrVars(out, &CB);
      else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64)
        havocWorkingVar(out, &CB);
      return;
    }
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      havocNonConfinedWorkingRegions(out, F, O);
    } else if (!eff.modifiedRegions.empty()) {
      std::vector<RegionKey> expanded = eff.modifiedRegions;
      for (const RegionKey &mk : eff.modifiedRegions) {
        if (auto rId = O->findRecentRegion(mk.regionId))
          expanded.push_back(RegionKey{*rId, mk.offset, mk.size, true});
      }
      out.regionMemory.havocRegions(expanded);
      out.pointerRegionMemory.havocRegions(expanded);
      for (const RegionKey &mk : expanded) {
        out.zeroInitRegions.erase(mk.regionId);
        relaxOverlappingRegionVars(out, mk, /*keepExact=*/false);
        if (out.isBottom)
          return;
      }
    }
    if (eff.updatesOptind && eff.optindRegion) {
      const Interval optIv{1, std::nullopt, false};
      out.regionMemory.strongUpdate(*eff.optindRegion, optIv);
      if (auto ri = ensureRegionVar(out, *eff.optindRegion))
        setIndexInterval(out, *ri, optIv);
    }
    if (CB.getType()->isPointerTy()) {
      if (eff.returnsFreshAllocation) {
        const auto ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, CB);
        if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && ra.targets.front().isValid()) {
          summaryId = ra.targets.front().regionId;
        }
        uint32_t effectiveRid = 0;
        if (summaryId) {
          const bool needRecency =
              ra.kind != AccessResolutionKind::ExactTargets ||
              ra.targets.empty() || ra.targets.front().isSummary;
          if (needRecency) {
            const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
            if (recentId != 0) {
              foldRecencyForWorkingRegion(out, *summaryId, recentId);
              if (out.isBottom)
                return;
              effectiveRid = recentId;
            } else {
              effectiveRid = *summaryId;
            }
          } else {
            effectiveRid = *summaryId;
          }
          havocWorkingRegionId(out, effectiveRid);
          if (out.isBottom)
            return;
          if (eff.returnsZeroInitialized) {
            out.zeroInitRegions.insert(effectiveRid);
            out.regionMemory.setSmashed(effectiveRid, Interval::point(0), 0);
            out.pointerRegionMemory.setSmashed(
                effectiveRid, PointerAbstractValue::nullPtr(), 0);
          }
        }
        Interval allocIv = Interval::top();
        const llvm::Value *directSzVar = nullptr;
        if (eff.freshAllocSizeBytes.has_value() &&
            *eff.freshAllocSizeBytes <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          allocIv =
              Interval::point(static_cast<int64_t>(*eff.freshAllocSizeBytes));
        } else {
          auto bindSizeArg = [&](unsigned idx) {
            if (idx >= CB.arg_size())
              return;
            const llvm::Value *v = CB.getArgOperand(idx);
            if (!v->getType()->isIntegerTy() ||
                v->getType()->getIntegerBitWidth() > 64)
              return;
            Interval iv = intervalForWorkingValue(out, v);
            if (!iv.isBottom() && iv.lo && *iv.lo >= 0) {
              allocIv = iv;
              if (!llvm::isa<llvm::Constant>(v))
                directSzVar = v;
            }
          };
          const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(CB);
          if (args.countArgIdx >= 0 && args.sizeArgIdx >= 0) {
            const llvm::Value *v0 =
                CB.getArgOperand(static_cast<unsigned>(args.countArgIdx));
            const llvm::Value *v1 =
                CB.getArgOperand(static_cast<unsigned>(args.sizeArgIdx));
            const Interval a0 = intervalForWorkingValue(out, v0);
            const Interval a1 = intervalForWorkingValue(out, v1);
            if (!a0.isBottom() && a0.lo && *a0.lo >= 0 && !a1.isBottom() &&
                a1.lo && *a1.lo >= 0) {
              allocIv = a0.multiply(a1);
              if (a1.isPoint() && a1.lo && *a1.lo == 1 &&
                  !llvm::isa<llvm::Constant>(v0))
                directSzVar = v0;
              else if (a0.isPoint() && a0.lo && *a0.lo == 1 &&
                       !llvm::isa<llvm::Constant>(v1))
                directSzVar = v1;
            }
          } else if (args.sizeArgIdx >= 0) {
            bindSizeArg(static_cast<unsigned>(args.sizeArgIdx));
          }
        }
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        const PointerAbstractValue pv = PointerAbstractValue::singleton(
            effectiveRid, Interval::point(0), allocIv, pof.mayBeNull);
        out.pointers[&CB] = pv;
        if (directSzVar) {
          if (auto oi = ensurePtrOffsetVar(out, &CB))
            setIndexConstant(out, *oi, 0);
          if (auto ai = ensureAllocSizeVar(out, &CB)) {
            if (!allocIv.isTop())
              setIndexInterval(out, *ai, allocIv);
            else
              out.matrix.relaxVarInPlace(*ai);
            if (auto sv = ensureVar(out, directSzVar)) {
              setDifferenceMin(out.matrix, *ai, *sv, 0);
              setDifferenceMin(out.matrix, *sv, *ai, 0);
              out.isClosed = false;
            }
          }
        } else {
          havocWorkingPtrVars(out, &CB);
          out.pointers[&CB] = pv;
        }
      } else if (eff.returnsAliasToArg0 && CB.arg_size() >= 1) {
        const llvm::Value *arg0 = CB.getArgOperand(0);
        PointerAbstractValue pv =
            resolveWorkingPointerValue(out, arg0, O, &dl, &F);
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        if (!pv.isBottom()) {
          if (eff.returnsAliasSubpointer && !pv.isDefinitelyNull()) {
            pv.offset = pv.offset.add(Interval{0, std::nullopt, false});
          }
          if (eff.returnsArg0OrNull) {
            if (!pv.isDefinitelyNull())
              pv.mayBeNull = pof.mayBeNull;
          } else if (!pof.mayBeNull) {
            pv.mayBeNull = false;
          }
        }
        assignWorkingPtrCopy(out, &CB,
                             eff.returnsAliasSubpointer ? nullptr : arg0, pv);
      } else {
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = pof.mayBeNull;
        if (pv.isTop())
          havocWorkingPtrVars(out, &CB);
        else {
          out.pointers[&CB] = pv;
          syncPointerIntervalsToMatrix(out, &CB, pv);
        }
      }
    } else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64) {
      Interval retIv = Interval::top();
      if (eff.returnIntMin.has_value())
        retIv.lo = *eff.returnIntMin;
      if (eff.returnIntMax.has_value())
        retIv.hi = *eff.returnIntMax;
      if (eff.returnIntMaxArgIdx >= 0 &&
          static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB.arg_size()) {
        const Interval argIv = intervalForWorkingValue(
            out,
            CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
        }
      }
      assignWorkingInterval(out, &CB, retIv);
    }
  };

  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    out.compactIfNearCapacity();
    if (out.isBottom)
      return;
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      havocAllWorkingMemory(out);
    }
    if (I.getType()->isVoidTy()) {
      if (O && llvm::isa<llvm::StoreInst>(&I)) {
        auto *SI = llvm::cast<llvm::StoreInst>(&I);
        const llvm::Value *ptr = SI->getPointerOperand();
        const llvm::Value *valOp = SI->getValueOperand();
        llvm::Type *valTy = valOp->getType();
        const auto ts = dl.getTypeStoreSize(valTy);
        if (ts.isScalable()) {
          havocNonConfinedWorkingRegions(out, F, O);
          if (out.isBottom)
            return;
        } else {
          std::vector<RegionKey> targets;
          if (!resolveMemoryTargets(&I, ptr, ts.getFixedSize(), valTy,
                                    /*isWrite=*/true, targets)) {
            havocNonConfinedWorkingRegions(out, F, O);
            if (out.isBottom)
              return;
          } else {
            Interval valIv = Interval::top();
            PointerAbstractValue pvStore = PointerAbstractValue::top();
            bool storeNullPtr = false;
            if (!SI->isVolatile()) {
              if (valTy->isIntegerTy()) {
                valIv = intervalForWorkingValue(out, valOp);
              } else if (valTy->isPointerTy()) {
                pvStore = resolveWorkingPointerValue(out, valOp, O, &dl, &F);
                if (pvStore.isDefinitelyNull()) {
                  valIv = Interval::point(0);
                  storeNullPtr = true;
                }
              }
            }
            if (out.isBottom || valIv.isBottom() || pvStore.isBottom()) {
              out.isBottom = true;
              return;
            }

            if (targets.size() == 1 && targets.front().isSingletonScalar()) {
              const RegionKey &k = targets.front();
              out.zeroInitRegions.erase(k.regionId);
              relaxOverlappingRegionVars(out, k, /*keepExact=*/false);
              if (out.isBottom)
                return;
              if (!SI->isVolatile() && valTy->isPointerTy()) {
                out.pointerRegionMemory.strongUpdate(k, pvStore);
                if (storeNullPtr) {
                  out.regionMemory.strongUpdate(k, valIv);
                  if (auto ri = ensureRegionVar(out, k))
                    setIndexInterval(out, *ri, valIv);
                } else {
                  out.regionMemory.havocRegions(targets);
                }
              } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
                out.regionMemory.strongUpdate(k, valIv);
                out.pointerRegionMemory.havocRegions(targets);
                if (auto ri = ensureRegionVar(out, k)) {
                  setIndexInterval(out, *ri, valIv);
                  if (valOp && !llvm::isa<llvm::Constant>(valOp)) {
                    if (auto si = ensureVar(out, valOp)) {
                      setDifferenceMin(out.matrix, *ri, *si, 0);
                      setDifferenceMin(out.matrix, *si, *ri, 0);
                      out.isClosed = false;
                    }
                  }
                }
              } else {
                out.regionMemory.havocRegions(targets);
                out.pointerRegionMemory.havocRegions(targets);
              }
            } else if (!targets.empty()) {
              if (!SI->isVolatile() && valTy->isPointerTy()) {
                for (const RegionKey &rk : targets) {
                  out.zeroInitRegions.erase(rk.regionId);
                  relaxOverlappingRegionVars(out, rk, /*keepExact=*/false);
                  if (out.isBottom)
                    return;
                }
                out.pointerRegionMemory.store(targets, pvStore);
                if (storeNullPtr) {
                  out.regionMemory.store(targets, valIv);
                } else {
                  out.regionMemory.havocRegions(targets);
                }
              } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
                std::vector<Interval> oldVals;
                oldVals.reserve(targets.size());
                for (const RegionKey &rk : targets) {
                  oldVals.push_back(intervalForWorkingRegion(out, rk));
                  if (out.isBottom)
                    return;
                }
                out.pointerRegionMemory.havocRegions(targets);
                for (std::size_t ti = 0; ti < targets.size(); ++ti) {
                  const RegionKey &rk = targets[ti];
                  out.zeroInitRegions.erase(rk.regionId);
                  relaxOverlappingRegionVars(out, rk, /*keepExact=*/false);
                  if (out.isBottom)
                    return;
                  const Interval &oldIv = oldVals[ti];
                  if (oldIv.isTop()) {
                    out.regionMemory.weakUpdate(rk, valIv);
                  } else {
                    const Interval joined = oldIv.join(valIv);
                    out.regionMemory.weakUpdate(rk, joined);
                    if (out.regionMemory.lookup(rk).isTop() &&
                        !joined.isTop() && rk.isValid()) {
                      out.regionMemory.strongUpdate(rk, joined);
                    }
                  }
                }
              } else {
                for (const RegionKey &rk : targets) {
                  out.zeroInitRegions.erase(rk.regionId);
                  relaxOverlappingRegionVars(out, rk, /*keepExact=*/false);
                  if (out.isBottom)
                    return;
                }
                out.regionMemory.havocRegions(targets);
                out.pointerRegionMemory.havocRegions(targets);
              }
            }
          }
        }
      } else if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        if (O) {
          const llvm::Value *dst = MSI->getRawDest();
          const PointerAbstractValue dstPtr =
              resolveWorkingPointerValue(out, dst, O, &dl, &F);
          std::vector<RegionKey> targets;
          if (!resolveMemoryTargets(&I, dst, 0, nullptr, /*isWrite=*/true,
                                    targets)) {
            havocNonConfinedWorkingRegions(out, F, O);
            if (out.isBottom)
              return;
          } else {
            for (const RegionKey &rk : targets) {
              havocWorkingRegionId(out, rk.regionId);
              if (out.isBottom)
                return;
            }
            std::optional<uint32_t> smashRid;
            if (targets.size() == 1 && targets.front().isValid() &&
                !dstPtr.mayBeNull) {
              smashRid = targets.front().regionId;
            }
            if (smashRid && O->isSingleLiveObjectRegion(*smashRid)) {
              std::optional<int64_t> maxObjBytes;
              if (auto sz = O->getConstantObjectSizeBytes(*smashRid)) {
                if (*sz <=
                    static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                  maxObjBytes = static_cast<int64_t>(*sz);
              } else if (dstPtr.allocBytes.lo && dstPtr.allocBytes.hi &&
                         *dstPtr.allocBytes.lo >= 0) {
                maxObjBytes = *dstPtr.allocBytes.hi;
              }
              const bool offIsZero =
                  (dstPtr.offset.isPoint() && dstPtr.offset.lo &&
                   *dstPtr.offset.lo == 0);
              const Interval lenIv =
                  intervalForWorkingValue(out, MSI->getLength());
              if (offIsZero && maxObjBytes && lenIv.lo &&
                  *lenIv.lo >= *maxObjBytes) {
                Interval byteIv = intervalForWorkingValue(out, MSI->getValue());
                if (!byteIv.isBottom() && !byteIv.isTop()) {
                  if (byteIv.isPoint() && byteIv.lo) {
                    const uint64_t u =
                        static_cast<uint64_t>(*byteIv.lo) & 0xffU;
                    const int64_t s8 = (u & 0x80U)
                                           ? static_cast<int64_t>(u | ~0xffULL)
                                           : static_cast<int64_t>(u);
                    byteIv = Interval::point(s8);
                  } else if (!byteIv.lo || !byteIv.hi || *byteIv.lo < -128 ||
                             *byteIv.hi > 127) {
                    byteIv = Interval{-128, 127, false};
                  }
                  if (byteIv.isPoint() && byteIv.lo && *byteIv.lo == 0) {
                    out.regionMemory.setSmashed(*smashRid, Interval::point(0),
                                                0);
                    out.zeroInitRegions.insert(*smashRid);
                    out.pointerRegionMemory.setSmashed(
                        *smashRid, PointerAbstractValue::nullPtr(), 0);
                  } else {
                    out.regionMemory.setSmashed(*smashRid, byteIv, 1);
                  }
                }
              }
            }
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const llvm::Value *calleeOp =
            CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                   : nullptr;
        const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(calleeOp);
        bool isAssume = false;
        if (callee) {
          llvm::StringRef cname = callee->getName();
          if ((cname == "llvm.assume" || cname == "__VERIFIER_assume" ||
               cname == "__CPROVER_assume") &&
              CB->arg_size() >= 1) {
            isAssume = true;
            refineForConditionInto(out, CB->getArgOperand(0), true, O, &dl);
            out.ensureClosed();
            if (out.isBottom)
              return;
          }
        }
        if (!isAssume) {
          applyCallEffect(*CB);
          if (out.isBottom)
            return;
        }
      }
      continue;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      applyCallEffect(*CB);
      if (out.isBottom)
        return;
      if (CB->getType()->isPointerTy()) {
        havocWorkingVar(out, &I);
        continue;
      }
      if (CB->getType()->isIntegerTy() &&
          CB->getType()->getIntegerBitWidth() <= 64) {
        continue;
      }
    }
    if (!I.getType()->isIntegerTy() && !I.getType()->isPointerTy())
      continue;

    const llvm::Value *res = &I;
    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      havocWorkingVar(out, res);
      Interval allocIv = Interval::top();
      const llvm::Value *dynByteVar = nullptr;
      if (AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
        const auto ts = dl.getTypeAllocSize(AI->getAllocatedType());
        if (!ts.isScalable() &&
            ts.getFixedSize() <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          const uint64_t elemSz = ts.getFixedSize();
          if (!AI->isArrayAllocation()) {
            allocIv = Interval::point(static_cast<int64_t>(elemSz));
          } else {
            const Interval cnt =
                intervalForWorkingValue(out, AI->getArraySize());
            if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0) {
              allocIv =
                  cnt.multiply(Interval::point(static_cast<int64_t>(elemSz)));
              if (elemSz == 1 && !llvm::isa<llvm::Constant>(AI->getArraySize()))
                dynByteVar = AI->getArraySize();
            }
          }
        }
      }
      uint32_t effectiveRid = 0;
      if (O) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, *AI);
        if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          summaryId = ra.targets.front().regionId;
        }
        if (summaryId) {
          const bool needRecency =
              !AI->isStaticAlloca() &&
              (ra.targets.empty() || ra.targets.front().isSummary);
          if (needRecency) {
            const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
            if (recentId != 0) {
              foldRecencyForWorkingRegion(out, *summaryId, recentId);
              if (out.isBottom)
                return;
              effectiveRid = recentId;
            } else {
              effectiveRid = *summaryId;
            }
          } else {
            effectiveRid = *summaryId;
          }
          havocWorkingRegionId(out, effectiveRid);
          if (out.isBottom)
            return;
        }
      }
      out.pointers[res] = PointerAbstractValue::singleton(
          effectiveRid, Interval::point(0), allocIv, /*nullable=*/false);
      if (dynByteVar) {
        if (auto oi = ensurePtrOffsetVar(out, res))
          setIndexConstant(out, *oi, 0);
        if (auto ai = ensureAllocSizeVar(out, res)) {
          if (!allocIv.isTop())
            setIndexInterval(out, *ai, allocIv);
          else
            out.matrix.relaxVarInPlace(*ai);
          if (auto sv = ensureVar(out, dynByteVar)) {
            setDifferenceMin(out.matrix, *ai, *sv, 0);
            setDifferenceMin(out.matrix, *sv, *ai, 0);
            out.isClosed = false;
          }
        }
      } else {
        havocWorkingPtrVars(out, res);
        out.pointers[res] = PointerAbstractValue::singleton(
            effectiveRid, Interval::point(0), allocIv, /*nullable=*/false);
      }
      continue;
    }
    if (llvm::isa<llvm::LoadInst>(&I)) {
      const auto *LI = llvm::cast<llvm::LoadInst>(&I);
      const auto ts = dl.getTypeStoreSize(LI->getType());
      if (LI->getType()->isPointerTy()) {
        PointerAbstractValue ptrLoaded = PointerAbstractValue::top();
        if (O && !LI->isVolatile() && !ts.isScalable()) {
          std::vector<RegionKey> targets;
          if (resolveMemoryTargets(&I, LI->getPointerOperand(),
                                   ts.getFixedSize(), LI->getType(),
                                   /*isWrite=*/false, targets) &&
              !targets.empty()) {
            bool hasFirst = false;
            for (const RegionKey &k : targets) {
              if (!k.isValid()) {
                ptrLoaded = PointerAbstractValue::top();
                break;
              }
              PointerAbstractValue pv = out.pointerRegionMemory.lookup(k);
              if (pv.isTop()) {
                if (out.zeroInitRegions.count(k.regionId) != 0) {
                  pv = PointerAbstractValue::nullPtr();
                } else if (k.offset >= 0 && k.size > 0) {
                  if (auto init = O->lookupGlobalInitForRegion(
                          k, /*atProgramEntry=*/false, LI->getType())) {
                    if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                      pv = PointerAbstractValue::nullPtr();
                    } else if (init->kind ==
                                   ConstantScalarInit::Kind::Pointer &&
                               init->ptrTarget) {
                      pv = resolveWorkingPointerValue(out, init->ptrTarget, O,
                                                      &dl, &F);
                    }
                  }
                }
              }
              ptrLoaded = hasFirst ? ptrLoaded.join(pv) : pv;
              hasFirst = true;
              if (ptrLoaded.isTop())
                break;
            }
          }
        }
        assignWorkingPtrCopy(out, res, nullptr, ptrLoaded);
        if (out.isBottom)
          return;
        if (ptrLoaded.isDefinitelyNull())
          assignWorkingConstant(out, res, 0);
        else
          havocWorkingVar(out, res);
        continue;
      }
      if (!O || LI->isVolatile() || ts.isScalable()) {
        havocWorkingVar(out, res);
        continue;
      }
      std::vector<RegionKey> targets;
      if (!resolveMemoryTargets(&I, LI->getPointerOperand(), ts.getFixedSize(),
                                LI->getType(), /*isWrite=*/false, targets)) {
        havocWorkingVar(out, res);
        continue;
      }
      auto lookupKeyWithFallback = [&](const RegionKey &k) -> Interval {
        if (!k.isValid())
          return Interval::top();
        Interval v = intervalForWorkingRegion(out, k);
        if (out.isBottom || v.isBottom())
          return v;
        if (v.isTop()) {
          if (out.zeroInitRegions.count(k.regionId) != 0) {
            v = Interval::point(0);
          } else if (k.offset >= 0 && k.size > 0) {
            if (auto init = O->lookupGlobalInitForRegion(
                    k, /*atProgramEntry=*/false, LI->getType())) {
              if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                v = Interval::point(0);
              } else if (init->kind == ConstantScalarInit::Kind::Integer &&
                         init->intVal.getBitWidth() <= 64) {
                v = Interval::point(
                    init->intVal.getBitWidth() == 1
                        ? (init->intVal.isZero() ? int64_t{0} : int64_t{1})
                        : init->intVal.getSExtValue());
              }
            }
          }
          if (v.isTop() && I.getType()->isIntegerTy()) {
            if (auto arrRange = O->lookupConstantGlobalArrayRange(
                    k.regionId, LI->getType())) {
              v = Interval{arrRange->first, arrRange->second, false};
            }
          }
        }
        return v;
      };

      if (targets.size() == 1 && targets.front().isSingletonScalar() &&
          I.getType()->isIntegerTy()) {
        const RegionKey &k = targets.front();
        const Interval lv = lookupKeyWithFallback(k);
        if (out.isBottom)
          return;
        assignWorkingInterval(out, res, lv);
        if (out.isBottom)
          return;
        if (!lv.isPoint()) {
          if (auto ki = ensureRegionVar(out, k)) {
            if (!lv.isTop())
              tightenIndexInterval(out, *ki, lv);
            if (auto ri = ensureVar(out, res)) {
              setDifferenceMin(out.matrix, *ri, *ki, 0);
              setDifferenceMin(out.matrix, *ki, *ri, 0);
              out.isClosed = false;
            }
          }
        }
      } else if (!targets.empty()) {
        Interval loadVal = Interval::bottom();
        bool hasFirst = false;
        for (const RegionKey &k : targets) {
          Interval v = lookupKeyWithFallback(k);
          if (out.isBottom)
            return;
          loadVal = hasFirst ? loadVal.join(v) : v;
          hasFirst = true;
          if (loadVal.isTop())
            break;
        }
        if (!hasFirst)
          loadVal = Interval::top();
        assignWorkingInterval(out, res, loadVal);
        if (out.isBottom)
          return;
      } else {
        havocWorkingVar(out, res);
      }
      continue;
    }
    if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      const llvm::Value *srcPtr = GEP->getPointerOperand();
      PointerAbstractValue basePtr =
          resolveWorkingPointerValue(out, srcPtr, O, &dl, &F);
      const Interval delta = computeGepByteDelta(
          *llvm::cast<llvm::GEPOperator>(GEP), dl, [&](const llvm::Value *idx) {
            return intervalForWorkingValue(out, idx);
          });
      if (out.isBottom || basePtr.isBottom() || delta.isBottom()) {
        out.isBottom = true;
        return;
      }
      PointerAbstractValue gepPtr =
          addPointerOffset(basePtr, delta, GEP->isInBounds());
      if (basePtr.isDefinitelyNull() ||
          (basePtr.mayBeNull && !GEP->isInBounds() &&
           !(delta.isPoint() && *delta.lo == 0))) {
        havocWorkingPtrVars(out, res);
        if (!gepPtr.isTop())
          out.pointers[res] = gepPtr;
        if (gepPtr.isDefinitelyNull())
          assignWorkingConstant(out, res, 0);
        else
          havocWorkingVar(out, res);
        continue;
      }
      if (gepPtr.isTop())
        out.pointers.erase(res);
      else
        out.pointers[res] = gepPtr;

      // Propagate allocSize equality only when relational in matrix
      if (auto srcAlloc = getAllocSizeIndex(out, srcPtr)) {
        if (auto dstAlloc = ensureAllocSizeVar(out, res)) {
          assignIndexCopy(out, *dstAlloc, *srcAlloc);
          tightenIndexInterval(out, *dstAlloc, gepPtr.allocBytes);
        }
      } else if (auto dstAlloc = getAllocSizeIndex(out, res)) {
        out.relaxVarEnsuringClosure(*dstAlloc);
      }

      // Propagate ptrOffset relational difference or stride-1 index tie
      const llvm::Value *unitIdxVar = nullptr;
      auto preservesIndex = [&](const llvm::Value *index, const Interval &iv) {
        const unsigned width = index->getType()->getIntegerBitWidth();
        const unsigned indexWidth =
            dl.getIndexSizeInBits(GEP->getPointerAddressSpace());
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
        if (GEP->getNumIndices() == 1) {
          llvm::Type *srcTy = GEP->getSourceElementType();
          if (srcTy && srcTy->isSized()) {
            const auto ets = dl.getTypeAllocSize(srcTy);
            if (!ets.isScalable() && ets.getFixedSize() == 1) {
              const llvm::Value *idx = GEP->getOperand(1);
              if (idx && !llvm::isa<llvm::Constant>(idx) &&
                  idx->getType()->isIntegerTy() &&
                  idx->getType()->getIntegerBitWidth() <= 64) {
                const Interval iv = intervalForWorkingValue(out, idx);
                if (!iv.isBottom() && iv.lo && *iv.lo >= 0 &&
                    preservesIndex(idx, iv))
                  unitIdxVar = idx;
              }
            }
          }
        } else if (GEP->getNumIndices() == 2) {
          if (const auto *c0 =
                  llvm::dyn_cast<llvm::ConstantInt>(GEP->getOperand(1));
              c0 && c0->isZero()) {
            if (const auto *AT = llvm::dyn_cast<llvm::ArrayType>(
                    GEP->getSourceElementType())) {
              llvm::Type *elTy = AT->getElementType();
              if (elTy && elTy->isSized()) {
                const auto ets = dl.getTypeAllocSize(elTy);
                if (!ets.isScalable() && ets.getFixedSize() == 1) {
                  const llvm::Value *idx = GEP->getOperand(2);
                  if (idx && !llvm::isa<llvm::Constant>(idx) &&
                      idx->getType()->isIntegerTy() &&
                      idx->getType()->getIntegerBitWidth() <= 64) {
                    const Interval iv = intervalForWorkingValue(out, idx);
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
          (unitIdxVar || getPtrOffsetIndex(out, srcPtr) ||
           basePtr.offset.isPoint())) {
        if (auto dstOff = ensurePtrOffsetVar(out, res)) {
          if (unitIdxVar) {
            if (auto iv = ensureVar(out, unitIdxVar)) {
              assignIndexCopy(out, *dstOff, *iv);
              tightenIndexInterval(out, *dstOff, gepPtr.offset);
            } else if (!gepPtr.offset.isTop()) {
              setIndexInterval(out, *dstOff, gepPtr.offset);
            }
          } else if (delta.isPoint() && delta.lo) {
            auto srcOff = getPtrOffsetIndex(out, srcPtr);
            if (!srcOff && basePtr.offset.isPoint() && basePtr.offset.lo) {
              if ((srcOff = ensurePtrOffsetVar(out, srcPtr)))
                setIndexConstant(out, *srcOff, *basePtr.offset.lo);
            }
            if (srcOff) {
              assignIndexAffine(out, *dstOff, *srcOff, *delta.lo);
              tightenIndexInterval(out, *dstOff, gepPtr.offset);
            } else if (!gepPtr.offset.isTop()) {
              setIndexInterval(out, *dstOff, gepPtr.offset);
            }
          } else {
            setIndexInterval(out, *dstOff, gepPtr.offset);
            if (delta.lo) {
              auto srcOff = getPtrOffsetIndex(out, srcPtr);
              if (!srcOff && basePtr.offset.isPoint() && basePtr.offset.lo) {
                if ((srcOff = ensurePtrOffsetVar(out, srcPtr)))
                  setIndexConstant(out, *srcOff, *basePtr.offset.lo);
              }
              if (srcOff) {
                int64_t negLo;
                if (!__builtin_sub_overflow(int64_t{0}, *delta.lo, &negLo)) {
                  setDifferenceMin(out.matrix, *srcOff, *dstOff, negLo);
                  out.isClosed = false;
                }
                if (delta.hi) {
                  setDifferenceMin(out.matrix, *dstOff, *srcOff, *delta.hi);
                  out.isClosed = false;
                }
              }
            }
          }
        }
      } else if (auto dstOff = getPtrOffsetIndex(out, res)) {
        out.relaxVarEnsuringClosure(*dstOff);
      }
      havocWorkingVar(out, res);
      continue;
    }

    switch (I.getOpcode()) {
    case llvm::Instruction::PHI:
      havocWorkingVar(out, res);
      if (I.getType()->isPointerTy()) {
        auto *Phi = llvm::cast<llvm::PHINode>(&I);
        PointerAbstractValue acc = PointerAbstractValue::bottom();
        for (unsigned pi = 0, pe = Phi->getNumIncomingValues(); pi < pe; ++pi) {
          PointerAbstractValue pv = resolveWorkingPointerValue(
              out, Phi->getIncomingValue(pi), O, &dl, &F);
          acc = acc.isBottom() ? pv : acc.join(pv);
        }
        assignWorkingPtrCopy(out, res, nullptr,
                             acc.isBottom() ? PointerAbstractValue::top()
                                            : acc);
      }
      break;
    case llvm::Instruction::Select: {
      const Interval cond = intervalForWorkingValue(out, I.getOperand(0));
      if (I.getType()->isPointerTy()) {
        const PointerAbstractValue tp =
            resolveWorkingPointerValue(out, I.getOperand(1), O, &dl, &F);
        const PointerAbstractValue fp =
            resolveWorkingPointerValue(out, I.getOperand(2), O, &dl, &F);
        if (out.isBottom || (tp.isBottom() && fp.isBottom())) {
          out.isBottom = true;
          return;
        }
        PointerAbstractValue chosen = PointerAbstractValue::top();
        const llvm::Value *srcCopy = nullptr;
        if (!cond.isBottom() && !cond.containsZero()) {
          chosen = tp;
          srcCopy = I.getOperand(1);
        } else if (cond.isPoint() && cond.lo && *cond.lo == 0) {
          chosen = fp;
          srcCopy = I.getOperand(2);
        } else {
          chosen = tp.join(fp);
        }
        assignWorkingPtrCopy(out, res, srcCopy, chosen);
        if (chosen.isDefinitelyNull())
          assignWorkingConstant(out, res, 0);
        else
          havocWorkingVar(out, res);
        break;
      }
      const Interval trueVal = intervalForWorkingValue(out, I.getOperand(1));
      const Interval falseVal = intervalForWorkingValue(out, I.getOperand(2));
      if (out.isBottom || (trueVal.isBottom() && falseVal.isBottom())) {
        out.isBottom = true;
        return;
      }
      if (!cond.isBottom() && !cond.containsZero()) {
        assignWorkingCopy(out, res, I.getOperand(1));
        if (!out.isBottom && !trueVal.isTop())
          tightenWorkingInterval(out, res, trueVal);
      } else if (cond.isPoint() && cond.lo && *cond.lo == 0) {
        assignWorkingCopy(out, res, I.getOperand(2));
        if (!out.isBottom && !falseVal.isTop())
          tightenWorkingInterval(out, res, falseVal);
      } else if (I.getOperand(1) == I.getOperand(2) &&
                 !llvm::isa<llvm::UndefValue>(I.getOperand(1)) &&
                 !llvm::isa<llvm::PoisonValue>(I.getOperand(1))) {
        assignWorkingCopy(out, res, I.getOperand(1));
        if (!out.isBottom && !trueVal.isTop())
          tightenWorkingInterval(out, res, trueVal);
      } else {
        assignWorkingInterval(out, res, trueVal.join(falseVal));
      }
      break;
    }
    case llvm::Instruction::ICmp: {
      const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
      const llvm::Value *lhsOp = Cmp->getOperand(0);
      const llvm::Value *rhsOp = Cmp->getOperand(1);
      Interval L = intervalForWorkingValue(out, lhsOp);
      Interval R = intervalForWorkingValue(out, rhsOp);
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      const unsigned opBw =
          lhsOp->getType()->isIntegerTy()
              ? lhsOp->getType()->getIntegerBitWidth()
              : 0;
      const auto pred = Cmp->getPredicate();
      Interval cmpRes{0, 1, false};

      // Query closed octagon for relational bounds on lhs - rhs and rhs - lhs.
      std::optional<int64_t> upperLMinusR;
      std::optional<int64_t> upperRMinusL;
      if (lhsOp == rhsOp && !llvm::isa<llvm::UndefValue>(lhsOp) &&
          !llvm::isa<llvm::PoisonValue>(lhsOp)) {
        upperLMinusR = 0;
        upperRMinusL = 0;
      } else if (auto li = getVarIndex(out, lhsOp),
                 ri = getVarIndex(out, rhsOp);
                 li && ri) {
        out.ensureClosed();
        if (out.isBottom)
          return;
        upperLMinusR = out.matrix.get(2 * (*ri), 2 * (*li));
        upperRMinusL = out.matrix.get(2 * (*li), 2 * (*ri));
      }
      const bool relLt = upperLMinusR && *upperLMinusR <= -1;
      const bool relLe = upperLMinusR && *upperLMinusR <= 0;
      const bool relGt = upperRMinusL && *upperRMinusL <= -1;
      const bool relGe = upperRMinusL && *upperRMinusL <= 0;

      switch (pred) {
      case llvm::CmpInst::ICMP_EQ:
        if ((L.isPoint() && R.isPoint() && *L.lo == *R.lo) || (relLe && relGe))
          cmpRes = Interval::point(1);
        else if (L.intersect(R).isBottom() || relLt || relGt)
          cmpRes = Interval::point(0);
        break;
      case llvm::CmpInst::ICMP_NE:
        if ((L.isPoint() && R.isPoint() && *L.lo == *R.lo) || (relLe && relGe))
          cmpRes = Interval::point(0);
        else if (L.intersect(R).isBottom() || relLt || relGt)
          cmpRes = Interval::point(1);
        break;
      case llvm::CmpInst::ICMP_SLT:
      case llvm::CmpInst::ICMP_SLE:
      case llvm::CmpInst::ICMP_SGT:
      case llvm::CmpInst::ICMP_SGE: {
        if (opBw == 1) {
          auto normI1 = [](const Interval &iv) -> Interval {
            if (iv.isPoint() && iv.lo)
              return Interval::point((*iv.lo & 1) ? -1 : 0);
            return Interval{-1, 0, false};
          };
          L = normI1(L);
          R = normI1(R);
        }
        if (L.hi && R.lo) {
          if (pred == llvm::CmpInst::ICMP_SLT && *L.hi < *R.lo)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SLE && *L.hi <= *R.lo)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SGT && *L.hi <= *R.lo)
            cmpRes = Interval::point(0);
          else if (pred == llvm::CmpInst::ICMP_SGE && *L.hi < *R.lo)
            cmpRes = Interval::point(0);
        }
        if (!cmpRes.isPoint() && L.lo && R.hi) {
          if (pred == llvm::CmpInst::ICMP_SGT && *L.lo > *R.hi)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SGE && *L.lo >= *R.hi)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SLT && *L.lo >= *R.hi)
            cmpRes = Interval::point(0);
          else if (pred == llvm::CmpInst::ICMP_SLE && *L.lo > *R.hi)
            cmpRes = Interval::point(0);
        }
        if (!cmpRes.isPoint() && opBw != 1) {
          if (pred == llvm::CmpInst::ICMP_SLT) {
            if (relLt)
              cmpRes = Interval::point(1);
            else if (relGe)
              cmpRes = Interval::point(0);
          } else if (pred == llvm::CmpInst::ICMP_SLE) {
            if (relLe)
              cmpRes = Interval::point(1);
            else if (relGt)
              cmpRes = Interval::point(0);
          } else if (pred == llvm::CmpInst::ICMP_SGT) {
            if (relGt)
              cmpRes = Interval::point(1);
            else if (relLe)
              cmpRes = Interval::point(0);
          } else if (pred == llvm::CmpInst::ICMP_SGE) {
            if (relGe)
              cmpRes = Interval::point(1);
            else if (relLt)
              cmpRes = Interval::point(0);
          }
        }
        break;
      }
      case llvm::CmpInst::ICMP_ULT:
      case llvm::CmpInst::ICMP_ULE:
      case llvm::CmpInst::ICMP_UGT:
      case llvm::CmpInst::ICMP_UGE: {
        const bool bothNonNeg = L.lo && *L.lo >= 0 && R.lo && *R.lo >= 0;
        const bool bothNeg =
            (opBw != 1) && L.hi && *L.hi < 0 && R.hi && *R.hi < 0;
        const bool lhsNonNegRhsNeg =
            (opBw != 1) && L.lo && *L.lo >= 0 && R.hi && *R.hi < 0;
        const bool lhsNegRhsNonNeg =
            (opBw != 1) && L.hi && *L.hi < 0 && R.lo && *R.lo >= 0;
        if (lhsNonNegRhsNeg) {
          cmpRes = Interval::point((pred == llvm::CmpInst::ICMP_ULT ||
                                    pred == llvm::CmpInst::ICMP_ULE)
                                       ? 1
                                       : 0);
        } else if (lhsNegRhsNonNeg) {
          cmpRes = Interval::point((pred == llvm::CmpInst::ICMP_UGT ||
                                    pred == llvm::CmpInst::ICMP_UGE)
                                       ? 1
                                       : 0);
        } else if (bothNonNeg || bothNeg) {
          if (L.hi && R.lo) {
            if (pred == llvm::CmpInst::ICMP_ULT && *L.hi < *R.lo)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_ULE && *L.hi <= *R.lo)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_UGT && *L.hi <= *R.lo)
              cmpRes = Interval::point(0);
            else if (pred == llvm::CmpInst::ICMP_UGE && *L.hi < *R.lo)
              cmpRes = Interval::point(0);
          }
          if (!cmpRes.isPoint() && L.lo && R.hi) {
            if (pred == llvm::CmpInst::ICMP_UGT && *L.lo > *R.hi)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_UGE && *L.lo >= *R.hi)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_ULT && *L.lo >= *R.hi)
              cmpRes = Interval::point(0);
            else if (pred == llvm::CmpInst::ICMP_ULE && *L.lo > *R.hi)
              cmpRes = Interval::point(0);
          }
          if (!cmpRes.isPoint()) {
            if (pred == llvm::CmpInst::ICMP_ULT) {
              if (relLt)
                cmpRes = Interval::point(1);
              else if (relGe)
                cmpRes = Interval::point(0);
            } else if (pred == llvm::CmpInst::ICMP_ULE) {
              if (relLe)
                cmpRes = Interval::point(1);
              else if (relGt)
                cmpRes = Interval::point(0);
            } else if (pred == llvm::CmpInst::ICMP_UGT) {
              if (relGt)
                cmpRes = Interval::point(1);
              else if (relLe)
                cmpRes = Interval::point(0);
            } else if (pred == llvm::CmpInst::ICMP_UGE) {
              if (relGe)
                cmpRes = Interval::point(1);
              else if (relLt)
                cmpRes = Interval::point(0);
            }
          }
        } else if (relLe && relGe) {
          cmpRes = Interval::point((pred == llvm::CmpInst::ICMP_ULE ||
                                    pred == llvm::CmpInst::ICMP_UGE)
                                       ? 1
                                       : 0);
        }
        break;
      }
      default:
        cmpRes = Interval::top();
        break;
      }
      assignWorkingInterval(out, res, cmpRes);
      break;
    }
    case llvm::Instruction::Add: {
      const unsigned bw = I.getType()->getIntegerBitWidth();
      if (bw == 0 || bw > 64) {
        havocWorkingVar(out, res);
        break;
      }
      auto restrictSigned = [&](const Interval &iv,
                                bool noSignedWrap = false) -> Interval {
        if (iv.isBottom() || bw >= 64)
          return iv;
        int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        int64_t maxVal = static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        if (iv.lo && iv.hi && *iv.lo >= minVal && *iv.hi <= maxVal)
          return iv;
        if (iv.isPoint()) {
          uint64_t mask = (uint64_t{1} << bw) - 1;
          uint64_t v = static_cast<uint64_t>(*iv.lo) & mask;
          if (v & (uint64_t{1} << (bw - 1)))
            v |= ~mask;
          return Interval::point(static_cast<int64_t>(v));
        }
        if (noSignedWrap) {
          Interval clamped = iv.intersect(Interval{minVal, maxVal, false});
          if (!clamped.isBottom())
            return clamped;
        }
        return Interval{minVal, maxVal, false};
      };
      auto restrictUnsigned = [&](const Interval &iv) -> Interval {
        if (iv.isBottom())
          return iv;
        if (bw >= 64)
          return (iv.lo && *iv.lo >= 0) ? iv : Interval::top();
        int64_t maxVal = static_cast<int64_t>((uint64_t{1} << bw) - 1);
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= maxVal)
          return iv;
        if (iv.isPoint()) {
          uint64_t mask = (uint64_t{1} << bw) - 1;
          return Interval::point(
              static_cast<int64_t>(static_cast<uint64_t>(*iv.lo) & mask));
        }
        return Interval{int64_t{0}, maxVal, false};
      };
      auto restrictValue = [&](const Interval &iv,
                               bool noSignedWrap = false) -> Interval {
        if (iv.isBottom())
          return iv;
        const Interval limits = machine_integer::range(bw);
        if (iv.lo && iv.hi && IntervalDomain::intervalLeq(iv, limits))
          return iv;
        if (noSignedWrap && bw > 1) {
          auto bounded = iv.intersect(limits);
          if (!bounded.isBottom())
            return bounded;
        }
        return machine_integer::transfer(I,
                                         [&](const llvm::Value *v) {
                                           return intervalForWorkingValue(out,
                                                                          v);
                                         })
            .value_or(limits);
      };
      auto fitsSignedExact = [&](const Interval &iv) -> bool {
        if (!iv.lo || !iv.hi)
          return false;
        if (bw >= 64)
          return true;
        int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        int64_t maxVal = static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        return *iv.lo >= minVal && *iv.hi <= maxVal;
      };

      auto c0 = getConstant(I.getOperand(0));
      auto c1 = getConstant(I.getOperand(1));
      if (c0 && c1) {
        int64_t sum;
        if (__builtin_add_overflow(*c0, *c1, &sum)) {
          havocWorkingVar(out, res);
        } else {
          if (bw == 1) {
            sum = static_cast<int64_t>(static_cast<uint64_t>(sum) & 1);
          } else if (bw < 64 && bw > 1) {
            uint64_t mask = (uint64_t{1} << bw) - 1;
            uint64_t u = static_cast<uint64_t>(sum) & mask;
            if (u & (uint64_t{1} << (bw - 1)))
              u |= ~mask;
            sum = static_cast<int64_t>(u);
          }
          assignWorkingConstant(out, res, sum);
        }
        break;
      }

      const Interval L = intervalForWorkingValue(out, I.getOperand(0));
      const Interval R = intervalForWorkingValue(out, I.getOperand(1));
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      Interval mathSum = L.add(R);
      if (!c0 && !c1) {
        if (auto li = getVarIndex(out, I.getOperand(0)),
            ri = getVarIndex(out, I.getOperand(1));
            li && ri) {
          std::optional<int64_t> relHi =
              out.matrix.get(2 * (*ri) + 1, 2 * (*li));
          if (auto h2 = out.matrix.get(2 * (*li) + 1, 2 * (*ri)))
            relHi = relHi ? std::min(*relHi, *h2) : h2;
          std::optional<int64_t> relLo;
          std::optional<int64_t> negHi =
              out.matrix.get(2 * (*ri), 2 * (*li) + 1);
          if (auto n2 = out.matrix.get(2 * (*li), 2 * (*ri) + 1))
            negHi = negHi ? std::min(*negHi, *n2) : n2;
          if (negHi) {
            int64_t lb;
            if (!__builtin_sub_overflow(int64_t{0}, *negHi, &lb))
              relLo = lb;
          }
          mathSum = mathSum.intersect(Interval{relLo, relHi, false});
          if (mathSum.isBottom()) {
            out.isBottom = true;
            return;
          }
        }
      }
      const Interval ivRes = restrictValue(mathSum, I.hasNoSignedWrap());
      const bool noWrap =
          (bw > 1) && (I.hasNoSignedWrap() || fitsSignedExact(mathSum));

      if (c1 && *c1 == 0) {
        assignWorkingCopy(out, res, I.getOperand(0));
      } else if (c0 && *c0 == 0) {
        assignWorkingCopy(out, res, I.getOperand(1));
      } else if (noWrap && c1) {
        int64_t negK;
        assignWorkingInterval(out, res, ivRes);
        if (!out.isBottom && !ivRes.isPoint() &&
            !__builtin_sub_overflow(int64_t{0}, *c1, &negK)) {
          addDifferenceConstraintInto(out, res, I.getOperand(0), *c1);
          addDifferenceConstraintInto(out, I.getOperand(0), res, negK);
        }
      } else if (noWrap && c0) {
        int64_t negK;
        assignWorkingInterval(out, res, ivRes);
        if (!out.isBottom && !ivRes.isPoint() &&
            !__builtin_sub_overflow(int64_t{0}, *c0, &negK)) {
          addDifferenceConstraintInto(out, res, I.getOperand(1), *c0);
          addDifferenceConstraintInto(out, I.getOperand(1), res, negK);
        }
      } else {
        assignWorkingInterval(out, res, ivRes);
        if (noWrap && !c0 && !c1 && !out.isBottom && !ivRes.isPoint()) {
          // 2-variable non-wrapping add: res = op0 + op1
          // => res - op0 in [R.lo, R.hi] and res - op1 in [L.lo, L.hi].
          const llvm::Value *op0 = I.getOperand(0);
          const llvm::Value *op1 = I.getOperand(1);
          if (op0 != res) {
            if (R.hi)
              addDifferenceConstraintInto(out, res, op0, *R.hi);
            if (R.lo) {
              int64_t negLo;
              if (!__builtin_sub_overflow(int64_t{0}, *R.lo, &negLo))
                addDifferenceConstraintInto(out, op0, res, negLo);
            }
          }
          if (op1 != res && op1 != op0) {
            if (L.hi)
              addDifferenceConstraintInto(out, res, op1, *L.hi);
            if (L.lo) {
              int64_t negLo;
              if (!__builtin_sub_overflow(int64_t{0}, *L.lo, &negLo))
                addDifferenceConstraintInto(out, op1, res, negLo);
            }
          }
        }
      }
      break;
    }
    case llvm::Instruction::Sub: {
      if (I.getOperand(0) == I.getOperand(1) &&
          !llvm::isa<llvm::UndefValue>(I.getOperand(0)) &&
          !llvm::isa<llvm::PoisonValue>(I.getOperand(0))) {
        assignWorkingConstant(out, res, 0);
        break;
      }
      const unsigned bw = I.getType()->getIntegerBitWidth();
      if (bw == 0 || bw > 64) {
        havocWorkingVar(out, res);
        break;
      }
      auto restrictSigned = [&](const Interval &iv,
                                bool noSignedWrap = false) -> Interval {
        if (iv.isBottom() || bw >= 64)
          return iv;
        int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        int64_t maxVal = static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        if (iv.lo && iv.hi && *iv.lo >= minVal && *iv.hi <= maxVal)
          return iv;
        if (iv.isPoint()) {
          uint64_t mask = (uint64_t{1} << bw) - 1;
          uint64_t v = static_cast<uint64_t>(*iv.lo) & mask;
          if (v & (uint64_t{1} << (bw - 1)))
            v |= ~mask;
          return Interval::point(static_cast<int64_t>(v));
        }
        if (noSignedWrap) {
          Interval clamped = iv.intersect(Interval{minVal, maxVal, false});
          if (!clamped.isBottom())
            return clamped;
        }
        return Interval{minVal, maxVal, false};
      };
      auto restrictUnsigned = [&](const Interval &iv) -> Interval {
        if (iv.isBottom())
          return iv;
        if (bw >= 64)
          return (iv.lo && *iv.lo >= 0) ? iv : Interval::top();
        int64_t maxVal = static_cast<int64_t>((uint64_t{1} << bw) - 1);
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= maxVal)
          return iv;
        if (iv.isPoint()) {
          uint64_t mask = (uint64_t{1} << bw) - 1;
          return Interval::point(
              static_cast<int64_t>(static_cast<uint64_t>(*iv.lo) & mask));
        }
        return Interval{int64_t{0}, maxVal, false};
      };
      auto restrictValue = [&](const Interval &iv,
                               bool noSignedWrap = false) -> Interval {
        if (iv.isBottom())
          return iv;
        const Interval limits = machine_integer::range(bw);
        if (iv.lo && iv.hi && IntervalDomain::intervalLeq(iv, limits))
          return iv;
        if (noSignedWrap && bw > 1) {
          auto bounded = iv.intersect(limits);
          if (!bounded.isBottom())
            return bounded;
        }
        return machine_integer::transfer(I,
                                         [&](const llvm::Value *v) {
                                           return intervalForWorkingValue(out,
                                                                          v);
                                         })
            .value_or(limits);
      };
      auto fitsSignedExact = [&](const Interval &iv) -> bool {
        if (!iv.lo || !iv.hi)
          return false;
        if (bw >= 64)
          return true;
        int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        int64_t maxVal = static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        return *iv.lo >= minVal && *iv.hi <= maxVal;
      };

      auto c0 = getConstant(I.getOperand(0));
      auto c1 = getConstant(I.getOperand(1));
      if (c0 && c1) {
        int64_t diff;
        if (__builtin_sub_overflow(*c0, *c1, &diff)) {
          havocWorkingVar(out, res);
        } else {
          if (bw == 1) {
            diff = static_cast<int64_t>(static_cast<uint64_t>(diff) & 1);
          } else if (bw < 64 && bw > 1) {
            uint64_t mask = (uint64_t{1} << bw) - 1;
            uint64_t u = static_cast<uint64_t>(diff) & mask;
            if (u & (uint64_t{1} << (bw - 1)))
              u |= ~mask;
            diff = static_cast<int64_t>(u);
          }
          assignWorkingConstant(out, res, diff);
        }
        break;
      }

      const Interval L = intervalForWorkingValue(out, I.getOperand(0));
      const Interval R = intervalForWorkingValue(out, I.getOperand(1));
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      Interval mathDiff = L.subtract(R);
      if (!c0 && !c1) {
        if (auto li = getVarIndex(out, I.getOperand(0)),
            ri = getVarIndex(out, I.getOperand(1));
            li && ri) {
          std::optional<int64_t> relHi = out.matrix.get(2 * (*ri), 2 * (*li));
          if (auto h2 = out.matrix.get(2 * (*li) + 1, 2 * (*ri) + 1))
            relHi = relHi ? std::min(*relHi, *h2) : h2;
          std::optional<int64_t> relLo;
          std::optional<int64_t> negHi = out.matrix.get(2 * (*li), 2 * (*ri));
          if (auto n2 = out.matrix.get(2 * (*ri) + 1, 2 * (*li) + 1))
            negHi = negHi ? std::min(*negHi, *n2) : n2;
          if (negHi) {
            int64_t lb;
            if (!__builtin_sub_overflow(int64_t{0}, *negHi, &lb))
              relLo = lb;
          }
          mathDiff = mathDiff.intersect(Interval{relLo, relHi, false});
          if (mathDiff.isBottom()) {
            out.isBottom = true;
            return;
          }
        }
      }
      const Interval ivRes = restrictValue(mathDiff, I.hasNoSignedWrap());
      const bool noWrap =
          (bw > 1) && (I.hasNoSignedWrap() || fitsSignedExact(mathDiff));

      if (c1 && *c1 == 0) {
        assignWorkingCopy(out, res, I.getOperand(0));
      } else if (noWrap && c1) {
        int64_t negC1;
        assignWorkingInterval(out, res, ivRes);
        if (!out.isBottom && !ivRes.isPoint() &&
            !__builtin_sub_overflow(int64_t{0}, *c1, &negC1)) {
          addDifferenceConstraintInto(out, res, I.getOperand(0), negC1);
          addDifferenceConstraintInto(out, I.getOperand(0), res, *c1);
        }
      } else if (noWrap && c0) {
        int64_t negC0;
        assignWorkingInterval(out, res, ivRes);
        if (!out.isBottom && !ivRes.isPoint() &&
            !__builtin_sub_overflow(int64_t{0}, *c0, &negC0)) {
          auto ri = ensureVar(out, res);
          auto si = ensureVar(out, I.getOperand(1));
          if (ri && si) {
            out.matrix.setMin(2 * (*si) + 1, 2 * (*ri), *c0);
            out.matrix.setMin(2 * (*ri) + 1, 2 * (*si), *c0);
            out.matrix.setMin(2 * (*si), 2 * (*ri) + 1, negC0);
            out.matrix.setMin(2 * (*ri), 2 * (*si) + 1, negC0);
            out.isClosed = false;
          }
        }
      } else {
        assignWorkingInterval(out, res, ivRes);
        if (noWrap && !c0 && !c1 && !out.isBottom && !ivRes.isPoint()) {
          // 2-variable non-wrapping sub: res = op0 - op1
          // => res - op0 in [-R.hi, -R.lo] and res + op1 in [L.lo, L.hi].
          const llvm::Value *op0 = I.getOperand(0);
          const llvm::Value *op1 = I.getOperand(1);
          if (op0 != res) {
            if (R.lo) {
              int64_t negRLo;
              if (!__builtin_sub_overflow(int64_t{0}, *R.lo, &negRLo))
                addDifferenceConstraintInto(out, res, op0, negRLo);
            }
            if (R.hi)
              addDifferenceConstraintInto(out, op0, res, *R.hi);
          }
          if (op1 != res) {
            if (L.hi)
              addSumUpperConstraintInto(out, res, op1, *L.hi);
            if (L.lo)
              addSumLowerConstraintInto(out, res, op1, *L.lo);
          }
        }
      }
      break;
    }
    case llvm::Instruction::Trunc: {
      const llvm::Value *op0 = I.getOperand(0);
      const unsigned w = I.getType()->getIntegerBitWidth();
      if (w == 0 || w > 64) {
        havocWorkingVar(out, res);
        break;
      }
      auto truncateToValueDomain = [&](int64_t val) -> int64_t {
        if (w == 1)
          return static_cast<int64_t>(static_cast<uint64_t>(val) & 1);
        if (w >= 64)
          return val;
        uint64_t mask = (uint64_t{1} << w) - 1;
        uint64_t u = static_cast<uint64_t>(val) & mask;
        if (u & (uint64_t{1} << (w - 1)))
          u |= ~mask;
        return static_cast<int64_t>(u);
      };
      if (auto c = getConstant(op0)) {
        assignWorkingConstant(out, res, truncateToValueDomain(*c));
        break;
      }
      if (w == 1) {
        const Interval iv = intervalForWorkingValue(out, op0);
        if (iv.isBottom() || out.isBottom) {
          out.isBottom = true;
          return;
        }
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= 1) {
          assignWorkingCopy(out, res, op0);
        } else if (iv.isPoint() && iv.lo) {
          assignWorkingConstant(out, res, truncateToValueDomain(*iv.lo));
        } else {
          assignWorkingInterval(out, res, Interval{0, 1, false});
        }
      } else if (w < 64) {
        const int64_t minSigned = -static_cast<int64_t>(uint64_t{1} << (w - 1));
        const int64_t maxSigned =
            static_cast<int64_t>((uint64_t{1} << (w - 1)) - 1);
        const Interval iv = intervalForWorkingValue(out, op0);
        if (iv.isBottom() || out.isBottom) {
          out.isBottom = true;
          return;
        }
        if (iv.lo && iv.hi && *iv.lo >= minSigned && *iv.hi <= maxSigned) {
          assignWorkingCopy(out, res, op0);
        } else if (iv.isPoint() && iv.lo) {
          assignWorkingConstant(out, res, truncateToValueDomain(*iv.lo));
        } else {
          assignWorkingInterval(out, res,
                                Interval{minSigned, maxSigned, false});
        }
      } else {
        assignWorkingCopy(out, res, op0);
      }
      break;
    }
    case llvm::Instruction::ZExt: {
      const llvm::Value *op0 = I.getOperand(0);
      if (!op0->getType()->isIntegerTy() ||
          op0->getType()->getIntegerBitWidth() > 64 ||
          I.getType()->getIntegerBitWidth() > 64) {
        havocWorkingVar(out, res);
        break;
      }
      const unsigned wIn = op0->getType()->getIntegerBitWidth();
      if (auto c = getConstant(op0)) {
        if (wIn < 64) {
          uint64_t mask = (uint64_t{1} << wIn) - 1;
          assignWorkingConstant(
              out, res, static_cast<int64_t>(static_cast<uint64_t>(*c) & mask));
        } else {
          assignWorkingConstant(out, res, *c);
        }
        break;
      }
      if (wIn < 64) {
        const int64_t maxIn = static_cast<int64_t>((uint64_t{1} << wIn) - 1);
        const Interval iv = intervalForWorkingValue(out, op0);
        if (iv.isBottom() || out.isBottom) {
          out.isBottom = true;
          return;
        }
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= maxIn) {
          assignWorkingCopy(out, res, op0);
        } else if (iv.isPoint() && iv.lo) {
          uint64_t mask = (uint64_t{1} << wIn) - 1;
          assignWorkingConstant(
              out, res,
              static_cast<int64_t>(static_cast<uint64_t>(*iv.lo) & mask));
        } else {
          assignWorkingInterval(out, res, Interval{0, maxIn, false});
        }
      } else {
        havocWorkingVar(out, res);
      }
      break;
    }
    case llvm::Instruction::SExt: {
      const llvm::Value *op0 = I.getOperand(0);
      if (!op0->getType()->isIntegerTy() || !I.getType()->isIntegerTy() ||
          op0->getType()->getIntegerBitWidth() > 64 ||
          I.getType()->getIntegerBitWidth() > 64) {
        havocWorkingVar(out, res);
        break;
      }
      const unsigned wIn = op0->getType()->getIntegerBitWidth();
      auto signExtendFrom = [&](int64_t val) -> int64_t {
        if (wIn >= 64)
          return val;
        uint64_t mask = (uint64_t{1} << wIn) - 1;
        uint64_t u = static_cast<uint64_t>(val) & mask;
        if (u & (uint64_t{1} << (wIn - 1)))
          u |= ~mask;
        return static_cast<int64_t>(u);
      };
      if (auto c = getConstant(op0)) {
        assignWorkingConstant(out, res, signExtendFrom(*c));
        break;
      }
      if (wIn == 1) {
        const Interval iv = intervalForWorkingValue(out, op0);
        if (iv.isBottom() || out.isBottom) {
          out.isBottom = true;
          return;
        }
        if (iv.isPoint() && iv.lo) {
          assignWorkingConstant(out, res, signExtendFrom(*iv.lo));
        } else {
          assignWorkingInterval(out, res, Interval{-1, 0, false});
        }
      } else if (wIn < 64) {
        const int64_t minSigned =
            -static_cast<int64_t>(uint64_t{1} << (wIn - 1));
        const int64_t maxSigned =
            static_cast<int64_t>((uint64_t{1} << (wIn - 1)) - 1);
        const Interval iv = intervalForWorkingValue(out, op0);
        if (iv.isBottom() || out.isBottom) {
          out.isBottom = true;
          return;
        }
        if (iv.isPoint() && iv.lo) {
          assignWorkingConstant(out, res, signExtendFrom(*iv.lo));
        } else if (iv.lo && iv.hi && *iv.lo >= minSigned &&
                   *iv.hi <= maxSigned) {
          assignWorkingCopy(out, res, op0);
        } else {
          assignWorkingInterval(out, res,
                                Interval{minSigned, maxSigned, false});
        }
      } else {
        assignWorkingCopy(out, res, op0);
      }
      break;
    }
    case llvm::Instruction::BitCast:
    case llvm::Instruction::AddrSpaceCast: {
      const llvm::Value *op0 = I.getOperand(0);
      if (I.getType()->isPointerTy()) {
        const bool okCast =
            llvm::isa<llvm::BitCastInst>(&I) ||
            (llvm::cast<llvm::AddrSpaceCastInst>(&I)->getSrcAddressSpace() ==
                 0 &&
             llvm::cast<llvm::AddrSpaceCastInst>(&I)->getDestAddressSpace() ==
                 0);
        if (okCast && op0->getType()->isPointerTy()) {
          const PointerAbstractValue pv =
              resolveWorkingPointerValue(out, op0, O, &dl, &F);
          assignWorkingPtrCopy(out, res, op0, pv);
          if (pv.isDefinitelyNull())
            assignWorkingConstant(out, res, 0);
          else
            havocWorkingVar(out, res);
        } else {
          havocWorkingPtrVars(out, res);
          havocWorkingVar(out, res);
        }
        break;
      }
      if (auto c = getConstant(op0))
        assignWorkingConstant(out, res, *c);
      else if (op0->getType()->isIntegerTy() && I.getType()->isIntegerTy() &&
               op0->getType()->getIntegerBitWidth() <= 64 &&
               I.getType()->getIntegerBitWidth() <= 64)
        assignWorkingCopy(out, res, op0);
      else
        havocWorkingVar(out, res);
      break;
    }
    case llvm::Instruction::Mul:
    case llvm::Instruction::SDiv:
    case llvm::Instruction::UDiv:
    case llvm::Instruction::SRem:
    case llvm::Instruction::URem:
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr:
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor: {
      const llvm::Value *op0 = I.getOperand(0);
      const llvm::Value *op1 = I.getOperand(1);
      const unsigned bw = I.getType()->getIntegerBitWidth();
      const auto c0 = getConstant(op0);
      const auto c1 = getConstant(op1);
      const Interval ivRes =
          machine_integer::transfer(
              I, [&](const llvm::Value *v) {
                return intervalForWorkingValue(out, v);
              })
              .value_or(Interval::top());
      if (out.isBottom)
        return;

      auto isAllOnesConst = [](const llvm::Value *v) {
        const auto *ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
        return ci && ci->isAllOnesValue();
      };
      auto isNonPoisonSameOp = [&]() {
        return op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
               !llvm::isa<llvm::PoisonValue>(op0);
      };
      auto copyWithTighten = [&](const llvm::Value *src) {
        assignWorkingCopy(out, res, src);
        if (!out.isBottom && !ivRes.isTop())
          tightenWorkingInterval(out, res, ivRes);
      };
      auto assignNonWrappingNeg = [&](const llvm::Value *src, bool allowNsw) {
        if (bw <= 1 || bw > 64 || src == res) {
          assignWorkingInterval(out, res, ivRes);
          return;
        }
        const Interval srcIv = intervalForWorkingValue(out, src);
        if (out.isBottom)
          return;
        const int64_t minSigned =
            (bw >= 64) ? std::numeric_limits<int64_t>::min()
                       : -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        const bool noWrap = (allowNsw && I.hasNoSignedWrap()) ||
                            (srcIv.lo && *srcIv.lo > minSigned);
        assignWorkingInterval(out, res, ivRes);
        if (noWrap && !out.isBottom && !ivRes.isPoint()) {
          addSumUpperConstraintInto(out, res, src, 0);
          addSumLowerConstraintInto(out, res, src, 0);
        }
      };
      auto assignNonWrappingDouble = [&](const llvm::Value *src) {
        if (bw <= 1 || bw > 64 || src == res) {
          assignWorkingInterval(out, res, ivRes);
          return;
        }
        const Interval srcIv = intervalForWorkingValue(out, src);
        if (out.isBottom)
          return;
        const Interval doubled = srcIv.add(srcIv);
        const Interval limits = machine_integer::range(bw);
        const bool noWrap =
            I.hasNoSignedWrap() ||
            (doubled.lo && doubled.hi && limits.lo && limits.hi &&
             *doubled.lo >= *limits.lo && *doubled.hi <= *limits.hi);
        assignWorkingInterval(out, res, ivRes);
        if (noWrap && !out.isBottom && !ivRes.isPoint()) {
          if (srcIv.hi)
            addDifferenceConstraintInto(out, res, src, *srcIv.hi);
          if (srcIv.lo) {
            int64_t negLo;
            if (!__builtin_sub_overflow(int64_t{0}, *srcIv.lo, &negLo))
              addDifferenceConstraintInto(out, src, res, negLo);
          }
        }
      };

      bool handled = false;
      switch (I.getOpcode()) {
      case llvm::Instruction::Mul:
        if (c1 && *c1 == 1) {
          copyWithTighten(op0);
          handled = true;
        } else if (c0 && *c0 == 1) {
          copyWithTighten(op1);
          handled = true;
        } else if (bw > 1 && c1 && *c1 == -1) {
          assignNonWrappingNeg(op0, /*allowNsw=*/true);
          handled = true;
        } else if (bw > 1 && c0 && *c0 == -1) {
          assignNonWrappingNeg(op1, /*allowNsw=*/true);
          handled = true;
        } else if (bw > 1 && c1 && *c1 == 2) {
          assignNonWrappingDouble(op0);
          handled = true;
        } else if (bw > 1 && c0 && *c0 == 2) {
          assignNonWrappingDouble(op1);
          handled = true;
        }
        break;
      case llvm::Instruction::SDiv:
        if (c1 && *c1 == 1) {
          copyWithTighten(op0);
          handled = true;
        } else if (bw > 1 && c1 && *c1 == -1) {
          assignNonWrappingNeg(op0, /*allowNsw=*/false);
          handled = true;
        }
        break;
      case llvm::Instruction::UDiv:
        if (c1 && *c1 == 1) {
          copyWithTighten(op0);
          handled = true;
        }
        break;
      case llvm::Instruction::Shl:
        if (c1 && *c1 == 0) {
          copyWithTighten(op0);
          handled = true;
        } else if (bw > 1 && c1 && *c1 == 1) {
          assignNonWrappingDouble(op0);
          handled = true;
        }
        break;
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr:
        if (c1 && *c1 == 0) {
          copyWithTighten(op0);
          handled = true;
        }
        break;
      case llvm::Instruction::Or:
        if (c1 && *c1 == 0) {
          copyWithTighten(op0);
          handled = true;
        } else if (c0 && *c0 == 0) {
          copyWithTighten(op1);
          handled = true;
        } else if (isNonPoisonSameOp()) {
          copyWithTighten(op0);
          handled = true;
        }
        break;
      case llvm::Instruction::Xor:
        if (c1 && *c1 == 0) {
          copyWithTighten(op0);
          handled = true;
        } else if (c0 && *c0 == 0) {
          copyWithTighten(op1);
          handled = true;
        } else if (isNonPoisonSameOp()) {
          assignWorkingConstant(out, res, 0);
          handled = true;
        }
        break;
      case llvm::Instruction::And:
        if (isAllOnesConst(op1)) {
          copyWithTighten(op0);
          handled = true;
        } else if (isAllOnesConst(op0)) {
          copyWithTighten(op1);
          handled = true;
        } else if (isNonPoisonSameOp()) {
          copyWithTighten(op0);
          handled = true;
        }
        break;
      default:
        break;
      }
      if (!handled)
        assignWorkingInterval(out, res, ivRes);
      break;
    }
    case llvm::Instruction::PtrToInt:
      havocWorkingVar(out, res);
      break;
    case llvm::Instruction::IntToPtr: {
      const Interval iv = intervalForWorkingValue(out, I.getOperand(0));
      if (iv.isPoint() && iv.lo && *iv.lo == 0) {
        havocWorkingPtrVars(out, res);
        out.pointers[res] = PointerAbstractValue::nullPtr();
        assignWorkingConstant(out, res, 0);
      } else {
        PointerAbstractValue pv = PointerAbstractValue::top();
        if (!iv.isBottom() && !iv.containsZero())
          pv.mayBeNull = false;
        assignWorkingPtrCopy(out, res, nullptr, pv);
        havocWorkingVar(out, res);
      }
      break;
    }
    default:
      havocWorkingVar(out, res);
      if (I.getType()->isPointerTy())
        havocWorkingPtrVars(out, res);
      break;
    }
  }
}

void applyBlockWiseHavocInto(WorkingOctagon &out, llvm::BasicBlock *bb,
                             const llvm::Instruction *segmentStart,
                             const llvm::Instruction *stopBefore,
                             const HeapRegionOracle *O) {
  if (out.isBottom)
    return;
  const llvm::Function &F = *bb->getParent();
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();
  auto havocWithRecent = [&](const std::vector<RegionKey> &keys) {
    std::vector<RegionKey> expanded = keys;
    for (const RegionKey &rk : keys) {
      if (auto rId = O->findRecentRegion(rk.regionId))
        expanded.push_back(RegionKey{*rId, rk.offset, rk.size, true});
    }
    out.regionMemory.havocRegions(expanded);
    out.pointerRegionMemory.havocRegions(expanded);
    for (const RegionKey &rk : expanded) {
      out.zeroInitRegions.erase(rk.regionId);
      relaxOverlappingRegionVars(out, rk, /*keepExact=*/false);
    }
  };
  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    out.compactIfNearCapacity();
    if (out.isBottom)
      return;
    if (needsConservativeMemoryHavoc(I, O != nullptr)) {
      havocAllWorkingMemory(out);
    }
    if (O) {
      if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
        if (ts.isScalable()) {
          havocNonConfinedWorkingRegions(out, F, O);
        } else {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(),
              SI->getValueOperand()->getType());
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            havocWithRecent(ra.targets);
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfinedWorkingRegions(out, F, O);
          }
        }
      } else if (llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          const uint32_t rid = ra.targets.front().regionId;
          havocWorkingRegionId(out, rid);
          if (auto rId = O->findRecentRegion(rid))
            havocWorkingRegionId(out, *rId);
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory) {
          havocNonConfinedWorkingRegions(out, F, O);
        } else if (!eff.modifiedRegions.empty()) {
          havocWithRecent(eff.modifiedRegions);
        }
      }
      if (out.isBottom)
        return;
    }
    if (I.getType()->isVoidTy())
      continue;
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      havocWorkingVar(out, &I);
      if (I.getType()->isPointerTy())
        havocWorkingPtrVars(out, &I);
    }
  }
}

OctagonState
OctagonDomain::applyBlockTransfer(llvm::BasicBlock *bb, const OctagonState &in,
                                  const llvm::Instruction *segmentStart,
                                  const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.hasNegativeSelfLoop())
    return OctagonState(true);
  WorkingOctagon out(in, maxRelationalVars_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  applyBlockTransferInto(out, bb, segmentStart, stopBefore, resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/true);
}

OctagonState OctagonDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                                const OctagonState &in) const {
  return applyBlockWiseHavoc(bb, in, nullptr, nullptr);
}

OctagonState
OctagonDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb, const OctagonState &in,
                                   const llvm::Instruction *segmentStart,
                                   const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.hasNegativeSelfLoop())
    return OctagonState(true);
  WorkingOctagon out(in, maxRelationalVars_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  applyBlockWiseHavocInto(out, bb, segmentStart, stopBefore, resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/false);
}

OctagonState OctagonDomain::post(const Transition &t,
                                 const OctagonState &in) const {
  if (in.isBottom() || in.hasNegativeSelfLoop())
    return OctagonState(true);
  if (t.kind == TransitionKind::Marker)
    return in;
  if (t.kind == TransitionKind::EnterCall)
    return in;
  if (t.kind == TransitionKind::ReturnSummary)
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;
  WorkingOctagon out(in, maxRelationalVars_);
  const llvm::Module *M =
      t.source->getParent() ? t.source->getParent()->getParent() : nullptr;
  const HeapRegionOracle *O = resolveOracle(M);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source))
    applyBlockWiseHavocInto(out, t.source, t.segmentStart, t.stopBefore, O);
  else
    applyBlockTransferInto(out, t.source, t.segmentStart, t.stopBefore, O);
  refineForTakenEdgeInto(t, out, O, dl);
  applyIncomingPhisInto(t, out, O, dl);
  return std::move(out).toState(/*closeAndCheck=*/true);
}

OctagonState OctagonDomain::backwardPost(const Transition &t,
                                         const OctagonState &preInvariant,
                                         const OctagonState &postState) const {
  return BackwardTransfer<OctagonDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

OctagonState OctagonDomain::postCall(const Transition &t,
                                     const OctagonState &callerState) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return projectCallState(t, callerState, O, dl, maxRelationalVars_);
}

OctagonState
OctagonDomain::postReturn(const Transition &t, const OctagonState &callerState,
                          const OctagonState &calleeSummary) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return mergeReturnState(t, callerState, calleeSummary, O, dl,
                          maxRelationalVars_);
}


Interval OctagonDomain::queryInterval(const OctagonState &state,
                                      const llvm::Value *v) {
  return intervalForValue(state, v);
}

Interval OctagonDomain::queryIntervalUnchecked(const OctagonState &state,
                                               const llvm::Value *v) {
  return intervalForValueUnchecked(state, v);
}

PointerAbstractValue
OctagonDomain::queryPointer(const OctagonState &state, const llvm::Value *v,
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

Interval OctagonDomain::queryPtrRemainingBytes(const OctagonState &state,
                                               const llvm::Value *v,
                                               const HeapRegionOracle *oracle) {
  if (state.isBottom() || state.hasNegativeSelfLoop())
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
    const OctagonMatrix &closed = state.closedMatrix();
    if (closed.hasNegativeSelfLoop())
      return Interval::bottom();
    std::optional<int64_t> upperOffMinusAlloc =
        closed.get(2 * aIt->second, 2 * oIt->second);
    if (auto h2 = closed.get(2 * oIt->second + 1, 2 * aIt->second + 1)) {
      upperOffMinusAlloc =
          upperOffMinusAlloc ? std::min(*upperOffMinusAlloc, *h2) : h2;
    }
    std::optional<int64_t> upperAllocMinusOff =
        closed.get(2 * oIt->second, 2 * aIt->second);
    if (auto h2 = closed.get(2 * aIt->second + 1, 2 * oIt->second + 1)) {
      upperAllocMinusOff =
          upperAllocMinusOff ? std::min(*upperAllocMinusOff, *h2) : h2;
    }
    std::optional<int64_t> minRem;
    if (upperOffMinusAlloc &&
        *upperOffMinusAlloc != std::numeric_limits<int64_t>::min())
      minRem = -(*upperOffMinusAlloc);
    rem = rem.intersect(Interval{minRem, upperAllocMinusOff, false});
  }
  return rem;
}

OctagonState OctagonDomain::assumeCondition(const OctagonState &in,
                                            const llvm::Value *condition,
                                            bool truthy) const {
  if (in.isBottom() || in.hasNegativeSelfLoop())
    return OctagonState(true);
  WorkingOctagon out(in, maxRelationalVars_);
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  refineForConditionInto(out, condition, truthy, O, dl);
  return std::move(out).toState(/*closeAndCheck=*/true);
}

void OctagonDomain::refineInterval(State &state, const llvm::Value *v,
                                   const Interval &iv) {
  if (state.isBottom() || iv.isBottom() || state.hasNegativeSelfLoop()) {
    state = State(true);
    return;
  }
  if (!v || llvm::isa<llvm::Constant>(v) || iv.isTop())
    return;

  std::optional<int64_t> upper;
  std::optional<int64_t> lower;
  if (iv.hi)
    upper = outwardOctagonBound(2 * static_cast<__int128>(*iv.hi));
  if (iv.lo)
    lower = outwardOctagonBound(-2 * static_cast<__int128>(*iv.lo));

  if (state.matrix().numVars() + 8 < kMaxOctagonVars) {
    auto vIt = state.varToIndex().find(v);
    if (vIt != state.varToIndex().end()) {
      const std::size_t idx = vIt->second;
      if (!upper && !lower)
        return;
      if (state.isMatrixClosed() && state.matrix().isSparseClosed()) {
        const auto curLo = state.matrix().rawUnary(2 * idx);
        const auto curHi = state.matrix().rawUnary(2 * idx + 1);
        const bool loTightened =
            lower.has_value() && (!curLo.first || *lower < curLo.second);
        const bool hiTightened =
            upper.has_value() && (!curHi.first || *upper < curHi.second);
        if (!loTightened && !hiTightened)
          return;
      }
      OctagonState::Storage &s = state.ensureMutable();
      if (!s.isMatrixClosed) {
        if (s.closureCache) {
          s.matrix = *s.closureCache;
          s.closureCache.reset();
        } else {
          s.matrix.strongClosureInPlace();
        }
        s.isMatrixClosed = true;
        if (s.matrix.hasNegativeSelfLoop()) {
          state = State(true);
          return;
        }
      }
      if (s.matrix.isSparseClosed() && s.matrix.isImplicitUnaryStrengthened() &&
          !s.matrix.hasBinaryConstraintOnVar(idx)) {
        const auto curLo = s.matrix.rawUnary(2 * idx);
        const auto curHi = s.matrix.rawUnary(2 * idx + 1);
        std::optional<int64_t> mergedLo = lower;
        if (curLo.first && (!mergedLo || curLo.second < *mergedLo))
          mergedLo = curLo.second;
        std::optional<int64_t> mergedHi = upper;
        if (curHi.first && (!mergedHi || curHi.second < *mergedHi))
          mergedHi = curHi.second;
        if (!s.matrix.setIsolatedUnaryClosed(idx, mergedLo, mergedHi)) {
          state = State(true);
          return;
        }
        s.closureCache.reset();
        s.negLoopCache.store(0, std::memory_order_relaxed);
        return;
      }
      if (upper)
        s.matrix.tightenAndClose(2 * idx + 1, 2 * idx, *upper);
      if (!s.matrix.hasNegativeSelfLoop() && lower)
        s.matrix.tightenAndClose(2 * idx, 2 * idx + 1, *lower);
      if (s.matrix.hasNegativeSelfLoop()) {
        state = State(true);
        return;
      }
      s.closureCache.reset();
      s.negLoopCache.store(0, std::memory_order_relaxed);
      state.compactUnconstrainedVars();
      return;
    }

    // `v` not yet in matrix and well below capacity: add isolated unary var
    // directly on `state` without cloning unrelated memory/pointer maps.
    Interval combined = iv;
    if (auto ov = state.getOverflowInterval(v)) {
      combined = ov->intersect(iv);
      if (combined.isBottom()) {
        state = State(true);
        return;
      }
    }
    std::optional<int64_t> mUpper;
    std::optional<int64_t> mLower;
    if (combined.hi)
      mUpper = outwardOctagonBound(2 * static_cast<__int128>(*combined.hi));
    if (combined.lo)
      mLower = outwardOctagonBound(-2 * static_cast<__int128>(*combined.lo));
    if (!mUpper && !mLower)
      return;

    OctagonState::Storage &s = state.ensureMutable();
    if (!s.isMatrixClosed) {
      if (s.closureCache) {
        s.matrix = *s.closureCache;
        s.closureCache.reset();
      } else {
        s.matrix.strongClosureInPlace();
      }
      s.isMatrixClosed = true;
      if (s.matrix.hasNegativeSelfLoop()) {
        state = State(true);
        return;
      }
    }
    const std::size_t newIdx = s.matrix.numVars();
    s.varToIndex[v] = newIdx;
    s.overflowIntervals.erase(v);
    s.matrix.appendVarPreservingClosureInPlace();
    if (!s.matrix.setIsolatedUnaryClosed(newIdx, mLower, mUpper)) {
      state = State(true);
      return;
    }
    s.closureCache.reset();
    s.negLoopCache.store(0, std::memory_order_relaxed);
    return;
  }

  WorkingOctagon work(state);
  if (work.isBottom || iv.isBottom()) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  tightenWorkingInterval(work, v, iv);
  state = std::move(work).toState();
}

std::vector<RegionKey> OctagonDomain::trackedRegionMemory(const State &state) {
  std::set<RegionKey> keys;
  for (const auto &entry : state.regionMemory().entries())
    keys.insert(entry.first);
  for (const auto &entry : state.regionToIndex())
    keys.insert(entry.first);
  return {keys.begin(), keys.end()};
}

Interval OctagonDomain::queryRegionMemory(const State &state,
                                         const RegionKey &key) {
  if (state.isBottom() || state.hasNegativeSelfLoop())
    return Interval::bottom();
  if (!key.isValid())
    return Interval::top();
  auto result = state.regionMemory().lookup(key);
  const auto cell = state.regionToIndex().find(key);
  if (cell != state.regionToIndex().end())
    result = result.intersect(
        intervalForClosedVar(state.closedMatrix(), cell->second));
  return result;
}

void OctagonDomain::refineRegionMemory(State &state, const RegionKey &key,
                                      const Interval &interval) {
  if (!key.isValid() || interval.isTop())
    return;
  WorkingOctagon work(state);
  if (work.isBottom || interval.isBottom()) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  const auto refined = intervalForWorkingRegion(work, key).intersect(interval);
  if (refined.isBottom()) {
    state = State(true);
    return;
  }
  work.regionMemory.refineCellWithFn(
      key, refined,
      [](const Interval &a, const Interval &b) { return a.intersect(b); });
  if (auto index = ensureRegionVar(work, key))
    tightenIndexInterval(work, *index, refined);
  state = std::move(work).toState();
}

namespace {

struct LinearTermEntry {
  const llvm::Value *val = nullptr;
  std::optional<std::size_t> forcedIdx;
  Integer coeff = 0;
  Interval iv = Interval::top();
};

/// Crab-style octagonal constraint extraction (`oct_csts_of_lin_leq`) from a
/// general linear inequality `sum_k coeff_k * v_k + constant <= 0`.
void extractOctagonalFromLinearLeq(WorkingOctagon &work,
                                   const std::vector<LinearTermEntry> &rawTerms,
                                   const Integer &constant) {
  if (work.isBottom)
    return;
  std::vector<LinearTermEntry> terms;
  terms.reserve(rawTerms.size());
  for (const auto &t : rawTerms) {
    if (t.coeff == 0)
      continue;
    if (t.iv.isBottom()) {
      work.isBottom = true;
      return;
    }
    terms.push_back(t);
  }
  if (terms.empty()) {
    if (constant > 0)
      work.isBottom = true;
    return;
  }

  const std::size_t m = terms.size();
  std::vector<bool> hasLb(m, false);
  std::vector<Integer> termLb(m, 0);
  int infCount = 0;
  Integer finiteSum = constant;
  for (std::size_t k = 0; k < m; ++k) {
    auto endpt = (terms[k].coeff > 0) ? terms[k].iv.lo : terms[k].iv.hi;
    if (endpt) {
      hasLb[k] = true;
      termLb[k] = terms[k].coeff * Integer(*endpt);
      finiteSum = finiteSum + termLb[k];
    } else {
      ++infCount;
    }
  }

  auto resolveIdx = [&](const LinearTermEntry &t) -> std::optional<std::size_t> {
    if (t.forcedIdx)
      return t.forcedIdx;
    return ensureVar(work, t.val);
  };

  auto emitPair = [&](std::size_t i, std::size_t j, int sI, int sJ,
                      const Integer &limit) {
    // Positive overflow becomes +inf (no finite upper cap); negative overflow
    // clamps outward to INT64_MIN (still sound).
    if (limit > Integer(std::numeric_limits<int64_t>::max()))
      return;
    const int64_t bound =
        limit < Integer(std::numeric_limits<int64_t>::min())
            ? std::numeric_limits<int64_t>::min()
            : limit.int64();
    auto ai = resolveIdx(terms[i]);
    auto bi = resolveIdx(terms[j]);
    if (!ai || !bi)
      return;
    if (*ai == *bi) {
      if (sI != sJ) {
        if (bound < 0)
          work.isBottom = true;
      } else {
        std::size_t r = 2 * (*ai) + (sI > 0 ? 1 : 0);
        std::size_t c = r ^ 1;
        work.matrix.setMin(r, c, bound);
        work.isClosed = false;
      }
      return;
    }
    const std::size_t row = 2 * (*ai) + (sI > 0 ? 1 : 0);
    const std::size_t col = 2 * (*bi) + (sJ > 0 ? 0 : 1);
    work.matrix.setMin(row, col, bound);
    work.matrix.setMin(col ^ 1, row ^ 1, bound);
    work.isClosed = false;
  };

  // 1) Unary bounds from remaining finite terms.
  for (std::size_t i = 0; i < m; ++i) {
    const int missing = hasLb[i] ? 0 : 1;
    if (missing != infCount)
      continue;
    const Integer remLb = finiteSum - (hasLb[i] ? termLb[i] : Integer(0));
    const Integer &a = terms[i].coeff;
    if (a > 0) {
      const Integer limit = floorDivide(-remLb, a);
      if (limit.fitsInt64()) {
        Interval boundIv{std::nullopt, limit.int64(), false};
        if (terms[i].forcedIdx)
          tightenIndexInterval(work, *terms[i].forcedIdx, boundIv);
        else
          tightenWorkingInterval(work, terms[i].val, boundIv);
      } else if (terms[i].iv.lo && limit < Integer(*terms[i].iv.lo)) {
        work.isBottom = true;
        return;
      }
    } else {
      const Integer limit = ceilDivide(-remLb, a);
      if (limit.fitsInt64()) {
        Interval boundIv{limit.int64(), std::nullopt, false};
        if (terms[i].forcedIdx)
          tightenIndexInterval(work, *terms[i].forcedIdx, boundIv);
        else
          tightenWorkingInterval(work, terms[i].val, boundIv);
      } else if (terms[i].iv.hi && limit > Integer(*terms[i].iv.hi)) {
        work.isBottom = true;
        return;
      }
    }
    if (work.isBottom)
      return;
  }

  // 2) Pairwise octagonal extraction (±v_i ± v_j <= c).
  if (m >= 2 && m <= 32) {
    for (std::size_t i = 0; i < m; ++i) {
      for (std::size_t j = i + 1; j < m; ++j) {
        const int pairInf = (hasLb[i] ? 0 : 1) + (hasLb[j] ? 0 : 1);
        if (pairInf != infCount)
          continue;
        const Integer remLb = finiteSum - (hasLb[i] ? termLb[i] : Integer(0)) -
                              (hasLb[j] ? termLb[j] : Integer(0));
        const Integer absI = abs(terms[i].coeff);
        const Integer absJ = abs(terms[j].coeff);
        const int sI = terms[i].coeff > 0 ? 1 : -1;
        const int sJ = terms[j].coeff > 0 ? 1 : -1;

        if (absI == absJ) {
          emitPair(i, j, sI, sJ, floorDivide(-remLb, absI));
        } else {
          // Divide by min(|a_i|, |a_j|), bounding residual of larger term.
          if (absI > absJ && hasLb[i]) {
            const Integer diff = absI - absJ;
            const Integer extraCoeff = (sI > 0) ? diff : -diff;
            const int64_t endpt = (sI > 0) ? *terms[i].iv.lo : *terms[i].iv.hi;
            emitPair(
                i, j, sI, sJ,
                floorDivide(-(remLb + extraCoeff * Integer(endpt)), absJ));
          } else if (absJ > absI && hasLb[j]) {
            const Integer diff = absJ - absI;
            const Integer extraCoeff = (sJ > 0) ? diff : -diff;
            const int64_t endpt = (sJ > 0) ? *terms[j].iv.lo : *terms[j].iv.hi;
            emitPair(
                i, j, sI, sJ,
                floorDivide(-(remLb + extraCoeff * Integer(endpt)), absI));
          }
          // Divide by max(|a_i|, |a_j|), bounding deficit of smaller term.
          if (absI > absJ) {
            const Integer diff = absI - absJ;
            const Integer extraCoeff = (sJ > 0) ? -diff : diff;
            auto optEndpt =
                (extraCoeff > 0) ? terms[j].iv.lo : terms[j].iv.hi;
            if (optEndpt) {
              emitPair(
                  i, j, sI, sJ,
                  floorDivide(-(remLb + extraCoeff * Integer(*optEndpt)),
                              absI));
            }
          } else {
            const Integer diff = absJ - absI;
            const Integer extraCoeff = (sI > 0) ? -diff : diff;
            auto optEndpt =
                (extraCoeff > 0) ? terms[i].iv.lo : terms[i].iv.hi;
            if (optEndpt) {
              emitPair(
                  i, j, sI, sJ,
                  floorDivide(-(remLb + extraCoeff * Integer(*optEndpt)),
                              absJ));
            }
          }
        }
        if (work.isBottom)
          return;
      }
    }
  }
}

void addOctagonalFromExpression(WorkingOctagon &work,
                                const LinearExpression &expression) {
  std::vector<LinearTermEntry> terms;
  terms.reserve(expression.terms.size());
  for (const auto &kv : expression.terms) {
    if (kv.second == 0)
      continue;
    terms.push_back(LinearTermEntry{
        kv.first, std::nullopt, kv.second,
        intervalForWorkingValue(work, kv.first)});
  }
  extractOctagonalFromLinearLeq(work, terms, expression.constant);
}

} // namespace

void OctagonDomain::addConstraints(
    State &state, const std::vector<LinearConstraint> &constraints,
    std::size_t maxRelationalVars) {
  WorkingOctagon work(state, std::max<std::size_t>(1, maxRelationalVars));
  if (work.isBottom) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  for (const auto &constraint : constraints) {
    if (constraint.relation == LinearRelation::NotEqual) {
      // Lower 2-variable unit disequality ±x ± y + c != 0 if octagon entails
      // one side of the inequality.
      if (constraint.expression.terms.size() == 2) {
        auto a = constraint.expression.terms.begin();
        auto b = std::next(a);
        if (abs(a->second) == 1 && abs(b->second) == 1 &&
            constraint.expression.constant.fitsInt64()) {
          auto ai = getVarIndex(work, a->first);
          auto bi = getVarIndex(work, b->first);
          if (ai && bi) {
            work.ensureClosed();
            if (work.isBottom)
              break;
            const int sA = a->second > 0 ? 1 : -1;
            const int sB = b->second > 0 ? 1 : -1;
            const std::size_t row = 2 * (*ai) + (sA > 0 ? 1 : 0);
            const std::size_t col = 2 * (*bi) + (sB > 0 ? 0 : 1);
            const int64_t c = constraint.expression.constant.int64();
            int64_t negC;
            if (!__builtin_sub_overflow(int64_t{0}, c, &negC)) {
              auto upFwd = work.matrix.get(row, col);
              auto upRev = work.matrix.get(col, row);
              const bool leZero = upFwd && *upFwd <= negC;
              const bool geZero = upRev && *upRev <= c;
              if (leZero && geZero) {
                work.isBottom = true;
                break;
              }
              if (leZero && negC > std::numeric_limits<int64_t>::min()) {
                work.tightenConstraint(row, col, negC - 1);
              } else if (geZero && c > std::numeric_limits<int64_t>::min()) {
                work.tightenConstraint(col, row, c - 1);
              }
            }
          }
        }
      }
      continue;
    }
    addOctagonalFromExpression(work, constraint.expression);
    if (work.isBottom)
      break;
    if (constraint.relation == LinearRelation::Equal) {
      LinearExpression inverse;
      inverse.add(constraint.expression, -1);
      addOctagonalFromExpression(work, inverse);
      if (work.isBottom)
        break;
    }
  }
  if (!work.isBottom) {
    bool feasible = solveLinearConstraints(
        constraints,
        [&](const llvm::Value *v) { return intervalForWorkingValue(work, v); },
        [&](const llvm::Value *v, const Interval &iv) {
          tightenWorkingInterval(work, v, iv);
          work.ensureClosed();
          return !work.isBottom;
        });
    if (!feasible)
      work.isBottom = true;
  }
  state = std::move(work).toState();
}

void OctagonDomain::assignLinear(State &state, const llvm::Value *destination,
                                 const LinearExpression &inputExpression) {
  WorkingOctagon work(state);
  if (work.isBottom) {
    state = State(true);
    return;
  }
  work.compactIfNearCapacity();
  const unsigned width = destination->getType()->getIntegerBitWidth();
  const auto expression = normalizeMachineExpression(inputExpression, width);
  auto query = [&](const llvm::Value *v) {
    return intervalForWorkingValue(work, v);
  };
  const auto bounds = evaluateLinearBounds(expression, query, true);
  if (bounds.bottom) {
    state = State(true);
    return;
  }
  const Interval image = bounds.wrapped(width);
  const llvm::Value *source = nullptr;
  int sign = 1;
  bool unitAffine = true;
  for (const auto &term : expression.terms) {
    if (term.second == 0)
      continue;
    if (source || abs(term.second) != 1) {
      unitAffine = false;
      break;
    }
    source = term.first;
    sign = term.second < 0 ? -1 : 1;
  }
  if (unitAffine && source && width <= 64) {
    auto offsetBits = expression.constant.bits(width);
    const int64_t offset = width == 1
                               ? static_cast<int64_t>(offsetBits.getZExtValue())
                               : offsetBits.getSExtValue();
    LinearExpression normalized;
    normalized.constant = offset;
    normalized.terms[source] = sign;
    const auto affineBounds = evaluateLinearBounds(normalized, query, true);
    const auto adjustment = uniformWrapAdjustment(affineBounds, width);
    const Integer affineOffset =
        Integer(offset) + adjustment.value_or(Integer(0));
    if (adjustment && affineOffset.fitsInt64()) {
      auto src = ensureVar(work, source), dst = ensureVar(work, destination);
      if (src && dst) {
        work.ensureClosed();
        if (!work.isBottom) {
          work.matrix.assignAffineFromClosed(*dst, *src, sign,
                                             affineOffset.int64());
          work.isClosed = false;
          tightenIndexInterval(work, *dst, image);
        }
        state = std::move(work).toState();
        return;
      }
    }
  }

  // Crab-style `oct_csts_of_assign` for multi-variable / non-unit linear
  // expressions (res = x + y, res = k*x, res = a*x + b*y + c) when proven
  // non-wrapping (or uniformly wrapped by a single 2^w period).
  if (width > 1 && width <= 64 && !expression.terms.empty() &&
      !image.isPoint()) {
    if (const auto adjustment = uniformWrapAdjustment(bounds, width)) {
      const Integer effConst = expression.constant + *adjustment;
      const bool selfRef = expression.terms.count(destination) != 0 &&
                           expression.terms.at(destination) != 0;
      if (!selfRef) {
        assignWorkingInterval(work, destination, image);
        if (!work.isBottom) {
          LinearExpression eq = expression;
          eq.constant = effConst;
          eq.terms[destination] = -1;
          addOctagonalFromExpression(work, eq);
          if (!work.isBottom) {
            LinearExpression negEq;
            negEq.add(eq, -1);
            addOctagonalFromExpression(work, negEq);
          }
        }
        state = std::move(work).toState();
        return;
      }
      // Self-referencing general assignment (e.g. x := x + y or x := 2*x + c):
      // stage old destination into a temporary octagon slot so pre-state
      // relations with other variables are preserved soundly.
      const Interval oldDstIv = intervalForWorkingValue(work, destination);
      std::optional<std::size_t> oldDstTemp;
      if (auto curDst = getVarIndex(work, destination)) {
        work.ensureClosed();
        if (work.isBottom) {
          state = State(true);
          return;
        }
        const std::size_t tmpIdx = work.matrix.numVars();
        work.matrix.appendVarInPlace();
        work.matrix.assignAffineFromClosed(tmpIdx, *curDst, 1, 0);
        if (!work.matrix.isImplicitUnaryStrengthened()) {
          work.isClosed = false;
          work.ensureClosed();
          if (work.isBottom) {
            state = State(true);
            return;
          }
        }
        oldDstTemp = tmpIdx;
      }
      assignWorkingInterval(work, destination, image);
      if (!work.isBottom) {
        if (auto newDst = getVarIndex(work, destination)) {
          std::vector<LinearTermEntry> fwdTerms;
          fwdTerms.reserve(expression.terms.size() + 1);
          bool allMapped = true;
          for (const auto &kv : expression.terms) {
            if (kv.second == 0)
              continue;
            if (kv.first == destination) {
              if (!oldDstTemp) {
                allMapped = false;
                break;
              }
              fwdTerms.push_back(
                  LinearTermEntry{nullptr, *oldDstTemp, kv.second, oldDstIv});
            } else {
              fwdTerms.push_back(LinearTermEntry{
                  kv.first, std::nullopt, kv.second,
                  intervalForWorkingValue(work, kv.first)});
            }
          }
          if (allMapped) {
            fwdTerms.push_back(
                LinearTermEntry{destination, *newDst, -1, image});
            extractOctagonalFromLinearLeq(work, fwdTerms, effConst);
            if (!work.isBottom) {
              std::vector<LinearTermEntry> revTerms = fwdTerms;
              for (auto &t : revTerms)
                t.coeff = -t.coeff;
              extractOctagonalFromLinearLeq(work, revTerms, -effConst);
            }
          }
        }
      }
      if (oldDstTemp) {
        work.ensureClosed();
        if (!work.isBottom)
          work.matrix.relaxVarInPlace(*oldDstTemp);
      }
      state = std::move(work).toState();
      return;
    }
  }

  assignWorkingInterval(work, destination, image);
  state = std::move(work).toState();
}

void OctagonDomain::preimageAffine(State &post, const llvm::Value *destination,
                                   const llvm::Value *source, int sign,
                                   int64_t offset) {
  WorkingOctagon work(post);
  if (work.isBottom) {
    post = State(true);
    return;
  }
  const auto destinationIndex = getVarIndex(work, destination);
  if (!destinationIndex)
    return;
  const auto sourceIndex = ensureVar(work, source);
  if (!sourceIndex) {
    havocWorkingVar(work, destination);
    post = std::move(work).toState();
    return;
  }
  work.isClosed = false; // ensure a newly introduced source has zero diagonals
  work.ensureClosed();
  if (work.isBottom) {
    post = State(true);
    return;
  }
  const OctagonMatrix before = work.matrix;
  work.matrix.relaxVarInPlace(*destinationIndex);
  for (std::size_t i = 0; i < before.dim(); ++i) {
    for (std::size_t j = 0; j < before.dim(); ++j) {
      const bool substituteI = i / 2 == *destinationIndex;
      const bool substituteJ = j / 2 == *destinationIndex;
      if (!substituteI && !substituteJ)
        continue;
      auto bound = before.get(i, j);
      if (!bound)
        continue;
      const std::size_t mappedI =
          substituteI ? 2 * *sourceIndex + ((i & 1) ^ (sign < 0)) : i;
      const std::size_t mappedJ =
          substituteJ ? 2 * *sourceIndex + ((j & 1) ^ (sign < 0)) : j;
      const __int128 deltaI =
          substituteI ? ((i & 1) ? -static_cast<__int128>(offset) : offset) : 0;
      const __int128 deltaJ =
          substituteJ ? ((j & 1) ? -static_cast<__int128>(offset) : offset) : 0;
      const __int128 value = static_cast<__int128>(*bound) + deltaI - deltaJ;
      if (value > INT64_MAX)
        continue;
      work.matrix.setMin(mappedI, mappedJ,
                         value < INT64_MIN ? INT64_MIN
                                           : static_cast<int64_t>(value));
    }
  }
  if (destination != source)
    work.varToIndex.erase(destination);
  work.isClosed = false;
  post = std::move(work).toState();
}

namespace {

void copyOctagonMatrixVarWithoutEquating(OctagonMatrix &mat, std::size_t dstIdx,
                                         std::size_t srcIdx) {
  const OctagonMatrix before = mat;
  if (auto l0 = before.get(2 * srcIdx, 2 * srcIdx + 1))
    mat.setMin(2 * dstIdx, 2 * dstIdx + 1, *l0);
  if (auto h0 = before.get(2 * srcIdx + 1, 2 * srcIdx))
    mat.setMin(2 * dstIdx + 1, 2 * dstIdx, *h0);
  for (std::size_t rOff = 0; rOff < 2; ++rOff) {
    const std::size_t srcNode = 2 * srcIdx + rOff;
    const std::size_t dstNode = 2 * dstIdx + rOff;
    before.forEachRowEntry(srcNode, [&](std::size_t col, int64_t val) {
      if (col / 2 != srcIdx && col / 2 != dstIdx) {
        mat.setMin(dstNode, col, val);
        mat.setMin(col ^ 1, dstNode ^ 1, val);
      }
    });
    before.forEachPred(srcNode, [&](std::size_t row) {
      if (row / 2 == srcIdx || row / 2 == dstIdx)
        return;
      if (auto val = before.getExplicit(row, srcNode)) {
        mat.setMin(row, dstNode, *val);
        mat.setMin(dstNode ^ 1, row ^ 1, *val);
      }
    });
  }
}

} // namespace

void OctagonDomain::forgetScalar(State &state, const llvm::Value *v) {
  if (!v || state.isBottom())
    return;
  if (state.overflowIntervals().count(v) == 0 &&
      state.varToIndex().count(v) == 0)
    return;
  if (state.hasNegativeSelfLoop()) {
    state = State(true);
    return;
  }
  if (state.varToIndex().count(v) != 0) {
    {
      OctagonState::Storage &st = state.ensureMutable();
      if (!st.isMatrixClosed) {
        if (st.closureCache) {
          st.matrix = *st.closureCache;
          st.closureCache.reset();
        } else {
          st.matrix.strongClosureInPlace();
        }
        st.isMatrixClosed = true;
      }
      if (st.matrix.hasNegativeSelfLoop()) {
        state = State(true);
        return;
      }
      st.overflowIntervals.erase(v);
      if (auto it = st.varToIndex.find(v); it != st.varToIndex.end()) {
        st.matrix.relaxVarInPlace(it->second);
        st.varToIndex.erase(it);
      }
      st.closureCache.reset();
      st.negLoopCache.store(0, std::memory_order_relaxed);
    }
    state.compactUnconstrainedVars();
  } else {
    state.ensureMutable().overflowIntervals.erase(v);
  }
}

void OctagonDomain::renameScalars(
    State &state,
    const std::map<const llvm::Value *, const llvm::Value *> &renaming) {
  if (renaming.empty() || state.isBottom())
    return;
  if (state.hasNegativeSelfLoop()) {
    state = State(true);
    return;
  }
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
    const OctagonState::Storage &cur = *state.storage_;
    for (const auto &entry : renaming) {
      SavedScalarSrc item;
      item.dst = entry.second;
      if (auto it = cur.varToIndex.find(entry.first);
          it != cur.varToIndex.end()) {
        item.varIdx = it->second;
        touchesMatrix = true;
        touchesAny = true;
      } else if (auto oit = cur.overflowIntervals.find(entry.first);
                 oit != cur.overflowIntervals.end()) {
        item.overflow = oit->second;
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
      if (item.varIdx || item.overflow)
        saved.push_back(std::move(item));
    }
  }
  if (!touchesAny)
    return;

  {
    OctagonState::Storage &st = state.ensureMutable();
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
      if (st.matrix.hasNegativeSelfLoop()) {
        state = State(true);
        return;
      }
      st.closureCache.reset();
      st.negLoopCache.store(0, std::memory_order_relaxed);
    }
    for (const auto &entry : renaming) {
      if (!renaming.count(entry.second)) {
        if (touchesMatrix) {
          if (auto it = st.varToIndex.find(entry.second);
              it != st.varToIndex.end()) {
            st.matrix.relaxVarInPlace(it->second);
            st.varToIndex.erase(it);
          }
        }
        st.overflowIntervals.erase(entry.second);
      }
      if (touchesMatrix)
        st.varToIndex.erase(entry.first);
      st.overflowIntervals.erase(entry.first);
    }
    for (const auto &item : saved) {
      if (item.varIdx) {
        st.varToIndex[item.dst] = *item.varIdx;
        st.overflowIntervals.erase(item.dst);
      } else if (item.overflow) {
        st.overflowIntervals[item.dst] = *item.overflow;
      }
    }
  }
  if (touchesMatrix)
    state.compactUnconstrainedVars();
}

OctagonState OctagonDomain::forgetVarsImpl(State s, const llvm::Value *const *vars,
                                           std::size_t count) {
  if (s.isBottom() || s.hasNegativeSelfLoop())
    return OctagonState(true);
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
    OctagonState::Storage &st = s.ensureMutable();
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
      if (st.matrix.hasNegativeSelfLoop())
        return OctagonState(true);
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
      st.negLoopCache.store(0, std::memory_order_relaxed);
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

OctagonState OctagonDomain::forget(State s, const llvm::Value *v) const {
  return forgetVarsImpl(std::move(s), &v, v ? 1 : 0);
}

OctagonState
OctagonDomain::forget(State s,
                      const std::vector<const llvm::Value *> &vars) const {
  return forgetVarsImpl(std::move(s), vars.data(), vars.size());
}

OctagonState OctagonDomain::project(
    State s, const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom() || s.hasNegativeSelfLoop())
    return OctagonState(true);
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

OctagonState OctagonDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || s.hasNegativeSelfLoop())
    return OctagonState(true);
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
    const OctagonState::Storage &cur = *s.storage_;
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
    OctagonState::Storage &st = s.ensureMutable();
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
      if (st.matrix.hasNegativeSelfLoop())
        return OctagonState(true);
      st.closureCache.reset();
      st.negLoopCache.store(0, std::memory_order_relaxed);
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

OctagonState OctagonDomain::expand(State s, const llvm::Value *var,
                                   const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || s.hasNegativeSelfLoop())
    return OctagonState(true);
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

  WorkingOctagon work(s, maxRelationalVars_);
  if (work.isBottom)
    return OctagonState(true);
  work.compactIfNearCapacity(2);
  if (work.isBottom)
    return OctagonState(true);

  if (hasScalar) {
    if (auto srcIdx = getVarIndex(work, var)) {
      if (auto dstIdx = ensureVar(work, newVar)) {
        work.ensureClosed();
        if (!work.isBottom) {
          copyOctagonMatrixVarWithoutEquating(work.matrix, *dstIdx, *srcIdx);
          work.isClosed = false;
        }
      } else {
        work.ensureClosed();
        if (!work.isBottom)
          tightenWorkingInterval(work, newVar,
                                 intervalForClosedVar(work.matrix, *srcIdx));
      }
    } else if (auto oit = work.overflowIntervals.find(var);
               oit != work.overflowIntervals.end()) {
      tightenWorkingInterval(work, newVar, oit->second);
    }
  }
  if (!work.isBottom && hasPtrOff) {
    if (auto srcIdx = getPtrOffsetIndex(work, var)) {
      if (auto dstIdx = ensurePtrOffsetVar(work, newVar)) {
        work.ensureClosed();
        if (!work.isBottom) {
          copyOctagonMatrixVarWithoutEquating(work.matrix, *dstIdx, *srcIdx);
          work.isClosed = false;
        }
      }
    }
  }
  if (!work.isBottom && hasAlloc) {
    if (auto srcIdx = getAllocSizeIndex(work, var)) {
      if (auto dstIdx = ensureAllocSizeVar(work, newVar)) {
        work.ensureClosed();
        if (!work.isBottom) {
          copyOctagonMatrixVarWithoutEquating(work.matrix, *dstIdx, *srcIdx);
          work.isClosed = false;
        }
      }
    }
  }
  return std::move(work).toState(/*closeAndCheck=*/true);
}

OctagonState OctagonDomain::minimize(State s) const {
  if (s.isBottom() || s.hasNegativeSelfLoop())
    return OctagonState(true);
  {
    OctagonState::Storage &st = s.ensureMutable();
    if (!st.isMatrixClosed) {
      if (st.closureCache) {
        st.matrix = *st.closureCache;
        st.closureCache.reset();
      } else {
        st.matrix.strongClosureInPlace();
      }
      st.isMatrixClosed = true;
    }
    if (st.matrix.hasNegativeSelfLoop())
      return OctagonState(true);
    st.closureCache.reset();
    st.negLoopCache.store(0, std::memory_order_relaxed);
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
