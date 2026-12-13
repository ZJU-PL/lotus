#include "Utils/ADT/HierarchicalClusterer.h"

#include "Utils/FastCluster/FastCluster.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

namespace lotus {
namespace utils {
namespace {

constexpr double kOccurrenceEpsilon = 0.0001;
constexpr std::uint32_t kInvalidIndex = std::numeric_limits<std::uint32_t>::max();

/// Row base in the condensed (upper triangle) distance matrix such that
/// entry (i, j) with i < j is at rowBase + j.
inline std::size_t condensedRowBase(std::size_t n, std::size_t i) {
  return n * (n - 1) / 2 - (n - i) * (n - i - 1) / 2 - i - 1;
}

inline std::size_t wordsFor(std::size_t count, std::size_t wordBits) {
  return count == 0 ? 0 : (count - 1) / wordBits + 1;
}

/// Set with object IDs mapped to ascending dense indices 0..N-1.
struct DenseSet {
  std::vector<std::uint32_t> objects;
  std::size_t occurrences = 1;
};

/// One connected component of the co-occurrence graph.
struct Region {
  std::vector<std::uint32_t> objects;  // global dense indices, ascending
  std::vector<std::size_t> setIndices; // indices into the unique set table
};

struct LocalSetSpan {
  std::size_t offset;
  std::size_t length;
  std::size_t occurrences;
};

int toFastClusterMethod(HierarchicalClusterer::Linkage linkage) {
  switch (linkage) {
  case HierarchicalClusterer::Linkage::Single:
    return HCLUST_METHOD_SINGLE;
  case HierarchicalClusterer::Linkage::Complete:
    return HCLUST_METHOD_COMPLETE;
  case HierarchicalClusterer::Linkage::Average:
    return HCLUST_METHOD_AVERAGE;
  case HierarchicalClusterer::Linkage::Median:
    return HCLUST_METHOD_MEDIAN;
  case HierarchicalClusterer::Linkage::Best:
    break;
  }
  return HCLUST_METHOD_COMPLETE;
}

/// SVF's distance matrix: sets that need fewer words are more similar, and
/// repeated occurrences slightly reduce the distance so that frequently seen
/// combinations win ties.
/// Each span in localData is strictly ascending in [0, regionSize).
std::vector<double>
buildDistanceMatrix(const std::vector<LocalSetSpan> &spans,
                    const std::vector<std::uint32_t> &localData,
                    std::size_t regionSize, std::size_t wordBits) {
  std::vector<double> distances(regionSize * (regionSize - 1) / 2,
                                static_cast<double>(regionSize * regionSize));

  for (const LocalSetSpan &span : spans) {
    if (span.length < 2)
      continue;
    const double distance =
        static_cast<double>(wordsFor(span.length, wordBits));
    const double floorVal = distance - 1.0;
    const double initVal = distance - kOccurrenceEpsilon;
    const double delta =
        static_cast<double>(span.occurrences) * kOccurrenceEpsilon;
    const double clampMin = floorVal + kOccurrenceEpsilon;
    const std::uint32_t *objs = localData.data() + span.offset;
    const std::size_t len = span.length;

    for (std::size_t i = 0; i + 1 < len; ++i) {
      const std::uint32_t ii = objs[i];
      double *row = distances.data() + condensedRowBase(regionSize, ii);
      for (std::size_t j = i + 1; j < len; ++j) {
        double &existing = row[objs[j]];
        if (distance < existing)
          existing = initVal;
        if (existing > floorVal && existing <= distance) {
          if (existing - delta > floorVal) {
            existing -= delta;
          } else {
            existing = clampMin;
          }
        }
      }
    }
  }
  return distances;
}

/// Assigns leaf positions in left-to-right dendrogram order. The merge array
/// uses R's column-major convention: merge[i] is the left child of node i+1
/// and merge[(n-1)+i] the right child. Negative children are leaves
/// (-1 .. -n).
bool traverseDendrogram(const std::vector<int> &merge, std::size_t n,
                        std::vector<std::uint32_t> &localRank,
                        std::vector<char> &visited, std::vector<int> &stack) {
  if (n < 2)
    return false;
  visited.assign(n, 0);
  stack.clear();
  stack.push_back(static_cast<int>(n - 1));
  std::uint32_t next = 0;

  while (!stack.empty()) {
    const int node = stack.back();
    stack.pop_back();
    if (node < 0) {
      const std::size_t leaf = static_cast<std::size_t>(-node - 1);
      if (leaf >= n)
        return false;
      localRank[leaf] = next++;
      continue;
    }
    if (node == 0 || static_cast<std::size_t>(node) >= n || visited[node])
      return false;
    visited[node] = 1;
    const int left = merge[static_cast<std::size_t>(node) - 1];
    const int right = merge[(n - 1) + static_cast<std::size_t>(node) - 1];
    // LIFO: push right first so the left subtree is emitted first.
    stack.push_back(right);
    stack.push_back(left);
  }
  return next == n;
}

} // namespace

HierarchicalClusterer::Result
HierarchicalClusterer::cluster(const std::vector<Set> &sets,
                               const std::vector<ObjectId> &objects,
                               const Options &options) {
  Result result;
  const std::size_t wordBits = options.wordBits == 0 ? 64 : options.wordBits;

  // Universal object universe, ascending. Objects outside all sets still get a
  // rank so the caller can remap them without special cases.
  std::size_t totalObjects = objects.size();
  for (const Set &set : sets)
    totalObjects += set.objects.size();
  std::vector<ObjectId> universe;
  universe.reserve(totalObjects);
  universe.insert(universe.end(), objects.begin(), objects.end());
  for (const Set &set : sets)
    universe.insert(universe.end(), set.objects.begin(), set.objects.end());
  std::sort(universe.begin(), universe.end());
  universe.erase(std::unique(universe.begin(), universe.end()), universe.end());

  if (universe.empty()) {
    result.stats = Statistics{};
    return result;
  }

  const std::size_t numUniverse = universe.size();
  const ObjectId minId = universe.front();
  const std::uint64_t idSpan =
      static_cast<std::uint64_t>(universe.back()) - minId + 1ULL;
  const bool useDirectDense = idSpan <= static_cast<std::uint64_t>(numUniverse) * 4ULL &&
                              idSpan <= (1ULL << 26);

  std::vector<std::uint32_t> directDense;
  std::unordered_map<ObjectId, std::uint32_t> denseMap;
  if (useDirectDense) {
    directDense.assign(static_cast<std::size_t>(idSpan), kInvalidIndex);
    for (std::size_t i = 0; i < numUniverse; ++i)
      directDense[universe[i] - minId] = static_cast<std::uint32_t>(i);
  } else {
    denseMap.reserve(numUniverse * 2);
    for (std::size_t i = 0; i < numUniverse; ++i)
      denseMap.emplace(universe[i], static_cast<std::uint32_t>(i));
  }

  auto toDense = [&](ObjectId id) -> std::uint32_t {
    if (useDirectDense)
      return directDense[id - minId];
    return denseMap.find(id)->second;
  };

  // Canonicalize sets directly into ascending dense indices and merge duplicates.
  std::vector<DenseSet> uniqueSets;
  uniqueSets.reserve(sets.size());
  {
    std::vector<DenseSet> canonical;
    canonical.reserve(sets.size());
    for (const Set &set : sets) {
      if (set.objects.empty())
        continue;
      std::vector<std::uint32_t> denseObjs;
      denseObjs.reserve(set.objects.size());
      for (ObjectId id : set.objects)
        denseObjs.push_back(toDense(id));
      std::sort(denseObjs.begin(), denseObjs.end());
      denseObjs.erase(std::unique(denseObjs.begin(), denseObjs.end()),
                      denseObjs.end());
      canonical.push_back(
          DenseSet{std::move(denseObjs), std::max<std::size_t>(1, set.occurrences)});
    }

    std::sort(canonical.begin(), canonical.end(),
              [](const DenseSet &lhs, const DenseSet &rhs) {
                return lhs.objects < rhs.objects;
              });
    for (auto &entry : canonical) {
      if (!uniqueSets.empty() && uniqueSets.back().objects == entry.objects) {
        uniqueSets.back().occurrences += entry.occurrences;
      } else {
        uniqueSets.push_back(std::move(entry));
      }
    }
  }

  // Free denseMap early if used; all subsequent steps operate on dense indices.
  std::unordered_map<ObjectId, std::uint32_t>().swap(denseMap);
  std::vector<std::uint32_t>().swap(directDense);

  result.stats.objects = numUniverse;
  result.stats.uniqueSets = uniqueSets.size();
  result.stats.bestLinkage = Linkage::Complete;

  // Connected components over dense indices using flat Union-Find.
  std::vector<Region> regions;
  std::vector<std::uint32_t> regionOf(numUniverse, 0);
  if (options.regionObjects) {
    std::vector<std::uint32_t> ufParent(numUniverse);
    std::iota(ufParent.begin(), ufParent.end(), 0u);
    std::vector<std::uint8_t> ufRank(numUniverse, 0);

    auto ufFind = [&](std::uint32_t x) -> std::uint32_t {
      while (ufParent[x] != x) {
        ufParent[x] = ufParent[ufParent[x]];
        x = ufParent[x];
      }
      return x;
    };

    for (const DenseSet &set : uniqueSets) {
      if (set.objects.size() < 2)
        continue;
      std::uint32_t rootA = ufFind(set.objects.front());
      for (std::size_t i = 1; i < set.objects.size(); ++i) {
        std::uint32_t rootB = ufFind(set.objects[i]);
        if (rootA == rootB)
          continue;
        if (ufRank[rootA] < ufRank[rootB]) {
          ufParent[rootA] = rootB;
          rootA = rootB;
        } else {
          ufParent[rootB] = rootA;
          if (ufRank[rootA] == ufRank[rootB])
            ++ufRank[rootA];
        }
      }
    }

    std::vector<std::uint32_t> rootToRegion(numUniverse, kInvalidIndex);
    std::vector<std::uint32_t> regionSizes;
    for (std::size_t i = 0; i < numUniverse; ++i) {
      const std::uint32_t root = ufFind(static_cast<std::uint32_t>(i));
      std::uint32_t label = rootToRegion[root];
      if (label == kInvalidIndex) {
        label = static_cast<std::uint32_t>(regionSizes.size());
        rootToRegion[root] = label;
        regionSizes.push_back(0);
      }
      regionOf[i] = label;
      ++regionSizes[label];
    }

    regions.resize(regionSizes.size());
    for (std::size_t r = 0; r < regionSizes.size(); ++r)
      regions[r].objects.reserve(regionSizes[r]);
    for (std::size_t i = 0; i < numUniverse; ++i)
      regions[regionOf[i]].objects.push_back(static_cast<std::uint32_t>(i));
  } else {
    regions.resize(1);
    regions[0].objects.resize(numUniverse);
    std::iota(regions[0].objects.begin(), regions[0].objects.end(), 0u);
  }

  // Attach each set to the region its objects belong to.
  for (std::size_t setIndex = 0; setIndex < uniqueSets.size(); ++setIndex) {
    const std::uint32_t first = uniqueSets[setIndex].objects.front();
    regions[regionOf[first]].setIndices.push_back(setIndex);
  }

  std::vector<std::uint32_t> rankOf(numUniverse, 0);
  std::vector<std::uint32_t> localOf(numUniverse, 0);
  std::uint32_t allocCounter = 0;

  // Reusable scratch buffers across regions/linkages.
  std::vector<LocalSetSpan> localSpans;
  std::vector<std::uint32_t> localData;
  std::vector<int> merge;
  std::vector<double> height;
  std::vector<double> scratch;
  std::vector<std::uint32_t> localRank;
  std::vector<char> visited;
  std::vector<int> dfsStack;

  Linkage methodsBuf[3];
  std::size_t numMethods = 0;
  if (options.linkage == Linkage::Best) {
    methodsBuf[0] = Linkage::Single;
    methodsBuf[1] = Linkage::Complete;
    methodsBuf[2] = Linkage::Average;
    numMethods = 3;
  } else {
    methodsBuf[0] = options.linkage;
    numMethods = 1;
  }

  for (Region &region : regions) {
    const std::size_t regionSize = region.objects.size();
    if (regionSize == 0)
      continue;

    auto assignIdentity = [&]() {
      for (std::uint32_t dense : region.objects)
        rankOf[dense] = allocCounter++;
    };

    ++result.stats.regions;
    result.stats.largestRegion =
        std::max(result.stats.largestRegion, regionSize);

    if (regionSize < wordBits || regionSize > options.maxRegionObjects ||
        region.setIndices.empty()) {
      if (regionSize > options.maxRegionObjects)
        result.stats.fellBackToIdentity = true;
      assignIdentity();
      continue;
    }

    ++result.stats.clusteredRegions;
    result.stats.largestClusteredRegion =
        std::max(result.stats.largestClusteredRegion, regionSize);

    // Map dense index -> local index [0, regionSize) in flat array (no hash table).
    for (std::size_t i = 0; i < regionSize; ++i)
      localOf[region.objects[i]] = static_cast<std::uint32_t>(i);

    // Flatten sets for this region into contiguous ascending local indices once.
    localSpans.clear();
    localSpans.reserve(region.setIndices.size());
    std::size_t totalLocalElems = 0;
    for (std::size_t setIndex : region.setIndices)
      totalLocalElems += uniqueSets[setIndex].objects.size();
    localData.clear();
    localData.reserve(totalLocalElems);
    for (std::size_t setIndex : region.setIndices) {
      const DenseSet &set = uniqueSets[setIndex];
      const std::size_t offset = localData.size();
      for (std::uint32_t dense : set.objects)
        localData.push_back(localOf[dense]);
      localSpans.push_back(
          LocalSetSpan{offset, set.objects.size(), set.occurrences});
    }

    std::vector<double> distances =
        buildDistanceMatrix(localSpans, localData, regionSize, wordBits);

    // The ascending order is always a candidate: clustering must not make a
    // region worse than the allocation order it started from.
    // Since each localSpan is sorted ascending, its identity min/max are O(1).
    double bestWords = 0.0;
    for (const LocalSetSpan &span : localSpans) {
      const std::uint32_t low = localData[span.offset];
      const std::uint32_t high = localData[span.offset + span.length - 1];
      bestWords += static_cast<double>(high / wordBits - low / wordBits + 1) *
                   static_cast<double>(span.occurrences);
    }

    bool bestIsIdentity = true;
    std::vector<std::uint32_t> bestLocal;
    Linkage bestMethod = Linkage::Complete;

    merge.resize(2 * (regionSize - 1));
    height.resize(regionSize - 1);
    localRank.resize(regionSize);

    for (std::size_t mIdx = 0; mIdx < numMethods; ++mIdx) {
      const Linkage method = methodsBuf[mIdx];
      // Single linkage (MST_linkage_core) does not mutate distmat, and the last
      // method may consume distances in place.
      const bool mutatesDist = (method != Linkage::Single);
      const bool needCopy = mutatesDist && (mIdx + 1 < numMethods);
      double *distPtr = distances.data();
      if (needCopy) {
        scratch.assign(distances.begin(), distances.end());
        distPtr = scratch.data();
      }

      int status = 0;
      try {
        status = hclust_fast(static_cast<int>(regionSize), distPtr,
                             toFastClusterMethod(method), merge.data(),
                             height.data());
      } catch (const std::exception &) {
        status = 1;
      }
      if (status != 0)
        continue;

      if (!traverseDendrogram(merge, regionSize, localRank, visited, dfsStack))
        continue;

      // Evaluate: total words for the sets attached to this region.
      double words = 0.0;
      for (const LocalSetSpan &span : localSpans) {
        const std::uint32_t *objs = localData.data() + span.offset;
        std::uint32_t low = localRank[objs[0]];
        std::uint32_t high = low;
        for (std::size_t k = 1; k < span.length; ++k) {
          const std::uint32_t rank = localRank[objs[k]];
          if (rank < low)
            low = rank;
          if (rank > high)
            high = rank;
        }
        words += static_cast<double>(high / wordBits - low / wordBits + 1) *
                 static_cast<double>(span.occurrences);
      }

      if (words < bestWords) {
        bestWords = words;
        bestLocal.swap(localRank);
        localRank.resize(regionSize);
        bestMethod = method;
        bestIsIdentity = false;
      }
    }

    if (bestIsIdentity) {
      assignIdentity();
    } else {
      for (std::size_t i = 0; i < regionSize; ++i) {
        const std::uint32_t dense = region.objects[i];
        rankOf[dense] = allocCounter + bestLocal[i];
      }
      allocCounter += static_cast<std::uint32_t>(regionSize);
    }
    result.stats.bestLinkage = bestMethod;
  }

  // Original (ascending-order) span versus the clustered span.
  double originalWords = 0.0;
  double clusteredWords = 0.0;
  for (const DenseSet &set : uniqueSets) {
    const double occ = static_cast<double>(set.occurrences);
    const std::uint32_t origLow = set.objects.front();
    const std::uint32_t origHigh = set.objects.back();
    originalWords +=
        static_cast<double>(origHigh / wordBits - origLow / wordBits + 1) * occ;

    std::uint32_t clLow = rankOf[set.objects[0]];
    std::uint32_t clHigh = clLow;
    for (std::size_t k = 1; k < set.objects.size(); ++k) {
      const std::uint32_t r = rankOf[set.objects[k]];
      if (r < clLow)
        clLow = r;
      if (r > clHigh)
        clHigh = r;
    }
    clusteredWords +=
        static_cast<double>(clHigh / wordBits - clLow / wordBits + 1) * occ;
  }
  result.stats.originalWordSpan = originalWords;
  result.stats.clusteredWordSpan = clusteredWords;

  result.newToOld.resize(numUniverse);
  result.oldToNew.reserve(numUniverse * 2);
  for (std::size_t dense = 0; dense < numUniverse; ++dense) {
    const std::uint32_t rank = rankOf[dense];
    const ObjectId oldId = universe[dense];
    result.newToOld[rank] = oldId;
    result.oldToNew.emplace(oldId,
                            options.idBase + static_cast<ObjectId>(rank));
  }

  return result;
}

} // namespace utils
} // namespace lotus
