//===-- Verification/Plasma/Statistics/IStatsProvider.h ---------------------===//
//
// Stats provider interface.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Statistics/PlasmaStats.h"

namespace lotus {
namespace plasma {

class IStatsProvider {
public:
  virtual ~IStatsProvider() = default;
  virtual PlasmaStats &getStats() = 0;
  virtual const PlasmaStats &getStats() const = 0;
};

} // namespace plasma
} // namespace lotus

