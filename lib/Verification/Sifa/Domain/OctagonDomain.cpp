//===-- Verification/Sifa/Domain/OctagonDomain.cpp ------------------------===//
//
// Instruction-level block transfer for Sifa Octagon domain.
// Applies sound over-approximating transfer: copy/constant/affine assignments
// update octagon constraints; non-linear ops and memory havoc the result.
// When alias analysis is set, Load/Store use region-based memory (IKOS/CLAM
// style).
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/OctagonDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/Domain/LinearConstraints.h"
#include "Verification/Sifa/Domain/MachineInteger.h"
#include "Verification/Sifa/Domain/MemoryEffects.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemory.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>

using namespace lotus::sifa;

namespace {

constexpr std::size_t kMaxOctagonVars = 128;
constexpr std::size_t kMaxOctagonRegionVars = 96;

std::optional<int64_t> getConstant(const llvm::Value *V);
bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *v);
int64_t floorDiv(int64_t numerator, int64_t denominator);
Interval intervalForClosedVar(const OctagonMatrix &closed, std::size_t idx);

struct WorkingOctagon {
  bool isBottom = false;
  bool isClosed = false;
  std::unordered_map<const llvm::Value *, std::size_t> varToIndex;
  std::map<RegionKey, std::size_t> regionToIndex;
  std::unordered_map<const llvm::Value *, std::size_t> ptrOffsetToIndex;
  std::unordered_map<const llvm::Value *, std::size_t> allocSizeToIndex;
  OctagonMatrix matrix;
  std::unordered_map<const llvm::Value *, Interval> memory;
  OctagonState::RegionMap regionMemory;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers;
  OctagonState::PointerRegionMap pointerRegionMemory;
  std::set<uint32_t> zeroInitRegions;

  explicit WorkingOctagon(const OctagonState &s)
      : isBottom(s.isBottom() || s.hasNegativeSelfLoop()), isClosed(!isBottom),
        varToIndex(s.varToIndex()), regionToIndex(s.regionToIndex()),
        ptrOffsetToIndex(s.ptrOffsetToIndex()),
        allocSizeToIndex(s.allocSizeToIndex()),
        matrix(isBottom ? OctagonMatrix() : s.closedMatrix()),
        memory(s.memory()), regionMemory(s.regionMemory()),
        pointers(s.pointers()), pointerRegionMemory(s.pointerRegionMemory()),
        zeroInitRegions(s.zeroInitRegions()) {}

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

  OctagonState toState(bool closeAndCheck = true) && {
    if (isBottom)
      return OctagonState(true);
    if (closeAndCheck) {
      ensureClosed();
      if (isBottom)
        return OctagonState(true);
    }
    OctagonState out(std::move(varToIndex), std::move(regionToIndex),
                     std::move(ptrOffsetToIndex), std::move(allocSizeToIndex),
                     std::move(matrix), false, isClosed);
    out.compactUnconstrainedVars();
    for (const auto &kv : memory)
      out.setMemory(kv.first, kv.second);
    out.regionMemory() = std::move(regionMemory);
    for (const auto &kv : pointers)
      out.setPointer(kv.first, kv.second);
    out.pointerRegionMemory() = std::move(pointerRegionMemory);
    out.zeroInitRegions() = std::move(zeroInitRegions);
    return out;
  }
};

std::optional<std::size_t> ensureVar(WorkingOctagon &w, const llvm::Value *v) {
  if (!v || llvm::isa<llvm::Constant>(v))
    return std::nullopt;
  auto it = w.varToIndex.find(v);
  if (it != w.varToIndex.end())
    return it->second;
  const std::size_t n = w.totalMatrixVars();
  if (n >= kMaxOctagonVars)
    return std::nullopt;
  w.varToIndex[v] = n;
  w.matrix.appendVarInPlace();
  return n;
}

std::optional<std::size_t> ensureRegionVar(WorkingOctagon &w,
                                           const RegionKey &k) {
  if (!k.isSingletonScalar())
    return std::nullopt;
  auto it = w.regionToIndex.find(k);
  if (it != w.regionToIndex.end())
    return it->second;
  const std::size_t n = w.totalMatrixVars();
  if (n >= kMaxOctagonRegionVars)
    return std::nullopt;
  w.regionToIndex[k] = n;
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
  const std::size_t n = w.totalMatrixVars();
  if (n >= kMaxOctagonVars)
    return std::nullopt;
  w.ptrOffsetToIndex[v] = n;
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
  const std::size_t n = w.totalMatrixVars();
  if (n >= kMaxOctagonVars)
    return std::nullopt;
  w.allocSizeToIndex[v] = n;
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
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  // Forgetting a variable preserves closure among the remaining variables.
  // The unconstrained replacement has implicit diagonal zeros, which the
  // incremental primitive accepts without a preliminary full closure.
  w.matrix.relaxVarInPlace(r);
  if (auto upper = outwardOctagonBound(2 * static_cast<__int128>(c)))
    w.tightenConstraint(2 * r + 1, 2 * r, *upper);
  if (auto lower = outwardOctagonBound(-2 * static_cast<__int128>(c)))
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
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  w.matrix.relaxVarInPlace(r);
  if (interval.isTop())
    return;
  if (interval.hi)
    if (auto upper =
            outwardOctagonBound(2 * static_cast<__int128>(*interval.hi)))
      w.tightenConstraint(2 * r + 1, 2 * r, *upper);
  if (interval.lo)
    if (auto lower =
            outwardOctagonBound(-2 * static_cast<__int128>(*interval.lo)))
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
  if (interval.hi)
    if (auto upper =
            outwardOctagonBound(2 * static_cast<__int128>(*interval.hi)))
      w.tightenConstraint(2 * r + 1, 2 * r, *upper);
  if (interval.lo)
    if (auto lower =
            outwardOctagonBound(-2 * static_cast<__int128>(*interval.lo)))
      w.tightenConstraint(2 * r, 2 * r + 1, *lower);
}

void relaxOverlappingRegionVars(WorkingOctagon &w, const RegionKey &k,
                                bool keepExact) {
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  for (const auto &kv : w.regionToIndex) {
    if (keepExact && kv.first == k)
      continue;
    if (k.overlaps(kv.first))
      w.matrix.relaxVarInPlace(kv.second);
  }
}

void havocAllWorkingMemory(WorkingOctagon &w) {
  w.ensureClosed();
  for (const auto &entry : w.regionToIndex)
    w.matrix.relaxVarInPlace(entry.second);
  w.memory.clear();
  w.regionMemory.clear();
  w.pointerRegionMemory.clear();
  w.zeroInitRegions.clear();
  w.isClosed = false;
}

void havocWorkingRegionId(WorkingOctagon &w, uint32_t regionId) {
  w.regionMemory.havocRegionId(regionId);
  w.pointerRegionMemory.havocRegionId(regionId);
  w.zeroInitRegions.erase(regionId);
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  for (const auto &kv : w.regionToIndex) {
    if (kv.first.regionId == regionId)
      w.matrix.relaxVarInPlace(kv.second);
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
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  for (const auto &kv : w.regionToIndex) {
    if (!O->isStrictlyLocalTo(kv.first.regionId, F))
      w.matrix.relaxVarInPlace(kv.second);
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
  if (it == s.varToIndex().end())
    return Interval::top();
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
  if (!idx)
    return Interval::top();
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

void havocWorkingVar(WorkingOctagon &w, const llvm::Value *v) {
  if (!v)
    return;
  auto it = w.varToIndex.find(v);
  if (it != w.varToIndex.end()) {
    if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
      w.ensureClosed();
      if (w.isBottom)
        return;
    }
    w.matrix.relaxVarInPlace(it->second);
  }
}

void assignWorkingConstant(WorkingOctagon &w, const llvm::Value *res,
                           int64_t c) {
  auto ri = ensureVar(w, res);
  if (!ri)
    return;
  setIndexConstant(w, *ri, c);
}

void assignWorkingCopy(WorkingOctagon &w, const llvm::Value *res,
                       const llvm::Value *src) {
  if (!res || llvm::isa<llvm::Constant>(res))
    return;
  if (res == src)
    return;
  if (auto c = getConstant(src)) {
    assignWorkingConstant(w, res, *c);
    return;
  }
  auto ri = ensureVar(w, res);
  if (!ri)
    return;
  w.matrix.relaxVarInPlace(*ri);
  if (!src)
    return;
  auto si = ensureVar(w, src);
  if (!si)
    return;
  setDifferenceMin(w.matrix, *ri, *si, 0);
  setDifferenceMin(w.matrix, *si, *ri, 0);
  w.isClosed = false;
}

void assignWorkingAffine(WorkingOctagon &w, const llvm::Value *res,
                         const llvm::Value *src, int64_t k) {
  int64_t negK;
  if (__builtin_sub_overflow(int64_t{0}, k, &negK)) {
    havocWorkingVar(w, res);
    return;
  }
  if (res == src) {
    if (k != 0)
      havocWorkingVar(w, res);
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
  auto ri = ensureVar(w, res);
  if (!ri)
    return;
  w.matrix.relaxVarInPlace(*ri);
  auto si = ensureVar(w, src);
  if (!si)
    return;
  setDifferenceMin(w.matrix, *ri, *si, k);
  setDifferenceMin(w.matrix, *si, *ri, negK);
  w.isClosed = false;
}

void assignWorkingInterval(WorkingOctagon &w, const llvm::Value *res,
                           const Interval &interval) {
  if (interval.isBottom()) {
    w.isBottom = true;
    return;
  }
  if (interval.isTop()) {
    havocWorkingVar(w, res);
    return;
  }
  if (auto index = ensureVar(w, res))
    setIndexInterval(w, *index, interval);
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
  if (!ri)
    return;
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
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  w.matrix.relaxVarInPlace(dst);
  setDifferenceMin(w.matrix, dst, src, 0);
  setDifferenceMin(w.matrix, src, dst, 0);
  w.isClosed = false;
}

void assignIndexAffine(WorkingOctagon &w, std::size_t dst, std::size_t src,
                       int64_t k) {
  int64_t negK;
  if (__builtin_sub_overflow(int64_t{0}, k, &negK)) {
    if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
      w.ensureClosed();
      if (w.isBottom)
        return;
    }
    w.matrix.relaxVarInPlace(dst);
    return;
  }
  if (dst == src) {
    if (k != 0) {
      if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
        w.ensureClosed();
        if (w.isBottom)
          return;
      }
      w.matrix.relaxVarInPlace(dst);
    }
    return;
  }
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  w.matrix.relaxVarInPlace(dst);
  setDifferenceMin(w.matrix, dst, src, k);
  setDifferenceMin(w.matrix, src, dst, negK);
  w.isClosed = false;
}

void havocWorkingPtrVars(WorkingOctagon &w, const llvm::Value *v) {
  if (!v)
    return;
  w.pointers.erase(v);
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  if (auto oi = getPtrOffsetIndex(w, v))
    w.matrix.relaxVarInPlace(*oi);
  if (auto ai = getAllocSizeIndex(w, v))
    w.matrix.relaxVarInPlace(*ai);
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
    if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
      w.ensureClosed();
      if (w.isBottom)
        return;
    }
    w.matrix.relaxVarInPlace(*oi);
  }
  if (!pv.allocBytes.isTop()) {
    if (auto ai = ensureAllocSizeVar(w, res))
      setIndexInterval(w, *ai, pv.allocBytes);
  } else if (auto ai = getAllocSizeIndex(w, res)) {
    if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
      w.ensureClosed();
      if (w.isBottom)
        return;
    }
    w.matrix.relaxVarInPlace(*ai);
  }
}

void foldRecencyForWorkingRegion(WorkingOctagon &w, uint32_t summaryId,
                                 uint32_t recentId) {
  if (summaryId == 0 || recentId == 0 || summaryId == recentId)
    return;
  w.regionMemory.foldRecentToSummary(recentId, summaryId);
  w.pointerRegionMemory.foldRecentToSummary(recentId, summaryId);
  w.zeroInitRegions.erase(recentId);
  for (auto &kv : w.pointers)
    kv.second.replaceRegionId(recentId, summaryId);
  w.pointerRegionMemory.transformValues([&](PointerAbstractValue &pv) {
    pv.replaceRegionId(recentId, summaryId);
  });
  if (!w.isClosed && w.matrix.hasAnyNegativeEntry()) {
    w.ensureClosed();
    if (w.isBottom)
      return;
  }
  for (const auto &kv : w.regionToIndex) {
    if (kv.first.regionId == recentId)
      w.matrix.relaxVarInPlace(kv.second);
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
    if (!w.isClosed && w.matrix.hasAnyNegativeEntry())
      w.ensureClosed();
    if (!w.isBottom)
      w.matrix.relaxVarInPlace(*dstOff);
  }

  auto srcAlloc = src ? getAllocSizeIndex(w, src) : std::nullopt;
  if (srcAlloc) {
    if (auto dstAlloc = ensureAllocSizeVar(w, res))
      assignIndexCopy(w, *dstAlloc, *srcAlloc);
  } else if (!resolvedSrc.allocBytes.isTop()) {
    if (auto dstAlloc = ensureAllocSizeVar(w, res))
      setIndexInterval(w, *dstAlloc, resolvedSrc.allocBytes);
  } else if (auto dstAlloc = getAllocSizeIndex(w, res)) {
    if (!w.isClosed && w.matrix.hasAnyNegativeEntry())
      w.ensureClosed();
    if (!w.isBottom)
      w.matrix.relaxVarInPlace(*dstAlloc);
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

  struct PhiUpdate {
    const llvm::PHINode *phi;
    const llvm::Value *incoming;
    Interval interval;
    bool incomingTracked;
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
          pv.isDefinitelyNull() ? Interval::point(0) : Interval::top(), false,
          true, pv, incoming ? getPtrOffsetIndex(w, incoming) : std::nullopt,
          incoming ? getAllocSizeIndex(w, incoming) : std::nullopt});
    } else {
      const Interval incomingInterval = intervalForWorkingValue(w, incoming);
      if (incomingInterval.isBottom() || w.isBottom) {
        w.isBottom = true;
        return;
      }
      updates.push_back(PhiUpdate{
          phi, incoming, incomingInterval,
          incoming && !llvm::isa<llvm::Constant>(incoming) &&
              w.varToIndex.count(incoming) > 0,
          false, PointerAbstractValue::top(), std::nullopt, std::nullopt});
    }
  }
  if (updates.empty())
    return;

  for (const auto &upd : updates) {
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
    } else if (!upd.interval.isTop()) {
      assignWorkingInterval(w, upd.phi, upd.interval);
    } else if (upd.incomingTracked) {
      assignWorkingCopy(w, upd.phi, upd.incoming);
    } else {
      havocWorkingVar(w, upd.phi);
    }
    if (w.isBottom)
      return;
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
  if (!lhsIndex || !rhsIndex)
    return;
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
        if (off.isBottom() || sz.isBottom()) {
          w.isBottom = true;
          return;
        }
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
      return;
    }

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
        if (baseL && baseR && *baseL == *baseR && pL.offset.isPoint() &&
            pR.offset.isPoint() && *pL.offset.lo == *pR.offset.lo) {
          w.isBottom = true;
        }
      }
      return;
    }

    if (llvm::CmpInst::isUnsigned(predicate)) {
      auto baseL = pL.singleKnownRegionId();
      auto baseR = pR.singleKnownRegionId();
      if (baseL && baseR && *baseL == *baseR && pL.offset.lo.has_value() &&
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

  const Interval lhs = intervalForWorkingValue(w, lhsValue);
  const Interval rhs = intervalForWorkingValue(w, rhsValue);
  if (lhs.isBottom() || rhs.isBottom() || w.isBottom) {
    w.isBottom = true;
    return;
  }
  if (lhsValue->getType()->isIntegerTy(1) &&
      llvm::CmpInst::isSigned(predicate)) {
    if (lhs.isPoint() && rhs.isPoint()) {
      const int64_t lSigned = (*lhs.lo & 1) ? int64_t{-1} : int64_t{0};
      const int64_t rSigned = (*rhs.lo & 1) ? int64_t{-1} : int64_t{0};
      if (!evaluatePredicate(predicate, lSigned, rSigned))
        w.isBottom = true;
    }
    return;
  }
  if (llvm::CmpInst::isUnsigned(predicate) &&
      ((!lhs.lo.has_value() || *lhs.lo < 0) ||
       (!rhs.lo.has_value() || *rhs.lo < 0))) {
    return;
  }

  if (lhs.isPoint() && rhs.isPoint()) {
    if (!evaluatePredicate(predicate, *lhs.lo, *rhs.lo))
      w.isBottom = true;
    return;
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
    if (lhs.isPoint() && rhs.isPoint() && lhs.lo == rhs.lo)
      w.isBottom = true;
    return;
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
                              const llvm::DataLayout *dl) {
  if (callerState.isBottom() || callerState.hasNegativeSelfLoop() || !t.call ||
      !t.callee)
    return callerState.isBottom() || callerState.hasNegativeSelfLoop()
               ? OctagonState(true)
               : callerState;
  WorkingOctagon projected{OctagonState(false)};
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const OctagonMatrix &callerClosed = callerState.closedMatrix();

  std::vector<std::pair<std::size_t, std::size_t>> copiedPairs;
  for (const auto &kv : callerState.varToIndex()) {
    if (!isFunctionLocalValue(caller, kv.first)) {
      if (auto dst = ensureVar(projected, kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
    }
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
    if (!isFunctionLocalValue(caller, kv.first)) {
      if (auto dst = ensurePtrOffsetVar(projected, kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
    }
  }
  for (const auto &kv : callerState.allocSizeToIndex()) {
    if (!isFunctionLocalValue(caller, kv.first)) {
      if (auto dst = ensureAllocSizeVar(projected, kv.first))
        copiedPairs.emplace_back(kv.second, *dst);
    }
  }
  for (const auto &p1 : copiedPairs) {
    for (const auto &p2 : copiedPairs) {
      for (int s1 = 0; s1 < 2; ++s1) {
        for (int s2 = 0; s2 < 2; ++s2) {
          if (auto c = callerClosed.get(2 * p1.first + s1, 2 * p2.first + s2))
            projected.matrix.setMin(2 * p1.second + s1, 2 * p2.second + s2, *c);
        }
      }
    }
  }
  projected.isClosed = false;

  for (const auto &kv : callerState.memory())
    projected.memory[kv.first] = kv.second;
  for (const auto &kv : callerState.pointers()) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.pointers[kv.first] = kv.second;
  }
  projected.regionMemory = callerState.regionMemory();
  projected.pointerRegionMemory = callerState.pointerRegionMemory();
  projected.zeroInitRegions = callerState.zeroInitRegions();
  if (oracle) {
    auto shouldDrop = [&](const RegionKey &k) {
      return (caller && oracle->isStrictlyLocalTo(k.regionId, *caller)) ||
             oracle->isLocalAllocaOf(k.regionId, *t.callee);
    };
    projected.regionMemory.eraseIf(shouldDrop);
    projected.pointerRegionMemory.eraseIf(shouldDrop);
    for (auto zit = projected.zeroInitRegions.begin();
         zit != projected.zeroInitRegions.end();) {
      if ((caller && oracle->isStrictlyLocalTo(*zit, *caller)) ||
          oracle->isLocalAllocaOf(*zit, *t.callee))
        zit = projected.zeroInitRegions.erase(zit);
      else
        ++zit;
    }
  }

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
        if (!pv.offset.isTop()) {
          if (auto oi = ensurePtrOffsetVar(projected, &formal))
            setIndexInterval(projected, *oi, pv.offset);
        }
        if (!pv.allocBytes.isTop()) {
          if (auto ai = ensureAllocSizeVar(projected, &formal))
            setIndexInterval(projected, *ai, pv.allocBytes);
        }
      }
    } else if (actual && !isFunctionLocalValue(caller, actual) &&
               !llvm::isa<llvm::Constant>(actual) &&
               projected.varToIndex.count(actual) > 0) {
      assignWorkingCopy(projected, &formal, actual);
    } else {
      assignWorkingInterval(projected, &formal,
                            intervalForValue(callerState, actual));
    }
    ++actualIndex;
  }
  return std::move(projected).toState(/*closeAndCheck=*/true);
}

Interval returnedInterval(const llvm::Function &callee,
                          const OctagonState &calleeSummary) {
  if (!callee.empty()) {
    const llvm::Value *retSlot = &callee.getEntryBlock();
    if (calleeSummary.varToIndex().count(retSlot) > 0)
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
                              const llvm::DataLayout *dl) {
  if (callerState.isBottom() || callerState.hasNegativeSelfLoop() ||
      calleeSummary.isBottom() || calleeSummary.hasNegativeSelfLoop())
    return OctagonState(true);
  WorkingOctagon out(callerState);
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

  std::set<uint32_t> strictlyLocalRegions;
  if (oracle && caller) {
    for (const auto &kv : callerState.regionMemory().entries()) {
      if (oracle->isStrictlyLocalTo(kv.first.regionId, *caller))
        strictlyLocalRegions.insert(kv.first.regionId);
    }
    for (const auto &kv : callerState.regionMemory().smashedEntries()) {
      if (oracle->isStrictlyLocalTo(kv.first, *caller))
        strictlyLocalRegions.insert(kv.first);
    }
    for (const auto &kv : callerState.pointerRegionMemory().entries()) {
      if (oracle->isStrictlyLocalTo(kv.first.regionId, *caller))
        strictlyLocalRegions.insert(kv.first.regionId);
    }
    for (const auto &kv : callerState.pointerRegionMemory().smashedEntries()) {
      if (oracle->isStrictlyLocalTo(kv.first, *caller))
        strictlyLocalRegions.insert(kv.first);
    }
    for (uint32_t zid : callerState.zeroInitRegions()) {
      if (oracle->isStrictlyLocalTo(zid, *caller))
        strictlyLocalRegions.insert(zid);
    }
  }

  for (const auto &kv : out.regionToIndex) {
    if (!(oracle && caller &&
          oracle->isStrictlyLocalTo(kv.first.regionId, *caller)))
      out.matrix.relaxVarInPlace(kv.second);
  }
  out.isClosed = false;

  out.regionMemory = calleeSummary.regionMemory();
  out.pointerRegionMemory = calleeSummary.pointerRegionMemory();
  out.zeroInitRegions = calleeSummary.zeroInitRegions();
  if (oracle) {
    auto isPrivateFrameRegion = [&](uint32_t regionId) {
      return (callee && oracle->isLocalAllocaOf(regionId, *callee)) ||
             (caller && oracle->isStrictlyLocalTo(regionId, *caller));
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
        if (!out.isClosed && out.matrix.hasAnyNegativeEntry())
          out.ensureClosed();
        if (!out.isBottom)
          out.matrix.relaxVarInPlace(*dstAlloc);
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
        if (!out.isClosed && out.matrix.hasAnyNegativeEntry())
          out.ensureClosed();
        if (!out.isBottom)
          out.matrix.relaxVarInPlace(*dstOff);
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
      if (!cond.isBottom() && !cond.containsZero())
        assignWorkingInterval(out, res, trueVal);
      else if (cond.isPoint() && cond.lo && *cond.lo == 0)
        assignWorkingInterval(out, res, falseVal);
      else
        assignWorkingInterval(out, res, trueVal.join(falseVal));
      break;
    }
    case llvm::Instruction::ICmp: {
      const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
      Interval L = intervalForWorkingValue(out, Cmp->getOperand(0));
      Interval R = intervalForWorkingValue(out, Cmp->getOperand(1));
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      const unsigned opBw =
          Cmp->getOperand(0)->getType()->isIntegerTy()
              ? Cmp->getOperand(0)->getType()->getIntegerBitWidth()
              : 0;
      Interval cmpRes{0, 1, false};
      switch (Cmp->getPredicate()) {
      case llvm::CmpInst::ICMP_EQ:
        if (L.isPoint() && R.isPoint() && *L.lo == *R.lo)
          cmpRes = Interval::point(1);
        else if (L.intersect(R).isBottom())
          cmpRes = Interval::point(0);
        break;
      case llvm::CmpInst::ICMP_NE:
        if (L.isPoint() && R.isPoint() && *L.lo == *R.lo)
          cmpRes = Interval::point(0);
        else if (L.intersect(R).isBottom())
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
        const auto pred = Cmp->getPredicate();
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
        break;
      }
      case llvm::CmpInst::ICMP_ULT:
      case llvm::CmpInst::ICMP_ULE:
      case llvm::CmpInst::ICMP_UGT:
      case llvm::CmpInst::ICMP_UGE: {
        if (L.lo && *L.lo >= 0 && R.lo && *R.lo >= 0) {
          const auto pred = Cmp->getPredicate();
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
      auto result = machine_integer::transfer(I, [&](const llvm::Value *v) {
        return intervalForWorkingValue(out, v);
      });
      assignWorkingInterval(out, res, result.value_or(Interval::top()));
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
  WorkingOctagon out(in);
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
  WorkingOctagon out(in);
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
  WorkingOctagon out(in);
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

OctagonState OctagonDomain::postCall(const Transition &t,
                                     const OctagonState &callerState) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return projectCallState(t, callerState, O, dl);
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
  return mergeReturnState(t, callerState, calleeSummary, O, dl);
}

void OctagonState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  (bottom)\n";
    return;
  }
  out << "  variables: " << varToIndex_.size();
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

Interval OctagonDomain::queryInterval(const OctagonState &state,
                                      const llvm::Value *v) {
  return intervalForValue(state, v);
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
  WorkingOctagon out(in);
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
  WorkingOctagon work(state);
  if (iv.isBottom()) {
    state = State(true);
    return;
  }
  if (auto index = ensureVar(work, v))
    tightenIndexInterval(work, *index, iv);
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

void OctagonDomain::addConstraints(
    State &state, const std::vector<LinearConstraint> &constraints) {
  WorkingOctagon work(state);
  auto addOctagonal = [&](const LinearExpression &expression) {
    if (expression.terms.size() != 2)
      return;
    auto a = expression.terms.begin(), b = std::next(a);
    if (abs(a->second) != 1 || abs(b->second) != 1)
      return;
    Integer limit = -expression.constant;
    if (limit > Integer(std::numeric_limits<int64_t>::max()))
      return;
    // Check the negated bound, not its constant operand: +2^63 is outside
    // int64, while the corresponding DBM limit -2^63 is representable.
    const int64_t bound = limit < Integer(std::numeric_limits<int64_t>::min())
                              ? std::numeric_limits<int64_t>::min()
                              : limit.int64();
    auto ai = ensureVar(work, a->first), bi = ensureVar(work, b->first);
    if (!ai || !bi)
      return;
    std::size_t row = 2 * *ai + (a->second > 0 ? 1 : 0);
    std::size_t col = 2 * *bi + (b->second > 0 ? 0 : 1);
    work.matrix.setMin(row, col, bound);
    work.matrix.setMin(col ^ 1, row ^ 1, bound);
    work.isClosed = false;
  };
  for (const auto &constraint : constraints) {
    if (constraint.relation == LinearRelation::NotEqual)
      continue;
    addOctagonal(constraint.expression);
    if (constraint.relation == LinearRelation::Equal) {
      LinearExpression inverse;
      inverse.add(constraint.expression, -1);
      addOctagonal(inverse);
    }
  }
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
  state = std::move(work).toState();
}

void OctagonDomain::assignLinear(State &state, const llvm::Value *destination,
                                 const LinearExpression &inputExpression) {
  WorkingOctagon work(state);
  if (work.isBottom) {
    state = State(true);
    return;
  }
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
