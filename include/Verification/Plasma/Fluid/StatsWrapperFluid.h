//===-- Verification/Plasma/Fluid/StatsWrapperFluid.h
//------------------------===//
//
// Fluid wrapper that records stats before delegating.
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Fluid/IFluid.h"
#include "Verification/Plasma/Statistics/PlasmaStats.h"

namespace lotus {
namespace plasma {

template <typename StateT>
class StatsWrapperFluid final : public IFluid<StateT> {
public:
  StatsWrapperFluid(PlasmaStats &stats, IFluid<StateT> &inner)
      : stats_(stats), inner_(inner) {}

  bool shallBeAbstracted(const StateT &state) const override {
    stats_.increment(PlasmaStats::Key::FLUID_QUERIES);
    stats_.start(PlasmaStats::Key::FLUID_QUERY_TIME);
    bool result = inner_.shallBeAbstracted(state);
    stats_.stop(PlasmaStats::Key::FLUID_QUERY_TIME);
    if (result)
      stats_.increment(PlasmaStats::Key::FLUID_YES_ANSWERS);
    return result;
  }

private:
  PlasmaStats &stats_;
  IFluid<StateT> &inner_;
};

} // namespace plasma
} // namespace lotus

