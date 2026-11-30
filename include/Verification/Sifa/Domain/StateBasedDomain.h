//===-- Verification/Sifa/Domain/StateBasedDomain.h -----------------------===//
//
// Base for domains that use IAbstractState.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Domain/IAbstractState.h"

namespace lotus {
namespace sifa {

template <typename LabelT, typename StateT>
  requires IAbstractState<StateT>
class StateBasedDomain : public AbstractDomain<LabelT, StateT> {
public:
  using AbstractDomain<LabelT, StateT>::AbstractDomain;
};

} // namespace sifa
} // namespace lotus

