//===-- Verification/Plasma/Domain/Core/StateBasedDomain.h ------------------===//
//
// C++17 trait for abstract states and base for domains that use state methods.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"

#include <type_traits>

namespace lotus {
namespace plasma {

template <typename State, typename = void>
struct IsAbstractState : std::false_type {};

template <typename State>
struct IsAbstractState<
    State, std::void_t<decltype(std::declval<const State &>().join(
                           std::declval<const State &>())),
                       decltype(std::declval<const State &>().widen(
                           std::declval<const State &>())),
                       decltype(std::declval<const State &>().isBottom())>>
    : std::integral_constant<
          bool,
          std::is_same<decltype(std::declval<const State &>().join(
                           std::declval<const State &>())),
                       State>::value &&
              std::is_same<decltype(std::declval<const State &>().widen(
                               std::declval<const State &>())),
                           State>::value &&
              std::is_same<decltype(std::declval<const State &>().isBottom()),
                           bool>::value> {};

template <typename LabelT, typename StateT>
class StateBasedDomain : public AbstractDomain<LabelT, StateT> {
  static_assert(IsAbstractState<StateT>::value,
                "StateBasedDomain requires StateT to provide join, widen, and "
                "isBottom");

public:
  using AbstractDomain<LabelT, StateT>::AbstractDomain;
};

} // namespace plasma
} // namespace lotus
