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
  struct SmashedEntry {
    ValT val;
    uint64_t elemBytes = 0; // 0 = zero/width-agnostic; >0 = element byte width
  };

  using MapT = std::map<RegionKey, ValT>;
  using SmashedMapT = std::map<uint32_t, SmashedEntry>;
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
    if (regionId == 0)
      return OpsT::top();
    auto it = smashed_.find(regionId);
    if (it == smashed_.end())
      return OpsT::top();
    if (it->second.elemBytes != 0 && readBytes != 0 &&
        it->second.elemBytes != readBytes)
      return OpsT::top();
    return it->second.val;
  }

  void setSmashed(uint32_t regionId, const ValT &val, uint64_t elemBytes = 0) {
    if (regionId == 0)
      return;
    for (auto it = map_.begin(); it != map_.end();) {
      if (it->first.regionId == regionId)
        it = map_.erase(it);
      else
        ++it;
    }
    if (OpsT::isTop(val))
      smashed_.erase(regionId);
    else
      smashed_.insert_or_assign(regionId, SmashedEntry{val, elemBytes});
  }

  void updateSmashedOnWrite(uint32_t regionId, const ValT &val,
                            uint64_t writeBytes) {
    if (regionId == 0)
      return;
    auto it = smashed_.find(regionId);
    if (it == smashed_.end())
      return;
    if (OpsT::isTop(val)) {
      smashed_.erase(it);
      return;
    }
    if (it->second.elemBytes != 0 &&
        (writeBytes == 0 || writeBytes != it->second.elemBytes)) {
      smashed_.erase(it);
      return;
    }
    ValT joined = OpsT::join(it->second.val, val);
    if (OpsT::isTop(joined)) {
      smashed_.erase(it);
      return;
    }
    it->second.val = std::move(joined);
    if (it->second.elemBytes == 0 && writeBytes != 0)
      it->second.elemBytes = writeBytes;
  }

  ValT lookup(const RegionKey &key) const {
    if (!key.isValid())
      return OpsT::top();
    if (key.isWholeObject()) {
      auto sit = smashed_.find(key.regionId);
      if (sit == smashed_.end())
        return OpsT::top();
      if (sit->second.elemBytes != 0 && key.size != 0 &&
          sit->second.elemBytes != key.size)
        return OpsT::top();
      ValT acc = sit->second.val;
      for (const auto &kv : map_) {
        if (kv.first.regionId != key.regionId)
          continue;
        if (key.size != 0 && kv.first.size != 0 && kv.first.size != key.size)
          return OpsT::top();
        acc = OpsT::join(acc, kv.second);
        if (OpsT::isTop(acc))
          return OpsT::top();
      }
      return acc;
    }

    auto it = map_.find(key);
    if (it != map_.end())
      return it->second;
    for (const auto &kv : map_) {
      if (kv.first.regionId == key.regionId && key.overlaps(kv.first))
        return OpsT::top();
    }
    return lookupSmashed(key.regionId, key.size);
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
    updateSmashedOnWrite(key.regionId, val, key.size);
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
    updateSmashedOnWrite(key.regionId, val, key.size);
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
    smashed_.erase(regionId);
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
        smashed_.erase(k.regionId);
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
    for (auto sit = smashed_.begin(); sit != smashed_.end();) {
      if (pred(RegionKey{sit->first, -1, 0, true}))
        sit = smashed_.erase(sit);
      else
        ++sit;
    }
  }

  template <typename Fn> void transformValues(Fn fn) {
    for (auto it = map_.begin(); it != map_.end();) {
      fn(it->second);
      if (OpsT::isTop(it->second))
        it = map_.erase(it);
      else
        ++it;
    }
    for (auto sit = smashed_.begin(); sit != smashed_.end();) {
      fn(sit->second.val);
      if (OpsT::isTop(sit->second.val))
        sit = smashed_.erase(sit);
      else
        ++sit;
    }
  }

  /// Fold recent singleton allocation state into its paired summary region.
  void foldRecentToSummary(uint32_t recentId, uint32_t summaryId) {
    if (recentId == 0 || summaryId == 0 || recentId == summaryId)
      return;
    std::vector<std::pair<RegionKey, ValT>> toFold;
    for (auto it = map_.begin(); it != map_.end();) {
      if (it->first.regionId == recentId) {
        RegionKey sumKey = it->first;
        sumKey.regionId = summaryId;
        sumKey.isSummary = true;
        toFold.emplace_back(sumKey, it->second);
        it = map_.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto &kv : toFold)
      weakUpdate(kv.first, kv.second);

    auto sit = smashed_.find(recentId);
    if (sit != smashed_.end()) {
      auto destIt = smashed_.find(summaryId);
      if (destIt != smashed_.end()) {
        if ((destIt->second.elemBytes == 0 || sit->second.elemBytes == 0 ||
             destIt->second.elemBytes == sit->second.elemBytes)) {
          ValT j = OpsT::join(destIt->second.val, sit->second.val);
          if (OpsT::isTop(j)) {
            smashed_.erase(destIt);
          } else {
            destIt->second.val = std::move(j);
            if (destIt->second.elemBytes == 0)
              destIt->second.elemBytes = sit->second.elemBytes;
          }
        } else {
          smashed_.erase(destIt);
        }
      }
      smashed_.erase(sit);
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
    for (const auto &kv : other.smashed_) {
      auto it = smashed_.find(kv.first);
      if (it == smashed_.end())
        return false;
      if (kv.second.elemBytes != 0 && it->second.elemBytes != 0 &&
          it->second.elemBytes != kv.second.elemBytes)
        return false;
      if (it->second.elemBytes != 0 && kv.second.elemBytes == 0)
        return false;
      if (!OpsT::leq(it->second.val, kv.second.val))
        return false;
    }
    return true;
  }

  void joinWith(const RegionMemoryMap &other) {
    if (!map_.empty()) {
      if (other.map_.empty()) {
        map_.clear();
      } else {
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
    }
    if (!smashed_.empty()) {
      if (other.smashed_.empty()) {
        smashed_.clear();
      } else {
        for (auto it = smashed_.begin(); it != smashed_.end();) {
          auto oit = other.smashed_.find(it->first);
          if (oit == other.smashed_.end()) {
            it = smashed_.erase(it);
          } else if (it->second.elemBytes != 0 &&
                     oit->second.elemBytes != 0 &&
                     it->second.elemBytes != oit->second.elemBytes) {
            it = smashed_.erase(it);
          } else {
            ValT j = OpsT::join(it->second.val, oit->second.val);
            if (OpsT::isTop(j)) {
              it = smashed_.erase(it);
            } else {
              it->second.val = std::move(j);
              if (it->second.elemBytes != oit->second.elemBytes) {
                if (it->second.elemBytes == 0)
                  it->second.elemBytes = oit->second.elemBytes;
              }
              ++it;
            }
          }
        }
      }
    }
  }

  void widenWith(const RegionMemoryMap &other) {
    widenWithFn(other, [](const ValT &a, const ValT &b) {
      return OpsT::widen(a, b);
    });
  }

  template <typename WidenFn>
  void widenWithFn(const RegionMemoryMap &other, WidenFn &&widenFn) {
    if (!map_.empty()) {
      if (other.map_.empty()) {
        map_.clear();
      } else {
        for (auto it = map_.begin(); it != map_.end();) {
          auto oit = other.map_.find(it->first);
          if (oit == other.map_.end()) {
            it = map_.erase(it);
          } else {
            ValT w = widenFn(it->second, oit->second);
            if (OpsT::isTop(w))
              it = map_.erase(it);
            else {
              it->second = std::move(w);
              ++it;
            }
          }
        }
      }
    }
    if (!smashed_.empty()) {
      if (other.smashed_.empty()) {
        smashed_.clear();
      } else {
        for (auto it = smashed_.begin(); it != smashed_.end();) {
          auto oit = other.smashed_.find(it->first);
          if (oit == other.smashed_.end()) {
            it = smashed_.erase(it);
          } else if (it->second.elemBytes != 0 &&
                     oit->second.elemBytes != 0 &&
                     it->second.elemBytes != oit->second.elemBytes) {
            it = smashed_.erase(it);
          } else {
            ValT w = widenFn(it->second.val, oit->second.val);
            if (OpsT::isTop(w)) {
              it = smashed_.erase(it);
            } else {
              it->second.val = std::move(w);
              if (it->second.elemBytes == 0)
                it->second.elemBytes = oit->second.elemBytes;
              ++it;
            }
          }
        }
      }
    }
    enforceCap();
  }

  template <typename NarrowFn>
  void narrowWithFn(const RegionMemoryMap &other, NarrowFn &&narrowFn) {
    for (auto it = map_.begin(); it != map_.end();) {
      auto oit = other.map_.find(it->first);
      if (oit != other.map_.end()) {
        ValT n = narrowFn(it->second, oit->second);
        if (OpsT::isTop(n))
          it = map_.erase(it);
        else {
          it->second = std::move(n);
          ++it;
        }
      } else {
        ++it;
      }
    }
    for (const auto &okv : other.map_) {
      if (map_.count(okv.first) == 0) {
        ValT n = narrowFn(OpsT::top(), okv.second);
        if (!OpsT::isTop(n))
          map_.emplace(okv.first, std::move(n));
      }
    }
    for (auto it = smashed_.begin(); it != smashed_.end();) {
      auto oit = other.smashed_.find(it->first);
      if (oit != other.smashed_.end() &&
          (it->second.elemBytes == 0 || oit->second.elemBytes == 0 ||
           it->second.elemBytes == oit->second.elemBytes)) {
        ValT n = narrowFn(it->second.val, oit->second.val);
        if (OpsT::isTop(n))
          it = smashed_.erase(it);
        else {
          it->second.val = std::move(n);
          if (it->second.elemBytes == 0)
            it->second.elemBytes = oit->second.elemBytes;
          ++it;
        }
      } else {
        ++it;
      }
    }
    for (const auto &okv : other.smashed_) {
      if (smashed_.count(okv.first) == 0) {
        ValT n = narrowFn(OpsT::top(), okv.second.val);
        if (!OpsT::isTop(n))
          smashed_.emplace(okv.first, SmashedEntry{std::move(n), okv.second.elemBytes});
      }
    }
    enforceCap();
  }

  bool operator==(const RegionMemoryMap &other) const {
    if (map_.size() != other.map_.size() ||
        smashed_.size() != other.smashed_.size())
      return false;
    for (const auto &kv : map_) {
      auto it = other.map_.find(kv.first);
      if (it == other.map_.end() || !OpsT::equals(kv.second, it->second))
        return false;
    }
    for (const auto &kv : smashed_) {
      auto it = other.smashed_.find(kv.first);
      if (it == other.smashed_.end() ||
          kv.second.elemBytes != it->second.elemBytes ||
          !OpsT::equals(kv.second.val, it->second.val))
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
      ++regionMemoryEvictionCounter();
    }
  }
};

} // namespace symabs_ai
