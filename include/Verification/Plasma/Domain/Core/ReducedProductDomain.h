//===-- Verification/Plasma/Domain/Core/ReducedProductDomain.h --------------===//
//
// Generic policy-driven ReducedDomainProduct (modeled on Crab's
// reduced_numerical_domain_product2) and built-in machine-integer reduction
// policies for Plasma abstract domains.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// Status returned by ReducedDomainProduct reduction fixpoint iterations.
enum class ReducedProductStatus {
  FixedPoint,
  Bottom,
  BudgetExhausted,
};

/// Result metadata for ReducedDomainProduct::reduceWithStatus.
struct ReducedProductReductionResult {
  ReducedProductStatus status = ReducedProductStatus::FixedPoint;
  std::size_t steps = 0;
};

namespace reduced_product_detail {

//--- C++17 SFINAE detection traits -------------------------------------------

template <typename D, typename = void>
struct HasTrackedVariables : std::false_type {};
template <typename D>
struct HasTrackedVariables<
    D, std::void_t<decltype(D::trackedVariables(
           std::declval<const typename D::State &>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryInterval : std::false_type {};
template <typename D>
struct HasQueryInterval<
    D, std::void_t<decltype(D::queryInterval(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryPointer : std::false_type {};
template <typename D>
struct HasQueryPointer<
    D, std::void_t<decltype(D::queryPointer(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const HeapRegionOracle *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasAssumeCondition : std::false_type {};
template <typename D>
struct HasAssumeCondition<
    D, std::void_t<decltype(std::declval<const D &>().assumeCondition(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename D, typename LabelT, typename = void>
struct HasBackwardPost : std::false_type {};
template <typename D, typename LabelT>
struct HasBackwardPost<
    D, LabelT,
    std::void_t<decltype(std::declval<const D &>().backwardPost(
        std::declval<const LabelT &>(), std::declval<const typename D::State &>(),
        std::declval<const typename D::State &>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasSupportsBackwardPost : std::false_type {};
template <typename D>
struct HasSupportsBackwardPost<
    D, std::void_t<decltype(std::declval<const D &>().supportsBackwardPost())>>
    : std::true_type {};

template <typename P, typename S1, typename S2, typename = void>
struct HasReduceSubset : std::false_type {};
template <typename P, typename S1, typename S2>
struct HasReduceSubset<
    P, S1, S2,
    std::void_t<decltype(std::declval<const P &>().reduceSubset(
        std::declval<S1 &>(), std::declval<S2 &>(),
        std::declval<const llvm::SmallVectorImpl<const llvm::Value *> &>(),
        std::declval<std::size_t>()))>> : std::true_type {};

template <typename S, typename = void> struct HasSetBottom : std::false_type {};
template <typename S>
struct HasSetBottom<S, std::void_t<decltype(std::declval<S &>().setBottom(
                           std::declval<bool>()))>> : std::true_type {};

template <typename S> void markBottomIfPossible(S &s) {
  if constexpr (HasSetBottom<S>::value) {
    s.setBottom(true);
  }
}

template <typename S1, typename S2>
void markBottomIfPossible(std::pair<S1, S2> &p) {
  markBottomIfPossible(p.first);
  markBottomIfPossible(p.second);
}

inline bool isTrackedIntVar(const llvm::Value *v) {
  return v != nullptr && !llvm::isa<llvm::Constant>(v) &&
         v->getType()->isIntegerTy() &&
         v->getType()->getIntegerBitWidth() >= 1 &&
         v->getType()->getIntegerBitWidth() <= 64;
}

inline bool isOctagonBottom(const OctagonState &s) {
  return s.isBottom() || s.hasNegativeSelfLoop();
}

inline bool isPackedOctagonBottom(const PackedOctagonState &s) {
  return s.isBottom() || s.hasAnyNegativeSelfLoop();
}

inline bool isZoneBottom(const ZoneState &s) {
  return s.isBottom() || s.isInfeasible();
}

inline bool isPackedZoneBottom(const PackedZoneState &s) {
  return s.isBottom() || s.hasAnyInfeasiblePack();
}

/// Deterministic bounded worklist over tracked integer variables.
struct VarWorklist {
  llvm::SmallVector<const llvm::Value *, 32> queue;
  std::size_t head = 0;
  llvm::SmallDenseSet<const llvm::Value *, 32> inQueue;

  void push(const llvm::Value *v) {
    if (!isTrackedIntVar(v))
      return;
    if (inQueue.insert(v).second)
      queue.push_back(v);
  }

  template <typename Range> void pushAll(const Range &vars) {
    for (const llvm::Value *v : vars)
      push(v);
  }

  bool empty() const { return head >= queue.size(); }

  const llvm::Value *pop() {
    const llvm::Value *v = queue[head++];
    inQueue.erase(v);
    return v;
  }
};

/// Re-enqueue every Octagon-tracked variable whose interval tightened since
/// the last snapshot (propagating transitive DBM closure changes).
template <typename MapT>
inline void enqueueChangedOctagonVars(const OctagonState &oct, MapT &cachedIv,
                                      VarWorklist &worklist) {
  for (const auto &entry : oct.varToIndex()) {
    const llvm::Value *u = entry.first;
    if (!isTrackedIntVar(u))
      continue;
    const Interval cur = OctagonDomain::queryIntervalUnchecked(oct, u);
    auto it = cachedIv.find(u);
    if (it == cachedIv.end() || !(it->second == cur)) {
      cachedIv[u] = cur;
      worklist.push(u);
    }
  }
  for (const auto &entry : oct.overflowIntervals()) {
    const llvm::Value *u = entry.first;
    if (!isTrackedIntVar(u))
      continue;
    const Interval &cur = entry.second;
    auto it = cachedIv.find(u);
    if (it == cachedIv.end() || !(it->second == cur)) {
      cachedIv[u] = cur;
      worklist.push(u);
    }
  }
}

/// Re-enqueue only variables in `v`'s relational pack whose interval tightened
/// after refining `v` in `PackedOctagonState` (O(|pack|) instead of O(N)).
template <typename MapT>
inline void enqueueChangedPackedOctagonVars(const PackedOctagonState &po,
                                            const llvm::Value *v,
                                            MapT &cachedIv,
                                            VarWorklist &worklist) {
  auto packId = po.packs().findPackId(v);
  if (!packId)
    return;
  auto pack = po.packs().getPack(*packId);
  if (!pack)
    return;
  for (const llvm::Value *u : pack->indexToVar) {
    if (!isTrackedIntVar(u))
      continue;
    const Interval cur = pack->queryInterval(u);
    auto it = cachedIv.find(u);
    if (it == cachedIv.end() || !(it->second == cur)) {
      cachedIv[u] = cur;
      worklist.push(u);
    }
  }
}

/// Re-enqueue only variables in `v`'s relational pack whose interval tightened
/// after refining `v` in `PackedZoneState` (O(|pack|) instead of O(N)).
template <typename MapT>
inline void enqueueChangedPackedZoneVars(const PackedZoneState &pz,
                                         const llvm::Value *v,
                                         MapT &cachedIv,
                                         VarWorklist &worklist) {
  auto packId = pz.packs().findPackId(v);
  if (!packId)
    return;
  auto pack = pz.packs().getPack(*packId);
  if (!pack)
    return;
  for (const llvm::Value *u : pack->indexToVar) {
    if (!isTrackedIntVar(u))
      continue;
    const Interval cur = pack->queryInterval(u);
    auto it = cachedIv.find(u);
    if (it == cachedIv.end() || !(it->second == cur)) {
      cachedIv[u] = cur;
      worklist.push(u);
    }
  }
}

/// Re-enqueue every Gauge-tracked variable referencing any counter whose bound
/// changed between \p beforeCounters and `gauge.counterBounds()`.
inline void enqueueChangedGaugeCounterVars(
    const GaugeState &gauge,
    const std::map<uintptr_t, Interval> &beforeCounters,
    VarWorklist &worklist) {
  std::set<uintptr_t> changedCounters;
  for (const auto &kv : gauge.counterBounds()) {
    auto it = beforeCounters.find(kv.first);
    if (it == beforeCounters.end() || !(it->second == kv.second))
      changedCounters.insert(kv.first);
  }
  if (changedCounters.empty())
    return;
  for (const auto &kv : gauge.values()) {
    bool depends = false;
    for (const auto &t : kv.second.lb.coeffs) {
      if (changedCounters.count(t.first)) {
        depends = true;
        break;
      }
    }
    if (!depends) {
      for (const auto &t : kv.second.ub.coeffs) {
        if (changedCounters.count(t.first)) {
          depends = true;
          break;
        }
      }
    }
    if (depends)
      worklist.push(kv.first);
  }
}

struct StateToken {
  std::uint64_t a = 0;
  std::uint64_t b = 0;
  bool valid = false;

  bool operator==(const StateToken &o) const noexcept {
    return valid && o.valid && a == o.a && b == o.b;
  }
};

template <typename S> inline StateToken extractStateToken(const S &) noexcept {
  return {};
}
template <>
inline StateToken
extractStateToken<OctagonState>(const OctagonState &s) noexcept {
  if (s.isBottom())
    return {};
  return {s.storageId(), 0, true};
}
template <>
inline StateToken
extractStateToken<PackedOctagonState>(const PackedOctagonState &s) noexcept {
  if (s.isBottom())
    return {};
  return {s.packs().packTable().rootId(), s.packs().unaryMap().rootId(), true};
}
template <>
inline StateToken
extractStateToken<ZoneState>(const ZoneState &s) noexcept {
  if (s.isBottom())
    return {};
  return {s.storageId(), 0, true};
}
template <>
inline StateToken
extractStateToken<PackedZoneState>(const PackedZoneState &s) noexcept {
  if (s.isBottom())
    return {};
  return {s.packs().packTable().rootId(), s.packs().unaryMap().rootId(), true};
}
template <>
inline StateToken
extractStateToken<SplitWrappedIntervalState>(
    const SplitWrappedIntervalState &s) noexcept {
  if (s.isBottom())
    return {};
  return {s.valuesVersion(), 0, true};
}
template <>
inline StateToken
extractStateToken<KnownBitsState>(const KnownBitsState &s) noexcept {
  if (s.isBottom())
    return {};
  return {s.valuesVersion(), 0, true};
}
template <>
inline StateToken
extractStateToken<ReducedSplitWrappedKnownBitsState>(
    const ReducedSplitWrappedKnownBitsState &s) noexcept {
  if (s.isBottom() || !s.isReduced)
    return {};
  return {s.splitWrapped.valuesVersion(), s.knownBits.valuesVersion(), true};
}

struct ReducedPairCache {
  struct Slot {
    std::uint64_t tag = 0;
    StateToken t1{};
    StateToken t2{};
  };
  static constexpr std::size_t kSets = 1024;
  static constexpr std::size_t kWays = 4;
  Slot slots[kSets][kWays]{};
  std::uint8_t nextVictim[kSets]{};

  static std::size_t indexFor(std::uint64_t tag, const StateToken &t1,
                              const StateToken &t2) noexcept {
    std::uint64_t h = tag * 0x9e3779b97f4a7c15ULL;
    h ^= t1.a + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= t1.b + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= t2.a + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= t2.b + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return static_cast<std::size_t>(h & (kSets - 1));
  }

  static ReducedPairCache &tls() noexcept {
    thread_local ReducedPairCache instance;
    return instance;
  }

  bool contains(std::uint64_t tag, const StateToken &t1,
                const StateToken &t2) const noexcept {
    if (!t1.valid || !t2.valid)
      return false;
    const auto &way = slots[indexFor(tag, t1, t2)];
    for (std::size_t w = 0; w < kWays; ++w) {
      if (way[w].tag == tag && way[w].t1 == t1 && way[w].t2 == t2)
        return true;
    }
    return false;
  }

  void insert(std::uint64_t tag, const StateToken &t1,
              const StateToken &t2) noexcept {
    if (!t1.valid || !t2.valid)
      return;
    const std::size_t idx = indexFor(tag, t1, t2);
    auto &way = slots[idx];
    for (std::size_t w = 0; w < kWays; ++w) {
      if (way[w].tag == tag && way[w].t1 == t1 && way[w].t2 == t2)
        return;
    }
    const std::size_t v = nextVictim[idx];
    nextVictim[idx] = static_cast<std::uint8_t>((v + 1) & (kWays - 1));
    way[v] = Slot{tag, t1, t2};
  }
};

template <typename S>
inline void collectDeltaVarsFromState1(
    const S & /*prev*/, const S & /*next*/,
    llvm::SmallVectorImpl<const llvm::Value *> & /*seeds*/) {}

inline Interval octVarIntervalFast(const OctagonState &s,
                                   const OctagonMatrix &closed,
                                   const llvm::Value *v) {
  auto it = s.varToIndex().find(v);
  if (it != s.varToIndex().end()) {
    const std::size_t idx = it->second;
    if (2 * idx + 1 >= closed.dim())
      return Interval::top();
    std::pair<bool, int64_t> l{false, 0};
    std::pair<bool, int64_t> h{false, 0};
    if (closed.isSparseClosed()) {
      l = closed.rawUnary(2 * idx);
      h = closed.rawUnary(2 * idx + 1);
    } else {
      if (auto opt = closed.get(2 * idx, 2 * idx + 1))
        l = {true, *opt};
      if (auto opt = closed.get(2 * idx + 1, 2 * idx))
        h = {true, *opt};
    }
    auto floorHalf = [](int64_t x) -> int64_t {
      return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
    };
    std::optional<int64_t> lo, hi;
    if (l.first)
      lo = -floorHalf(l.second);
    if (h.first)
      hi = floorHalf(h.second);
    if (lo && hi && *lo > *hi)
      return Interval::bottom();
    return Interval{lo, hi, false};
  }
  if (auto ov = s.getOverflowInterval(v))
    return *ov;
  return Interval::top();
}

template <>
inline void collectDeltaVarsFromState1<OctagonState>(
    const OctagonState &prev, const OctagonState &next,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (prev.storageId() == next.storageId())
    return;
  const OctagonMatrix &cPrev = prev.closedMatrix();
  const OctagonMatrix &cNext = next.closedMatrix();
  const bool prevRaw = cPrev.isSparseClosed();
  const bool nextRaw = cNext.isSparseClosed();
  std::size_t matchedPrevVars = 0;
  std::size_t matchedPrevOv = 0;
  const auto &prevVMap = prev.varToIndex();
  const auto &nextVMap = next.varToIndex();
  const auto &prevOvMap = prev.overflowIntervals();
  const auto &nextOvMap = next.overflowIntervals();

  for (const auto &kv : nextVMap) {
    const llvm::Value *v = kv.first;
    auto pit = prevVMap.find(v);
    if (pit != prevVMap.end()) {
      ++matchedPrevVars;
      if (!isTrackedIntVar(v))
        continue;
      if (prevRaw && nextRaw && 2 * kv.second + 1 < cNext.dim() &&
          2 * pit->second + 1 < cPrev.dim()) {
        if (cNext.rawUnary(2 * kv.second) == cPrev.rawUnary(2 * pit->second) &&
            cNext.rawUnary(2 * kv.second + 1) ==
                cPrev.rawUnary(2 * pit->second + 1))
          continue;
      }
      if (!(octVarIntervalFast(next, cNext, v) ==
            octVarIntervalFast(prev, cPrev, v)))
        seeds.push_back(v);
      continue;
    }
    if (!isTrackedIntVar(v))
      continue;
    auto oit = prevOvMap.find(v);
    if (oit != prevOvMap.end()) {
      ++matchedPrevOv;
      if (!(octVarIntervalFast(next, cNext, v) == oit->second))
        seeds.push_back(v);
    } else if (!octVarIntervalFast(next, cNext, v).isTop()) {
      seeds.push_back(v);
    }
  }
  for (const auto &kv : nextOvMap) {
    const llvm::Value *v = kv.first;
    if (nextVMap.count(v) != 0)
      continue;
    auto oit = prevOvMap.find(v);
    if (oit != prevOvMap.end()) {
      ++matchedPrevOv;
      if (!isTrackedIntVar(v))
        continue;
      if (prevVMap.count(v) == 0) {
        if (!(kv.second == oit->second))
          seeds.push_back(v);
        continue;
      }
    }
    if (!isTrackedIntVar(v))
      continue;
    auto pit = prevVMap.find(v);
    if (pit != prevVMap.end()) {
      ++matchedPrevVars;
      if (!(kv.second == octVarIntervalFast(prev, cPrev, v)))
        seeds.push_back(v);
    } else if (!kv.second.isTop()) {
      seeds.push_back(v);
    }
  }
  if (matchedPrevVars < prevVMap.size()) {
    for (const auto &kv : prevVMap) {
      const llvm::Value *v = kv.first;
      if (!isTrackedIntVar(v) || nextVMap.count(v) != 0 ||
          nextOvMap.count(v) != 0)
        continue;
      if (!octVarIntervalFast(prev, cPrev, v).isTop())
        seeds.push_back(v);
    }
  }
  if (matchedPrevOv < prevOvMap.size()) {
    for (const auto &kv : prevOvMap) {
      const llvm::Value *v = kv.first;
      if (!isTrackedIntVar(v) || prevVMap.count(v) != 0 ||
          nextVMap.count(v) != 0 || nextOvMap.count(v) != 0)
        continue;
      if (!kv.second.isTop())
        seeds.push_back(v);
    }
  }
}

template <>
inline void collectDeltaVarsFromState1<PackedOctagonState>(
    const PackedOctagonState &prev, const PackedOctagonState &next,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (!prev.packs().samePacksRoot(next.packs())) {
    std::vector<PackedOctagonState::PackId> diffPrev, diffNext;
    prev.packs().findDifferingPacks(next.packs(), diffPrev, diffNext);
    for (auto id : diffNext) {
      if (auto vars = next.packs().packVars(id))
        seeds.append(vars->begin(), vars->end());
    }
    for (auto id : diffPrev) {
      if (auto vars = prev.packs().packVars(id))
        seeds.append(vars->begin(), vars->end());
    }
  }
  if (!prev.packs().unaryMap().sameRoot(next.packs().unaryMap())) {
    prev.packs().unaryMap().forEachDiff(
        next.packs().unaryMap(),
        [&](const llvm::Value *v, const Interval &) { seeds.push_back(v); },
        [&](const llvm::Value *v, const Interval &) { seeds.push_back(v); },
        [&](const llvm::Value *v, const Interval &a, const Interval &b) {
          if (!(a == b))
            seeds.push_back(v);
        });
  }
}

template <typename S>
inline void collectJoinDeltaVarsFromState1(
    const S &prev, const S &next,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  collectDeltaVarsFromState1(prev, next, seeds);
}

template <>
inline void collectJoinDeltaVarsFromState1<OctagonState>(
    const OctagonState &a, const OctagonState &r,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (a.storageId() == r.storageId())
    return;
  const OctagonMatrix &cA = a.closedMatrix();
  const OctagonMatrix &cR = r.closedMatrix();
  for (const auto &kv : r.varToIndex()) {
    const llvm::Value *v = kv.first;
    if (!isTrackedIntVar(v))
      continue;
    if (!(octVarIntervalFast(r, cR, v) == octVarIntervalFast(a, cA, v)))
      seeds.push_back(v);
  }
  for (const auto &kv : r.overflowIntervals()) {
    const llvm::Value *v = kv.first;
    if (!isTrackedIntVar(v) || r.varToIndex().count(v) != 0)
      continue;
    if (!(kv.second == octVarIntervalFast(a, cA, v)))
      seeds.push_back(v);
  }
}

template <>
inline void collectJoinDeltaVarsFromState1<PackedOctagonState>(
    const PackedOctagonState &a, const PackedOctagonState &r,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (!a.packs().samePacksRoot(r.packs())) {
    r.packs().packTable().forEachDiff(
        a.packs().packTable(),
        [&](PackedOctagonState::PackId,
            const PackedOctagonState::PackMap::PackEntry &er) {
          if (er.vars)
            seeds.append(er.vars->begin(), er.vars->end());
        },
        [&](PackedOctagonState::PackId,
            const PackedOctagonState::PackMap::PackEntry &) {},
        [&](PackedOctagonState::PackId,
            const PackedOctagonState::PackMap::PackEntry &er,
            const PackedOctagonState::PackMap::PackEntry &ea) {
          if (!er.sameIdentity(ea) && er.vars)
            seeds.append(er.vars->begin(), er.vars->end());
        });
  }
  if (!a.packs().unaryMap().sameRoot(r.packs().unaryMap())) {
    r.packs().unaryMap().forEachDiff(
        a.packs().unaryMap(),
        [&](const llvm::Value *v, const Interval &) { seeds.push_back(v); },
        [&](const llvm::Value *, const Interval &) {},
        [&](const llvm::Value *v, const Interval &vr, const Interval &va) {
          if (!(vr == va))
            seeds.push_back(v);
        });
  }
}

inline Interval zoneVarIntervalFast(const ZoneState &s,
                                    const ZoneMatrix &closed,
                                    const llvm::Value *v) {
  auto it = s.varToIndex().find(v);
  if (it != s.varToIndex().end()) {
    const std::size_t idx = it->second;
    if (idx >= closed.numVars())
      return Interval::top();
    const auto lo = closed.getLo(idx);
    const auto hi = closed.getHi(idx);
    if (lo && hi && *lo > *hi)
      return Interval::bottom();
    return Interval{lo, hi, false};
  }
  if (auto ov = s.getOverflowInterval(v))
    return *ov;
  return Interval::top();
}

template <>
inline void collectDeltaVarsFromState1<ZoneState>(
    const ZoneState &prev, const ZoneState &next,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (prev.storageId() == next.storageId())
    return;
  const ZoneMatrix &cPrev = prev.closedMatrix();
  const ZoneMatrix &cNext = next.closedMatrix();
  const bool prevRaw = cPrev.isSparseClosed();
  const bool nextRaw = cNext.isSparseClosed();
  std::size_t matchedPrevVars = 0;
  std::size_t matchedPrevOv = 0;
  const auto &prevVMap = prev.varToIndex();
  const auto &nextVMap = next.varToIndex();
  const auto &prevOvMap = prev.overflowIntervals();
  const auto &nextOvMap = next.overflowIntervals();

  for (const auto &kv : nextVMap) {
    const llvm::Value *v = kv.first;
    auto pit = prevVMap.find(v);
    if (pit != prevVMap.end()) {
      ++matchedPrevVars;
      if (!isTrackedIntVar(v))
        continue;
      if (prevRaw && nextRaw && kv.second < cNext.numVars() &&
          pit->second < cPrev.numVars()) {
        if (cNext.rawLo(kv.second) == cPrev.rawLo(pit->second) &&
            cNext.rawHi(kv.second) == cPrev.rawHi(pit->second))
          continue;
      }
      if (!(zoneVarIntervalFast(next, cNext, v) ==
            zoneVarIntervalFast(prev, cPrev, v)))
        seeds.push_back(v);
      continue;
    }
    if (!isTrackedIntVar(v))
      continue;
    auto oit = prevOvMap.find(v);
    if (oit != prevOvMap.end()) {
      ++matchedPrevOv;
      if (!(zoneVarIntervalFast(next, cNext, v) == oit->second))
        seeds.push_back(v);
    } else if (!zoneVarIntervalFast(next, cNext, v).isTop()) {
      seeds.push_back(v);
    }
  }
  for (const auto &kv : nextOvMap) {
    const llvm::Value *v = kv.first;
    if (nextVMap.count(v) != 0)
      continue;
    auto oit = prevOvMap.find(v);
    if (oit != prevOvMap.end()) {
      ++matchedPrevOv;
      if (!isTrackedIntVar(v))
        continue;
      if (prevVMap.count(v) == 0) {
        if (!(kv.second == oit->second))
          seeds.push_back(v);
        continue;
      }
    }
    if (!isTrackedIntVar(v))
      continue;
    auto pit = prevVMap.find(v);
    if (pit != prevVMap.end()) {
      ++matchedPrevVars;
      if (!(kv.second == zoneVarIntervalFast(prev, cPrev, v)))
        seeds.push_back(v);
    } else if (!kv.second.isTop()) {
      seeds.push_back(v);
    }
  }
  if (matchedPrevVars < prevVMap.size()) {
    for (const auto &kv : prevVMap) {
      const llvm::Value *v = kv.first;
      if (!isTrackedIntVar(v) || nextVMap.count(v) != 0 ||
          nextOvMap.count(v) != 0)
        continue;
      if (!zoneVarIntervalFast(prev, cPrev, v).isTop())
        seeds.push_back(v);
    }
  }
  if (matchedPrevOv < prevOvMap.size()) {
    for (const auto &kv : prevOvMap) {
      const llvm::Value *v = kv.first;
      if (!isTrackedIntVar(v) || prevVMap.count(v) != 0 ||
          nextVMap.count(v) != 0 || nextOvMap.count(v) != 0)
        continue;
      if (!kv.second.isTop())
        seeds.push_back(v);
    }
  }
}

template <>
inline void collectDeltaVarsFromState1<PackedZoneState>(
    const PackedZoneState &prev, const PackedZoneState &next,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (!prev.packs().samePacksRoot(next.packs())) {
    std::vector<PackedZoneState::PackId> diffPrev, diffNext;
    prev.packs().findDifferingPacks(next.packs(), diffPrev, diffNext);
    for (auto id : diffNext) {
      if (auto vars = next.packs().packVars(id))
        seeds.append(vars->begin(), vars->end());
    }
    for (auto id : diffPrev) {
      if (auto vars = prev.packs().packVars(id))
        seeds.append(vars->begin(), vars->end());
    }
  }
  if (!prev.packs().unaryMap().sameRoot(next.packs().unaryMap())) {
    prev.packs().unaryMap().forEachDiff(
        next.packs().unaryMap(),
        [&](const llvm::Value *v, const Interval &) { seeds.push_back(v); },
        [&](const llvm::Value *v, const Interval &) { seeds.push_back(v); },
        [&](const llvm::Value *v, const Interval &a, const Interval &b) {
          if (!(a == b))
            seeds.push_back(v);
        });
  }
}

template <>
inline void collectJoinDeltaVarsFromState1<ZoneState>(
    const ZoneState &a, const ZoneState &r,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (a.storageId() == r.storageId())
    return;
  const ZoneMatrix &cA = a.closedMatrix();
  const ZoneMatrix &cR = r.closedMatrix();
  for (const auto &kv : r.varToIndex()) {
    const llvm::Value *v = kv.first;
    if (!isTrackedIntVar(v))
      continue;
    if (!(zoneVarIntervalFast(r, cR, v) == zoneVarIntervalFast(a, cA, v)))
      seeds.push_back(v);
  }
  for (const auto &kv : r.overflowIntervals()) {
    const llvm::Value *v = kv.first;
    if (!isTrackedIntVar(v) || r.varToIndex().count(v) != 0)
      continue;
    if (!(kv.second == zoneVarIntervalFast(a, cA, v)))
      seeds.push_back(v);
  }
}

template <>
inline void collectJoinDeltaVarsFromState1<PackedZoneState>(
    const PackedZoneState &a, const PackedZoneState &r,
    llvm::SmallVectorImpl<const llvm::Value *> &seeds) {
  if (!a.packs().samePacksRoot(r.packs())) {
    r.packs().packTable().forEachDiff(
        a.packs().packTable(),
        [&](PackedZoneState::PackId,
            const PackedZoneState::PackMap::PackEntry &er) {
          if (er.vars)
            seeds.append(er.vars->begin(), er.vars->end());
        },
        [&](PackedZoneState::PackId,
            const PackedZoneState::PackMap::PackEntry &) {},
        [&](PackedZoneState::PackId,
            const PackedZoneState::PackMap::PackEntry &er,
            const PackedZoneState::PackMap::PackEntry &ea) {
          if (!er.sameIdentity(ea) && er.vars)
            seeds.append(er.vars->begin(), er.vars->end());
        });
  }
  if (!a.packs().unaryMap().sameRoot(r.packs().unaryMap())) {
    r.packs().unaryMap().forEachDiff(
        a.packs().unaryMap(),
        [&](const llvm::Value *v, const Interval &) { seeds.push_back(v); },
        [&](const llvm::Value *, const Interval &) {},
        [&](const llvm::Value *v, const Interval &vr, const Interval &va) {
          if (!(vr == va))
            seeds.push_back(v);
        });
  }
}

} // namespace reduced_product_detail

//===----------------------------------------------------------------------===//
// Generic Policy-Driven ReducedDomainProduct
//===----------------------------------------------------------------------===//

/// Generic policy-driven reduced product of two Plasma AbstractDomains.
///
/// Modeled on Crab's `reduced_numerical_domain_product2`:
/// - `join`, `meet`, `narrow`, `narrowWithThresholds`, `post`, `postCall`,
///   `postReturn`, and `assumeCondition` apply `ReductionPolicyT` after
///   component-wise operations.
/// - `widen` and `widenWithThresholds` intentionally SKIP reduction to
///   guarantee ascending-chain termination.
/// - Bottom is canonicalized across both components whenever either component
///   becomes bottom.
template <typename LabelT, typename Domain1T, typename Domain2T,
          typename ReductionPolicyT>
class ReducedDomainProduct final
    : public AbstractDomain<
          LabelT,
          std::pair<typename Domain1T::State, typename Domain2T::State>> {
public:
  using Label = LabelT;
  using Domain1 = Domain1T;
  using Domain2 = Domain2T;
  using Policy = ReductionPolicyT;
  using State1 = typename Domain1T::State;
  using State2 = typename Domain2T::State;
  using State = std::pair<State1, State2>;
  using ReductionStatus = ReducedProductStatus;
  using ReductionResult = ReducedProductReductionResult;

  static constexpr std::size_t kDefaultReductionBudget = 4096;

  /// Borrow existing domain instances (zero-overhead reference binding).
  ReducedDomainProduct(const Domain1T &d1, const Domain2T &d2,
                       ReductionPolicyT policy = ReductionPolicyT{})
      : d1_(&d1), d2_(&d2), policy_(std::move(policy)) {}

  /// Default-construct owning domain instances when both domains are
  /// default-constructible.
  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<std::is_default_constructible_v<D1> &&
                                 std::is_default_constructible_v<D2>,
                             int> = 0>
  explicit ReducedDomainProduct(ReductionPolicyT policy = ReductionPolicyT{})
      : owned1_(std::in_place), owned2_(std::in_place), d1_(&*owned1_),
        d2_(&*owned2_), policy_(std::move(policy)) {}

  ReducedDomainProduct(const ReducedDomainProduct &other)
      : owned1_(other.owned1_), owned2_(other.owned2_),
        d1_(owned1_ ? &*owned1_ : other.d1_),
        d2_(owned2_ ? &*owned2_ : other.d2_), policy_(other.policy_) {}

  ReducedDomainProduct(ReducedDomainProduct &&other) noexcept(
      std::is_nothrow_move_constructible_v<std::optional<Domain1T>> &&
      std::is_nothrow_move_constructible_v<std::optional<Domain2T>> &&
      std::is_nothrow_move_constructible_v<ReductionPolicyT>)
      : owned1_(std::move(other.owned1_)), owned2_(std::move(other.owned2_)),
        d1_(owned1_ ? &*owned1_ : other.d1_),
        d2_(owned2_ ? &*owned2_ : other.d2_),
        policy_(std::move(other.policy_)) {}

  ReducedDomainProduct &operator=(const ReducedDomainProduct &other) {
    if (this != &other) {
      owned1_ = other.owned1_;
      owned2_ = other.owned2_;
      d1_ = owned1_ ? &*owned1_ : other.d1_;
      d2_ = owned2_ ? &*owned2_ : other.d2_;
      policy_ = other.policy_;
    }
    return *this;
  }

  ReducedDomainProduct &operator=(ReducedDomainProduct &&other) noexcept(
      std::is_nothrow_move_assignable_v<std::optional<Domain1T>> &&
      std::is_nothrow_move_assignable_v<std::optional<Domain2T>> &&
      std::is_nothrow_move_assignable_v<ReductionPolicyT>) {
    if (this != &other) {
      owned1_ = std::move(other.owned1_);
      owned2_ = std::move(other.owned2_);
      d1_ = owned1_ ? &*owned1_ : other.d1_;
      d2_ = owned2_ ? &*owned2_ : other.d2_;
      policy_ = std::move(other.policy_);
    }
    return *this;
  }

  const Domain1T &firstDomain() const { return *d1_; }
  const Domain2T &secondDomain() const { return *d2_; }
  const ReductionPolicyT &policy() const { return policy_; }

  //--- Reduction interface ---------------------------------------------------

  ReductionResult
  reduceWithStatus(State &s,
                   std::size_t maxSteps = kDefaultReductionBudget) const {
    if (isBottom(s)) {
      s = bottom();
      return {ReductionStatus::Bottom, 0};
    }
    ReductionResult res = policy_.reduce(s.first, s.second, maxSteps);
    if (res.status == ReductionStatus::Bottom || isBottom(s)) {
      s = bottom();
      res.status = ReductionStatus::Bottom;
    } else if (res.status == ReductionStatus::FixedPoint) {
      recordReducedPair(s);
    }
    return res;
  }

  void reduce(State &s) const { (void)reduceWithStatus(s); }

  State reduced(State s) const {
    reduce(s);
    return s;
  }

  //--- AbstractDomain lattice operations -------------------------------------

  State top() const override { return {d1_->top(), d2_->top()}; }
  State bottom() const override { return {d1_->bottom(), d2_->bottom()}; }

  bool isBottom(const State &s) const override {
    return d1_->isBottom(s.first) || d2_->isBottom(s.second);
  }

  bool isTop(const State &s) const override {
    return !isBottom(s) && d1_->isTop(s.first) && d2_->isTop(s.second);
  }

  bool isEqBottom(const State &s) const override {
    return d1_->isEqBottom(s.first) || d2_->isEqBottom(s.second);
  }

  State alpha(const State &s) const override {
    if (isBottom(s))
      return bottom();
    return {d1_->alpha(s.first), d2_->alpha(s.second)};
  }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return d1_->leq(a.first, b.first) && d2_->leq(a.second, b.second);
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a)) {
      if (isBottom(b))
        return bottom();
      if constexpr (reduced_product_detail::HasReduceSubset<
                        ReductionPolicyT, State1, State2>::value) {
        if (isKnownReducedPair(b))
          return b;
      }
      State r = b;
      reduce(r);
      return r;
    }
    if (isBottom(b)) {
      if constexpr (reduced_product_detail::HasReduceSubset<
                        ReductionPolicyT, State1, State2>::value) {
        if (isKnownReducedPair(a))
          return a;
      }
      State r = a;
      reduce(r);
      return r;
    }
    if constexpr (reduced_product_detail::HasReduceSubset<
                      ReductionPolicyT, State1, State2>::value) {
      if (isKnownReducedPair(a) && isKnownReducedPair(b)) {
        reduced_product_detail::VarTouchScope scope;
        State r{d1_->join(a.first, b.first), d2_->join(a.second, b.second)};
        if (isBottom(r))
          return bottom();
        reduced_product_detail::collectJoinDeltaVarsFromState1(a.first, r.first,
                                                               scope.touched);
        const ReductionResult res = policy_.reduceSubset(
            r.first, r.second, scope.touched, kDefaultReductionBudget);
        if (res.status == ReductionStatus::Bottom || isBottom(r))
          return bottom();
        if (res.status == ReductionStatus::FixedPoint)
          recordReducedPair(r);
        return r;
      }
    }
    State r{d1_->join(a.first, b.first), d2_->join(a.second, b.second)};
    reduce(r);
    return r;
  }

  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    State r{d1_->meet(a.first, b.first), d2_->meet(a.second, b.second)};
    reduce(r);
    return r;
  }

  bool supportsMeet() const override {
    return d1_->supportsMeet() && d2_->supportsMeet();
  }

  /// Widening intentionally skips `reduce()` to guarantee ascending-chain
  /// termination.
  State widen(const State &prev, const State &next) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {d1_->widen(prev.first, next.first),
            d2_->widen(prev.second, next.second)};
  }

  /// Threshold widening intentionally skips `reduce()` to guarantee
  /// ascending-chain termination.
  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {d1_->widenWithThresholds(prev.first, next.first, thresholds),
            d2_->widenWithThresholds(prev.second, next.second, thresholds)};
  }

  State narrow(const State &prev, const State &next) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    State r{d1_->narrow(prev.first, next.first),
            d2_->narrow(prev.second, next.second)};
    reduce(r);
    return r;
  }

  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    State r{d1_->narrowWithThresholds(prev.first, next.first, thresholds),
            d2_->narrowWithThresholds(prev.second, next.second, thresholds)};
    reduce(r);
    return r;
  }

  bool supportsNarrowing() const override {
    return d1_->supportsNarrowing() || d2_->supportsNarrowing();
  }

  bool prefersImmediateInterpolationWidening() const override {
    return d1_->prefersImmediateInterpolationWidening() ||
           d2_->prefersImmediateInterpolationWidening();
  }

  bool supportsSplitBlockTransfer() const override {
    return d1_->supportsSplitBlockTransfer() &&
           d2_->supportsSplitBlockTransfer();
  }

  //--- Transfer operations ---------------------------------------------------

  State post(const Label &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    if constexpr (reduced_product_detail::HasReduceSubset<
                      ReductionPolicyT, State1, State2>::value) {
      const auto inTok1 = reduced_product_detail::extractStateToken(in.first);
      const auto inTok2 = reduced_product_detail::extractStateToken(in.second);
      const bool inReduced =
          inTok1.valid && inTok2.valid &&
          (reduced_product_detail::ReducedPairCache::tls().contains(
               policyTag(), inTok1, inTok2) ||
           (d1_->isTop(in.first) && d2_->isTop(in.second)));
      if (inReduced) {
        reduced_product_detail::VarTouchScope scope;
        State r{d1_->post(t, in.first), d2_->post(t, in.second)};
        if (isBottom(r))
          return bottom();
        const auto outTok1 = reduced_product_detail::extractStateToken(r.first);
        const auto outTok2 = reduced_product_detail::extractStateToken(r.second);
        if (outTok1 == inTok1 && outTok2 == inTok2) {
          recordReducedPair(r);
          return r;
        }
        reduced_product_detail::collectDeltaVarsFromState1(in.first, r.first,
                                                           scope.touched);
        const ReductionResult res = policy_.reduceSubset(
            r.first, r.second, scope.touched, kDefaultReductionBudget);
        if (res.status == ReductionStatus::Bottom || isBottom(r))
          return bottom();
        if (res.status == ReductionStatus::FixedPoint)
          recordReducedPair(r);
        return r;
      }
    }
    State r{d1_->post(t, in.first), d2_->post(t, in.second)};
    reduce(r);
    return r;
  }

  State postCall(const Label &t, const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    State r{d1_->postCall(t, callerState.first),
            d2_->postCall(t, callerState.second)};
    reduce(r);
    return r;
  }

  State postCall(const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    State r{static_cast<const AbstractDomain<Label, State1> *>(d1_)->postCall(
                callerState.first),
            static_cast<const AbstractDomain<Label, State2> *>(d2_)->postCall(
                callerState.second)};
    reduce(r);
    return r;
  }

  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    State r{d1_->postReturn(t, callerState.first, calleeSummary.first),
            d2_->postReturn(t, callerState.second, calleeSummary.second)};
    reduce(r);
    return r;
  }

  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    State r{
        static_cast<const AbstractDomain<Label, State1> *>(d1_)->postReturn(
            callerState.first, calleeSummary.first),
        static_cast<const AbstractDomain<Label, State2> *>(d2_)->postReturn(
            callerState.second, calleeSummary.second)};
    reduce(r);
    return r;
  }

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(in))
      return bottom();
    if constexpr (reduced_product_detail::HasReduceSubset<
                      ReductionPolicyT, State1, State2>::value) {
      const auto inTok1 = reduced_product_detail::extractStateToken(in.first);
      const auto inTok2 = reduced_product_detail::extractStateToken(in.second);
      const bool inReduced =
          inTok1.valid && inTok2.valid &&
          (reduced_product_detail::ReducedPairCache::tls().contains(
               policyTag(), inTok1, inTok2) ||
           (d1_->isTop(in.first) && d2_->isTop(in.second)));
      if (inReduced) {
        reduced_product_detail::VarTouchScope scope;
        State1 s1 = in.first;
        State2 s2 = in.second;
        if constexpr (reduced_product_detail::HasAssumeCondition<
                          Domain1T>::value)
          s1 = d1_->assumeCondition(in.first, condition, truthy);
        if constexpr (reduced_product_detail::HasAssumeCondition<
                          Domain2T>::value)
          s2 = d2_->assumeCondition(in.second, condition, truthy);
        State r{std::move(s1), std::move(s2)};
        if (isBottom(r))
          return bottom();
        const auto outTok1 = reduced_product_detail::extractStateToken(r.first);
        const auto outTok2 = reduced_product_detail::extractStateToken(r.second);
        if (outTok1 == inTok1 && outTok2 == inTok2) {
          recordReducedPair(r);
          return r;
        }
        reduced_product_detail::collectDeltaVarsFromState1(in.first, r.first,
                                                           scope.touched);
        const ReductionResult res = policy_.reduceSubset(
            r.first, r.second, scope.touched, kDefaultReductionBudget);
        if (res.status == ReductionStatus::Bottom || isBottom(r))
          return bottom();
        if (res.status == ReductionStatus::FixedPoint)
          recordReducedPair(r);
        return r;
      }
    }
    State1 s1 = in.first;
    State2 s2 = in.second;
    if constexpr (reduced_product_detail::HasAssumeCondition<Domain1T>::value)
      s1 = d1_->assumeCondition(in.first, condition, truthy);
    if constexpr (reduced_product_detail::HasAssumeCondition<Domain2T>::value)
      s2 = d2_->assumeCondition(in.second, condition, truthy);
    State r{std::move(s1), std::move(s2)};
    reduce(r);
    return r;
  }

  bool supportsBackwardPost() const override {
    bool res = false;
    if constexpr (reduced_product_detail::HasSupportsBackwardPost<
                      Domain1T>::value)
      res = res || d1_->supportsBackwardPost();
    if constexpr (reduced_product_detail::HasSupportsBackwardPost<
                      Domain2T>::value)
      res = res || d2_->supportsBackwardPost();
    return res;
  }

  State backwardPost(const Label &t, const State &preInvariant,
                     const State &postState) const override {
    if (isBottom(preInvariant) || isBottom(postState))
      return bottom();
    State1 s1 = preInvariant.first;
    State2 s2 = preInvariant.second;
    if constexpr (reduced_product_detail::HasBackwardPost<Domain1T,
                                                          LabelT>::value)
      s1 = d1_->backwardPost(t, preInvariant.first, postState.first);
    if constexpr (reduced_product_detail::HasBackwardPost<Domain2T,
                                                          LabelT>::value)
      s2 = d2_->backwardPost(t, preInvariant.second, postState.second);
    State r{std::move(s1), std::move(s2)};
    reduce(r);
    return r;
  }

  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<domain_transform::HasForgetVar<D1>::value &&
                                 domain_transform::HasForgetVar<D2>::value,
                             int> = 0>
  State forget(State s, const llvm::Value *v) const {
    if (isBottom(s))
      return bottom();
    State r{d1_->forget(std::move(s.first), v),
            d2_->forget(std::move(s.second), v)};
    reduce(r);
    return r;
  }

  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<domain_transform::HasForgetVars<D1>::value &&
                                 domain_transform::HasForgetVars<D2>::value,
                             int> = 0>
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    if (isBottom(s))
      return bottom();
    State r{d1_->forget(std::move(s.first), vars),
            d2_->forget(std::move(s.second), vars)};
    reduce(r);
    return r;
  }

  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<domain_transform::HasProject<D1>::value &&
                                 domain_transform::HasProject<D2>::value,
                             int> = 0>
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    if (isBottom(s))
      return bottom();
    State r{d1_->project(std::move(s.first), keep),
            d2_->project(std::move(s.second), keep)};
    reduce(r);
    return r;
  }

  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<domain_transform::HasRename<D1>::value &&
                                 domain_transform::HasRename<D2>::value,
                             int> = 0>
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s))
      return bottom();
    State r{d1_->rename(std::move(s.first), names),
            d2_->rename(std::move(s.second), names)};
    reduce(r);
    return r;
  }

  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<domain_transform::HasExpand<D1>::value &&
                                 domain_transform::HasExpand<D2>::value,
                             int> = 0>
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s))
      return bottom();
    State r{d1_->expand(std::move(s.first), var, newVar),
            d2_->expand(std::move(s.second), var, newVar)};
    reduce(r);
    return r;
  }

  template <typename D1 = Domain1T, typename D2 = Domain2T,
            std::enable_if_t<domain_transform::HasMinimize<D1>::value &&
                                 domain_transform::HasMinimize<D2>::value,
                             int> = 0>
  State minimize(State s) const {
    if (isBottom(s))
      return bottom();
    reduce(s);
    if (isBottom(s))
      return bottom();
    State r{d1_->minimize(std::move(s.first)),
            d2_->minimize(std::move(s.second))};
    return isBottom(r) ? bottom() : r;
  }

  bool supportsForget() const override {
    return d1_->supportsForget() || d2_->supportsForget();
  }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    if (isBottom(s))
      return bottom();
    State r{d1_->supportsForget() ? d1_->forgetVars(std::move(s.first), vars)
                                  : std::move(s.first),
            d2_->supportsForget() ? d2_->forgetVars(std::move(s.second), vars)
                                  : std::move(s.second)};
    reduce(r);
    return r;
  }

  bool supportsProject() const override {
    return d1_->supportsProject() || d2_->supportsProject();
  }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    if (isBottom(s))
      return bottom();
    State r{d1_->supportsProject() ? d1_->projectVars(std::move(s.first), keep)
                                   : std::move(s.first),
            d2_->supportsProject() ? d2_->projectVars(std::move(s.second), keep)
                                   : std::move(s.second)};
    reduce(r);
    return r;
  }

  bool supportsRename() const override {
    return d1_->supportsRename() || d2_->supportsRename();
  }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    if (isBottom(s))
      return bottom();
    State r{d1_->supportsRename() ? d1_->renameVars(std::move(s.first), names)
                                  : std::move(s.first),
            d2_->supportsRename() ? d2_->renameVars(std::move(s.second), names)
                                  : std::move(s.second)};
    reduce(r);
    return r;
  }

  bool supportsExpand() const override {
    return d1_->supportsExpand() || d2_->supportsExpand();
  }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    if (isBottom(s))
      return bottom();
    State r{d1_->supportsExpand()
                ? d1_->expandVar(std::move(s.first), var, newVar)
                : std::move(s.first),
            d2_->supportsExpand()
                ? d2_->expandVar(std::move(s.second), var, newVar)
                : std::move(s.second)};
    reduce(r);
    return r;
  }

  bool supportsMinimize() const override {
    return d1_->supportsMinimize() || d2_->supportsMinimize();
  }
  State minimizeState(State s) const override {
    if (isBottom(s))
      return bottom();
    reduce(s);
    if (isBottom(s))
      return bottom();
    State r{d1_->supportsMinimize() ? d1_->minimizeState(std::move(s.first))
                                    : std::move(s.first),
            d2_->supportsMinimize() ? d2_->minimizeState(std::move(s.second))
                                    : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }

  //--- Static query helpers --------------------------------------------------

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::set<const llvm::Value *, std::less<const llvm::Value *>> seen;
    if constexpr (reduced_product_detail::HasTrackedVariables<Domain1T>::value) {
      for (const llvm::Value *v : Domain1T::trackedVariables(state.first))
        seen.insert(v);
    }
    if constexpr (reduced_product_detail::HasTrackedVariables<Domain2T>::value) {
      for (const llvm::Value *v : Domain2T::trackedVariables(state.second))
        seen.insert(v);
    }
    return {seen.begin(), seen.end()};
  }

  static Interval queryInterval(const State &state, const llvm::Value *v) {
    Interval iv = Interval::top();
    if constexpr (reduced_product_detail::HasQueryInterval<Domain1T>::value) {
      iv = iv.intersect(Domain1T::queryInterval(state.first, v));
      if (iv.isBottom())
        return Interval::bottom();
    }
    if constexpr (reduced_product_detail::HasQueryInterval<Domain2T>::value) {
      iv = iv.intersect(Domain2T::queryInterval(state.second, v));
    }
    return iv;
  }

  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    PointerAbstractValue ptr = PointerAbstractValue::top();
    if constexpr (reduced_product_detail::HasQueryPointer<Domain1T>::value) {
      ptr = ptr.narrow(Domain1T::queryPointer(state.first, v, oracle));
      if (ptr.isBottom())
        return PointerAbstractValue::bottom();
    }
    if constexpr (reduced_product_detail::HasQueryPointer<Domain2T>::value) {
      ptr = ptr.narrow(Domain2T::queryPointer(state.second, v, oracle));
    }
    return ptr;
  }

private:
  static std::uint64_t policyTag() noexcept {
    static const char kAnchor = 0;
    return static_cast<std::uint64_t>(reinterpret_cast<uintptr_t>(&kAnchor));
  }

  bool isKnownReducedPair(const State &s) const noexcept {
    const auto tok1 = reduced_product_detail::extractStateToken(s.first);
    const auto tok2 = reduced_product_detail::extractStateToken(s.second);
    return tok1.valid && tok2.valid &&
           (reduced_product_detail::ReducedPairCache::tls().contains(
                policyTag(), tok1, tok2) ||
            (d1_->isTop(s.first) && d2_->isTop(s.second)));
  }

  void recordReducedPair(const State &s) const noexcept {
    const auto t1 = reduced_product_detail::extractStateToken(s.first);
    const auto t2 = reduced_product_detail::extractStateToken(s.second);
    reduced_product_detail::ReducedPairCache::tls().insert(policyTag(), t1, t2);
  }

  std::optional<Domain1T> owned1_;
  std::optional<Domain2T> owned2_;
  const Domain1T *d1_ = nullptr;
  const Domain2T *d2_ = nullptr;
  ReductionPolicyT policy_{};
};

//===----------------------------------------------------------------------===//
// Built-in Machine-Integer Reduction Policies
//===----------------------------------------------------------------------===//

/// No-op reduction policy (pure Cartesian product with canonicalized bottom).
struct NoOpReductionPolicy {
  template <typename S1, typename S2>
  ReducedProductReductionResult reduce(S1 & /*s1*/, S2 & /*s2*/,
                                       std::size_t /*maxSteps*/) const {
    return {ReducedProductStatus::FixedPoint, 0};
  }
};

/// Bidirectional reduction between OctagonState and SplitWrappedIntervalState.
///
/// - Tightens Octagon unary bounds from `SplitWrappedInterval::toSignedInterval()`
///   and propagates transitive DBM closure tightenings back through the worklist.
/// - Tightens SplitWrappedInterval from `OctagonDomain::queryInterval()` so
///   variables that wrap retain tight split hemispheres while non-wrapping
///   variables keep full relational octagon invariants.
struct OctagonSplitWrappedReduction {
  ReducedProductReductionResult reduce(OctagonState &oct,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    return reduceImpl(oct, sw, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(OctagonState &oct, SplitWrappedIntervalState &sw,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(oct, sw, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(OctagonState &oct, SplitWrappedIntervalState &sw,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      oct.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isOctagonBottom(oct) || sw.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> octIvCache;
    std::vector<const llvm::Value *> idxToVar;
    std::size_t idxToVarMatrixVars = 0;
    auto ensureIdxToVar = [&]() {
      const std::size_t nVars = oct.matrix().numVars();
      if (idxToVar.size() == nVars && idxToVarMatrixVars == nVars)
        return;
      idxToVar.assign(nVars, nullptr);
      for (const auto &kv : oct.varToIndex()) {
        if (kv.second < nVars)
          idxToVar[kv.second] = kv.first;
      }
      idxToVarMatrixVars = nVars;
    };
    llvm::SmallVector<const llvm::Value *, 16> compOtherVars;
    auto prepareComponentSnapshot = [&](const llvm::Value *v) -> bool {
      compOtherVars.clear();
      auto vIt = oct.varToIndex().find(v);
      if (vIt == oct.varToIndex().end() ||
          !oct.matrix().hasBinaryConstraintOnVar(vIt->second))
        return false;
      ensureIdxToVar();
      const OctagonMatrix &closed = oct.closedMatrix();
      const std::size_t nVars = closed.numVars();
      llvm::SmallVector<std::size_t, 16> queue;
      llvm::SmallDenseSet<std::size_t, 16> visited;
      visited.insert(vIt->second);
      queue.push_back(vIt->second);
      for (std::size_t head = 0; head < queue.size(); ++head) {
        const std::size_t cur = queue[head];
        for (int sv = 0; sv < 2; ++sv) {
          const std::size_t node = 2 * cur + sv;
          closed.forEachRowEntry(node, [&](std::size_t col, int64_t) {
            const std::size_t nb = col / 2;
            if (nb < nVars && visited.insert(nb).second)
              queue.push_back(nb);
          });
          for (std::size_t r : closed.preds(node)) {
            const std::size_t nb = r / 2;
            if (nb < nVars && visited.insert(nb).second)
              queue.push_back(nb);
          }
        }
      }
      for (std::size_t k = 1; k < queue.size(); ++k) {
        const std::size_t uIdx = queue[k];
        const llvm::Value *u = (uIdx < idxToVar.size()) ? idxToVar[uIdx] : nullptr;
        if (!u || !isTrackedIntVar(u))
          continue;
        compOtherVars.push_back(u);
        if (octIvCache.find(u) == octIvCache.end())
          octIvCache.try_emplace(u, octVarIntervalFast(oct, closed, u));
      }
      return !compOtherVars.empty();
    };
    auto enqueueChangedComponent = [&]() {
      if (compOtherVars.empty())
        return;
      const OctagonMatrix &closed = oct.closedMatrix();
      for (const llvm::Value *u : compOtherVars) {
        const Interval cur = octVarIntervalFast(oct, closed, u);
        auto it = octIvCache.find(u);
        if (it == octIvCache.end() || !(it->second == cur)) {
          octIvCache[u] = cur;
          worklist.push(u);
        }
      }
      idxToVar.clear();
    };

    std::size_t steps = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar = [&](const llvm::Value *v,
                          const SplitWrappedInterval &swVal) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      if (swVal.isBottom())
        return StepStatus::Bottom;
      Interval octIv = OctagonDomain::queryIntervalUnchecked(oct, v);
      if (octIv.isBottom())
        return StepStatus::Bottom;

      // SplitWrapped -> Octagon (via exact signed hull).
      bool octChanged = false;
      bool hasCompPeers = false;
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return StepStatus::Bottom;
      if (!swSignedIv.isTop()) {
        const Interval combined = octIv.intersect(swSignedIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == octIv)) {
          hasCompPeers = prepareComponentSnapshot(v);
          OctagonDomain::refineInterval(oct, v, combined);
          if (oct.isBottom())
            return StepStatus::Bottom;
          octIv = OctagonDomain::queryIntervalUnchecked(oct, v);
          if (octIv.isBottom())
            return StepStatus::Bottom;
          idxToVar.clear();
          octChanged = true;
        }
      }
      octIvCache[v] = octIv;

      // Octagon -> SplitWrapped.
      bool swChanged = false;
      if (!octIv.isTop() &&
          (v->getType()->getIntegerBitWidth() == 1 || !(swSignedIv == octIv))) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, octIv);
        if (sw.isBottom())
          return StepStatus::Bottom;
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return StepStatus::Bottom;
        swChanged = (swAfter != swVal);
      }

      if (octChanged && hasCompPeers)
        enqueueChangedComponent();
      if (swChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = sw;
      const OctagonState octSnap = oct;
      const auto &swVals = swSnap.values();

      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swVal =
            (kv.second.width() == w)
                ? kv.second
                : SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        const StepStatus st = processVar(v, swVal);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : octSnap.varToIndex()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
          continue;
        const StepStatus st = processVar(
            v, SplitWrappedInterval::top(v->getType()->getIntegerBitWidth()));
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : octSnap.overflowIntervals()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
          continue;
        const StepStatus st = processVar(
            v, SplitWrappedInterval::top(v->getType()->getIntegerBitWidth()));
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st =
          processVar(v, SplitWrappedIntervalDomain::querySplitWrapped(sw, v));
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between OctagonState and KnownBitsState.
///
/// - Tightens Octagon unary bounds from `KnownBitsValue::toSignedInterval()`.
/// - Tightens KnownBits from `KnownBitsValue::fromConstantRange(toRange(octIv, w))`.
struct OctagonKnownBitsReduction {
  ReducedProductReductionResult reduce(OctagonState &oct, KnownBitsState &kb,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      oct.setBottom(true);
      kb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isOctagonBottom(oct) || kb.isBottom())
      return failBottom(0);

    const KnownBitsState kbSnap = kb;
    const OctagonState octSnap = oct;
    const auto &kbVals = kbSnap.values();

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> octIvCache;
    auto snapshotOctIfNeeded = [&](const llvm::Value *excludeVar) {
      for (const auto &kv : oct.varToIndex()) {
        const llvm::Value *u = kv.first;
        if (u != excludeVar && isTrackedIntVar(u) &&
            octIvCache.find(u) == octIvCache.end()) {
          octIvCache.try_emplace(u, OctagonDomain::queryIntervalUnchecked(oct, u));
        }
      }
      for (const auto &kv : oct.overflowIntervals()) {
        const llvm::Value *u = kv.first;
        if (u != excludeVar && isTrackedIntVar(u) &&
            octIvCache.find(u) == octIvCache.end()) {
          octIvCache.try_emplace(u, kv.second);
        }
      }
    };

    std::size_t steps = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar = [&](const llvm::Value *v,
                          const KnownBitsValue &kbVal) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();
      if (kbVal.isBottom())
        return StepStatus::Bottom;
      Interval octIv = OctagonDomain::queryIntervalUnchecked(oct, v);
      if (octIv.isBottom())
        return StepStatus::Bottom;

      // KnownBits -> Octagon.
      bool octChanged = false;
      const Interval kbIv = kbVal.toSignedInterval();
      if (kbIv.isBottom())
        return StepStatus::Bottom;
      if (!kbIv.isTop()) {
        const Interval combined = octIv.intersect(kbIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == octIv)) {
          snapshotOctIfNeeded(v);
          OctagonDomain::refineInterval(oct, v, combined);
          if (oct.isBottom())
            return StepStatus::Bottom;
          octIv = OctagonDomain::queryIntervalUnchecked(oct, v);
          if (octIv.isBottom())
            return StepStatus::Bottom;
          octChanged = true;
        }
      }
      octIvCache[v] = octIv;

      // Octagon -> KnownBits (via llvm::ConstantRange).
      bool kbChanged = false;
      if (!octIv.isTop()) {
        const llvm::ConstantRange cr = machine_integer::toRange(octIv, width);
        if (cr.isEmptySet())
          return StepStatus::Bottom;
        const KnownBitsValue fromOct = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue met = kbVal.meet(fromOct);
        if (met.isBottom())
          return StepStatus::Bottom;
        if (met != kbVal) {
          KnownBitsDomain::refineKnownBits(kb, v, met);
          if (kb.isBottom())
            return StepStatus::Bottom;
          kbChanged = true;
        }
      }

      if (octChanged)
        enqueueChangedOctagonVars(oct, octIvCache, worklist);
      if (kbChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    for (const auto &kv : kbVals) {
      const llvm::Value *v = kv.first;
      if (!isTrackedIntVar(v))
        continue;
      const unsigned w = v->getType()->getIntegerBitWidth();
      const KnownBitsValue kbVal =
          (kv.second.bitWidth() == w) ? kv.second
                                      : KnownBitsDomain::queryKnownBits(kb, v);
      const StepStatus st = processVar(v, kbVal);
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    for (const auto &kv : octSnap.varToIndex()) {
      const llvm::Value *v = kv.first;
      if (!isTrackedIntVar(v) || kbVals.find(v) != kbVals.end())
        continue;
      const StepStatus st =
          processVar(v, KnownBitsValue::top(v->getType()->getIntegerBitWidth()));
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    for (const auto &kv : octSnap.overflowIntervals()) {
      const llvm::Value *v = kv.first;
      if (!isTrackedIntVar(v) || kbVals.find(v) != kbVals.end())
        continue;
      const StepStatus st =
          processVar(v, KnownBitsValue::top(v->getType()->getIntegerBitWidth()));
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st = processVar(v, KnownBitsDomain::queryKnownBits(kb, v));
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between GaugeState and SplitWrappedIntervalState.
///
/// - Tightens Gauge variables AND referenced loop counters from
///   `SplitWrappedInterval::toSignedInterval()`, propagating counter tightenings
///   to every dependent Gauge variable in the worklist.
/// - Tightens SplitWrappedInterval from `GaugeDomain::queryInterval()`.
struct GaugeSplitWrappedReduction {
  ReducedProductReductionResult reduce(GaugeState &gauge,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      gauge.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (gauge.isBottom() || sw.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    for (const auto &kv : gauge.values())
      worklist.push(kv.first);
    for (const auto &kv : sw.values())
      worklist.push(kv.first);

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      if (swVal.isBottom())
        return failBottom(steps);
      Interval gaugeIv = GaugeDomain::queryInterval(gauge, v);
      if (gaugeIv.isBottom())
        return failBottom(steps);

      // SplitWrapped -> Gauge (including symbolic counter refinement).
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return failBottom(steps);
      if (!swSignedIv.isTop()) {
        const Interval combined = gaugeIv.intersect(swSignedIv);
        if (combined.isBottom())
          return failBottom(steps);
        if (!(combined == gaugeIv)) {
          const auto countersBefore = gauge.counterBounds();
          GaugeDomain::refineInterval(gauge, v, combined);
          if (gauge.isBottom())
            return failBottom(steps);
          enqueueChangedGaugeCounterVars(gauge, countersBefore, worklist);
        }
      }

      // Gauge -> SplitWrapped.
      gaugeIv = GaugeDomain::queryInterval(gauge, v);
      if (gaugeIv.isBottom())
        return failBottom(steps);
      if (!gaugeIv.isTop()) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, gaugeIv);
        if (sw.isBottom())
          return failBottom(steps);
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return failBottom(steps);
        if (swAfter != swVal)
          worklist.push(v);
      }
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between SplitWrappedIntervalState and CongruenceState.
///
/// - Uses `SplitWrappedInterval::reduceWithCongruence` directly per hemisphere
///   (never converting lossily through a single signed Interval).
/// - Extracts singleton (and exact 2-point) congruences from SplitWrappedInterval
///   back into CongruenceState.
struct SplitWrappedCongruenceReduction {
  ReducedProductReductionResult reduce(SplitWrappedIntervalState &sw,
                                       CongruenceState &cong,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      sw.setBottom(true);
      cong.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (sw.isBottom() || cong.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    for (const auto &kv : sw.values())
      worklist.push(kv.first);
    for (const auto &kv : cong.values())
      worklist.push(kv.first);

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();
      SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      Congruence congVal = CongruenceDomain::queryCongruence(cong, v);
      if (swVal.isBottom() || congVal.isBottom())
        return failBottom(steps);

      // Congruence -> SplitWrapped (direct per-hemisphere reduction).
      if (!congVal.isTop()) {
        const SplitWrappedInterval reducedSw =
            swVal.reduceWithCongruence(congVal);
        if (reducedSw.isBottom())
          return failBottom(steps);
        if (reducedSw != swVal) {
          sw.set(v, reducedSw);
          if (sw.isBottom())
            return failBottom(steps);
          swVal = reducedSw;
        }
      }

      // SplitWrapped -> Congruence (exact singleton or 2-point extraction).
      Congruence extracted = Congruence::top();
      if (swVal.isSingleton()) {
        const int64_t val =
            (width == 1)
                ? static_cast<int64_t>(swVal.singletonBits() & 1)
                : SplitWrappedInterval::signExtend(swVal.singletonBits(),
                                                   width);
        extracted = Congruence::constant(val);
      } else if (swVal.hasH0() && swVal.hasH1() &&
                 swVal.lo0() == swVal.hi0() && swVal.lo1() == swVal.hi1() &&
                 width > 1) {
        const int64_t v0 =
            SplitWrappedInterval::signExtend(swVal.lo0(), width);
        const int64_t v1 =
            SplitWrappedInterval::signExtend(swVal.lo1(), width);
        extracted = Congruence::constant(v0).join(Congruence::constant(v1));
      }
      if (!extracted.isTop()) {
        const Congruence met = congVal.meet(extracted);
        if (met.isBottom())
          return failBottom(steps);
        if (met != congVal) {
          cong.set(v, met);
          if (cong.isBottom())
            return failBottom(steps);
          worklist.push(v);
        }
      }
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between SplitWrappedIntervalState and KnownBitsState
/// via `SplitWrappedInterval::reduceWithKnownBits`.
struct SplitWrappedKnownBitsReduction {
  ReducedProductReductionResult reduce(SplitWrappedIntervalState &sw,
                                       KnownBitsState &kb,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      sw.setBottom(true);
      kb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (sw.isBottom() || kb.isBottom())
      return failBottom(0);

    VarWorklist worklist;
    for (const auto &kv : sw.values())
      worklist.push(kv.first);
    for (const auto &kv : kb.values())
      worklist.push(kv.first);

    std::size_t steps = 0;
    while (!worklist.empty()) {
      if (steps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, steps};
      const llvm::Value *v = worklist.pop();
      ++steps;

      SplitWrappedInterval swVal =
          SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
      KnownBitsValue kbVal = KnownBitsDomain::queryKnownBits(kb, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return failBottom(steps);

      SplitWrappedInterval swNew = swVal;
      KnownBitsValue kbNew = kbVal;
      const bool changed =
          SplitWrappedInterval::reduceWithKnownBits(swNew, kbNew);
      if (swNew.isBottom() || kbNew.isBottom())
        return failBottom(steps);
      if (changed) {
        if (swNew != swVal)
          sw.set(v, swNew);
        if (kbNew != kbVal)
          kb.set(v, kbNew);
        if (sw.isBottom() || kb.isBottom())
          return failBottom(steps);
      }
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// 3-way reduction policy between OctagonState and
/// ReducedSplitWrappedKnownBitsState (Octagon x SplitWrapped x KnownBits).
struct OctagonReducedSWKBReduction {
  ReducedProductReductionResult reduce(OctagonState &oct,
                                       ReducedSplitWrappedKnownBitsState &swkb,
                                       std::size_t maxSteps) const {
    return reduceImpl(oct, swkb, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(OctagonState &oct, ReducedSplitWrappedKnownBitsState &swkb,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(oct, swkb, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(OctagonState &oct, ReducedSplitWrappedKnownBitsState &swkb,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      oct.setBottom(true);
      swkb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isOctagonBottom(oct) || swkb.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> octIvCache;
    std::vector<const llvm::Value *> idxToVar;
    std::size_t idxToVarMatrixVars = 0;
    auto ensureIdxToVar = [&]() {
      const std::size_t nVars = oct.matrix().numVars();
      if (idxToVar.size() == nVars && idxToVarMatrixVars == nVars)
        return;
      idxToVar.assign(nVars, nullptr);
      for (const auto &kv : oct.varToIndex()) {
        if (kv.second < nVars)
          idxToVar[kv.second] = kv.first;
      }
      idxToVarMatrixVars = nVars;
    };
    llvm::SmallVector<const llvm::Value *, 16> compOtherVars;
    auto prepareComponentSnapshot = [&](const llvm::Value *v) -> bool {
      compOtherVars.clear();
      auto vIt = oct.varToIndex().find(v);
      if (vIt == oct.varToIndex().end() ||
          !oct.matrix().hasBinaryConstraintOnVar(vIt->second))
        return false;
      ensureIdxToVar();
      const OctagonMatrix &closed = oct.closedMatrix();
      const std::size_t nVars = closed.numVars();
      llvm::SmallVector<std::size_t, 16> queue;
      llvm::SmallDenseSet<std::size_t, 16> visited;
      visited.insert(vIt->second);
      queue.push_back(vIt->second);
      for (std::size_t head = 0; head < queue.size(); ++head) {
        const std::size_t cur = queue[head];
        for (int sv = 0; sv < 2; ++sv) {
          const std::size_t node = 2 * cur + sv;
          closed.forEachRowEntry(node, [&](std::size_t col, int64_t) {
            const std::size_t nb = col / 2;
            if (nb < nVars && visited.insert(nb).second)
              queue.push_back(nb);
          });
          for (std::size_t r : closed.preds(node)) {
            const std::size_t nb = r / 2;
            if (nb < nVars && visited.insert(nb).second)
              queue.push_back(nb);
          }
        }
      }
      for (std::size_t k = 1; k < queue.size(); ++k) {
        const std::size_t uIdx = queue[k];
        const llvm::Value *u = (uIdx < idxToVar.size()) ? idxToVar[uIdx] : nullptr;
        if (!u || !isTrackedIntVar(u))
          continue;
        compOtherVars.push_back(u);
        if (octIvCache.find(u) == octIvCache.end())
          octIvCache.try_emplace(u, octVarIntervalFast(oct, closed, u));
      }
      return !compOtherVars.empty();
    };
    auto enqueueChangedComponent = [&]() {
      if (compOtherVars.empty())
        return;
      const OctagonMatrix &closed = oct.closedMatrix();
      for (const llvm::Value *u : compOtherVars) {
        const Interval cur = octVarIntervalFast(oct, closed, u);
        auto it = octIvCache.find(u);
        if (it == octIvCache.end() || !(it->second == cur)) {
          octIvCache[u] = cur;
          worklist.push(u);
        }
      }
      idxToVar.clear();
    };

    std::size_t steps = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar = [&](const llvm::Value *v,
                          const SplitWrappedInterval *preSw,
                          const KnownBitsValue *preKb) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();

      // 1. Reduce SplitWrapped <-> KnownBits on `v`.
      SplitWrappedInterval swVal =
          preSw ? *preSw
                : SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped,
                                                                v);
      KnownBitsValue kbVal =
          preKb ? *preKb
                : KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return StepStatus::Bottom;
      if (SplitWrappedInterval::reduceWithKnownBits(swVal, kbVal)) {
        if (swVal.isBottom() || kbVal.isBottom())
          return StepStatus::Bottom;
        swkb.splitWrapped.set(v, swVal);
        swkb.knownBits.set(v, kbVal);
        if (swkb.isBottom())
          return StepStatus::Bottom;
      }

      // 2. SWKB -> Octagon (using the meet of SW and KB signed intervals).
      Interval octIv = OctagonDomain::queryIntervalUnchecked(oct, v);
      if (octIv.isBottom())
        return StepStatus::Bottom;
      const Interval swkbIv =
          swVal.toSignedInterval().intersect(kbVal.toSignedInterval());
      if (swkbIv.isBottom())
        return StepStatus::Bottom;

      bool octChanged = false;
      bool hasCompPeers = false;
      if (!swkbIv.isTop()) {
        const Interval combined = octIv.intersect(swkbIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == octIv)) {
          hasCompPeers = prepareComponentSnapshot(v);
          OctagonDomain::refineInterval(oct, v, combined);
          if (oct.isBottom())
            return StepStatus::Bottom;
          octIv = OctagonDomain::queryIntervalUnchecked(oct, v);
          if (octIv.isBottom())
            return StepStatus::Bottom;
          idxToVar.clear();
          octChanged = true;
        }
      }
      octIvCache[v] = octIv;

      // 3. Octagon -> SplitWrapped & KnownBits, followed by SW <-> KB closure.
      bool swkbChanged = false;
      if (!octIv.isTop()) {
        const SplitWrappedInterval swBefore = swVal;
        const KnownBitsValue kbBefore = kbVal;
        if (width == 1 || !(swVal.toSignedInterval() == octIv)) {
          SplitWrappedIntervalDomain::refineInterval(swkb.splitWrapped, v, octIv);
          if (swkb.splitWrapped.isBottom())
            return StepStatus::Bottom;
        }
        const llvm::ConstantRange cr = machine_integer::toRange(octIv, width);
        if (cr.isEmptySet())
          return StepStatus::Bottom;
        const KnownBitsValue fromOct = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue kbMet = kbVal.meet(fromOct);
        if (kbMet.isBottom())
          return StepStatus::Bottom;
        if (kbMet != kbVal) {
          KnownBitsDomain::refineKnownBits(swkb.knownBits, v, kbMet);
          if (swkb.knownBits.isBottom())
            return StepStatus::Bottom;
        }
        SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped, v);
        KnownBitsValue kbAfter =
            KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
        if (swAfter.isBottom() || kbAfter.isBottom())
          return StepStatus::Bottom;
        if (SplitWrappedInterval::reduceWithKnownBits(swAfter, kbAfter)) {
          if (swAfter.isBottom() || kbAfter.isBottom())
            return StepStatus::Bottom;
          swkb.splitWrapped.set(v, swAfter);
          swkb.knownBits.set(v, kbAfter);
          if (swkb.isBottom())
            return StepStatus::Bottom;
        }
        swkbChanged = (swAfter != swBefore) || (kbAfter != kbBefore);
      }

      if (octChanged && hasCompPeers)
        enqueueChangedComponent();
      if (swkbChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = swkb.splitWrapped;
      const KnownBitsState kbSnap = swkb.knownBits;
      const OctagonState octSnap = oct;
      const auto &swVals = swSnap.values();
      const auto &kbVals = kbSnap.values();

      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval *preSw =
            (kv.second.width() == w) ? &kv.second : nullptr;
        auto kbit = kbVals.find(v);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const KnownBitsValue *preKb =
            (kbit != kbVals.end())
                ? (kbit->second.bitWidth() == w ? &kbit->second : nullptr)
                : &kbTop;
        const StepStatus st = processVar(v, preSw, preKb);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : kbVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
        const KnownBitsValue *preKb =
            (kv.second.bitWidth() == w ? &kv.second : nullptr);
        const StepStatus st = processVar(v, &swTop, preKb);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      auto inSwOrKb = [&](const llvm::Value *v) {
        return swVals.find(v) != swVals.end() || kbVals.find(v) != kbVals.end();
      };
      for (const auto &kv : octSnap.varToIndex()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || inSwOrKb(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const StepStatus st = processVar(v, &swTop, &kbTop);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : octSnap.overflowIntervals()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || inSwOrKb(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const StepStatus st = processVar(v, &swTop, &kbTop);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st = processVar(v, nullptr, nullptr);
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Composes an `OuterPolicy` on `(State1, std::pair<Inner1, Inner2>)` with an
/// `InnerPolicy` on `(Inner1, Inner2)` in a bounded alternating fixpoint loop.
template <typename OuterPolicy, typename InnerPolicy>
struct ChainedReductionPolicy {
  OuterPolicy outer{};
  InnerPolicy inner{};

  template <typename State1, typename Inner1, typename Inner2>
  ReducedProductReductionResult reduce(State1 &s1,
                                       std::pair<Inner1, Inner2> &s2,
                                       std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    std::size_t totalSteps = 0;
    constexpr unsigned kMaxOuterRounds = 16;
    for (unsigned round = 0; round < kMaxOuterRounds; ++round) {
      if (totalSteps >= maxSteps)
        return {ReducedProductStatus::BudgetExhausted, totalSteps};

      const State1 prev1 = s1;
      const std::pair<Inner1, Inner2> prev2 = s2;

      const auto innerRes =
          inner.reduce(s2.first, s2.second, maxSteps - totalSteps);
      totalSteps += innerRes.steps;
      if (innerRes.status == ReducedProductStatus::Bottom) {
        markBottomIfPossible(s1);
        markBottomIfPossible(s2);
        return {ReducedProductStatus::Bottom, totalSteps};
      }
      if (innerRes.status == ReducedProductStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, totalSteps};

      const auto outerRes = outer.reduce(s1, s2, maxSteps - totalSteps);
      totalSteps += outerRes.steps;
      if (outerRes.status == ReducedProductStatus::Bottom) {
        markBottomIfPossible(s1);
        markBottomIfPossible(s2);
        return {ReducedProductStatus::Bottom, totalSteps};
      }
      if (outerRes.status == ReducedProductStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, totalSteps};

      if (s1 == prev1 && s2 == prev2)
        return {ReducedProductStatus::FixedPoint, totalSteps};
    }
    return {ReducedProductStatus::BudgetExhausted, totalSteps};
  }
};

/// Bidirectional reduction between PackedOctagonState and
/// SplitWrappedIntervalState with O(|pack|) pack-local closure propagation.
struct PackedOctagonSplitWrappedReduction {
  ReducedProductReductionResult reduce(PackedOctagonState &po,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    return reduceImpl(po, sw, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(PackedOctagonState &po, SplitWrappedIntervalState &sw,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(po, sw, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(PackedOctagonState &po, SplitWrappedIntervalState &sw,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      po.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isPackedOctagonBottom(po) || sw.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> poIvCache;
    auto snapshotPackIfNeeded = [&](PackedOctagonState::PackId packId,
                                    const llvm::Value *excludeVar) {
      auto pack = po.packs().getPack(packId);
      if (!pack)
        return;
      for (const llvm::Value *u : pack->indexToVar) {
        if (u != excludeVar && isTrackedIntVar(u) &&
            poIvCache.find(u) == poIvCache.end()) {
          poIvCache.try_emplace(u, pack->queryInterval(u));
        }
      }
    };

    std::size_t steps = 0;
    const bool hasPacks = !po.packs().packsEmpty();
    std::size_t matchedPoPacked = 0;
    std::size_t matchedPoUnary = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar = [&](const llvm::Value *v,
                          const SplitWrappedInterval &swVal,
                          const std::optional<PackedOctagonState::PackId> *knownPackId,
                          const Interval *knownUnary,
                          bool countInitialMatch) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      if (swVal.isBottom())
        return StepStatus::Bottom;
      std::optional<PackedOctagonState::PackId> packId;
      Interval poIv = Interval::top();
      if (knownUnary != nullptr) {
        poIv = *knownUnary;
      } else {
        if (knownPackId)
          packId = *knownPackId;
        else if (hasPacks)
          packId = po.packs().findPackId(v);
        if (packId) {
          if (countInitialMatch)
            ++matchedPoPacked;
          if (auto pack = po.packs().getPack(*packId))
            poIv = pack->queryInterval(v);
        } else if (const Interval *u = po.packs().findUnary(v)) {
          if (countInitialMatch)
            ++matchedPoUnary;
          poIv = *u;
        }
      }
      if (poIv.isBottom())
        return StepStatus::Bottom;

      bool poChanged = false;
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return StepStatus::Bottom;
      if (!swSignedIv.isTop()) {
        const Interval combined = poIv.intersect(swSignedIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == poIv)) {
          if (packId) {
            snapshotPackIfNeeded(*packId, v);
            PackedOctagonDomain::refineInterval(po, v, combined);
            if (po.isBottom())
              return StepStatus::Bottom;
            poIv = PackedOctagonDomain::queryIntervalUnchecked(po, v);
            if (poIv.isBottom())
              return StepStatus::Bottom;
          } else {
            po.packs().setUnary(v, combined);
            poIv = combined;
          }
          poChanged = true;
        }
      }

      if (packId)
        poIvCache[v] = poIv;

      bool swChanged = false;
      if (!poIv.isTop() &&
          (v->getType()->getIntegerBitWidth() == 1 || !(swSignedIv == poIv))) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, poIv);
        if (sw.isBottom())
          return StepStatus::Bottom;
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return StepStatus::Bottom;
        swChanged = (swAfter != swVal);
      }

      if (poChanged && packId)
        enqueueChangedPackedOctagonVars(po, v, poIvCache, worklist);
      if (swChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = sw;
      const PackedOctagonState poSnap = po;
      const auto &swVals = swSnap.values();

      StepStatus exitSt = StepStatus::Continue;
      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swVal =
            (kv.second.width() == w)
                ? kv.second
                : SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        exitSt = processVar(v, swVal, nullptr, nullptr, true);
        if (exitSt != StepStatus::Continue)
          break;
      }
      if (exitSt == StepStatus::Continue && hasPacks &&
          matchedPoPacked < poSnap.packs().packedVarCount()) {
        poSnap.packs().forEachPackWhile(
            [&](PackedOctagonState::PackId id,
                const PackedOctagonState::PackMap::PackEntry &entry) {
              const std::optional<PackedOctagonState::PackId> pid(id);
              for (const llvm::Value *v : *entry.vars) {
                if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
                  continue;
                exitSt = processVar(
                    v,
                    SplitWrappedInterval::top(
                        v->getType()->getIntegerBitWidth()),
                    &pid, nullptr, false);
                if (exitSt != StepStatus::Continue)
                  return false;
              }
              return true;
            });
      }
      if (exitSt == StepStatus::Continue &&
          matchedPoUnary < poSnap.packs().unaryVarCount()) {
        poSnap.packs().forEachUnaryWhile(
            [&](const llvm::Value *v, const Interval &u) {
              if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
                return true;
              exitSt = processVar(
                  v,
                  SplitWrappedInterval::top(v->getType()->getIntegerBitWidth()),
                  nullptr, &u, false);
              return exitSt == StepStatus::Continue;
            });
      }
      if (exitSt == StepStatus::Bottom)
        return failBottom(steps);
      if (exitSt == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st =
          processVar(v, SplitWrappedIntervalDomain::querySplitWrapped(sw, v),
                     nullptr, nullptr, false);
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// 3-way reduction policy between PackedOctagonState and
/// ReducedSplitWrappedKnownBitsState (PackedOctagon x SplitWrapped x KnownBits).
struct PackedOctagonReducedSWKBReduction {
  ReducedProductReductionResult reduce(PackedOctagonState &po,
                                       ReducedSplitWrappedKnownBitsState &swkb,
                                       std::size_t maxSteps) const {
    return reduceImpl(po, swkb, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(PackedOctagonState &po, ReducedSplitWrappedKnownBitsState &swkb,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(po, swkb, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(PackedOctagonState &po, ReducedSplitWrappedKnownBitsState &swkb,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      po.setBottom(true);
      swkb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isPackedOctagonBottom(po) || swkb.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> poIvCache;
    auto snapshotPackIfNeeded = [&](PackedOctagonState::PackId packId,
                                    const llvm::Value *excludeVar) {
      auto pack = po.packs().getPack(packId);
      if (!pack)
        return;
      for (const llvm::Value *u : pack->indexToVar) {
        if (u != excludeVar && isTrackedIntVar(u) &&
            poIvCache.find(u) == poIvCache.end()) {
          poIvCache.try_emplace(u, pack->queryInterval(u));
        }
      }
    };

    std::size_t steps = 0;
    const bool hasPacks = !po.packs().packsEmpty();
    std::size_t matchedPoPacked = 0;
    std::size_t matchedPoUnary = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar =
        [&](const llvm::Value *v, const SplitWrappedInterval *preSw,
            const KnownBitsValue *preKb,
            const std::optional<PackedOctagonState::PackId> *knownPackId,
            const Interval *knownUnary, bool countInitialMatch) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();

      SplitWrappedInterval swVal =
          preSw ? *preSw
                : SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped,
                                                                v);
      KnownBitsValue kbVal =
          preKb ? *preKb
                : KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return StepStatus::Bottom;
      if (SplitWrappedInterval::reduceWithKnownBits(swVal, kbVal)) {
        if (swVal.isBottom() || kbVal.isBottom())
          return StepStatus::Bottom;
        swkb.splitWrapped.set(v, swVal);
        swkb.knownBits.set(v, kbVal);
        if (swkb.isBottom())
          return StepStatus::Bottom;
      }

      std::optional<PackedOctagonState::PackId> packId;
      Interval poIv = Interval::top();
      if (knownUnary != nullptr) {
        poIv = *knownUnary;
      } else {
        if (knownPackId)
          packId = *knownPackId;
        else if (hasPacks)
          packId = po.packs().findPackId(v);
        if (packId) {
          if (countInitialMatch)
            ++matchedPoPacked;
          if (auto pack = po.packs().getPack(*packId))
            poIv = pack->queryInterval(v);
        } else if (const Interval *u = po.packs().findUnary(v)) {
          if (countInitialMatch)
            ++matchedPoUnary;
          poIv = *u;
        }
      }
      if (poIv.isBottom())
        return StepStatus::Bottom;
      const Interval swkbIv =
          swVal.toSignedInterval().intersect(kbVal.toSignedInterval());
      if (swkbIv.isBottom())
        return StepStatus::Bottom;

      bool poChanged = false;
      if (!swkbIv.isTop()) {
        const Interval combined = poIv.intersect(swkbIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == poIv)) {
          if (packId) {
            snapshotPackIfNeeded(*packId, v);
            PackedOctagonDomain::refineInterval(po, v, combined);
            if (po.isBottom())
              return StepStatus::Bottom;
            poIv = PackedOctagonDomain::queryIntervalUnchecked(po, v);
            if (poIv.isBottom())
              return StepStatus::Bottom;
          } else {
            po.packs().setUnary(v, combined);
            poIv = combined;
          }
          poChanged = true;
        }
      }

      if (packId)
        poIvCache[v] = poIv;

      bool swkbChanged = false;
      if (!poIv.isTop()) {
        const SplitWrappedInterval swBefore = swVal;
        const KnownBitsValue kbBefore = kbVal;
        if (width == 1 || !(swVal.toSignedInterval() == poIv)) {
          SplitWrappedIntervalDomain::refineInterval(swkb.splitWrapped, v, poIv);
          if (swkb.splitWrapped.isBottom())
            return StepStatus::Bottom;
        }
        const llvm::ConstantRange cr = machine_integer::toRange(poIv, width);
        if (cr.isEmptySet())
          return StepStatus::Bottom;
        const KnownBitsValue fromPo = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue kbMet = kbVal.meet(fromPo);
        if (kbMet.isBottom())
          return StepStatus::Bottom;
        if (kbMet != kbVal) {
          swkb.knownBits.set(v, kbMet);
          if (swkb.knownBits.isBottom())
            return StepStatus::Bottom;
        }
        SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped, v);
        KnownBitsValue kbAfter =
            KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
        if (swAfter.isBottom() || kbAfter.isBottom())
          return StepStatus::Bottom;
        if (SplitWrappedInterval::reduceWithKnownBits(swAfter, kbAfter)) {
          if (swAfter.isBottom() || kbAfter.isBottom())
            return StepStatus::Bottom;
          swkb.splitWrapped.set(v, swAfter);
          swkb.knownBits.set(v, kbAfter);
          if (swkb.isBottom())
            return StepStatus::Bottom;
        }
        swkbChanged = (swAfter != swBefore) || (kbAfter != kbBefore);
      }

      if (poChanged && packId)
        enqueueChangedPackedOctagonVars(po, v, poIvCache, worklist);
      if (swkbChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = swkb.splitWrapped;
      const KnownBitsState kbSnap = swkb.knownBits;
      const PackedOctagonState poSnap = po;
      const auto &swVals = swSnap.values();
      const auto &kbVals = kbSnap.values();

      StepStatus exitSt = StepStatus::Continue;
      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval *preSw =
            (kv.second.width() == w) ? &kv.second : nullptr;
        auto kbit = kbVals.find(v);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const KnownBitsValue *preKb =
            (kbit != kbVals.end())
                ? (kbit->second.bitWidth() == w ? &kbit->second : nullptr)
                : &kbTop;
        exitSt = processVar(v, preSw, preKb, nullptr, nullptr, true);
        if (exitSt != StepStatus::Continue)
          break;
      }
      if (exitSt == StepStatus::Continue) {
        for (const auto &kv : kbVals) {
          const llvm::Value *v = kv.first;
          if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
            continue;
          const unsigned w = v->getType()->getIntegerBitWidth();
          const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
          const KnownBitsValue *preKb =
              (kv.second.bitWidth() == w) ? &kv.second : nullptr;
          exitSt = processVar(v, &swTop, preKb, nullptr, nullptr, true);
          if (exitSt != StepStatus::Continue)
            break;
        }
      }
      auto inSwOrKb = [&](const llvm::Value *v) {
        return swVals.find(v) != swVals.end() || kbVals.find(v) != kbVals.end();
      };
      if (exitSt == StepStatus::Continue && hasPacks &&
          matchedPoPacked < poSnap.packs().packedVarCount()) {
        poSnap.packs().forEachPackWhile(
            [&](PackedOctagonState::PackId id,
                const PackedOctagonState::PackMap::PackEntry &entry) {
              const std::optional<PackedOctagonState::PackId> pid(id);
              for (const llvm::Value *v : *entry.vars) {
                if (!isTrackedIntVar(v) || inSwOrKb(v))
                  continue;
                const unsigned w = v->getType()->getIntegerBitWidth();
                const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
                const KnownBitsValue kbTop = KnownBitsValue::top(w);
                exitSt = processVar(v, &swTop, &kbTop, &pid, nullptr, false);
                if (exitSt != StepStatus::Continue)
                  return false;
              }
              return true;
            });
      }
      if (exitSt == StepStatus::Continue &&
          matchedPoUnary < poSnap.packs().unaryVarCount()) {
        poSnap.packs().forEachUnaryWhile(
            [&](const llvm::Value *v, const Interval &u) {
              if (!isTrackedIntVar(v) || inSwOrKb(v))
                return true;
              const unsigned w = v->getType()->getIntegerBitWidth();
              const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
              const KnownBitsValue kbTop = KnownBitsValue::top(w);
              exitSt = processVar(v, &swTop, &kbTop, nullptr, &u, false);
              return exitSt == StepStatus::Continue;
            });
      }
      if (exitSt == StepStatus::Bottom)
        return failBottom(steps);
      if (exitSt == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st =
          processVar(v, nullptr, nullptr, nullptr, nullptr, false);
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

//===----------------------------------------------------------------------===//
// Standard Machine-Integer Reduced Product Aliases
//===----------------------------------------------------------------------===//

using OctagonSplitWrappedDomain =
    ReducedDomainProduct<Transition, OctagonDomain, SplitWrappedIntervalDomain,
                         OctagonSplitWrappedReduction>;

using PackedOctagonSplitWrappedDomain =
    ReducedDomainProduct<Transition, PackedOctagonDomain,
                         SplitWrappedIntervalDomain,
                         PackedOctagonSplitWrappedReduction>;

using OctagonKnownBitsDomain =
    ReducedDomainProduct<Transition, OctagonDomain, KnownBitsDomain,
                         OctagonKnownBitsReduction>;

using GaugeSplitWrappedDomain =
    ReducedDomainProduct<Transition, GaugeDomain, SplitWrappedIntervalDomain,
                         GaugeSplitWrappedReduction>;

using SplitWrappedCongruenceDomain =
    ReducedDomainProduct<Transition, SplitWrappedIntervalDomain,
                         CongruenceDomain, SplitWrappedCongruenceReduction>;

using OctagonSplitWrappedKnownBitsDomain =
    ReducedDomainProduct<Transition, OctagonDomain,
                         ReducedSplitWrappedKnownBitsDomain,
                         OctagonReducedSWKBReduction>;

using PackedOctagonSplitWrappedKnownBitsDomain =
    ReducedDomainProduct<Transition, PackedOctagonDomain,
                         ReducedSplitWrappedKnownBitsDomain,
                         PackedOctagonReducedSWKBReduction>;

/// Bidirectional reduction between ZoneState and SplitWrappedIntervalState.
struct ZoneSplitWrappedReduction {
  ReducedProductReductionResult reduce(ZoneState &zone,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    return reduceImpl(zone, sw, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(ZoneState &zone, SplitWrappedIntervalState &sw,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(zone, sw, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(ZoneState &zone, SplitWrappedIntervalState &sw,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      zone.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isZoneBottom(zone) || sw.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> zoneIvCache;
    std::vector<const llvm::Value *> idxToVar;
    std::size_t idxToVarMatrixVars = 0;
    auto ensureIdxToVar = [&]() {
      const std::size_t nVars = zone.matrix().numVars();
      if (idxToVar.size() == nVars && idxToVarMatrixVars == nVars)
        return;
      idxToVar.assign(nVars, nullptr);
      for (const auto &kv : zone.varToIndex()) {
        if (kv.second < nVars)
          idxToVar[kv.second] = kv.first;
      }
      idxToVarMatrixVars = nVars;
    };
    llvm::SmallVector<const llvm::Value *, 16> compOtherVars;
    auto prepareComponentSnapshot = [&](const llvm::Value *v) -> bool {
      compOtherVars.clear();
      auto vIt = zone.varToIndex().find(v);
      if (vIt == zone.varToIndex().end() ||
          !zone.matrix().hasBinaryConstraintOnVar(vIt->second))
        return false;
      ensureIdxToVar();
      const ZoneMatrix &closed = zone.closedMatrix();
      const std::size_t nVars = closed.numVars();
      llvm::SmallVector<std::size_t, 16> queue;
      llvm::SmallDenseSet<std::size_t, 16> visited;
      visited.insert(vIt->second);
      queue.push_back(vIt->second);
      for (std::size_t head = 0; head < queue.size(); ++head) {
        const std::size_t cur = queue[head];
        closed.forEachRowEdge(cur, [&](std::size_t col, int64_t) {
          if (col < nVars && visited.insert(col).second)
            queue.push_back(col);
        });
        for (std::size_t r : closed.preds(cur)) {
          if (r < nVars && visited.insert(r).second)
            queue.push_back(r);
        }
      }
      for (std::size_t k = 1; k < queue.size(); ++k) {
        const std::size_t uIdx = queue[k];
        const llvm::Value *u = (uIdx < idxToVar.size()) ? idxToVar[uIdx] : nullptr;
        if (!u || !isTrackedIntVar(u))
          continue;
        compOtherVars.push_back(u);
        if (zoneIvCache.find(u) == zoneIvCache.end())
          zoneIvCache.try_emplace(u, zoneVarIntervalFast(zone, closed, u));
      }
      return !compOtherVars.empty();
    };
    auto enqueueChangedComponent = [&]() {
      if (compOtherVars.empty())
        return;
      const ZoneMatrix &closed = zone.closedMatrix();
      for (const llvm::Value *u : compOtherVars) {
        const Interval cur = zoneVarIntervalFast(zone, closed, u);
        auto it = zoneIvCache.find(u);
        if (it == zoneIvCache.end() || !(it->second == cur)) {
          zoneIvCache[u] = cur;
          worklist.push(u);
        }
      }
      idxToVar.clear();
    };

    std::size_t steps = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar = [&](const llvm::Value *v,
                          const SplitWrappedInterval &swVal) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      if (swVal.isBottom())
        return StepStatus::Bottom;
      Interval zoneIv = ZoneDomain::queryIntervalUnchecked(zone, v);
      if (zoneIv.isBottom())
        return StepStatus::Bottom;

      bool zoneChanged = false;
      bool hasCompPeers = false;
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return StepStatus::Bottom;
      if (!swSignedIv.isTop()) {
        const Interval combined = zoneIv.intersect(swSignedIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == zoneIv)) {
          hasCompPeers = prepareComponentSnapshot(v);
          ZoneDomain::refineInterval(zone, v, combined);
          if (zone.isBottom())
            return StepStatus::Bottom;
          zoneIv = ZoneDomain::queryIntervalUnchecked(zone, v);
          if (zoneIv.isBottom())
            return StepStatus::Bottom;
          idxToVar.clear();
          zoneChanged = true;
        }
      }
      zoneIvCache[v] = zoneIv;

      bool swChanged = false;
      if (!zoneIv.isTop() &&
          (v->getType()->getIntegerBitWidth() == 1 || !(swSignedIv == zoneIv))) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, zoneIv);
        if (sw.isBottom())
          return StepStatus::Bottom;
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return StepStatus::Bottom;
        swChanged = (swAfter != swVal);
      }

      if (zoneChanged && hasCompPeers)
        enqueueChangedComponent();
      if (swChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = sw;
      const ZoneState zoneSnap = zone;
      const auto &swVals = swSnap.values();

      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swVal =
            (kv.second.width() == w)
                ? kv.second
                : SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        const StepStatus st = processVar(v, swVal);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : zoneSnap.varToIndex()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
          continue;
        const StepStatus st = processVar(
            v, SplitWrappedInterval::top(v->getType()->getIntegerBitWidth()));
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : zoneSnap.overflowIntervals()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
          continue;
        const StepStatus st = processVar(
            v, SplitWrappedInterval::top(v->getType()->getIntegerBitWidth()));
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st =
          processVar(v, SplitWrappedIntervalDomain::querySplitWrapped(sw, v));
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// 3-way reduction policy between ZoneState and
/// ReducedSplitWrappedKnownBitsState (Zone x SplitWrapped x KnownBits).
struct ZoneReducedSWKBReduction {
  ReducedProductReductionResult reduce(ZoneState &zone,
                                       ReducedSplitWrappedKnownBitsState &swkb,
                                       std::size_t maxSteps) const {
    return reduceImpl(zone, swkb, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(ZoneState &zone, ReducedSplitWrappedKnownBitsState &swkb,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(zone, swkb, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(ZoneState &zone, ReducedSplitWrappedKnownBitsState &swkb,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      zone.setBottom(true);
      swkb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isZoneBottom(zone) || swkb.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> zoneIvCache;
    std::vector<const llvm::Value *> idxToVar;
    std::size_t idxToVarMatrixVars = 0;
    auto ensureIdxToVar = [&]() {
      const std::size_t nVars = zone.matrix().numVars();
      if (idxToVar.size() == nVars && idxToVarMatrixVars == nVars)
        return;
      idxToVar.assign(nVars, nullptr);
      for (const auto &kv : zone.varToIndex()) {
        if (kv.second < nVars)
          idxToVar[kv.second] = kv.first;
      }
      idxToVarMatrixVars = nVars;
    };
    llvm::SmallVector<const llvm::Value *, 16> compOtherVars;
    auto prepareComponentSnapshot = [&](const llvm::Value *v) -> bool {
      compOtherVars.clear();
      auto vIt = zone.varToIndex().find(v);
      if (vIt == zone.varToIndex().end() ||
          !zone.matrix().hasBinaryConstraintOnVar(vIt->second))
        return false;
      ensureIdxToVar();
      const ZoneMatrix &closed = zone.closedMatrix();
      const std::size_t nVars = closed.numVars();
      llvm::SmallVector<std::size_t, 16> queue;
      llvm::SmallDenseSet<std::size_t, 16> visited;
      visited.insert(vIt->second);
      queue.push_back(vIt->second);
      for (std::size_t head = 0; head < queue.size(); ++head) {
        const std::size_t cur = queue[head];
        closed.forEachRowEdge(cur, [&](std::size_t col, int64_t) {
          if (col < nVars && visited.insert(col).second)
            queue.push_back(col);
        });
        for (std::size_t r : closed.preds(cur)) {
          if (r < nVars && visited.insert(r).second)
            queue.push_back(r);
        }
      }
      for (std::size_t k = 1; k < queue.size(); ++k) {
        const std::size_t uIdx = queue[k];
        const llvm::Value *u = (uIdx < idxToVar.size()) ? idxToVar[uIdx] : nullptr;
        if (!u || !isTrackedIntVar(u))
          continue;
        compOtherVars.push_back(u);
        if (zoneIvCache.find(u) == zoneIvCache.end())
          zoneIvCache.try_emplace(u, zoneVarIntervalFast(zone, closed, u));
      }
      return !compOtherVars.empty();
    };
    auto enqueueChangedComponent = [&]() {
      if (compOtherVars.empty())
        return;
      const ZoneMatrix &closed = zone.closedMatrix();
      for (const llvm::Value *u : compOtherVars) {
        const Interval cur = zoneVarIntervalFast(zone, closed, u);
        auto it = zoneIvCache.find(u);
        if (it == zoneIvCache.end() || !(it->second == cur)) {
          zoneIvCache[u] = cur;
          worklist.push(u);
        }
      }
      idxToVar.clear();
    };

    std::size_t steps = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar = [&](const llvm::Value *v,
                          const SplitWrappedInterval *preSw,
                          const KnownBitsValue *preKb) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();

      SplitWrappedInterval swVal =
          preSw ? *preSw
                : SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped,
                                                                v);
      KnownBitsValue kbVal =
          preKb ? *preKb
                : KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return StepStatus::Bottom;
      if (SplitWrappedInterval::reduceWithKnownBits(swVal, kbVal)) {
        if (swVal.isBottom() || kbVal.isBottom())
          return StepStatus::Bottom;
        swkb.splitWrapped.set(v, swVal);
        swkb.knownBits.set(v, kbVal);
        if (swkb.isBottom())
          return StepStatus::Bottom;
      }

      Interval zoneIv = ZoneDomain::queryIntervalUnchecked(zone, v);
      if (zoneIv.isBottom())
        return StepStatus::Bottom;
      const Interval swkbIv =
          swVal.toSignedInterval().intersect(kbVal.toSignedInterval());
      if (swkbIv.isBottom())
        return StepStatus::Bottom;

      bool zoneChanged = false;
      bool hasCompPeers = false;
      if (!swkbIv.isTop()) {
        const Interval combined = zoneIv.intersect(swkbIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == zoneIv)) {
          hasCompPeers = prepareComponentSnapshot(v);
          ZoneDomain::refineInterval(zone, v, combined);
          if (zone.isBottom())
            return StepStatus::Bottom;
          zoneIv = ZoneDomain::queryIntervalUnchecked(zone, v);
          if (zoneIv.isBottom())
            return StepStatus::Bottom;
          idxToVar.clear();
          zoneChanged = true;
        }
      }
      zoneIvCache[v] = zoneIv;

      bool swkbChanged = false;
      if (!zoneIv.isTop()) {
        const SplitWrappedInterval swBefore = swVal;
        const KnownBitsValue kbBefore = kbVal;
        if (width == 1 || !(swVal.toSignedInterval() == zoneIv)) {
          SplitWrappedIntervalDomain::refineInterval(swkb.splitWrapped, v,
                                                     zoneIv);
          if (swkb.splitWrapped.isBottom())
            return StepStatus::Bottom;
        }
        const llvm::ConstantRange cr = machine_integer::toRange(zoneIv, width);
        if (cr.isEmptySet())
          return StepStatus::Bottom;
        const KnownBitsValue fromZone = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue kbMet = kbVal.meet(fromZone);
        if (kbMet.isBottom())
          return StepStatus::Bottom;
        if (kbMet != kbVal) {
          KnownBitsDomain::refineKnownBits(swkb.knownBits, v, kbMet);
          if (swkb.knownBits.isBottom())
            return StepStatus::Bottom;
        }
        SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped, v);
        KnownBitsValue kbAfter =
            KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
        if (swAfter.isBottom() || kbAfter.isBottom())
          return StepStatus::Bottom;
        if (SplitWrappedInterval::reduceWithKnownBits(swAfter, kbAfter)) {
          if (swAfter.isBottom() || kbAfter.isBottom())
            return StepStatus::Bottom;
          swkb.splitWrapped.set(v, swAfter);
          swkb.knownBits.set(v, kbAfter);
          if (swkb.isBottom())
            return StepStatus::Bottom;
        }
        swkbChanged = (swAfter != swBefore) || (kbAfter != kbBefore);
      }

      if (zoneChanged && hasCompPeers)
        enqueueChangedComponent();
      if (swkbChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = swkb.splitWrapped;
      const KnownBitsState kbSnap = swkb.knownBits;
      const ZoneState zoneSnap = zone;
      const auto &swVals = swSnap.values();
      const auto &kbVals = kbSnap.values();

      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval *preSw =
            (kv.second.width() == w) ? &kv.second : nullptr;
        auto kbit = kbVals.find(v);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const KnownBitsValue *preKb =
            (kbit != kbVals.end())
                ? (kbit->second.bitWidth() == w ? &kbit->second : nullptr)
                : &kbTop;
        const StepStatus st = processVar(v, preSw, preKb);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : kbVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
        const KnownBitsValue *preKb =
            (kv.second.bitWidth() == w ? &kv.second : nullptr);
        const StepStatus st = processVar(v, &swTop, preKb);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      auto inSwOrKb = [&](const llvm::Value *v) {
        return swVals.find(v) != swVals.end() || kbVals.find(v) != kbVals.end();
      };
      for (const auto &kv : zoneSnap.varToIndex()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || inSwOrKb(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const StepStatus st = processVar(v, &swTop, &kbTop);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
      for (const auto &kv : zoneSnap.overflowIntervals()) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v) || inSwOrKb(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const StepStatus st = processVar(v, &swTop, &kbTop);
        if (st == StepStatus::Bottom)
          return failBottom(steps);
        if (st == StepStatus::BudgetExhausted)
          return {ReducedProductStatus::BudgetExhausted, steps};
      }
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st = processVar(v, nullptr, nullptr);
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// Bidirectional reduction between PackedZoneState and
/// SplitWrappedIntervalState with O(|pack|) pack-local closure propagation.
struct PackedZoneSplitWrappedReduction {
  ReducedProductReductionResult reduce(PackedZoneState &pz,
                                       SplitWrappedIntervalState &sw,
                                       std::size_t maxSteps) const {
    return reduceImpl(pz, sw, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(PackedZoneState &pz, SplitWrappedIntervalState &sw,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(pz, sw, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(PackedZoneState &pz, SplitWrappedIntervalState &sw,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      pz.setBottom(true);
      sw.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isPackedZoneBottom(pz) || sw.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> pzIvCache;
    auto snapshotPackIfNeeded = [&](PackedZoneState::PackId packId,
                                    const llvm::Value *excludeVar) {
      auto pack = pz.packs().getPack(packId);
      if (!pack)
        return;
      for (const llvm::Value *u : pack->indexToVar) {
        if (u != excludeVar && isTrackedIntVar(u) &&
            pzIvCache.find(u) == pzIvCache.end()) {
          pzIvCache.try_emplace(u, pack->queryInterval(u));
        }
      }
    };

    std::size_t steps = 0;
    const bool hasPacks = !pz.packs().packsEmpty();
    std::size_t matchedPzPacked = 0;
    std::size_t matchedPzUnary = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar =
        [&](const llvm::Value *v, const SplitWrappedInterval &swVal,
            const std::optional<PackedZoneState::PackId> *knownPackId,
            const Interval *knownUnary, bool countInitialMatch) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      if (swVal.isBottom())
        return StepStatus::Bottom;
      std::optional<PackedZoneState::PackId> packId;
      Interval pzIv = Interval::top();
      if (knownUnary != nullptr) {
        pzIv = *knownUnary;
      } else {
        if (knownPackId)
          packId = *knownPackId;
        else if (hasPacks)
          packId = pz.packs().findPackId(v);
        if (packId) {
          if (countInitialMatch)
            ++matchedPzPacked;
          if (auto pack = pz.packs().getPack(*packId))
            pzIv = pack->queryInterval(v);
        } else if (const Interval *u = pz.packs().findUnary(v)) {
          if (countInitialMatch)
            ++matchedPzUnary;
          pzIv = *u;
        }
      }
      if (pzIv.isBottom())
        return StepStatus::Bottom;

      bool pzChanged = false;
      const Interval swSignedIv = swVal.toSignedInterval();
      if (swSignedIv.isBottom())
        return StepStatus::Bottom;
      if (!swSignedIv.isTop()) {
        const Interval combined = pzIv.intersect(swSignedIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == pzIv)) {
          if (packId) {
            snapshotPackIfNeeded(*packId, v);
            PackedZoneDomain::refineInterval(pz, v, combined);
            if (pz.isBottom())
              return StepStatus::Bottom;
            pzIv = PackedZoneDomain::queryIntervalUnchecked(pz, v);
            if (pzIv.isBottom())
              return StepStatus::Bottom;
          } else {
            pz.packs().setUnary(v, combined);
            pzIv = combined;
          }
          pzChanged = true;
        }
      }

      if (packId)
        pzIvCache[v] = pzIv;

      bool swChanged = false;
      if (!pzIv.isTop() &&
          (v->getType()->getIntegerBitWidth() == 1 || !(swSignedIv == pzIv))) {
        SplitWrappedIntervalDomain::refineInterval(sw, v, pzIv);
        if (sw.isBottom())
          return StepStatus::Bottom;
        const SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        if (swAfter.isBottom())
          return StepStatus::Bottom;
        swChanged = (swAfter != swVal);
      }

      if (pzChanged && packId)
        enqueueChangedPackedZoneVars(pz, v, pzIvCache, worklist);
      if (swChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = sw;
      const PackedZoneState pzSnap = pz;
      const auto &swVals = swSnap.values();

      StepStatus exitSt = StepStatus::Continue;
      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval swVal =
            (kv.second.width() == w)
                ? kv.second
                : SplitWrappedIntervalDomain::querySplitWrapped(sw, v);
        exitSt = processVar(v, swVal, nullptr, nullptr, true);
        if (exitSt != StepStatus::Continue)
          break;
      }
      if (exitSt == StepStatus::Continue && hasPacks &&
          matchedPzPacked < pzSnap.packs().packedVarCount()) {
        pzSnap.packs().forEachPackWhile(
            [&](PackedZoneState::PackId id,
                const PackedZoneState::PackMap::PackEntry &entry) {
              const std::optional<PackedZoneState::PackId> pid(id);
              for (const llvm::Value *v : *entry.vars) {
                if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
                  continue;
                exitSt = processVar(
                    v,
                    SplitWrappedInterval::top(
                        v->getType()->getIntegerBitWidth()),
                    &pid, nullptr, false);
                if (exitSt != StepStatus::Continue)
                  return false;
              }
              return true;
            });
      }
      if (exitSt == StepStatus::Continue &&
          matchedPzUnary < pzSnap.packs().unaryVarCount()) {
        pzSnap.packs().forEachUnaryWhile(
            [&](const llvm::Value *v, const Interval &u) {
              if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
                return true;
              exitSt = processVar(
                  v,
                  SplitWrappedInterval::top(v->getType()->getIntegerBitWidth()),
                  nullptr, &u, false);
              return exitSt == StepStatus::Continue;
            });
      }
      if (exitSt == StepStatus::Bottom)
        return failBottom(steps);
      if (exitSt == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st =
          processVar(v, SplitWrappedIntervalDomain::querySplitWrapped(sw, v),
                     nullptr, nullptr, false);
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

/// 3-way reduction policy between PackedZoneState and
/// ReducedSplitWrappedKnownBitsState (PackedZone x SplitWrapped x KnownBits).
struct PackedZoneReducedSWKBReduction {
  ReducedProductReductionResult reduce(PackedZoneState &pz,
                                       ReducedSplitWrappedKnownBitsState &swkb,
                                       std::size_t maxSteps) const {
    return reduceImpl(pz, swkb, nullptr, maxSteps);
  }

  ReducedProductReductionResult
  reduceSubset(PackedZoneState &pz, ReducedSplitWrappedKnownBitsState &swkb,
               const llvm::SmallVectorImpl<const llvm::Value *> &seeds,
               std::size_t maxSteps) const {
    return reduceImpl(pz, swkb, &seeds, maxSteps);
  }

private:
  ReducedProductReductionResult
  reduceImpl(PackedZoneState &pz, ReducedSplitWrappedKnownBitsState &swkb,
             const llvm::SmallVectorImpl<const llvm::Value *> *seeds,
             std::size_t maxSteps) const {
    using namespace reduced_product_detail;
    auto failBottom = [&](std::size_t steps) -> ReducedProductReductionResult {
      pz.setBottom(true);
      swkb.setBottom(true);
      return {ReducedProductStatus::Bottom, steps};
    };
    if (isPackedZoneBottom(pz) || swkb.isBottom())
      return failBottom(0);
    if (seeds && seeds->empty())
      return {ReducedProductStatus::FixedPoint, 0};

    VarWorklist worklist;
    llvm::SmallDenseMap<const llvm::Value *, Interval, 16> pzIvCache;
    auto snapshotPackIfNeeded = [&](PackedZoneState::PackId packId,
                                    const llvm::Value *excludeVar) {
      auto pack = pz.packs().getPack(packId);
      if (!pack)
        return;
      for (const llvm::Value *u : pack->indexToVar) {
        if (u != excludeVar && isTrackedIntVar(u) &&
            pzIvCache.find(u) == pzIvCache.end()) {
          pzIvCache.try_emplace(u, pack->queryInterval(u));
        }
      }
    };

    std::size_t steps = 0;
    const bool hasPacks = !pz.packs().packsEmpty();
    std::size_t matchedPzPacked = 0;
    std::size_t matchedPzUnary = 0;
    enum class StepStatus { Continue, Bottom, BudgetExhausted };
    auto processVar =
        [&](const llvm::Value *v, const SplitWrappedInterval *preSw,
            const KnownBitsValue *preKb,
            const std::optional<PackedZoneState::PackId> *knownPackId,
            const Interval *knownUnary, bool countInitialMatch) -> StepStatus {
      if (steps >= maxSteps)
        return StepStatus::BudgetExhausted;
      ++steps;

      const unsigned width = v->getType()->getIntegerBitWidth();

      SplitWrappedInterval swVal =
          preSw ? *preSw
                : SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped,
                                                                v);
      KnownBitsValue kbVal =
          preKb ? *preKb
                : KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
      if (swVal.isBottom() || kbVal.isBottom())
        return StepStatus::Bottom;
      if (SplitWrappedInterval::reduceWithKnownBits(swVal, kbVal)) {
        if (swVal.isBottom() || kbVal.isBottom())
          return StepStatus::Bottom;
        swkb.splitWrapped.set(v, swVal);
        swkb.knownBits.set(v, kbVal);
        if (swkb.isBottom())
          return StepStatus::Bottom;
      }

      std::optional<PackedZoneState::PackId> packId;
      Interval pzIv = Interval::top();
      if (knownUnary != nullptr) {
        pzIv = *knownUnary;
      } else {
        if (knownPackId)
          packId = *knownPackId;
        else if (hasPacks)
          packId = pz.packs().findPackId(v);
        if (packId) {
          if (countInitialMatch)
            ++matchedPzPacked;
          if (auto pack = pz.packs().getPack(*packId))
            pzIv = pack->queryInterval(v);
        } else if (const Interval *u = pz.packs().findUnary(v)) {
          if (countInitialMatch)
            ++matchedPzUnary;
          pzIv = *u;
        }
      }
      if (pzIv.isBottom())
        return StepStatus::Bottom;
      const Interval swkbIv =
          swVal.toSignedInterval().intersect(kbVal.toSignedInterval());
      if (swkbIv.isBottom())
        return StepStatus::Bottom;

      bool pzChanged = false;
      if (!swkbIv.isTop()) {
        const Interval combined = pzIv.intersect(swkbIv);
        if (combined.isBottom())
          return StepStatus::Bottom;
        if (!(combined == pzIv)) {
          if (packId) {
            snapshotPackIfNeeded(*packId, v);
            PackedZoneDomain::refineInterval(pz, v, combined);
            if (pz.isBottom())
              return StepStatus::Bottom;
            pzIv = PackedZoneDomain::queryIntervalUnchecked(pz, v);
            if (pzIv.isBottom())
              return StepStatus::Bottom;
          } else {
            pz.packs().setUnary(v, combined);
            pzIv = combined;
          }
          pzChanged = true;
        }
      }

      if (packId)
        pzIvCache[v] = pzIv;

      bool swkbChanged = false;
      if (!pzIv.isTop()) {
        const SplitWrappedInterval swBefore = swVal;
        const KnownBitsValue kbBefore = kbVal;
        if (width == 1 || !(swVal.toSignedInterval() == pzIv)) {
          SplitWrappedIntervalDomain::refineInterval(swkb.splitWrapped, v,
                                                     pzIv);
          if (swkb.splitWrapped.isBottom())
            return StepStatus::Bottom;
        }
        const llvm::ConstantRange cr = machine_integer::toRange(pzIv, width);
        if (cr.isEmptySet())
          return StepStatus::Bottom;
        const KnownBitsValue fromPz = KnownBitsValue::fromConstantRange(cr);
        const KnownBitsValue kbMet = kbVal.meet(fromPz);
        if (kbMet.isBottom())
          return StepStatus::Bottom;
        if (kbMet != kbVal) {
          swkb.knownBits.set(v, kbMet);
          if (swkb.knownBits.isBottom())
            return StepStatus::Bottom;
        }
        SplitWrappedInterval swAfter =
            SplitWrappedIntervalDomain::querySplitWrapped(swkb.splitWrapped, v);
        KnownBitsValue kbAfter =
            KnownBitsDomain::queryKnownBits(swkb.knownBits, v);
        if (swAfter.isBottom() || kbAfter.isBottom())
          return StepStatus::Bottom;
        if (SplitWrappedInterval::reduceWithKnownBits(swAfter, kbAfter)) {
          if (swAfter.isBottom() || kbAfter.isBottom())
            return StepStatus::Bottom;
          swkb.splitWrapped.set(v, swAfter);
          swkb.knownBits.set(v, kbAfter);
          if (swkb.isBottom())
            return StepStatus::Bottom;
        }
        swkbChanged = (swAfter != swBefore) || (kbAfter != kbBefore);
      }

      if (pzChanged && packId)
        enqueueChangedPackedZoneVars(pz, v, pzIvCache, worklist);
      if (swkbChanged)
        worklist.push(v);
      return StepStatus::Continue;
    };

    if (seeds) {
      worklist.pushAll(*seeds);
    } else {
      const SplitWrappedIntervalState swSnap = swkb.splitWrapped;
      const KnownBitsState kbSnap = swkb.knownBits;
      const PackedZoneState pzSnap = pz;
      const auto &swVals = swSnap.values();
      const auto &kbVals = kbSnap.values();

      StepStatus exitSt = StepStatus::Continue;
      for (const auto &kv : swVals) {
        const llvm::Value *v = kv.first;
        if (!isTrackedIntVar(v))
          continue;
        const unsigned w = v->getType()->getIntegerBitWidth();
        const SplitWrappedInterval *preSw =
            (kv.second.width() == w) ? &kv.second : nullptr;
        auto kbit = kbVals.find(v);
        const KnownBitsValue kbTop = KnownBitsValue::top(w);
        const KnownBitsValue *preKb =
            (kbit != kbVals.end())
                ? (kbit->second.bitWidth() == w ? &kbit->second : nullptr)
                : &kbTop;
        exitSt = processVar(v, preSw, preKb, nullptr, nullptr, true);
        if (exitSt != StepStatus::Continue)
          break;
      }
      if (exitSt == StepStatus::Continue) {
        for (const auto &kv : kbVals) {
          const llvm::Value *v = kv.first;
          if (!isTrackedIntVar(v) || swVals.find(v) != swVals.end())
            continue;
          const unsigned w = v->getType()->getIntegerBitWidth();
          const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
          const KnownBitsValue *preKb =
              (kv.second.bitWidth() == w) ? &kv.second : nullptr;
          exitSt = processVar(v, &swTop, preKb, nullptr, nullptr, true);
          if (exitSt != StepStatus::Continue)
            break;
        }
      }
      auto inSwOrKb = [&](const llvm::Value *v) {
        return swVals.find(v) != swVals.end() || kbVals.find(v) != kbVals.end();
      };
      if (exitSt == StepStatus::Continue && hasPacks &&
          matchedPzPacked < pzSnap.packs().packedVarCount()) {
        pzSnap.packs().forEachPackWhile(
            [&](PackedZoneState::PackId id,
                const PackedZoneState::PackMap::PackEntry &entry) {
              const std::optional<PackedZoneState::PackId> pid(id);
              for (const llvm::Value *v : *entry.vars) {
                if (!isTrackedIntVar(v) || inSwOrKb(v))
                  continue;
                const unsigned w = v->getType()->getIntegerBitWidth();
                const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
                const KnownBitsValue kbTop = KnownBitsValue::top(w);
                exitSt = processVar(v, &swTop, &kbTop, &pid, nullptr, false);
                if (exitSt != StepStatus::Continue)
                  return false;
              }
              return true;
            });
      }
      if (exitSt == StepStatus::Continue &&
          matchedPzUnary < pzSnap.packs().unaryVarCount()) {
        pzSnap.packs().forEachUnaryWhile(
            [&](const llvm::Value *v, const Interval &u) {
              if (!isTrackedIntVar(v) || inSwOrKb(v))
                return true;
              const unsigned w = v->getType()->getIntegerBitWidth();
              const SplitWrappedInterval swTop = SplitWrappedInterval::top(w);
              const KnownBitsValue kbTop = KnownBitsValue::top(w);
              exitSt = processVar(v, &swTop, &kbTop, nullptr, &u, false);
              return exitSt == StepStatus::Continue;
            });
      }
      if (exitSt == StepStatus::Bottom)
        return failBottom(steps);
      if (exitSt == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }

    while (!worklist.empty()) {
      const llvm::Value *v = worklist.pop();
      const StepStatus st =
          processVar(v, nullptr, nullptr, nullptr, nullptr, false);
      if (st == StepStatus::Bottom)
        return failBottom(steps);
      if (st == StepStatus::BudgetExhausted)
        return {ReducedProductStatus::BudgetExhausted, steps};
    }
    return {ReducedProductStatus::FixedPoint, steps};
  }
};

using ZoneSplitWrappedDomain =
    ReducedDomainProduct<Transition, ZoneDomain, SplitWrappedIntervalDomain,
                         ZoneSplitWrappedReduction>;

using PackedZoneSplitWrappedDomain =
    ReducedDomainProduct<Transition, PackedZoneDomain,
                         SplitWrappedIntervalDomain,
                         PackedZoneSplitWrappedReduction>;

using ZoneSplitWrappedKnownBitsDomain =
    ReducedDomainProduct<Transition, ZoneDomain,
                         ReducedSplitWrappedKnownBitsDomain,
                         ZoneReducedSWKBReduction>;

using PackedZoneSplitWrappedKnownBitsDomain =
    ReducedDomainProduct<Transition, PackedZoneDomain,
                         ReducedSplitWrappedKnownBitsDomain,
                         PackedZoneReducedSWKBReduction>;

} // namespace plasma
} // namespace lotus
