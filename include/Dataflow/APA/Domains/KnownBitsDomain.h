#pragma once

#include "Dataflow/APA/Domains/CopyOnWriteMap.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/KnownBits.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace llvm {
class Instruction;
class Value;
} // namespace llvm

namespace elimination {

namespace detail {
inline constexpr std::uint64_t knownBitsWidthMask(unsigned Width) noexcept {
  if (Width == 0)
    return 0;
  if (Width >= 64)
    return ~std::uint64_t{0};
  return (std::uint64_t{1} << Width) - 1;
}
} // namespace detail

/// Abstract known-bits value over arbitrary-width integers (Join-semilattice):
///   Bottom < Partial(KnownBits(W)) < TopAny
///
/// Uses inline 64-bit masks for bitwidths <= 64 to keep join, equality, bitwise
/// operations, and CopyOnWriteMap page copies allocation-free.
class KnownBitsValue final {
public:
  enum class Kind : std::uint8_t { Bottom, Partial, TopAny };

  KnownBitsValue() = default;

  static KnownBitsValue bottom() { return KnownBitsValue{}; }

  static KnownBitsValue topAny() {
    KnownBitsValue V;
    V.K = Kind::TopAny;
    return V;
  }

  static KnownBitsValue unknown(unsigned BitWidth) {
    const unsigned W = BitWidth == 0 ? 1u : BitWidth;
    KnownBitsValue V;
    V.K = Kind::Partial;
    V.Width = W;
    if (W > 64) {
      V.WideBits = std::make_shared<const llvm::KnownBits>(W);
    }
    return V;
  }

  static KnownBitsValue top(unsigned BitWidth) { return unknown(BitWidth); }

  static KnownBitsValue constant(const llvm::APInt &Value) {
    const unsigned W = Value.getBitWidth();
    if (W <= 64) {
      const std::uint64_t Mask = detail::knownBitsWidthMask(W);
      const std::uint64_t Raw = Value.getZExtValue() & Mask;
      KnownBitsValue V;
      V.K = Kind::Partial;
      V.Width = W;
      V.Zero64 = (~Raw) & Mask;
      V.One64 = Raw;
      return V;
    }
    KnownBitsValue V;
    V.K = Kind::Partial;
    V.Width = W;
    V.WideBits =
        std::make_shared<const llvm::KnownBits>(llvm::KnownBits::makeConstant(Value));
    return V;
  }

  static KnownBitsValue constant(unsigned BitWidth, std::uint64_t Value,
                                 bool IsSigned = false) {
    const unsigned W = BitWidth == 0 ? 1u : BitWidth;
    if (W <= 64) {
      if (IsSigned && W < 64 &&
          static_cast<std::int64_t>(Value) < 0) {
        // Negative values sign-extend naturally and mask to W bits.
      }
      const std::uint64_t Mask = detail::knownBitsWidthMask(W);
      const std::uint64_t Raw = Value & Mask;
      KnownBitsValue V;
      V.K = Kind::Partial;
      V.Width = W;
      V.Zero64 = (~Raw) & Mask;
      V.One64 = Raw;
      return V;
    }
    return constant(llvm::APInt(W, Value, IsSigned));
  }

  static KnownBitsValue fromMasks64(unsigned BitWidth, std::uint64_t ZeroMask,
                                    std::uint64_t OneMask) {
    assert(BitWidth >= 1 && BitWidth <= 64);
    const std::uint64_t Mask = detail::knownBitsWidthMask(BitWidth);
    ZeroMask &= Mask;
    OneMask &= Mask;
    const std::uint64_t Conflict = ZeroMask & OneMask;
    if (Conflict != 0) {
      ZeroMask &= ~Conflict;
      OneMask &= ~Conflict;
    }
    KnownBitsValue V;
    V.K = Kind::Partial;
    V.Width = BitWidth;
    V.Zero64 = ZeroMask;
    V.One64 = OneMask;
    return V;
  }

  static KnownBitsValue fromMasks(llvm::APInt ZeroMask, llvm::APInt OneMask) {
    if (ZeroMask.getBitWidth() != OneMask.getBitWidth())
      return topAny();
    const unsigned W = ZeroMask.getBitWidth();
    if (W <= 64)
      return fromMasks64(W, ZeroMask.getZExtValue(), OneMask.getZExtValue());
    const llvm::APInt Conflict = ZeroMask & OneMask;
    if (!Conflict.isZero()) {
      ZeroMask &= ~Conflict;
      OneMask &= ~Conflict;
    }
    KnownBitsValue V;
    V.K = Kind::Partial;
    V.Width = W;
    auto KB = std::make_shared<llvm::KnownBits>(W);
    KB->Zero = std::move(ZeroMask);
    KB->One = std::move(OneMask);
    V.WideBits = std::move(KB);
    return V;
  }

  static KnownBitsValue fromLLVM(const llvm::KnownBits &KB) {
    const unsigned W = KB.getBitWidth();
    if (W <= 64)
      return fromMasks64(W, KB.Zero.getZExtValue(), KB.One.getZExtValue());
    if (KB.hasConflict())
      return fromMasks(KB.Zero, KB.One);
    KnownBitsValue V;
    V.K = Kind::Partial;
    V.Width = W;
    V.WideBits = std::make_shared<const llvm::KnownBits>(KB);
    return V;
  }

  bool isBottom() const noexcept { return K == Kind::Bottom; }
  bool isTopAny() const noexcept { return K == Kind::TopAny; }
  bool isPartial() const noexcept { return K == Kind::Partial; }

  bool isUnknown() const noexcept {
    if (K == Kind::TopAny)
      return true;
    if (K != Kind::Partial)
      return false;
    return Width <= 64 ? (Zero64 == 0 && One64 == 0) : WideBits->isUnknown();
  }

  bool isConstant() const noexcept {
    if (K != Kind::Partial)
      return false;
    return Width <= 64
               ? ((Zero64 | One64) == detail::knownBitsWidthMask(Width))
               : WideBits->isConstant();
  }

  unsigned getBitWidth() const noexcept {
    return K == Kind::Partial ? Width : 0u;
  }

  std::uint64_t zeroMask64() const noexcept {
    assert(K == Kind::Partial && Width <= 64);
    return Zero64;
  }
  std::uint64_t oneMask64() const noexcept {
    assert(K == Kind::Partial && Width <= 64);
    return One64;
  }

  llvm::APInt getConstant() const {
    assert(isConstant() && "KnownBitsValue is not constant");
    if (Width <= 64)
      return llvm::APInt(Width, One64);
    return WideBits->getConstant();
  }

  llvm::APInt zeroMask() const {
    assert(K == Kind::Partial && "zeroMask requires Partial state");
    if (Width <= 64)
      return llvm::APInt(Width, Zero64);
    return WideBits->Zero;
  }

  llvm::APInt oneMask() const {
    assert(K == Kind::Partial && "oneMask requires Partial state");
    if (Width <= 64)
      return llvm::APInt(Width, One64);
    return WideBits->One;
  }

  llvm::KnownBits toLLVM(unsigned ExpectedWidth) const {
    const unsigned W = ExpectedWidth == 0 ? 1u : ExpectedWidth;
    if (K != Kind::Partial || Width != W)
      return llvm::KnownBits(W);
    if (W <= 64) {
      llvm::KnownBits KB(W);
      KB.Zero = llvm::APInt(W, Zero64);
      KB.One = llvm::APInt(W, One64);
      return KB;
    }
    return *WideBits;
  }

  KnownBitsValue normalizedToWidth(unsigned ExpectedWidth) const {
    if (K == Kind::Bottom)
      return *this;
    if (K == Kind::TopAny || Width != ExpectedWidth)
      return unknown(ExpectedWidth);
    return *this;
  }

  bool isZero() const noexcept {
    if (K != Kind::Partial)
      return false;
    return Width <= 64 ? (Zero64 == detail::knownBitsWidthMask(Width))
                       : WideBits->isZero();
  }
  bool isAllOnes() const noexcept {
    if (K != Kind::Partial)
      return false;
    return Width <= 64 ? (One64 == detail::knownBitsWidthMask(Width))
                       : WideBits->isAllOnes();
  }
  bool isNonZero() const noexcept {
    if (K != Kind::Partial)
      return false;
    return Width <= 64 ? (One64 != 0) : WideBits->isNonZero();
  }
  bool isNegative() const noexcept {
    if (K != Kind::Partial)
      return false;
    if (Width <= 64)
      return ((One64 >> (Width - 1)) & 1u) != 0;
    return WideBits->isNegative();
  }
  bool isNonNegative() const noexcept {
    if (K != Kind::Partial)
      return false;
    if (Width <= 64)
      return ((Zero64 >> (Width - 1)) & 1u) != 0;
    return WideBits->isNonNegative();
  }
  bool mayBeZero() const noexcept { return !isBottom() && !isNonZero(); }
  bool mayBeNonZero() const noexcept { return !isBottom() && !isZero(); }

  unsigned countMinTrailingZeros() const noexcept {
    if (K != Kind::Partial)
      return 0u;
    if (Width <= 64) {
      const std::uint64_t Mask = detail::knownBitsWidthMask(Width);
      const std::uint64_t NotZero = (~Zero64) & Mask;
      return NotZero == 0 ? Width : static_cast<unsigned>(__builtin_ctzll(NotZero));
    }
    return WideBits->countMinTrailingZeros();
  }

  unsigned countMinLeadingZeros() const noexcept {
    if (K != Kind::Partial)
      return 0u;
    if (Width <= 64) {
      const std::uint64_t Mask = detail::knownBitsWidthMask(Width);
      const std::uint64_t NotZero = (~Zero64) & Mask;
      if (NotZero == 0)
        return Width;
      return static_cast<unsigned>(__builtin_clzll(NotZero)) - (64u - Width);
    }
    return WideBits->countMinLeadingZeros();
  }

  llvm::APInt getMinUnsignedValue() const {
    assert(K == Kind::Partial);
    return Width <= 64 ? llvm::APInt(Width, One64) : WideBits->getMinValue();
  }
  llvm::APInt getMaxUnsignedValue() const {
    assert(K == Kind::Partial);
    if (Width <= 64)
      return llvm::APInt(Width, (~Zero64) & detail::knownBitsWidthMask(Width));
    return WideBits->getMaxValue();
  }
  llvm::APInt getMinSignedValue() const {
    assert(K == Kind::Partial);
    return toLLVM(Width).getSignedMinValue();
  }
  llvm::APInt getMaxSignedValue() const {
    assert(K == Kind::Partial);
    return toLLVM(Width).getSignedMaxValue();
  }

  /// Semilattice join (least upper bound).
  static KnownBitsValue join(const KnownBitsValue &Lhs,
                             const KnownBitsValue &Rhs) {
    if (Lhs.isBottom())
      return Rhs;
    if (Rhs.isBottom())
      return Lhs;
    if (Lhs.isTopAny() || Rhs.isTopAny() || Lhs.Width != Rhs.Width)
      return topAny();
    if (Lhs.Width <= 64) {
      return fromMasks64(Lhs.Width, Lhs.Zero64 & Rhs.Zero64,
                         Lhs.One64 & Rhs.One64);
    }
    return fromLLVM(llvm::KnownBits::commonBits(*Lhs.WideBits, *Rhs.WideBits));
  }

  /// Greatest lower bound / condition intersection. Returns Bottom on conflict.
  static KnownBitsValue meet(const KnownBitsValue &Lhs,
                             const KnownBitsValue &Rhs) {
    if (Lhs.isBottom() || Rhs.isBottom())
      return bottom();
    if (Lhs.isTopAny())
      return Rhs;
    if (Rhs.isTopAny())
      return Lhs;
    if (Lhs.Width != Rhs.Width)
      return Lhs;
    if (Lhs.Width <= 64) {
      const std::uint64_t Z = Lhs.Zero64 | Rhs.Zero64;
      const std::uint64_t O = Lhs.One64 | Rhs.One64;
      if ((Z & O) != 0)
        return bottom();
      return fromMasks64(Lhs.Width, Z, O);
    }
    llvm::KnownBits Combined(Lhs.Width);
    Combined.Zero = Lhs.WideBits->Zero | Rhs.WideBits->Zero;
    Combined.One = Lhs.WideBits->One | Rhs.WideBits->One;
    if (Combined.hasConflict())
      return bottom();
    return fromLLVM(Combined);
  }

  void mergeIn(const KnownBitsValue &Other) { *this = join(*this, Other); }

  friend bool operator==(const KnownBitsValue &Lhs,
                         const KnownBitsValue &Rhs) {
    if (Lhs.K != Rhs.K)
      return false;
    if (Lhs.K != Kind::Partial)
      return true;
    if (Lhs.Width != Rhs.Width)
      return false;
    if (Lhs.Width <= 64)
      return Lhs.Zero64 == Rhs.Zero64 && Lhs.One64 == Rhs.One64;
    if (Lhs.WideBits == Rhs.WideBits)
      return true;
    return Lhs.WideBits->Zero == Rhs.WideBits->Zero &&
           Lhs.WideBits->One == Rhs.WideBits->One;
  }

  friend bool operator!=(const KnownBitsValue &Lhs,
                         const KnownBitsValue &Rhs) {
    return !(Lhs == Rhs);
  }

  std::string toString() const {
    if (isBottom())
      return "bottom";
    if (isTopAny())
      return "top(*)";
    if (isUnknown())
      return "unknown(i" + std::to_string(Width) + ")";
    if (isConstant()) {
      llvm::SmallString<32> Buf;
      getConstant().toString(Buf, 10, false);
      return "const(i" + std::to_string(Width) + ":" + Buf.str().str() + ")";
    }
    llvm::SmallString<32> ZeroBuf;
    llvm::SmallString<32> OneBuf;
    zeroMask().toString(ZeroBuf, 16, false);
    oneMask().toString(OneBuf, 16, false);
    return "i" + std::to_string(Width) + "(z=0x" + ZeroBuf.str().str() + ",o=0x" +
           OneBuf.str().str() + ")";
  }

private:
  Kind K = Kind::Bottom;
  unsigned Width = 0;
  std::uint64_t Zero64 = 0;
  std::uint64_t One64 = 0;
  std::shared_ptr<const llvm::KnownBits> WideBits;
};

using KnownBitsMap = CopyOnWriteMap<const llvm::Value *, KnownBitsValue>;

/// Edge transfer descriptor carrying source and destination instructions so
/// conditional branches and switches can refine known-bits facts per edge.
struct KnownBitsEdgeTransfer final {
  llvm::Instruction *Src = nullptr;
  llvm::Instruction *Dst = nullptr;

  friend bool operator==(const KnownBitsEdgeTransfer &Lhs,
                         const KnownBitsEdgeTransfer &Rhs) {
    return Lhs.Src == Rhs.Src && Lhs.Dst == Rhs.Dst;
  }
  friend bool operator!=(const KnownBitsEdgeTransfer &Lhs,
                         const KnownBitsEdgeTransfer &Rhs) {
    return !(Lhs == Rhs);
  }
};

/// Lifted sparse map state with explicit reachability so infeasible branch edges
/// propagate Bottom without dropping reachability on 0-argument entries.
class KnownBitsState final {
public:
  using key_type = KnownBitsMap::key_type;
  using mapped_type = KnownBitsMap::mapped_type;
  using value_type = KnownBitsMap::value_type;
  using universe_ptr = KnownBitsMap::universe_ptr;
  using const_iterator = KnownBitsMap::const_iterator;
  static constexpr std::size_t PAGE_SIZE = KnownBitsMap::PAGE_SIZE;

  KnownBitsState() = default;
  explicit KnownBitsState(universe_ptr U, bool Reachable = false)
      : Reachable(Reachable), Map(std::move(U)) {}
  KnownBitsState(bool Reachable, KnownBitsMap Map)
      : Reachable(Reachable),
        Map(Reachable ? std::move(Map) : KnownBitsMap(Map.universe())) {}
  KnownBitsState(std::initializer_list<value_type> Init)
      : Reachable(true), Map(Init) {}

  static universe_ptr makeUniverse() { return KnownBitsMap::makeUniverse(); }
  universe_ptr universe() const { return Map.universe(); }

  bool isReachable() const noexcept { return Reachable; }
  void setReachable(bool R) {
    Reachable = R;
    if (!Reachable) {
      Map = KnownBitsMap(Map.universe());
    }
  }

  const KnownBitsMap &map() const noexcept { return Map; }
  KnownBitsMap &mutableMap() noexcept { return Map; }

  std::size_t internIndex(const key_type &Key) const {
    return Map.internIndex(Key);
  }
  std::size_t findIndex(const key_type &Key) const {
    return Map.findIndex(Key);
  }

  bool empty() const { return Map.empty(); }
  std::size_t size() const { return Map.size(); }
  std::size_t count(const key_type &Key) const { return Map.count(Key); }

  const_iterator begin() const { return Map.begin(); }
  const_iterator end() const { return Map.end(); }
  const_iterator find(const key_type &Key) const { return Map.find(Key); }

  const mapped_type *lookup(const key_type &Key) const {
    return Map.lookup(Key);
  }
  const mapped_type *lookupByIndex(std::size_t Index) const {
    return Map.lookupByIndex(Index);
  }

  template <typename V> void set(const key_type &Key, V &&Val) {
    Reachable = true;
    Map.set(Key, std::forward<V>(Val));
  }
  template <typename V> void setByIndex(std::size_t Index, V &&Val) {
    Reachable = true;
    Map.setByIndex(Index, std::forward<V>(Val));
  }

  void erase(const key_type &Key) { Map.erase(Key); }
  void eraseByIndex(std::size_t Index) { Map.eraseByIndex(Index); }

  KnownBitsMap::value_proxy operator[](const key_type &Key) {
    Reachable = true;
    return Map[Key];
  }

  static KnownBitsState
  filterByMask(const KnownBitsState &In,
               const std::vector<std::uint16_t> &MaskPages) {
    if (!In.Reachable) {
      return KnownBitsState(In.universe(), false);
    }
    return KnownBitsState(true, KnownBitsMap::filterByMask(In.Map, MaskPages));
  }

  void setMatchingPresent(const std::vector<std::uint16_t> &MaskPages,
                          const mapped_type &Val) {
    if (!Reachable)
      return;
    Map.setMatchingPresent(MaskPages, Val);
  }

  void eraseMatchingPresent(const std::vector<std::uint16_t> &MaskPages) {
    if (!Reachable)
      return;
    Map.eraseMatchingPresent(MaskPages);
  }

  friend bool operator==(const KnownBitsState &Lhs, const KnownBitsState &Rhs) {
    if (Lhs.Reachable != Rhs.Reachable)
      return false;
    if (!Lhs.Reachable)
      return true;
    return KnownBitsMap::equalWithDefault(
        Lhs.Map, Rhs.Map, KnownBitsValue::bottom(),
        [](const KnownBitsValue &A, const KnownBitsValue &B) {
          return A == B;
        });
  }

  friend bool operator!=(const KnownBitsState &Lhs, const KnownBitsState &Rhs) {
    return !(Lhs == Rhs);
  }

private:
  bool Reachable = false;
  KnownBitsMap Map;
};

struct KnownBitsDomain final {
  using value_type = KnownBitsState;
  using universe_ptr = typename value_type::universe_ptr;

  KnownBitsDomain() : U(KnownBitsState::makeUniverse()) {}
  explicit KnownBitsDomain(universe_ptr U)
      : U(U ? std::move(U) : KnownBitsState::makeUniverse()) {}

  universe_ptr universe() const { return U; }
  value_type bottom() const { return value_type(U, false); }
  value_type reachable() const { return value_type(U, true); }

  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    if (!Lhs.isReachable())
      return Rhs;
    if (!Rhs.isReachable())
      return Lhs;
    return value_type(
        true, KnownBitsMap::joinWithFn(
                  Lhs.map(), Rhs.map(),
                  [](const KnownBitsValue &A, const KnownBitsValue &B) {
                    return KnownBitsValue::join(A, B);
                  }));
  }

  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    if (Lhs.isReachable() != Rhs.isReachable())
      return false;
    if (!Lhs.isReachable())
      return true;
    return KnownBitsMap::equalWithDefault(
        Lhs.map(), Rhs.map(), KnownBitsValue::bottom(),
        [](const KnownBitsValue &A, const KnownBitsValue &B) {
          return A == B;
        });
  }

private:
  universe_ptr U;
};

} // namespace elimination

namespace std {
template <> struct hash<elimination::KnownBitsEdgeTransfer> {
  std::size_t operator()(const elimination::KnownBitsEdgeTransfer &T) const {
    const auto H = std::hash<llvm::Instruction *>{}(T.Src);
    const auto D = std::hash<llvm::Instruction *>{}(T.Dst);
    return H ^ (D + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2));
  }
};
} // namespace std
