#pragma once

#include "Dataflow/APA/Domains/CopyOnWriteMap.h"

#include <cstdint>

namespace llvm {
class Value;
} // namespace llvm

namespace elimination {

class SignValue final {
public:
  enum Bits : std::uint8_t { None = 0, Negative = 1, Zero = 2, Positive = 4 };

  SignValue() = default;
  explicit SignValue(std::uint8_t Mask) : Mask(Mask) {}

  static SignValue bottom() { return SignValue(None); }
  static SignValue negative() { return SignValue(Negative); }
  static SignValue zero() { return SignValue(Zero); }
  static SignValue positive() { return SignValue(Positive); }
  static SignValue nonNegative() { return SignValue(Zero | Positive); }
  static SignValue nonZero() { return SignValue(Negative | Positive); }
  static SignValue top() { return SignValue(Negative | Zero | Positive); }

  bool isBottom() const { return Mask == None; }
  bool mayBeNegative() const { return (Mask & Negative) != 0; }
  bool mayBeZero() const { return (Mask & Zero) != 0; }
  bool mayBePositive() const { return (Mask & Positive) != 0; }
  std::uint8_t bits() const { return Mask; }

  void mergeIn(SignValue Other) { Mask |= Other.Mask; }

  friend bool operator==(SignValue Lhs, SignValue Rhs) {
    return Lhs.Mask == Rhs.Mask;
  }
  friend bool operator!=(SignValue Lhs, SignValue Rhs) { return !(Lhs == Rhs); }

private:
  std::uint8_t Mask = None;
};

using SignMap = CopyOnWriteMap<const llvm::Value *, SignValue>;

struct SignDomain {
  using value_type = SignMap;
  SignDomain() : U(value_type::makeUniverse()) {}
  explicit SignDomain(typename value_type::universe_ptr U)
      : U(U ? std::move(U) : value_type::makeUniverse()) {}

  typename value_type::universe_ptr universe() const { return U; }
  value_type bottom() const { return value_type(U); }

  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    return value_type::joinWithFn(Lhs, Rhs, [](SignValue A, SignValue B) {
      A.mergeIn(B);
      return A;
    });
  }

  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    return value_type::equalWithDefault(
        Lhs, Rhs, SignValue::bottom(),
        [](SignValue A, SignValue B) { return A == B; });
  }

private:
  typename value_type::universe_ptr U;
};

} // namespace elimination
