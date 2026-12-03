//===-- Verification/Plasma/Domain/Primitives/MachineInt.h ------------------===//
//
// Zero-GMP arbitrary-bitwidth fixed-width machine integer modeled on IKOS
// ikos/core/number/machine_int.hpp. Uses fast uint64_t storage for width <= 64
// and llvm::APInt fallback for width > 64.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace lotus {
namespace plasma {

/// Signedness interpretation of a fixed-width machine integer.
enum class Signedness { Signed, Unsigned };

/// Policy controlling whether LLVM nsw/nuw flags may be assumed not to wrap.
enum class WrapPolicy { AssumeNoUB, StrictWrapping };

/// Arbitrary-bitwidth fixed-width machine integer (width >= 1).
///
/// For widths <= 64, the raw bit pattern is stored directly in a normalized
/// uint64_t (high bits above `width_` are always zero). For widths > 64, the
/// bit pattern is stored in an llvm::APInt.
class MachineInt {
public:
  MachineInt() = default;

  MachineInt(int64_t value, unsigned width,
             Signedness sign = Signedness::Signed) {
    *this = fromInt64(value, width, sign);
  }

  static MachineInt fromAPInt(const llvm::APInt &v, Signedness sign) {
    const unsigned w = v.getBitWidth();
    requireValidWidth(w);
    if (w <= 64) {
      return fromSmall(v.getZExtValue() & maskForWidth(w), w, sign);
    }
    return fromBig(v, sign);
  }

  static MachineInt fromInt64(int64_t v, unsigned width,
                              Signedness sign = Signedness::Signed) {
    requireValidWidth(width);
    if (width <= 64) {
      return fromSmall(static_cast<uint64_t>(v) & maskForWidth(width), width,
                       sign);
    }
    return fromBig(llvm::APInt(width, static_cast<uint64_t>(v), true), sign);
  }

  static MachineInt fromUInt64(uint64_t v, unsigned width,
                               Signedness sign = Signedness::Unsigned) {
    requireValidWidth(width);
    if (width <= 64) {
      return fromSmall(v & maskForWidth(width), width, sign);
    }
    return fromBig(llvm::APInt(width, v, false), sign);
  }

  static MachineInt zero(unsigned width, Signedness sign = Signedness::Signed) {
    return fromUInt64(0, width, sign);
  }

  static MachineInt allOnes(unsigned width,
                            Signedness sign = Signedness::Signed) {
    requireValidWidth(width);
    if (width <= 64) {
      return fromSmall(maskForWidth(width), width, sign);
    }
    return fromBig(llvm::APInt::getMaxValue(width), sign);
  }

  static MachineInt minValue(unsigned width, Signedness sign) {
    requireValidWidth(width);
    if (sign == Signedness::Unsigned) {
      return zero(width, sign);
    }
    if (width <= 64) {
      return fromSmall(uint64_t{1} << (width - 1), width, sign);
    }
    return fromBig(llvm::APInt::getSignedMinValue(width), sign);
  }

  static MachineInt maxValue(unsigned width, Signedness sign) {
    requireValidWidth(width);
    if (sign == Signedness::Unsigned) {
      return allOnes(width, sign);
    }
    if (width <= 64) {
      const uint64_t bits =
          (width == 1) ? uint64_t{0} : ((uint64_t{1} << (width - 1)) - 1);
      return fromSmall(bits, width, sign);
    }
    return fromBig(llvm::APInt::getSignedMaxValue(width), sign);
  }

  unsigned width() const noexcept { return width_; }
  Signedness signedness() const noexcept { return sign_; }
  bool isSigned() const noexcept { return sign_ == Signedness::Signed; }
  bool isUnsigned() const noexcept { return sign_ == Signedness::Unsigned; }

  bool isZero() const noexcept {
    return width_ <= 64 ? small_ == 0 : big_->isZero();
  }

  bool isAllOnes() const noexcept {
    return width_ <= 64 ? small_ == maskForWidth(width_) : big_->isAllOnes();
  }

  bool isMin() const noexcept {
    if (isUnsigned())
      return isZero();
    if (width_ <= 64)
      return small_ == (uint64_t{1} << (width_ - 1));
    return big_->isMinSignedValue();
  }

  bool isMax() const noexcept {
    if (isUnsigned())
      return isAllOnes();
    if (width_ <= 64) {
      const uint64_t maxBits =
          (width_ == 1) ? uint64_t{0} : ((uint64_t{1} << (width_ - 1)) - 1);
      return small_ == maxBits;
    }
    return big_->isMaxSignedValue();
  }

  bool isNegative() const noexcept {
    if (isUnsigned())
      return false;
    if (width_ <= 64)
      return (small_ & (uint64_t{1} << (width_ - 1))) != 0;
    return big_->isNegative();
  }

  bool isNonNegative() const noexcept { return !isNegative(); }

  bool isStrictlyPositive() const noexcept { return !isNegative() && !isZero(); }

  bool fitsInt64() const noexcept {
    if (isSigned()) {
      return width_ <= 64 ? true : big_->getMinSignedBits() <= 64;
    }
    if (width_ <= 64) {
      return small_ <=
             static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    }
    return big_->getActiveBits() <= 63;
  }

  bool fitsUInt64() const noexcept {
    if (isUnsigned()) {
      return width_ <= 64 ? true : big_->getActiveBits() <= 64;
    }
    if (width_ <= 64) {
      return !isNegative();
    }
    return !big_->isNegative() && big_->getActiveBits() <= 64;
  }

  int64_t toInt64() const {
    if (!fitsInt64()) {
      throw std::overflow_error("MachineInt does not fit in int64_t");
    }
    if (isSigned()) {
      return width_ <= 64 ? signExtendSmall(small_, width_)
                          : big_->getSExtValue();
    }
    return width_ <= 64 ? static_cast<int64_t>(small_)
                        : static_cast<int64_t>(big_->getZExtValue());
  }

  uint64_t toUInt64() const {
    if (!fitsUInt64()) {
      throw std::overflow_error("MachineInt does not fit in uint64_t");
    }
    return width_ <= 64 ? small_ : big_->getZExtValue();
  }

  llvm::APInt toAPInt() const {
    if (width_ <= 64) {
      return llvm::APInt(width_, small_, false);
    }
    return *big_;
  }

  //--- Arithmetic (modular two's complement at width_) -----------------------

  MachineInt add(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (width_ <= 64) {
      return fromSmall((small_ + rhs.small_) & maskForWidth(width_), width_,
                       sign_);
    }
    return fromBig(*big_ + *rhs.big_, sign_);
  }

  MachineInt sub(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (width_ <= 64) {
      return fromSmall((small_ - rhs.small_) & maskForWidth(width_), width_,
                       sign_);
    }
    return fromBig(*big_ - *rhs.big_, sign_);
  }

  MachineInt mul(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (width_ <= 64) {
      return fromSmall((small_ * rhs.small_) & maskForWidth(width_), width_,
                       sign_);
    }
    return fromBig(*big_ * *rhs.big_, sign_);
  }

  MachineInt negate() const {
    if (width_ <= 64) {
      return fromSmall((uint64_t{0} - small_) & maskForWidth(width_), width_,
                       sign_);
    }
    return fromBig(-(*big_), sign_);
  }

  MachineInt div(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (rhs.isZero()) {
      throw std::domain_error("MachineInt division by zero");
    }
    if (isSigned()) {
      if (width_ <= 64) {
        if (isMin() && rhs.isAllOnes()) {
          return *this;
        }
        const int64_t a = signExtendSmall(small_, width_);
        const int64_t b = signExtendSmall(rhs.small_, width_);
        return fromSmall(static_cast<uint64_t>(a / b) & maskForWidth(width_),
                         width_, sign_);
      }
      return fromBig(big_->sdiv(*rhs.big_), sign_);
    }
    if (width_ <= 64) {
      return fromSmall((small_ / rhs.small_) & maskForWidth(width_), width_,
                       sign_);
    }
    return fromBig(big_->udiv(*rhs.big_), sign_);
  }

  MachineInt rem(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (rhs.isZero()) {
      throw std::domain_error("MachineInt remainder by zero");
    }
    if (isSigned()) {
      if (width_ <= 64) {
        if (isMin() && rhs.isAllOnes()) {
          return zero(width_, sign_);
        }
        const int64_t a = signExtendSmall(small_, width_);
        const int64_t b = signExtendSmall(rhs.small_, width_);
        return fromSmall(static_cast<uint64_t>(a % b) & maskForWidth(width_),
                         width_, sign_);
      }
      return fromBig(big_->srem(*rhs.big_), sign_);
    }
    if (width_ <= 64) {
      return fromSmall((small_ % rhs.small_) & maskForWidth(width_), width_,
                       sign_);
    }
    return fromBig(big_->urem(*rhs.big_), sign_);
  }

  //--- Bitwise and shift operations ------------------------------------------

  MachineInt bitAnd(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (width_ <= 64) {
      return fromSmall(small_ & rhs.small_, width_, sign_);
    }
    return fromBig(*big_ & *rhs.big_, sign_);
  }

  MachineInt bitOr(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (width_ <= 64) {
      return fromSmall(small_ | rhs.small_, width_, sign_);
    }
    return fromBig(*big_ | *rhs.big_, sign_);
  }

  MachineInt bitXor(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (width_ <= 64) {
      return fromSmall(small_ ^ rhs.small_, width_, sign_);
    }
    return fromBig(*big_ ^ *rhs.big_, sign_);
  }

  MachineInt bitNot() const {
    if (width_ <= 64) {
      return fromSmall((~small_) & maskForWidth(width_), width_, sign_);
    }
    return fromBig(~(*big_), sign_);
  }

  MachineInt shl(unsigned shift) const {
    if (shift >= width_) {
      return zero(width_, sign_);
    }
    if (width_ <= 64) {
      return fromSmall((small_ << shift) & maskForWidth(width_), width_, sign_);
    }
    return fromBig(big_->shl(shift), sign_);
  }

  MachineInt shl(const MachineInt &rhs) const {
    requireSameWidth(rhs);
    return shl(rhs.extractShiftAmount(width_));
  }

  MachineInt lshr(unsigned shift) const {
    if (shift >= width_) {
      return zero(width_, sign_);
    }
    if (width_ <= 64) {
      return fromSmall(small_ >> shift, width_, sign_);
    }
    return fromBig(big_->lshr(shift), sign_);
  }

  MachineInt lshr(const MachineInt &rhs) const {
    requireSameWidth(rhs);
    return lshr(rhs.extractShiftAmount(width_));
  }

  MachineInt ashr(unsigned shift) const {
    if (width_ <= 64) {
      const bool neg = (small_ & (uint64_t{1} << (width_ - 1))) != 0;
      if (shift >= width_) {
        return neg ? allOnes(width_, sign_) : zero(width_, sign_);
      }
      uint64_t u = small_ >> shift;
      if (neg && shift > 0) {
        const uint64_t fillMask =
            maskForWidth(width_) ^ maskForWidth(width_ - shift);
        u |= fillMask;
      }
      return fromSmall(u, width_, sign_);
    }
    if (shift >= width_) {
      return big_->isNegative() ? allOnes(width_, sign_) : zero(width_, sign_);
    }
    return fromBig(big_->ashr(shift), sign_);
  }

  MachineInt ashr(const MachineInt &rhs) const {
    requireSameWidth(rhs);
    return ashr(rhs.extractShiftAmount(width_));
  }

  //--- Casts -----------------------------------------------------------------

  MachineInt trunc(unsigned targetWidth) const {
    if (targetWidth == 0 || targetWidth > width_) {
      throw std::invalid_argument(
          "MachineInt::trunc requires 1 <= targetWidth <= width");
    }
    if (targetWidth == width_) {
      return *this;
    }
    if (targetWidth <= 64) {
      if (width_ <= 64) {
        return fromSmall(small_ & maskForWidth(targetWidth), targetWidth,
                         sign_);
      }
      return fromSmall(big_->trunc(targetWidth).getZExtValue() &
                           maskForWidth(targetWidth),
                       targetWidth, sign_);
    }
    return fromBig(big_->trunc(targetWidth), sign_);
  }

  MachineInt zext(unsigned targetWidth) const {
    if (targetWidth < width_) {
      throw std::invalid_argument(
          "MachineInt::zext requires targetWidth >= width");
    }
    if (targetWidth == width_) {
      return *this;
    }
    if (targetWidth <= 64) {
      return fromSmall(small_, targetWidth, sign_);
    }
    if (width_ <= 64) {
      return fromBig(llvm::APInt(targetWidth, small_, false), sign_);
    }
    return fromBig(big_->zext(targetWidth), sign_);
  }

  MachineInt sext(unsigned targetWidth) const {
    if (targetWidth < width_) {
      throw std::invalid_argument(
          "MachineInt::sext requires targetWidth >= width");
    }
    if (targetWidth == width_) {
      return *this;
    }
    if (targetWidth <= 64) {
      const int64_t extended = signExtendSmall(small_, width_);
      return fromSmall(static_cast<uint64_t>(extended) &
                           maskForWidth(targetWidth),
                       targetWidth, sign_);
    }
    if (width_ <= 64) {
      const int64_t extended = signExtendSmall(small_, width_);
      return fromBig(
          llvm::APInt(targetWidth, static_cast<uint64_t>(extended), true),
          sign_);
    }
    return fromBig(big_->sext(targetWidth), sign_);
  }

  /// Extend to \p targetWidth respecting this value's signedness.
  MachineInt ext(unsigned targetWidth) const {
    if (targetWidth < width_) {
      throw std::invalid_argument(
          "MachineInt::ext requires targetWidth >= width");
    }
    return isSigned() ? sext(targetWidth) : zext(targetWidth);
  }

  /// Reinterpret the raw bit pattern with \p targetSign.
  MachineInt signCast(Signedness targetSign) const {
    MachineInt copy = *this;
    copy.sign_ = targetSign;
    return copy;
  }

  MachineInt cast(unsigned targetWidth, Signedness targetSign) const {
    requireValidWidth(targetWidth);
    if (targetWidth < width_) {
      return trunc(targetWidth).signCast(targetSign);
    }
    if (targetWidth > width_) {
      return ext(targetWidth).signCast(targetSign);
    }
    return signCast(targetSign);
  }

  //--- Comparisons -----------------------------------------------------------

  bool operator==(const MachineInt &rhs) const noexcept {
    if (width_ != rhs.width_ || sign_ != rhs.sign_) {
      return false;
    }
    return width_ <= 64 ? small_ == rhs.small_ : *big_ == *rhs.big_;
  }

  bool operator!=(const MachineInt &rhs) const noexcept {
    return !(*this == rhs);
  }

  bool operator<(const MachineInt &rhs) const {
    requireSameType(rhs);
    if (isSigned()) {
      if (width_ <= 64) {
        return signExtendSmall(small_, width_) <
               signExtendSmall(rhs.small_, width_);
      }
      return big_->slt(*rhs.big_);
    }
    if (width_ <= 64) {
      return small_ < rhs.small_;
    }
    return big_->ult(*rhs.big_);
  }

  bool operator<=(const MachineInt &rhs) const {
    requireSameType(rhs);
    return !(*this > rhs);
  }

  bool operator>(const MachineInt &rhs) const { return rhs < *this; }

  bool operator>=(const MachineInt &rhs) const {
    requireSameType(rhs);
    return !(*this < rhs);
  }

  //--- Operator sugar --------------------------------------------------------

  MachineInt operator-() const { return negate(); }
  MachineInt operator~() const { return bitNot(); }
  MachineInt operator+(const MachineInt &rhs) const { return add(rhs); }
  MachineInt operator-(const MachineInt &rhs) const { return sub(rhs); }
  MachineInt operator*(const MachineInt &rhs) const { return mul(rhs); }
  MachineInt operator/(const MachineInt &rhs) const { return div(rhs); }
  MachineInt operator%(const MachineInt &rhs) const { return rem(rhs); }
  MachineInt operator&(const MachineInt &rhs) const { return bitAnd(rhs); }
  MachineInt operator|(const MachineInt &rhs) const { return bitOr(rhs); }
  MachineInt operator^(const MachineInt &rhs) const { return bitXor(rhs); }
  MachineInt operator<<(unsigned shift) const { return shl(shift); }
  MachineInt operator<<(const MachineInt &rhs) const { return shl(rhs); }
  MachineInt operator>>(unsigned shift) const {
    return isSigned() ? ashr(shift) : lshr(shift);
  }
  MachineInt operator>>(const MachineInt &rhs) const {
    return isSigned() ? ashr(rhs) : lshr(rhs);
  }

  static const MachineInt &min(const MachineInt &a, const MachineInt &b) {
    return (b < a) ? b : a;
  }

  static const MachineInt &max(const MachineInt &a, const MachineInt &b) {
    return (a < b) ? b : a;
  }

  std::size_t hash() const noexcept {
    std::size_t h = std::hash<unsigned>{}(width_);
    h ^= (static_cast<std::size_t>(sign_) + 0x9e3779b9u + (h << 6) + (h >> 2));
    const std::size_t valHash =
        width_ <= 64 ? std::hash<uint64_t>{}(small_)
                     : static_cast<std::size_t>(llvm::hash_value(*big_));
    h ^= valHash + 0x9e3779b9u + (h << 6) + (h >> 2);
    return h;
  }

  std::string toString(unsigned radix = 10) const {
    llvm::SmallString<40> buf;
    toAPInt().toString(buf, radix, isSigned());
    return std::string(buf.begin(), buf.end());
  }

  friend llvm::raw_ostream &operator<<(llvm::raw_ostream &out,
                                       const MachineInt &v) {
    return out << v.toString();
  }

  friend std::ostream &operator<<(std::ostream &out, const MachineInt &v) {
    return out << v.toString();
  }

  static constexpr uint64_t maskForWidth(unsigned w) noexcept {
    return (w >= 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1);
  }

  static constexpr int64_t signExtendSmall(uint64_t v, unsigned w) noexcept {
    v &= maskForWidth(w);
    if (w >= 64) {
      return static_cast<int64_t>(v);
    }
    const uint64_t signBit = uint64_t{1} << (w - 1);
    if (v & signBit) {
      v |= ~maskForWidth(w);
    }
    return static_cast<int64_t>(v);
  }

private:
  static void requireValidWidth(unsigned w) {
    if (w == 0) {
      throw std::invalid_argument("MachineInt bit width must be >= 1");
    }
  }

  void requireSameWidth(const MachineInt &rhs) const {
    if (width_ != rhs.width_) {
      throw std::invalid_argument("MachineInt bit widths must match");
    }
  }

  void requireSameType(const MachineInt &rhs) const {
    if (width_ != rhs.width_ || sign_ != rhs.sign_) {
      throw std::invalid_argument(
          "MachineInt bit widths and signedness must match");
    }
  }

  unsigned extractShiftAmount(unsigned cap) const noexcept {
    if (width_ <= 64) {
      return small_ >= cap ? cap : static_cast<unsigned>(small_);
    }
    if (big_->uge(cap)) {
      return cap;
    }
    return static_cast<unsigned>(big_->getZExtValue());
  }

  static MachineInt fromSmall(uint64_t bits, unsigned width, Signedness sign) {
    MachineInt r;
    r.width_ = width;
    r.sign_ = sign;
    r.small_ = bits & maskForWidth(width);
    r.big_.reset();
    return r;
  }

  static MachineInt fromBig(llvm::APInt v, Signedness sign) {
    MachineInt r;
    r.width_ = v.getBitWidth();
    r.sign_ = sign;
    r.small_ = 0;
    r.big_ = std::move(v);
    return r;
  }

  unsigned width_ = 64;
  Signedness sign_ = Signedness::Signed;
  uint64_t small_ = 0;
  std::optional<llvm::APInt> big_;
};

} // namespace plasma
} // namespace lotus

namespace std {
template <> struct hash<lotus::plasma::MachineInt> {
  std::size_t operator()(const lotus::plasma::MachineInt &v) const noexcept {
    return v.hash();
  }
};
} // namespace std
