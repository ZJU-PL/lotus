//===-- Verification/Plasma/Domain/Numeric/PackedOctagonDomain.cpp ----------===//
//
// Implementation of OctagonPack, PackedOctagonState, and PackedOctagonDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"
#include "Verification/Plasma/Memory/SingletonScalars.h"
#include "Verification/Plasma/Memory/RegionMemory.h"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

namespace {

//===----------------------------------------------------------------------===//
// Low-level Octagon & LLVM IR Helpers
//===----------------------------------------------------------------------===//

int64_t floorHalf64(int64_t x) {
  return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
}

__int128 floorHalf128(__int128 x) {
  return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
}

std::optional<int64_t> outwardOctagonBound(__int128 bound) {
  if (bound > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return bound < std::numeric_limits<int64_t>::min()
             ? std::numeric_limits<int64_t>::min()
             : static_cast<int64_t>(bound);
}

Interval intervalFromMatrixVar(const OctagonMatrix &m, std::size_t idx) {
  std::optional<int64_t> lo, hi;
  if (auto l = m.get(2 * idx, 2 * idx + 1))
    lo = -floorHalf64(*l);
  if (auto h = m.get(2 * idx + 1, 2 * idx))
    hi = floorHalf64(*h);
  if (lo && hi && *lo > *hi)
    return Interval::bottom();
  return Interval{lo, hi, false};
}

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
  if (segmentStart)
    return segmentStart->getIterator();
  auto it = bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;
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

void setDifferenceMin(OctagonMatrix &m, std::size_t lhsIdx, std::size_t rhsIdx,
                      int64_t bound) {
  m.setMin(2 * rhsIdx, 2 * lhsIdx, bound);
  m.setMin(2 * lhsIdx + 1, 2 * rhsIdx + 1, bound);
}

void tightenMatrixVarInterval(OctagonMatrix &m, bool &isClosed, std::size_t idx,
                              const Interval &iv, bool &isBottom) {
  if (isBottom)
    return;
  if (iv.isBottom()) {
    isBottom = true;
    return;
  }
  if (iv.isTop())
    return;
  std::optional<int64_t> upper;
  std::optional<int64_t> lower;
  if (iv.hi)
    upper = outwardOctagonBound(2 * static_cast<__int128>(*iv.hi));
  if (iv.lo)
    lower = outwardOctagonBound(-2 * static_cast<__int128>(*iv.lo));
  if (!upper && !lower)
    return;
  if (isClosed && m.isSparseClosed() && m.isImplicitUnaryStrengthened() &&
      !m.hasBinaryConstraintOnVar(idx)) {
    if (!m.setIsolatedUnaryClosed(idx, lower, upper))
      isBottom = true;
    return;
  }
  auto applyEdge = [&](std::size_t r, std::size_t c, int64_t bound) {
    if (isBottom)
      return;
    if (isClosed) {
      m.tightenAndClose(r, c, bound);
      if (m.hasNegativeSelfLoop())
        isBottom = true;
    } else {
      m.setMin(r, c, bound);
      m.setMin(c ^ 1, r ^ 1, bound);
    }
  };
  if (upper)
    applyEdge(2 * idx + 1, 2 * idx, *upper);
  if (lower)
    applyEdge(2 * idx, 2 * idx + 1, *lower);
}

/// Split an OctagonPack into >=2-variable connected relational packs and
/// demoted 1-variable unary intervals. Returns false iff bottom is detected.
bool splitPackIntoComponents(
    OctagonPack &&pack, bool checkNegativeLoops,
    std::vector<std::pair<std::vector<const llvm::Value *>,
                          PackedOctagonState::PackPtr>> &relPacksOut,
    std::vector<std::pair<const llvm::Value *, Interval>> &demotedUnaryOut) {
  if (checkNegativeLoops && pack.hasNegativeSelfLoop())
    return false;
  const std::size_t total = pack.matrix.numVars();
  if (total == 0)
    return true;

  llvm::SmallVector<std::size_t, 64> parent(total);
  for (std::size_t v = 0; v < total; ++v)
    parent[v] = v;
  auto findRoot = [&](std::size_t x) {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  };
  pack.matrix.forEachExplicitEntry(
      [&](std::size_t r, std::size_t c, int64_t) {
        const std::size_t u = r / 2;
        const std::size_t v = c / 2;
        if (u != v) {
          std::size_t ru = findRoot(u);
          std::size_t rv = findRoot(v);
          if (ru != rv) {
            if (ru < rv)
              parent[rv] = ru;
            else
              parent[ru] = rv;
          }
        }
      });

  llvm::SmallVector<std::uint8_t, 64> isLive(total, 0);
  llvm::SmallVector<std::size_t, 64> compHead(total, total);
  llvm::SmallVector<std::size_t, 64> nextVar(total, total);
  llvm::SmallVector<std::size_t, 64> liveRoots;
  std::size_t liveCount = 0;
  for (std::size_t idx = total; idx-- > 0;) {
    if (idx < pack.indexToVar.size() && pack.indexToVar[idx] != nullptr &&
        pack.matrix.hasAnyConstraintOnVar(idx)) {
      isLive[idx] = 1;
      ++liveCount;
      const std::size_t r = findRoot(idx);
      if (compHead[r] == total)
        liveRoots.push_back(r);
      nextVar[idx] = compHead[r];
      compHead[r] = idx;
    }
  }
  if (liveCount == 0)
    return true;

  // Zero-copy fast path: single connected pack with all indices live.
  if (liveRoots.size() == 1 && liveCount == total && liveCount >= 2 &&
      pack.indexToVar.size() == total) {
    std::vector<const llvm::Value *> vars(pack.indexToVar.begin(),
                                          pack.indexToVar.end());
    relPacksOut.emplace_back(
        std::move(vars), std::make_shared<const OctagonPack>(std::move(pack)));
    return true;
  }

  // Deterministic ascending root order matching connectedComponents().
  std::sort(liveRoots.begin(), liveRoots.end());
  llvm::SmallVector<std::size_t, 32> liveIndices;
  for (std::size_t r : liveRoots) {
    liveIndices.clear();
    for (std::size_t idx = compHead[r]; idx != total; idx = nextVar[idx])
      liveIndices.push_back(idx);
    if (liveIndices.size() == 1) {
      const std::size_t idx = liveIndices[0];
      const llvm::Value *v = pack.indexToVar[idx];
      Interval iv = intervalFromMatrixVar(pack.matrix, idx);
      if (iv.isBottom())
        return false;
      if (!iv.isTop())
        demotedUnaryOut.emplace_back(v, iv);
      continue;
    }
    OctagonPack sub(liveIndices.size());
    std::vector<std::size_t> copy(2 * liveIndices.size(), pack.matrix.dim());
    std::vector<const llvm::Value *> vars;
    vars.reserve(liveIndices.size());
    for (std::size_t k = 0; k < liveIndices.size(); ++k) {
      const std::size_t oldIdx = liveIndices[k];
      const llvm::Value *v = pack.indexToVar[oldIdx];
      sub.varToIndex[v] = k;
      sub.indexToVar[k] = v;
      vars.push_back(v);
      copy[2 * k] = 2 * oldIdx;
      copy[2 * k + 1] = 2 * oldIdx + 1;
    }
    sub.matrix = pack.matrix.rearrange(copy);
    sub.isClosed = pack.isClosed;
    relPacksOut.emplace_back(
        std::move(vars), std::make_shared<const OctagonPack>(std::move(sub)));
  }
  return true;
}

template <typename PtrLookupFn, typename IntLookupFn>
PointerAbstractValue
resolvePointerGeneric(const llvm::Value *V, const HeapRegionOracle *oracle,
                      const llvm::DataLayout *dl, const llvm::Function *F,
                      PtrLookupFn &&ptrLookup, IntLookupFn &&intLookup) {
  if (!dl && oracle)
    dl = &oracle->getDataLayout();
  if (!V || !V->getType()->isPointerTy())
    return PointerAbstractValue::top();
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return PointerAbstractValue::nullPtr();
    return PointerAbstractValue::top();
  }
  if (auto opt = ptrLookup(V))
    return *opt;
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
    return p;
  }
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast) {
      return resolvePointerGeneric(CE->getOperand(0), oracle, dl, F, ptrLookup,
                                   intLookup);
    }
    if (CE->getOpcode() == llvm::Instruction::AddrSpaceCast) {
      const auto *srcPT =
          llvm::dyn_cast<llvm::PointerType>(CE->getOperand(0)->getType());
      const auto *dstPT = llvm::dyn_cast<llvm::PointerType>(CE->getType());
      if (srcPT && dstPT && srcPT->getAddressSpace() == 0 &&
          dstPT->getAddressSpace() == 0) {
        return resolvePointerGeneric(CE->getOperand(0), oracle, dl, F,
                                     ptrLookup, intLookup);
      }
    }
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base = resolvePointerGeneric(
          GEP->getPointerOperand(), oracle, dl, F, ptrLookup, intLookup);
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
  return PointerAbstractValue::top();
}

} // namespace

//===----------------------------------------------------------------------===//
// OctagonPack Implementation
//===----------------------------------------------------------------------===//

const OctagonMatrix &OctagonPack::closedMatrix() const {
  if (isClosed)
    return matrix;
  if (!closureCache)
    closureCache =
        std::make_shared<const OctagonMatrix>(matrix.strongClosure());
  return *closureCache;
}

bool OctagonPack::hasNegativeSelfLoop() const {
  const int8_t cached = negLoopCache_.load(std::memory_order_relaxed);
  if (cached >= 0)
    return cached != 0;
  bool neg = false;
  if (matrix.dim() == 0) {
    neg = false;
  } else if (isClosed) {
    neg = matrix.hasNegativeSelfLoop();
  } else if (!closureCache && !matrix.hasAnyNegativeEntry()) {
    neg = false;
  } else {
    neg = closedMatrix().hasNegativeSelfLoop();
  }
  negLoopCache_.store(neg ? 1 : 0, std::memory_order_relaxed);
  return neg;
}

bool OctagonPack::isTop() const {
  if (varToIndex.empty())
    return true;
  for (const auto &kv : varToIndex) {
    if (matrix.hasAnyConstraintOnVar(kv.second))
      return false;
  }
  return true;
}

Interval OctagonPack::queryInterval(const llvm::Value *v) const {
  auto it = varToIndex.find(v);
  if (it == varToIndex.end())
    return Interval::top();
  const OctagonMatrix &c = closedMatrix();
  if (c.hasNegativeSelfLoop())
    return Interval::bottom();
  return intervalFromMatrixVar(c, it->second);
}

std::optional<int64_t>
OctagonPack::queryDiffBound(const llvm::Value *v1,
                            const llvm::Value *v2) const {
  if (v1 == v2)
    return hasNegativeSelfLoop() ? std::nullopt : std::optional<int64_t>(0);
  auto it1 = varToIndex.find(v1);
  auto it2 = varToIndex.find(v2);
  if (it1 == varToIndex.end() || it2 == varToIndex.end())
    return std::nullopt;
  const OctagonMatrix &c = closedMatrix();
  if (c.hasNegativeSelfLoop())
    return std::nullopt;
  return c.get(2 * it2->second, 2 * it1->second);
}

OctagonPack OctagonPack::mergeDisjoint(const OctagonPack &a,
                                       const OctagonPack &b,
                                       bool preserveClosureIfBothClosed) {
  if (a.empty())
    return b;
  if (b.empty())
    return a;
  llvm::SmallVector<const llvm::Value *, 8> mergedVars;
  mergedVars.reserve(a.varToIndex.size() + b.varToIndex.size());
  std::vector<std::pair<std::size_t, std::size_t>> mapA;
  std::vector<std::pair<std::size_t, std::size_t>> mapB;
  mapA.reserve(a.varToIndex.size());
  mapB.reserve(b.varToIndex.size());

  llvm::SmallDenseMap<const llvm::Value *, std::size_t, 8> outMap;
  outMap.reserve(a.varToIndex.size() + b.varToIndex.size());

  for (std::size_t i = 0; i < a.indexToVar.size(); ++i) {
    if (const llvm::Value *v = a.indexToVar[i]) {
      const std::size_t dst = mergedVars.size();
      mergedVars.push_back(v);
      outMap[v] = dst;
      mapA.emplace_back(i, dst);
    }
  }
  for (std::size_t i = 0; i < b.indexToVar.size(); ++i) {
    if (const llvm::Value *v = b.indexToVar[i]) {
      auto it = outMap.find(v);
      if (it == outMap.end()) {
        const std::size_t dst = mergedVars.size();
        mergedVars.push_back(v);
        outMap[v] = dst;
        mapB.emplace_back(i, dst);
      } else {
        mapB.emplace_back(i, it->second);
      }
    }
  }

  OctagonPack out;
  out.varToIndex = std::move(outMap);
  out.indexToVar = std::move(mergedVars);
  const bool canPreserve = preserveClosureIfBothClosed && a.isClosed && b.isClosed;
  out.matrix = OctagonMatrix::mergeDisjoint(a.matrix, mapA, b.matrix, mapB,
                                            out.indexToVar.size(), canPreserve);
  out.isClosed = canPreserve && out.matrix.isSparseClosed();
  if (out.isClosed)
    out.negLoopCache_.store(0, std::memory_order_relaxed);
  return out;
}

namespace {

OctagonPack buildPackFromPairs(
    const std::vector<const llvm::Value *> &keys,
    const std::vector<std::size_t> &keptPositions, OctagonMatrix &&mat,
    bool isClosed) {
  OctagonPack out(keptPositions.size());
  out.varToIndex.reserve(keptPositions.size());
  for (std::size_t k = 0; k < keptPositions.size(); ++k) {
    const llvm::Value *v = keys[keptPositions[k]];
    out.varToIndex[v] = k;
    out.indexToVar[k] = v;
  }
  out.matrix = std::move(mat);
  out.isClosed = isClosed;
  return out;
}

void collectSharedPackPairs(
    const OctagonPack &a, const OctagonPack &b,
    std::vector<const llvm::Value *> &sharedVars,
    std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs) {
  sharedVars.clear();
  sharedPairs.clear();
  const auto &smaller =
      (a.varToIndex.size() <= b.varToIndex.size()) ? a.varToIndex : b.varToIndex;
  const auto &larger =
      (a.varToIndex.size() <= b.varToIndex.size()) ? b.varToIndex : a.varToIndex;
  const bool aSmaller = (a.varToIndex.size() <= b.varToIndex.size());
  sharedVars.reserve(smaller.size());
  sharedPairs.reserve(smaller.size());
  for (const auto &kv : smaller) {
    auto it = larger.find(kv.first);
    if (it == larger.end())
      continue;
    sharedVars.push_back(kv.first);
    sharedPairs.emplace_back(aSmaller ? kv.second : it->second,
                             aSmaller ? it->second : kv.second);
  }
}

void collectUnionPackPairs(
    const OctagonPack &a, const OctagonPack &b,
    std::vector<const llvm::Value *> &unionVars,
    std::vector<std::pair<std::size_t, std::size_t>> &unionPairs) {
  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
  unionVars.clear();
  unionPairs.clear();
  unionVars.reserve(a.varToIndex.size() + b.varToIndex.size());
  unionPairs.reserve(a.varToIndex.size() + b.varToIndex.size());
  for (const auto &kv : a.varToIndex) {
    auto it = b.varToIndex.find(kv.first);
    unionVars.push_back(kv.first);
    unionPairs.emplace_back(kv.second,
                            (it != b.varToIndex.end()) ? it->second : kNone);
  }
  for (const auto &kv : b.varToIndex) {
    if (a.varToIndex.count(kv.first) == 0) {
      unionVars.push_back(kv.first);
      unionPairs.emplace_back(kNone, kv.second);
    }
  }
}

} // namespace

OctagonPack OctagonPack::join(const OctagonPack &a, const OctagonPack &b) {
  std::vector<const llvm::Value *> sharedVars;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  collectSharedPackPairs(a, b, sharedVars, sharedPairs);
  if (sharedPairs.empty())
    return OctagonPack();
  std::vector<std::size_t> kept;
  OctagonMatrix mat = OctagonMatrix::fusedJoin(
      a.closedMatrix(), b.closedMatrix(), sharedPairs, kept);
  const bool closed = mat.isSparseClosed();
  OctagonPack out = buildPackFromPairs(sharedVars, kept, std::move(mat), closed);
  if (closed)
    out.negLoopCache_.store(0, std::memory_order_relaxed);
  return out;
}

OctagonPack OctagonPack::widen(const OctagonPack &prev,
                               const OctagonPack &next) {
  std::vector<const llvm::Value *> sharedVars;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  collectSharedPackPairs(prev, next, sharedVars, sharedPairs);
  if (sharedPairs.empty())
    return OctagonPack();
  std::vector<std::size_t> kept;
  // Keep prev unclosed per Miné's octagon widening for termination.
  OctagonMatrix mat = OctagonMatrix::fusedWiden(
      prev.matrix, next.closedMatrix(), sharedPairs, kept);
  return buildPackFromPairs(sharedVars, kept, std::move(mat), false);
}

OctagonPack OctagonPack::widenWithThresholds(
    const OctagonPack &prev, const OctagonPack &next,
    const std::vector<int64_t> &thresholds) {
  if (thresholds.empty())
    return widen(prev, next);
  std::vector<const llvm::Value *> sharedVars;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  collectSharedPackPairs(prev, next, sharedVars, sharedPairs);
  if (sharedPairs.empty())
    return OctagonPack();
  std::vector<std::size_t> kept;
  OctagonMatrix mat = OctagonMatrix::fusedWidenWithThresholds(
      prev.matrix, next.closedMatrix(), sharedPairs, kept, thresholds);
  return buildPackFromPairs(sharedVars, kept, std::move(mat), false);
}

OctagonPack OctagonPack::meet(const OctagonPack &a, const OctagonPack &b) {
  return narrow(a, b);
}

OctagonPack OctagonPack::narrow(const OctagonPack &a, const OctagonPack &b) {
  std::vector<const llvm::Value *> unionVars;
  std::vector<std::pair<std::size_t, std::size_t>> unionPairs;
  collectUnionPackPairs(a, b, unionVars, unionPairs);
  if (unionPairs.empty())
    return OctagonPack();
  std::vector<std::size_t> kept;
  OctagonMatrix mat = OctagonMatrix::fusedNarrow(
      a.closedMatrix(), b.closedMatrix(), unionPairs, kept);
  return buildPackFromPairs(unionVars, kept, std::move(mat), false);
}

OctagonPack OctagonPack::narrowWithThresholds(
    const OctagonPack &a, const OctagonPack &b,
    const std::vector<int64_t> &thresholds) {
  std::vector<const llvm::Value *> unionVars;
  std::vector<std::pair<std::size_t, std::size_t>> unionPairs;
  collectUnionPackPairs(a, b, unionVars, unionPairs);
  if (unionPairs.empty())
    return OctagonPack();
  std::vector<std::size_t> kept;
  OctagonMatrix mat = OctagonMatrix::fusedNarrowWithThresholds(
      a.closedMatrix(), b.closedMatrix(), unionPairs, kept, thresholds);
  return buildPackFromPairs(unionVars, kept, std::move(mat), false);
}

OctagonPack OctagonPack::narrowDescending(const OctagonPack &a,
                                          const OctagonPack &b) {
  std::vector<const llvm::Value *> unionVars;
  std::vector<std::pair<std::size_t, std::size_t>> unionPairs;
  collectUnionPackPairs(a, b, unionVars, unionPairs);
  if (unionPairs.empty())
    return OctagonPack();
  std::vector<std::size_t> kept;
  OctagonMatrix mat = OctagonMatrix::fusedNarrowDescending(
      a.closedMatrix(), b.closedMatrix(), unionPairs, kept);
  return buildPackFromPairs(unionVars, kept, std::move(mat), false);
}

bool OctagonPack::isContainedIn(const OctagonPack &other) const {
  if (this == &other)
    return true;
  if (hasNegativeSelfLoop())
    return true;
  if (other.hasNegativeSelfLoop())
    return false;
  const OctagonMatrix &aClosed = closedMatrix();
  const OctagonMatrix &bClosed = other.closedMatrix();
  return bClosed.forEachExplicitEntryWhile(
      [&](std::size_t rB, std::size_t cB, int64_t cb) {
        if (rB == cB && cb >= 0)
          return true;
        const std::size_t v1 = rB / 2;
        const std::size_t v2 = cB / 2;
        if (v1 >= other.indexToVar.size() || v2 >= other.indexToVar.size())
          return true;
        const llvm::Value *val1 = other.indexToVar[v1];
        const llvm::Value *val2 = other.indexToVar[v2];
        if (!val1 || !val2)
          return true;
        auto it1 = varToIndex.find(val1);
        auto it2 = varToIndex.find(val2);
        if (it1 == varToIndex.end() || it2 == varToIndex.end())
          return false;
        auto ca =
            aClosed.get(2 * it1->second + (rB & 1), 2 * it2->second + (cB & 1));
        return ca && *ca <= cb;
      });
}

bool OctagonPack::operator==(const OctagonPack &other) const {
  if (this == &other)
    return true;
  const bool b1 = hasNegativeSelfLoop();
  const bool b2 = other.hasNegativeSelfLoop();
  if (b1 != b2)
    return false;
  if (b1)
    return true;
  return isContainedIn(other) && other.isContainedIn(*this);
}

//===----------------------------------------------------------------------===//
// PackedOctagonState Implementation
//===----------------------------------------------------------------------===//

void PackedOctagonState::canonicalizeBottom() {
  isBottom_ = true;
  packs_.clear();
  regionMemory_.clear();
  pointers_ = PointerMap();
  pointerRegionMemory_.clear();
  zeroInitRegions_.clear();
  foldedRecentRegions_.clear();
}

bool PackedOctagonState::hasAnyNegativeSelfLoop() const {
  if (isBottom_)
    return true;
  if (packs_.packsEmpty())
    return false;
  return !packs_.forEachPackWhile([](PackId, const PackMap::PackEntry &entry) {
    return !(entry.domain && entry.domain->hasNegativeSelfLoop());
  });
}

std::vector<std::vector<const llvm::Value *>>
PackedOctagonState::connectedVariablePacks() const {
  std::vector<std::vector<const llvm::Value *>> out;
  if (isBottom_ || hasAnyNegativeSelfLoop())
    return out;
  packs_.forEachPack([&](PackId, const PackMap::PackEntry &entry) {
    if (entry.vars && !entry.vars->empty())
      out.push_back(*entry.vars);
  });
  return out;
}

namespace {

Interval queryStateVarInterval(const PackedOctagonState &s,
                               const llvm::Value *v) {
  if (s.isBottom())
    return Interval::bottom();
  if (const Interval *u = s.packs().findUnary(v))
    return *u;
  if (auto pack = s.packs().findPack(v))
    return pack->queryInterval(v);
  return Interval::top();
}

/// Unclosed LHS unary interval projection (for widening termination).
Interval queryStateVarIntervalUnclosed(const PackedOctagonState &s,
                                       const llvm::Value *v) {
  if (s.isBottom())
    return Interval::bottom();
  if (const Interval *u = s.packs().findUnary(v))
    return *u;
  if (auto pack = s.packs().findPack(v)) {
    if (auto idx = pack->findIndex(v))
      return intervalFromMatrixVar(pack->matrix, *idx);
  }
  return Interval::top();
}

/// Adds every variable of \p vars that is not yet tracked by \p pack but
/// carries a finite unary bound in \p side (i.e. is unpacked there) as an
/// isolated, binary-edge-free variable of \p pack. Returns the number of added
/// variables.
///
/// Packed join/widen only relates variables shared by both operand packs, yet
/// unary bounds implicitly encode octagonal constraints through strengthening
/// (`+-u +-v <= (bound(+-2u) + bound(+-2v)) / 2`). Without this lifting, a
/// relation present in one operand and implied by plain intervals in the other
/// would be dropped, making PackedOctagon less precise than Octagon.
std::size_t liftUnaryVars(OctagonPack &pack,
                          llvm::ArrayRef<const llvm::Value *> vars,
                          const PackedOctagonState &side,
                          bool preserveClosure) {
  llvm::SmallVector<std::pair<const llvm::Value *, Interval>, 8> extraVars;
  for (const llvm::Value *v : vars) {
    if (!v || pack.varToIndex.count(v) != 0)
      continue;
    const Interval *iv = side.packs().findUnary(v);
    if (!iv || iv->isTop() || iv->isBottom())
      continue;
    extraVars.emplace_back(v, *iv);
  }
  if (extraVars.empty())
    return 0;

  OctagonPack extra(extraVars.size());
  extra.matrix.initializeEmptyClosed();
  extra.isClosed = true;
  bool bottom = false;
  for (std::size_t k = 0; k < extraVars.size(); ++k) {
    extra.varToIndex[extraVars[k].first] = k;
    extra.indexToVar[k] = extraVars[k].first;
    tightenMatrixVarInterval(extra.matrix, extra.isClosed, k,
                             extraVars[k].second, bottom);
  }
  if (bottom)
    return 0; // Non-bottom unary entries never yield bottom; stay sound.
  pack = pack.empty() ? std::move(extra)
                      : OctagonPack::mergeDisjoint(pack, extra, preserveClosure);
  return extraVars.size();
}

std::size_t extendPackWithUnaryBounds(OctagonPack &pack,
                                      const OctagonPack &otherPack,
                                      const PackedOctagonState &side,
                                      bool preserveClosure) {
  return liftUnaryVars(pack, otherPack.indexToVar, side, preserveClosure);
}

/// Relation recovery between variables that are unary (unpacked) in BOTH join
/// operands. When their bounds move in different directions (e.g. `i = j = 0`
/// joined with `i = j = 1`), the octagon join yields constraints strictly
/// tighter than the joined intervals (`i - j <= 0`). The monolithic
/// `OctagonMatrix::fusedJoin` recovers these anti-correlated edges; here the
/// candidates are lifted into temporary packs, joined with the same operator,
/// and only components that gain a binary edge become new packs. The candidate
/// set is capped to keep the cost (and pack sizes) bounded.
void recoverUnaryUnaryRelations(const PackedOctagonState &a,
                                const PackedOctagonState &b,
                                PackedOctagonState &out) {
  const auto &ua = a.packs().unaryMap();
  const auto &ub = b.packs().unaryMap();
  if (ua.sameRoot(ub))
    return;
  constexpr std::size_t kMaxCandidates =
      PackedOctagonDomain::kDefaultMaxPackSize;
  llvm::SmallVector<const llvm::Value *, 16> cands;
  bool overflow = false;
  ua.forEachDiff(
      ub, [](const llvm::Value *, const Interval &) {},
      [](const llvm::Value *, const Interval &) {},
      [&](const llvm::Value *v, const Interval &x, const Interval &y) {
        if (overflow || x.isBottom() || y.isBottom() ||
            out.packs().containsPackedVar(v))
          return;
        const bool hiDiff = x.hi && y.hi && *x.hi != *y.hi;
        const bool loDiff = x.lo && y.lo && *x.lo != *y.lo;
        if (!hiDiff && !loDiff)
          return;
        if (cands.size() >= kMaxCandidates) {
          overflow = true;
          return;
        }
        cands.push_back(v);
      });
  if (overflow || cands.size() < 2)
    return;

  OctagonPack pa, pb;
  liftUnaryVars(pa, cands, a, /*preserveClosure=*/true);
  liftUnaryVars(pb, cands, b, /*preserveClosure=*/true);
  OctagonPack res = OctagonPack::join(pa, pb);
  std::vector<std::pair<std::vector<const llvm::Value *>,
                        PackedOctagonState::PackPtr>>
      relPacks;
  std::vector<std::pair<const llvm::Value *, Interval>> demoted;
  splitPackIntoComponents(std::move(res), /*checkNegativeLoops=*/false,
                          relPacks, demoted);
  // Demoted singletons already carry the joined interval in the unary map.
  for (auto &rp : relPacks)
    out.packs().createPack(std::move(rp.first), std::move(rp.second));
}

enum class UnionKind { Join, Widen, WidenThresholds };

PackedOctagonState
packedUnionOp(const PackedOctagonState &a, const PackedOctagonState &b,
              UnionKind kind, const std::vector<int64_t> &thresholds) {
  const bool b1 = a.isBottom() || a.hasAnyNegativeSelfLoop();
  const bool b2 = b.isBottom() || b.hasAnyNegativeSelfLoop();
  if (b1 && b2)
    return PackedOctagonState(true);
  if (b1)
    return b;
  if (b2)
    return a;

  // O(1) whole-state structural identity short-circuit.
  if (a.packs().sameStructure(b.packs()) &&
      a.pointers().sameRoot(b.pointers()) &&
      a.regionMemory() == b.regionMemory() &&
      a.pointerRegionMemory() == b.pointerRegionMemory() &&
      a.zeroInitRegions() == b.zeroInitRegions() &&
      a.foldedRecentRegions() == b.foldedRecentRegions()) {
    return a;
  }

  auto combineIv = [&](const Interval &x, const Interval &y) -> Interval {
    if (kind == UnionKind::Join)
      return x.join(y);
    if (kind == UnionKind::Widen || thresholds.empty())
      return x.widen(y);
    return x.widenWithThresholds(y, thresholds);
  };

  auto combinePack = [&](const OctagonPack &pa,
                         const OctagonPack &pb) -> OctagonPack {
    if (kind == UnionKind::Join)
      return OctagonPack::join(pa, pb);
    if (kind == UnionKind::Widen || thresholds.empty())
      return OctagonPack::widen(pa, pb);
    return OctagonPack::widenWithThresholds(pa, pb, thresholds);
  };

  PackedOctagonState out;

  // 1) Packs: O(1) pointer-equality short-circuiting for all identical packs!
  if (a.packs().samePacksRoot(b.packs())) {
    out.packs() = a.packs();
  } else {
    std::vector<PackedOctagonState::PackId> diffA, diffB;
    a.packs().findDifferingPacks(b.packs(), diffA, diffB);

    // Start from `a.packs()` (O(1) copy) to preserve all shared packs untouched.
    out.packs() = a.packs();
    for (auto idA : diffA)
      out.packs().erasePack(idA);

    // Build connected components over diffA and diffB.
    const std::size_t nA = diffA.size();
    const std::size_t nB = diffB.size();
    std::vector<std::size_t> parent(nA + nB);
    for (std::size_t i = 0; i < nA + nB; ++i)
      parent[i] = i;
    auto findRoot = [&](std::size_t x) {
      while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
      }
      return x;
    };
    auto unite = [&](std::size_t x, std::size_t y) {
      x = findRoot(x);
      y = findRoot(y);
      if (x != y) {
        if (x < y)
          parent[y] = x;
        else
          parent[x] = y;
      }
    };

    llvm::SmallDenseMap<const llvm::Value *, std::size_t, 16> varToDiffA;
    for (std::size_t i = 0; i < nA; ++i) {
      if (auto vars = a.packs().packVars(diffA[i])) {
        for (const llvm::Value *v : *vars)
          varToDiffA[v] = i;
      }
    }
    for (std::size_t j = 0; j < nB; ++j) {
      if (auto vars = b.packs().packVars(diffB[j])) {
        for (const llvm::Value *v : *vars) {
          auto it = varToDiffA.find(v);
          if (it != varToDiffA.end())
            unite(it->second, nA + j);
        }
      }
    }

    struct Comp {
      llvm::SmallVector<std::size_t, 4> ia, ib;
    };
    llvm::SmallDenseMap<std::size_t, Comp, 8> comps;
    for (std::size_t i = 0; i < nA; ++i)
      comps[findRoot(i)].ia.push_back(i);
    for (std::size_t j = 0; j < nB; ++j)
      comps[findRoot(nA + j)].ib.push_back(j);

    std::vector<std::pair<const llvm::Value *, Interval>> allDemoted;
    const bool preserve = (kind == UnionKind::Join);
    auto mergeSide = [&](const PackedOctagonState &s,
                         const std::vector<PackedOctagonState::PackId> &ids,
                         const llvm::SmallVectorImpl<std::size_t> &idx) {
      OctagonPack merged;
      for (std::size_t k : idx) {
        const OctagonPack &p = *s.packs().getPack(ids[k]);
        merged =
            merged.empty() ? p : OctagonPack::mergeDisjoint(merged, p, preserve);
      }
      return merged;
    };
    for (const auto &kv : comps) {
      const Comp &c = kv.second;
      if (c.ia.empty() || c.ib.empty()) {
        // Pack present on one side only. Its relations can survive the
        // join/widen only where the other side's unary bounds imply them,
        // which requires at least two bounded variables there.
        const bool onlyA = c.ib.empty();
        OctagonPack packed = onlyA ? mergeSide(a, diffA, c.ia)
                                   : mergeSide(b, diffB, c.ib);
        OctagonPack lifted;
        if (extendPackWithUnaryBounds(lifted, packed, onlyA ? b : a,
                                      preserve) < 2)
          continue;
        OctagonPack res = onlyA ? combinePack(packed, lifted)
                                : combinePack(lifted, packed);
        std::vector<std::pair<std::vector<const llvm::Value *>,
                              PackedOctagonState::PackPtr>>
            relPacks;
        std::vector<std::pair<const llvm::Value *, Interval>> demoted;
        splitPackIntoComponents(std::move(res), /*checkNegativeLoops=*/false,
                                relPacks, demoted);
        for (auto &rp : relPacks)
          out.packs().createPack(std::move(rp.first), std::move(rp.second));
        for (auto &du : demoted)
          allDemoted.push_back(std::move(du));
        continue;
      }
      if (c.ia.size() == 1 && c.ib.size() == 1) {
        auto ptrA = a.packs().getPack(diffA[c.ia[0]]);
        auto ptrB = b.packs().getPack(diffB[c.ib[0]]);
        if (ptrA.get() == ptrB.get() && ptrA) {
          auto vars = a.packs().packVars(diffA[c.ia[0]]);
          if (vars && !vars->empty())
            out.packs().createPack(*vars, ptrA);
          continue;
        }
      }
      OctagonPack mergedA = mergeSide(a, diffA, c.ia);
      OctagonPack mergedB = mergeSide(b, diffB, c.ib);
      // Variables packed on one side only are lifted into the other side's
      // pack with their unary bounds, so implied relations are joined too.
      // (Lifting B-only vars into `mergedA` first is harmless for the second
      // call: those vars are already tracked by `mergedB` and are skipped.)
      extendPackWithUnaryBounds(mergedA, mergedB, a, preserve);
      extendPackWithUnaryBounds(mergedB, mergedA, b, preserve);
      OctagonPack res = combinePack(mergedA, mergedB);
      std::vector<std::pair<std::vector<const llvm::Value *>,
                            PackedOctagonState::PackPtr>>
          relPacks;
      std::vector<std::pair<const llvm::Value *, Interval>> demoted;
      splitPackIntoComponents(std::move(res), /*checkNegativeLoops=*/false,
                              relPacks, demoted);
      for (auto &rp : relPacks)
        out.packs().createPack(std::move(rp.first), std::move(rp.second));
      for (auto &du : demoted)
        allDemoted.push_back(std::move(du));
    }

    // 2) Unary map intersection (O(1) short-circuit on shared subtrees) +
    //    cross-boundary pack <-> unary combinations!
    auto nextUnary = a.packs().unaryMap().intersectKeys(
        b.packs().unaryMap(),
        [&](const Interval &x, const Interval &y) -> std::optional<Interval> {
          Interval r = combineIv(x, y);
          return r.isTop() ? std::nullopt : std::optional<Interval>(r);
        });

    // Preserve ONLY demoted singletons created from combined packs above
    // (never copy stale unjoined/unwidened unary entries from `a`).
    for (const auto &du : allDemoted) {
      if (!out.packs().containsPackedVar(du.first) && !du.second.isTop())
        nextUnary = nextUnary.set(du.first, du.second);
    }

    // Cross-boundary: variable in diffA pack and b.unaryMap.
    for (auto idA : diffA) {
      auto vars = a.packs().packVars(idA);
      if (!vars)
        continue;
      for (const llvm::Value *v : *vars) {
        if (out.packs().containsPackedVar(v))
          continue;
        if (const Interval *ivB = b.packs().findUnary(v)) {
          Interval ivA = (kind == UnionKind::Join)
                             ? queryStateVarInterval(a, v)
                             : queryStateVarIntervalUnclosed(a, v);
          Interval r = combineIv(ivA, *ivB);
          if (!r.isTop())
            nextUnary = nextUnary.set(v, r);
        }
      }
    }
    // Cross-boundary: variable in a.unaryMap and diffB pack.
    for (auto idB : diffB) {
      auto vars = b.packs().packVars(idB);
      if (!vars)
        continue;
      for (const llvm::Value *v : *vars) {
        if (out.packs().containsPackedVar(v))
          continue;
        if (const Interval *ivA = a.packs().findUnary(v)) {
          Interval ivB = queryStateVarInterval(b, v);
          Interval r = combineIv(*ivA, ivB);
          if (!r.isTop())
            nextUnary = nextUnary.set(v, r);
        }
      }
    }
    out.packs().unaryMap() = std::move(nextUnary);
  }

  // If packs had same root, still intersect unary maps.
  if (a.packs().samePacksRoot(b.packs())) {
    out.packs().unaryMap() = a.packs().unaryMap().intersectKeys(
        b.packs().unaryMap(),
        [&](const Interval &x, const Interval &y) -> std::optional<Interval> {
          Interval r = combineIv(x, y);
          return r.isTop() ? std::nullopt : std::optional<Interval>(r);
        });
  }

  if (kind == UnionKind::Join)
    recoverUnaryUnaryRelations(a, b, out);

  // 3) Memory, pointers, zero-init regions.
  out.regionMemory() = a.regionMemory();
  out.pointerRegionMemory() = a.pointerRegionMemory();
  if (kind == UnionKind::Join) {
    out.regionMemory().joinWith(b.regionMemory());
    out.pointerRegionMemory().joinWith(b.pointerRegionMemory());
    out.pointers() = a.pointers().intersectKeys(
        b.pointers(),
        [](const PointerAbstractValue &x,
           const PointerAbstractValue &y) -> std::optional<PointerAbstractValue> {
          PointerAbstractValue r = x.join(y);
          return r.isTop() ? std::nullopt
                           : std::optional<PointerAbstractValue>(r);
        });
  } else if (kind == UnionKind::Widen || thresholds.empty()) {
    out.regionMemory().widenWith(b.regionMemory());
    out.pointerRegionMemory().widenWith(b.pointerRegionMemory());
    out.pointers() = a.pointers().intersectKeys(
        b.pointers(),
        [](const PointerAbstractValue &x,
           const PointerAbstractValue &y) -> std::optional<PointerAbstractValue> {
          PointerAbstractValue r = x.widen(y);
          return r.isTop() ? std::nullopt
                           : std::optional<PointerAbstractValue>(r);
        });
  } else {
    out.regionMemory().widenWithFn(
        b.regionMemory(), [&](const Interval &x, const Interval &y) {
          return x.widenWithThresholds(y, thresholds);
        });
    out.pointerRegionMemory().widenWithFn(
        b.pointerRegionMemory(),
        [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
          return x.widenWithThresholds(y, thresholds);
        });
    out.pointers() = a.pointers().intersectKeys(
        b.pointers(),
        [&](const PointerAbstractValue &x,
            const PointerAbstractValue &y) -> std::optional<PointerAbstractValue> {
          PointerAbstractValue r = x.widenWithThresholds(y, thresholds);
          return r.isTop() ? std::nullopt
                           : std::optional<PointerAbstractValue>(r);
        });
  }
  for (uint32_t z : a.zeroInitRegions()) {
    if (b.zeroInitRegions().count(z) != 0)
      out.zeroInitRegions().insert(z);
  }
  out.foldedRecentRegions() = a.foldedRecentRegions();
  out.foldedRecentRegions().insert(b.foldedRecentRegions().begin(),
                                   b.foldedRecentRegions().end());
  return out;
}

enum class MeetKind { Meet, NarrowThresholds, NarrowDescending };

PackedOctagonState
packedMeetOp(const PackedOctagonState &a, const PackedOctagonState &b,
             MeetKind kind, const std::vector<int64_t> &thresholds) {
  if (a.isBottom() || a.hasAnyNegativeSelfLoop() || b.isBottom() ||
      b.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);

  // O(1) whole-state structural identity short-circuit.
  if (a.packs().sameStructure(b.packs()) &&
      a.pointers().sameRoot(b.pointers()) &&
      a.regionMemory() == b.regionMemory() &&
      a.pointerRegionMemory() == b.pointerRegionMemory() &&
      a.zeroInitRegions() == b.zeroInitRegions() &&
      a.foldedRecentRegions() == b.foldedRecentRegions()) {
    return a;
  }

  auto combineIv = [&](const Interval &x, const Interval &y) -> Interval {
    if (kind == MeetKind::Meet)
      return x.narrow(y);
    if (kind == MeetKind::NarrowThresholds)
      return x.narrowWithThresholds(y, thresholds);
    return x.narrowDescending(y);
  };

  auto combinePack = [&](const OctagonPack &pa,
                         const OctagonPack &pb) -> OctagonPack {
    if (kind == MeetKind::Meet)
      return OctagonPack::narrow(pa, pb);
    if (kind == MeetKind::NarrowThresholds)
      return OctagonPack::narrowWithThresholds(pa, pb, thresholds);
    return OctagonPack::narrowDescending(pa, pb);
  };

  auto combinePtr = [&](const PointerAbstractValue &x,
                        const PointerAbstractValue &y) -> PointerAbstractValue {
    if (kind == MeetKind::Meet)
      return x.narrow(y);
    if (kind == MeetKind::NarrowThresholds)
      return narrowPointerWithThresholds(x, y, thresholds);
    return narrowDescendingPointer(x, y);
  };

  auto tightenPackWithUnary = [&](OctagonPack &pack,
                                  const PackedOctagonState::UnaryMap &unary,
                                  bool fromA) -> bool {
    bool bottom = false;
    for (const auto &kv : pack.varToIndex) {
      const Interval *u = unary.find(kv.first);
      if (!u || u->isTop())
        continue;
      if (u->isBottom())
        return false;
      const Interval cur = intervalFromMatrixVar(pack.closedMatrix(), kv.second);
      Interval next = fromA ? combineIv(*u, cur) : combineIv(cur, *u);
      if (next.isBottom())
        return false;
      if (kind == MeetKind::NarrowDescending) {
        if (next.hi && !pack.matrix.get(2 * kv.second + 1, 2 * kv.second)) {
          if (auto up = outwardOctagonBound(2 * static_cast<__int128>(*next.hi))) {
            pack.matrix.setMin(2 * kv.second + 1, 2 * kv.second, *up);
            pack.invalidateClosureCache();
          }
        }
        if (next.lo && !pack.matrix.get(2 * kv.second, 2 * kv.second + 1)) {
          if (auto lo =
                  outwardOctagonBound(-2 * static_cast<__int128>(*next.lo))) {
            pack.matrix.setMin(2 * kv.second, 2 * kv.second + 1, *lo);
            pack.invalidateClosureCache();
          }
        }
      } else {
        tightenMatrixVarInterval(pack.matrix, pack.isClosed, kv.second, next,
                                 bottom);
        if (bottom)
          return false;
        pack.invalidateClosureCache();
      }
    }
    return !pack.hasNegativeSelfLoop();
  };

  PackedOctagonState out;
  std::vector<std::pair<const llvm::Value *, Interval>> allDemoted;

  // 1) Packs with O(1) pointer-equality short-circuiting.
  if (a.packs().samePacksRoot(b.packs())) {
    out.packs() = a.packs();
  } else {
    std::vector<PackedOctagonState::PackId> diffA, diffB;
    a.packs().findDifferingPacks(b.packs(), diffA, diffB);

    out.packs() = a.packs();
    for (auto idA : diffA)
      out.packs().erasePack(idA);

    const std::size_t nA = diffA.size();
    const std::size_t nB = diffB.size();
    std::vector<std::size_t> parent(nA + nB);
    for (std::size_t i = 0; i < nA + nB; ++i)
      parent[i] = i;
    auto findRoot = [&](std::size_t x) {
      while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
      }
      return x;
    };
    auto unite = [&](std::size_t x, std::size_t y) {
      x = findRoot(x);
      y = findRoot(y);
      if (x != y) {
        if (x < y)
          parent[y] = x;
        else
          parent[x] = y;
      }
    };

    llvm::SmallDenseMap<const llvm::Value *, std::size_t, 16> varToDiffA;
    for (std::size_t i = 0; i < nA; ++i) {
      if (auto vars = a.packs().packVars(diffA[i])) {
        for (const llvm::Value *v : *vars)
          varToDiffA[v] = i;
      }
    }
    for (std::size_t j = 0; j < nB; ++j) {
      if (auto vars = b.packs().packVars(diffB[j])) {
        for (const llvm::Value *v : *vars) {
          auto it = varToDiffA.find(v);
          if (it != varToDiffA.end())
            unite(it->second, nA + j);
        }
      }
    }

    struct Comp {
      llvm::SmallVector<std::size_t, 4> ia, ib;
    };
    llvm::SmallDenseMap<std::size_t, Comp, 8> comps;
    for (std::size_t i = 0; i < nA; ++i)
      comps[findRoot(i)].ia.push_back(i);
    for (std::size_t j = 0; j < nB; ++j)
      comps[findRoot(nA + j)].ib.push_back(j);

    for (const auto &kv : comps) {
      const Comp &c = kv.second;
      if (c.ib.empty()) {
        // Pack only in A: check if any var has unary bound in B.
        auto ptrA = a.packs().getPack(diffA[c.ia[0]]);
        auto varsA = a.packs().packVars(diffA[c.ia[0]]);
        bool touchesBUnary = false;
        if (varsA) {
          for (const llvm::Value *v : *varsA) {
            if (b.packs().containsUnary(v)) {
              touchesBUnary = true;
              break;
            }
          }
        }
        if (!touchesBUnary && ptrA && varsA) {
          out.packs().createPack(*varsA, ptrA);
        } else if (ptrA) {
          OctagonPack copy = *ptrA;
          if (!tightenPackWithUnary(copy, b.packs().unaryMap(), /*fromA=*/false))
            return PackedOctagonState(true);
          std::vector<std::pair<std::vector<const llvm::Value *>,
                                PackedOctagonState::PackPtr>>
              relPacks;
          std::vector<std::pair<const llvm::Value *, Interval>> demoted;
          if (!splitPackIntoComponents(std::move(copy), true, relPacks, demoted))
            return PackedOctagonState(true);
          for (auto &rp : relPacks)
            out.packs().createPack(std::move(rp.first), std::move(rp.second));
          for (auto &du : demoted)
            allDemoted.push_back(std::move(du));
        }
        continue;
      }
      if (c.ia.empty()) {
        // Pack only in B: check if any var has unary bound in A.
        auto ptrB = b.packs().getPack(diffB[c.ib[0]]);
        auto varsB = b.packs().packVars(diffB[c.ib[0]]);
        bool touchesAUnary = false;
        if (varsB) {
          for (const llvm::Value *v : *varsB) {
            if (a.packs().containsUnary(v)) {
              touchesAUnary = true;
              break;
            }
          }
        }
        if (!touchesAUnary && ptrB && varsB) {
          out.packs().createPack(*varsB, ptrB);
        } else if (ptrB) {
          OctagonPack copy = *ptrB;
          if (!tightenPackWithUnary(copy, a.packs().unaryMap(), /*fromA=*/true))
            return PackedOctagonState(true);
          std::vector<std::pair<std::vector<const llvm::Value *>,
                                PackedOctagonState::PackPtr>>
              relPacks;
          std::vector<std::pair<const llvm::Value *, Interval>> demoted;
          if (!splitPackIntoComponents(std::move(copy), true, relPacks, demoted))
            return PackedOctagonState(true);
          for (auto &rp : relPacks)
            out.packs().createPack(std::move(rp.first), std::move(rp.second));
          for (auto &du : demoted)
            allDemoted.push_back(std::move(du));
        }
        continue;
      }

      if (c.ia.size() == 1 && c.ib.size() == 1) {
        auto ptrA = a.packs().getPack(diffA[c.ia[0]]);
        auto ptrB = b.packs().getPack(diffB[c.ib[0]]);
        if (ptrA.get() == ptrB.get() && ptrA) {
          auto vars = a.packs().packVars(diffA[c.ia[0]]);
          if (vars && !vars->empty())
            out.packs().createPack(*vars, ptrA);
          continue;
        }
      }

      OctagonPack res;
      if (c.ia.size() == 1 && c.ib.size() == 1) {
        res = combinePack(*a.packs().getPack(diffA[c.ia[0]]),
                          *b.packs().getPack(diffB[c.ib[0]]));
      } else {
        OctagonPack mergedA = *a.packs().getPack(diffA[c.ia[0]]);
        for (std::size_t k = 1; k < c.ia.size(); ++k)
          mergedA = OctagonPack::mergeDisjoint(
              mergedA, *a.packs().getPack(diffA[c.ia[k]]), true);

        OctagonPack mergedB = *b.packs().getPack(diffB[c.ib[0]]);
        for (std::size_t k = 1; k < c.ib.size(); ++k)
          mergedB = OctagonPack::mergeDisjoint(
              mergedB, *b.packs().getPack(diffB[c.ib[k]]), true);

        res = combinePack(mergedA, mergedB);
      }
      if (res.hasNegativeSelfLoop())
        return PackedOctagonState(true);
      if (!tightenPackWithUnary(res, a.packs().unaryMap(), /*fromA=*/true))
        return PackedOctagonState(true);
      if (!tightenPackWithUnary(res, b.packs().unaryMap(), /*fromA=*/false))
        return PackedOctagonState(true);

      std::vector<std::pair<std::vector<const llvm::Value *>,
                            PackedOctagonState::PackPtr>>
          relPacks;
      std::vector<std::pair<const llvm::Value *, Interval>> demoted;
      if (!splitPackIntoComponents(std::move(res), true, relPacks, demoted))
        return PackedOctagonState(true);
      for (auto &rp : relPacks)
        out.packs().createPack(std::move(rp.first), std::move(rp.second));
      for (auto &du : demoted)
        allDemoted.push_back(std::move(du));
    }
  }

  // 2) Unary map union (O(1) short-circuit on shared subtrees), skipping vars
  //    already placed in a relational pack of `out`.
  bool hitBottom = false;
  auto nextUnary = a.packs().unaryMap().unionKeys(
      b.packs().unaryMap(),
      [&](const Interval &x, const Interval &y) -> std::optional<Interval> {
        Interval r = combineIv(x, y);
        if (r.isBottom()) {
          hitBottom = true;
          return std::nullopt;
        }
        return r.isTop() ? std::nullopt : std::optional<Interval>(r);
      });
  if (hitBottom)
    return PackedOctagonState(true);
  // Remove any unary entries that were promoted into relational packs.
  out.packs().forEachPackedVar(
      [&](const llvm::Value *v, PackedOctagonState::PackId) {
        if (nextUnary.contains(v))
          nextUnary = nextUnary.erase(v);
      });
  for (const auto &du : allDemoted) {
    if (!out.packs().containsPackedVar(du.first) && !du.second.isTop()) {
      if (const Interval *existing = nextUnary.find(du.first)) {
        Interval m = combineIv(*existing, du.second);
        if (m.isBottom())
          hitBottom = true;
        else if (!m.isTop())
          nextUnary = nextUnary.set(du.first, m);
      } else {
        nextUnary = nextUnary.set(du.first, du.second);
      }
    }
  }
  if (hitBottom)
    return PackedOctagonState(true);
  out.packs().unaryMap() = std::move(nextUnary);

  // 3) Region memory, pointer memory, pointers, zero-init regions.
  out.regionMemory() = a.regionMemory();
  out.regionMemory().narrowWithFn(
      b.regionMemory(), [&](const Interval &x, const Interval &y) {
        Interval r = combineIv(x, y);
        if (r.isBottom())
          hitBottom = true;
        return r;
      });
  if (hitBottom)
    return PackedOctagonState(true);

  out.pointerRegionMemory() = a.pointerRegionMemory();
  out.pointerRegionMemory().narrowWithFn(
      b.pointerRegionMemory(),
      [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
        PointerAbstractValue r = combinePtr(x, y);
        if (r.isBottom())
          hitBottom = true;
        return r;
      });
  if (hitBottom)
    return PackedOctagonState(true);

  out.pointers() = a.pointers().unionKeys(
      b.pointers(),
      [&](const PointerAbstractValue &x,
          const PointerAbstractValue &y) -> std::optional<PointerAbstractValue> {
        PointerAbstractValue r = combinePtr(x, y);
        if (r.isBottom()) {
          hitBottom = true;
          return std::nullopt;
        }
        return r.isTop() ? std::nullopt : std::optional<PointerAbstractValue>(r);
      });
  if (hitBottom)
    return PackedOctagonState(true);

  out.zeroInitRegions() = a.zeroInitRegions();
  out.zeroInitRegions().insert(b.zeroInitRegions().begin(),
                               b.zeroInitRegions().end());
  out.foldedRecentRegions() = a.foldedRecentRegions();
  out.foldedRecentRegions().insert(b.foldedRecentRegions().begin(),
                                   b.foldedRecentRegions().end());
  return out;
}

} // namespace

PackedOctagonState
PackedOctagonState::join(const PackedOctagonState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedUnionOp(*this, other, UnionKind::Join, kEmpty);
}

PackedOctagonState
PackedOctagonState::widen(const PackedOctagonState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedUnionOp(*this, other, UnionKind::Widen, kEmpty);
}

PackedOctagonState PackedOctagonState::widenWithThresholds(
    const PackedOctagonState &other,
    const std::vector<int64_t> &thresholds) const {
  return packedUnionOp(*this, other, UnionKind::WidenThresholds, thresholds);
}

PackedOctagonState
PackedOctagonState::meet(const PackedOctagonState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedMeetOp(*this, other, MeetKind::Meet, kEmpty);
}

PackedOctagonState
PackedOctagonState::narrow(const PackedOctagonState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedMeetOp(*this, other, MeetKind::Meet, kEmpty);
}

PackedOctagonState PackedOctagonState::narrowWithThresholds(
    const PackedOctagonState &other,
    const std::vector<int64_t> &thresholds) const {
  return packedMeetOp(*this, other, MeetKind::NarrowThresholds, thresholds);
}

PackedOctagonState
PackedOctagonState::narrowDescending(const PackedOctagonState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedMeetOp(*this, other, MeetKind::NarrowDescending, kEmpty);
}

bool PackedOctagonState::isContainedIn(const PackedOctagonState &b) const {
  if (isBottom_ || hasAnyNegativeSelfLoop())
    return true;
  if (b.isBottom_ || b.hasAnyNegativeSelfLoop())
    return false;

  // O(1) whole-state structural identity short-circuit.
  if (packs_.sameStructure(b.packs_) && pointers_.sameRoot(b.pointers_) &&
      regionMemory_ == b.regionMemory_ &&
      pointerRegionMemory_ == b.pointerRegionMemory_ &&
      zeroInitRegions_ == b.zeroInitRegions_ &&
      foldedRecentRegions_ == b.foldedRecentRegions_) {
    return true;
  }

  auto aUnaryBound = [&](const llvm::Value *v,
                         int sign) -> std::optional<__int128> {
    if (const Interval *u = packs_.findUnary(v)) {
      if (sign == 1) {
        if (u->hi)
          return static_cast<__int128>(2) * (*u->hi);
      } else {
        if (u->lo)
          return static_cast<__int128>(-2) * (*u->lo);
      }
      return std::nullopt;
    }
    if (auto pA = packs_.findPack(v)) {
      auto idx = pA->findIndex(v);
      if (idx) {
        auto u = pA->closedMatrix().get(2 * (*idx) + sign,
                                        2 * (*idx) + (sign ^ 1));
        if (u)
          return static_cast<__int128>(*u);
      }
    }
    return std::nullopt;
  };

  // 1) Check every non-identical pack in `b` with O(1) subtree short-circuit.
  if (!packs_.samePacksRoot(b.packs_)) {
    auto checkPack = [&](const PackMap::PackEntry &pb) -> bool {
      if (!pb.domain)
        return true;
      const OctagonMatrix &bClosed = pb.domain->closedMatrix();
      return bClosed.forEachExplicitEntryWhile(
          [&](std::size_t rB, std::size_t cB, int64_t cb) {
            if (rB == cB && cb >= 0)
              return true;
            const std::size_t v1Idx = rB / 2;
            const std::size_t v2Idx = cB / 2;
            if (v1Idx >= pb.domain->indexToVar.size() ||
                v2Idx >= pb.domain->indexToVar.size())
              return true;
            const llvm::Value *val1 = pb.domain->indexToVar[v1Idx];
            const llvm::Value *val2 = pb.domain->indexToVar[v2Idx];
            if (!val1 || !val2)
              return true;

            auto id1 = packs_.findPackId(val1);
            auto id2 = (val1 == val2) ? id1 : packs_.findPackId(val2);
            if (id1 && id2 && *id1 == *id2) {
              auto pA = packs_.getPack(*id1);
              if (pA.get() == pb.domain.get())
                return true;
              auto i1 = pA->findIndex(val1);
              auto i2 = pA->findIndex(val2);
              if (i1 && i2) {
                auto ca = pA->closedMatrix().get(2 * (*i1) + (rB & 1),
                                                 2 * (*i2) + (cB & 1));
                return ca && *ca <= cb;
              }
            }
            // Cross-pack or pack-vs-unary check.
            if (val1 == val2 && rB != cB) {
              auto ua = aUnaryBound(val1, static_cast<int>(rB & 1));
              return ua && *ua <= static_cast<__int128>(cb);
            }
            if (val1 != val2) {
              auto u1 = aUnaryBound(val1, static_cast<int>(rB & 1));
              auto u2 = aUnaryBound(val2, static_cast<int>((cB ^ 1) & 1));
              return u1 && u2 &&
                     floorHalf128(*u1) + floorHalf128(*u2) <=
                         static_cast<__int128>(cb);
            }
            return false;
          });
    };
    bool packsContained = b.packs_.packTable().forEachLeftDiffWhile(
        packs_.packTable(),
        [&](PackId, const PackMap::PackEntry &pb) { return checkPack(pb); },
        [&](PackId, const PackMap::PackEntry &pb,
            const PackMap::PackEntry &pa) {
          if (pa.sameIdentity(pb))
            return true;
          return checkPack(pb);
        });
    if (!packsContained)
      return false;
  }

  // 2) Check every non-identical unary interval in `b` with O(1) subtree skip.
  if (!packs_.unaryMap().sameRoot(b.packs_.unaryMap())) {
    bool unaryContained = b.packs_.unaryMap().forEachLeftDiffWhile(
        packs_.unaryMap(),
        [&](const llvm::Value *v, const Interval &ivB) {
          const Interval ivA = queryStateVarInterval(*this, v);
          return IntervalDomain::intervalLeq(ivA, ivB);
        },
        [&](const llvm::Value *, const Interval &ivB, const Interval &ivA) {
          return IntervalDomain::intervalLeq(ivA, ivB);
        });
    if (!unaryContained)
      return false;
  }

  // 3) Check memory & pointers.
  if (!regionMemory_.leq(b.regionMemory_))
    return false;
  if (!pointerRegionMemory_.leq(b.pointerRegionMemory_))
    return false;
  if (!pointers_.leq(b.pointers_, [](const PointerAbstractValue &x,
                                     const PointerAbstractValue &y) {
        return x.leq(y);
      }))
    return false;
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

bool PackedOctagonState::operator==(const PackedOctagonState &o) const {
  const bool b1 = isBottom_ || hasAnyNegativeSelfLoop();
  const bool b2 = o.isBottom_ || o.hasAnyNegativeSelfLoop();
  if (b1 != b2)
    return false;
  if (b1)
    return true;
  if (packs_.sameStructure(o.packs_) && pointers_.sameRoot(o.pointers_) &&
      regionMemory_ == o.regionMemory_ &&
      pointerRegionMemory_ == o.pointerRegionMemory_ &&
      zeroInitRegions_ == o.zeroInitRegions_ &&
      foldedRecentRegions_ == o.foldedRecentRegions_) {
    return true;
  }
  return isContainedIn(o) && o.isContainedIn(*this);
}

void PackedOctagonState::print(llvm::raw_ostream &out) const {
  if (isBottom_ || hasAnyNegativeSelfLoop()) {
    out << "  (bottom)\n";
    return;
  }
  out << "  packs: " << packs_.packCount()
      << ", packed vars: " << packs_.packedVarCount()
      << ", unary vars: " << packs_.unaryVarCount();
  if (!pointers_.empty())
    out << ", pointers: " << pointers_.size();
  const std::size_t regCount =
      regionMemory_.size() + pointerRegionMemory_.size();
  if (regCount > 0)
    out << ", memory regions: " << regCount;
  out << "\n";
}

//===----------------------------------------------------------------------===//
// WorkingPackedOctagon (Copy-on-Write Transfer Engine)
//===----------------------------------------------------------------------===//

namespace {

using PackId = PackedOctagonState::PackId;
using PackPtr = PackedOctagonState::PackPtr;

PackPtr placeholderPackPtr() {
  static const PackPtr kPlaceholder = std::make_shared<const OctagonPack>();
  return kPlaceholder;
}

struct WorkingPackedOctagon {
  bool isBottom = false;
  std::size_t maxPackSize = PackedOctagonDomain::kDefaultMaxPackSize;
  PackedOctagonState::PackMap packMap;
  std::unordered_map<PackId, OctagonPack> dirtyPacks;
  PackedOctagonState::RegionMap regionMemory;
  PackedOctagonState::PointerRegionMap pointerRegionMemory;
  PackedOctagonState::PointerMap pointers;
  std::set<uint32_t> zeroInitRegions;
  std::set<uint32_t> foldedRecentRegions;

  explicit WorkingPackedOctagon(
      const PackedOctagonState &s,
      std::size_t maxPack = PackedOctagonDomain::kDefaultMaxPackSize)
      : isBottom(s.isBottom() || s.hasAnyNegativeSelfLoop()),
        maxPackSize(maxPack),
        packMap(isBottom ? PackedOctagonState::PackMap() : s.packs()),
        regionMemory(isBottom ? PackedOctagonState::RegionMap()
                              : s.regionMemory()),
        pointerRegionMemory(isBottom ? PackedOctagonState::PointerRegionMap()
                                     : s.pointerRegionMemory()),
        pointers(isBottom ? PackedOctagonState::PointerMap() : s.pointers()),
        zeroInitRegions(isBottom ? std::set<uint32_t>{}
                                 : s.zeroInitRegions()),
        foldedRecentRegions(isBottom ? std::set<uint32_t>{}
                                     : s.foldedRecentRegions()) {}

  const OctagonPack *getConstPack(PackId id) const {
    auto it = dirtyPacks.find(id);
    if (it != dirtyPacks.end())
      return &it->second;
    return packMap.getPack(id).get();
  }

  OctagonPack *getMutablePack(PackId id) {
    auto it = dirtyPacks.find(id);
    if (it != dirtyPacks.end())
      return &it->second;
    PackPtr ptr = packMap.getPack(id);
    if (!ptr)
      return nullptr;
    auto inserted = dirtyPacks.emplace(id, *ptr);
    return &inserted.first->second;
  }

  void ensurePackClosed(PackId id) {
    if (isBottom)
      return;
    const OctagonPack *cp = getConstPack(id);
    if (!cp || cp->isClosed)
      return;
    OctagonPack *p = getMutablePack(id);
    if (!p || p->isClosed)
      return;
    if (p->matrix.dim() == 0) {
      p->isClosed = true;
      return;
    }
    if (p->closureCache) {
      p->matrix = *p->closureCache;
    } else {
      p->matrix.strongClosureInPlace();
    }
    p->isClosed = true;
    p->clearClosureCache();
    if (p->matrix.hasNegativeSelfLoop())
      isBottom = true;
  }

  Interval queryInterval(const llvm::Value *v) const {
    if (!v)
      return Interval::top();
    if (auto c = getConstant(v))
      return Interval::point(*c);
    if (isBottom)
      return Interval::bottom();
    if (const Interval *u = packMap.findUnary(v))
      return *u;
    if (auto id = packMap.findPackId(v)) {
      if (const OctagonPack *p = getConstPack(*id))
        return p->queryInterval(v);
    }
    return Interval::top();
  }

  std::optional<int64_t> queryDiffBound(const llvm::Value *v1,
                                        const llvm::Value *v2) const {
    if (isBottom || !v1 || !v2)
      return std::nullopt;
    if (v1 == v2)
      return int64_t{0};
    auto id1 = packMap.findPackId(v1);
    auto id2 = packMap.findPackId(v2);
    if (id1 && id2 && *id1 == *id2) {
      if (const OctagonPack *p = getConstPack(*id1))
        return p->queryDiffBound(v1, v2);
    }
    Interval iv1 = queryInterval(v1);
    Interval iv2 = queryInterval(v2);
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

  std::optional<int64_t> querySumUpperBound(const llvm::Value *v1,
                                            const llvm::Value *v2) const {
    if (isBottom || !v1 || !v2)
      return std::nullopt;
    auto id1 = packMap.findPackId(v1);
    auto id2 = packMap.findPackId(v2);
    if (id1 && id2 && *id1 == *id2) {
      if (const OctagonPack *p = getConstPack(*id1)) {
        auto i1 = p->findIndex(v1);
        auto i2 = p->findIndex(v2);
        if (i1 && i2) {
          const OctagonMatrix &c = p->closedMatrix();
          if (c.hasNegativeSelfLoop())
            return std::nullopt;
          auto h1 = c.get(2 * (*i2) + 1, 2 * (*i1));
          auto h2 = c.get(2 * (*i1) + 1, 2 * (*i2));
          if (h1 && h2)
            return std::min(*h1, *h2);
          return h1 ? h1 : h2;
        }
      }
    }
    return std::nullopt;
  }

  std::optional<int64_t> querySumLowerBound(const llvm::Value *v1,
                                            const llvm::Value *v2) const {
    if (isBottom || !v1 || !v2)
      return std::nullopt;
    auto id1 = packMap.findPackId(v1);
    auto id2 = packMap.findPackId(v2);
    if (id1 && id2 && *id1 == *id2) {
      if (const OctagonPack *p = getConstPack(*id1)) {
        auto i1 = p->findIndex(v1);
        auto i2 = p->findIndex(v2);
        if (i1 && i2) {
          const OctagonMatrix &c = p->closedMatrix();
          if (c.hasNegativeSelfLoop())
            return std::nullopt;
          auto n1 = c.get(2 * (*i2), 2 * (*i1) + 1);
          auto n2 = c.get(2 * (*i1), 2 * (*i2) + 1);
          auto negHi = (n1 && n2) ? std::optional<int64_t>(std::min(*n1, *n2))
                                  : (n1 ? n1 : n2);
          if (negHi) {
            int64_t lb;
            if (!__builtin_sub_overflow(int64_t{0}, *negHi, &lb))
              return lb;
          }
        }
      }
    }
    return std::nullopt;
  }

  void tightenPackEdge(PackId id, std::size_t row, std::size_t col,
                       int64_t bound) {
    if (isBottom)
      return;
    OctagonPack *p = getMutablePack(id);
    if (!p)
      return;
    if (p->isClosed) {
      p->matrix.tightenAndClose(row, col, bound);
      p->clearClosureCache();
      if (p->matrix.hasNegativeSelfLoop())
        isBottom = true;
    } else {
      p->matrix.setMin(row, col, bound);
      p->matrix.setMin(col ^ 1, row ^ 1, bound);
      p->clearClosureCache();
    }
  }

  std::size_t appendVarToPackInternal(PackId id, const llvm::Value *v) {
    OctagonPack *p = getMutablePack(id);
    auto it = p->varToIndex.find(v);
    if (it != p->varToIndex.end())
      return it->second;
    Interval prevUnary = Interval::top();
    if (const Interval *u = packMap.findUnary(v))
      prevUnary = *u;
    const std::size_t idx = p->matrix.numVars();
    if (p->isClosed && p->matrix.isSparseClosed()) {
      p->matrix.appendVarPreservingClosureInPlace();
    } else {
      p->matrix.appendVarInPlace();
      p->isClosed = false;
    }
    p->varToIndex[v] = idx;
    p->indexToVar.push_back(v);
    p->clearClosureCache();
    packMap.addVarToPack(v, id, placeholderPackPtr());
    if (!prevUnary.isTop())
      tightenMatrixVarInterval(p->matrix, p->isClosed, idx, prevUnary, isBottom);
    return idx;
  }

  PackId mergeWorkingPacks(PackId idA, PackId idB) {
    if (idA == idB)
      return idA;
    const OctagonPack *pA = getConstPack(idA);
    const OctagonPack *pB = getConstPack(idB);
    if (!pA)
      return idB;
    if (!pB)
      return idA;
    OctagonPack merged = OctagonPack::mergeDisjoint(*pA, *pB, true);
    PackId keepId = packMap.mergePacks(
        idA, idB, [](const OctagonPack &, const OctagonPack &) {
          return placeholderPackPtr();
        });
    dirtyPacks.erase(idA);
    dirtyPacks.erase(idB);
    dirtyPacks[keepId] = std::move(merged);
    return keepId;
  }

  struct PackPair {
    PackId id;
    std::size_t idxA;
    std::size_t idxB;
  };

  /// Ensure both `u` and `v` reside in the same relational pack (creating or
  /// merging packs dynamically while respecting `maxPackSize`).
  std::optional<PackPair> ensureSamePack(const llvm::Value *u,
                                         const llvm::Value *v) {
    if (isBottom || !u || !v || llvm::isa<llvm::Constant>(u) ||
        llvm::isa<llvm::Constant>(v))
      return std::nullopt;
    auto idU = packMap.findPackId(u);
    auto idV = packMap.findPackId(v);
    if (u == v) {
      if (idU) {
        const OctagonPack *p = getConstPack(*idU);
        auto idx = p->findIndex(u);
        if (idx)
          return PackPair{*idU, *idx, *idx};
      }
      return std::nullopt;
    }
    if (idU && idV) {
      if (*idU == *idV) {
        const OctagonPack *p = getConstPack(*idU);
        return PackPair{*idU, p->varToIndex.lookup(u), p->varToIndex.lookup(v)};
      }
      const std::size_t szU = getConstPack(*idU)->varToIndex.size();
      const std::size_t szV = getConstPack(*idV)->varToIndex.size();
      if (szU + szV > maxPackSize)
        return std::nullopt;
      PackId merged = mergeWorkingPacks(*idU, *idV);
      const OctagonPack *p = getConstPack(merged);
      return PackPair{merged, p->varToIndex.lookup(u), p->varToIndex.lookup(v)};
    }
    if (idU && !idV) {
      if (getConstPack(*idU)->varToIndex.size() + 1 > maxPackSize)
        return std::nullopt;
      const std::size_t idxV = appendVarToPackInternal(*idU, v);
      const std::size_t idxU = getConstPack(*idU)->varToIndex.lookup(u);
      return PackPair{*idU, idxU, idxV};
    }
    if (!idU && idV) {
      if (getConstPack(*idV)->varToIndex.size() + 1 > maxPackSize)
        return std::nullopt;
      const std::size_t idxU = appendVarToPackInternal(*idV, u);
      const std::size_t idxV = getConstPack(*idV)->varToIndex.lookup(v);
      return PackPair{*idV, idxU, idxV};
    }
    // Neither packed: create a brand-new 2-variable pack importing unary bounds.
    if (maxPackSize < 2)
      return std::nullopt;
    Interval ivU = Interval::top(), ivV = Interval::top();
    if (const Interval *x = packMap.findUnary(u))
      ivU = *x;
    if (const Interval *x = packMap.findUnary(v))
      ivV = *x;
    OctagonPack fresh(2);
    fresh.varToIndex[u] = 0;
    fresh.varToIndex[v] = 1;
    fresh.indexToVar[0] = u;
    fresh.indexToVar[1] = v;
    fresh.matrix.initializeEmptyClosed();
    fresh.isClosed = true;
    PackId newId = packMap.createPack({u, v}, placeholderPackPtr());
    tightenMatrixVarInterval(fresh.matrix, fresh.isClosed, 0, ivU, isBottom);
    tightenMatrixVarInterval(fresh.matrix, fresh.isClosed, 1, ivV, isBottom);
    dirtyPacks[newId] = std::move(fresh);
    return PackPair{newId, 0, 1};
  }

  void forgetVar(const llvm::Value *v) {
    if (!v)
      return;
    packMap.eraseUnary(v);
    auto idOpt = packMap.findPackId(v);
    if (!idOpt)
      return;
    const PackId id = *idOpt;
    OctagonPack *p = getMutablePack(id);
    if (!p)
      return;
    auto it = p->varToIndex.find(v);
    if (it != p->varToIndex.end()) {
      // Close before forgetting so transitive relations among remaining vars
      // in this pack survive losslessly.
      if (!p->isClosed) {
        if (p->closureCache)
          p->matrix = *p->closureCache;
        else
          p->matrix.strongClosureInPlace();
        p->isClosed = true;
        p->clearClosureCache();
        if (p->matrix.hasNegativeSelfLoop()) {
          isBottom = true;
          return;
        }
      }
      const std::size_t idx = it->second;
      p->matrix.relaxVarInPlace(idx);
      p->varToIndex.erase(it);
      if (idx < p->indexToVar.size())
        p->indexToVar[idx] = nullptr;
      p->clearClosureCache();
    }
    if (p->varToIndex.empty()) {
      dirtyPacks.erase(id);
      packMap.erasePack(id);
    } else {
      packMap.forgetVar(v, [](const OctagonPack &, const llvm::Value *) {
        return placeholderPackPtr();
      });
    }
  }

  void assignConstant(const llvm::Value *res, int64_t c) {
    if (!res || llvm::isa<llvm::Constant>(res) || isBottom)
      return;
    forgetVar(res);
    if (!isBottom)
      packMap.setUnary(res, Interval::point(c));
  }

  void assignInterval(const llvm::Value *res, const Interval &iv) {
    if (!res || llvm::isa<llvm::Constant>(res) || isBottom)
      return;
    if (iv.isBottom()) {
      isBottom = true;
      return;
    }
    forgetVar(res);
    if (!isBottom && !iv.isTop())
      packMap.setUnary(res, iv);
  }

  void tightenInterval(const llvm::Value *v, const Interval &iv) {
    if (!v || llvm::isa<llvm::Constant>(v) || isBottom)
      return;
    if (iv.isBottom()) {
      isBottom = true;
      return;
    }
    if (iv.isTop())
      return;
    if (auto idOpt = packMap.findPackId(v)) {
      OctagonPack *p = getMutablePack(*idOpt);
      auto it = p->varToIndex.find(v);
      if (it != p->varToIndex.end()) {
        tightenMatrixVarInterval(p->matrix, p->isClosed, it->second, iv,
                                 isBottom);
        p->clearClosureCache();
        return;
      }
    }
    Interval cur = Interval::top();
    if (const Interval *u = packMap.findUnary(v))
      cur = *u;
    Interval next = cur.intersect(iv);
    if (next.isBottom()) {
      isBottom = true;
      return;
    }
    if (!next.isTop())
      packMap.setUnary(v, next);
  }

  void addDifferenceConstraint(const llvm::Value *lhs, const llvm::Value *rhs,
                               int64_t bound) {
    if (isBottom || !lhs || !rhs)
      return;
    if (lhs == rhs) {
      if (bound < 0)
        isBottom = true;
      return;
    }
    auto pair = ensureSamePack(lhs, rhs);
    if (!pair) {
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
    tightenPackEdge(pair->id, 2 * pair->idxB, 2 * pair->idxA, bound);
  }

  void addSumUpperConstraint(const llvm::Value *u, const llvm::Value *v,
                             int64_t bound) {
    if (isBottom || !u || !v)
      return;
    if (u == v) {
      tightenInterval(u, Interval{std::nullopt, floorHalf64(bound), false});
      return;
    }
    auto pair = ensureSamePack(u, v);
    if (!pair) {
      const Interval uIv = queryInterval(u);
      const Interval vIv = queryInterval(v);
      if (vIv.lo) {
        int64_t hi = 0;
        if (!__builtin_sub_overflow(bound, *vIv.lo, &hi))
          tightenInterval(u, Interval{std::nullopt, hi, false});
      }
      if (!isBottom && uIv.lo) {
        int64_t hi = 0;
        if (!__builtin_sub_overflow(bound, *uIv.lo, &hi))
          tightenInterval(v, Interval{std::nullopt, hi, false});
      }
      return;
    }
    tightenPackEdge(pair->id, 2 * pair->idxA + 1, 2 * pair->idxB, bound);
  }

  void addSumLowerConstraint(const llvm::Value *u, const llvm::Value *v,
                             int64_t bound) {
    if (isBottom || !u || !v)
      return;
    int64_t negBound;
    if (__builtin_sub_overflow(int64_t{0}, bound, &negBound))
      return;
    if (u == v) {
      tightenInterval(u, Interval{-floorHalf64(negBound), std::nullopt, false});
      return;
    }
    auto pair = ensureSamePack(u, v);
    if (!pair) {
      const Interval uIv = queryInterval(u);
      const Interval vIv = queryInterval(v);
      if (vIv.hi) {
        int64_t lo = 0;
        if (!__builtin_sub_overflow(bound, *vIv.hi, &lo))
          tightenInterval(u, Interval{lo, std::nullopt, false});
      }
      if (!isBottom && uIv.hi) {
        int64_t lo = 0;
        if (!__builtin_sub_overflow(bound, *uIv.hi, &lo))
          tightenInterval(v, Interval{lo, std::nullopt, false});
      }
      return;
    }
    tightenPackEdge(pair->id, 2 * pair->idxA, 2 * pair->idxB + 1, negBound);
  }

  void assignCopy(const llvm::Value *res, const llvm::Value *src) {
    if (!res || llvm::isa<llvm::Constant>(res) || isBottom)
      return;
    if (res == src)
      return;
    if (auto c = getConstant(src)) {
      assignConstant(res, *c);
      return;
    }
    if (!src) {
      forgetVar(res);
      return;
    }
    const Interval srcIv = queryInterval(src);
    if (isBottom || srcIv.isBottom()) {
      isBottom = true;
      return;
    }
    if (srcIv.isPoint() && srcIv.lo) {
      assignConstant(res, *srcIv.lo);
      return;
    }
    forgetVar(res);
    if (isBottom)
      return;
    auto pair = ensureSamePack(res, src);
    if (!pair) {
      assignInterval(res, srcIv);
      return;
    }
    ensurePackClosed(pair->id);
    if (isBottom)
      return;
    OctagonPack *p = getMutablePack(pair->id);
    if (p->isClosed &&
        p->matrix.assignVarOffsetFromClosed(pair->idxA, pair->idxB, 0)) {
      p->clearClosureCache();
      return;
    }
    setDifferenceMin(p->matrix, pair->idxA, pair->idxB, 0);
    setDifferenceMin(p->matrix, pair->idxB, pair->idxA, 0);
    p->invalidateClosureCache();
  }

  void assignAffine(const llvm::Value *res, const llvm::Value *src, int sign,
                    int64_t offset) {
    if (!res || llvm::isa<llvm::Constant>(res) || isBottom)
      return;
    if (sign != 1 && sign != -1)
      return;
    if (res == src) {
      if (sign == 1 && offset == 0)
        return;
      if (auto id = packMap.findPackId(res)) {
        ensurePackClosed(*id);
        if (isBottom)
          return;
        OctagonPack *p = getMutablePack(*id);
        const std::size_t idx = p->varToIndex.lookup(res);
        p->matrix.assignAffineFromClosed(idx, idx, sign, offset);
        p->invalidateClosureCache();
      } else {
        Interval cur = queryInterval(res);
        if (sign < 0)
          cur = cur.negate();
        cur = cur.add(Interval::point(offset));
        assignInterval(res, cur);
      }
      return;
    }
    if (auto c = getConstant(src)) {
      const __int128 val = static_cast<__int128>(sign) * (*c) + offset;
      if (val >= std::numeric_limits<int64_t>::min() &&
          val <= std::numeric_limits<int64_t>::max())
        assignConstant(res, static_cast<int64_t>(val));
      else
        forgetVar(res);
      return;
    }
    forgetVar(res);
    if (isBottom)
      return;
    auto pair = ensureSamePack(res, src);
    if (!pair) {
      Interval cur = queryInterval(src);
      if (sign < 0)
        cur = cur.negate();
      assignInterval(res, cur.add(Interval::point(offset)));
      return;
    }
    ensurePackClosed(pair->id);
    if (isBottom)
      return;
    OctagonPack *p = getMutablePack(pair->id);
    if (sign == 1 && pair->idxA != pair->idxB &&
        p->matrix.assignVarOffsetFromClosed(pair->idxA, pair->idxB, offset)) {
      p->clearClosureCache();
      return;
    }
    p->matrix.assignAffineFromClosed(pair->idxA, pair->idxB, sign, offset);
    p->invalidateClosureCache();
  }

  PointerAbstractValue resolvePointer(const llvm::Value *V,
                                      const HeapRegionOracle *oracle,
                                      const llvm::DataLayout *dl,
                                      const llvm::Function *F) const {
    if (isBottom)
      return PointerAbstractValue::bottom();
    return resolvePointerGeneric(
        V, oracle, dl, F,
        [&](const llvm::Value *k) -> std::optional<PointerAbstractValue> {
          if (const auto *p = pointers.find(k))
            return *p;
          return std::nullopt;
        },
        [&](const llvm::Value *idx) { return queryInterval(idx); });
  }

  void setPointer(const llvm::Value *res, const PointerAbstractValue &pv) {
    if (!res || llvm::isa<llvm::Constant>(res))
      return;
    if (pv.isBottom()) {
      isBottom = true;
      return;
    }
    if (pv.isTop())
      pointers = pointers.erase(res);
    else
      pointers = pointers.set(res, pv);
  }

  void havocAllMemory() {
    regionMemory.clear();
    pointerRegionMemory.clear();
    zeroInitRegions.clear();
  }

  void havocRegionId(uint32_t regionId) {
    regionMemory.havocRegionId(regionId);
    pointerRegionMemory.havocRegionId(regionId);
    zeroInitRegions.erase(regionId);
  }

  void havocNonConfinedRegions(const llvm::Function &F,
                               const HeapRegionOracle *O) {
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
  }

  void foldRecencyRegion(uint32_t summaryId, uint32_t recentId) {
    if (summaryId == 0 || recentId == 0 || summaryId == recentId)
      return;
    const bool recentWasZeroInit = zeroInitRegions.count(recentId) != 0;
    regionMemory.foldRecentToSummary(recentId, summaryId);
    pointerRegionMemory.foldRecentToSummary(recentId, summaryId);
    if (!recentWasZeroInit)
      zeroInitRegions.erase(summaryId);
    zeroInitRegions.erase(recentId);
    foldedRecentRegions.insert(recentId);
    PackedOctagonState::PointerMap nextPtrs;
    pointers.forEach([&](const llvm::Value *k, const PointerAbstractValue &v) {
      PointerAbstractValue copy = v;
      copy.replaceRegionId(recentId, summaryId);
      if (!copy.isTop())
        nextPtrs = nextPtrs.set(k, std::move(copy));
    });
    pointers = std::move(nextPtrs);
    pointerRegionMemory.transformValues([&](PointerAbstractValue &pv) {
      pv.replaceRegionId(recentId, summaryId);
    });
  }

  /// Flush ONLY dirty packs back to `packMap` (untouched packs stay O(1)
  /// shared!). Splits disconnected components and demotes singletons to unary.
  PackedOctagonState toState(bool closeAndCheck = true) && {
    if (isBottom)
      return PackedOctagonState(true);

    for (auto &kv : dirtyPacks) {
      const PackId id = kv.first;
      OctagonPack &pack = kv.second;
      if (closeAndCheck && !pack.isClosed && pack.matrix.dim() > 0) {
        if (pack.closureCache)
          pack.matrix = *pack.closureCache;
        else
          pack.matrix.strongClosureInPlace();
        pack.isClosed = true;
        pack.clearClosureCache();
      }
      if (pack.hasNegativeSelfLoop())
        return PackedOctagonState(true);

      std::vector<std::pair<std::vector<const llvm::Value *>, PackPtr>> relPacks;
      std::vector<std::pair<const llvm::Value *, Interval>> demoted;
      if (!splitPackIntoComponents(std::move(pack), closeAndCheck, relPacks,
                                   demoted))
        return PackedOctagonState(true);

      packMap.replacePackWithComponents(id, std::move(relPacks));
      for (const auto &du : demoted) {
        if (!packMap.containsPackedVar(du.first) && !du.second.isTop())
          packMap.setUnary(du.first, du.second);
      }
    }
    dirtyPacks.clear();

    PackedOctagonState out;
    out.packs() = std::move(packMap);
    out.regionMemory() = std::move(regionMemory);
    out.pointerRegionMemory() = std::move(pointerRegionMemory);
    out.pointers() = std::move(pointers);
    out.zeroInitRegions() = std::move(zeroInitRegions);
    out.foldedRecentRegions() = std::move(foldedRecentRegions);
    return out;
  }
};

//===----------------------------------------------------------------------===//
// Crab-style `oct_csts_of_lin_leq` / `oct_csts_of_assign`
//===----------------------------------------------------------------------===//

struct PackedLinearTerm {
  const llvm::Value *val = nullptr;
  Integer coeff = 0;
  Interval iv = Interval::top();
};

void extractOctagonalFromLinearLeq(WorkingPackedOctagon &w,
                                   const std::vector<PackedLinearTerm> &rawTerms,
                                   const Integer &constant) {
  if (w.isBottom)
    return;
  std::vector<PackedLinearTerm> terms;
  terms.reserve(rawTerms.size());
  for (const auto &t : rawTerms) {
    if (t.coeff == 0)
      continue;
    if (t.iv.isBottom()) {
      w.isBottom = true;
      return;
    }
    terms.push_back(t);
  }
  if (terms.empty()) {
    if (constant > 0)
      w.isBottom = true;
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

  auto emitPair = [&](std::size_t i, std::size_t j, int sI, int sJ,
                      const Integer &limit) {
    if (limit > Integer(std::numeric_limits<int64_t>::max()))
      return;
    const int64_t bound =
        limit < Integer(std::numeric_limits<int64_t>::min())
            ? std::numeric_limits<int64_t>::min()
            : limit.int64();
    const llvm::Value *vi = terms[i].val;
    const llvm::Value *vj = terms[j].val;
    if (!vi || !vj)
      return;
    if (vi == vj) {
      if (sI != sJ) {
        if (bound < 0)
          w.isBottom = true;
      } else if (sI > 0) {
        w.tightenInterval(vi, Interval{std::nullopt, floorHalf64(bound), false});
      } else {
        w.tightenInterval(vi, Interval{-floorHalf64(bound), std::nullopt, false});
      }
      return;
    }
    auto pair = w.ensureSamePack(vi, vj);
    if (!pair)
      return;
    const std::size_t row = 2 * pair->idxA + (sI > 0 ? 1 : 0);
    const std::size_t col = 2 * pair->idxB + (sJ > 0 ? 0 : 1);
    OctagonPack *p = w.getMutablePack(pair->id);
    p->matrix.setMin(row, col, bound);
    p->matrix.setMin(col ^ 1, row ^ 1, bound);
    p->invalidateClosureCache();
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
        w.tightenInterval(terms[i].val,
                          Interval{std::nullopt, limit.int64(), false});
      } else if (terms[i].iv.lo && limit < Integer(*terms[i].iv.lo)) {
        w.isBottom = true;
        return;
      }
    } else {
      const Integer limit = ceilDivide(-remLb, a);
      if (limit.fitsInt64()) {
        w.tightenInterval(terms[i].val,
                          Interval{limit.int64(), std::nullopt, false});
      } else if (terms[i].iv.hi && limit > Integer(*terms[i].iv.hi)) {
        w.isBottom = true;
        return;
      }
    }
    if (w.isBottom)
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
          if (absI > absJ && hasLb[i]) {
            const Integer diff = absI - absJ;
            const Integer extraCoeff = (sI > 0) ? diff : -diff;
            const int64_t endpt =
                (sI > 0) ? *terms[i].iv.lo : *terms[i].iv.hi;
            emitPair(i, j, sI, sJ,
                     floorDivide(-(remLb + extraCoeff * Integer(endpt)), absJ));
          } else if (absJ > absI && hasLb[j]) {
            const Integer diff = absJ - absI;
            const Integer extraCoeff = (sJ > 0) ? diff : -diff;
            const int64_t endpt =
                (sJ > 0) ? *terms[j].iv.lo : *terms[j].iv.hi;
            emitPair(i, j, sI, sJ,
                     floorDivide(-(remLb + extraCoeff * Integer(endpt)), absI));
          }
          if (absI > absJ) {
            const Integer diff = absI - absJ;
            const Integer extraCoeff = (sJ > 0) ? -diff : diff;
            auto optEndpt =
                (extraCoeff > 0) ? terms[j].iv.lo : terms[j].iv.hi;
            if (optEndpt) {
              emitPair(
                  i, j, sI, sJ,
                  floorDivide(-(remLb + extraCoeff * Integer(*optEndpt)), absI));
            }
          } else {
            const Integer diff = absJ - absI;
            const Integer extraCoeff = (sI > 0) ? -diff : diff;
            auto optEndpt =
                (extraCoeff > 0) ? terms[i].iv.lo : terms[i].iv.hi;
            if (optEndpt) {
              emitPair(
                  i, j, sI, sJ,
                  floorDivide(-(remLb + extraCoeff * Integer(*optEndpt)), absJ));
            }
          }
        }
        if (w.isBottom)
          return;
      }
    }
  }
}

void addOctagonalFromExpression(WorkingPackedOctagon &w,
                                const LinearExpression &expression) {
  std::vector<PackedLinearTerm> terms;
  terms.reserve(expression.terms.size());
  for (const auto &kv : expression.terms) {
    if (kv.second == 0)
      continue;
    terms.push_back(
        PackedLinearTerm{kv.first, kv.second, w.queryInterval(kv.first)});
  }
  extractOctagonalFromLinearLeq(w, terms, expression.constant);
}

//===----------------------------------------------------------------------===//
// Condition, Branch, Switch, and PHI Transfer
//===----------------------------------------------------------------------===//

void refineForPredicateInto(WorkingPackedOctagon &w, const llvm::ICmpInst &cmp,
                            bool truthy, const HeapRegionOracle *oracle,
                            const llvm::DataLayout *dl) {
  const llvm::Value *lhsValue = cmp.getOperand(0);
  const llvm::Value *rhsValue = cmp.getOperand(1);
  llvm::CmpInst::Predicate predicate =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhsValue->getType()->isPointerTy() &&
      rhsValue->getType()->isPointerTy()) {
    const llvm::Function *F = cmp.getFunction();
    PointerAbstractValue pL = w.resolvePointer(lhsValue, oracle, dl, F);
    PointerAbstractValue pR = w.resolvePointer(rhsValue, oracle, dl, F);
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
        w.setPointer(rhsValue, PointerAbstractValue::nullPtr());
        w.tightenInterval(rhsValue, Interval::point(0));
        return;
      }
      if (rIsNull) {
        if (pL.isDefinitelyNonNull()) {
          w.isBottom = true;
          return;
        }
        w.setPointer(lhsValue, PointerAbstractValue::nullPtr());
        w.tightenInterval(lhsValue, Interval::point(0));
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
            w.setPointer(lhsValue, PointerAbstractValue::nullPtr());
            w.tightenInterval(lhsValue, Interval::point(0));
            w.setPointer(rhsValue, PointerAbstractValue::nullPtr());
            w.tightenInterval(rhsValue, Interval::point(0));
            return;
          }
          w.isBottom = true;
          return;
        }
        pL.mayBeNull = pR.mayBeNull = bothMayBeNull;
        pL.offset = pR.offset = off;
        pL.allocBytes = pR.allocBytes = sz;
        w.setPointer(lhsValue, pL);
        w.setPointer(rhsValue, pR);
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
      if (lIsNull) {
        pR.mayBeNull = false;
        w.setPointer(rhsValue, pR);
      } else if (rIsNull) {
        pL.mayBeNull = false;
        w.setPointer(lhsValue, pL);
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
          !pL.mayBeNull && !pR.mayBeNull && pL.offset.lo && *pL.offset.lo >= 0 &&
          pR.offset.lo && *pR.offset.lo >= 0) {
        if (predicate == llvm::CmpInst::ICMP_ULT) {
          if (pR.offset.hi && *pR.offset.hi <= *pL.offset.lo) {
            w.isBottom = true;
            return;
          }
          if (pR.offset.hi && *pR.offset.hi > std::numeric_limits<int64_t>::min())
            pL.offset = pL.offset.intersect(
                Interval{std::nullopt, *pR.offset.hi - 1, false});
          if (pL.offset.lo && *pL.offset.lo < std::numeric_limits<int64_t>::max())
            pR.offset = pR.offset.intersect(
                Interval{*pL.offset.lo + 1, std::nullopt, false});
        } else if (predicate == llvm::CmpInst::ICMP_ULE) {
          if (pR.offset.hi)
            pL.offset =
                pL.offset.intersect(Interval{std::nullopt, *pR.offset.hi, false});
          if (pL.offset.lo)
            pR.offset =
                pR.offset.intersect(Interval{*pL.offset.lo, std::nullopt, false});
        } else if (predicate == llvm::CmpInst::ICMP_UGT) {
          if (pL.offset.hi && *pL.offset.hi <= *pR.offset.lo) {
            w.isBottom = true;
            return;
          }
          if (pL.offset.hi && *pL.offset.hi > std::numeric_limits<int64_t>::min())
            pR.offset = pR.offset.intersect(
                Interval{std::nullopt, *pL.offset.hi - 1, false});
          if (pR.offset.lo && *pR.offset.lo < std::numeric_limits<int64_t>::max())
            pL.offset = pL.offset.intersect(
                Interval{*pR.offset.lo + 1, std::nullopt, false});
        } else if (predicate == llvm::CmpInst::ICMP_UGE) {
          if (pL.offset.hi)
            pR.offset =
                pR.offset.intersect(Interval{std::nullopt, *pL.offset.hi, false});
          if (pR.offset.lo)
            pL.offset =
                pL.offset.intersect(Interval{*pR.offset.lo, std::nullopt, false});
        }
        if (pL.offset.isBottom() || pR.offset.isBottom()) {
          w.isBottom = true;
          return;
        }
        w.setPointer(lhsValue, pL);
        w.setPointer(rhsValue, pR);
      }
    }
    return;
  }

  const Interval lhs = w.queryInterval(lhsValue);
  const Interval rhs = w.queryInterval(rhsValue);
  if (lhs.isBottom() || rhs.isBottom() || w.isBottom) {
    w.isBottom = true;
    return;
  }
  const unsigned opBw = lhsValue->getType()->isIntegerTy()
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
        w.tightenInterval(v, Interval{c + 1, std::nullopt, false});
    } else if (iv.hi && *iv.hi == c) {
      if (c == std::numeric_limits<int64_t>::min())
        w.isBottom = true;
      else
        w.tightenInterval(v, Interval{std::nullopt, c - 1, false});
    }
  };

  if (llvm::CmpInst::isUnsigned(predicate)) {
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
          w.tightenInterval(varVal, Interval{0, c - 1, false});
          return true;
        }
        if (opBw > 1 && c == -1) {
          refineNotEqualConst(varVal, varIv, -1);
          return true;
        }
        return false;
      case llvm::CmpInst::ICMP_ULE:
        if (c >= 0) {
          w.tightenInterval(varVal, Interval{0, c, false});
          return true;
        }
        if (opBw > 1 && c == -1)
          return true;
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
          w.tightenInterval(varVal, Interval{c + 1, -1, false});
          return true;
        }
        return false;
      case llvm::CmpInst::ICMP_UGE:
        if (c == 0)
          return true;
        if (opBw > 1 && c < 0) {
          w.tightenInterval(varVal, Interval{c, -1, false});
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
      if (handleUnsignedConst(rhsValue, rhs, *c,
                              llvm::CmpInst::getSwappedPredicate(predicate)))
        return;
    }

    const bool bothNonNeg = lhs.lo && *lhs.lo >= 0 && rhs.lo && *rhs.lo >= 0;
    const bool bothNeg =
        (opBw != 1) && lhs.hi && *lhs.hi < 0 && rhs.hi && *rhs.hi < 0;
    const bool lhsNonNegRhsNeg =
        (opBw != 1) && lhs.lo && *lhs.lo >= 0 && rhs.hi && *rhs.hi < 0;
    const bool lhsNegRhsNonNeg =
        (opBw != 1) && lhs.hi && *lhs.hi < 0 && rhs.lo && *rhs.lo >= 0;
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
      if (rhs.lo && *rhs.lo >= 0 &&
          (predicate == llvm::CmpInst::ICMP_ULT ||
           predicate == llvm::CmpInst::ICMP_ULE)) {
        w.tightenInterval(lhsValue, Interval{0, std::nullopt, false});
        if (w.isBottom)
          return;
      } else if (lhs.lo && *lhs.lo >= 0 &&
                 (predicate == llvm::CmpInst::ICMP_UGT ||
                  predicate == llvm::CmpInst::ICMP_UGE)) {
        w.tightenInterval(rhsValue, Interval{0, std::nullopt, false});
        if (w.isBottom)
          return;
      } else if (opBw != 1 && rhs.hi && *rhs.hi < 0 &&
                 (predicate == llvm::CmpInst::ICMP_UGT ||
                  predicate == llvm::CmpInst::ICMP_UGE)) {
        w.tightenInterval(lhsValue, Interval{std::nullopt, -1, false});
        if (w.isBottom)
          return;
      } else if (opBw != 1 && lhs.hi && *lhs.hi < 0 &&
                 (predicate == llvm::CmpInst::ICMP_ULT ||
                  predicate == llvm::CmpInst::ICMP_ULE)) {
        w.tightenInterval(rhsValue, Interval{std::nullopt, -1, false});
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
      w.tightenInterval(rhsValue, Interval::point(*c));
      return;
    }
    if (const auto c = getConstant(rhsValue)) {
      w.tightenInterval(lhsValue, Interval::point(*c));
      return;
    }
    w.addDifferenceConstraint(lhsValue, rhsValue, 0);
    w.addDifferenceConstraint(rhsValue, lhsValue, 0);
    return;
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
      auto upLMinusR = w.queryDiffBound(lhsValue, rhsValue);
      auto upRMinusL = w.queryDiffBound(rhsValue, lhsValue);
      const bool lLeR = upLMinusR && *upLMinusR <= 0;
      const bool rLeL = upRMinusL && *upRMinusL <= 0;
      if (lLeR && rLeL)
        w.isBottom = true;
      else if (lLeR)
        w.addDifferenceConstraint(lhsValue, rhsValue, -1);
      else if (rLeL)
        w.addDifferenceConstraint(rhsValue, lhsValue, -1);
      return;
    }
  case llvm::CmpInst::ICMP_SLT:
  case llvm::CmpInst::ICMP_ULT:
    if (const auto c = getConstant(rhsValue)) {
      if (*c == std::numeric_limits<int64_t>::min())
        w.isBottom = true;
      else
        w.tightenInterval(lhsValue, Interval{std::nullopt, *c - 1, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      if (*c == std::numeric_limits<int64_t>::max())
        w.isBottom = true;
      else
        w.tightenInterval(rhsValue, Interval{*c + 1, std::nullopt, false});
      return;
    }
    w.addDifferenceConstraint(lhsValue, rhsValue, -1);
    return;
  case llvm::CmpInst::ICMP_SLE:
  case llvm::CmpInst::ICMP_ULE:
    if (const auto c = getConstant(rhsValue)) {
      w.tightenInterval(lhsValue, Interval{std::nullopt, *c, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      w.tightenInterval(rhsValue, Interval{*c, std::nullopt, false});
      return;
    }
    w.addDifferenceConstraint(lhsValue, rhsValue, 0);
    return;
  case llvm::CmpInst::ICMP_SGT:
  case llvm::CmpInst::ICMP_UGT:
    if (const auto c = getConstant(rhsValue)) {
      if (*c == std::numeric_limits<int64_t>::max())
        w.isBottom = true;
      else
        w.tightenInterval(lhsValue, Interval{*c + 1, std::nullopt, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      if (*c == std::numeric_limits<int64_t>::min())
        w.isBottom = true;
      else
        w.tightenInterval(rhsValue, Interval{std::nullopt, *c - 1, false});
      return;
    }
    w.addDifferenceConstraint(rhsValue, lhsValue, -1);
    return;
  case llvm::CmpInst::ICMP_SGE:
  case llvm::CmpInst::ICMP_UGE:
    if (const auto c = getConstant(rhsValue)) {
      w.tightenInterval(lhsValue, Interval{*c, std::nullopt, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      w.tightenInterval(rhsValue, Interval{std::nullopt, *c, false});
      return;
    }
    w.addDifferenceConstraint(rhsValue, lhsValue, 0);
    return;
  default:
    return;
  }
}

void refineForConditionInto(WorkingPackedOctagon &w,
                            const llvm::Value *condition, bool truthy,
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
            [&](const llvm::Value *v) { return w.queryInterval(v); },
            [&](const llvm::Value *v, const Interval &iv) {
              w.tightenInterval(v, iv);
              if (auto id = w.packMap.findPackId(v))
                w.ensurePackClosed(*id);
              return !w.isBottom;
            })) {
      w.isBottom = true;
    }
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
        w.tightenInterval(condition, Interval::point(truthy ? 1 : 0));
      return;
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      refineForConditionInto(w, sext->getOperand(0), truthy, oracle, dl,
                             depth + 1);
      if (!w.isBottom)
        w.tightenInterval(condition, Interval::point(truthy ? -1 : 0));
      return;
    }
  }

  if (!truthy || condition->getType()->isIntegerTy(1)) {
    w.tightenInterval(condition, Interval::point(truthy ? 1 : 0));
    return;
  }
  const Interval cur = w.queryInterval(condition);
  if (cur.isPoint() && cur.lo && *cur.lo == 0)
    w.isBottom = true;
}

void refineForSwitchInto(const Transition &t, WorkingPackedOctagon &w,
                         const llvm::SwitchInst &switchInst) {
  const Interval condition = w.queryInterval(switchInst.getCondition());
  if (w.isBottom)
    return;
  const llvm::BasicBlock *target = t.target;
  if (!target)
    return;

  if (switchInst.getDefaultDest() == target) {
    if (condition.isPoint() && condition.lo) {
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        if (const auto val = getConstant(caseHandle.getCaseValue())) {
          if (*condition.lo == *val) {
            w.isBottom = true;
            return;
          }
        }
      }
    } else if (condition.lo && condition.hi &&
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
          w.tightenInterval(switchInst.getCondition(),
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
    if (!val)
      return;
    hull = hull.join(Interval::point(*val));
    if (condition.isPoint() && condition.lo && *condition.lo == *val)
      hasPointMatch = true;
  }
  if (!targetIsCase)
    return;
  if (condition.isPoint() && condition.lo && !hasPointMatch) {
    w.isBottom = true;
    return;
  }
  const Interval refined = condition.intersect(hull);
  if (refined.isBottom()) {
    w.isBottom = true;
    return;
  }
  w.tightenInterval(switchInst.getCondition(), refined);
}

void refineForTakenEdgeInto(const Transition &t, WorkingPackedOctagon &w,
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

void applyIncomingPhisInto(const Transition &t, WorkingPackedOctagon &w,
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
                w.resolvePointer(retVal, oracle, dl, F);
            w.setPointer(retSlot, rp);
            if (rp.isDefinitelyNull())
              w.assignConstant(retSlot, 0);
            else
              w.forgetVar(retSlot);
          } else {
            const Interval retIv = w.queryInterval(retVal);
            if (retIv.isBottom() || w.isBottom) {
              w.isBottom = true;
              return;
            }
            if (retVal && !llvm::isa<llvm::Constant>(retVal)) {
              w.assignCopy(retSlot, retVal);
              if (!w.isBottom && !retIv.isTop())
                w.tightenInterval(retSlot, retIv);
            } else if (!retIv.isTop()) {
              w.assignInterval(retSlot, retIv);
            } else {
              w.forgetVar(retSlot);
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
    bool isPtr;
    PointerAbstractValue ptrVal;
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
          w.resolvePointer(incoming, oracle, dl, targetF);
      if (pv.isBottom() || w.isBottom) {
        w.isBottom = true;
        return;
      }
      updates.push_back(PhiUpdate{
          phi, incoming,
          pv.isDefinitelyNull() ? Interval::point(0) : Interval::top(), true,
          pv});
    } else {
      const Interval incomingInterval = w.queryInterval(incoming);
      if (incomingInterval.isBottom() || w.isBottom) {
        w.isBottom = true;
        return;
      }
      updates.push_back(PhiUpdate{phi, incoming, incomingInterval, false,
                                  PointerAbstractValue::top()});
    }
  }
  if (updates.empty())
    return;

  // Detect parallel PHI read-after-write conflicts (e.g. swaps %a=phi %b;
  // %b=phi %a or chains %a=phi %b; %b=phi %c). Stage live scalar sources into
  // temporary synthetic keys inside their packs before overwriting destinations.
  std::unordered_set<const llvm::Value *> writtenPhis;
  for (const auto &upd : updates) {
    if (upd.phi != upd.incoming)
      writtenPhis.insert(upd.phi);
  }
  std::vector<const llvm::Value *> toStage;
  for (const auto &upd : updates) {
    if (!upd.isPtr && upd.phi != upd.incoming && upd.incoming &&
        !llvm::isa<llvm::Constant>(upd.incoming) &&
        writtenPhis.count(upd.incoming) != 0) {
      toStage.push_back(upd.incoming);
    }
  }
  std::sort(toStage.begin(), toStage.end());
  toStage.erase(std::unique(toStage.begin(), toStage.end()), toStage.end());

  // Local stack tokens give unique non-null opaque keys never dereferenced.
  std::vector<char> stageTokens(toStage.size());
  std::unordered_map<const llvm::Value *, const llvm::Value *> stagedMap;
  std::vector<const llvm::Value *> tempKeys;
  if (!toStage.empty()) {
    stagedMap.reserve(toStage.size());
    tempKeys.reserve(toStage.size());
    for (std::size_t k = 0; k < toStage.size(); ++k) {
      const llvm::Value *src = toStage[k];
      const llvm::Value *tmpKey =
          reinterpret_cast<const llvm::Value *>(&stageTokens[k]);
      w.assignCopy(tmpKey, src);
      if (w.isBottom)
        return;
      stagedMap[src] = tmpKey;
      tempKeys.push_back(tmpKey);
    }
    for (const llvm::Value *dst : writtenPhis) {
      w.forgetVar(dst);
      if (w.isBottom)
        return;
    }
  }

  for (const auto &upd : updates) {
    if (upd.phi == upd.incoming) {
      if (!upd.isPtr && !upd.interval.isTop())
        w.tightenInterval(upd.phi, upd.interval);
      if (w.isBottom)
        return;
      continue;
    }
    if (upd.isPtr) {
      w.setPointer(upd.phi, upd.ptrVal);
      if (upd.ptrVal.isDefinitelyNull())
        w.assignConstant(upd.phi, 0);
      else
        w.forgetVar(upd.phi);
    } else if (upd.incoming && !llvm::isa<llvm::Constant>(upd.incoming)) {
      const llvm::Value *effectiveSrc = upd.incoming;
      auto sit = stagedMap.find(upd.incoming);
      if (sit != stagedMap.end())
        effectiveSrc = sit->second;
      // Note: staged temp keys are opaque non-Constant pointers; copy directly.
      if (sit != stagedMap.end()) {
        auto pair = w.ensureSamePack(upd.phi, effectiveSrc);
        if (pair) {
          w.ensurePackClosed(pair->id);
          if (w.isBottom)
            return;
          OctagonPack *p = w.getMutablePack(pair->id);
          if (p->isClosed &&
              p->matrix.assignVarOffsetFromClosed(pair->idxA, pair->idxB, 0)) {
            p->clearClosureCache();
          } else {
            setDifferenceMin(p->matrix, pair->idxA, pair->idxB, 0);
            setDifferenceMin(p->matrix, pair->idxB, pair->idxA, 0);
            p->invalidateClosureCache();
          }
        } else {
          w.assignInterval(upd.phi, upd.interval);
        }
      } else {
        w.assignCopy(upd.phi, effectiveSrc);
      }
      if (!w.isBottom && !upd.interval.isTop())
        w.tightenInterval(upd.phi, upd.interval);
    } else if (!upd.interval.isTop()) {
      w.assignInterval(upd.phi, upd.interval);
    } else {
      w.forgetVar(upd.phi);
    }
    if (w.isBottom)
      return;
  }

  // Forget temporary staging keys (closing their packs first preserves all
  // transitive relations between the swapped/chained PHI destinations!).
  for (const llvm::Value *tmpKey : tempKeys) {
    w.forgetVar(tmpKey);
    if (w.isBottom)
      return;
  }

  // Co-pack same-block integer PHIs initialized to point constants (e.g.,
  // lockstep loop induction variables `%i = phi [0, ...]`, `%j = phi [0, ...]`)
  // so cross-PHI relations (`i == j`, `i + j == N`) survive widening while
  // keeping unrelated blocks and variables in independent packs.
  std::vector<std::pair<const llvm::Value *, int64_t>> pointIntPhis;
  for (const auto &upd : updates) {
    if (!upd.isPtr && upd.interval.isPoint() && upd.interval.lo)
      pointIntPhis.emplace_back(upd.phi, *upd.interval.lo);
  }
  if (pointIntPhis.size() >= 2 && pointIntPhis.size() <= 8) {
    const auto [basePhi, baseVal] = pointIntPhis.front();
    for (std::size_t k = 1; k < pointIntPhis.size(); ++k) {
      const auto [otherPhi, otherVal] = pointIntPhis[k];
      int64_t diff = 0;
      int64_t negDiff = 0;
      if (__builtin_sub_overflow(otherVal, baseVal, &diff) ||
          __builtin_sub_overflow(baseVal, otherVal, &negDiff))
        continue;
      if (auto pair = w.ensureSamePack(otherPhi, basePhi)) {
        const OctagonPack *cp = w.getConstPack(pair->id);
        if (cp && cp->isClosed &&
            cp->matrix.getExplicit(2 * pair->idxB, 2 * pair->idxA).has_value() &&
            cp->matrix.getExplicit(2 * pair->idxA, 2 * pair->idxB).has_value()) {
          w.tightenPackEdge(pair->id, 2 * pair->idxB, 2 * pair->idxA, diff);
          w.tightenPackEdge(pair->id, 2 * pair->idxA, 2 * pair->idxB, negDiff);
        } else {
          OctagonPack *p = w.getMutablePack(pair->id);
          setDifferenceMin(p->matrix, pair->idxA, pair->idxB, diff);
          setDifferenceMin(p->matrix, pair->idxB, pair->idxA, negDiff);
          p->invalidateClosureCache();
        }
      }
    }
  }
}

//===----------------------------------------------------------------------===//
// Block Transfer (Full LLVM IR Instruction Coverage)
//===----------------------------------------------------------------------===//

void applyBlockTransferInto(WorkingPackedOctagon &out, llvm::BasicBlock *bb,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore,
                            const HeapRegionOracle *O) {
  if (out.isBottom || !bb || !bb->getParent() || !bb->getParent()->getParent())
    return;
  const llvm::Function &F = *bb->getParent();
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();

  auto resolveMemoryTargets = [&](const llvm::Instruction *ctxInst,
                                  const llvm::Value *ptr, uint64_t accessBytes,
                                  llvm::Type *accessType,
                                  std::vector<RegionKey> &targetsOut) -> bool {
    if (!O)
      return false;
    const PointerAbstractValue pv = out.resolvePointer(ptr, O, &dl, &F);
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
        out.pointers = out.pointers.erase(&CB);
      else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64)
        out.forgetVar(&CB);
      return;
    }
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      out.havocNonConfinedRegions(F, O);
    } else if (!eff.modifiedRegions.empty()) {
      std::vector<RegionKey> expanded = eff.modifiedRegions;
      for (const RegionKey &mk : eff.modifiedRegions) {
        if (auto rId = O->findRecentRegion(mk.regionId))
          expanded.push_back(RegionKey{*rId, mk.offset, mk.size, true});
      }
      out.regionMemory.havocRegions(expanded);
      out.pointerRegionMemory.havocRegions(expanded);
      for (const RegionKey &mk : expanded)
        out.zeroInitRegions.erase(mk.regionId);
    }
    if (eff.updatesOptind && eff.optindRegion) {
      out.regionMemory.strongUpdate(*eff.optindRegion,
                                    Interval{1, std::nullopt, false});
    }
    if (CB.getType()->isPointerTy()) {
      if (eff.returnsFreshAllocation) {
        const auto ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, CB);
        if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && ra.targets.front().isValid())
          summaryId = ra.targets.front().regionId;
        uint32_t effectiveRid = 0;
        if (summaryId) {
          const bool needRecency =
              ra.kind != AccessResolutionKind::ExactTargets ||
              ra.targets.empty() || ra.targets.front().isSummary;
          if (needRecency) {
            const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
            if (recentId != 0) {
              out.foldRecencyRegion(*summaryId, recentId);
              effectiveRid = recentId;
            } else {
              effectiveRid = *summaryId;
            }
          } else {
            effectiveRid = *summaryId;
          }
          out.havocRegionId(effectiveRid);
          if (eff.returnsZeroInitialized) {
            out.zeroInitRegions.insert(effectiveRid);
            out.regionMemory.setSmashed(effectiveRid, Interval::point(0), 0);
            out.pointerRegionMemory.setSmashed(
                effectiveRid, PointerAbstractValue::nullPtr(), 0);
          }
        }
        Interval allocIv = Interval::top();
        if (eff.freshAllocSizeBytes.has_value() &&
            *eff.freshAllocSizeBytes <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          allocIv =
              Interval::point(static_cast<int64_t>(*eff.freshAllocSizeBytes));
        } else {
          const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(CB);
          if (args.countArgIdx >= 0 && args.sizeArgIdx >= 0 &&
              static_cast<unsigned>(args.countArgIdx) < CB.arg_size() &&
              static_cast<unsigned>(args.sizeArgIdx) < CB.arg_size()) {
            const Interval a0 = out.queryInterval(
                CB.getArgOperand(static_cast<unsigned>(args.countArgIdx)));
            const Interval a1 = out.queryInterval(
                CB.getArgOperand(static_cast<unsigned>(args.sizeArgIdx)));
            if (!a0.isBottom() && a0.lo && *a0.lo >= 0 && !a1.isBottom() &&
                a1.lo && *a1.lo >= 0) {
              allocIv = a0.multiply(a1);
            }
          } else if (args.sizeArgIdx >= 0 &&
                     static_cast<unsigned>(args.sizeArgIdx) < CB.arg_size()) {
            const Interval iv = out.queryInterval(
                CB.getArgOperand(static_cast<unsigned>(args.sizeArgIdx)));
            if (!iv.isBottom() && iv.lo && *iv.lo >= 0)
              allocIv = iv;
          }
        }
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        out.setPointer(&CB, PointerAbstractValue::singleton(
                                effectiveRid, Interval::point(0), allocIv,
                                pof.mayBeNull));
      } else if (eff.returnsAliasToArg0 && CB.arg_size() >= 1) {
        PointerAbstractValue pv =
            out.resolvePointer(CB.getArgOperand(0), O, &dl, &F);
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        if (!pv.isBottom()) {
          if (eff.returnsAliasSubpointer && !pv.isDefinitelyNull())
            pv.offset = pv.offset.add(Interval{0, std::nullopt, false});
          if (eff.returnsArg0OrNull) {
            if (!pv.isDefinitelyNull())
              pv.mayBeNull = pof.mayBeNull;
          } else if (!pof.mayBeNull) {
            pv.mayBeNull = false;
          }
        }
        out.setPointer(&CB, pv);
      } else {
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = pof.mayBeNull;
        out.setPointer(&CB, pv);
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
        const Interval argIv = out.queryInterval(
            CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi)
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
      }
      out.assignInterval(&CB, retIv);
    }
  };

  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    if (out.isBottom)
      return;
    if (needsConservativeMemoryHavoc(I, O != nullptr))
      out.havocAllMemory();

    if (I.getType()->isVoidTy()) {
      if (O && llvm::isa<llvm::StoreInst>(&I)) {
        const auto *SI = llvm::cast<llvm::StoreInst>(&I);
        const llvm::Value *ptr = SI->getPointerOperand();
        const llvm::Value *valOp = SI->getValueOperand();
        llvm::Type *valTy = valOp->getType();
        const auto ts = dl.getTypeStoreSize(valTy);
        if (ts.isScalable()) {
          out.havocNonConfinedRegions(F, O);
        } else {
          std::vector<RegionKey> targets;
          if (!resolveMemoryTargets(&I, ptr, ts.getFixedSize(), valTy,
                                    targets)) {
            out.havocNonConfinedRegions(F, O);
          } else {
            Interval valIv = Interval::top();
            PointerAbstractValue pvStore = PointerAbstractValue::top();
            bool storeNullPtr = false;
            if (!SI->isVolatile()) {
              if (valTy->isIntegerTy()) {
                valIv = out.queryInterval(valOp);
              } else if (valTy->isPointerTy()) {
                pvStore = out.resolvePointer(valOp, O, &dl, &F);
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
              if (!SI->isVolatile() && valTy->isPointerTy()) {
                out.pointerRegionMemory.strongUpdate(k, pvStore);
                if (storeNullPtr)
                  out.regionMemory.strongUpdate(k, valIv);
                else
                  out.regionMemory.havocRegions(targets);
              } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
                out.regionMemory.strongUpdate(k, valIv);
                out.pointerRegionMemory.havocRegions(targets);
              } else {
                out.regionMemory.havocRegions(targets);
                out.pointerRegionMemory.havocRegions(targets);
              }
            } else if (!targets.empty()) {
              for (const RegionKey &rk : targets)
                out.zeroInitRegions.erase(rk.regionId);
              if (!SI->isVolatile() && valTy->isPointerTy()) {
                out.pointerRegionMemory.store(targets, pvStore);
                if (storeNullPtr)
                  out.regionMemory.store(targets, valIv);
                else
                  out.regionMemory.havocRegions(targets);
              } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
                out.pointerRegionMemory.havocRegions(targets);
                for (const RegionKey &rk : targets) {
                  Interval oldIv = out.regionMemory.lookup(rk);
                  if (oldIv.isTop())
                    out.regionMemory.weakUpdate(rk, valIv);
                  else {
                    Interval joined = oldIv.join(valIv);
                    out.regionMemory.weakUpdate(rk, joined);
                    if (out.regionMemory.lookup(rk).isTop() && !joined.isTop() &&
                        rk.isValid())
                      out.regionMemory.strongUpdate(rk, joined);
                  }
                }
              } else {
                out.regionMemory.havocRegions(targets);
                out.pointerRegionMemory.havocRegions(targets);
              }
            }
          }
        }
      } else if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        if (O) {
          const llvm::Value *dst = MSI->getRawDest();
          const PointerAbstractValue dstPtr = out.resolvePointer(dst, O, &dl, &F);
          std::vector<RegionKey> targets;
          if (!resolveMemoryTargets(&I, dst, 0, nullptr, targets)) {
            out.havocNonConfinedRegions(F, O);
          } else {
            for (const RegionKey &rk : targets)
              out.havocRegionId(rk.regionId);
            std::optional<uint32_t> smashRid;
            if (targets.size() == 1 && targets.front().isValid() &&
                !dstPtr.mayBeNull)
              smashRid = targets.front().regionId;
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
              const Interval lenIv = out.queryInterval(MSI->getLength());
              if (offIsZero && maxObjBytes && lenIv.lo &&
                  *lenIv.lo >= *maxObjBytes) {
                Interval byteIv = out.queryInterval(MSI->getValue());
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
          }
        }
        if (!isAssume)
          applyCallEffect(*CB);
      }
      continue;
    }

    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      applyCallEffect(*CB);
      if (out.isBottom)
        return;
      if (CB->getType()->isPointerTy()) {
        out.forgetVar(&I);
        continue;
      }
      if (CB->getType()->isIntegerTy() &&
          CB->getType()->getIntegerBitWidth() <= 64)
        continue;
    }
    if (!I.getType()->isIntegerTy() && !I.getType()->isPointerTy())
      continue;

    const llvm::Value *res = &I;
    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      out.forgetVar(res);
      Interval allocIv = Interval::top();
      if (AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
        const auto ts = dl.getTypeAllocSize(AI->getAllocatedType());
        if (!ts.isScalable() &&
            ts.getFixedSize() <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          const uint64_t elemSz = ts.getFixedSize();
          if (!AI->isArrayAllocation()) {
            allocIv = Interval::point(static_cast<int64_t>(elemSz));
          } else {
            const Interval cnt = out.queryInterval(AI->getArraySize());
            if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0)
              allocIv =
                  cnt.multiply(Interval::point(static_cast<int64_t>(elemSz)));
          }
        }
      }
      uint32_t effectiveRid = 0;
      if (O) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, *AI);
        if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty())
          summaryId = ra.targets.front().regionId;
        if (summaryId) {
          const bool needRecency =
              !AI->isStaticAlloca() &&
              (ra.targets.empty() || ra.targets.front().isSummary);
          if (needRecency) {
            const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
            if (recentId != 0) {
              out.foldRecencyRegion(*summaryId, recentId);
              effectiveRid = recentId;
            } else {
              effectiveRid = *summaryId;
            }
          } else {
            effectiveRid = *summaryId;
          }
          out.havocRegionId(effectiveRid);
        }
      }
      out.setPointer(res, PointerAbstractValue::singleton(
                              effectiveRid, Interval::point(0), allocIv,
                              /*nullable=*/false));
      continue;
    }

    if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      const auto ts = dl.getTypeStoreSize(LI->getType());
      if (LI->getType()->isPointerTy()) {
        PointerAbstractValue ptrLoaded = PointerAbstractValue::top();
        if (O && !LI->isVolatile() && !ts.isScalable()) {
          std::vector<RegionKey> targets;
          if (resolveMemoryTargets(&I, LI->getPointerOperand(),
                                   ts.getFixedSize(), LI->getType(), targets) &&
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
                    if (init->kind == ConstantScalarInit::Kind::NullPointer)
                      pv = PointerAbstractValue::nullPtr();
                    else if (init->kind == ConstantScalarInit::Kind::Pointer &&
                             init->ptrTarget)
                      pv = out.resolvePointer(init->ptrTarget, O, &dl, &F);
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
        out.setPointer(res, ptrLoaded);
        if (ptrLoaded.isDefinitelyNull())
          out.assignConstant(res, 0);
        else
          out.forgetVar(res);
        continue;
      }
      if (auto value = invariantScalar(O, *LI)) {
        out.assignInterval(res, Interval::point(*value));
        continue;
      }
      if (!O || LI->isVolatile() || ts.isScalable()) {
        out.forgetVar(res);
        continue;
      }
      std::vector<RegionKey> targets;
      if (!resolveMemoryTargets(&I, LI->getPointerOperand(), ts.getFixedSize(),
                                LI->getType(), targets) ||
          targets.empty()) {
        out.forgetVar(res);
        continue;
      }
      Interval loadVal = Interval::bottom();
      bool hasFirst = false;
      for (const RegionKey &k : targets) {
        Interval v = k.isValid() ? out.regionMemory.lookup(k) : Interval::top();
        if (v.isTop() && k.isValid()) {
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
                    k.regionId, LI->getType()))
              v = Interval{arrRange->first, arrRange->second, false};
          }
        }
        loadVal = hasFirst ? loadVal.join(v) : v;
        hasFirst = true;
        if (loadVal.isTop())
          break;
      }
      if (const auto *name = singletonLoadSource(O, *LI)) {
        out.assignCopy(res, name);
        if (hasFirst && !loadVal.isTop())
          out.tightenInterval(res, loadVal);
      } else {
        out.assignInterval(res, hasFirst ? loadVal : Interval::top());
      }
      continue;
    }

    if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      const PointerAbstractValue basePtr =
          out.resolvePointer(GEP->getPointerOperand(), O, &dl, &F);
      const Interval delta = computeGepByteDelta(
          *llvm::cast<llvm::GEPOperator>(GEP), dl,
          [&](const llvm::Value *idx) { return out.queryInterval(idx); });
      if (out.isBottom || basePtr.isBottom() || delta.isBottom()) {
        out.isBottom = true;
        return;
      }
      PointerAbstractValue gepPtr =
          addPointerOffset(basePtr, delta, GEP->isInBounds());
      out.setPointer(res, gepPtr);
      if (gepPtr.isDefinitelyNull())
        out.assignConstant(res, 0);
      else
        out.forgetVar(res);
      continue;
    }

    switch (I.getOpcode()) {
    case llvm::Instruction::PHI:
      out.forgetVar(res);
      if (I.getType()->isPointerTy()) {
        const auto *Phi = llvm::cast<llvm::PHINode>(&I);
        PointerAbstractValue acc = PointerAbstractValue::bottom();
        for (unsigned pi = 0, pe = Phi->getNumIncomingValues(); pi < pe; ++pi) {
          PointerAbstractValue pv =
              out.resolvePointer(Phi->getIncomingValue(pi), O, &dl, &F);
          acc = acc.isBottom() ? pv : acc.join(pv);
        }
        out.setPointer(res, acc.isBottom() ? PointerAbstractValue::top() : acc);
      }
      break;

    case llvm::Instruction::Select: {
      const Interval cond = out.queryInterval(I.getOperand(0));
      if (I.getType()->isPointerTy()) {
        const PointerAbstractValue tp =
            out.resolvePointer(I.getOperand(1), O, &dl, &F);
        const PointerAbstractValue fp =
            out.resolvePointer(I.getOperand(2), O, &dl, &F);
        if (out.isBottom || (tp.isBottom() && fp.isBottom())) {
          out.isBottom = true;
          return;
        }
        PointerAbstractValue chosen = PointerAbstractValue::top();
        if (!cond.isBottom() && !cond.containsZero())
          chosen = tp;
        else if (cond.isPoint() && cond.lo && *cond.lo == 0)
          chosen = fp;
        else
          chosen = tp.join(fp);
        out.setPointer(res, chosen);
        if (chosen.isDefinitelyNull())
          out.assignConstant(res, 0);
        else
          out.forgetVar(res);
        break;
      }
      const Interval trueVal = out.queryInterval(I.getOperand(1));
      const Interval falseVal = out.queryInterval(I.getOperand(2));
      if (out.isBottom || (trueVal.isBottom() && falseVal.isBottom())) {
        out.isBottom = true;
        return;
      }
      if (!cond.isBottom() && !cond.containsZero()) {
        out.assignCopy(res, I.getOperand(1));
        if (!out.isBottom && !trueVal.isTop())
          out.tightenInterval(res, trueVal);
      } else if (cond.isPoint() && cond.lo && *cond.lo == 0) {
        out.assignCopy(res, I.getOperand(2));
        if (!out.isBottom && !falseVal.isTop())
          out.tightenInterval(res, falseVal);
      } else if (I.getOperand(1) == I.getOperand(2) &&
                 !llvm::isa<llvm::UndefValue>(I.getOperand(1)) &&
                 !llvm::isa<llvm::PoisonValue>(I.getOperand(1))) {
        out.assignCopy(res, I.getOperand(1));
        if (!out.isBottom && !trueVal.isTop())
          out.tightenInterval(res, trueVal);
      } else {
        out.assignInterval(res, trueVal.join(falseVal));
      }
      break;
    }

    case llvm::Instruction::ICmp: {
      const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
      const llvm::Value *lhsOp = Cmp->getOperand(0);
      const llvm::Value *rhsOp = Cmp->getOperand(1);
      Interval L = out.queryInterval(lhsOp);
      Interval R = out.queryInterval(rhsOp);
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      const unsigned opBw = lhsOp->getType()->isIntegerTy()
                                ? lhsOp->getType()->getIntegerBitWidth()
                                : 0;
      const auto pred = Cmp->getPredicate();
      Interval cmpRes{0, 1, false};

      std::optional<int64_t> upperLMinusR;
      std::optional<int64_t> upperRMinusL;
      if (lhsOp == rhsOp && !llvm::isa<llvm::UndefValue>(lhsOp) &&
          !llvm::isa<llvm::PoisonValue>(lhsOp)) {
        upperLMinusR = 0;
        upperRMinusL = 0;
      } else {
        upperLMinusR = out.queryDiffBound(lhsOp, rhsOp);
        upperRMinusL = out.queryDiffBound(rhsOp, lhsOp);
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
          if (pred == llvm::CmpInst::ICMP_SLT)
            cmpRes = relLt ? Interval::point(1)
                           : (relGe ? Interval::point(0) : cmpRes);
          else if (pred == llvm::CmpInst::ICMP_SLE)
            cmpRes = relLe ? Interval::point(1)
                           : (relGt ? Interval::point(0) : cmpRes);
          else if (pred == llvm::CmpInst::ICMP_SGT)
            cmpRes = relGt ? Interval::point(1)
                           : (relLe ? Interval::point(0) : cmpRes);
          else if (pred == llvm::CmpInst::ICMP_SGE)
            cmpRes = relGe ? Interval::point(1)
                           : (relLt ? Interval::point(0) : cmpRes);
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
            if (pred == llvm::CmpInst::ICMP_ULT)
              cmpRes = relLt ? Interval::point(1)
                             : (relGe ? Interval::point(0) : cmpRes);
            else if (pred == llvm::CmpInst::ICMP_ULE)
              cmpRes = relLe ? Interval::point(1)
                             : (relGt ? Interval::point(0) : cmpRes);
            else if (pred == llvm::CmpInst::ICMP_UGT)
              cmpRes = relGt ? Interval::point(1)
                             : (relLe ? Interval::point(0) : cmpRes);
            else if (pred == llvm::CmpInst::ICMP_UGE)
              cmpRes = relGe ? Interval::point(1)
                             : (relLt ? Interval::point(0) : cmpRes);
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
      out.assignInterval(res, cmpRes);
      break;
    }

    case llvm::Instruction::Add: {
      const unsigned bw = I.getType()->getIntegerBitWidth();
      if (bw == 0 || bw > 64) {
        out.forgetVar(res);
        break;
      }
      auto restrictValue = [&](const Interval &iv,
                               bool noSignedWrap) -> Interval {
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
        return machine_integer::transfer(
                   I, [&](const llvm::Value *v) { return out.queryInterval(v); })
            .value_or(limits);
      };
      auto fitsSignedExact = [&](const Interval &iv) -> bool {
        if (!iv.lo || !iv.hi)
          return false;
        if (bw >= 64)
          return true;
        const int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        const int64_t maxVal =
            static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        return *iv.lo >= minVal && *iv.hi <= maxVal;
      };

      const auto c0 = getConstant(I.getOperand(0));
      const auto c1 = getConstant(I.getOperand(1));
      if (c0 && c1) {
        int64_t sum;
        if (__builtin_add_overflow(*c0, *c1, &sum)) {
          out.forgetVar(res);
        } else {
          if (bw == 1) {
            sum = static_cast<int64_t>(static_cast<uint64_t>(sum) & 1);
          } else if (bw < 64 && bw > 1) {
            const uint64_t mask = (uint64_t{1} << bw) - 1;
            uint64_t u = static_cast<uint64_t>(sum) & mask;
            if (u & (uint64_t{1} << (bw - 1)))
              u |= ~mask;
            sum = static_cast<int64_t>(u);
          }
          out.assignConstant(res, sum);
        }
        break;
      }

      const Interval L = out.queryInterval(I.getOperand(0));
      const Interval R = out.queryInterval(I.getOperand(1));
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      Interval mathSum = L.add(R);
      if (!c0 && !c1) {
        auto relHi = out.querySumUpperBound(I.getOperand(0), I.getOperand(1));
        auto relLo = out.querySumLowerBound(I.getOperand(0), I.getOperand(1));
        if (relLo || relHi) {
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
        out.assignCopy(res, I.getOperand(0));
      } else if (c0 && *c0 == 0) {
        out.assignCopy(res, I.getOperand(1));
      } else if (noWrap && c1) {
        int64_t negK;
        out.assignInterval(res, ivRes);
        if (!out.isBottom && !ivRes.isPoint() &&
            !__builtin_sub_overflow(int64_t{0}, *c1, &negK)) {
          out.addDifferenceConstraint(res, I.getOperand(0), *c1);
          out.addDifferenceConstraint(I.getOperand(0), res, negK);
        }
      } else if (noWrap && c0) {
        int64_t negK;
        out.assignInterval(res, ivRes);
        if (!out.isBottom && !ivRes.isPoint() &&
            !__builtin_sub_overflow(int64_t{0}, *c0, &negK)) {
          out.addDifferenceConstraint(res, I.getOperand(1), *c0);
          out.addDifferenceConstraint(I.getOperand(1), res, negK);
        }
      } else {
        out.assignInterval(res, ivRes);
        if (noWrap && !c0 && !c1 && !out.isBottom && !ivRes.isPoint()) {
          const llvm::Value *op0 = I.getOperand(0);
          const llvm::Value *op1 = I.getOperand(1);
          if (op0 != res) {
            if (R.hi)
              out.addDifferenceConstraint(res, op0, *R.hi);
            if (R.lo) {
              int64_t negLo;
              if (!__builtin_sub_overflow(int64_t{0}, *R.lo, &negLo))
                out.addDifferenceConstraint(op0, res, negLo);
            }
          }
          if (op1 != res && op1 != op0) {
            if (L.hi)
              out.addDifferenceConstraint(res, op1, *L.hi);
            if (L.lo) {
              int64_t negLo;
              if (!__builtin_sub_overflow(int64_t{0}, *L.lo, &negLo))
                out.addDifferenceConstraint(op1, res, negLo);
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
        out.assignConstant(res, 0);
        break;
      }
      const unsigned bw = I.getType()->getIntegerBitWidth();
      if (bw == 0 || bw > 64) {
        out.forgetVar(res);
        break;
      }
      auto restrictValue = [&](const Interval &iv,
                               bool noSignedWrap) -> Interval {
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
        return machine_integer::transfer(
                   I, [&](const llvm::Value *v) { return out.queryInterval(v); })
            .value_or(limits);
      };
      auto fitsSignedExact = [&](const Interval &iv) -> bool {
        if (!iv.lo || !iv.hi)
          return false;
        if (bw >= 64)
          return true;
        const int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        const int64_t maxVal =
            static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        return *iv.lo >= minVal && *iv.hi <= maxVal;
      };

      const auto c0 = getConstant(I.getOperand(0));
      const auto c1 = getConstant(I.getOperand(1));
      if (c0 && c1) {
        int64_t diff;
        if (__builtin_sub_overflow(*c0, *c1, &diff)) {
          out.forgetVar(res);
        } else {
          if (bw == 1) {
            diff = static_cast<int64_t>(static_cast<uint64_t>(diff) & 1);
          } else if (bw < 64 && bw > 1) {
            const uint64_t mask = (uint64_t{1} << bw) - 1;
            uint64_t u = static_cast<uint64_t>(diff) & mask;
            if (u & (uint64_t{1} << (bw - 1)))
              u |= ~mask;
            diff = static_cast<int64_t>(u);
          }
          out.assignConstant(res, diff);
        }
        break;
      }

      const Interval L = out.queryInterval(I.getOperand(0));
      const Interval R = out.queryInterval(I.getOperand(1));
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      Interval mathDiff = L.subtract(R);
      if (!c0 && !c1) {
        auto relHi = out.queryDiffBound(I.getOperand(0), I.getOperand(1));
        std::optional<int64_t> relLo;
        if (auto negHi = out.queryDiffBound(I.getOperand(1), I.getOperand(0))) {
          int64_t lb;
          if (!__builtin_sub_overflow(int64_t{0}, *negHi, &lb))
            relLo = lb;
        }
        if (relLo || relHi) {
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
        out.assignCopy(res, I.getOperand(0));
      } else if (noWrap && c1) {
        int64_t negC1;
        out.assignInterval(res, ivRes);
        if (!out.isBottom && !ivRes.isPoint() &&
            !__builtin_sub_overflow(int64_t{0}, *c1, &negC1)) {
          out.addDifferenceConstraint(res, I.getOperand(0), negC1);
          out.addDifferenceConstraint(I.getOperand(0), res, *c1);
        }
      } else if (noWrap && c0) {
        out.assignInterval(res, ivRes);
        if (!out.isBottom && !ivRes.isPoint()) {
          out.addSumUpperConstraint(res, I.getOperand(1), *c0);
          out.addSumLowerConstraint(res, I.getOperand(1), *c0);
        }
      } else {
        out.assignInterval(res, ivRes);
        if (noWrap && !c0 && !c1 && !out.isBottom && !ivRes.isPoint()) {
          const llvm::Value *op0 = I.getOperand(0);
          const llvm::Value *op1 = I.getOperand(1);
          if (op0 != res) {
            if (R.lo) {
              int64_t negRLo;
              if (!__builtin_sub_overflow(int64_t{0}, *R.lo, &negRLo))
                out.addDifferenceConstraint(res, op0, negRLo);
            }
            if (R.hi)
              out.addDifferenceConstraint(op0, res, *R.hi);
          }
          if (op1 != res) {
            if (L.hi)
              out.addSumUpperConstraint(res, op1, *L.hi);
            if (L.lo)
              out.addSumLowerConstraint(res, op1, *L.lo);
          }
        }
      }
      break;
    }

    case llvm::Instruction::Trunc: {
      const llvm::Value *op0 = I.getOperand(0);
      const unsigned w = I.getType()->getIntegerBitWidth();
      if (w == 0 || w > 64) {
        out.forgetVar(res);
        break;
      }
      auto truncateToValueDomain = [&](int64_t val) -> int64_t {
        if (w == 1)
          return static_cast<int64_t>(static_cast<uint64_t>(val) & 1);
        if (w >= 64)
          return val;
        const uint64_t mask = (uint64_t{1} << w) - 1;
        uint64_t u = static_cast<uint64_t>(val) & mask;
        if (u & (uint64_t{1} << (w - 1)))
          u |= ~mask;
        return static_cast<int64_t>(u);
      };
      if (auto c = getConstant(op0)) {
        out.assignConstant(res, truncateToValueDomain(*c));
        break;
      }
      const Interval iv = out.queryInterval(op0);
      if (iv.isBottom() || out.isBottom) {
        out.isBottom = true;
        return;
      }
      if (w == 1) {
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= 1)
          out.assignCopy(res, op0);
        else if (iv.isPoint() && iv.lo)
          out.assignConstant(res, truncateToValueDomain(*iv.lo));
        else
          out.assignInterval(res, Interval{0, 1, false});
      } else if (w < 64) {
        const int64_t minSigned = -static_cast<int64_t>(uint64_t{1} << (w - 1));
        const int64_t maxSigned =
            static_cast<int64_t>((uint64_t{1} << (w - 1)) - 1);
        if (iv.lo && iv.hi && *iv.lo >= minSigned && *iv.hi <= maxSigned)
          out.assignCopy(res, op0);
        else if (iv.isPoint() && iv.lo)
          out.assignConstant(res, truncateToValueDomain(*iv.lo));
        else
          out.assignInterval(res, Interval{minSigned, maxSigned, false});
      } else {
        out.assignCopy(res, op0);
      }
      break;
    }

    case llvm::Instruction::ZExt: {
      const llvm::Value *op0 = I.getOperand(0);
      if (!op0->getType()->isIntegerTy() ||
          op0->getType()->getIntegerBitWidth() > 64 ||
          I.getType()->getIntegerBitWidth() > 64) {
        out.forgetVar(res);
        break;
      }
      const unsigned wIn = op0->getType()->getIntegerBitWidth();
      if (auto c = getConstant(op0)) {
        if (wIn < 64) {
          const uint64_t mask = (uint64_t{1} << wIn) - 1;
          out.assignConstant(
              res, static_cast<int64_t>(static_cast<uint64_t>(*c) & mask));
        } else {
          out.assignConstant(res, *c);
        }
        break;
      }
      if (wIn < 64) {
        const int64_t maxIn = static_cast<int64_t>((uint64_t{1} << wIn) - 1);
        const Interval iv = out.queryInterval(op0);
        if (iv.isBottom() || out.isBottom) {
          out.isBottom = true;
          return;
        }
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= maxIn) {
          out.assignCopy(res, op0);
        } else if (iv.isPoint() && iv.lo) {
          const uint64_t mask = (uint64_t{1} << wIn) - 1;
          out.assignConstant(
              res, static_cast<int64_t>(static_cast<uint64_t>(*iv.lo) & mask));
        } else {
          out.assignInterval(res, Interval{0, maxIn, false});
        }
      } else {
        out.forgetVar(res);
      }
      break;
    }

    case llvm::Instruction::SExt: {
      const llvm::Value *op0 = I.getOperand(0);
      if (!op0->getType()->isIntegerTy() || !I.getType()->isIntegerTy() ||
          op0->getType()->getIntegerBitWidth() > 64 ||
          I.getType()->getIntegerBitWidth() > 64) {
        out.forgetVar(res);
        break;
      }
      const unsigned wIn = op0->getType()->getIntegerBitWidth();
      auto signExtendFrom = [&](int64_t val) -> int64_t {
        if (wIn >= 64)
          return val;
        const uint64_t mask = (uint64_t{1} << wIn) - 1;
        uint64_t u = static_cast<uint64_t>(val) & mask;
        if (u & (uint64_t{1} << (wIn - 1)))
          u |= ~mask;
        return static_cast<int64_t>(u);
      };
      if (auto c = getConstant(op0)) {
        out.assignConstant(res, signExtendFrom(*c));
        break;
      }
      const Interval iv = out.queryInterval(op0);
      if (iv.isBottom() || out.isBottom) {
        out.isBottom = true;
        return;
      }
      if (wIn == 1) {
        if (iv.isPoint() && iv.lo)
          out.assignConstant(res, signExtendFrom(*iv.lo));
        else
          out.assignInterval(res, Interval{-1, 0, false});
      } else if (wIn < 64) {
        const int64_t minSigned =
            -static_cast<int64_t>(uint64_t{1} << (wIn - 1));
        const int64_t maxSigned =
            static_cast<int64_t>((uint64_t{1} << (wIn - 1)) - 1);
        if (iv.isPoint() && iv.lo)
          out.assignConstant(res, signExtendFrom(*iv.lo));
        else if (iv.lo && iv.hi && *iv.lo >= minSigned && *iv.hi <= maxSigned)
          out.assignCopy(res, op0);
        else
          out.assignInterval(res, Interval{minSigned, maxSigned, false});
      } else {
        out.assignCopy(res, op0);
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
          const PointerAbstractValue pv = out.resolvePointer(op0, O, &dl, &F);
          out.setPointer(res, pv);
          if (pv.isDefinitelyNull())
            out.assignConstant(res, 0);
          else
            out.forgetVar(res);
        } else {
          out.pointers = out.pointers.erase(res);
          out.forgetVar(res);
        }
        break;
      }
      if (auto c = getConstant(op0))
        out.assignConstant(res, *c);
      else if (op0->getType()->isIntegerTy() && I.getType()->isIntegerTy() &&
               op0->getType()->getIntegerBitWidth() <= 64 &&
               I.getType()->getIntegerBitWidth() <= 64)
        out.assignCopy(res, op0);
      else
        out.forgetVar(res);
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
              I, [&](const llvm::Value *v) { return out.queryInterval(v); })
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
        out.assignCopy(res, src);
        if (!out.isBottom && !ivRes.isTop())
          out.tightenInterval(res, ivRes);
      };
      auto assignNonWrappingNeg = [&](const llvm::Value *src, bool allowNsw) {
        if (bw <= 1 || bw > 64 || src == res) {
          out.assignInterval(res, ivRes);
          return;
        }
        const Interval srcIv = out.queryInterval(src);
        if (out.isBottom)
          return;
        const int64_t minSigned =
            (bw >= 64) ? std::numeric_limits<int64_t>::min()
                       : -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        const bool noWrap = (allowNsw && I.hasNoSignedWrap()) ||
                            (srcIv.lo && *srcIv.lo > minSigned);
        out.assignInterval(res, ivRes);
        if (noWrap && !out.isBottom && !ivRes.isPoint()) {
          out.addSumUpperConstraint(res, src, 0);
          out.addSumLowerConstraint(res, src, 0);
        }
      };
      auto assignNonWrappingDouble = [&](const llvm::Value *src) {
        if (bw <= 1 || bw > 64 || src == res) {
          out.assignInterval(res, ivRes);
          return;
        }
        const Interval srcIv = out.queryInterval(src);
        if (out.isBottom)
          return;
        const Interval doubled = srcIv.add(srcIv);
        const Interval limits = machine_integer::range(bw);
        const bool noWrap =
            I.hasNoSignedWrap() ||
            (doubled.lo && doubled.hi && limits.lo && limits.hi &&
             *doubled.lo >= *limits.lo && *doubled.hi <= *limits.hi);
        out.assignInterval(res, ivRes);
        if (noWrap && !out.isBottom && !ivRes.isPoint()) {
          if (srcIv.hi)
            out.addDifferenceConstraint(res, src, *srcIv.hi);
          if (srcIv.lo) {
            int64_t negLo;
            if (!__builtin_sub_overflow(int64_t{0}, *srcIv.lo, &negLo))
              out.addDifferenceConstraint(src, res, negLo);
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
          assignNonWrappingNeg(op0, true);
          handled = true;
        } else if (bw > 1 && c0 && *c0 == -1) {
          assignNonWrappingNeg(op1, true);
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
          assignNonWrappingNeg(op0, false);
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
        if ((c1 && *c1 == 0) || isNonPoisonSameOp()) {
          copyWithTighten(op0);
          handled = true;
        } else if (c0 && *c0 == 0) {
          copyWithTighten(op1);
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
          out.assignConstant(res, 0);
          handled = true;
        }
        break;
      case llvm::Instruction::And:
        if (isAllOnesConst(op1) || isNonPoisonSameOp()) {
          copyWithTighten(op0);
          handled = true;
        } else if (isAllOnesConst(op0)) {
          copyWithTighten(op1);
          handled = true;
        }
        break;
      default:
        break;
      }
      if (!handled)
        out.assignInterval(res, ivRes);
      break;
    }

    case llvm::Instruction::PtrToInt:
      out.forgetVar(res);
      break;

    case llvm::Instruction::IntToPtr: {
      const Interval iv = out.queryInterval(I.getOperand(0));
      if (iv.isPoint() && iv.lo && *iv.lo == 0) {
        out.setPointer(res, PointerAbstractValue::nullPtr());
        out.assignConstant(res, 0);
      } else {
        PointerAbstractValue pv = PointerAbstractValue::top();
        if (!iv.isBottom() && !iv.containsZero())
          pv.mayBeNull = false;
        out.setPointer(res, pv);
        out.forgetVar(res);
      }
      break;
    }

    default:
      out.forgetVar(res);
      if (I.getType()->isPointerTy())
        out.pointers = out.pointers.erase(res);
      break;
    }
  }
}

void applyBlockWiseHavocInto(WorkingPackedOctagon &out, llvm::BasicBlock *bb,
                             const llvm::Instruction *segmentStart,
                             const llvm::Instruction *stopBefore,
                             const HeapRegionOracle *O) {
  if (out.isBottom || !bb || !bb->getParent() || !bb->getParent()->getParent())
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
    for (const RegionKey &rk : expanded)
      out.zeroInitRegions.erase(rk.regionId);
  };
  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    if (needsConservativeMemoryHavoc(I, O != nullptr))
      out.havocAllMemory();
    if (O) {
      if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
        if (ts.isScalable()) {
          out.havocNonConfinedRegions(F, O);
        } else {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(),
              SI->getValueOperand()->getType());
          if (ra.kind == AccessResolutionKind::ExactTargets)
            havocWithRecent(ra.targets);
          else if (ra.kind == AccessResolutionKind::Unknown)
            out.havocNonConfinedRegions(F, O);
        }
      } else if (llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          const uint32_t rid = ra.targets.front().regionId;
          out.havocRegionId(rid);
          if (auto rId = O->findRecentRegion(rid))
            out.havocRegionId(*rId);
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory)
          out.havocNonConfinedRegions(F, O);
        else if (!eff.modifiedRegions.empty())
          havocWithRecent(eff.modifiedRegions);
      }
    }
    if (I.getType()->isVoidTy())
      continue;
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      out.forgetVar(&I);
      if (I.getType()->isPointerTy())
        out.pointers = out.pointers.erase(&I);
    }
  }
}

//===----------------------------------------------------------------------===//
// Interprocedural Call / Return Projection
//===----------------------------------------------------------------------===//

PackedOctagonState
projectCallState(const Transition &t, const PackedOctagonState &callerState,
                 const HeapRegionOracle *oracle, const llvm::DataLayout *dl,
                 std::size_t maxPackSize) {
  if (callerState.isBottom() || callerState.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  if (!t.call || !t.callee)
    return callerState;

  WorkingPackedOctagon projected(PackedOctagonState(false), maxPackSize);
  const RegionCallFrame frame(oracle, t);
  const llvm::Function *caller =
      t.source ? t.source->getParent() : (t.call ? t.call->getFunction() : nullptr);

  auto isLocalToEither = [&](const llvm::Value *v) {
    return isFunctionLocalValue(caller, v) ||
           isFunctionLocalValue(t.callee, v);
  };

  // Preserve non-local unary intervals and non-local pointers.
  callerState.packs().forEachUnary(
      [&](const llvm::Value *v, const Interval &iv) {
        if (!isLocalToEither(v) && !iv.isTop())
          projected.packMap.setUnary(v, iv);
      });
  callerState.pointers().forEach(
      [&](const llvm::Value *v, const PointerAbstractValue &pv) {
        if (!isLocalToEither(v) && !pv.isTop())
          projected.pointers = projected.pointers.set(v, frame.toCallee(pv));
      });

  // Preserve non-local memory (filtering caller-private & callee-local allocas).
  frame.project(callerState.regionMemory(), projected.regionMemory);
  frame.project(callerState.pointerRegionMemory(),
                projected.pointerRegionMemory);
  frame.projectZeros(callerState.zeroInitRegions(), projected.zeroInitRegions);

  // Bind formal parameters, preserving BOTH unary bounds AND pairwise
  // octagonal relations (±arg_i ± arg_j <= c) plus duplicate actuals foo(x, x)!
  struct FormalBinding {
    const llvm::Value *formal;
    const llvm::Value *actual;
    std::optional<PackId> callerPackId;
  };
  std::vector<FormalBinding> scalarBindings;
  unsigned actualIndex = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIndex >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(actualIndex);
    if (formal.getType()->isPointerTy()) {
      PointerAbstractValue pv = resolvePointerGeneric(
          actual, oracle, dl, caller,
          [&](const llvm::Value *k) { return callerState.getPointer(k); },
          [&](const llvm::Value *v) {
            return PackedOctagonDomain::queryInterval(callerState, v);
          });
      projected.setPointer(&formal, frame.toCallee(pv));
      if (pv.isDefinitelyNull())
        projected.assignConstant(&formal, 0);
    } else {
      const Interval argIv =
          PackedOctagonDomain::queryInterval(callerState, actual);
      if (argIv.isBottom())
        return PackedOctagonState(true);
      if (!argIv.isTop())
        projected.assignInterval(&formal, argIv);
      if (actual && !llvm::isa<llvm::Constant>(actual)) {
        scalarBindings.push_back(FormalBinding{
            &formal, actual, callerState.packs().findPackId(actual)});
      }
    }
    ++actualIndex;
  }

  // Propagate all pairwise relations among formals whose actuals are identical
  // or belong to the same relational pack in `callerState`!
  for (std::size_t i = 0; i < scalarBindings.size(); ++i) {
    for (std::size_t j = i + 1; j < scalarBindings.size(); ++j) {
      const auto &bi = scalarBindings[i];
      const auto &bj = scalarBindings[j];
      if (bi.actual == bj.actual) {
        projected.addDifferenceConstraint(bi.formal, bj.formal, 0);
        projected.addDifferenceConstraint(bj.formal, bi.formal, 0);
        continue;
      }
      if (bi.callerPackId && bj.callerPackId &&
          *bi.callerPackId == *bj.callerPackId) {
        auto callerPack = callerState.packs().getPack(*bi.callerPackId);
        if (!callerPack)
          continue;
        auto idxI = callerPack->findIndex(bi.actual);
        auto idxJ = callerPack->findIndex(bj.actual);
        if (!idxI || !idxJ)
          continue;
        const OctagonMatrix &cm = callerPack->closedMatrix();
        if (cm.hasNegativeSelfLoop())
          return PackedOctagonState(true);
        auto pair = projected.ensureSamePack(bi.formal, bj.formal);
        if (!pair)
          continue;
        OctagonPack *dstPack = projected.getMutablePack(pair->id);
        for (int s1 = 0; s1 < 2; ++s1) {
          for (int s2 = 0; s2 < 2; ++s2) {
            if (auto b1 = cm.get(2 * (*idxI) + s1, 2 * (*idxJ) + s2))
              dstPack->matrix.setMin(2 * pair->idxA + s1, 2 * pair->idxB + s2,
                                     *b1);
            if (auto b2 = cm.get(2 * (*idxJ) + s1, 2 * (*idxI) + s2))
              dstPack->matrix.setMin(2 * pair->idxB + s1, 2 * pair->idxA + s2,
                                     *b2);
          }
        }
        dstPack->invalidateClosureCache();
      }
    }
  }

  return std::move(projected).toState(/*closeAndCheck=*/true);
}

Interval returnedInterval(const llvm::Function &callee,
                          const PackedOctagonState &calleeSummary) {
  if (!callee.empty()) {
    const llvm::Value *retSlot = &callee.getEntryBlock();
    if (calleeSummary.packs().containsPackedVar(retSlot) ||
        calleeSummary.packs().containsUnary(retSlot))
      return PackedOctagonDomain::queryInterval(calleeSummary, retSlot);
  }
  Interval result = Interval::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const Interval value =
        PackedOctagonDomain::queryInterval(calleeSummary, ret->getReturnValue());
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : Interval::top();
}

PointerAbstractValue returnedPointer(const llvm::Function &callee,
                                     const PackedOctagonState &calleeSummary,
                                     const HeapRegionOracle *oracle,
                                     const llvm::DataLayout *dl) {
  auto resolveInSummary = [&](const llvm::Value *v) {
    return resolvePointerGeneric(
        v, oracle, dl, &callee,
        [&](const llvm::Value *k) { return calleeSummary.getPointer(k); },
        [&](const llvm::Value *x) {
          return PackedOctagonDomain::queryInterval(calleeSummary, x);
        });
  };
  if (!callee.empty()) {
    const llvm::Value *retSlot = &callee.getEntryBlock();
    if (calleeSummary.pointers().contains(retSlot))
      return resolveInSummary(retSlot);
  }
  PointerAbstractValue result = PointerAbstractValue::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const PointerAbstractValue value = resolveInSummary(ret->getReturnValue());
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : PointerAbstractValue::top();
}

PackedOctagonState
mergeReturnState(const Transition &t, const PackedOctagonState &callerState,
                 const PackedOctagonState &calleeSummary,
                 const HeapRegionOracle *oracle, const llvm::DataLayout *dl,
                 std::size_t maxPackSize) {
  if (callerState.isBottom() || callerState.hasAnyNegativeSelfLoop() ||
      calleeSummary.isBottom() || calleeSummary.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);

  WorkingPackedOctagon out(callerState, maxPackSize);
  const RegionCallFrame frame(oracle, t);
  const llvm::Function *callee = t.callee;

  // Import non-local scalars & pointers from callee summary.
  for (const llvm::Value *v : calleeSummary.packs().trackedVariables()) {
    if (!isFunctionLocalValue(callee, v))
      out.assignInterval(v, PackedOctagonDomain::queryInterval(calleeSummary, v));
  }
  calleeSummary.pointers().forEach(
      [&](const llvm::Value *v, const PointerAbstractValue &pv) {
        if (!isFunctionLocalValue(callee, v))
          out.setPointer(v, frame.toCaller(pv));
      });

  // Preserve caller-private and unmodified (framed) memory regions across calls.
  frame.merge(callerState.regionMemory(), calleeSummary.regionMemory(),
              out.regionMemory);
  frame.merge(callerState.pointerRegionMemory(), calleeSummary.pointerRegionMemory(),
              out.pointerRegionMemory);
  frame.mergeZeros(callerState.zeroInitRegions(), calleeSummary.zeroInitRegions(),
                   out.zeroInitRegions);

  // Generation tokens live in the same namespace as the cells they
  // invalidate. Rebase them before widening aliases held by the caller.
  std::set<uint32_t> calleeFolded;
  for (uint32_t id : calleeSummary.foldedRecentRegions()) {
    if (auto actual = frame.callerId(id))
      calleeFolded.insert(*actual);
  }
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
        PackedOctagonState::PointerMap nextPtrs;
        out.pointers.forEach(
            [&](const llvm::Value *k, const PointerAbstractValue &v) {
              PointerAbstractValue copy = v;
              for (const auto &fp : foldPairs)
                copy.includeRegionId(fp.first, fp.second);
              if (!copy.isTop())
                nextPtrs = nextPtrs.set(k, std::move(copy));
            });
        out.pointers = std::move(nextPtrs);
        out.pointerRegionMemory.transformValues(
            [&](PointerAbstractValue &pv) {
              for (const auto &fp : foldPairs)
                pv.includeRegionId(fp.first, fp.second);
            });
      }
    }
  }

  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    if (t.call->getType()->isPointerTy()) {
      const PointerAbstractValue rp =
          frame.toCaller(returnedPointer(*callee, calleeSummary, oracle, dl));
      out.setPointer(t.call, rp);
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
// PackedOctagonDomain Public Methods
//===----------------------------------------------------------------------===//

const HeapRegionOracle *
PackedOctagonDomain::resolveOracle(const llvm::Module *M) const {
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

PackedOctagonState
PackedOctagonDomain::applyBlockTransfer(llvm::BasicBlock *bb,
                                        const PackedOctagonState &in) const {
  return applyBlockTransfer(bb, in, nullptr, nullptr);
}

PackedOctagonState PackedOctagonDomain::applyBlockTransfer(
    llvm::BasicBlock *bb, const PackedOctagonState &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  WorkingPackedOctagon out(in, maxPackSize_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  applyBlockTransferInto(out, bb, segmentStart, stopBefore, resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/true);
}

PackedOctagonState
PackedOctagonDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                         const PackedOctagonState &in) const {
  return applyBlockWiseHavoc(bb, in, nullptr, nullptr);
}

PackedOctagonState PackedOctagonDomain::applyBlockWiseHavoc(
    llvm::BasicBlock *bb, const PackedOctagonState &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  WorkingPackedOctagon out(in, maxPackSize_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  applyBlockWiseHavocInto(out, bb, segmentStart, stopBefore, resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/false);
}

PackedOctagonState
PackedOctagonDomain::post(const Transition &t,
                          const PackedOctagonState &in) const {
  if (in.isBottom() || in.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  if (t.kind == TransitionKind::Marker ||
      t.kind == TransitionKind::EnterCall ||
      t.kind == TransitionKind::ReturnSummary)
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;

  WorkingPackedOctagon out(in, maxPackSize_);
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

PackedOctagonState PackedOctagonDomain::backwardPost(
    const Transition &t, const PackedOctagonState &preInvariant,
    const PackedOctagonState &postState) const {
  return BackwardTransfer<PackedOctagonDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

PackedOctagonState
PackedOctagonDomain::postCall(const Transition &t,
                              const PackedOctagonState &callerState) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return projectCallState(t, callerState, O, dl, maxPackSize_);
}

PackedOctagonState
PackedOctagonDomain::postReturn(const Transition &t,
                                const PackedOctagonState &callerState,
                                const PackedOctagonState &calleeSummary) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return mergeReturnState(t, callerState, calleeSummary, O, dl, maxPackSize_);
}

PackedOctagonState
PackedOctagonDomain::assumeCondition(const PackedOctagonState &in,
                                     const llvm::Value *condition,
                                     bool truthy) const {
  if (in.isBottom() || in.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  WorkingPackedOctagon out(in, maxPackSize_);
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  refineForConditionInto(out, condition, truthy, O, dl);
  return std::move(out).toState(/*closeAndCheck=*/true);
}

Interval PackedOctagonDomain::queryInterval(const PackedOctagonState &state,
                                            const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (auto c = getConstant(v))
    return Interval::point(*c);
  if (state.isBottom() || state.hasAnyNegativeSelfLoop())
    return Interval::bottom();
  return queryStateVarInterval(state, v);
}

Interval PackedOctagonDomain::queryIntervalUnchecked(
    const PackedOctagonState &state, const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (auto c = getConstant(v))
    return Interval::point(*c);
  if (state.isBottom())
    return Interval::bottom();
  return queryStateVarInterval(state, v);
}

PointerAbstractValue
PackedOctagonDomain::queryPointer(const PackedOctagonState &state,
                                  const llvm::Value *v,
                                  const HeapRegionOracle *oracle) {
  if (state.isBottom() || state.hasAnyNegativeSelfLoop())
    return PointerAbstractValue::bottom();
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
  PointerAbstractValue pv = resolvePointerGeneric(
      v, oracle, dl, F,
      [&](const llvm::Value *k) { return state.getPointer(k); },
      [&](const llvm::Value *x) { return queryInterval(state, x); });
  if (pv.isBottom() || !v || !v->getType()->isPointerTy())
    return pv;
  const Interval ptrIv = queryStateVarInterval(state, v);
  if (ptrIv.isBottom())
    return PointerAbstractValue::bottom();
  if (ptrIv.isPoint() && ptrIv.lo && *ptrIv.lo == 0) {
    if (pv.isDefinitelyNonNull())
      return PointerAbstractValue::bottom();
    return PointerAbstractValue::nullPtr();
  }
  if (!ptrIv.containsZero())
    pv.mayBeNull = false;
  return pv;
}

Interval PackedOctagonDomain::queryPtrRemainingBytes(
    const PackedOctagonState &state, const llvm::Value *v,
    const HeapRegionOracle *oracle) {
  if (state.isBottom() || state.hasAnyNegativeSelfLoop())
    return Interval::bottom();
  const PointerAbstractValue pv = queryPointer(state, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

std::optional<int64_t>
PackedOctagonDomain::queryDiffBound(const PackedOctagonState &state,
                                    const llvm::Value *v1,
                                    const llvm::Value *v2) {
  if (!v1 || !v2 || state.isBottom() || state.hasAnyNegativeSelfLoop())
    return std::nullopt;
  if (v1 == v2)
    return int64_t{0};
  auto id1 = state.packs().findPackId(v1);
  auto id2 = state.packs().findPackId(v2);
  if (id1 && id2 && *id1 == *id2) {
    if (auto p = state.packs().getPack(*id1))
      return p->queryDiffBound(v1, v2);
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

void PackedOctagonDomain::refineInterval(PackedOctagonState &state,
                                         const llvm::Value *v,
                                         const Interval &iv) {
  if (!v || llvm::isa<llvm::Constant>(v) || iv.isTop() || state.isBottom())
    return;
  if (iv.isBottom() || state.hasAnyNegativeSelfLoop()) {
    state = PackedOctagonState(true);
    return;
  }
  if (auto idOpt = state.packs().findPackId(v)) {
    auto packPtr = state.packs().getPack(*idOpt);
    if (!packPtr)
      return;
    auto it = packPtr->varToIndex.find(v);
    if (it == packPtr->varToIndex.end())
      return;
    OctagonPack updated;
    if (packPtr->isClosed) {
      updated = *packPtr;
    } else {
      updated.varToIndex = packPtr->varToIndex;
      updated.indexToVar = packPtr->indexToVar;
      updated.matrix = packPtr->closedMatrix();
      updated.isClosed = true;
    }
    bool bottom = updated.matrix.hasNegativeSelfLoop();
    if (!bottom)
      tightenMatrixVarInterval(updated.matrix, updated.isClosed, it->second,
                               iv, bottom);
    if (bottom || updated.matrix.hasNegativeSelfLoop()) {
      state = PackedOctagonState(true);
      return;
    }
    updated.clearClosureCache();
    updated.negLoopCache_.store(0, std::memory_order_relaxed);
    state.packs().setPack(*idOpt, std::move(updated));
    return;
  }
  Interval cur = Interval::top();
  if (const Interval *u = state.packs().findUnary(v))
    cur = *u;
  Interval next = cur.intersect(iv);
  if (next.isBottom()) {
    state = PackedOctagonState(true);
    return;
  }
  if (!next.isTop() && !(next == cur))
    state.packs().setUnary(v, next);
}

void PackedOctagonDomain::forgetScalar(PackedOctagonState &state,
                                       const llvm::Value *v) {
  if (!v || state.isBottom())
    return;
  if (state.hasAnyNegativeSelfLoop()) {
    state = PackedOctagonState(true);
    return;
  }
  if (!state.packs().containsPackedVar(v)) {
    state.packs().eraseUnary(v);
    return;
  }
  WorkingPackedOctagon work(state);
  if (work.isBottom) {
    state = PackedOctagonState(true);
    return;
  }
  work.forgetVar(v);
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void PackedOctagonDomain::renameScalars(
    PackedOctagonState &state,
    const std::map<const llvm::Value *, const llvm::Value *> &renaming) {
  if (renaming.empty() || state.isBottom())
    return;
  if (state.hasAnyNegativeSelfLoop()) {
    state = PackedOctagonState(true);
    return;
  }
  bool touchesPacked = false;
  bool touchesUnary = false;
  for (const auto &entry : renaming) {
    if (state.packs().containsPackedVar(entry.first))
      touchesPacked = true;
    else if (state.packs().containsUnary(entry.first))
      touchesUnary = true;
    if (!renaming.count(entry.second)) {
      if (state.packs().containsPackedVar(entry.second))
        touchesPacked = true;
      else if (state.packs().containsUnary(entry.second))
        touchesUnary = true;
    }
    if (touchesPacked)
      break;
  }
  if (!touchesPacked) {
    if (!touchesUnary)
      return;
    std::vector<std::pair<const llvm::Value *, Interval>> saved;
    saved.reserve(renaming.size());
    for (const auto &entry : renaming) {
      if (const Interval *iv = state.packs().findUnary(entry.first)) {
        if (!iv->isTop())
          saved.emplace_back(entry.second, *iv);
      }
    }
    for (const auto &entry : renaming) {
      if (!renaming.count(entry.second))
        state.packs().eraseUnary(entry.second);
      state.packs().eraseUnary(entry.first);
    }
    for (const auto &item : saved)
      state.packs().setUnary(item.first, item.second);
    return;
  }
  WorkingPackedOctagon work(state);
  if (work.isBottom) {
    state = PackedOctagonState(true);
    return;
  }
  for (const auto &entry : renaming) {
    if (!renaming.count(entry.second))
      work.forgetVar(entry.second);
  }
  PackedOctagonState cleaned = std::move(work).toState(/*closeAndCheck=*/true);
  if (cleaned.isBottom()) {
    state = PackedOctagonState(true);
    return;
  }

  auto mapVar = [&](const llvm::Value *v) -> const llvm::Value * {
    auto it = renaming.find(v);
    return it != renaming.end() ? it->second : v;
  };

  PackedOctagonState::PackMap nextPacks;
  cleaned.packs().forEachUnary([&](const llvm::Value *v, const Interval &iv) {
    if (!iv.isTop())
      nextPacks.setUnary(mapVar(v), iv);
  });
  cleaned.packs().forEachPack(
      [&](PackedOctagonState::PackId,
          const PackedOctagonState::PackMap::PackEntry &e) {
        if (!e.domain || !e.vars || e.vars->empty())
          return;
        bool touchesPack = false;
        for (const llvm::Value *v : *e.vars) {
          if (renaming.count(v) != 0) {
            touchesPack = true;
            break;
          }
        }
        if (!touchesPack) {
          nextPacks.createPack(*e.vars, e.domain);
          return;
        }
        OctagonPack renamedPack(*e.domain);
        std::vector<const llvm::Value *> newVars;
        newVars.reserve(renamedPack.indexToVar.size());
        renamedPack.varToIndex.clear();
        for (std::size_t i = 0; i < renamedPack.indexToVar.size(); ++i) {
          if (!renamedPack.indexToVar[i])
            continue;
          const llvm::Value *nv = mapVar(renamedPack.indexToVar[i]);
          renamedPack.indexToVar[i] = nv;
          renamedPack.varToIndex[nv] = i;
          newVars.push_back(nv);
        }
        if (!newVars.empty())
          nextPacks.createPack(std::move(newVars), std::move(renamedPack));
      });
  state.packs() = std::move(nextPacks);
}

void PackedOctagonDomain::addConstraints(
    PackedOctagonState &state,
    const std::vector<LinearConstraint> &constraints,
    std::size_t maxPackSize) {
  WorkingPackedOctagon work(state, std::max<std::size_t>(2, maxPackSize));
  if (work.isBottom) {
    state = PackedOctagonState(true);
    return;
  }
  for (const auto &constraint : constraints) {
    if (constraint.relation == LinearRelation::NotEqual) {
      if (constraint.expression.terms.size() == 2) {
        auto a = constraint.expression.terms.begin();
        auto b = std::next(a);
        if (abs(a->second) == 1 && abs(b->second) == 1 &&
            constraint.expression.constant.fitsInt64()) {
          auto idA = work.packMap.findPackId(a->first);
          auto idB = work.packMap.findPackId(b->first);
          if (idA && idB && *idA == *idB) {
            work.ensurePackClosed(*idA);
            if (work.isBottom)
              break;
            OctagonPack *p = work.getMutablePack(*idA);
            const std::size_t ai = p->varToIndex.lookup(a->first);
            const std::size_t bi = p->varToIndex.lookup(b->first);
            const int sA = a->second > 0 ? 1 : -1;
            const int sB = b->second > 0 ? 1 : -1;
            const std::size_t row = 2 * ai + (sA > 0 ? 1 : 0);
            const std::size_t col = 2 * bi + (sB > 0 ? 0 : 1);
            const int64_t c = constraint.expression.constant.int64();
            int64_t negC;
            if (!__builtin_sub_overflow(int64_t{0}, c, &negC)) {
              auto upFwd = p->matrix.get(row, col);
              auto upRev = p->matrix.get(col, row);
              const bool leZero = upFwd && *upFwd <= negC;
              const bool geZero = upRev && *upRev <= c;
              if (leZero && geZero) {
                work.isBottom = true;
                break;
              }
              if (leZero && negC > std::numeric_limits<int64_t>::min())
                work.tightenPackEdge(*idA, row, col, negC - 1);
              else if (geZero && c > std::numeric_limits<int64_t>::min())
                work.tightenPackEdge(*idA, col, row, c - 1);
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
        [&](const llvm::Value *v) { return work.queryInterval(v); },
        [&](const llvm::Value *v, const Interval &iv) {
          work.tightenInterval(v, iv);
          if (auto id = work.packMap.findPackId(v))
            work.ensurePackClosed(*id);
          return !work.isBottom;
        });
    if (!feasible)
      work.isBottom = true;
  }
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void PackedOctagonDomain::assignLinear(
    PackedOctagonState &state, const llvm::Value *destination,
    const LinearExpression &inputExpression, std::size_t maxPackSize) {
  WorkingPackedOctagon work(state, std::max<std::size_t>(2, maxPackSize));
  if (work.isBottom) {
    state = PackedOctagonState(true);
    return;
  }
  const unsigned width = destination->getType()->getIntegerBitWidth();
  const auto expression = normalizeMachineExpression(inputExpression, width);
  auto query = [&](const llvm::Value *v) { return work.queryInterval(v); };
  const auto bounds = evaluateLinearBounds(expression, query, true);
  if (bounds.bottom) {
    state = PackedOctagonState(true);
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
      work.assignAffine(destination, source, sign, affineOffset.int64());
      if (!work.isBottom)
        work.tightenInterval(destination, image);
      state = std::move(work).toState(/*closeAndCheck=*/true);
      return;
    }
  }

  // Crab-style `oct_csts_of_assign` for multi-variable / non-unit linear
  // expressions when proven non-wrapping (or uniformly wrapped).
  if (width > 1 && width <= 64 && !expression.terms.empty() &&
      !image.isPoint()) {
    if (const auto adjustment = uniformWrapAdjustment(bounds, width)) {
      const Integer effConst = expression.constant + *adjustment;
      const bool selfRef = expression.terms.count(destination) != 0 &&
                           expression.terms.at(destination) != 0;
      if (!selfRef) {
        work.assignInterval(destination, image);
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
        state = std::move(work).toState(/*closeAndCheck=*/true);
        return;
      }
      // Self-referencing general assignment: stage old destination into a
      // temporary pack key before assigning destination.
      char oldDstToken = 0;
      const llvm::Value *oldDstKey =
          reinterpret_cast<const llvm::Value *>(&oldDstToken);
      const Interval oldDstIv = work.queryInterval(destination);
      work.assignCopy(oldDstKey, destination);
      work.assignInterval(destination, image);
      if (!work.isBottom) {
        std::vector<PackedLinearTerm> fwdTerms;
        fwdTerms.reserve(expression.terms.size() + 1);
        for (const auto &kv : expression.terms) {
          if (kv.second == 0)
            continue;
          if (kv.first == destination)
            fwdTerms.push_back(PackedLinearTerm{oldDstKey, kv.second, oldDstIv});
          else
            fwdTerms.push_back(PackedLinearTerm{kv.first, kv.second,
                                                work.queryInterval(kv.first)});
        }
        fwdTerms.push_back(PackedLinearTerm{destination, -1, image});
        extractOctagonalFromLinearLeq(work, fwdTerms, effConst);
        if (!work.isBottom) {
          std::vector<PackedLinearTerm> revTerms = fwdTerms;
          for (auto &t : revTerms)
            t.coeff = -t.coeff;
          extractOctagonalFromLinearLeq(work, revTerms, -effConst);
        }
      }
      work.forgetVar(oldDstKey);
      state = std::move(work).toState(/*closeAndCheck=*/true);
      return;
    }
  }

  work.assignInterval(destination, image);
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void PackedOctagonDomain::preimageAffine(PackedOctagonState &post,
                                         const llvm::Value *destination,
                                         const llvm::Value *source, int sign,
                                         int64_t offset,
                                         std::size_t maxPackSize) {
  if (!destination || !source || (sign != 1 && sign != -1))
    return;
  WorkingPackedOctagon work(post, std::max<std::size_t>(2, maxPackSize));
  if (work.isBottom) {
    post = PackedOctagonState(true);
    return;
  }
  auto substitutePackMatrix = [&](OctagonPack &pack, std::size_t dstIdx,
                                  std::size_t srcIdx) {
    const OctagonMatrix before = pack.matrix;
    pack.matrix.relaxVarInPlace(dstIdx);
    for (std::size_t i = 0; i < before.dim(); ++i) {
      for (std::size_t j = 0; j < before.dim(); ++j) {
        const bool substituteI = i / 2 == dstIdx;
        const bool substituteJ = j / 2 == dstIdx;
        if (!substituteI && !substituteJ)
          continue;
        auto bound = before.get(i, j);
        if (!bound)
          continue;
        const std::size_t mappedI =
            substituteI ? 2 * srcIdx + ((i & 1) ^ (sign < 0)) : i;
        const std::size_t mappedJ =
            substituteJ ? 2 * srcIdx + ((j & 1) ^ (sign < 0)) : j;
        const __int128 deltaI =
            substituteI ? ((i & 1) ? -static_cast<__int128>(offset) : offset)
                        : 0;
        const __int128 deltaJ =
            substituteJ ? ((j & 1) ? -static_cast<__int128>(offset) : offset)
                        : 0;
        const __int128 value = static_cast<__int128>(*bound) + deltaI - deltaJ;
        if (value > INT64_MAX)
          continue;
        pack.matrix.setMin(mappedI, mappedJ,
                           value < INT64_MIN ? INT64_MIN
                                             : static_cast<int64_t>(value));
      }
    }
    pack.invalidateClosureCache();
  };

  auto dstPackId = work.packMap.findPackId(destination);
  if (!dstPackId) {
    const Interval *u = work.packMap.findUnary(destination);
    if (!u)
      return;
    const Interval dstIv = *u;
    work.forgetVar(destination);
    const Interval projIv =
        (sign == 1) ? dstIv.subtract(Interval::point(offset))
                    : Interval::point(offset).subtract(dstIv);
    work.tightenInterval(source, projIv);
    post = std::move(work).toState(/*closeAndCheck=*/true);
    return;
  }

  work.ensurePackClosed(*dstPackId);
  if (work.isBottom) {
    post = PackedOctagonState(true);
    return;
  }

  if (destination == source) {
    OctagonPack *p = work.getMutablePack(*dstPackId);
    const std::size_t idx = p->varToIndex.lookup(destination);
    substitutePackMatrix(*p, idx, idx);
    post = std::move(work).toState(/*closeAndCheck=*/true);
    return;
  }

  if (auto pair = work.ensureSamePack(destination, source)) {
    work.ensurePackClosed(pair->id);
    if (work.isBottom) {
      post = PackedOctagonState(true);
      return;
    }
    OctagonPack *p = work.getMutablePack(pair->id);
    substitutePackMatrix(*p, pair->idxA, pair->idxB);
    work.forgetVar(destination);
    post = std::move(work).toState(/*closeAndCheck=*/true);
    return;
  }

  const Interval dstIv = work.queryInterval(destination);
  work.forgetVar(destination);
  const Interval projIv = (sign == 1)
                              ? dstIv.subtract(Interval::point(offset))
                              : Interval::point(offset).subtract(dstIv);
  work.tightenInterval(source, projIv);
  post = std::move(work).toState(/*closeAndCheck=*/true);
}

std::vector<RegionKey>
PackedOctagonDomain::trackedRegionMemory(const PackedOctagonState &state) {
  std::set<RegionKey> keys;
  for (const auto &entry : state.regionMemory().entries())
    keys.insert(entry.first);
  return {keys.begin(), keys.end()};
}

Interval PackedOctagonDomain::queryRegionMemory(const PackedOctagonState &state,
                                                const RegionKey &key) {
  if (state.isBottom() || state.hasAnyNegativeSelfLoop())
    return Interval::bottom();
  if (!key.isValid())
    return Interval::top();
  return state.regionMemory().lookup(key);
}

void PackedOctagonDomain::refineRegionMemory(PackedOctagonState &state,
                                             const RegionKey &key,
                                             const Interval &interval) {
  if (!key.isValid() || interval.isTop())
    return;
  if (state.isBottom() || state.hasAnyNegativeSelfLoop() ||
      interval.isBottom()) {
    state = PackedOctagonState(true);
    return;
  }
  const Interval refined = state.regionMemory().lookup(key).intersect(interval);
  if (refined.isBottom()) {
    state = PackedOctagonState(true);
    return;
  }
  state.regionMemory().refineCellWithFn(
      key, refined,
      [](const Interval &a, const Interval &b) { return a.intersect(b); });
}

PackedOctagonState
PackedOctagonDomain::forget(State s, const llvm::Value *v) const {
  if (s.isBottom() || s.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  if (!v)
    return s;
  s.setPointer(v, PointerAbstractValue::top());
  if (!s.packs().containsPackedVar(v)) {
    s.packs().eraseUnary(v);
    return s;
  }
  WorkingPackedOctagon work(s, maxPackSize_);
  if (work.isBottom)
    return PackedOctagonState(true);
  work.forgetVar(v);
  return std::move(work).toState(/*closeAndCheck=*/true);
}

PackedOctagonState PackedOctagonDomain::forget(
    State s, const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom() || s.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  if (vars.empty())
    return s;
  bool touchesPacked = false;
  bool touchesUnary = false;
  for (const llvm::Value *v : vars) {
    if (!v)
      continue;
    s.setPointer(v, PointerAbstractValue::top());
    if (s.packs().containsPackedVar(v))
      touchesPacked = true;
    else if (s.packs().containsUnary(v))
      touchesUnary = true;
  }
  if (!touchesPacked) {
    if (touchesUnary) {
      for (const llvm::Value *v : vars) {
        if (v)
          s.packs().eraseUnary(v);
      }
    }
    return s;
  }
  WorkingPackedOctagon work(s, maxPackSize_);
  if (work.isBottom)
    return PackedOctagonState(true);
  for (const llvm::Value *v : vars) {
    if (v)
      work.forgetVar(v);
  }
  return std::move(work).toState(/*closeAndCheck=*/true);
}

PackedOctagonState PackedOctagonDomain::project(
    State s, const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom() || s.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  std::vector<const llvm::Value *> drop;
  for (const llvm::Value *v : trackedVariables(s)) {
    if (v && !llvm::isa<llvm::Constant>(v) && keep.count(v) == 0)
      drop.push_back(v);
  }
  s.pointers().forEach([&](const llvm::Value *v, const PointerAbstractValue &) {
    if (v && !llvm::isa<llvm::Constant>(v) && keep.count(v) == 0)
      drop.push_back(v);
  });
  return forget(std::move(s), drop);
}

PackedOctagonState PackedOctagonDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || s.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  if (names.empty())
    return s;

  renameScalars(s, names);
  if (s.isBottom())
    return PackedOctagonState(true);

  if (!s.pointers().empty()) {
    const auto origPtrs = s.pointers();
    auto nextPtrs = origPtrs;
    for (const auto &entry : names) {
      if (!names.count(entry.second))
        nextPtrs = nextPtrs.erase(entry.second);
      nextPtrs = nextPtrs.erase(entry.first);
    }
    for (const auto &entry : names) {
      if (const auto *pv = origPtrs.find(entry.first)) {
        if (!pv->isTop())
          nextPtrs = nextPtrs.set(entry.second, *pv);
      }
    }
    s.pointers() = std::move(nextPtrs);
  }
  return s;
}

PackedOctagonState PackedOctagonDomain::expand(State s,
                                               const llvm::Value *var,
                                               const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || s.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);
  if (var == newVar)
    return s;

  s = forget(std::move(s), newVar);
  if (auto pv = s.getPointer(var))
    s.setPointer(newVar, *pv);

  if (const Interval *u = s.packs().findUnary(var)) {
    if (u->isBottom())
      return PackedOctagonState(true);
    if (!u->isTop())
      s.packs().setUnary(newVar, *u);
    return s;
  }

  auto idOpt = s.packs().findPackId(var);
  if (!idOpt)
    return s;

  WorkingPackedOctagon work(s, maxPackSize_);
  if (work.isBottom)
    return PackedOctagonState(true);
  work.ensurePackClosed(*idOpt);
  if (work.isBottom)
    return PackedOctagonState(true);

  const OctagonPack *cp = work.getConstPack(*idOpt);
  if (!cp)
    return std::move(work).toState(/*closeAndCheck=*/true);
  if (cp->varToIndex.size() + 1 > maxPackSize_) {
    const Interval iv = cp->queryInterval(var);
    if (iv.isBottom())
      return PackedOctagonState(true);
    work.tightenInterval(newVar, iv);
    return std::move(work).toState(/*closeAndCheck=*/true);
  }

  const auto srcIt = cp->varToIndex.find(var);
  if (srcIt == cp->varToIndex.end())
    return std::move(work).toState(/*closeAndCheck=*/true);
  const std::size_t srcIdx = srcIt->second;
  const std::size_t dstIdx = work.appendVarToPackInternal(*idOpt, newVar);
  work.ensurePackClosed(*idOpt);
  if (work.isBottom)
    return PackedOctagonState(true);

  OctagonPack *p = work.getMutablePack(*idOpt);
  const OctagonMatrix before = p->matrix;
  if (auto l0 = before.get(2 * srcIdx, 2 * srcIdx + 1))
    p->matrix.setMin(2 * dstIdx, 2 * dstIdx + 1, *l0);
  if (auto h0 = before.get(2 * srcIdx + 1, 2 * srcIdx))
    p->matrix.setMin(2 * dstIdx + 1, 2 * dstIdx, *h0);
  for (std::size_t rOff = 0; rOff < 2; ++rOff) {
    const std::size_t srcNode = 2 * srcIdx + rOff;
    const std::size_t dstNode = 2 * dstIdx + rOff;
    before.forEachRowEntry(srcNode, [&](std::size_t col, int64_t val) {
      if (col / 2 != srcIdx && col / 2 != dstIdx) {
        p->matrix.setMin(dstNode, col, val);
        p->matrix.setMin(col ^ 1, dstNode ^ 1, val);
      }
    });
    before.forEachPred(srcNode, [&](std::size_t row) {
      if (row / 2 == srcIdx || row / 2 == dstIdx)
        return;
      if (auto val = before.getExplicit(row, srcNode)) {
        p->matrix.setMin(row, dstNode, *val);
        p->matrix.setMin(dstNode ^ 1, row ^ 1, *val);
      }
    });
  }
  p->invalidateClosureCache();
  return std::move(work).toState(/*closeAndCheck=*/true);
}

PackedOctagonState PackedOctagonDomain::minimize(State s) const {
  if (s.isBottom() || s.hasAnyNegativeSelfLoop())
    return PackedOctagonState(true);

  std::vector<const llvm::Value *> topUnary;
  s.packs().forEachUnary([&](const llvm::Value *v, const Interval &iv) {
    if (iv.isTop())
      topUnary.push_back(v);
  });
  for (const llvm::Value *v : topUnary)
    s.packs().eraseUnary(v);

  std::vector<const llvm::Value *> topPtrs;
  s.pointers().forEach(
      [&](const llvm::Value *v, const PointerAbstractValue &pv) {
        if (pv.isTop())
          topPtrs.push_back(v);
      });
  for (const llvm::Value *v : topPtrs)
    s.setPointer(v, PointerAbstractValue::top());

  std::vector<PackedOctagonState::PackId> dirtyIds;
  s.packs().forEachPack(
      [&](PackedOctagonState::PackId id,
          const PackedOctagonState::PackMap::PackEntry &e) {
        if (!e.domain || !e.domain->isClosed ||
            e.domain->matrix.numVars() > e.domain->varToIndex.size() ||
            e.domain->matrix.connectedComponents().size() != 1 ||
            e.domain->varToIndex.size() <= 1) {
          dirtyIds.push_back(id);
        }
      });
  if (dirtyIds.empty())
    return s;

  WorkingPackedOctagon work(s, maxPackSize_);
  if (work.isBottom)
    return PackedOctagonState(true);
  for (PackedOctagonState::PackId id : dirtyIds) {
    if (OctagonPack *p = work.getMutablePack(id))
      p->matrix.shrinkToFit();
  }
  return std::move(work).toState(/*closeAndCheck=*/true);
}

} // namespace plasma
} // namespace lotus
