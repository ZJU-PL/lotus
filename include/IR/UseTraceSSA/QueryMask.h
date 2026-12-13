#pragma once

#include <algorithm>
#include <iterator>
#include <variant>
#include <vector>

#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/SmallBitVector.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/MathExtras.h>

namespace lotus {
namespace usetracessa {
namespace detail {

/// Query-local finite mask. Small universes fit inline. Sparse subsets and
/// sparse exceptions to the universe avoid allocating a bitmap per delta or
/// event partition. These complements never change graph ObjectSet semantics.
class AdaptiveMask {
  using Dense = llvm::SmallBitVector;
  using SparseVec = llvm::SmallVector<unsigned, 4>;
  struct Sparse {
    SparseVec values;
    bool inverted = false;
    bool operator==(const Sparse &other) const {
      return inverted == other.inverted && values == other.values;
    }
  };
  std::variant<Dense, Sparse> Bits;
  unsigned Size;
  bool sparse() const { return std::holds_alternative<Sparse>(Bits); }
  const Sparse &list() const { return std::get<Sparse>(Bits); }
  enum class Operation { Intersect, Unite, Subtract };
  static SparseVec combine(const SparseVec &a, const SparseVec &b,
                           Operation operation) {
    SparseVec result;
    if (operation == Operation::Intersect) {
      result.reserve(std::min(a.size(), b.size()));
      std::set_intersection(a.begin(), a.end(), b.begin(), b.end(),
                            std::back_inserter(result));
    } else if (operation == Operation::Unite) {
      result.reserve(a.size() + b.size());
      std::set_union(a.begin(), a.end(), b.begin(), b.end(),
                     std::back_inserter(result));
    } else {
      result.reserve(a.size());
      std::set_difference(a.begin(), a.end(), b.begin(), b.end(),
                          std::back_inserter(result));
    }
    return result;
  }

  static std::size_t unionSize(const SparseVec &a, const SparseVec &b) {
    std::size_t i = 0, j = 0, total = 0;
    const std::size_t na = a.size(), nb = b.size();
    while (i < na && j < nb) {
      if (a[i] == b[j]) {
        ++i;
        ++j;
      } else if (a[i] < b[j]) {
        ++i;
      } else {
        ++j;
      }
      ++total;
    }
    return total + (na - i) + (nb - j);
  }

  static bool sortedContains(const SparseVec &v, unsigned bit) {
    if (v.size() <= 8) {
      for (unsigned x : v) {
        if (x == bit)
          return true;
        if (x > bit)
          return false;
      }
      return false;
    }
    return std::binary_search(v.begin(), v.end(), bit);
  }

public:
  explicit AdaptiveMask(unsigned size, bool all = false)
      : Bits(Dense(size, all)), Size(size) {}
  static AdaptiveMask sparse(unsigned size) {
    AdaptiveMask result(0);
    result.Size = size;
    result.Bits = Sparse{};
    return result;
  }
  static AdaptiveMask sparseFromSorted(unsigned size, SparseVec values,
                                       bool inverted = false) {
    AdaptiveMask result(0);
    result.Size = size;
    result.Bits = Sparse{std::move(values), inverted};
    return result;
  }
  unsigned size() const { return Size; }
  bool empty() const { return Size == 0; }
  unsigned count() const {
    return sparse() ? (list().inverted ? Size - list().values.size()
                                       : list().values.size())
                    : std::get<Dense>(Bits).count();
  }
  bool none() const {
    if (!sparse())
      return std::get<Dense>(Bits).none();
    return list().inverted ? list().values.size() == Size
                           : list().values.empty();
  }
  bool all() const {
    if (!sparse())
      return std::get<Dense>(Bits).all();
    return list().inverted ? list().values.empty()
                           : list().values.size() == Size;
  }
  bool isSmall() const { return !sparse() && std::get<Dense>(Bits).isSmall(); }
  llvm::ArrayRef<uintptr_t> getData(uintptr_t &storage) const {
    return std::get<Dense>(Bits).getData(storage);
  }
  int find_first() const {
    if (!sparse())
      return std::get<Dense>(Bits).find_first();
    if (!list().inverted)
      return list().values.empty() ? -1 : int(list().values.front());
    unsigned bit = 0;
    for (auto excluded : list().values) {
      if (excluded != bit)
        break;
      ++bit;
    }
    return bit == Size ? -1 : int(bit);
  }
  bool test(unsigned bit) const {
    return sparse() ? list().inverted != sortedContains(list().values, bit)
                    : std::get<Dense>(Bits).test(bit);
  }
  void set(unsigned bit) {
    if (!sparse()) {
      std::get<Dense>(Bits).set(bit);
      return;
    }
    auto &data = std::get<Sparse>(Bits);
    auto found = std::lower_bound(data.values.begin(), data.values.end(), bit);
    if (data.inverted) {
      if (found != data.values.end() && *found == bit)
        data.values.erase(found);
    } else if (found == data.values.end() || *found != bit)
      data.values.insert(found, bit);
  }
  AdaptiveMask complemented() const {
    AdaptiveMask result = *this;
    if (result.sparse())
      std::get<Sparse>(result.Bits).inverted = !list().inverted;
    else
      std::get<Dense>(result.Bits).flip();
    return result;
  }
  // Whether this mask has bits outside other, without allocating a difference.
  bool test(const AdaptiveMask &other) const {
    if (!sparse() && !other.sparse())
      return std::get<Dense>(Bits).test(std::get<Dense>(other.Bits));
    if (sparse() && !list().inverted) {
      for (auto bit : list().values)
        if (!other.test(bit))
          return true;
      return false;
    }
    if (sparse() && other.sparse() && list().inverted && other.list().inverted)
      return !std::includes(list().values.begin(), list().values.end(),
                            other.list().values.begin(),
                            other.list().values.end());
    if (!sparse() && other.sparse() && other.list().inverted) {
      const auto &dense = std::get<Dense>(Bits);
      for (auto bit : other.list().values)
        if (dense.test(bit))
          return true;
      return false;
    }
    const unsigned myCount = count();
    const unsigned otherCount = other.count();
    if (myCount > otherCount)
      return true;
    if (sparse() && !other.sparse()) {
      // this is inverted sparse; other is dense.
      // Any zero bit of other not excluded by this means this has a bit outside other.
      const auto &excluded = list().values;
      if (Size - otherCount > excluded.size())
        return true;
      uintptr_t storage;
      auto words = other.getData(storage);
      constexpr unsigned WordBits = sizeof(uintptr_t) * 8;
      std::size_t exIdx = 0;
      const std::size_t exSize = excluded.size();
      for (std::size_t w = 0; w < words.size(); ++w) {
        unsigned base = static_cast<unsigned>(w * WordBits);
        if (base >= Size)
          break;
        uintptr_t zeros = ~words[w];
        unsigned rem = Size - base;
        if (rem < WordBits)
          zeros &= (uintptr_t(1) << rem) - 1;
        while (zeros) {
          unsigned bit = base + llvm::countTrailingZeros(zeros);
          zeros &= zeros - 1;
          while (exIdx < exSize && excluded[exIdx] < bit)
            ++exIdx;
          if (exIdx == exSize || excluded[exIdx] != bit)
            return true;
        }
      }
      return false;
    }
    // !sparse() && other.sparse() && !other.list().inverted:
    // this (dense) is a subset of other iff all myCount 1-bits appear in other.values.
    const auto &dense = std::get<Dense>(Bits);
    unsigned matched = 0;
    for (auto bit : other.list().values)
      if (dense.test(bit))
        ++matched;
    return matched < myCount;
  }
  bool anyCommon(const AdaptiveMask &other) const {
    if (sparse() && !list().inverted) {
      for (auto bit : list().values)
        if (other.test(bit))
          return true;
      return false;
    }
    if (other.sparse() && !other.list().inverted)
      return other.anyCommon(*this);
    if (sparse() && other.sparse())
      return Size > list().values.size() + other.list().values.size() ||
             Size > unionSize(list().values, other.list().values);
    if (sparse()) {
      // this is inverted sparse, other is dense.
      const auto &excluded = list().values;
      if (other.count() > excluded.size())
        return true;
      std::size_t exIdx = 0;
      const std::size_t exSize = excluded.size();
      for (auto bit : std::get<Dense>(other.Bits).set_bits()) {
        while (exIdx < exSize && excluded[exIdx] < bit)
          ++exIdx;
        if (exIdx == exSize || excluded[exIdx] != bit)
          return true;
      }
      return false;
    }
    if (other.sparse())
      return other.anyCommon(*this);
    uintptr_t aStorage, bStorage;
    auto a = getData(aStorage), b = other.getData(bStorage);
    for (std::size_t i = 0; i < a.size(); ++i)
      if (a[i] & b[i])
        return true;
    return false;
  }
  void normalize() {
    const auto limit = Size > 256 ? Size / 128 : 0;
    if (sparse() && list().values.size() > limit) {
      Dense dense(Size, list().inverted);
      if (list().inverted) {
        for (auto bit : list().values)
          dense.reset(bit);
      } else {
        for (auto bit : list().values)
          dense.set(bit);
      }
      Bits = std::move(dense);
    } else if (!sparse() && limit) {
      auto ones = count();
      auto minCount = std::min(ones, Size - ones);
      if (minCount > limit)
        return;
      const auto &dense = std::get<Dense>(Bits);
      bool inverted = ones > Size / 2;
      Sparse result;
      result.inverted = inverted;
      result.values.reserve(minCount);
      if (!inverted) {
        for (auto bit : dense.set_bits())
          result.values.push_back(bit);
      } else {
        uintptr_t storage;
        auto words = dense.getData(storage);
        constexpr unsigned WordBits = sizeof(uintptr_t) * 8;
        for (std::size_t w = 0; w < words.size(); ++w) {
          unsigned base = static_cast<unsigned>(w * WordBits);
          if (base >= Size)
            break;
          uintptr_t zeros = ~words[w];
          unsigned rem = Size - base;
          if (rem < WordBits)
            zeros &= (uintptr_t(1) << rem) - 1;
          while (zeros) {
            result.values.push_back(base + llvm::countTrailingZeros(zeros));
            zeros &= zeros - 1;
          }
        }
      }
      Bits = std::move(result);
    }
  }
  bool operator==(const AdaptiveMask &other) const {
    if (Size != other.Size)
      return false;
    if (sparse() == other.sparse())
      return Bits == other.Bits;
    return count() == other.count() && !test(other);
  }
  AdaptiveMask &operator&=(const AdaptiveMask &other) {
    if (sparse() && other.sparse()) {
      bool a = list().inverted, b = other.list().inverted;
      auto values =
          a && b ? combine(list().values, other.list().values, Operation::Unite)
          : a ? combine(other.list().values, list().values, Operation::Subtract)
          : b ? combine(list().values, other.list().values, Operation::Subtract)
              : combine(list().values, other.list().values,
                        Operation::Intersect);
      Bits = Sparse{std::move(values), a && b};
    } else if (!sparse() && !other.sparse()) {
      std::get<Dense>(Bits) &= std::get<Dense>(other.Bits);
    } else if (!sparse()) {
      // this is dense, other is sparse.
      const auto &data = other.list();
      auto &dense = std::get<Dense>(Bits);
      if (data.inverted) {
        for (auto bit : data.values)
          dense.reset(bit);
      } else {
        Sparse result;
        result.values.reserve(data.values.size());
        for (auto bit : data.values)
          if (dense.test(bit))
            result.values.push_back(bit);
        Bits = std::move(result);
      }
    } else {
      // this is sparse, other is dense.
      const auto &data = list();
      const auto &dense = std::get<Dense>(other.Bits);
      if (data.inverted) {
        Dense result = dense;
        for (auto bit : data.values)
          result.reset(bit);
        Bits = std::move(result);
      } else {
        Sparse result;
        result.values.reserve(data.values.size());
        for (auto bit : data.values)
          if (dense.test(bit))
            result.values.push_back(bit);
        Bits = std::move(result);
      }
    }
    return *this;
  }
  AdaptiveMask &operator|=(const AdaptiveMask &other) {
    if (sparse() && other.sparse()) {
      bool a = list().inverted, b = other.list().inverted;
      auto values =
          a && b ? combine(list().values, other.list().values,
                           Operation::Intersect)
          : a ? combine(list().values, other.list().values, Operation::Subtract)
          : b ? combine(other.list().values, list().values, Operation::Subtract)
              : combine(list().values, other.list().values, Operation::Unite);
      Bits = Sparse{std::move(values), a || b};
    } else if (!sparse() && !other.sparse()) {
      std::get<Dense>(Bits) |= std::get<Dense>(other.Bits);
    } else if (!sparse()) {
      // this is dense, other is sparse.
      const auto &data = other.list();
      auto &dense = std::get<Dense>(Bits);
      if (data.inverted) {
        Sparse result;
        result.inverted = true;
        result.values.reserve(data.values.size());
        for (auto bit : data.values)
          if (!dense.test(bit))
            result.values.push_back(bit);
        Bits = std::move(result);
      } else {
        for (auto bit : data.values)
          dense.set(bit);
      }
    } else {
      // this is sparse, other is dense.
      const auto &data = list();
      const auto &dense = std::get<Dense>(other.Bits);
      if (data.inverted) {
        Sparse result;
        result.inverted = true;
        result.values.reserve(data.values.size());
        for (auto bit : data.values)
          if (!dense.test(bit))
            result.values.push_back(bit);
        Bits = std::move(result);
      } else {
        Dense result = dense;
        for (auto bit : data.values)
          result.set(bit);
        Bits = std::move(result);
      }
    }
    return *this;
  }
  AdaptiveMask &reset(const AdaptiveMask &other) {
    if (sparse() && other.sparse()) {
      bool a = list().inverted, b = other.list().inverted;
      auto values =
          a && b
              ? combine(other.list().values, list().values, Operation::Subtract)
          : a ? combine(list().values, other.list().values, Operation::Unite)
          : b ? combine(list().values, other.list().values,
                        Operation::Intersect)
              : combine(list().values, other.list().values,
                        Operation::Subtract);
      Bits = Sparse{std::move(values), a && !b};
    } else if (!sparse() && !other.sparse()) {
      std::get<Dense>(Bits).reset(std::get<Dense>(other.Bits));
    } else if (sparse()) {
      if (list().inverted) {
        Dense result = std::get<Dense>(other.Bits);
        result.flip();
        for (auto bit : list().values)
          result.reset(bit);
        Bits = std::move(result);
      } else {
        Sparse result;
        result.values.reserve(list().values.size());
        const auto &otherDense = std::get<Dense>(other.Bits);
        for (auto bit : list().values)
          if (!otherDense.test(bit))
            result.values.push_back(bit);
        Bits = std::move(result);
      }
    } else if (other.list().inverted) {
      Sparse result;
      result.values.reserve(other.list().values.size());
      const auto &dense = std::get<Dense>(Bits);
      for (auto bit : other.list().values)
        if (dense.test(bit))
          result.values.push_back(bit);
      Bits = std::move(result);
    } else {
      auto &dense = std::get<Dense>(Bits);
      for (auto bit : other.list().values)
        dense.reset(bit);
    }
    return *this;
  }
  llvm::BitVector bitVector() const {
    llvm::BitVector result(Size, sparse() && list().inverted);
    if (sparse()) {
      if (list().inverted) {
        for (auto bit : list().values)
          result.reset(bit);
      } else {
        for (auto bit : list().values)
          result.set(bit);
      }
    } else if (Size) {
      uintptr_t storage;
      const unsigned numWords32 = (Size + 31) / 32;
      llvm::SmallVector<uint32_t, 16> halves;
      halves.reserve(numWords32 + 1);
      for (auto word : getData(storage)) {
        halves.push_back(static_cast<uint32_t>(word));
        if (sizeof(uintptr_t) == 8)
          halves.push_back(static_cast<uint64_t>(word) >> 32);
      }
      result.setBitsInMask(halves.data(), numWords32);
    }
    return result;
  }
};

} // namespace detail
} // namespace usetracessa
} // namespace lotus
