#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/PointsToCache.h"

#include <fstream>
#include <sstream>
#include <stdexcept>

namespace aser::detail {

PointsToCache PointsToCache::read(const std::string &path) {
  std::ifstream input(path);
  if (!input)
    throw std::runtime_error("cannot open AserPTA points-to cache '" + path +
                             "' for reading");

  std::string magic;
  unsigned version = 0;
  PointsToCache cache;
  std::string line;
  if (!(input >> magic >> version) || magic != Magic || version != Version)
    throw std::runtime_error("unsupported AserPTA points-to cache header in '" +
                             path + "'");
  std::string layoutText;
  if (!(input >> line >> cache.nodeCount) || line != "node_count" ||
      !(input >> line >> layoutText) || line != "layout_hash" ||
      !(input >> line) || line != "data")
    throw std::runtime_error("malformed AserPTA points-to cache metadata in '" +
                             path + "'");
  try {
    cache.layoutHash = std::stoull(layoutText, nullptr, 0);
  } catch (const std::exception &) {
    throw std::runtime_error("invalid AserPTA cache layout hash '" +
                             layoutText + "' in '" + path + "'");
  }

  cache.pointsTo.resize(cache.nodeCount);
  for (NodeID id = 0; id < cache.nodeCount; ++id) {
    NodeID parsedId = 0;
    if (!(input >> parsedId) || parsedId != id)
      throw std::runtime_error("non-contiguous AserPTA cache node ID in '" +
                               path + "'");
    std::string targetText;
    if (!(input >> targetText))
      throw std::runtime_error("truncated AserPTA points-to cache '" + path +
                               "'");
    if (targetText != "-") {
      std::istringstream targets(targetText);
      std::string item;
      while (std::getline(targets, item, ',')) {
        if (item.empty())
          throw std::runtime_error("empty points-to target in AserPTA cache '" +
                                   path + "'");
        try {
          const NodeID target = std::stoull(item);
          if (target >= cache.nodeCount)
            throw std::runtime_error("out-of-range points-to target " + item +
                                     " for node " + std::to_string(id) +
                                     " in '" + path + "'");
          cache.pointsTo[id].push_back(target);
        } catch (const std::invalid_argument &) {
          throw std::runtime_error("invalid points-to target '" + item +
                                   "' in AserPTA cache '" + path + "'");
        } catch (const std::out_of_range &) {
          throw std::runtime_error("points-to target is too large in AserPTA "
                                   "cache '" +
                                   path + "'");
        }
      }
    }
  }
  if (!(input >> line) || line != "end")
    throw std::runtime_error("missing end marker in AserPTA cache '" + path +
                             "'");
  return cache;
}

} // namespace aser::detail
