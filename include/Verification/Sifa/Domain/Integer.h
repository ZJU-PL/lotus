#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace lotus {
namespace sifa {

// Unbounded signed arithmetic for domain coefficients. APInt is resized before
// every operation; its fixed-width wrapping operators are never exposed here.
class Integer {
  llvm::APInt value_;
  explicit Integer(llvm::APInt value) : value_(std::move(value)) {
    value_ = value_.sextOrTrunc(std::max(2u, value_.getMinSignedBits()));
  }

public:
  Integer(int64_t value = 0) : Integer(llvm::APInt(64, value, true)) {}
  static Integer unsignedValue(uint64_t value) {
    return Integer(llvm::APInt(65, value));
  }
  static Integer powerOfTwo(unsigned bits) {
    return Integer(llvm::APInt::getOneBitSet(bits + 2, bits));
  }
  bool fitsInt64() const { return value_.getMinSignedBits() <= 64; }
  int64_t int64() const { return value_.getSExtValue(); }
  uint64_t uint64() const { return value_.getZExtValue(); }
  llvm::APInt bits(unsigned width) const { return value_.sextOrTrunc(width); }
  Integer operator-() const {
    return Integer(-value_.sextOrTrunc(value_.getBitWidth() + 1));
  }
  Integer operator+(const Integer &b) const {
    unsigned w = std::max(value_.getBitWidth(), b.value_.getBitWidth()) + 1;
    return Integer(value_.sextOrTrunc(w) + b.value_.sextOrTrunc(w));
  }
  Integer operator-(const Integer &b) const { return *this + -b; }
  Integer operator*(const Integer &b) const {
    unsigned w = value_.getBitWidth() + b.value_.getBitWidth();
    return Integer(value_.sextOrTrunc(w) * b.value_.sextOrTrunc(w));
  }
  Integer operator/(const Integer &b) const {
    if (b == 0)
      throw std::domain_error("Integer division by zero");
    unsigned w = std::max(value_.getBitWidth(), b.value_.getBitWidth()) + 1;
    return Integer(value_.sextOrTrunc(w).sdiv(b.value_.sextOrTrunc(w)));
  }
  Integer operator%(const Integer &b) const {
    if (b == 0)
      throw std::domain_error("Integer remainder by zero");
    unsigned w = std::max(value_.getBitWidth(), b.value_.getBitWidth()) + 1;
    return Integer(value_.sextOrTrunc(w).srem(b.value_.sextOrTrunc(w)));
  }
  bool operator<(const Integer &b) const {
    unsigned w = std::max(value_.getBitWidth(), b.value_.getBitWidth());
    return value_.sextOrTrunc(w).slt(b.value_.sextOrTrunc(w));
  }
  bool operator==(const Integer &b) const {
    unsigned w = std::max(value_.getBitWidth(), b.value_.getBitWidth());
    return value_.sextOrTrunc(w) == b.value_.sextOrTrunc(w);
  }
  bool operator!=(const Integer &b) const { return !(*this == b); }
  bool operator>(const Integer &b) const { return b < *this; }
  bool operator<=(const Integer &b) const { return !(b < *this); }
  bool operator>=(const Integer &b) const { return !(*this < b); }
  friend llvm::raw_ostream &operator<<(llvm::raw_ostream &out,
                                       const Integer &n) {
    llvm::SmallString<40> text;
    n.value_.toString(text, 10, true);
    return out << text;
  }
};
inline Integer abs(const Integer &n) { return n < 0 ? -n : n; }
inline Integer gcd(Integer a, Integer b) {
  a = abs(a);
  b = abs(b);
  while (b != 0) {
    Integer r = a % b;
    a = b;
    b = r;
  }
  return a;
}
inline Integer modulo(const Integer &n, const Integer &m) {
  Integer r = n % m;
  return r < 0 ? r + m : r;
}

} // namespace sifa
} // namespace lotus
