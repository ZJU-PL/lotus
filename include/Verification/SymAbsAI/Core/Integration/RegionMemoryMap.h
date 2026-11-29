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
#include <map>
#include <tuple>
#include <vector>

namespace symabs_ai {

/// Canonical identifier for a memory partition or scalar field slot.
struct RegionKey {
  uint32_t regionId = 0; // 0 = invalid / unknown
  int64_t offset = 0;    // Byte offset within object; -1 = unknown/collapsed
  uint64_t size = 0;     // Byte width of access; 0 = whole-object / unknown
  bool isSummary = true; // True => weak updates only (arrays, loops, heap, multi-site)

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
/// - Strong updates overwrite exact singleton keys and erase distinct overlapping
///   keys (e.g. a whole-struct memset or union type punning).
/// - Weak updates join with existing value at exact key (default Top => Top)
///   and erase distinct overlapping keys.
template <typename ValT, typename OpsT> class RegionMemoryMap {
public:
  using MapT = std::map<RegionKey, ValT>;
  static constexpr std::size_t kDefaultMaxEntries = 128;

  bool empty() const { return map_.empty(); }
  std::size_t size() const { return map_.size(); }
  const MapT &entries() const { return map_; }

  void clear() { map_.clear(); }

  ValT lookup(const RegionKey &key) const {
    if (!key.isValid())
      return OpsT::top();
    auto it = map_.find(key);
    if (it != map_.end())
      return it->second;
    return OpsT::top();
  }

  /// Read-join over all candidate target keys; returns Top if targets empty
  /// or any target is invalid.
  ValT load(const std::vector<RegionKey> &targets) const {
    if (targets.empty())
      return OpsT::top();
    bool hasFirst = false;
    ValT acc = OpsT::top();
    for (const RegionKey &k : targets) {
      if (!k.isValid())
        return OpsT::top();
      ValT v = lookup(k);
      if (OpsT::isTop(v))
        return OpsT::top();
      if (!hasFirst) {
        acc = std::move(v);
        hasFirst = true;
      } else {
        acc = OpsT::join(acc, v);
        if (OpsT::isTop(acc))
          return OpsT::top();
      }
    }
    return hasFirst ? acc : OpsT::top();
  }

  void strongUpdate(const RegionKey &key, const ValT &val) {
    if (!key.isValid())
      return;
    eraseOverlappingExcept(key, /*keepExact=*/false);
    if (!OpsT::isTop(val))
      map_.insert_or_assign(key, val);
    enforceCap();
  }

  void weakUpdate(const RegionKey &key, const ValT &val) {
    if (!key.isValid())
      return;
    ValT oldVal = lookup(key);
    eraseOverlappingExcept(key, /*keepExact=*/true);
    ValT joined = OpsT::isTop(oldVal) ? OpsT::top() : OpsT::join(oldVal, val);
    if (OpsT::isTop(joined))
      map_.erase(key);
    else
      map_.insert_or_assign(key, std::move(joined));
    enforceCap();
  }

  void store(const std::vector<RegionKey> &targets, const ValT &val) {
    if (targets.empty())
      return;
    if (targets.size() == 1 && targets.front().isSingletonScalar()) {
      strongUpdate(targets.front(), val);
      return;
    }
    for (const RegionKey &k : targets) {
      weakUpdate(k, val);
    }
  }

  void havocRegionId(uint32_t regionId) {
    if (regionId == 0)
      return;
    for (auto it = map_.begin(); it != map_.end();) {
      if (it->first.regionId == regionId)
        it = map_.erase(it);
      else
        ++it;
    }
  }

  void havocRegions(const std::vector<RegionKey> &keys) {
    for (const RegionKey &k : keys) {
      if (!k.isValid())
        continue;
      if (k.isWholeObject()) {
        havocRegionId(k.regionId);
      } else {
        for (auto it = map_.begin(); it != map_.end();) {
          if (k.overlaps(it->first))
            it = map_.erase(it);
          else
            ++it;
        }
      }
    }
  }

  template <typename Pred> void eraseIf(Pred pred) {
    for (auto it = map_.begin(); it != map_.end();) {
      if (pred(it->first))
        it = map_.erase(it);
      else
        ++it;
    }
  }

  bool leq(const RegionMemoryMap &other) const {
    // Missing entries mean Top. Therefore every key in `other` (non-Top)
    // must be present in `*this` and satisfy leq(this[k], other[k]).
    for (const auto &kv : other.map_) {
      auto it = map_.find(kv.first);
      if (it == map_.end())
        return false;
      if (!OpsT::leq(it->second, kv.second))
        return false;
    }
    return true;
  }

  void joinWith(const RegionMemoryMap &other) {
    if (map_.empty())
      return;
    if (other.map_.empty()) {
      map_.clear();
      return;
    }
    for (auto it = map_.begin(); it != map_.end();) {
      auto oit = other.map_.find(it->first);
      if (oit == other.map_.end()) {
        it = map_.erase(it);
      } else {
        ValT j = OpsT::join(it->second, oit->second);
        if (OpsT::isTop(j))
          it = map_.erase(it);
        else {
          it->second = std::move(j);
          ++it;
        }
      }
    }
  }

  void widenWith(const RegionMemoryMap &other) {
    if (map_.empty())
      return;
    if (other.map_.empty()) {
      map_.clear();
      return;
    }
    for (auto it = map_.begin(); it != map_.end();) {
      auto oit = other.map_.find(it->first);
      if (oit == other.map_.end()) {
        it = map_.erase(it);
      } else {
        ValT w = OpsT::widen(it->second, oit->second);
        if (OpsT::isTop(w))
          it = map_.erase(it);
        else {
          it->second = std::move(w);
          ++it;
        }
      }
    }
    enforceCap();
  }

  bool operator==(const RegionMemoryMap &other) const {
    if (map_.size() != other.map_.size())
      return false;
    for (const auto &kv : map_) {
      auto it = other.map_.find(kv.first);
      if (it == other.map_.end() || !OpsT::equals(kv.second, it->second))
        return false;
    }
    return true;
  }

  bool operator!=(const RegionMemoryMap &other) const {
    return !(*this == other);
  }

private:
  MapT map_;

  void eraseOverlappingExcept(const RegionKey &key, bool keepExact) {
    for (auto it = map_.begin(); it != map_.end();) {
      if (keepExact && it->first == key) {
        ++it;
        continue;
      }
      if (key.overlaps(it->first))
        it = map_.erase(it);
      else
        ++it;
    }
  }

  void enforceCap() {
    while (map_.size() > kDefaultMaxEntries) {
      auto last = map_.end();
      --last;
      map_.erase(last);
    }
  }
};

} // namespace symabs_ai
