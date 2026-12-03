//===-- Verification/Plasma/Fluid/IFluid.h ----------------------------------===//
//
// Fluid abstraction policy interface.
//
//===----------------------------------------------------------------------===//

#pragma once

namespace lotus {
namespace plasma {

template <typename StateT> class IFluid {
public:
  virtual ~IFluid() = default;
  virtual bool shallBeAbstracted(const StateT &state) const = 0;
};

} // namespace plasma
} // namespace lotus

