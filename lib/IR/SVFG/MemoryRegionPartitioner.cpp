#include "IR/SVFG/MemoryRegionPartitioner.h"

#include "IR/SVFG/PointsToSetHash.h"

#include <algorithm>
#include <unordered_set>

namespace lotus::analysis {

void MemoryRegionPartitioner::reset(MemoryRegionPartitionStrategy strategy) {
  strategy_ = strategy;
  unknownObject_ = 0;
  frozen_ = false;
  observations_.clear();
  partitions_.clear();
  objToRegion_.clear();
  distinctSeen_.clear();
  stats_ = {};
}

const llvm::Function *
MemoryRegionPartitioner::partitionScope(const llvm::Function *scope) const {
  return strategy_ == MemoryRegionPartitionStrategy::InterDisjoint ? nullptr
                                                                   : scope;
}

bool MemoryRegionPartitioner::intersects(const SVFGNodeBS &lhs,
                                         const SVFGNodeBS &rhs) {
  return lhs.intersects(rhs);
}

void MemoryRegionPartitioner::addToPartition(RegionList &regions,
                                             const SVFGNodeBS &pointsTo,
                                             std::size_t &mergedSets) {
  SVFGNodeBS merged = pointsTo;
  bool absorbed = false;
  for (auto it = regions.begin(); it != regions.end();) {
    if (!intersects(*it, merged)) {
      ++it;
      continue;
    }
    merged.unite(*it);
    it = regions.erase(it);
    absorbed = true;
  }
  if (absorbed)
    ++mergedSets;
  regions.push_back(std::move(merged));
}

void MemoryRegionPartitioner::observe(const llvm::Function *scope,
                                      const SVFGNodeBS &pointsTo) {
  if (frozen_ || pointsTo.empty())
    return;
  ++stats_.observations;
  if (strategy_ == MemoryRegionPartitionStrategy::Distinct) {
    if (distinctSeen_[scope].insert(pointsTo).second)
      partitions_[scope].push_back(pointsTo);
    return;
  }
  observations_.emplace_back(scope, pointsTo);
}

void MemoryRegionPartitioner::freeze() {
  if (frozen_)
    return;
  frozen_ = true;
  stats_.inputSets = stats_.observations;

  if (strategy_ == MemoryRegionPartitionStrategy::Distinct) {
    distinctSeen_.clear();
  } else {
    for (const auto &[scope, pointsTo] : observations_) {
      if (unknownObject_ != 0 && pointsTo.count(unknownObject_) != 0)
        continue;
      const llvm::Function *key = partitionScope(scope);
      RegionList &regions = partitions_[key];
      auto &objMap = objToRegion_[key];

      std::vector<std::size_t> hitRegions;
      for (uint32_t obj : pointsTo) {
        auto it = objMap.find(obj);
        if (it != objMap.end())
          hitRegions.push_back(it->second);
      }

      if (hitRegions.empty()) {
        const std::size_t idx = regions.size();
        regions.push_back(pointsTo);
        for (uint32_t obj : pointsTo)
          objMap[obj] = idx;
      } else {
        std::sort(hitRegions.begin(), hitRegions.end());
        hitRegions.erase(std::unique(hitRegions.begin(), hitRegions.end()),
                         hitRegions.end());
        const std::size_t target = hitRegions.front();
        ++stats_.mergedSets;
        SVFGNodeBS &dst = regions[target];
        dst.unite(pointsTo);
        for (uint32_t obj : pointsTo)
          objMap[obj] = target;
        for (std::size_t k = 1; k < hitRegions.size(); ++k) {
          const std::size_t srcIdx = hitRegions[k];
          SVFGNodeBS &src = regions[srcIdx];
          for (uint32_t obj : src)
            objMap[obj] = target;
          dst.unite(src);
          src.clear();
        }
      }
    }

    for (auto &[key, regions] : partitions_) {
      RegionList compacted;
      compacted.reserve(regions.size());
      auto &objMap = objToRegion_[key];
      objMap.clear();
      for (SVFGNodeBS &region : regions) {
        if (region.empty())
          continue;
        const std::size_t newIdx = compacted.size();
        for (uint32_t obj : region)
          objMap[obj] = newIdx;
        compacted.push_back(std::move(region));
      }
      regions = std::move(compacted);
    }
  }

  for (const auto &entry : partitions_) {
    stats_.regions += entry.second.size();
  }
}

void MemoryRegionPartitioner::remapObjectIds(
    const std::unordered_map<uint32_t, uint32_t> &oldToNew) {
  auto remap = [&](SVFGNodeBS &set) {
    set.remapIds([&](uint32_t id) {
      const auto it = oldToNew.find(id);
      return it == oldToNew.end() ? id : it->second;
    });
  };
  if (unknownObject_ != 0) {
    const auto it = oldToNew.find(unknownObject_);
    if (it != oldToNew.end())
      unknownObject_ = it->second;
  }
  for (auto &[scope, pointsTo] : observations_)
    remap(pointsTo);
  objToRegion_.clear();
  for (auto &entry : partitions_) {
    auto &objMap = objToRegion_[entry.first];
    for (std::size_t idx = 0; idx < entry.second.size(); ++idx) {
      remap(entry.second[idx]);
      if (frozen_ && strategy_ != MemoryRegionPartitionStrategy::Distinct) {
        for (uint32_t obj : entry.second[idx])
          objMap[obj] = idx;
      }
    }
  }
}

SVFGNodeBS MemoryRegionPartitioner::canonicalize(
    const llvm::Function *scope, const SVFGNodeBS &pointsTo) const {
  if (pointsTo.empty() || strategy_ == MemoryRegionPartitionStrategy::Distinct)
    return pointsTo;
  if (unknownObject_ != 0 && pointsTo.count(unknownObject_) != 0)
    return SVFGNodeBS{unknownObject_};

  const llvm::Function *key = partitionScope(scope);
  auto objMapIt = objToRegion_.find(key);
  auto partition = partitions_.find(key);
  if (partition == partitions_.end())
    return pointsTo;
  if (objMapIt != objToRegion_.end()) {
    for (uint32_t obj : pointsTo) {
      auto it = objMapIt->second.find(obj);
      if (it != objMapIt->second.end())
        return partition->second[it->second];
    }
    return pointsTo;
  }
  for (const SVFGNodeBS &region : partition->second) {
    if (intersects(region, pointsTo))
      return region;
  }
  return pointsTo;
}

} // namespace lotus::analysis
