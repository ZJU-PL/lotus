//===-- Verification/Sifa/Domain/IAbstractState.h
//--------------------------===//
//
// Interface for abstract states used in StateBasedDomain.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <concepts>

namespace lotus {
namespace sifa {

template <typename State>
concept IAbstractState = requires(const State &a, const State &b) {
  { a.join(b) } -> std::same_as<State>;
  { a.widen(b) } -> std::same_as<State>;
  { a.isBottom() } -> std::same_as<bool>;
};

} // namespace sifa
} // namespace lotus

