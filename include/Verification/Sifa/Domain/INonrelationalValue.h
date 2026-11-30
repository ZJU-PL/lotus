//===-- Verification/Sifa/Domain/INonrelationalValue.h --------------------===//
//
// Interface for values in a NonrelationalState.
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include <concepts>

namespace lotus {
namespace sifa {

template <typename V>
concept INonrelationalValue = requires(const V &a, const V &b) {
  { a.join(b) } -> std::same_as<V>;
  { a.widen(b) } -> std::same_as<V>;
  { a.isTop() } -> std::same_as<bool>;
  { a.isBottom() } -> std::same_as<bool>;
};

} // namespace sifa
} // namespace lotus

