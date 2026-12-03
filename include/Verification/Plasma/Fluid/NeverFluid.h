//===-- Verification/Plasma/Fluid/NeverFluid.h ------------------------------===//
//
// Never abstract.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Fluid/IFluid.h"

namespace lotus {
namespace plasma {

template <typename StateT> class NeverFluid final : public IFluid<StateT> {
public:
  bool shallBeAbstracted(const StateT &state) const override {
    (void)state;
    return false;
  }
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/PlasmaSymAbs.h"
extern template class lotus::plasma::NeverFluid<bool>;
extern template class lotus::plasma::NeverFluid<lotus::plasma::SymAbsState>;

