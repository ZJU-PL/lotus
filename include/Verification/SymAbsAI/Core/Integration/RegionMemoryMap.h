//===-- RegionMemoryMap.h - Sparse partitioned region memory map ----------===//
//
// Sparse, field- and offset-aware memory map keyed by disjoint RegionKey
// partitions. Shared by Plasma native abstract domains and SymAbsAI region
// tracking.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <type_traits>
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
  static constexpr std::size_t kDefaultMaxEntries = 256;

  void setMaxEntries(std::size_t maxEntries) {
    maxEntries_ = std::max<std::size_t>(1, maxEntries);
    enforceCap();
  }
  std::size_t maxEntries() const noexcept { return maxEntries_; }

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

  /// Copy a set of simultaneous constraints, not a sequence of stores. A
  /// missing mapping drops the fact; callers must discard ambiguous mappings
  /// (including alternatives whose source is implicitly top). A repeated
  /// destination can only retain the join of its contributing values.
  template <typename Rename, typename Convert>
  void copyMappedFrom(const RegionMemoryMap &source, Rename rename,
                      Convert convert) {
    assert(this != &source);
    for (const auto &[key, value] : source.map_) {
      if (auto dst = rename(key)) {
        auto translated = convert(value);
        auto inserted = map_.try_emplace(*dst, translated);
        if (!inserted.second)
          inserted.first->second = OpsT::join(inserted.first->second, translated);
      }
    }
    for (const auto &[id, entry] : source.smashed_) {
      if (auto dst = rename(RegionKey{id, -1, entry.elemBytes, true})) {
        auto translated = convert(entry.val);
        auto prev = findSmashed(dst->regionId, entry.elemBytes);
        if (prev != smashed_.end())
          prev->second.val = OpsT::join(prev->second.val, translated);
        else
          smashed_.emplace(dst->regionId,
                           SmashedEntry{translated, entry.elemBytes});
      }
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
    enforceCap();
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
    const ValT cross = lookupCrossWidth(key);
    const ValT summary = summaryForKey(key);
    if (OpsT::isTop(cross))
      return summary;
    if (OpsT::isTop(summary))
      return cross;
    return intersectFacts(cross, summary);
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

  /// Explicitly fold all exact entries of `(regionId, width)` (joined with
  /// \p defaultUnwritten) into `smashed_` and erase those individual cells to
  /// free map capacity (Crab `array_adaptive` style).
  ///
  /// Soundness invariant: if unaligned or mismatched-width exact cells remain
  /// in \p regionId (for `width > 0`), no region-wide summary at `width` is
  /// installed (and any stale summary at `width` is dropped), while the
  /// matching cells are still erased to reclaim map capacity.
  void adaptiveSmashRegion(uint32_t regionId, uint64_t width,
                           ValT defaultUnwritten = OpsT::top()) {
    if (!regionId)
      return;
    const ValT existingSummary = lookupSmashed(regionId, width);
    ValT acc = OpsT::isTop(defaultUnwritten)
                   ? existingSummary
                   : (OpsT::isTop(existingSummary)
                          ? defaultUnwritten
                          : intersectFacts(existingSummary, defaultUnwritten));
    bool hasConflictingCell = false;
    for (auto it = map_.begin(); it != map_.end();) {
      if (it->first.regionId != regionId) {
        ++it;
        continue;
      }
      const bool matchesWidth =
          (width == 0) ||
          (!it->first.isWholeObject() && it->first.size == width &&
           isAlignedAccess(it->first.offset, width));
      if (matchesWidth) {
        acc = OpsT::join(acc, lookup(it->first));
        it = map_.erase(it);
      } else {
        hasConflictingCell = true;
        ++it;
      }
    }
    if (hasConflictingCell) {
      auto sm = findSmashed(regionId, width);
      if (sm != smashed_.end())
        smashed_.erase(sm);
      return;
    }
    setSmashedConstraint(regionId, acc, width);
  }

  /// Sound cell-relocating `memcpy`/`memmove` over `[srcBaseOff, srcBaseOff +
  /// numBytes)` -> `[dstBaseOff, dstBaseOff + numBytes)`.
  ///
  /// Snapshots source cells and summaries before mutating `dstRegion` so
  /// overlapping `dstRegion == srcRegion` (`memmove`) transfers remain exact.
  void copyRange(uint32_t dstRegion, int64_t dstBaseOff, uint32_t srcRegion,
                 int64_t srcBaseOff, uint64_t numBytes, bool dstMustAlias) {
    if (!dstRegion || !srcRegion || numBytes == 0)
      return;
    if (dstBaseOff < 0) {
      const ValT dstAny = lookupSmashed(dstRegion, 0);
      const ValT srcAny =
          (srcRegion == dstRegion) ? dstAny : lookupSmashed(srcRegion, 0);
      havocRegionId(dstRegion);
      if (!OpsT::isTop(dstAny) && !OpsT::isTop(srcAny))
        setSmashedConstraint(dstRegion, OpsT::join(dstAny, srcAny), 0);
      return;
    }

    const __int128 dstLo = dstBaseOff;
    const __int128 dstHi = dstLo + static_cast<__int128>(numBytes);

    std::map<uint64_t, ValT> srcSmashed;
    {
      auto sr = smashed_.equal_range(srcRegion);
      for (auto it = sr.first; it != sr.second; ++it)
        srcSmashed.emplace(it->second.elemBytes, it->second.val);
    }
    auto lookupSrcSmashed = [&](uint64_t width) -> ValT {
      auto exact = srcSmashed.find(width);
      auto any = srcSmashed.find(0);
      if (exact != srcSmashed.end()) {
        if (any != srcSmashed.end())
          return intersectFacts(exact->second, any->second);
        return exact->second;
      }
      return any != srcSmashed.end() ? any->second : OpsT::top();
    };

    if (srcBaseOff < 0) {
      const ValT srcAny = lookupSrcSmashed(0);
      for (auto it = map_.begin(); it != map_.end();) {
        if (it->first.regionId != dstRegion) {
          ++it;
          continue;
        }
        if (it->first.isWholeObject()) {
          it = map_.erase(it);
          continue;
        }
        const __int128 cLo = it->first.offset;
        const __int128 cHi = cLo + static_cast<__int128>(it->first.size);
        if (cLo < dstHi && dstLo < cHi) {
          if (!OpsT::isTop(srcAny) && cLo >= dstLo && cHi <= dstHi) {
            const ValT updated =
                dstMustAlias ? srcAny : OpsT::join(lookup(it->first), srcAny);
            if (OpsT::isTop(updated))
              it = map_.erase(it);
            else {
              it->second = updated;
              ++it;
            }
          } else {
            it = map_.erase(it);
          }
        } else {
          ++it;
        }
      }
      std::map<uint64_t, ValT> surviving;
      auto dr = smashed_.equal_range(dstRegion);
      for (auto it = dr.first; it != dr.second; ++it) {
        const uint64_t w = it->second.elemBytes;
        if (OpsT::isTop(srcAny))
          continue;
        if (w == 0 || w == 1 ||
            (static_cast<uint64_t>(dstBaseOff) % w == 0 && numBytes % w == 0)) {
          auto joined = OpsT::join(it->second.val, srcAny);
          if (!OpsT::isTop(joined))
            surviving.emplace(w, std::move(joined));
        }
      }
      smashed_.erase(dstRegion);
      for (const auto &s : surviving)
        smashed_.emplace(dstRegion, SmashedEntry{s.second, s.first});
      enforceCap();
      return;
    }

    const __int128 srcLo = srcBaseOff;
    const __int128 srcHi = srcLo + static_cast<__int128>(numBytes);

    struct RelocatedCell {
      int64_t dstOffset = 0;
      uint64_t size = 0;
      ValT val;
    };
    std::vector<RelocatedCell> copiedCells;
    for (const auto &entry : map_) {
      const RegionKey &k = entry.first;
      if (k.regionId != srcRegion || k.isWholeObject())
        continue;
      const __int128 cLo = k.offset;
      const __int128 cHi = cLo + static_cast<__int128>(k.size);
      if (cLo >= srcLo && cHi <= srcHi) {
        const __int128 newOff = dstLo + (cLo - srcLo);
        if (newOff >= 0 &&
            newOff <=
                static_cast<__int128>(std::numeric_limits<int64_t>::max())) {
          ValT effVal = lookup(k);
          if (!OpsT::isTop(effVal)) {
            copiedCells.push_back(RelocatedCell{static_cast<int64_t>(newOff),
                                                k.size, std::move(effVal)});
          }
        }
      }
    }

    std::map<uint64_t, ValT> oldDstSmashed;
    {
      auto dr = smashed_.equal_range(dstRegion);
      for (auto it = dr.first; it != dr.second; ++it)
        oldDstSmashed.emplace(it->second.elemBytes, it->second.val);
    }
    auto lookupOldDstSmashed = [&](uint64_t width) -> ValT {
      auto exact = oldDstSmashed.find(width);
      auto any = oldDstSmashed.find(0);
      if (exact != oldDstSmashed.end()) {
        if (any != oldDstSmashed.end())
          return intersectFacts(exact->second, any->second);
        return exact->second;
      }
      return any != oldDstSmashed.end() ? any->second : OpsT::top();
    };

    auto findCopiedVal = [&](int64_t dstOff, uint64_t sz) -> ValT {
      for (const auto &rc : copiedCells) {
        if (rc.dstOffset == dstOff && rc.size == sz)
          return rc.val;
      }
      const __int128 sOff = srcLo + (static_cast<__int128>(dstOff) - dstLo);
      const bool srcAligned =
          sz == 1 ||
          (sz > 0 && sOff >= 0 && static_cast<uint64_t>(sOff) % sz == 0);
      return lookupSrcSmashed(srcAligned ? sz : 0);
    };

    if (dstMustAlias) {
      for (auto it = map_.begin(); it != map_.end();) {
        if (it->first.regionId != dstRegion) {
          ++it;
          continue;
        }
        if (it->first.isWholeObject()) {
          it = map_.erase(it);
          continue;
        }
        const __int128 cLo = it->first.offset;
        const __int128 cHi = cLo + static_cast<__int128>(it->first.size);
        if (cLo < dstHi && dstLo < cHi)
          it = map_.erase(it);
        else
          ++it;
      }
    } else {
      for (auto it = map_.begin(); it != map_.end();) {
        if (it->first.regionId != dstRegion) {
          ++it;
          continue;
        }
        if (it->first.isWholeObject()) {
          it = map_.erase(it);
          continue;
        }
        const __int128 cLo = it->first.offset;
        const __int128 cHi = cLo + static_cast<__int128>(it->first.size);
        if (!(cLo < dstHi && dstLo < cHi)) {
          ++it;
          continue;
        }
        if (cLo >= dstLo && cHi <= dstHi) {
          const ValT srcVal = findCopiedVal(it->first.offset, it->first.size);
          const ValT joined = OpsT::join(lookup(it->first), srcVal);
          if (OpsT::isTop(joined))
            it = map_.erase(it);
          else {
            it->second = joined;
            ++it;
          }
        } else {
          it = map_.erase(it);
        }
      }
    }

    std::map<uint64_t, ValT> newDstSmashed;
    for (const auto &ds : oldDstSmashed) {
      const uint64_t w = ds.first;
      if (w == 0) {
        ValT srcAny = lookupSrcSmashed(0);
        if (!OpsT::isTop(srcAny)) {
          auto joined = OpsT::join(ds.second, srcAny);
          if (!OpsT::isTop(joined))
            newDstSmashed.emplace(0, std::move(joined));
        }
      } else {
        const bool dstAligned =
            w == 1 ||
            (static_cast<uint64_t>(dstBaseOff) % w == 0 && numBytes % w == 0);
        if (!dstAligned)
          continue;
        const bool srcAligned =
            w == 1 || (static_cast<uint64_t>(srcBaseOff) % w == 0);
        ValT srcForW = lookupSrcSmashed(srcAligned ? w : 0);
        if (!OpsT::isTop(srcForW)) {
          auto joined = OpsT::join(ds.second, srcForW);
          if (!OpsT::isTop(joined))
            newDstSmashed.emplace(w, std::move(joined));
        }
      }
    }
    smashed_.erase(dstRegion);
    for (const auto &s : newDstSmashed)
      smashed_.emplace(dstRegion, SmashedEntry{s.second, s.first});

    for (const auto &rc : copiedCells) {
      RegionKey dstKey{dstRegion, rc.dstOffset, rc.size, false};
      if (dstMustAlias) {
        map_.insert_or_assign(dstKey, rc.val);
      } else {
        if (map_.find(dstKey) == map_.end() &&
            map_.find(RegionKey{dstRegion, rc.dstOffset, rc.size, true}) ==
                map_.end()) {
          const bool aligned = isAlignedAccess(rc.dstOffset, rc.size);
          const ValT oldDst = lookupOldDstSmashed(aligned ? rc.size : 0);
          const ValT joined = OpsT::join(oldDst, rc.val);
          if (!OpsT::isTop(joined))
            map_.insert_or_assign(dstKey, joined);
        }
      }
    }

    if (dstMustAlias) {
      constexpr uint64_t kMaxMaterializedCells = 16;
      for (const auto &ss : srcSmashed) {
        const uint64_t w = ss.first;
        if (w == 0 || OpsT::isTop(ss.second))
          continue;
        if (static_cast<uint64_t>(srcBaseOff) % w != 0 ||
            static_cast<uint64_t>(dstBaseOff) % w != 0 || numBytes % w != 0)
          continue;
        const uint64_t count = numBytes / w;
        if (count == 0 || count > kMaxMaterializedCells)
          continue;
        for (uint64_t i = 0; i < count; ++i) {
          const int64_t off = dstBaseOff + static_cast<int64_t>(i * w);
          RegionKey dstKey{dstRegion, off, w, false};
          bool overlapsExisting = false;
          for (const auto &entry : map_) {
            if (entry.first.regionId == dstRegion &&
                dstKey.overlaps(entry.first)) {
              overlapsExisting = true;
              break;
            }
          }
          if (!overlapsExisting)
            map_.emplace(dstKey, ss.second);
        }
      }
    }

    enforceCap();
  }

  /// IKOS-style safe/unsafe split `memset`:
  /// - `[unsafeOff, unsafeOff + unsafeLen)` is the may-be-written range
  ///   (`unsafeOff < 0` denotes unknown/whole-region unsafe range).
  /// - `[safeOff, safeOff + safeLen)` is the definitely-written range (when
  ///   `mustAlias` is true and `safeOff >= 0 && safeLen > 0`).
  /// - \p zeroVal is the abstract value for zero-initialized cells (or byte
  ///   value for 1-byte cells; pass `OpsT::top()` if the fill value is
  ///   unknown or non-zero for multi-byte widths).
  void memsetRange(uint32_t regionId, int64_t safeOff, uint64_t safeLen,
                   int64_t unsafeOff, uint64_t unsafeLen, const ValT &zeroVal,
                   bool mustAlias) {
    if (!regionId)
      return;
    if (unsafeOff >= 0 && unsafeLen == 0 && safeLen == 0)
      return;

    const bool hasSafe = safeOff >= 0 && safeLen > 0 && !OpsT::isTop(zeroVal);
    const __int128 safeLo = safeOff;
    const __int128 safeHi = safeLo + static_cast<__int128>(safeLen);
    const bool wholeUnsafe = unsafeOff < 0;
    const __int128 unsafeLo = unsafeOff;
    const __int128 unsafeHi = unsafeLo + static_cast<__int128>(unsafeLen);

    for (auto it = map_.begin(); it != map_.end();) {
      if (it->first.regionId != regionId) {
        ++it;
        continue;
      }
      if (it->first.isWholeObject()) {
        it = map_.erase(it);
        continue;
      }
      const __int128 cLo = it->first.offset;
      const __int128 cHi = cLo + static_cast<__int128>(it->first.size);
      const bool inSafe = hasSafe && cLo >= safeLo && cHi <= safeHi;
      const bool hitsUnsafe =
          wholeUnsafe || (unsafeLen > 0 && cLo < unsafeHi && unsafeLo < cHi) ||
          (hasSafe && cLo < safeHi && safeLo < cHi);
      if (inSafe) {
        if (mustAlias) {
          it->second = zeroVal;
          ++it;
        } else {
          const ValT joined = OpsT::join(lookup(it->first), zeroVal);
          if (OpsT::isTop(joined))
            it = map_.erase(it);
          else {
            it->second = joined;
            ++it;
          }
        }
      } else if (hitsUnsafe) {
        if (it->first.size == 1 && !OpsT::isTop(zeroVal)) {
          const ValT joined = OpsT::join(lookup(it->first), zeroVal);
          if (OpsT::isTop(joined))
            it = map_.erase(it);
          else {
            it->second = joined;
            ++it;
          }
        } else {
          it = map_.erase(it);
        }
      } else {
        ++it;
      }
    }

    // Update smashed summaries soundly for the written range.
    std::map<uint64_t, ValT> surviving;
    auto sr = smashed_.equal_range(regionId);
    for (auto it = sr.first; it != sr.second; ++it) {
      const uint64_t w = it->second.elemBytes;
      if (OpsT::isTop(zeroVal))
        continue;
      if (w == 1) {
        auto joined = OpsT::join(it->second.val, zeroVal);
        if (!OpsT::isTop(joined))
          surviving.emplace(1, std::move(joined));
      } else if (w > 1 && !wholeUnsafe && hasSafe && safeOff == unsafeOff &&
                 safeLen == unsafeLen &&
                 static_cast<uint64_t>(safeOff) % w == 0 && safeLen % w == 0) {
        auto joined = OpsT::join(it->second.val, zeroVal);
        if (!OpsT::isTop(joined))
          surviving.emplace(w, std::move(joined));
      }
    }
    smashed_.erase(regionId);
    for (const auto &s : surviving)
      smashed_.emplace(regionId, SmashedEntry{s.second, s.first});

    // Materialize exact zero-initialized cells for bounded definitely-zeroed
    // ranges when no overlapping cell was already updated in place.
    if (mustAlias && hasSafe) {
      auto tryInsert = [&](int64_t off, uint64_t sz) {
        RegionKey k{regionId, off, sz, false};
        for (const auto &entry : map_) {
          if (entry.first.regionId == regionId && k.overlaps(entry.first))
            return;
        }
        map_.emplace(k, zeroVal);
      };
      if (safeLen == 1 || safeLen == 2 || safeLen == 4 || safeLen == 8) {
        tryInsert(safeOff, safeLen);
      } else if (safeLen <= 64) {
        uint64_t chunk = 0;
        if (static_cast<uint64_t>(safeOff) % 4 == 0 && safeLen % 4 == 0)
          chunk = 4;
        else if (static_cast<uint64_t>(safeOff) % 8 == 0 && safeLen % 8 == 0)
          chunk = 8;
        else if (safeLen <= 16)
          chunk = 1;
        if (chunk > 0) {
          for (uint64_t off = 0; off < safeLen; off += chunk)
            tryInsert(safeOff + static_cast<int64_t>(off), chunk);
        }
      }
    }

    enforceCap();
  }

  /// IKOS-style stride-aware range weak update (`write_realize_range_cells`):
  /// for every existing exact cell `c` in \p regionId overlapping
  /// `[minOff, maxOff + writeSize)`:
  /// - If `c.size == writeSize`, `minOff <= c.offset <= maxOff`, and either
  ///   `minOff == maxOff` or (`stride >= writeSize && (c.offset - minOff) %
  ///   stride == 0`), performs a weak update `join(c.val, val)` instead of
  ///   killing `c` to Top.
  /// - If `stride >= writeSize` and `c` lies strictly in an unwritten gap
  ///   between stride steps, leaves `c` untouched.
  /// - Otherwise (misaligned partial overlap possible), erases `c` soundly.
  void weakUpdateRangeWithStride(uint32_t regionId, int64_t minOff,
                                 int64_t maxOff, uint64_t stride,
                                 uint64_t writeSize, const ValT &val) {
    if (!regionId)
      return;
    if (minOff > maxOff)
      return;
    if (minOff < 0 || writeSize == 0) {
      havocRegionId(regionId);
      return;
    }

    const __int128 rangeLo = minOff;
    const __int128 rangeHi =
        static_cast<__int128>(maxOff) + static_cast<__int128>(writeSize);
    const bool singletonOffset = (minOff == maxOff);
    const bool safeStride = (stride > 0 && stride >= writeSize);

    for (auto it = map_.begin(); it != map_.end();) {
      if (it->first.regionId != regionId) {
        ++it;
        continue;
      }
      if (it->first.isWholeObject()) {
        it = map_.erase(it);
        continue;
      }
      const __int128 cLo = it->first.offset;
      const __int128 cHi = cLo + static_cast<__int128>(it->first.size);
      if (!(cLo < rangeHi && rangeLo < cHi)) {
        ++it;
        continue;
      }

      bool exactAlignedHit = false;
      bool strictlyInGap = false;
      if (singletonOffset) {
        if (it->first.offset == minOff && it->first.size == writeSize)
          exactAlignedHit = true;
      } else if (safeStride && it->first.offset >= minOff) {
        const uint64_t delta = static_cast<uint64_t>(it->first.offset - minOff);
        const uint64_t rem = delta % stride;
        const uint64_t stepIdx = delta / stride;
        if (rem == 0 && it->first.offset <= maxOff &&
            it->first.size == writeSize) {
          exactAlignedHit = true;
        } else if (rem >= writeSize) {
          const __int128 nextStepLo =
              rangeLo + static_cast<__int128>(stepIdx + 1) *
                            static_cast<__int128>(stride);
          if (cHi <= nextStepLo)
            strictlyInGap = true;
        }
      }

      if (strictlyInGap) {
        ++it;
      } else if (exactAlignedHit) {
        const ValT joined = OpsT::join(lookup(it->first), val);
        if (OpsT::isTop(joined))
          it = map_.erase(it);
        else {
          it->second = joined;
          ++it;
        }
      } else {
        it = map_.erase(it);
      }
    }

    // Update smashed summaries soundly for the strided write range.
    const bool allWritesNaturallyAligned =
        isAlignedAccess(minOff, writeSize) &&
        (singletonOffset || (stride > 0 && stride % writeSize == 0));
    std::map<uint64_t, ValT> survivors;
    auto sr = smashed_.equal_range(regionId);
    for (auto it = sr.first; it != sr.second; ++it) {
      if (OpsT::isTop(val) || !allWritesNaturallyAligned)
        continue;
      const uint64_t elemW = it->second.elemBytes;
      if (elemW != 0 && elemW != writeSize)
        continue;
      auto joined = OpsT::join(it->second.val, val);
      if (OpsT::isTop(joined))
        continue;
      const uint64_t targetW = elemW ? elemW : writeSize;
      auto old = survivors.find(targetW);
      if (old == survivors.end())
        survivors.emplace(targetW, std::move(joined));
      else if (OpsT::leq(joined, old->second))
        old->second = std::move(joined);
    }
    smashed_.erase(regionId);
    for (const auto &entry : survivors)
      smashed_.emplace(regionId, SmashedEntry{entry.second, entry.first});

    enforceCap();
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
  std::size_t maxEntries_ = kDefaultMaxEntries;
  using SummaryKey = std::pair<uint32_t, uint64_t>;

  static bool isAlignedAccess(int64_t offset, uint64_t width) {
    return width == 1 || (width > 0 && offset >= 0 &&
                          static_cast<uint64_t>(offset) % width == 0);
  }

  ValT summaryForKey(const RegionKey &key) const {
    return lookupSmashed(key.regionId,
                         isAlignedAccess(key.offset, key.size) ? key.size : 0);
  }

  static constexpr uint64_t byteMaskForWidth(uint64_t numBytes) noexcept {
    return (numBytes == 0)
               ? uint64_t{0}
               : (numBytes >= 8 ? ~uint64_t{0}
                                : ((uint64_t{1} << (numBytes * 8)) - 1));
  }

  static constexpr int64_t minSignedForBytes(uint64_t numBytes) noexcept {
    if (numBytes >= 8)
      return std::numeric_limits<int64_t>::min();
    if (numBytes == 0)
      return 0;
    return -static_cast<int64_t>(uint64_t{1} << (numBytes * 8 - 1));
  }

  static constexpr int64_t maxSignedForBytes(uint64_t numBytes) noexcept {
    if (numBytes >= 8)
      return std::numeric_limits<int64_t>::max();
    if (numBytes == 0)
      return 0;
    return static_cast<int64_t>((uint64_t{1} << (numBytes * 8 - 1)) - 1);
  }

  template <typename Ops>
  static auto asConstantBytesImpl(const ValT &v, uint64_t numBytes, int)
      -> decltype(std::optional<uint64_t>(Ops::asConstantBytes(v, numBytes))) {
    return Ops::asConstantBytes(v, numBytes);
  }
  template <typename Ops>
  static std::optional<uint64_t> asConstantBytesImpl(const ValT &, uint64_t,
                                                     long) {
    return std::nullopt;
  }

  template <typename Ops>
  static auto fromConstantBytesImpl(uint64_t rawBits, uint64_t numBytes, int)
      -> decltype(Ops::fromConstantBytes(rawBits, numBytes)) {
    return Ops::fromConstantBytes(rawBits, numBytes);
  }
  template <typename Ops>
  static ValT fromConstantBytesImpl(uint64_t, uint64_t, long) {
    return OpsT::top();
  }

  template <typename Ops>
  static auto hasByteCodecImpl(int)
      -> std::bool_constant<
          std::is_same_v<decltype(Ops::asConstantBytes(
                             std::declval<const ValT &>(), uint64_t{1})),
                         std::optional<uint64_t>> &&
          std::is_same_v<
              decltype(Ops::fromConstantBytes(uint64_t{0}, uint64_t{1})),
              ValT>>;
  template <typename Ops>
  static std::false_type hasByteCodecImpl(long);
  static constexpr bool kHasByteCodec =
      decltype(hasByteCodecImpl<OpsT>(0))::value;

  template <typename Ops>
  static auto asSignedIntervalImpl(const ValT &v, int)
      -> decltype(std::optional<std::pair<int64_t, int64_t>>(
          Ops::asSignedInterval(v))) {
    return Ops::asSignedInterval(v);
  }
  template <typename Ops>
  static std::optional<std::pair<int64_t, int64_t>>
  asSignedIntervalImpl(const ValT &, long) {
    return std::nullopt;
  }

  template <typename Ops>
  static auto fromSignedIntervalImpl(int64_t lo, int64_t hi, uint64_t numBytes,
                                     int)
      -> decltype(Ops::fromSignedInterval(lo, hi, numBytes)) {
    return Ops::fromSignedInterval(lo, hi, numBytes);
  }
  template <typename Ops>
  static ValT fromSignedIntervalImpl(int64_t, int64_t, uint64_t, long) {
    return OpsT::top();
  }

  template <typename Ops>
  static auto hasSignedIntervalCodecImpl(int)
      -> std::bool_constant<
          std::is_same_v<decltype(Ops::asSignedInterval(
                             std::declval<const ValT &>())),
                         std::optional<std::pair<int64_t, int64_t>>> &&
          std::is_same_v<decltype(Ops::fromSignedInterval(
                             int64_t{0}, int64_t{0}, uint64_t{1})),
                         ValT>>;
  template <typename Ops>
  static std::false_type hasSignedIntervalCodecImpl(long);
  static constexpr bool kHasSignedIntervalCodec =
      decltype(hasSignedIntervalCodecImpl<OpsT>(0))::value;

  ValT lookupCrossWidth(const RegionKey &key) const {
    if constexpr (!kHasByteCodec && !kHasSignedIntervalCodec) {
      return OpsT::top();
    }
    if (key.isWholeObject() || key.size == 0 || key.size > 8 || map_.empty())
      return OpsT::top();

    const int64_t rLo = key.offset;
    const __int128 rHi128 =
        static_cast<__int128>(rLo) + static_cast<__int128>(key.size);
    if (rHi128 > std::numeric_limits<int64_t>::max())
      return OpsT::top();
    const int64_t rHi = static_cast<int64_t>(rHi128);

    struct SliceCell {
      int64_t lo = 0;
      int64_t hi = 0;
      const ValT *val = nullptr;
    };
    std::vector<SliceCell> overlapping;
    auto it = map_.lower_bound(
        RegionKey{key.regionId, std::numeric_limits<int64_t>::min(), 0, false});
    for (; it != map_.end() && it->first.regionId == key.regionId; ++it) {
      const RegionKey &ck = it->first;
      if (ck.isWholeObject() || ck.size == 0 || ck.size > 8)
        continue;
      const __int128 cHi128 =
          static_cast<__int128>(ck.offset) + static_cast<__int128>(ck.size);
      if (cHi128 > std::numeric_limits<int64_t>::max())
        continue;
      const int64_t cLo = ck.offset;
      const int64_t cHi = static_cast<int64_t>(cHi128);
      if (!(cLo < rHi && rLo < cHi))
        continue;

      // 1. Single enclosing cell (narrow read inside wider write).
      if (cLo <= rLo && rHi <= cHi) {
        if constexpr (kHasByteCodec) {
          if (auto raw =
                  asConstantBytesImpl<OpsT>(it->second, ck.size, 0)) {
            const uint64_t shift = static_cast<uint64_t>(rLo - cLo);
            const uint64_t sliced =
                (*raw >> (8 * shift)) & byteMaskForWidth(key.size);
            return fromConstantBytesImpl<OpsT>(sliced, key.size, 0);
          }
        }
        if constexpr (kHasSignedIntervalCodec) {
          if (auto iv = asSignedIntervalImpl<OpsT>(it->second, 0)) {
            if (rLo == cLo && iv->first >= minSignedForBytes(key.size) &&
                iv->second <= maxSignedForBytes(key.size)) {
              return fromSignedIntervalImpl<OpsT>(iv->first, iv->second,
                                                  key.size, 0);
            }
            if (rLo > cLo) {
              const uint64_t shiftBytes = static_cast<uint64_t>(rLo - cLo);
              if (shiftBytes < 8 && iv->first >= 0 &&
                  static_cast<uint64_t>(iv->second) <
                      (uint64_t{1} << (8 * shiftBytes))) {
                if constexpr (kHasByteCodec)
                  return fromConstantBytesImpl<OpsT>(0, key.size, 0);
                else
                  return fromSignedIntervalImpl<OpsT>(0, 0, key.size, 0);
              }
            }
          }
        }
      }
      overlapping.push_back(SliceCell{cLo, cHi, &it->second});
    }

    if (overlapping.empty())
      return OpsT::top();

    // 2. Multi-cell / straddling exact constant byte-by-byte assembly.
    if constexpr (kHasByteCodec) {
      std::array<std::optional<uint8_t>, 8> bytes{};
      bool conflict = false;
      for (const SliceCell &sc : overlapping) {
        const uint64_t cSize = static_cast<uint64_t>(sc.hi - sc.lo);
        auto raw = asConstantBytesImpl<OpsT>(*sc.val, cSize, 0);
        if (!raw)
          continue;
        const int64_t ovLo = std::max(rLo, sc.lo);
        const int64_t ovHi = std::min(rHi, sc.hi);
        for (int64_t p = ovLo; p < ovHi; ++p) {
          const uint64_t cShift = static_cast<uint64_t>(p - sc.lo);
          const uint8_t b = static_cast<uint8_t>((*raw >> (8 * cShift)) & 0xffu);
          auto &slot = bytes[static_cast<std::size_t>(p - rLo)];
          if (slot.has_value() && *slot != b) {
            conflict = true;
            break;
          }
          slot = b;
        }
        if (conflict)
          break;
      }
      if (!conflict) {
        bool allKnown = true;
        uint64_t assembled = 0;
        for (std::size_t i = 0; i < key.size; ++i) {
          if (!bytes[i].has_value()) {
            allKnown = false;
            break;
          }
          assembled |= static_cast<uint64_t>(*bytes[i]) << (8 * i);
        }
        if (allKnown)
          return fromConstantBytesImpl<OpsT>(assembled, key.size, 0);
      }
    }

    // 3. Wide interval reconstruction from contiguous non-overlapping sub-cells
    //    completely contained within [rLo, rHi).
    if constexpr (kHasSignedIntervalCodec) {
      std::sort(overlapping.begin(), overlapping.end(),
                [](const SliceCell &a, const SliceCell &b) {
                  return std::tie(a.lo, a.hi) < std::tie(b.lo, b.hi);
                });
      std::vector<SliceCell> tiled;
      int64_t cursor = rLo;
      while (cursor < rHi) {
        const SliceCell *best = nullptr;
        for (const SliceCell &sc : overlapping) {
          if (sc.lo == cursor && sc.hi <= rHi) {
            if (!best || sc.hi > best->hi)
              best = &sc;
          }
        }
        if (!best) {
          tiled.clear();
          break;
        }
        tiled.push_back(*best);
        cursor = best->hi;
      }
      if (tiled.size() >= 2 && cursor == rHi) {
        __int128 sumLo = 0;
        __int128 sumHi = 0;
        bool ok = true;
        for (std::size_t i = 0; i < tiled.size(); ++i) {
          const SliceCell &sc = tiled[i];
          const uint64_t w = static_cast<uint64_t>(sc.hi - sc.lo);
          auto iv = asSignedIntervalImpl<OpsT>(*sc.val, 0);
          if (!iv) {
            ok = false;
            break;
          }
          const unsigned shift = static_cast<unsigned>((sc.lo - rLo) * 8);
          if (i + 1 < tiled.size()) {
            const uint64_t uMask = byteMaskForWidth(w);
            uint64_t uLo = 0;
            uint64_t uHi = uMask;
            if (iv->first == iv->second) {
              uLo = uHi = static_cast<uint64_t>(iv->first) & uMask;
            } else if (iv->first >= 0 &&
                       static_cast<uint64_t>(iv->second) <= uMask) {
              uLo = static_cast<uint64_t>(iv->first);
              uHi = static_cast<uint64_t>(iv->second);
            } else if (iv->first < 0 && iv->second < 0 &&
                       iv->first >= minSignedForBytes(w)) {
              uLo = static_cast<uint64_t>(iv->first) & uMask;
              uHi = static_cast<uint64_t>(iv->second) & uMask;
            }
            sumLo += static_cast<__int128>(uLo) << shift;
            sumHi += static_cast<__int128>(uHi) << shift;
          } else {
            if (iv->first < minSignedForBytes(w) ||
                iv->second > maxSignedForBytes(w)) {
              ok = false;
              break;
            }
            sumLo += static_cast<__int128>(iv->first) << shift;
            sumHi += static_cast<__int128>(iv->second) << shift;
          }
        }
        if (ok &&
            sumLo >= static_cast<__int128>(std::numeric_limits<int64_t>::min()) &&
            sumHi <= static_cast<__int128>(std::numeric_limits<int64_t>::max()) &&
            sumLo <= sumHi) {
          return fromSignedIntervalImpl<OpsT>(static_cast<int64_t>(sumLo),
                                              static_cast<int64_t>(sumHi),
                                              key.size, 0);
        }
      }
    }

    return OpsT::top();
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
    result.maxEntries_ = std::max(maxEntries_, other.maxEntries_);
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
    while (map_.size() > maxEntries_) {
      auto victim = std::prev(map_.end());
      const RegionKey evKey = victim->first;
      const ValT evVal = victim->second;
      map_.erase(victim);
      // Sound adaptive smashing on cap enforcement: never fabricate a new
      // region-wide summary from a single evicted cell (untouched offsets may
      // hold arbitrary values), but if a matching summary ALREADY exists, join
      // the evicted value into it so the summary stays sound and retains evVal.
      if (evKey.isValid()) {
        auto sm = findSmashed(evKey.regionId, evKey.size);
        if (sm != smashed_.end()) {
          auto joined = OpsT::join(sm->second.val, evVal);
          if (OpsT::isTop(joined))
            smashed_.erase(sm);
          else
            sm->second.val = std::move(joined);
        }
        if (evKey.size != 0) {
          auto smAny = findSmashed(evKey.regionId, 0);
          if (smAny != smashed_.end()) {
            auto joined = OpsT::join(smAny->second.val, evVal);
            if (OpsT::isTop(joined))
              smashed_.erase(smAny);
            else
              smAny->second.val = std::move(joined);
          }
        }
      }
      ++regionMemoryEvictionCounter();
    }
  }
};

/// Per-region fallback summary map (IKOS `MemLocToPointerSet` style) keyed by
/// `regionId`. Absent entries denote `OpsT::top()` (untracked / unknown).
///
/// Tracks the join of all values written to a region once that region is
/// initialized (e.g., via zero-initialization, calloc, or full-object scalar
/// store), providing a sound fallback when exact cell lookups miss (eviction,
/// unknown-offset reads, or dynamic indexing).
template <typename ValT, typename OpsT> class RegionSummaryFallback {
public:
  using MapT = std::map<uint32_t, ValT>;

  bool empty() const { return map_.empty(); }
  std::size_t size() const { return map_.size(); }
  const MapT &entries() const { return map_; }
  void clear() { map_.clear(); }

  ValT lookup(uint32_t regionId) const {
    if (!regionId)
      return OpsT::top();
    auto it = map_.find(regionId);
    return it == map_.end() ? OpsT::top() : it->second;
  }

  /// Initialize/overwrite the fallback summary for \p regionId (sound when
  /// every byte/slot of \p regionId starts with \p initVal).
  void initializeRegion(uint32_t regionId, const ValT &initVal) {
    if (!regionId)
      return;
    if (OpsT::isTop(initVal))
      map_.erase(regionId);
    else
      map_.insert_or_assign(regionId, initVal);
  }

  /// Accumulate a write of \p writtenVal into \p regionId. If \p regionId is
  /// currently untracked (`Top`), it remains `Top` soundly.
  void recordWrite(uint32_t regionId, const ValT &writtenVal) {
    if (!regionId)
      return;
    auto it = map_.find(regionId);
    if (it == map_.end())
      return;
    auto joined = OpsT::join(it->second, writtenVal);
    if (OpsT::isTop(joined))
      map_.erase(it);
    else
      it->second = std::move(joined);
  }

  void havocRegion(uint32_t regionId) {
    if (regionId)
      map_.erase(regionId);
  }

  void copyRegionFrom(const RegionSummaryFallback &source, uint32_t regionId) {
    if (!regionId || this == &source)
      return;
    auto it = source.map_.find(regionId);
    if (it == source.map_.end())
      map_.erase(regionId);
    else
      map_.insert_or_assign(regionId, it->second);
  }

  void foldRecentToSummary(uint32_t recentId, uint32_t summaryId) {
    if (!recentId || !summaryId || recentId == summaryId)
      return;
    const ValT recentVal = lookup(recentId);
    const ValT summaryVal = lookup(summaryId);
    map_.erase(recentId);
    const ValT joined = OpsT::join(summaryVal, recentVal);
    if (OpsT::isTop(joined))
      map_.erase(summaryId);
    else
      map_.insert_or_assign(summaryId, joined);
  }

  template <typename Pred> void eraseIf(Pred pred) {
    for (auto it = map_.begin(); it != map_.end();)
      if (pred(it->first))
        it = map_.erase(it);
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
  }

  bool leq(const RegionSummaryFallback &other) const {
    for (const auto &entry : other.map_)
      if (!OpsT::leq(lookup(entry.first), entry.second))
        return false;
    return true;
  }

  void joinWith(const RegionSummaryFallback &other) {
    combineWith(other,
                [](const ValT &a, const ValT &b) { return OpsT::join(a, b); });
  }

  void widenWith(const RegionSummaryFallback &other) {
    widenWithFn(other,
                [](const ValT &a, const ValT &b) { return OpsT::widen(a, b); });
  }

  template <typename WidenFn>
  void widenWithFn(const RegionSummaryFallback &other, WidenFn widen) {
    combineWith(other, std::forward<WidenFn>(widen));
  }

  template <typename MeetFn>
  void meetWithFn(const RegionSummaryFallback &other, MeetFn meet) {
    MapT result;
    for (const auto &entry : map_) {
      auto it = other.map_.find(entry.first);
      ValT v = (it == other.map_.end()) ? entry.second
                                        : meet(entry.second, it->second);
      if (!OpsT::isTop(v))
        result.emplace(entry.first, std::move(v));
    }
    for (const auto &entry : other.map_) {
      if (map_.find(entry.first) == map_.end() && !OpsT::isTop(entry.second))
        result.emplace(entry.first, entry.second);
    }
    map_ = std::move(result);
  }

  template <typename NarrowFn>
  void narrowWithFn(const RegionSummaryFallback &other, NarrowFn narrow) {
    meetWithFn(other, std::forward<NarrowFn>(narrow));
  }

  bool operator==(const RegionSummaryFallback &other) const {
    if (map_.size() != other.map_.size())
      return false;
    for (const auto &entry : map_) {
      auto it = other.map_.find(entry.first);
      if (it == other.map_.end() || !OpsT::equals(entry.second, it->second))
        return false;
    }
    return true;
  }
  bool operator!=(const RegionSummaryFallback &other) const {
    return !(*this == other);
  }

private:
  template <typename CombineFn>
  void combineWith(const RegionSummaryFallback &other, CombineFn combine) {
    if (*this == other)
      return;
    MapT result;
    for (const auto &entry : map_) {
      auto it = other.map_.find(entry.first);
      if (it == other.map_.end())
        continue;
      ValT v = combine(entry.second, it->second);
      if (!OpsT::isTop(v))
        result.emplace(entry.first, std::move(v));
    }
    map_ = std::move(result);
  }

  MapT map_;
};

} // namespace symabs_ai
