#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>

namespace lotus {
namespace plasma {

// Unbounded signed arithmetic for domain coefficients. Uses an inline int64_t
// fast-path whenever the value fits in signed 64 bits (canonicalized so that
// isSmall() iff fitsInt64()), falling back to APInt only on 64-bit overflow or
// >64-bit values.
class Integer {
  int64_t small_ = 0;
  llvm::APInt big_; // BitWidth == 1 iff small_ holds the value; >= 65 otherwise.

  bool isSmall() const { return big_.getBitWidth() == 1; }

  llvm::APInt toAPInt() const {
    return isSmall() ? llvm::APInt(64, static_cast<uint64_t>(small_), true)
                     : big_;
  }

  explicit Integer(llvm::APInt value) {
    if (value.getMinSignedBits() <= 64) {
      small_ = value.getSExtValue();
    } else {
      big_ = value.sextOrTrunc(value.getMinSignedBits());
    }
  }

public:
  Integer(int64_t value = 0) : small_(value) {}
  static Integer unsignedValue(uint64_t value) {
    if (value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
      return Integer(static_cast<int64_t>(value));
    return Integer(llvm::APInt(65, value));
  }
  static Integer powerOfTwo(unsigned bits) {
    if (bits < 63)
      return Integer(int64_t{1} << bits);
    return Integer(llvm::APInt::getOneBitSet(bits + 2, bits));
  }
  bool fitsInt64() const { return isSmall(); }
  int64_t int64() const { return isSmall() ? small_ : big_.getSExtValue(); }
  uint64_t uint64() const {
    return isSmall() ? static_cast<uint64_t>(small_) : big_.getZExtValue();
  }
  llvm::APInt bits(unsigned width) const {
    return isSmall() ? llvm::APInt(width, static_cast<uint64_t>(small_), true)
                     : big_.sextOrTrunc(width);
  }
  Integer operator-() const {
    if (isSmall() && small_ != std::numeric_limits<int64_t>::min())
      return Integer(-small_);
    llvm::APInt ap = toAPInt();
    return Integer(-ap.sextOrTrunc(ap.getBitWidth() + 1));
  }
  Integer operator+(const Integer &b) const {
    if (isSmall() && b.isSmall()) {
      int64_t r = 0;
      if (!__builtin_add_overflow(small_, b.small_, &r))
        return Integer(r);
    }
    llvm::APInt apA = toAPInt();
    llvm::APInt apB = b.toAPInt();
    unsigned w = std::max(apA.getBitWidth(), apB.getBitWidth()) + 1;
    return Integer(apA.sextOrTrunc(w) + apB.sextOrTrunc(w));
  }
  Integer operator-(const Integer &b) const {
    if (isSmall() && b.isSmall()) {
      int64_t r = 0;
      if (!__builtin_sub_overflow(small_, b.small_, &r))
        return Integer(r);
    }
    return *this + -b;
  }
  Integer operator*(const Integer &b) const {
    if (isSmall() && b.isSmall()) {
      int64_t r = 0;
      if (!__builtin_mul_overflow(small_, b.small_, &r))
        return Integer(r);
    }
    llvm::APInt apA = toAPInt();
    llvm::APInt apB = b.toAPInt();
    unsigned w = apA.getBitWidth() + apB.getBitWidth();
    return Integer(apA.sextOrTrunc(w) * apB.sextOrTrunc(w));
  }
  Integer operator/(const Integer &b) const {
    if (b.isSmall() && b.small_ == 0)
      throw std::domain_error("Integer division by zero");
    if (isSmall() && b.isSmall() &&
        !(small_ == std::numeric_limits<int64_t>::min() && b.small_ == -1))
      return Integer(small_ / b.small_);
    llvm::APInt apA = toAPInt();
    llvm::APInt apB = b.toAPInt();
    unsigned w = std::max(apA.getBitWidth(), apB.getBitWidth()) + 1;
    return Integer(apA.sextOrTrunc(w).sdiv(apB.sextOrTrunc(w)));
  }
  Integer operator%(const Integer &b) const {
    if (b.isSmall() && b.small_ == 0)
      throw std::domain_error("Integer remainder by zero");
    if (isSmall() && b.isSmall() &&
        !(small_ == std::numeric_limits<int64_t>::min() && b.small_ == -1))
      return Integer(small_ % b.small_);
    llvm::APInt apA = toAPInt();
    llvm::APInt apB = b.toAPInt();
    unsigned w = std::max(apA.getBitWidth(), apB.getBitWidth()) + 1;
    return Integer(apA.sextOrTrunc(w).srem(apB.sextOrTrunc(w)));
  }
  bool operator<(const Integer &b) const {
    if (isSmall() && b.isSmall())
      return small_ < b.small_;
    if (!isSmall() && b.isSmall())
      return big_.isNegative();
    if (isSmall() && !b.isSmall())
      return !b.big_.isNegative();
    unsigned w = std::max(big_.getBitWidth(), b.big_.getBitWidth());
    return big_.sextOrTrunc(w).slt(b.big_.sextOrTrunc(w));
  }
  bool operator==(const Integer &b) const {
    if (isSmall() && b.isSmall())
      return small_ == b.small_;
    if (isSmall() != b.isSmall())
      return false;
    return big_.getBitWidth() == b.big_.getBitWidth() && big_ == b.big_;
  }
  bool operator!=(const Integer &b) const { return !(*this == b); }
  bool operator>(const Integer &b) const { return b < *this; }
  bool operator<=(const Integer &b) const { return !(b < *this); }
  bool operator>=(const Integer &b) const { return !(*this < b); }
  friend llvm::raw_ostream &operator<<(llvm::raw_ostream &out,
                                       const Integer &n) {
    if (n.isSmall())
      return out << n.small_;
    llvm::SmallString<40> text;
    n.big_.toString(text, 10, true);
    return out << text;
  }
};
inline Integer abs(const Integer &n) { return n < 0 ? -n : n; }
inline Integer gcd(Integer a, Integer b) {
  if (a.fitsInt64() && b.fitsInt64()) {
    const int64_t sa = a.int64();
    const int64_t sb = b.int64();
    uint64_t ua =
        sa < 0 ? (uint64_t{0} - static_cast<uint64_t>(sa))
               : static_cast<uint64_t>(sa);
    uint64_t ub =
        sb < 0 ? (uint64_t{0} - static_cast<uint64_t>(sb))
               : static_cast<uint64_t>(sb);
    while (ub != 0) {
      uint64_t r = ua % ub;
      ua = ub;
      ub = r;
    }
    return Integer::unsignedValue(ua);
  }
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
  if (n.fitsInt64() && m.fitsInt64() && m.int64() > 0) {
    const int64_t mv = m.int64();
    const int64_t r = n.int64() % mv;
    return Integer(r < 0 ? r + mv : r);
  }
  Integer r = n % m;
  return r < 0 ? r + m : r;
}

} // namespace plasma
} // namespace lotus
