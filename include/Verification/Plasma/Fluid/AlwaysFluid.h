//===-- Verification/Plasma/Fluid/AlwaysFluid.h -----------------------------===//
//
// Always abstract.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Fluid/IFluid.h"

namespace lotus {
namespace plasma {

template <typename StateT> class AlwaysFluid final : public IFluid<StateT> {
public:
  bool shallBeAbstracted(const StateT &state) const override {
    (void)state;
    return true;
  }
};

} // namespace plasma
} // namespace lotus

