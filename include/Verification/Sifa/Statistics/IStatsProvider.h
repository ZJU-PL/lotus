//===-- Verification/Sifa/Statistics/IStatsProvider.h ---------------------===//
//
// Stats provider interface.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/Statistics/SifaStats.h"

namespace lotus {
namespace sifa {

class IStatsProvider {
public:
  virtual ~IStatsProvider() = default;
  virtual SifaStats &getStats() = 0;
  virtual const SifaStats &getStats() const = 0;
};

} // namespace sifa
} // namespace lotus

