//===-- Verification/Sifa/Fluid/IFluid.h ----------------------------------===//
//
// Fluid abstraction policy interface.
//
//===----------------------------------------------------------------------===//

#pragma once

namespace lotus {
namespace sifa {

template <typename StateT> class IFluid {
public:
  virtual ~IFluid() = default;
  virtual bool shallBeAbstracted(const StateT &state) const = 0;
};

} // namespace sifa
} // namespace lotus

