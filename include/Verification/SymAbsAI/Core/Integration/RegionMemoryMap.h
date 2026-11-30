//===-- RegionMemoryMap.h - Sparse partitioned region memory map ----------===//
//
// Sparse, field- and offset-aware memory map keyed by disjoint RegionKey
// partitions. Shared by Sifa native abstract domains and SymAbsAI region
// tracking.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace symabs_ai {

/// Thread-local eviction counter incremented when RegionMemoryMap enforces its
/// entry budget. Used by verification SoundnessLedger audits.
inline std::uint64_t &regionMemoryEvictionCounter() {
  thread_local std::uint64_t count = 0;
  return count;
}

/// Canonical identifier for a memory partition or scalar field slot.
struct RegionKey {
  uint32_t regionId = 0; // 0 = invalid / unknown
  int64_t offset = 0;    // Byte offset within object; -1 = unknown/collapsed
  uint64_t size = 0;     // Byte width of access; 0 = whole-object / unknown
  bool isSummary =
      true; // True => weak updates only (arrays, loops, heap, multi-site)

  bool isValid() const { return regionId != 0; }

  bool isWholeObject() const { return offset < 0 || size == 0; }

  /// True iff writes to this key represent a single runtime scalar slot
  /// eligible for strong updates.
  bool isSingletonScalar() const {
    return regionId != 0 && !isSummary && offset >= 0 && size > 0;
  }

  /// True iff this key's byte range may overlap \p other.
  bool overlaps(const RegionKey &other) const {
    if (regionId == 0 || other.regionId == 0 || regionId != other.regionId)
      return false;
    if (isWholeObject() || other.isWholeObject())
      return true;
    const __int128 aLo = offset;
    const __int128 aHi = aLo + static_cast<__int128>(size);
    const __int128 bLo = other.offset;
    const __int128 bHi = bLo + static_cast<__int128>(other.size);
    return aLo < bHi && bLo < aHi;
  }

  bool operator==(const RegionKey &other) const {
    return regionId == other.regionId && offset == other.offset &&
           size == other.size && isSummary == other.isSummary;
  }

  bool operator!=(const RegionKey &other) const { return !(*this == other); }

  bool operator<(const RegionKey &other) const {
    return std::tie(regionId, offset, size, isSummary) <
           std::tie(other.regionId, other.offset, other.size, other.isSummary);
  }
};

/// Sparse map from RegionKey -> ValT where absent keys denote Top (unknown).
///
/// Operations maintain soundness under partial/overlapping accesses:
/// - Strong updates overwrite exact singleton keys and erase distinct
/// overlapping
///   keys (e.g. a whole-struct memset or union type punning).
/// - Weak updates join with existing value at exact key (default Top => Top)
///   and erase distinct overlapping keys.
template <typename ValT, typename OpsT> class RegionMemoryMap {
public:
  struct SmashedEntry {
    ValT val;
    // A typed summary describes naturally aligned elements relative to the
    // region base. Zero denotes every width and offset (e.g. zeroed bytes).
    uint64_t elemBytes = 0;
  };
  using MapT = std::map<RegionKey, ValT>;
  // Conjunction can retain more than one access-width summary for a region.
  // Iteration remains source-compatible with the previous region-keyed map.
  using SmashedMapT = std::multimap<uint32_t, SmashedEntry>;
  static constexpr std::size_t kDefaultMaxEntries = 128;

  bool empty() const { return map_.empty() && smashed_.empty(); }
  std::size_t size() const { return map_.size() + smashed_.size(); }
  const MapT &entries() const { return map_; }
  const SmashedMapT &smashedEntries() const { return smashed_; }
  void clear() {
    map_.clear();
    smashed_.clear();
  }

  ValT lookupSmashed(uint32_t regionId, uint64_t readBytes = 0) const {
    if (!regionId)
      return OpsT::top();
    const auto exact = findSmashed(regionId, readBytes);
    const auto anyWidth = findSmashed(regionId, 0);
    if (exact != smashed_.end()) {
      if (anyWidth != smashed_.end())
        return intersectFacts(exact->second.val, anyWidth->second.val);
      return exact->second.val;
    }
    return anyWidth == smashed_.end() ? OpsT::top() : anyWidth->second.val;
  }

  /// Install a known summary constraint, without treating it as a memory write.
  /// Callers replacing an existing fact must establish that the new fact holds.
  void setSmashedConstraint(uint32_t regionId, const ValT &val,
                            uint64_t elemBytes = 0) {
    if (!regionId)
      return;
    const auto old = findSmashed(regionId, elemBytes);
    if (old != smashed_.end())
      smashed_.erase(old);
    if (!OpsT::isTop(val))
      smashed_.emplace(regionId, SmashedEntry{val, elemBytes});
  }

  /// Whole-region overwrite: unlike refinement, invalidates all prior cells.
  void setSmashed(uint32_t regionId, const ValT &val, uint64_t elemBytes = 0) {
    havocRegionId(regionId);
    setSmashedConstraint(regionId, val, elemBytes);
  }

  void copyRegionFrom(const RegionMemoryMap &source, uint32_t regionId) {
    if (!regionId || this == &source)
      return;
    havocRegionId(regionId);
    for (const auto &entry : source.map_)
      if (entry.first.regionId == regionId)
        map_.emplace(entry);
    auto range = source.smashed_.equal_range(regionId);
    smashed_.insert(range.first, range.second);
  }

  void updateSmashedOnWrite(uint32_t regionId, const ValT &val,
                            uint64_t writeBytes, int64_t offset = -1) {
    if (!regionId)
      return;
    std::map<uint64_t, ValT> survivors;
    auto range = smashed_.equal_range(regionId);
    for (auto it = range.first; it != range.second; ++it) {
      // A write crossing element boundaries cannot update an element summary
      // by joining the stored scalar. Its bytes affect multiple read values.
      if (!isAlignedAccess(offset, writeBytes) || OpsT::isTop(val) ||
          (it->second.elemBytes != 0 &&
           (writeBytes == 0 || writeBytes != it->second.elemBytes)))
        continue;
      auto joined = OpsT::join(it->second.val, val);
      if (OpsT::isTop(joined))
        continue;
      const uint64_t width =
          it->second.elemBytes ? it->second.elemBytes : writeBytes;
      auto old = survivors.find(width);
      if (old == survivors.end())
        survivors.emplace(width, std::move(joined));
      else if (OpsT::leq(joined, old->second))
        old->second = std::move(joined);
    }
    smashed_.erase(regionId);
    for (const auto &entry : survivors)
      smashed_.emplace(regionId, SmashedEntry{entry.second, entry.first});
  }

  ValT lookup(const RegionKey &key) const {
    if (!key.isValid())
      return OpsT::top();
    const auto exact = map_.find(key);
    if (exact != map_.end())
      return intersectFacts(exact->second, summaryForKey(key));
    return summaryForKey(key);
  }

  ValT load(const std::vector<RegionKey> &targets) const {
    if (targets.empty())
      return OpsT::top();
    auto result = lookup(targets.front());
    for (std::size_t i = 1; i < targets.size() && !OpsT::isTop(result); ++i)
      result = OpsT::join(result, lookup(targets[i]));
    return result;
  }

  void strongUpdate(const RegionKey &key, const ValT &val) {
    if (!key.isValid())
      return;
    eraseOverlappingExcept(key, false);
    if (!OpsT::isTop(val))
      map_.insert_or_assign(key, val);
    updateSmashedOnWrite(key.regionId, val, key.size, key.offset);
    enforceCap();
  }
  void weakUpdate(const RegionKey &key, const ValT &val) {
    if (!key.isValid())
      return;
    const auto old = lookup(key);
    eraseOverlappingExcept(key, true);
    const auto joined = OpsT::join(old, val);
    if (OpsT::isTop(joined))
      map_.erase(key);
    else
      map_.insert_or_assign(key, joined);
    updateSmashedOnWrite(key.regionId, val, key.size, key.offset);
    enforceCap();
  }
  void store(const std::vector<RegionKey> &targets, const ValT &val) {
    if (targets.size() == 1 && targets.front().isSingletonScalar())
      strongUpdate(targets.front(), val);
    else
      for (const auto &key : targets)
        weakUpdate(key, val);
  }

  /// Constraint refinement must not invalidate overlapping facts as a write
  /// would. It also must not evict an input constraint from a meet result.
  template <typename MeetFn>
  void refineCellWithFn(const RegionKey &key, const ValT &value, MeetFn meet) {
    if (!key.isValid())
      return;
    const auto refined = meet(lookup(key), value);
    if (OpsT::isTop(refined))
      map_.erase(key);
    else
      map_.insert_or_assign(key, refined);
  }
  template <typename MeetFn>
  void refineSmashedWithFn(uint32_t regionId, uint64_t elemBytes,
                           const ValT &value, MeetFn meet) {
    if (!regionId)
      return;
    setSmashedConstraint(
        regionId, meet(lookupSmashed(regionId, elemBytes), value), elemBytes);
    normalizeIntersection(meet);
  }

  void havocRegionId(uint32_t regionId) {
    if (!regionId)
      return;
    for (auto it = map_.begin(); it != map_.end();)
      if (it->first.regionId == regionId)
        it = map_.erase(it);
      else
        ++it;
    smashed_.erase(regionId);
  }
  void havocRegions(const std::vector<RegionKey> &keys) {
    for (const auto &key : keys) {
      if (!key.isValid())
        continue;
      if (key.isWholeObject()) {
        havocRegionId(key.regionId);
        continue;
      }
      eraseOverlappingExcept(key, false);
      smashed_.erase(key.regionId);
    }
  }
  template <typename Pred> void eraseIf(Pred pred) {
    for (auto it = map_.begin(); it != map_.end();)
      if (pred(it->first))
        it = map_.erase(it);
      else
        ++it;
    for (auto it = smashed_.begin(); it != smashed_.end();)
      if (pred(RegionKey{it->first, -1, it->second.elemBytes, true}))
        it = smashed_.erase(it);
      else
        ++it;
  }
  template <typename Fn> void transformValues(Fn fn) {
    for (auto it = map_.begin(); it != map_.end();) {
      fn(it->second);
      if (OpsT::isTop(it->second))
        it = map_.erase(it);
      else
        ++it;
    }
    for (auto it = smashed_.begin(); it != smashed_.end();) {
      fn(it->second.val);
      if (OpsT::isTop(it->second.val))
        it = smashed_.erase(it);
      else
        ++it;
    }
  }

  void foldRecentToSummary(uint32_t recentId, uint32_t summaryId) {
    if (!recentId || !summaryId || recentId == summaryId)
      return;
    RegionMemoryMap recent, summary;
    recent.copyRegionFrom(*this, recentId);
    summary.copyRegionFrom(*this, summaryId);
    RegionMemoryMap renamed;
    for (const auto &entry : recent.map_) {
      RegionKey key = entry.first;
      key.regionId = summaryId;
      key.isSummary = true;
      renamed.map_.emplace(key, entry.second);
    }
    for (const auto &entry : recent.smashed_)
      renamed.setSmashedConstraint(summaryId, entry.second.val,
                                   entry.second.elemBytes);
    summary.joinWith(renamed);
    havocRegionId(recentId);
    copyRegionFrom(summary, summaryId);
  }

  bool leq(const RegionMemoryMap &other) const {
    for (const auto &entry : other.map_)
      if (!OpsT::leq(lookup(entry.first), entry.second))
        return false;
    for (const auto &entry : other.smashed_)
      if (!OpsT::leq(lookupSmashed(entry.first, entry.second.elemBytes),
                     entry.second.val))
        return false;
    return true;
  }
  void joinWith(const RegionMemoryMap &other) {
    if (*this == other)
      return;
    combineWith(other,
                [](const ValT &a, const ValT &b) { return OpsT::join(a, b); });
  }
  void widenWith(const RegionMemoryMap &other) {
    widenWithFn(other,
                [](const ValT &a, const ValT &b) { return OpsT::widen(a, b); });
  }
  template <typename WidenFn>
  void widenWithFn(const RegionMemoryMap &other, WidenFn widen) {
    if (*this == other)
      return;
    combineWith(other, std::forward<WidenFn>(widen));
  }
  template <typename MeetFn>
  void meetWithFn(const RegionMemoryMap &other, MeetFn meet) {
    combineWith(other, meet);
    normalizeIntersection(meet);
  }
  template <typename NarrowFn>
  void narrowWithFn(const RegionMemoryMap &other, NarrowFn narrow) {
    meetWithFn(other, std::forward<NarrowFn>(narrow));
  }

  bool operator==(const RegionMemoryMap &other) const {
    if (map_.size() != other.map_.size() ||
        smashed_.size() != other.smashed_.size())
      return false;
    for (const auto &entry : map_) {
      auto found = other.map_.find(entry.first);
      if (found == other.map_.end() ||
          !OpsT::equals(entry.second, found->second))
        return false;
    }
    for (const auto &entry : smashed_) {
      auto found = other.findSmashed(entry.first, entry.second.elemBytes);
      if (found == other.smashed_.end() ||
          !OpsT::equals(entry.second.val, found->second.val))
        return false;
    }
    return true;
  }
  bool operator!=(const RegionMemoryMap &other) const {
    return !(*this == other);
  }

private:
  MapT map_;
  SmashedMapT smashed_;
  using SummaryKey = std::pair<uint32_t, uint64_t>;

  static bool isAlignedAccess(int64_t offset, uint64_t width) {
    return width == 1 || (width > 0 && offset >= 0 &&
                          static_cast<uint64_t>(offset) % width == 0);
  }

  ValT summaryForKey(const RegionKey &key) const {
    return lookupSmashed(key.regionId,
                         isAlignedAccess(key.offset, key.size) ? key.size : 0);
  }

  template <typename Ops>
  static auto intersectFactsImpl(const ValT &a, const ValT &b, int)
      -> decltype(Ops::meet(a, b)) {
    return Ops::meet(a, b);
  }
  template <typename Ops>
  static ValT intersectFactsImpl(const ValT &a, const ValT &b, long) {
    // Flat carriers lack a per-value bottom; every consistent pair of facts
    // is comparable. Their enclosing state meet detects conflicting atoms.
    // Symbolic carriers without exact intersection retain one sound fact.
    return Ops::leq(b, a) ? b : a;
  }
  static ValT intersectFacts(const ValT &a, const ValT &b) {
    return intersectFactsImpl<OpsT>(a, b, 0);
  }

  typename SmashedMapT::iterator findSmashed(uint32_t regionId,
                                             uint64_t width) {
    auto range = smashed_.equal_range(regionId);
    for (auto it = range.first; it != range.second; ++it)
      if (it->second.elemBytes == width)
        return it;
    return smashed_.end();
  }
  typename SmashedMapT::const_iterator findSmashed(uint32_t regionId,
                                                   uint64_t width) const {
    auto range = smashed_.equal_range(regionId);
    for (auto it = range.first; it != range.second; ++it)
      if (it->second.elemBytes == width)
        return it;
    return smashed_.end();
  }

  template <typename CombineFn>
  void combineWith(const RegionMemoryMap &other, CombineFn combine) {
    RegionMemoryMap result;
    std::set<SummaryKey> summaries;
    for (const auto &entry : smashed_)
      summaries.emplace(entry.first, entry.second.elemBytes);
    for (const auto &entry : other.smashed_)
      summaries.emplace(entry.first, entry.second.elemBytes);
    for (const auto &key : summaries) {
      const auto value = combine(lookupSmashed(key.first, key.second),
                                 other.lookupSmashed(key.first, key.second));
      result.setSmashedConstraint(key.first, value, key.second);
    }
    std::set<RegionKey> cells;
    for (const auto &entry : map_)
      cells.insert(entry.first);
    for (const auto &entry : other.map_)
      cells.insert(entry.first);
    for (const auto &key : cells) {
      const auto value = combine(lookup(key), other.lookup(key));
      if (!OpsT::isTop(value))
        result.map_.emplace(key, value);
    }
    *this = std::move(result);
    // Lattice operations preserve the carrier's facts even if a prior meet
    // exceeds the forward-write budget. In particular, join(x,x) stays x.
  }

  template <typename MeetFn> void normalizeIntersection(MeetFn meet) {
    for (auto it = smashed_.begin(); it != smashed_.end(); ++it) {
      if (it->second.elemBytes == 0)
        continue;
      auto anyWidth = findSmashed(it->first, 0);
      if (anyWidth != smashed_.end())
        it->second.val = meet(it->second.val, anyWidth->second.val);
    }
    for (auto &entry : map_) {
      const auto summary = summaryForKey(entry.first);
      entry.second = meet(entry.second, summary);
    }
    for (auto it = map_.begin(); it != map_.end();)
      if (OpsT::isTop(it->second))
        it = map_.erase(it);
      else
        ++it;
    for (auto it = smashed_.begin(); it != smashed_.end();)
      if (OpsT::isTop(it->second.val))
        it = smashed_.erase(it);
      else
        ++it;
    // Do not impose the forward-transfer entry budget here. Evicting facts
    // during intersection can violate result <= both inputs.
  }

  void eraseOverlappingExcept(const RegionKey &key, bool keepExact) {
    for (auto it = map_.begin(); it != map_.end();)
      if ((!keepExact || it->first != key) && key.overlaps(it->first))
        it = map_.erase(it);
      else
        ++it;
  }
  void enforceCap() {
    while (map_.size() > kDefaultMaxEntries) {
      map_.erase(std::prev(map_.end()));
      ++regionMemoryEvictionCounter();
    }
  }
};

} // namespace symabs_ai
