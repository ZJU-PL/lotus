#pragma once

#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/PointsTo/PTSTrait.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace aser::detail {

/// The serialized representation is independent of solver and model types.
struct PointsToCache {
  static constexpr const char *Magic = "LOTUS_ASER_PTS";
  static constexpr unsigned Version = 1;

  std::size_t nodeCount = 0;
  std::uint64_t layoutHash = 0;
  std::vector<std::vector<NodeID>> pointsTo;

  static PointsToCache read(const std::string &path);
};

} // namespace aser::detail
