//===-- Verification/Sifa/Domain/Core/StateBasedDomain.h ------------------===//
//
// IAbstractState concept and base for domains that use IAbstractState.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/Domain/Core/AbstractDomain.h"

#include <concepts>

namespace lotus {
namespace sifa {

template <typename State>
concept IAbstractState = requires(const State &a, const State &b) {
  { a.join(b) } -> std::same_as<State>;
  { a.widen(b) } -> std::same_as<State>;
  { a.isBottom() } -> std::same_as<bool>;
};

template <typename LabelT, typename StateT>
  requires IAbstractState<StateT>
class StateBasedDomain : public AbstractDomain<LabelT, StateT> {
public:
  using AbstractDomain<LabelT, StateT>::AbstractDomain;
};

} // namespace sifa
} // namespace lotus
