//===-- Verification/Plasma/Domain/Numeric/PackedZoneDomain.cpp -------------===//
//
// Implementation of ZonePack, PackedZoneState, and PackedZoneDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "Verification/Plasma/Domain/Numeric/ZoneTransfer.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

namespace {

Interval intervalFromZoneVar(const ZoneMatrix &m, std::size_t idx) {
  const auto lo = m.getLo(idx);
  const auto hi = m.getHi(idx);
  if (lo && hi && *lo > *hi)
    return Interval::bottom();
  return Interval{lo, hi, false};
}

void tightenZoneVarInterval(ZoneMatrix &m, bool &isClosed, std::size_t idx,
                            const Interval &iv, bool &isBottom) {
  if (isBottom)
    return;
  if (iv.isBottom()) {
    isBottom = true;
    return;
  }
  if (iv.isTop())
    return;
  if (isClosed && m.isSparseClosed() && !m.hasBinaryConstraintOnVar(idx)) {
    std::optional<int64_t> mergedLo = iv.lo;
    if (auto curLo = m.getLo(idx);
        curLo && (!mergedLo || *curLo > *mergedLo))
      mergedLo = curLo;
    std::optional<int64_t> mergedHi = iv.hi;
    if (auto curHi = m.getHi(idx);
        curHi && (!mergedHi || *curHi < *mergedHi))
      mergedHi = curHi;
    if (!m.setIsolatedUnaryClosed(idx, mergedLo, mergedHi))
      isBottom = true;
    return;
  }
  if (isClosed) {
    if (m.tightenUnaryAndClose(idx, iv.lo, iv.hi) ==
            ZoneMatrix::ClosureUpdate::Bottom ||
        m.isInfeasible())
      isBottom = true;
  } else {
    m.tightenUnaryRaw(idx, iv.lo, iv.hi);
    if (m.isInfeasible())
      isBottom = true;
  }
}

/// Split a ZonePack into >=2-variable connected relational packs and demoted
/// 1-variable unary intervals. Returns false iff bottom is detected.
bool splitPackIntoComponents(
    ZonePack &&pack, bool checkInfeasible,
    std::vector<std::pair<std::vector<const llvm::Value *>,
                          PackedZoneState::PackPtr>> &relPacksOut,
    std::vector<std::pair<const llvm::Value *, Interval>> &demotedUnaryOut) {
  if (checkInfeasible && pack.isInfeasible())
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
  pack.matrix.forEachExplicitEdge([&](std::size_t u, std::size_t v, int64_t) {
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

  llvm::SmallVector<std::size_t, 64> compHead(total, total);
  llvm::SmallVector<std::size_t, 64> nextVar(total, total);
  llvm::SmallVector<std::size_t, 64> liveRoots;
  std::size_t liveCount = 0;
  for (std::size_t idx = total; idx-- > 0;) {
    if (idx < pack.indexToVar.size() && pack.indexToVar[idx] != nullptr &&
        pack.matrix.hasAnyConstraintOnVar(idx)) {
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
        std::move(vars), std::make_shared<const ZonePack>(std::move(pack)));
    return true;
  }

  std::sort(liveRoots.begin(), liveRoots.end());
  llvm::SmallVector<std::size_t, 32> liveIndices;
  for (std::size_t r : liveRoots) {
    liveIndices.clear();
    for (std::size_t idx = compHead[r]; idx != total; idx = nextVar[idx])
      liveIndices.push_back(idx);
    if (liveIndices.size() == 1) {
      const std::size_t idx = liveIndices[0];
      const llvm::Value *v = pack.indexToVar[idx];
      Interval iv = intervalFromZoneVar(pack.matrix, idx);
      if (iv.isBottom())
        return false;
      if (!iv.isTop())
        demotedUnaryOut.emplace_back(v, iv);
      continue;
    }
    ZonePack sub(liveIndices.size());
    std::vector<std::size_t> copy(liveIndices.size());
    std::vector<const llvm::Value *> vars;
    vars.reserve(liveIndices.size());
    for (std::size_t k = 0; k < liveIndices.size(); ++k) {
      const std::size_t oldIdx = liveIndices[k];
      const llvm::Value *v = pack.indexToVar[oldIdx];
      sub.varToIndex[v] = k;
      sub.indexToVar[k] = v;
      vars.push_back(v);
      copy[k] = oldIdx;
    }
    sub.matrix = pack.matrix.rearrange(copy);
    sub.isClosed = pack.isClosed && sub.matrix.isSparseClosed();
    relPacksOut.emplace_back(
        std::move(vars), std::make_shared<const ZonePack>(std::move(sub)));
  }
  return true;
}

} // namespace

//===----------------------------------------------------------------------===//
// ZonePack Implementation
//===----------------------------------------------------------------------===//

const ZoneMatrix &ZonePack::closedMatrix() const {
  if (isClosed)
    return matrix;
  if (!closureCache)
    closureCache =
        std::make_shared<const ZoneMatrix>(matrix.strongClosure());
  return *closureCache;
}

bool ZonePack::isInfeasible() const {
  const int8_t cached = infeasibleCache_.load(std::memory_order_relaxed);
  if (cached >= 0)
    return cached != 0;
  bool inf = false;
  if (matrix.numVars() == 0) {
    inf = false;
  } else if (isClosed) {
    inf = matrix.isInfeasible();
  } else if (matrix.isInfeasible()) {
    inf = true;
  } else {
    inf = closedMatrix().isInfeasible();
  }
  infeasibleCache_.store(inf ? 1 : 0, std::memory_order_relaxed);
  return inf;
}

bool ZonePack::isTop() const {
  if (varToIndex.empty())
    return true;
  for (const auto &kv : varToIndex) {
    if (matrix.hasAnyConstraintOnVar(kv.second))
      return false;
  }
  return true;
}

Interval ZonePack::queryInterval(const llvm::Value *v) const {
  auto it = varToIndex.find(v);
  if (it == varToIndex.end())
    return Interval::top();
  const ZoneMatrix &c = closedMatrix();
  if (c.isInfeasible())
    return Interval::bottom();
  return intervalFromZoneVar(c, it->second);
}

std::optional<int64_t> ZonePack::queryDiffBound(const llvm::Value *v1,
                                                const llvm::Value *v2) const {
  if (v1 == v2)
    return isInfeasible() ? std::nullopt : std::optional<int64_t>(0);
  auto it1 = varToIndex.find(v1);
  auto it2 = varToIndex.find(v2);
  if (it1 == varToIndex.end() || it2 == varToIndex.end())
    return std::nullopt;
  const ZoneMatrix &c = closedMatrix();
  if (c.isInfeasible())
    return std::nullopt;
  // v1 - v2 <= c  <=>  getDiff(idx2, idx1)
  return c.getDiff(it2->second, it1->second);
}

ZonePack ZonePack::mergeDisjoint(const ZonePack &a, const ZonePack &b,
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

  ZonePack out;
  out.varToIndex = std::move(outMap);
  out.indexToVar = std::move(mergedVars);
  const bool canPreserve = preserveClosureIfBothClosed && a.isClosed && b.isClosed;
  out.matrix = ZoneMatrix::mergeDisjoint(a.matrix, mapA, b.matrix, mapB,
                                         out.indexToVar.size(), canPreserve);
  out.isClosed = canPreserve && out.matrix.isSparseClosed();
  if (out.isClosed && !out.matrix.isInfeasible())
    out.infeasibleCache_.store(0, std::memory_order_relaxed);
  return out;
}

namespace {

ZonePack buildPackFromPairs(const std::vector<const llvm::Value *> &keys,
                            const std::vector<std::size_t> &keptPositions,
                            ZoneMatrix &&mat, bool isClosed) {
  ZonePack out(keptPositions.size());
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
    const ZonePack &a, const ZonePack &b,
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
    const ZonePack &a, const ZonePack &b,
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

ZonePack ZonePack::join(const ZonePack &a, const ZonePack &b) {
  std::vector<const llvm::Value *> sharedVars;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  collectSharedPackPairs(a, b, sharedVars, sharedPairs);
  if (sharedPairs.empty())
    return ZonePack();
  std::vector<std::size_t> kept;
  ZoneMatrix mat = ZoneMatrix::fusedJoin(a.closedMatrix(), b.closedMatrix(),
                                         sharedPairs, kept);
  const bool closed = mat.isSparseClosed();
  ZonePack out = buildPackFromPairs(sharedVars, kept, std::move(mat), closed);
  if (closed && !out.matrix.isInfeasible())
    out.infeasibleCache_.store(0, std::memory_order_relaxed);
  return out;
}

ZonePack ZonePack::widen(const ZonePack &prev, const ZonePack &next) {
  std::vector<const llvm::Value *> sharedVars;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  collectSharedPackPairs(prev, next, sharedVars, sharedPairs);
  if (sharedPairs.empty())
    return ZonePack();
  std::vector<std::size_t> kept;
  // Keep prev unclosed for widening termination.
  ZoneMatrix mat = ZoneMatrix::fusedWiden(prev.matrix, next.closedMatrix(),
                                          sharedPairs, kept);
  return buildPackFromPairs(sharedVars, kept, std::move(mat), false);
}

ZonePack ZonePack::widenWithThresholds(const ZonePack &prev,
                                       const ZonePack &next,
                                       const std::vector<int64_t> &thresholds) {
  if (thresholds.empty())
    return widen(prev, next);
  std::vector<const llvm::Value *> sharedVars;
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
  collectSharedPackPairs(prev, next, sharedVars, sharedPairs);
  if (sharedPairs.empty())
    return ZonePack();
  std::vector<std::size_t> kept;
  ZoneMatrix mat = ZoneMatrix::fusedWidenWithThresholds(
      prev.matrix, next.closedMatrix(), sharedPairs, kept, thresholds);
  return buildPackFromPairs(sharedVars, kept, std::move(mat), false);
}

ZonePack ZonePack::meet(const ZonePack &a, const ZonePack &b) {
  return narrow(a, b);
}

ZonePack ZonePack::narrow(const ZonePack &a, const ZonePack &b) {
  std::vector<const llvm::Value *> unionVars;
  std::vector<std::pair<std::size_t, std::size_t>> unionPairs;
  collectUnionPackPairs(a, b, unionVars, unionPairs);
  if (unionPairs.empty())
    return ZonePack();
  std::vector<std::size_t> kept;
  ZoneMatrix mat = ZoneMatrix::fusedNarrow(a.closedMatrix(), b.closedMatrix(),
                                           unionPairs, kept);
  return buildPackFromPairs(unionVars, kept, std::move(mat), false);
}

ZonePack ZonePack::narrowWithThresholds(
    const ZonePack &a, const ZonePack &b,
    const std::vector<int64_t> &thresholds) {
  std::vector<const llvm::Value *> unionVars;
  std::vector<std::pair<std::size_t, std::size_t>> unionPairs;
  collectUnionPackPairs(a, b, unionVars, unionPairs);
  if (unionPairs.empty())
    return ZonePack();
  std::vector<std::size_t> kept;
  ZoneMatrix mat = ZoneMatrix::fusedNarrowWithThresholds(
      a.closedMatrix(), b.closedMatrix(), unionPairs, kept, thresholds);
  return buildPackFromPairs(unionVars, kept, std::move(mat), false);
}

ZonePack ZonePack::narrowDescending(const ZonePack &a, const ZonePack &b) {
  std::vector<const llvm::Value *> unionVars;
  std::vector<std::pair<std::size_t, std::size_t>> unionPairs;
  collectUnionPackPairs(a, b, unionVars, unionPairs);
  if (unionPairs.empty())
    return ZonePack();
  std::vector<std::size_t> kept;
  ZoneMatrix mat = ZoneMatrix::fusedNarrowDescending(
      a.closedMatrix(), b.closedMatrix(), unionPairs, kept);
  return buildPackFromPairs(unionVars, kept, std::move(mat), false);
}

bool ZonePack::isContainedIn(const ZonePack &other) const {
  if (this == &other)
    return true;
  if (isInfeasible())
    return true;
  if (other.isInfeasible())
    return false;
  const ZoneMatrix &aClosed = closedMatrix();
  const ZoneMatrix &bClosed = other.closedMatrix();

  // 1) Unary bounds on `other`.
  for (std::size_t iB = 0; iB < other.indexToVar.size(); ++iB) {
    const llvm::Value *v = other.indexToVar[iB];
    if (!v)
      continue;
    const Interval bIv = intervalFromZoneVar(bClosed, iB);
    if (bIv.isTop())
      continue;
    auto itA = varToIndex.find(v);
    if (itA == varToIndex.end())
      return false;
    if (!IntervalDomain::intervalLeq(intervalFromZoneVar(aClosed, itA->second),
                                     bIv))
      return false;
  }

  // 2) Binary difference constraints on `other`: v_j - v_i <= c.
  return bClosed.forEachExplicitEdgeWhile(
      [&](std::size_t rB, std::size_t cB, int64_t cb) {
        if (rB >= other.indexToVar.size() || cB >= other.indexToVar.size())
          return true;
        const llvm::Value *valFrom = other.indexToVar[rB];
        const llvm::Value *valTo = other.indexToVar[cB];
        if (!valFrom || !valTo)
          return true;
        auto itFrom = varToIndex.find(valFrom);
        auto itTo = varToIndex.find(valTo);
        if (itFrom == varToIndex.end() || itTo == varToIndex.end())
          return false;
        auto da = aClosed.getDiff(itFrom->second, itTo->second);
        return da && *da <= cb;
      });
}

bool ZonePack::operator==(const ZonePack &other) const {
  if (this == &other)
    return true;
  const bool b1 = isInfeasible();
  const bool b2 = other.isInfeasible();
  if (b1 != b2)
    return false;
  if (b1)
    return true;
  return isContainedIn(other) && other.isContainedIn(*this);
}

//===----------------------------------------------------------------------===//
// PackedZoneState Implementation
//===----------------------------------------------------------------------===//

void PackedZoneState::canonicalizeBottom() {
  isBottom_ = true;
  packs_.clear();
  regionMemory_.clear();
  pointers_ = PointerMap();
  pointerRegionMemory_.clear();
  zeroInitRegions_.clear();
  foldedRecentRegions_.clear();
}

bool PackedZoneState::hasAnyInfeasiblePack() const {
  if (isBottom_)
    return true;
  if (packs_.packsEmpty())
    return false;
  return !packs_.forEachPackWhile([](PackId, const PackMap::PackEntry &entry) {
    return !(entry.domain && entry.domain->isInfeasible());
  });
}

std::vector<std::vector<const llvm::Value *>>
PackedZoneState::connectedVariablePacks() const {
  std::vector<std::vector<const llvm::Value *>> out;
  if (isBottom_ || hasAnyInfeasiblePack())
    return out;
  packs_.forEachPack([&](PackId, const PackMap::PackEntry &entry) {
    if (entry.vars && !entry.vars->empty())
      out.push_back(*entry.vars);
  });
  return out;
}

namespace {

Interval queryStateVarInterval(const PackedZoneState &s, const llvm::Value *v) {
  if (s.isBottom())
    return Interval::bottom();
  if (const Interval *u = s.packs().findUnary(v))
    return *u;
  if (auto pack = s.packs().findPack(v))
    return pack->queryInterval(v);
  return Interval::top();
}

Interval queryStateVarIntervalUnclosed(const PackedZoneState &s,
                                       const llvm::Value *v) {
  if (s.isBottom())
    return Interval::bottom();
  if (const Interval *u = s.packs().findUnary(v))
    return *u;
  if (auto pack = s.packs().findPack(v)) {
    if (auto idx = pack->findIndex(v))
      return intervalFromZoneVar(pack->matrix, *idx);
  }
  return Interval::top();
}

/// Adds every variable of \p vars that is not yet tracked by \p pack but
/// carries a finite unary bound in \p side (i.e. is unpacked there) as an
/// isolated, binary-edge-free variable of \p pack. Returns the number of added
/// variables.
///
/// Packed join/widen only relates variables shared by both operand packs, yet
/// in Split-DBM form unary bounds implicitly encode differences
/// (`v - u <= ub(v) - lb(u)`). Without this lifting, a relation present in one
/// operand and implied by plain intervals in the other would be dropped,
/// making PackedZone strictly less precise than the monolithic Zone domain.
std::size_t liftUnaryVars(ZonePack &pack,
                          llvm::ArrayRef<const llvm::Value *> vars,
                          const PackedZoneState &side, bool preserveClosure) {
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

  ZonePack extra(extraVars.size());
  for (std::size_t k = 0; k < extraVars.size(); ++k) {
    extra.varToIndex[extraVars[k].first] = k;
    extra.indexToVar[k] = extraVars[k].first;
    extra.matrix.setIsolatedUnaryClosed(k, extraVars[k].second.lo,
                                        extraVars[k].second.hi);
  }
  extra.isClosed = true;
  pack = pack.empty() ? std::move(extra)
                      : ZonePack::mergeDisjoint(pack, extra, preserveClosure);
  return extraVars.size();
}

std::size_t extendPackWithUnaryBounds(ZonePack &pack, const ZonePack &otherPack,
                                      const PackedZoneState &side,
                                      bool preserveClosure) {
  return liftUnaryVars(pack, otherPack.indexToVar, side, preserveClosure);
}

/// Relation recovery between variables that are unary (unpacked) in BOTH join
/// operands. Their bounds may move in opposite directions (e.g. `i = j = 0`
/// joined with `i = j = 1`), in which case the Split-DBM join yields a
/// difference strictly tighter than the joined intervals (`i - j <= 0`). The
/// monolithic `ZoneMatrix::fusedJoin` recovers these anti-correlated edges;
/// here the candidates are lifted into temporary packs, joined with the same
/// operator, and only components that gain a binary edge become new packs.
/// The candidate set is capped to keep the cost (and pack sizes) bounded.
void recoverUnaryUnaryRelations(const PackedZoneState &a,
                                const PackedZoneState &b,
                                PackedZoneState &out) {
  const auto &ua = a.packs().unaryMap();
  const auto &ub = b.packs().unaryMap();
  if (ua.sameRoot(ub))
    return;
  constexpr std::size_t kMaxCandidates = PackedZoneDomain::kDefaultMaxPackSize;
  llvm::SmallVector<const llvm::Value *, 16> cands;
  bool overflow = false;
  ua.forEachDiff(
      ub, [](const llvm::Value *, const Interval &) {},
      [](const llvm::Value *, const Interval &) {},
      [&](const llvm::Value *v, const Interval &x, const Interval &y) {
        if (overflow || x.isBottom() || y.isBottom() ||
            out.packs().containsPackedVar(v))
          return;
        // Only a strictly differing finite bound can take part in an
        // anti-correlated pair.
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

  ZonePack pa, pb;
  liftUnaryVars(pa, cands, a, /*preserveClosure=*/true);
  liftUnaryVars(pb, cands, b, /*preserveClosure=*/true);
  ZonePack res = ZonePack::join(pa, pb);
  std::vector<
      std::pair<std::vector<const llvm::Value *>, PackedZoneState::PackPtr>>
      relPacks;
  std::vector<std::pair<const llvm::Value *, Interval>> demoted;
  splitPackIntoComponents(std::move(res), /*checkInfeasible=*/false, relPacks,
                          demoted);
  // Demoted singletons already carry the joined interval in the unary map.
  for (auto &rp : relPacks)
    out.packs().createPack(std::move(rp.first), std::move(rp.second));
}

enum class UnionKind { Join, Widen, WidenThresholds };

PackedZoneState packedUnionOp(const PackedZoneState &a,
                              const PackedZoneState &b, UnionKind kind,
                              const std::vector<int64_t> &thresholds) {
  const bool b1 = a.isBottom() || a.hasAnyInfeasiblePack();
  const bool b2 = b.isBottom() || b.hasAnyInfeasiblePack();
  if (b1 && b2)
    return PackedZoneState(true);
  if (b1)
    return b;
  if (b2)
    return a;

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

  auto combinePack = [&](const ZonePack &pa, const ZonePack &pb) -> ZonePack {
    if (kind == UnionKind::Join)
      return ZonePack::join(pa, pb);
    if (kind == UnionKind::Widen || thresholds.empty())
      return ZonePack::widen(pa, pb);
    return ZonePack::widenWithThresholds(pa, pb, thresholds);
  };

  PackedZoneState out;

  if (a.packs().samePacksRoot(b.packs())) {
    out.packs() = a.packs();
  } else {
    std::vector<PackedZoneState::PackId> diffA, diffB;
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

    std::vector<std::pair<const llvm::Value *, Interval>> allDemoted;
    const bool preserve = (kind == UnionKind::Join);
    auto mergeSide = [&](const PackedZoneState &s,
                         const std::vector<PackedZoneState::PackId> &ids,
                         const llvm::SmallVectorImpl<std::size_t> &idx) {
      ZonePack merged;
      for (std::size_t k : idx) {
        const ZonePack &p = *s.packs().getPack(ids[k]);
        merged = merged.empty() ? p : ZonePack::mergeDisjoint(merged, p, preserve);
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
        ZonePack packed = onlyA ? mergeSide(a, diffA, c.ia)
                                : mergeSide(b, diffB, c.ib);
        ZonePack lifted;
        if (extendPackWithUnaryBounds(lifted, packed, onlyA ? b : a,
                                      preserve) < 2)
          continue;
        ZonePack res = onlyA ? combinePack(packed, lifted)
                             : combinePack(lifted, packed);
        std::vector<std::pair<std::vector<const llvm::Value *>,
                              PackedZoneState::PackPtr>>
            relPacks;
        std::vector<std::pair<const llvm::Value *, Interval>> demoted;
        splitPackIntoComponents(std::move(res), /*checkInfeasible=*/false,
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
      ZonePack mergedA = mergeSide(a, diffA, c.ia);
      ZonePack mergedB = mergeSide(b, diffB, c.ib);
      // Variables packed on one side only are lifted into the other side's
      // pack with their unary bounds, so implied differences are joined too.
      // (Lifting B-only vars into `mergedA` first is harmless for the second
      // call: those vars are already tracked by `mergedB` and are skipped.)
      extendPackWithUnaryBounds(mergedA, mergedB, a, preserve);
      extendPackWithUnaryBounds(mergedB, mergedA, b, preserve);
      ZonePack res = combinePack(mergedA, mergedB);
      std::vector<
          std::pair<std::vector<const llvm::Value *>, PackedZoneState::PackPtr>>
          relPacks;
      std::vector<std::pair<const llvm::Value *, Interval>> demoted;
      splitPackIntoComponents(std::move(res), /*checkInfeasible=*/false,
                              relPacks, demoted);
      for (auto &rp : relPacks)
        out.packs().createPack(std::move(rp.first), std::move(rp.second));
      for (auto &du : demoted)
        allDemoted.push_back(std::move(du));
    }

    auto nextUnary = a.packs().unaryMap().intersectKeys(
        b.packs().unaryMap(),
        [&](const Interval &x, const Interval &y) -> std::optional<Interval> {
          Interval r = combineIv(x, y);
          return r.isTop() ? std::nullopt : std::optional<Interval>(r);
        });

    for (const auto &du : allDemoted) {
      if (!out.packs().containsPackedVar(du.first) && !du.second.isTop())
        nextUnary = nextUnary.set(du.first, du.second);
    }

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

PackedZoneState packedMeetOp(const PackedZoneState &a,
                             const PackedZoneState &b, MeetKind kind,
                             const std::vector<int64_t> &thresholds) {
  if (a.isBottom() || a.hasAnyInfeasiblePack() || b.isBottom() ||
      b.hasAnyInfeasiblePack())
    return PackedZoneState(true);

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

  auto combinePack = [&](const ZonePack &pa, const ZonePack &pb) -> ZonePack {
    if (kind == MeetKind::Meet)
      return ZonePack::narrow(pa, pb);
    if (kind == MeetKind::NarrowThresholds)
      return ZonePack::narrowWithThresholds(pa, pb, thresholds);
    return ZonePack::narrowDescending(pa, pb);
  };

  auto combinePtr = [&](const PointerAbstractValue &x,
                        const PointerAbstractValue &y) -> PointerAbstractValue {
    if (kind == MeetKind::Meet)
      return x.narrow(y);
    if (kind == MeetKind::NarrowThresholds)
      return zone_detail::narrowPointerWithThresholds(x, y, thresholds);
    return zone_detail::narrowDescendingPointer(x, y);
  };

  auto tightenPackWithUnary = [&](ZonePack &pack,
                                  const PackedZoneState::UnaryMap &unary,
                                  bool fromA) -> bool {
    bool bottom = false;
    for (const auto &kv : pack.varToIndex) {
      const Interval *u = unary.find(kv.first);
      if (!u || u->isTop())
        continue;
      if (u->isBottom())
        return false;
      const Interval cur = intervalFromZoneVar(pack.closedMatrix(), kv.second);
      const Interval next = fromA ? combineIv(*u, cur) : combineIv(cur, *u);
      if (next.isBottom())
        return false;
      if (kind == MeetKind::NarrowDescending) {
        std::optional<int64_t> addLo, addHi;
        if (next.lo && !pack.matrix.getLo(kv.second))
          addLo = next.lo;
        if (next.hi && !pack.matrix.getHi(kv.second))
          addHi = next.hi;
        if (addLo || addHi) {
          pack.matrix.tightenUnaryRaw(kv.second, addLo, addHi);
          pack.invalidateClosureCache();
        }
      } else {
        tightenZoneVarInterval(pack.matrix, pack.isClosed, kv.second, next,
                               bottom);
        if (bottom)
          return false;
        pack.invalidateClosureCache();
      }
    }
    return !pack.isInfeasible();
  };

  PackedZoneState out;
  std::vector<std::pair<const llvm::Value *, Interval>> allDemoted;

  if (a.packs().samePacksRoot(b.packs())) {
    out.packs() = a.packs();
  } else {
    std::vector<PackedZoneState::PackId> diffA, diffB;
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
          ZonePack copy = *ptrA;
          if (!tightenPackWithUnary(copy, b.packs().unaryMap(), false))
            return PackedZoneState(true);
          std::vector<std::pair<std::vector<const llvm::Value *>,
                                PackedZoneState::PackPtr>>
              relPacks;
          std::vector<std::pair<const llvm::Value *, Interval>> demoted;
          if (!splitPackIntoComponents(std::move(copy), true, relPacks, demoted))
            return PackedZoneState(true);
          for (auto &rp : relPacks)
            out.packs().createPack(std::move(rp.first), std::move(rp.second));
          for (auto &du : demoted)
            allDemoted.push_back(std::move(du));
        }
        continue;
      }
      if (c.ia.empty()) {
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
          ZonePack copy = *ptrB;
          if (!tightenPackWithUnary(copy, a.packs().unaryMap(), true))
            return PackedZoneState(true);
          std::vector<std::pair<std::vector<const llvm::Value *>,
                                PackedZoneState::PackPtr>>
              relPacks;
          std::vector<std::pair<const llvm::Value *, Interval>> demoted;
          if (!splitPackIntoComponents(std::move(copy), true, relPacks, demoted))
            return PackedZoneState(true);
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

      ZonePack res;
      if (c.ia.size() == 1 && c.ib.size() == 1) {
        res = combinePack(*a.packs().getPack(diffA[c.ia[0]]),
                          *b.packs().getPack(diffB[c.ib[0]]));
      } else {
        ZonePack mergedA = *a.packs().getPack(diffA[c.ia[0]]);
        for (std::size_t k = 1; k < c.ia.size(); ++k)
          mergedA = ZonePack::mergeDisjoint(
              mergedA, *a.packs().getPack(diffA[c.ia[k]]), true);

        ZonePack mergedB = *b.packs().getPack(diffB[c.ib[0]]);
        for (std::size_t k = 1; k < c.ib.size(); ++k)
          mergedB = ZonePack::mergeDisjoint(
              mergedB, *b.packs().getPack(diffB[c.ib[k]]), true);

        res = combinePack(mergedA, mergedB);
      }
      if (res.isInfeasible())
        return PackedZoneState(true);
      if (!tightenPackWithUnary(res, a.packs().unaryMap(), true))
        return PackedZoneState(true);
      if (!tightenPackWithUnary(res, b.packs().unaryMap(), false))
        return PackedZoneState(true);

      std::vector<
          std::pair<std::vector<const llvm::Value *>, PackedZoneState::PackPtr>>
          relPacks;
      std::vector<std::pair<const llvm::Value *, Interval>> demoted;
      if (!splitPackIntoComponents(std::move(res), true, relPacks, demoted))
        return PackedZoneState(true);
      for (auto &rp : relPacks)
        out.packs().createPack(std::move(rp.first), std::move(rp.second));
      for (auto &du : demoted)
        allDemoted.push_back(std::move(du));
    }
  }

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
    return PackedZoneState(true);

  out.packs().forEachPackedVar(
      [&](const llvm::Value *v, PackedZoneState::PackId) {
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
    return PackedZoneState(true);
  out.packs().unaryMap() = std::move(nextUnary);

  out.regionMemory() = a.regionMemory();
  out.regionMemory().narrowWithFn(
      b.regionMemory(), [&](const Interval &x, const Interval &y) {
        Interval r = combineIv(x, y);
        if (r.isBottom())
          hitBottom = true;
        return r;
      });
  if (hitBottom)
    return PackedZoneState(true);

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
    return PackedZoneState(true);

  out.pointers() = a.pointers().unionKeys(
      b.pointers(),
      [&](const PointerAbstractValue &x,
          const PointerAbstractValue &y) -> std::optional<PointerAbstractValue> {
        PointerAbstractValue r = combinePtr(x, y);
        if (r.isBottom()) {
          hitBottom = true;
          return std::nullopt;
        }
        return r.isTop() ? std::nullopt
                         : std::optional<PointerAbstractValue>(r);
      });
  if (hitBottom)
    return PackedZoneState(true);

  out.zeroInitRegions() = a.zeroInitRegions();
  out.zeroInitRegions().insert(b.zeroInitRegions().begin(),
                               b.zeroInitRegions().end());
  out.foldedRecentRegions() = a.foldedRecentRegions();
  out.foldedRecentRegions().insert(b.foldedRecentRegions().begin(),
                                   b.foldedRecentRegions().end());
  return out;
}

} // namespace

PackedZoneState PackedZoneState::join(const PackedZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedUnionOp(*this, other, UnionKind::Join, kEmpty);
}

PackedZoneState PackedZoneState::widen(const PackedZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedUnionOp(*this, other, UnionKind::Widen, kEmpty);
}

PackedZoneState PackedZoneState::widenWithThresholds(
    const PackedZoneState &other,
    const std::vector<int64_t> &thresholds) const {
  return packedUnionOp(*this, other, UnionKind::WidenThresholds, thresholds);
}

PackedZoneState PackedZoneState::meet(const PackedZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedMeetOp(*this, other, MeetKind::Meet, kEmpty);
}

PackedZoneState PackedZoneState::narrow(const PackedZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedMeetOp(*this, other, MeetKind::Meet, kEmpty);
}

PackedZoneState PackedZoneState::narrowWithThresholds(
    const PackedZoneState &other,
    const std::vector<int64_t> &thresholds) const {
  return packedMeetOp(*this, other, MeetKind::NarrowThresholds, thresholds);
}

PackedZoneState
PackedZoneState::narrowDescending(const PackedZoneState &other) const {
  static const std::vector<int64_t> kEmpty;
  return packedMeetOp(*this, other, MeetKind::NarrowDescending, kEmpty);
}

bool PackedZoneState::isContainedIn(const PackedZoneState &b) const {
  if (isBottom_ || hasAnyInfeasiblePack())
    return true;
  if (b.isBottom_ || b.hasAnyInfeasiblePack())
    return false;

  if (packs_.sameStructure(b.packs_) && pointers_.sameRoot(b.pointers_) &&
      regionMemory_ == b.regionMemory_ &&
      pointerRegionMemory_ == b.pointerRegionMemory_ &&
      zeroInitRegions_ == b.zeroInitRegions_ &&
      foldedRecentRegions_ == b.foldedRecentRegions_) {
    return true;
  }

  // 1) Check every non-identical pack in `b`.
  if (!packs_.samePacksRoot(b.packs_)) {
    auto checkPack = [&](const PackMap::PackEntry &pb) -> bool {
      if (!pb.domain)
        return true;
      const ZoneMatrix &bClosed = pb.domain->closedMatrix();

      // 1a) Check unary bounds stored in `b` pack.
      for (std::size_t iB = 0; iB < pb.domain->indexToVar.size(); ++iB) {
        const llvm::Value *v = pb.domain->indexToVar[iB];
        if (!v)
          continue;
        const Interval bIv = intervalFromZoneVar(bClosed, iB);
        if (bIv.isTop())
          continue;
        if (!IntervalDomain::intervalLeq(queryStateVarInterval(*this, v), bIv))
          return false;
      }

      // 1b) Check every explicit difference edge v_to - v_from <= cb.
      return bClosed.forEachExplicitEdgeWhile(
          [&](std::size_t rB, std::size_t cB, int64_t cb) {
            if (rB >= pb.domain->indexToVar.size() ||
                cB >= pb.domain->indexToVar.size())
              return true;
            const llvm::Value *valFrom = pb.domain->indexToVar[rB];
            const llvm::Value *valTo = pb.domain->indexToVar[cB];
            if (!valFrom || !valTo)
              return true;

            auto idFrom = packs_.findPackId(valFrom);
            auto idTo = (valFrom == valTo) ? idFrom : packs_.findPackId(valTo);
            if (idFrom && idTo && *idFrom == *idTo) {
              auto pA = packs_.getPack(*idFrom);
              if (pA.get() == pb.domain.get())
                return true;
              auto iFrom = pA->findIndex(valFrom);
              auto iTo = pA->findIndex(valTo);
              if (iFrom && iTo) {
                auto da = pA->closedMatrix().getDiff(*iFrom, *iTo);
                return da && *da <= cb;
              }
            }
            if (valFrom != valTo) {
              const Interval ivFrom = queryStateVarInterval(*this, valFrom);
              const Interval ivTo = queryStateVarInterval(*this, valTo);
              if (ivTo.hi && ivFrom.lo) {
                const __int128 d =
                    static_cast<__int128>(*ivTo.hi) - *ivFrom.lo;
                return d <= static_cast<__int128>(cb);
              }
            }
            return false;
          });
    };

    const bool packsContained = b.packs_.packTable().forEachLeftDiffWhile(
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

  // 2) Check every non-identical unary interval in `b`.
  if (!packs_.unaryMap().sameRoot(b.packs_.unaryMap())) {
    const bool unaryContained = b.packs_.unaryMap().forEachLeftDiffWhile(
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

bool PackedZoneState::operator==(const PackedZoneState &o) const {
  const bool b1 = isBottom_ || hasAnyInfeasiblePack();
  const bool b2 = o.isBottom_ || o.hasAnyInfeasiblePack();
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

void PackedZoneState::print(llvm::raw_ostream &out) const {
  if (isBottom_ || hasAnyInfeasiblePack()) {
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
// WorkingPackedZone (Copy-on-Write Transfer Engine)
//===----------------------------------------------------------------------===//

namespace {

using PackId = PackedZoneState::PackId;
using PackPtr = PackedZoneState::PackPtr;

PackPtr placeholderPackPtr() {
  static const PackPtr kPlaceholder = std::make_shared<const ZonePack>();
  return kPlaceholder;
}

struct WorkingPackedZone final : public zone_detail::ZoneTransferEnv {
  std::size_t maxPackSize = PackedZoneDomain::kDefaultMaxPackSize;
  PackedZoneState::PackMap packMap;
  std::unordered_map<PackId, ZonePack> dirtyPacks;
  PackedZoneState::RegionMap regionMemory;
  PackedZoneState::PointerRegionMap pointerRegionMemory;
  PackedZoneState::PointerMap pointers;
  std::set<uint32_t> zeroInitRegions;
  std::set<uint32_t> foldedRecentRegions;
  llvm::SmallVector<const llvm::Value *, 4> opaqueKeys;

  explicit WorkingPackedZone(
      const PackedZoneState &s,
      std::size_t maxPack = PackedZoneDomain::kDefaultMaxPackSize)
      : maxPackSize(maxPack) {
    isBottom = s.isBottom() || s.hasAnyInfeasiblePack();
    if (!isBottom) {
      packMap = s.packs();
      regionMemory = s.regionMemory();
      pointerRegionMemory = s.pointerRegionMemory();
      pointers = s.pointers();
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

  const ZonePack *getConstPack(PackId id) const {
    auto it = dirtyPacks.find(id);
    if (it != dirtyPacks.end())
      return &it->second;
    return packMap.getPack(id).get();
  }

  ZonePack *getMutablePack(PackId id) {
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
    const ZonePack *cp = getConstPack(id);
    if (!cp || cp->isClosed)
      return;
    ZonePack *p = getMutablePack(id);
    if (!p || p->isClosed)
      return;
    if (p->matrix.numVars() == 0) {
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
    if (p->matrix.isInfeasible())
      isBottom = true;
  }

  void ensureClosedForVar(const llvm::Value *v) override {
    if (isBottom || !v)
      return;
    if (auto id = packMap.findPackId(v))
      ensurePackClosed(*id);
  }

  Interval queryInterval(const llvm::Value *v) override {
    if (!v)
      return Interval::top();
    if (!isOpaqueKey(v)) {
      if (auto c = zone_detail::getConstant(v))
        return Interval::point(*c);
    }
    if (isBottom)
      return Interval::bottom();
    if (const Interval *u = packMap.findUnary(v))
      return *u;
    if (auto id = packMap.findPackId(v)) {
      if (const ZonePack *p = getConstPack(*id))
        return p->queryInterval(v);
    }
    return Interval::top();
  }

  std::optional<int64_t> queryDiffBound(const llvm::Value *v1,
                                        const llvm::Value *v2) override {
    if (isBottom || !v1 || !v2)
      return std::nullopt;
    if (v1 == v2)
      return int64_t{0};
    auto id1 = packMap.findPackId(v1);
    auto id2 = packMap.findPackId(v2);
    if (id1 && id2 && *id1 == *id2) {
      if (const ZonePack *p = getConstPack(*id1))
        return p->queryDiffBound(v1, v2);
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

  /// Tighten `v_to - v_from <= bound` (`fromIdx` is rhs, `toIdx` is lhs).
  void tightenPackDiffEdge(PackId id, std::size_t fromIdx, std::size_t toIdx,
                           int64_t bound) {
    if (isBottom)
      return;
    ZonePack *p = getMutablePack(id);
    if (!p)
      return;
    if (p->isClosed) {
      if (p->matrix.tightenDiffAndClose(fromIdx, toIdx, bound) ==
              ZoneMatrix::ClosureUpdate::Bottom ||
          p->matrix.isInfeasible())
        isBottom = true;
      p->clearClosureCache();
    } else {
      p->matrix.setMinDiff(fromIdx, toIdx, bound);
      p->invalidateClosureCache();
    }
  }

  std::size_t appendVarToPackInternal(PackId id, const llvm::Value *v) {
    ZonePack *p = getMutablePack(id);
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
      tightenZoneVarInterval(p->matrix, p->isClosed, idx, prevUnary, isBottom);
    return idx;
  }

  PackId mergeWorkingPacks(PackId idA, PackId idB) {
    if (idA == idB)
      return idA;
    const ZonePack *pA = getConstPack(idA);
    const ZonePack *pB = getConstPack(idB);
    if (!pA)
      return idB;
    if (!pB)
      return idA;
    ZonePack merged = ZonePack::mergeDisjoint(*pA, *pB, true);
    const PackId keepId = packMap.mergePacks(
        idA, idB, [](const ZonePack &, const ZonePack &) {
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

  std::optional<PackPair> ensureSamePack(const llvm::Value *u,
                                         const llvm::Value *v) {
    if (isBottom || isNonTrackableConstant(u) || isNonTrackableConstant(v))
      return std::nullopt;
    auto idU = packMap.findPackId(u);
    auto idV = packMap.findPackId(v);
    if (u == v) {
      if (idU) {
        const ZonePack *p = getConstPack(*idU);
        if (auto idx = p->findIndex(u))
          return PackPair{*idU, *idx, *idx};
      }
      return std::nullopt;
    }
    if (idU && idV) {
      if (*idU == *idV) {
        const ZonePack *p = getConstPack(*idU);
        return PackPair{*idU, p->varToIndex.lookup(u), p->varToIndex.lookup(v)};
      }
      const std::size_t szU = getConstPack(*idU)->varToIndex.size();
      const std::size_t szV = getConstPack(*idV)->varToIndex.size();
      if (szU + szV > maxPackSize)
        return std::nullopt;
      const PackId merged = mergeWorkingPacks(*idU, *idV);
      const ZonePack *p = getConstPack(merged);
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
    if (maxPackSize < 2)
      return std::nullopt;
    Interval ivU = Interval::top(), ivV = Interval::top();
    if (const Interval *x = packMap.findUnary(u))
      ivU = *x;
    if (const Interval *x = packMap.findUnary(v))
      ivV = *x;
    ZonePack fresh(2);
    fresh.varToIndex[u] = 0;
    fresh.varToIndex[v] = 1;
    fresh.indexToVar[0] = u;
    fresh.indexToVar[1] = v;
    fresh.matrix.initializeEmptyClosed();
    fresh.isClosed = true;
    const PackId newId = packMap.createPack({u, v}, placeholderPackPtr());
    tightenZoneVarInterval(fresh.matrix, fresh.isClosed, 0, ivU, isBottom);
    tightenZoneVarInterval(fresh.matrix, fresh.isClosed, 1, ivV, isBottom);
    dirtyPacks[newId] = std::move(fresh);
    return PackPair{newId, 0, 1};
  }

  void forgetVar(const llvm::Value *v) override {
    if (!v)
      return;
    packMap.eraseUnary(v);
    auto idOpt = packMap.findPackId(v);
    if (!idOpt)
      return;
    const PackId id = *idOpt;
    ZonePack *p = getMutablePack(id);
    if (!p)
      return;
    auto it = p->varToIndex.find(v);
    if (it != p->varToIndex.end()) {
      if (!p->isClosed) {
        if (p->closureCache)
          p->matrix = *p->closureCache;
        else
          p->matrix.strongClosureInPlace();
        p->isClosed = true;
        p->clearClosureCache();
        if (p->matrix.isInfeasible()) {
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
      packMap.forgetVar(v, [](const ZonePack &, const llvm::Value *) {
        return placeholderPackPtr();
      });
    }
  }

  void assignConstant(const llvm::Value *res, int64_t c) override {
    if (isNonTrackableConstant(res) || isBottom)
      return;
    forgetVar(res);
    if (!isBottom)
      packMap.setUnary(res, Interval::point(c));
  }

  void assignInterval(const llvm::Value *res, const Interval &iv) override {
    if (isNonTrackableConstant(res) || isBottom)
      return;
    if (iv.isBottom()) {
      isBottom = true;
      return;
    }
    forgetVar(res);
    if (!isBottom && !iv.isTop())
      packMap.setUnary(res, iv);
  }

  void tightenInterval(const llvm::Value *v, const Interval &iv) override {
    if (isNonTrackableConstant(v) || isBottom)
      return;
    if (iv.isBottom()) {
      isBottom = true;
      return;
    }
    if (iv.isTop())
      return;
    if (auto idOpt = packMap.findPackId(v)) {
      ZonePack *p = getMutablePack(*idOpt);
      auto it = p->varToIndex.find(v);
      if (it != p->varToIndex.end()) {
        tightenZoneVarInterval(p->matrix, p->isClosed, it->second, iv,
                               isBottom);
        p->clearClosureCache();
        return;
      }
    }
    Interval cur = Interval::top();
    if (const Interval *u = packMap.findUnary(v))
      cur = *u;
    const Interval next = cur.intersect(iv);
    if (next.isBottom()) {
      isBottom = true;
      return;
    }
    if (!next.isTop())
      packMap.setUnary(v, next);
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
    auto pair = ensureSamePack(lhs, rhs);
    if (!pair) {
      // Pack capacity reached: propagate sound unary bounds via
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
    // lhs - rhs <= bound  <=>  row = idxB (rhs), col = idxA (lhs)
    tightenPackDiffEdge(pair->id, pair->idxB, pair->idxA, bound);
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
    ZonePack *p = getMutablePack(pair->id);
    if (p->isClosed &&
        p->matrix.assignVarOffsetFromClosed(pair->idxA, pair->idxB, 0)) {
      p->clearClosureCache();
      return;
    }
    p->matrix.setMinDiff(pair->idxB, pair->idxA, 0);
    p->matrix.setMinDiff(pair->idxA, pair->idxB, 0);
    p->invalidateClosureCache();
  }

  void assignOffset(const llvm::Value *res, const llvm::Value *src,
                    int64_t offset) override {
    if (isNonTrackableConstant(res) || isBottom)
      return;
    if (res == src) {
      if (offset == 0)
        return;
      if (auto id = packMap.findPackId(res)) {
        ensurePackClosed(*id);
        if (isBottom)
          return;
        ZonePack *p = getMutablePack(*id);
        const std::size_t idx = p->varToIndex.lookup(res);
        p->matrix.shiftVarInPlaceFromClosed(idx, offset);
        p->clearClosureCache();
      } else {
        assignInterval(res, queryInterval(res).add(Interval::point(offset)));
      }
      return;
    }
    if (!isOpaqueKey(src)) {
      if (auto c = zone_detail::getConstant(src)) {
        int64_t sum;
        if (!__builtin_add_overflow(*c, offset, &sum))
          assignConstant(res, sum);
        else
          forgetVar(res);
        return;
      }
    }
    forgetVar(res);
    if (isBottom)
      return;
    auto pair = ensureSamePack(res, src);
    if (!pair) {
      assignInterval(res, queryInterval(src).add(Interval::point(offset)));
      return;
    }
    ensurePackClosed(pair->id);
    if (isBottom)
      return;
    ZonePack *p = getMutablePack(pair->id);
    if (p->isClosed &&
        p->matrix.assignVarOffsetFromClosed(pair->idxA, pair->idxB, offset)) {
      p->clearClosureCache();
      return;
    }
    const Interval shifted = queryInterval(src).add(Interval::point(offset));
    if (p->varToIndex.count(res)) {
      tightenZoneVarInterval(p->matrix, p->isClosed, pair->idxA, shifted,
                             isBottom);
      int64_t negOffset;
      if (!isBottom && !__builtin_sub_overflow(int64_t{0}, offset, &negOffset)) {
        p->matrix.setMinDiff(pair->idxB, pair->idxA, offset);
        p->matrix.setMinDiff(pair->idxA, pair->idxB, negOffset);
        p->invalidateClosureCache();
      }
    }
  }

  void assignOpaqueTempFrom(const llvm::Value *tmpKey,
                            const llvm::Value *src) override {
    opaqueKeys.push_back(tmpKey);
    assignCopy(tmpKey, src);
  }

  void assignFromOpaqueTemp(const llvm::Value *dst, const llvm::Value *tmpKey,
                            const Interval &fallbackIv) override {
    auto pair = ensureSamePack(dst, tmpKey);
    if (pair) {
      ensurePackClosed(pair->id);
      if (isBottom)
        return;
      ZonePack *p = getMutablePack(pair->id);
      if (p->isClosed &&
          p->matrix.assignVarOffsetFromClosed(pair->idxA, pair->idxB, 0)) {
        p->clearClosureCache();
      } else {
        p->matrix.setMinDiff(pair->idxB, pair->idxA, 0);
        p->matrix.setMinDiff(pair->idxA, pair->idxB, 0);
        p->invalidateClosureCache();
      }
    } else {
      assignInterval(dst, fallbackIv);
    }
  }

  void forgetOpaqueTemp(const llvm::Value *tmpKey) override {
    forgetVar(tmpKey);
    auto *it = std::find(opaqueKeys.begin(), opaqueKeys.end(), tmpKey);
    if (it != opaqueKeys.end())
      opaqueKeys.erase(it);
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
          if (const auto *p = pointers.find(k))
            return *p;
          return std::nullopt;
        },
        [&](const llvm::Value *idx) { return queryInterval(idx); },
        [](const llvm::Value *, PointerAbstractValue &) {});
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
      pointers = pointers.erase(res);
    else
      pointers = pointers.set(res, pv);
  }

  void havocPtrVars(const llvm::Value *v) override {
    if (v)
      pointers = pointers.erase(v);
  }

  void havocAllMemory() override {
    regionMemory.clear();
    pointerRegionMemory.clear();
    zeroInitRegions.clear();
  }

  void havocRegionId(uint32_t regionId) override {
    regionMemory.havocRegionId(regionId);
    pointerRegionMemory.havocRegionId(regionId);
    zeroInitRegions.erase(regionId);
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
    PackedZoneState::PointerMap nextPtrs;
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

  RegionMap &regionMemoryMap() override { return regionMemory; }
  PointerRegionMap &pointerRegionMemoryMap() override {
    return pointerRegionMemory;
  }
  std::set<uint32_t> &zeroInitRegionSet() override { return zeroInitRegions; }

  void beforeInstruction() override {}
  void onRelaxOverlappingRegion(const RegionKey &) override {}
  void onUpdateOptind(const RegionKey &rk, const Interval &optIv) override {
    regionMemory.strongUpdate(rk, optIv);
  }
  void onFreshAllocResult(const llvm::CallBase *CB,
                          const PointerAbstractValue &pv, const Interval &,
                          const llvm::Value *) override {
    setPointerValue(CB, pv);
  }
  void onAllocaResult(const llvm::Value *res, const PointerAbstractValue &pv,
                      const Interval &, const llvm::Value *) override {
    setPointerValue(res, pv);
  }
  void onPtrCopy(const llvm::Value *res, const llvm::Value *,
                 const PointerAbstractValue &pv) override {
    setPointerValue(res, pv);
  }
  void onStoreNullPtr(const RegionKey &k, const Interval &valIv) override {
    regionMemory.strongUpdate(k, valIv);
  }
  void onStoreScalarSingleton(const RegionKey &k, const llvm::Value *,
                              const Interval &valIv) override {
    regionMemory.strongUpdate(k, valIv);
  }
  void onLoadScalarSingleton(const llvm::Value *res, const RegionKey &,
                             const Interval &lv) override {
    assignInterval(res, lv);
  }
  void onGepResult(const llvm::Value *res, const llvm::GetElementPtrInst &,
                   const PointerAbstractValue &, const Interval &,
                   const PointerAbstractValue &gepPtr,
                   const llvm::DataLayout &) override {
    setPointerValue(res, gepPtr);
    if (gepPtr.isDefinitelyNull())
      assignConstant(res, 0);
    else
      forgetVar(res);
  }
  Interval lookupRegionCell(const RegionKey &k) override {
    return regionMemory.lookup(k);
  }

  PackedZoneState toState(bool closeAndCheck = true) && {
    if (isBottom)
      return PackedZoneState(true);

    for (auto &kv : dirtyPacks) {
      const PackId id = kv.first;
      ZonePack &pack = kv.second;
      if (closeAndCheck && !pack.isClosed && pack.matrix.numVars() > 0) {
        if (pack.closureCache)
          pack.matrix = *pack.closureCache;
        else
          pack.matrix.strongClosureInPlace();
        pack.isClosed = true;
        pack.clearClosureCache();
      }
      if (pack.isInfeasible())
        return PackedZoneState(true);

      std::vector<std::pair<std::vector<const llvm::Value *>, PackPtr>> relPacks;
      std::vector<std::pair<const llvm::Value *, Interval>> demoted;
      if (!splitPackIntoComponents(std::move(pack), closeAndCheck, relPacks,
                                   demoted))
        return PackedZoneState(true);

      packMap.replacePackWithComponents(id, std::move(relPacks));
      for (const auto &du : demoted) {
        if (!packMap.containsPackedVar(du.first) && !du.second.isTop())
          packMap.setUnary(du.first, du.second);
      }
    }
    dirtyPacks.clear();

    PackedZoneState out;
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
// Interprocedural Call / Return Projection
//===----------------------------------------------------------------------===//

PackedZoneState projectCallState(const Transition &t,
                                 const PackedZoneState &callerState,
                                 const HeapRegionOracle *oracle,
                                 const llvm::DataLayout *dl,
                                 std::size_t maxPackSize) {
  if (callerState.isBottom() || callerState.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  if (!t.call || !t.callee)
    return callerState;

  WorkingPackedZone projected(PackedZoneState(false), maxPackSize);
  const RegionCallFrame frame(oracle, t);
  const llvm::Function *caller =
      t.source ? t.source->getParent() : (t.call ? t.call->getFunction() : nullptr);

  auto isLocalToEither = [&](const llvm::Value *v) {
    return zone_detail::isFunctionLocalValue(caller, v) ||
           zone_detail::isFunctionLocalValue(t.callee, v);
  };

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

  frame.project(callerState.regionMemory(), projected.regionMemory);
  frame.project(callerState.pointerRegionMemory(),
                projected.pointerRegionMemory);
  frame.projectZeros(callerState.zeroInitRegions(), projected.zeroInitRegions);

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
      const PointerAbstractValue pv = zone_detail::resolvePointerBase(
          actual, oracle, dl, caller,
          [&](const llvm::Value *k) { return callerState.getPointer(k); },
          [&](const llvm::Value *v) {
            return PackedZoneDomain::queryInterval(callerState, v);
          },
          [](const llvm::Value *, PointerAbstractValue &) {});
      projected.setPointerValue(&formal, frame.toCallee(pv));
      if (pv.isDefinitelyNull())
        projected.assignConstant(&formal, 0);
    } else {
      const Interval argIv =
          PackedZoneDomain::queryInterval(callerState, actual);
      if (argIv.isBottom())
        return PackedZoneState(true);
      if (!argIv.isTop())
        projected.assignInterval(&formal, argIv);
      if (actual && !llvm::isa<llvm::Constant>(actual)) {
        scalarBindings.push_back(FormalBinding{
            &formal, actual, callerState.packs().findPackId(actual)});
      }
    }
    ++actualIndex;
  }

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
        const ZoneMatrix &cm = callerPack->closedMatrix();
        if (cm.isInfeasible())
          return PackedZoneState(true);
        auto bIJ = cm.getExplicitDiff(*idxI, *idxJ);
        auto bJI = cm.getExplicitDiff(*idxJ, *idxI);
        if (!bIJ && !bJI)
          continue;
        auto pair = projected.ensureSamePack(bi.formal, bj.formal);
        if (!pair)
          continue;
        ZonePack *dstPack = projected.getMutablePack(pair->id);
        if (bIJ)
          dstPack->matrix.setMinDiff(pair->idxA, pair->idxB, *bIJ);
        if (bJI)
          dstPack->matrix.setMinDiff(pair->idxB, pair->idxA, *bJI);
        dstPack->invalidateClosureCache();
      }
    }
  }

  return std::move(projected).toState(/*closeAndCheck=*/true);
}

Interval returnedInterval(const llvm::Function &callee,
                          const PackedZoneState &calleeSummary) {
  if (!callee.empty()) {
    const llvm::Value *retSlot = &callee.getEntryBlock();
    if (calleeSummary.packs().containsPackedVar(retSlot) ||
        calleeSummary.packs().containsUnary(retSlot))
      return PackedZoneDomain::queryInterval(calleeSummary, retSlot);
  }
  Interval result = Interval::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const Interval value =
        PackedZoneDomain::queryInterval(calleeSummary, ret->getReturnValue());
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : Interval::top();
}

PointerAbstractValue returnedPointer(const llvm::Function &callee,
                                     const PackedZoneState &calleeSummary,
                                     const HeapRegionOracle *oracle,
                                     const llvm::DataLayout *dl) {
  auto resolveInSummary = [&](const llvm::Value *v) {
    return zone_detail::resolvePointerBase(
        v, oracle, dl, &callee,
        [&](const llvm::Value *k) { return calleeSummary.getPointer(k); },
        [&](const llvm::Value *x) {
          return PackedZoneDomain::queryInterval(calleeSummary, x);
        },
        [](const llvm::Value *, PointerAbstractValue &) {});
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

PackedZoneState mergeReturnState(const Transition &t,
                                 const PackedZoneState &callerState,
                                 const PackedZoneState &calleeSummary,
                                 const HeapRegionOracle *oracle,
                                 const llvm::DataLayout *dl,
                                 std::size_t maxPackSize) {
  if (callerState.isBottom() || callerState.hasAnyInfeasiblePack() ||
      calleeSummary.isBottom() || calleeSummary.hasAnyInfeasiblePack())
    return PackedZoneState(true);

  WorkingPackedZone out(callerState, maxPackSize);
  const RegionCallFrame frame(oracle, t);
  const llvm::Function *callee = t.callee;

  for (const llvm::Value *v : calleeSummary.packs().trackedVariables()) {
    if (!zone_detail::isFunctionLocalValue(callee, v))
      out.assignInterval(v, PackedZoneDomain::queryInterval(calleeSummary, v));
  }
  calleeSummary.pointers().forEach(
      [&](const llvm::Value *v, const PointerAbstractValue &pv) {
        if (!zone_detail::isFunctionLocalValue(callee, v))
          out.setPointerValue(v, frame.toCaller(pv));
      });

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
        PackedZoneState::PointerMap nextPtrs;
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
      out.setPointerValue(t.call, rp);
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
// PackedZoneDomain Public Methods
//===----------------------------------------------------------------------===//

const HeapRegionOracle *
PackedZoneDomain::resolveOracle(const llvm::Module *M) const {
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

PackedZoneState
PackedZoneDomain::applyBlockTransfer(llvm::BasicBlock *bb,
                                     const PackedZoneState &in) const {
  return applyBlockTransfer(bb, in, nullptr, nullptr);
}

PackedZoneState PackedZoneDomain::applyBlockTransfer(
    llvm::BasicBlock *bb, const PackedZoneState &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  WorkingPackedZone out(in, maxPackSize_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  zone_detail::applyBlockTransferInto(out, bb, segmentStart, stopBefore,
                                      resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/true);
}

PackedZoneState
PackedZoneDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                      const PackedZoneState &in) const {
  return applyBlockWiseHavoc(bb, in, nullptr, nullptr);
}

PackedZoneState PackedZoneDomain::applyBlockWiseHavoc(
    llvm::BasicBlock *bb, const PackedZoneState &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || in.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  WorkingPackedZone out(in, maxPackSize_);
  const llvm::Module *M =
      bb && bb->getParent() ? bb->getParent()->getParent() : nullptr;
  zone_detail::applyBlockWiseHavocInto(out, bb, segmentStart, stopBefore,
                                       resolveOracle(M));
  return std::move(out).toState(/*closeAndCheck=*/false);
}

PackedZoneState PackedZoneDomain::post(const Transition &t,
                                       const PackedZoneState &in) const {
  if (in.isBottom() || in.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  if (t.kind == TransitionKind::Marker ||
      t.kind == TransitionKind::EnterCall ||
      t.kind == TransitionKind::ReturnSummary)
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;

  WorkingPackedZone out(in, maxPackSize_);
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

PackedZoneState PackedZoneDomain::backwardPost(
    const Transition &t, const PackedZoneState &preInvariant,
    const PackedZoneState &postState) const {
  return BackwardTransfer<PackedZoneDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

PackedZoneState
PackedZoneDomain::postCall(const Transition &t,
                           const PackedZoneState &callerState) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return projectCallState(t, callerState, O, dl, maxPackSize_);
}

PackedZoneState
PackedZoneDomain::postReturn(const Transition &t,
                             const PackedZoneState &callerState,
                             const PackedZoneState &calleeSummary) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return mergeReturnState(t, callerState, calleeSummary, O, dl, maxPackSize_);
}

PackedZoneState PackedZoneDomain::assumeCondition(const PackedZoneState &in,
                                                  const llvm::Value *condition,
                                                  bool truthy) const {
  if (in.isBottom() || in.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  WorkingPackedZone out(in, maxPackSize_);
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  zone_detail::refineForConditionInto(out, condition, truthy, O, dl);
  return std::move(out).toState(/*closeAndCheck=*/true);
}

std::vector<const llvm::Value *>
PackedZoneDomain::trackedVariables(const State &state) {
  if (state.isBottom() || state.hasAnyInfeasiblePack())
    return {};
  return state.packs().trackedVariables();
}

Interval PackedZoneDomain::queryInterval(const PackedZoneState &state,
                                         const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (auto c = zone_detail::getConstant(v))
    return Interval::point(*c);
  if (state.isBottom() || state.hasAnyInfeasiblePack())
    return Interval::bottom();
  return queryStateVarInterval(state, v);
}

Interval PackedZoneDomain::queryIntervalUnchecked(const PackedZoneState &state,
                                                  const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (auto c = zone_detail::getConstant(v))
    return Interval::point(*c);
  if (state.isBottom())
    return Interval::bottom();
  return queryStateVarInterval(state, v);
}

std::optional<int64_t>
PackedZoneDomain::queryDiffBound(const PackedZoneState &state,
                                 const llvm::Value *v1,
                                 const llvm::Value *v2) {
  if (!v1 || !v2 || state.isBottom() || state.hasAnyInfeasiblePack())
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

PointerAbstractValue
PackedZoneDomain::queryPointer(const PackedZoneState &state,
                               const llvm::Value *v,
                               const HeapRegionOracle *oracle) {
  if (state.isBottom() || state.hasAnyInfeasiblePack())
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
  PointerAbstractValue pv = zone_detail::resolvePointerBase(
      v, oracle, dl, F,
      [&](const llvm::Value *k) { return state.getPointer(k); },
      [&](const llvm::Value *x) { return queryInterval(state, x); },
      [](const llvm::Value *, PointerAbstractValue &) {});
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

Interval
PackedZoneDomain::queryPtrRemainingBytes(const PackedZoneState &state,
                                         const llvm::Value *v,
                                         const HeapRegionOracle *oracle) {
  if (state.isBottom() || state.hasAnyInfeasiblePack())
    return Interval::bottom();
  const PointerAbstractValue pv = queryPointer(state, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

void PackedZoneDomain::refineInterval(PackedZoneState &state,
                                      const llvm::Value *v,
                                      const Interval &iv) {
  if (!v || llvm::isa<llvm::Constant>(v) || iv.isTop() || state.isBottom())
    return;
  if (iv.isBottom() || state.hasAnyInfeasiblePack()) {
    state = PackedZoneState(true);
    return;
  }
  if (auto idOpt = state.packs().findPackId(v)) {
    auto packPtr = state.packs().getPack(*idOpt);
    if (!packPtr)
      return;
    auto it = packPtr->varToIndex.find(v);
    if (it == packPtr->varToIndex.end())
      return;
    ZonePack updated;
    if (packPtr->isClosed) {
      updated = *packPtr;
    } else {
      updated.varToIndex = packPtr->varToIndex;
      updated.indexToVar = packPtr->indexToVar;
      updated.matrix = packPtr->closedMatrix();
      updated.isClosed = true;
    }
    bool bottom = updated.matrix.isInfeasible();
    if (!bottom)
      tightenZoneVarInterval(updated.matrix, updated.isClosed, it->second, iv,
                             bottom);
    if (bottom || updated.matrix.isInfeasible()) {
      state = PackedZoneState(true);
      return;
    }
    updated.clearClosureCache();
    updated.infeasibleCache_.store(0, std::memory_order_relaxed);
    state.packs().setPack(*idOpt, std::move(updated));
    return;
  }
  Interval cur = Interval::top();
  if (const Interval *u = state.packs().findUnary(v))
    cur = *u;
  const Interval next = cur.intersect(iv);
  if (next.isBottom()) {
    state = PackedZoneState(true);
    return;
  }
  if (!next.isTop() && !(next == cur))
    state.packs().setUnary(v, next);
}

void PackedZoneDomain::forgetScalar(PackedZoneState &state,
                                    const llvm::Value *v) {
  if (!v || state.isBottom())
    return;
  if (state.hasAnyInfeasiblePack()) {
    state = PackedZoneState(true);
    return;
  }
  if (!state.packs().containsPackedVar(v)) {
    state.packs().eraseUnary(v);
    return;
  }
  WorkingPackedZone work(state);
  if (work.isBottom) {
    state = PackedZoneState(true);
    return;
  }
  work.forgetVar(v);
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void PackedZoneDomain::renameScalars(
    PackedZoneState &state,
    const std::map<const llvm::Value *, const llvm::Value *> &renaming) {
  if (renaming.empty() || state.isBottom())
    return;
  if (state.hasAnyInfeasiblePack()) {
    state = PackedZoneState(true);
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
  WorkingPackedZone work(state);
  if (work.isBottom) {
    state = PackedZoneState(true);
    return;
  }
  for (const auto &entry : renaming) {
    if (!renaming.count(entry.second))
      work.forgetVar(entry.second);
  }
  PackedZoneState cleaned = std::move(work).toState(/*closeAndCheck=*/true);
  if (cleaned.isBottom()) {
    state = PackedZoneState(true);
    return;
  }

  auto mapVar = [&](const llvm::Value *v) -> const llvm::Value * {
    auto it = renaming.find(v);
    return it != renaming.end() ? it->second : v;
  };

  PackedZoneState::PackMap nextPacks;
  cleaned.packs().forEachUnary([&](const llvm::Value *v, const Interval &iv) {
    if (!iv.isTop())
      nextPacks.setUnary(mapVar(v), iv);
  });
  cleaned.packs().forEachPack([&](PackedZoneState::PackId,
                                  const PackedZoneState::PackMap::PackEntry &e) {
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
    ZonePack renamedPack(*e.domain);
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

void PackedZoneDomain::addConstraints(
    PackedZoneState &state, const std::vector<LinearConstraint> &constraints,
    std::size_t maxPackSize) {
  WorkingPackedZone work(state, std::max<std::size_t>(2, maxPackSize));
  if (work.isBottom) {
    state = PackedZoneState(true);
    return;
  }
  zone_detail::addConstraintsInto(work, constraints);
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void PackedZoneDomain::assignLinear(PackedZoneState &state,
                                    const llvm::Value *destination,
                                    const LinearExpression &inputExpression,
                                    std::size_t maxPackSize) {
  WorkingPackedZone work(state, std::max<std::size_t>(2, maxPackSize));
  if (work.isBottom) {
    state = PackedZoneState(true);
    return;
  }
  zone_detail::assignLinearInto(work, destination, inputExpression);
  state = std::move(work).toState(/*closeAndCheck=*/true);
}

void PackedZoneDomain::preimageAffine(PackedZoneState &post,
                                      const llvm::Value *destination,
                                      const llvm::Value *source, int sign,
                                      int64_t offset, std::size_t maxPackSize) {
  if (!destination || !source || (sign != 1 && sign != -1))
    return;
  WorkingPackedZone work(post, std::max<std::size_t>(2, maxPackSize));
  if (work.isBottom) {
    post = PackedZoneState(true);
    return;
  }
  auto projectUnary = [&](std::optional<int64_t> lo,
                          std::optional<int64_t> hi) -> Interval {
    std::optional<int64_t> pLo, pHi;
    if (sign == 1) {
      if (lo) {
        const __int128 v = static_cast<__int128>(*lo) - offset;
        if (v >= std::numeric_limits<int64_t>::min() &&
            v <= std::numeric_limits<int64_t>::max())
          pLo = static_cast<int64_t>(v);
      }
      if (hi) {
        const __int128 v = static_cast<__int128>(*hi) - offset;
        if (v >= std::numeric_limits<int64_t>::min() &&
            v <= std::numeric_limits<int64_t>::max())
          pHi = static_cast<int64_t>(v);
      }
    } else {
      if (hi) {
        const __int128 v = static_cast<__int128>(offset) - *hi;
        if (v >= std::numeric_limits<int64_t>::min() &&
            v <= std::numeric_limits<int64_t>::max())
          pLo = static_cast<int64_t>(v);
      }
      if (lo) {
        const __int128 v = static_cast<__int128>(offset) - *lo;
        if (v >= std::numeric_limits<int64_t>::min() &&
            v <= std::numeric_limits<int64_t>::max())
          pHi = static_cast<int64_t>(v);
      }
    }
    return Interval{pLo, pHi, false};
  };

  auto dstPackId = work.packMap.findPackId(destination);
  if (!dstPackId) {
    const Interval *u = work.packMap.findUnary(destination);
    if (!u)
      return;
    const Interval projIv = projectUnary(u->lo, u->hi);
    work.forgetVar(destination);
    work.tightenInterval(source, projIv);
    post = std::move(work).toState(/*closeAndCheck=*/true);
    return;
  }

  work.ensurePackClosed(*dstPackId);
  if (work.isBottom) {
    post = PackedZoneState(true);
    return;
  }

  if (destination == source) {
    ZonePack *p = work.getMutablePack(*dstPackId);
    const std::size_t idx = p->varToIndex.lookup(destination);
    const ZoneMatrix before = p->matrix;
    const Interval projIv = projectUnary(before.getLo(idx), before.getHi(idx));
    p->matrix.relaxVarInPlace(idx);
    p->matrix.tightenUnaryRaw(idx, projIv.lo, projIv.hi);
    if (sign == 1) {
      before.forEachRowEdge(idx, [&](std::size_t col, int64_t c) {
        if (col == idx)
          return;
        const __int128 val = static_cast<__int128>(c) + offset;
        if (val <= std::numeric_limits<int64_t>::max()) {
          p->matrix.setMinDiff(idx, col,
                               val < std::numeric_limits<int64_t>::min()
                                   ? std::numeric_limits<int64_t>::min()
                                   : static_cast<int64_t>(val));
        }
      });
      for (std::size_t pred : before.preds(idx)) {
        if (pred == idx)
          continue;
        if (auto c = before.getExplicitDiff(pred, idx)) {
          const __int128 val = static_cast<__int128>(*c) - offset;
          if (val <= std::numeric_limits<int64_t>::max()) {
            p->matrix.setMinDiff(pred, idx,
                                 val < std::numeric_limits<int64_t>::min()
                                     ? std::numeric_limits<int64_t>::min()
                                     : static_cast<int64_t>(val));
          }
        }
      }
    }
    p->invalidateClosureCache();
    post = std::move(work).toState(/*closeAndCheck=*/true);
    return;
  }

  if (sign == 1) {
    if (auto pair = work.ensureSamePack(destination, source)) {
      work.ensurePackClosed(pair->id);
      if (work.isBottom) {
        post = PackedZoneState(true);
        return;
      }
      ZonePack *p = work.getMutablePack(pair->id);
      const ZoneMatrix before = p->matrix;
      const Interval projIv =
          projectUnary(before.getLo(pair->idxA), before.getHi(pair->idxA));
      p->matrix.tightenUnaryRaw(pair->idxB, projIv.lo, projIv.hi);
      before.forEachRowEdge(pair->idxA, [&](std::size_t col, int64_t c) {
        if (col == pair->idxA || col == pair->idxB)
          return;
        const __int128 val = static_cast<__int128>(c) + offset;
        if (val <= std::numeric_limits<int64_t>::max()) {
          p->matrix.setMinDiff(pair->idxB, col,
                               val < std::numeric_limits<int64_t>::min()
                                   ? std::numeric_limits<int64_t>::min()
                                   : static_cast<int64_t>(val));
        }
      });
      for (std::size_t pred : before.preds(pair->idxA)) {
        if (pred == pair->idxA || pred == pair->idxB)
          continue;
        if (auto c = before.getExplicitDiff(pred, pair->idxA)) {
          const __int128 val = static_cast<__int128>(*c) - offset;
          if (val <= std::numeric_limits<int64_t>::max()) {
            p->matrix.setMinDiff(pred, pair->idxB,
                                 val < std::numeric_limits<int64_t>::min()
                                     ? std::numeric_limits<int64_t>::min()
                                     : static_cast<int64_t>(val));
          }
        }
      }
      p->invalidateClosureCache();
      work.forgetVar(destination);
      post = std::move(work).toState(/*closeAndCheck=*/true);
      return;
    }
  }

  const Interval dstIv = work.queryInterval(destination);
  const Interval projIv = projectUnary(dstIv.lo, dstIv.hi);
  work.forgetVar(destination);
  work.tightenInterval(source, projIv);
  post = std::move(work).toState(/*closeAndCheck=*/true);
}

std::vector<RegionKey>
PackedZoneDomain::trackedRegionMemory(const PackedZoneState &state) {
  std::set<RegionKey> keys;
  for (const auto &entry : state.regionMemory().entries())
    keys.insert(entry.first);
  return {keys.begin(), keys.end()};
}

Interval PackedZoneDomain::queryRegionMemory(const PackedZoneState &state,
                                             const RegionKey &key) {
  if (state.isBottom() || state.hasAnyInfeasiblePack())
    return Interval::bottom();
  if (!key.isValid())
    return Interval::top();
  return state.regionMemory().lookup(key);
}

void PackedZoneDomain::refineRegionMemory(PackedZoneState &state,
                                          const RegionKey &key,
                                          const Interval &interval) {
  if (!key.isValid() || interval.isTop())
    return;
  if (state.isBottom() || state.hasAnyInfeasiblePack() || interval.isBottom()) {
    state = PackedZoneState(true);
    return;
  }
  const Interval refined = state.regionMemory().lookup(key).intersect(interval);
  if (refined.isBottom()) {
    state = PackedZoneState(true);
    return;
  }
  state.regionMemory().refineCellWithFn(
      key, refined,
      [](const Interval &a, const Interval &b) { return a.intersect(b); });
}

PackedZoneState PackedZoneDomain::forget(State s, const llvm::Value *v) const {
  if (s.isBottom() || s.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  if (!v)
    return s;
  s.setPointer(v, PointerAbstractValue::top());
  if (!s.packs().containsPackedVar(v)) {
    s.packs().eraseUnary(v);
    return s;
  }
  WorkingPackedZone work(s, maxPackSize_);
  if (work.isBottom)
    return PackedZoneState(true);
  work.forgetVar(v);
  return std::move(work).toState(/*closeAndCheck=*/true);
}

PackedZoneState PackedZoneDomain::forget(
    State s, const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom() || s.hasAnyInfeasiblePack())
    return PackedZoneState(true);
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
  WorkingPackedZone work(s, maxPackSize_);
  if (work.isBottom)
    return PackedZoneState(true);
  for (const llvm::Value *v : vars) {
    if (v)
      work.forgetVar(v);
  }
  return std::move(work).toState(/*closeAndCheck=*/true);
}

PackedZoneState PackedZoneDomain::project(
    State s, const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom() || s.hasAnyInfeasiblePack())
    return PackedZoneState(true);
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

PackedZoneState PackedZoneDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || s.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  if (names.empty())
    return s;

  renameScalars(s, names);
  if (s.isBottom())
    return PackedZoneState(true);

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

PackedZoneState PackedZoneDomain::expand(State s, const llvm::Value *var,
                                         const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || s.hasAnyInfeasiblePack())
    return PackedZoneState(true);
  if (var == newVar)
    return s;

  s = forget(std::move(s), newVar);
  if (auto pv = s.getPointer(var))
    s.setPointer(newVar, *pv);

  if (const Interval *u = s.packs().findUnary(var)) {
    if (u->isBottom())
      return PackedZoneState(true);
    if (!u->isTop())
      s.packs().setUnary(newVar, *u);
    return s;
  }

  auto idOpt = s.packs().findPackId(var);
  if (!idOpt)
    return s;

  WorkingPackedZone work(s, maxPackSize_);
  if (work.isBottom)
    return PackedZoneState(true);
  work.ensurePackClosed(*idOpt);
  if (work.isBottom)
    return PackedZoneState(true);

  const ZonePack *cp = work.getConstPack(*idOpt);
  if (!cp)
    return std::move(work).toState(/*closeAndCheck=*/true);
  if (cp->varToIndex.size() + 1 > maxPackSize_) {
    const Interval iv = cp->queryInterval(var);
    if (iv.isBottom())
      return PackedZoneState(true);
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
    return PackedZoneState(true);

  ZonePack *p = work.getMutablePack(*idOpt);
  const ZoneMatrix before = p->matrix;
  p->matrix.tightenUnaryRaw(dstIdx, before.getLo(srcIdx), before.getHi(srcIdx));
  before.forEachRowEdge(srcIdx, [&](std::size_t col, int64_t c) {
    if (col != srcIdx && col != dstIdx)
      p->matrix.setMinDiff(dstIdx, col, c);
  });
  for (std::size_t pred : before.preds(srcIdx)) {
    if (pred == srcIdx || pred == dstIdx)
      continue;
    if (auto c = before.getExplicitDiff(pred, srcIdx))
      p->matrix.setMinDiff(pred, dstIdx, *c);
  }
  p->invalidateClosureCache();
  return std::move(work).toState(/*closeAndCheck=*/true);
}

PackedZoneState PackedZoneDomain::minimize(State s) const {
  if (s.isBottom() || s.hasAnyInfeasiblePack())
    return PackedZoneState(true);

  std::vector<const llvm::Value *> topUnary;
  s.packs().forEachUnary([&](const llvm::Value *v, const Interval &iv) {
    if (iv.isTop())
      topUnary.push_back(v);
  });
  for (const llvm::Value *v : topUnary)
    s.packs().eraseUnary(v);

  std::vector<const llvm::Value *> topPtrs;
  s.pointers().forEach([&](const llvm::Value *v, const PointerAbstractValue &pv) {
    if (pv.isTop())
      topPtrs.push_back(v);
  });
  for (const llvm::Value *v : topPtrs)
    s.setPointer(v, PointerAbstractValue::top());

  std::vector<PackedZoneState::PackId> dirtyIds;
  s.packs().forEachPack([&](PackedZoneState::PackId id,
                            const PackedZoneState::PackMap::PackEntry &e) {
    if (!e.domain || !e.domain->isClosed ||
        e.domain->matrix.numVars() > e.domain->varToIndex.size() ||
        e.domain->matrix.connectedComponents().size() != 1 ||
        e.domain->varToIndex.size() <= 1) {
      dirtyIds.push_back(id);
    }
  });
  if (dirtyIds.empty())
    return s;

  WorkingPackedZone work(s, maxPackSize_);
  if (work.isBottom)
    return PackedZoneState(true);
  for (PackedZoneState::PackId id : dirtyIds) {
    if (ZonePack *p = work.getMutablePack(id))
      p->matrix.shrinkToFit();
  }
  return std::move(work).toState(/*closeAndCheck=*/true);
}

} // namespace plasma
} // namespace lotus
