#pragma once

#include "llvm/ADT/DenseMap.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace elimination {

namespace detail {
template <typename T, typename = void>
struct HasDenseMapInfo : std::false_type {};

template <typename T>
struct HasDenseMapInfo<
    T, std::void_t<decltype(llvm::DenseMapInfo<T>::getEmptyKey()),
                   decltype(llvm::DenseMapInfo<T>::getTombstoneKey()),
                   decltype(llvm::DenseMapInfo<T>::getHashValue(
                       std::declval<const T &>())),
                   decltype(llvm::DenseMapInfo<T>::isEqual(
                       std::declval<const T &>(), std::declval<const T &>()))>>
    : std::true_type {};
} // namespace detail

// A compact set for dataflow facts. Values are interned once in a shared
// universe and facts store a compact inline bitmap with intrusive copy-on-write
// overflow storage. This is intentionally a small container rather than a
// general STL set: APA clients need membership, iteration, insertion, erasure,
// union, and intersection.
template <typename T> class IndexedSet {
public:
  struct Universe {
    using IndexMapT = std::conditional_t<detail::HasDenseMapInfo<T>::value,
                                         llvm::DenseMap<T, std::size_t>,
                                         std::map<T, std::size_t>>;
    IndexMapT Indices;
    std::vector<T> Values;

    std::size_t intern(const T &Value) {
      auto It = Indices.find(Value);
      if (It != Indices.end())
        return It->second;
      const std::size_t Index = Values.size();
      Values.push_back(Value);
      Indices.try_emplace(Value, Index);
      return Index;
    }

    std::size_t find(const T &Value) const {
      auto It = Indices.find(Value);
      return It == Indices.end() ? npos : It->second;
    }

    std::size_t size() const { return Values.size(); }

    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
  };

  using universe_ptr = std::shared_ptr<Universe>;

  class const_iterator {
  public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using pointer = const T *;
    using reference = const T &;

    const_iterator() = default;

    reference operator*() const { return Owner->U->Values[Index]; }
    pointer operator->() const { return &Owner->U->Values[Index]; }

    const_iterator &operator++() {
      ++Index;
      advance();
      return *this;
    }

    const_iterator operator++(int) {
      auto Copy = *this;
      ++*this;
      return Copy;
    }

    friend bool operator==(const const_iterator &Lhs,
                           const const_iterator &Rhs) {
      return Lhs.Owner == Rhs.Owner && Lhs.Index == Rhs.Index;
    }

    friend bool operator!=(const const_iterator &Lhs,
                           const const_iterator &Rhs) {
      return !(Lhs == Rhs);
    }

  private:
    friend class IndexedSet;

    const_iterator(const IndexedSet *Owner, std::size_t Index)
        : Owner(Owner), Index(Index) {
      advance();
    }

    void advance() {
      if (!Owner)
        return;
      const std::size_t EndIndex = Owner->U->Values.size();
      const std::size_t Limit =
          std::min(EndIndex, static_cast<std::size_t>(Owner->NumWords) *
                                 kBitsPerWord);
      if (Index >= Limit) {
        Index = EndIndex;
        return;
      }
      const std::uint64_t *W = Owner->readWords();
      std::size_t WordIdx = Index / kBitsPerWord;
      std::uint64_t Word =
          W[WordIdx] & (~std::uint64_t{0} << (Index % kBitsPerWord));
      while (Word == 0) {
        ++WordIdx;
        if (WordIdx >= Owner->NumWords) {
          Index = EndIndex;
          return;
        }
        Word = W[WordIdx];
      }
      Index = WordIdx * kBitsPerWord +
              static_cast<std::size_t>(__builtin_ctzll(Word));
      if (Index >= Limit)
        Index = EndIndex;
    }

    const IndexedSet *Owner = nullptr;
    std::size_t Index = 0;
  };

  IndexedSet() : IndexedSet(std::make_shared<Universe>()) {}

  explicit IndexedSet(universe_ptr U)
      : U(U ? std::move(U) : std::make_shared<Universe>()) {}

  IndexedSet(std::initializer_list<T> Values) : IndexedSet() {
    insert(Values.begin(), Values.end());
  }

  IndexedSet(const IndexedSet &Other)
      : U(Other.U), NumWords(Other.NumWords), IsHeap(Other.IsHeap) {
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Data.Heap->RefCount.fetch_add(1, std::memory_order_relaxed);
    } else {
      for (std::uint32_t I = 0; I < NumWords; ++I)
        Data.Inline[I] = Other.Data.Inline[I];
    }
  }

  IndexedSet(IndexedSet &&Other) noexcept
      : U(std::move(Other.U)), NumWords(Other.NumWords), IsHeap(Other.IsHeap) {
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Other.IsHeap = false;
      Other.NumWords = 0;
    } else {
      for (std::uint32_t I = 0; I < NumWords; ++I)
        Data.Inline[I] = Other.Data.Inline[I];
      Other.NumWords = 0;
    }
  }

  IndexedSet &operator=(const IndexedSet &Other) {
    if (this == &Other)
      return *this;
    if (IsHeap)
      releaseHeap();
    U = Other.U;
    NumWords = Other.NumWords;
    IsHeap = Other.IsHeap;
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Data.Heap->RefCount.fetch_add(1, std::memory_order_relaxed);
    } else {
      for (std::uint32_t I = 0; I < NumWords; ++I)
        Data.Inline[I] = Other.Data.Inline[I];
    }
    return *this;
  }

  IndexedSet &operator=(IndexedSet &&Other) noexcept {
    if (this == &Other)
      return *this;
    if (IsHeap)
      releaseHeap();
    U = std::move(Other.U);
    NumWords = Other.NumWords;
    IsHeap = Other.IsHeap;
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Other.IsHeap = false;
      Other.NumWords = 0;
    } else {
      for (std::uint32_t I = 0; I < NumWords; ++I)
        Data.Inline[I] = Other.Data.Inline[I];
      Other.NumWords = 0;
    }
    return *this;
  }

  ~IndexedSet() {
    if (IsHeap)
      releaseHeap();
  }

  static universe_ptr makeUniverse() { return std::make_shared<Universe>(); }

  static universe_ptr makeUniverse(const std::vector<T> &Values) {
    auto U = makeUniverse();
    for (const auto &Value : Values)
      U->intern(Value);
    return U;
  }

  static IndexedSet full(universe_ptr U) {
    IndexedSet Result(std::move(U));
    const std::size_t TotalBits = Result.U->Values.size();
    const std::uint32_t Required =
        static_cast<std::uint32_t>((TotalBits + kBitsPerWord - 1) / kBitsPerWord);
    if (Required == 0)
      return Result;
    Result.ensureWordsExact(Required);
    std::uint64_t *W = Result.writeWords();
    std::fill(W, W + Required, ~std::uint64_t{0});
    Result.clearUnusedBits();
    Result.trim();
    return Result;
  }

  universe_ptr universe() const { return U; }

  bool empty() const { return NumWords == 0; }

  std::size_t size() const {
    const std::uint64_t *W = readWords();
    std::size_t Count = 0;
    for (std::uint32_t I = 0; I < NumWords; ++I)
      Count += static_cast<std::size_t>(__builtin_popcountll(W[I]));
    return Count;
  }

  std::size_t internIndex(const T &Value) { return U->intern(Value); }
  std::size_t findIndex(const T &Value) const { return U->find(Value); }

  bool testIndex(std::size_t Index) const {
    const std::size_t Word = wordIndex(Index);
    return Word < NumWords && (readWords()[Word] & bitMask(Index)) != 0;
  }

  void setIndex(std::size_t Index) {
    if (testIndex(Index))
      return;
    const std::uint32_t Word = static_cast<std::uint32_t>(wordIndex(Index));
    ensureWordsGeometric(Word + 1);
    writeWords()[Word] |= bitMask(Index);
  }

  void resetIndex(std::size_t Index) {
    if (!testIndex(Index))
      return;
    const std::uint32_t Word = static_cast<std::uint32_t>(wordIndex(Index));
    detachForWrite(NumWords, NumWords);
    writeWords()[Word] &= ~bitMask(Index);
    trim();
  }

  std::size_t count(const T &Value) const {
    const auto Index = U->find(Value);
    return Index != Universe::npos && testIndex(Index) ? 1u : 0u;
  }

  const_iterator find(const T &Value) const {
    const auto Index = U->find(Value);
    return Index != Universe::npos && testIndex(Index)
               ? const_iterator(this, Index)
               : end();
  }

  std::pair<const_iterator, bool> insert(const T &Value) {
    const auto Index = U->intern(Value);
    if (testIndex(Index))
      return {const_iterator(this, Index), false};
    const std::uint32_t Word = static_cast<std::uint32_t>(wordIndex(Index));
    ensureWordsGeometric(Word + 1);
    writeWords()[Word] |= bitMask(Index);
    return {const_iterator(this, Index), true};
  }

  template <typename It> void insert(It Begin, It End) {
    for (; Begin != End; ++Begin)
      insert(*Begin);
  }

  std::size_t erase(const T &Value) {
    const auto Index = U->find(Value);
    if (Index == Universe::npos || !testIndex(Index))
      return 0;
    detachForWrite(NumWords, NumWords);
    writeWords()[wordIndex(Index)] &= ~bitMask(Index);
    trim();
    return 1;
  }

  const_iterator erase(const_iterator It) {
    if (It == end())
      return It;
    const auto Index = It.Index;
    if (testIndex(Index)) {
      detachForWrite(NumWords, NumWords);
      writeWords()[wordIndex(Index)] &= ~bitMask(Index);
      trim();
    }
    return const_iterator(this, Index + 1);
  }

  void clear() {
    if (IsHeap)
      releaseHeap();
    NumWords = 0;
  }

  const_iterator begin() const { return const_iterator(this, 0); }
  const_iterator end() const { return const_iterator(this, U->Values.size()); }
  const_iterator begin() { return const_iterator(this, 0); }
  const_iterator end() { return const_iterator(this, U->Values.size()); }

  bool isSubsetOf(const IndexedSet &Other) const {
    if (U == Other.U)
      return isSubsetOfSameUniverse(Other);
    if (NumWords == 0)
      return true;
    for (const auto &Value : *this) {
      if (Other.count(Value) == 0)
        return false;
    }
    return true;
  }

  void unionWith(const IndexedSet &Other) {
    if (Other.NumWords == 0)
      return;
    if (NumWords == 0) {
      *this = Other;
      return;
    }
    if (U != Other.U) {
      insert(Other.begin(), Other.end());
      return;
    }
    if (IsHeap && Other.IsHeap && Data.Heap == Other.Data.Heap)
      return;
    if (Other.isSubsetOfSameUniverse(*this))
      return;
    const std::uint32_t Size = std::max(NumWords, Other.NumWords);
    ensureWordsExact(Size);
    std::uint64_t *W = writeWords();
    const std::uint64_t *OW = Other.readWords();
    for (std::uint32_t I = 0; I < Other.NumWords; ++I)
      W[I] |= OW[I];
  }

  void unionWithFiltered(const IndexedSet &Other, const IndexedSet &Mask) {
    if (Other.NumWords == 0 || Mask.NumWords == 0)
      return;
    if (U != Other.U || U != Mask.U) {
      for (const auto &V : Other) {
        if (Mask.count(V) != 0)
          insert(V);
      }
      return;
    }
    const std::uint32_t Common = std::min(Other.NumWords, Mask.NumWords);
    const std::uint64_t *OW = Other.readWords();
    const std::uint64_t *MW = Mask.readWords();
    const std::uint64_t *SW = readWords();
    std::uint32_t LastNeeded = 0;
    for (std::uint32_t I = 0; I < Common; ++I) {
      const std::uint64_t Bits = OW[I] & MW[I];
      const std::uint64_t Cur = I < NumWords ? SW[I] : 0;
      if ((Bits & ~Cur) != 0)
        LastNeeded = I + 1;
    }
    if (LastNeeded == 0)
      return;
    ensureWordsExact(std::max(NumWords, LastNeeded));
    std::uint64_t *W = writeWords();
    for (std::uint32_t I = 0; I < LastNeeded; ++I)
      W[I] |= (OW[I] & MW[I]);
  }

  void intersectWith(const IndexedSet &Other) {
    if (NumWords == 0)
      return;
    if (Other.NumWords == 0) {
      clear();
      return;
    }
    if (U != Other.U) {
      for (auto It = begin(); It != end();) {
        if (!Other.count(*It))
          It = erase(It);
        else
          ++It;
      }
      return;
    }
    if (IsHeap && Other.IsHeap && Data.Heap == Other.Data.Heap)
      return;
    if (isSubsetOfSameUniverse(Other))
      return;
    if (Other.isSubsetOfSameUniverse(*this)) {
      *this = Other;
      return;
    }
    const std::uint32_t Common = std::min(NumWords, Other.NumWords);
    const std::uint64_t *OW = Other.readWords();
    if (!IsHeap ||
        (Data.Heap->RefCount.load(std::memory_order_acquire) == 1)) {
      std::uint64_t *W = writeWords();
      for (std::uint32_t I = 0; I < Common; ++I)
        W[I] &= OW[I];
      NumWords = Common;
      trim();
    } else {
      IndexedSet Out(U);
      Out.allocateForResult(Common);
      const std::uint64_t *SW = readWords();
      std::uint64_t *DW = Out.writeWords();
      for (std::uint32_t I = 0; I < Common; ++I)
        DW[I] = SW[I] & OW[I];
      Out.trim();
      *this = std::move(Out);
    }
  }

  void subtract(const IndexedSet &Other) {
    if (NumWords == 0 || Other.NumWords == 0)
      return;
    if (U != Other.U) {
      if (NumWords < Other.NumWords) {
        for (auto It = begin(); It != end();) {
          if (Other.count(*It) != 0)
            It = erase(It);
          else
            ++It;
        }
      } else {
        for (const auto &Value : Other)
          erase(Value);
      }
      return;
    }
    const std::uint32_t Common = std::min(NumWords, Other.NumWords);
    const std::uint64_t *SW = readWords();
    const std::uint64_t *OW = Other.readWords();
    bool Overlaps = false;
    for (std::uint32_t I = 0; I < Common; ++I) {
      if ((SW[I] & OW[I]) != 0) {
        Overlaps = true;
        break;
      }
    }
    if (!Overlaps)
      return;
    detachForWrite(NumWords, NumWords);
    std::uint64_t *W = writeWords();
    for (std::uint32_t I = 0; I < Common; ++I)
      W[I] &= ~OW[I];
    trim();
  }

  static IndexedSet applyGenKill(const IndexedSet &In, const IndexedSet &Kill,
                                 const IndexedSet &Gen) {
    if (In.NumWords == 0)
      return Gen;
    if (Kill.NumWords == 0 && Gen.NumWords == 0)
      return In;
    if ((Kill.NumWords != 0 && In.U != Kill.U) ||
        (Gen.NumWords != 0 && In.U != Gen.U)) {
      IndexedSet Out = In;
      Out.subtract(Kill);
      Out.unionWith(Gen);
      return Out;
    }
    const std::uint32_t MaxWords = std::max(In.NumWords, Gen.NumWords);
    if (MaxWords == 0)
      return In;
    const std::uint64_t *InW = In.readWords();
    const std::uint64_t *KillW = Kill.readWords();
    const std::uint64_t *GenW = Gen.readWords();

    std::uint32_t FirstDiff = MaxWords;
    for (std::uint32_t I = 0; I < MaxWords; ++I) {
      const std::uint64_t IW = I < In.NumWords ? InW[I] : 0;
      const std::uint64_t KW = I < Kill.NumWords ? KillW[I] : 0;
      const std::uint64_t GW = I < Gen.NumWords ? GenW[I] : 0;
      if (((IW & ~KW) | GW) != IW) {
        FirstDiff = I;
        break;
      }
    }
    if (FirstDiff == MaxWords)
      return In;

    IndexedSet Out(In.U);
    Out.allocateForResult(MaxWords);
    std::uint64_t *OutW = Out.writeWords();
    for (std::uint32_t I = 0; I < FirstDiff; ++I)
      OutW[I] = I < In.NumWords ? InW[I] : 0;
    for (std::uint32_t I = FirstDiff; I < MaxWords; ++I) {
      const std::uint64_t IW = I < In.NumWords ? InW[I] : 0;
      const std::uint64_t KW = I < Kill.NumWords ? KillW[I] : 0;
      const std::uint64_t GW = I < Gen.NumWords ? GenW[I] : 0;
      OutW[I] = (IW & ~KW) | GW;
    }
    Out.trim();
    return Out;
  }

  static IndexedSet filter(const IndexedSet &In, const IndexedSet &Mask) {
    if (In.NumWords == 0 || Mask.NumWords == 0)
      return IndexedSet(In.U);
    if (In.U != Mask.U) {
      IndexedSet Out(In.U);
      for (const auto &V : In) {
        if (Mask.count(V) != 0)
          Out.insert(V);
      }
      return Out;
    }
    if (In.isSubsetOfSameUniverse(Mask))
      return In;
    const std::uint32_t Common = std::min(In.NumWords, Mask.NumWords);
    IndexedSet Out(In.U);
    Out.allocateForResult(Common);
    const std::uint64_t *InW = In.readWords();
    const std::uint64_t *MaskW = Mask.readWords();
    std::uint64_t *OutW = Out.writeWords();
    for (std::uint32_t I = 0; I < Common; ++I)
      OutW[I] = InW[I] & MaskW[I];
    Out.trim();
    return Out;
  }

  static IndexedSet joinUnion(const IndexedSet &Lhs, const IndexedSet &Rhs) {
    if (Lhs.NumWords == 0)
      return Rhs;
    if (Rhs.NumWords == 0)
      return Lhs;
    if (Lhs.U != Rhs.U) {
      IndexedSet Out = Lhs;
      Out.unionWith(Rhs);
      return Out;
    }
    if (Lhs.IsHeap && Rhs.IsHeap && Lhs.Data.Heap == Rhs.Data.Heap)
      return Lhs;
    if (Lhs.isSubsetOfSameUniverse(Rhs))
      return Rhs;
    if (Rhs.isSubsetOfSameUniverse(Lhs))
      return Lhs;
    const std::uint32_t MaxWords = std::max(Lhs.NumWords, Rhs.NumWords);
    IndexedSet Out(Lhs.U);
    Out.allocateForResult(MaxWords);
    const std::uint64_t *LW = Lhs.readWords();
    const std::uint64_t *RW = Rhs.readWords();
    std::uint64_t *OW = Out.writeWords();
    const std::uint32_t Common = std::min(Lhs.NumWords, Rhs.NumWords);
    for (std::uint32_t I = 0; I < Common; ++I)
      OW[I] = LW[I] | RW[I];
    for (std::uint32_t I = Common; I < Lhs.NumWords; ++I)
      OW[I] = LW[I];
    for (std::uint32_t I = Common; I < Rhs.NumWords; ++I)
      OW[I] = RW[I];
    return Out;
  }

  static IndexedSet joinIntersection(const IndexedSet &Lhs,
                                     const IndexedSet &Rhs) {
    if (Lhs.NumWords == 0)
      return IndexedSet(Rhs.U);
    if (Rhs.NumWords == 0)
      return IndexedSet(Lhs.U);
    if (Lhs.U != Rhs.U) {
      IndexedSet Out = Lhs;
      Out.intersectWith(Rhs);
      return Out;
    }
    if (Lhs.IsHeap && Rhs.IsHeap && Lhs.Data.Heap == Rhs.Data.Heap)
      return Lhs;
    if (Lhs.isSubsetOfSameUniverse(Rhs))
      return Lhs;
    if (Rhs.isSubsetOfSameUniverse(Lhs))
      return Rhs;
    const std::uint32_t Common = std::min(Lhs.NumWords, Rhs.NumWords);
    IndexedSet Out(Lhs.U);
    Out.allocateForResult(Common);
    const std::uint64_t *LW = Lhs.readWords();
    const std::uint64_t *RW = Rhs.readWords();
    std::uint64_t *OW = Out.writeWords();
    for (std::uint32_t I = 0; I < Common; ++I)
      OW[I] = LW[I] & RW[I];
    Out.trim();
    return Out;
  }

  friend bool operator==(const IndexedSet &Lhs, const IndexedSet &Rhs) {
    if (Lhs.NumWords == 0 || Rhs.NumWords == 0)
      return Lhs.NumWords == Rhs.NumWords;
    if (Lhs.U != Rhs.U) {
      if (Lhs.size() != Rhs.size())
        return false;
      for (const auto &Value : Lhs)
        if (!Rhs.count(Value))
          return false;
      return true;
    }
    if (Lhs.NumWords != Rhs.NumWords)
      return false;
    if (Lhs.NumWords == 0)
      return true;
    if (Lhs.IsHeap && Rhs.IsHeap && Lhs.Data.Heap == Rhs.Data.Heap)
      return true;
    return std::memcmp(Lhs.readWords(), Rhs.readWords(),
                       static_cast<std::size_t>(Lhs.NumWords) *
                           sizeof(std::uint64_t)) == 0;
  }

  friend bool operator!=(const IndexedSet &Lhs, const IndexedSet &Rhs) {
    return !(Lhs == Rhs);
  }

private:
  static constexpr std::size_t kBitsPerWord = 64;
  static constexpr std::uint32_t kInlineWords = 4;

  struct alignas(std::uint64_t) WordBlock {
    std::atomic<std::uint32_t> RefCount{1};
    std::uint32_t Capacity = 0;

    std::uint64_t *words() noexcept {
      return reinterpret_cast<std::uint64_t *>(this + 1);
    }
    const std::uint64_t *words() const noexcept {
      return reinterpret_cast<const std::uint64_t *>(this + 1);
    }
  };

  static WordBlock *allocBlock(std::uint32_t Cap) {
    void *Mem = ::operator new(sizeof(WordBlock) +
                               static_cast<std::size_t>(Cap) *
                                   sizeof(std::uint64_t));
    auto *B = new (Mem) WordBlock();
    B->Capacity = Cap;
    return B;
  }

  static void freeBlock(WordBlock *B) noexcept {
    if (B != nullptr) {
      B->~WordBlock();
      ::operator delete(B);
    }
  }

  void releaseHeap() noexcept {
    WordBlock *B = Data.Heap;
    IsHeap = false;
    if (B->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
      freeBlock(B);
  }

  const std::uint64_t *readWords() const noexcept {
    return IsHeap ? Data.Heap->words() : Data.Inline;
  }

  std::uint64_t *writeWords() noexcept {
    return IsHeap ? Data.Heap->words() : Data.Inline;
  }

  static std::size_t wordIndex(std::size_t Index) {
    return Index / kBitsPerWord;
  }
  static std::uint64_t bitMask(std::size_t Index) {
    return std::uint64_t{1} << (Index % kBitsPerWord);
  }

  bool isSubsetOfSameUniverse(const IndexedSet &Other) const noexcept {
    if (NumWords > Other.NumWords)
      return false;
    const std::uint64_t *SW = readWords();
    const std::uint64_t *OW = Other.readWords();
    for (std::uint32_t I = 0; I < NumWords; ++I) {
      if ((SW[I] & ~OW[I]) != 0)
        return false;
    }
    return true;
  }

  void allocateForResult(std::uint32_t WordsNeeded) {
    NumWords = WordsNeeded;
    if (WordsNeeded <= kInlineWords) {
      IsHeap = false;
    } else {
      Data.Heap = allocBlock(WordsNeeded);
      IsHeap = true;
    }
  }

  void detachForWrite(std::uint32_t TargetWords, std::uint32_t TargetCap) {
    const std::uint32_t CopyCount = std::min(NumWords, TargetWords);
    if (TargetCap <= kInlineWords) {
      if (IsHeap) {
        WordBlock *Old = Data.Heap;
        const std::uint64_t *OldW = Old->words();
        for (std::uint32_t I = 0; I < CopyCount; ++I)
          Data.Inline[I] = OldW[I];
        IsHeap = false;
        if (Old->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
          freeBlock(Old);
      }
      for (std::uint32_t I = CopyCount; I < TargetWords; ++I)
        Data.Inline[I] = 0;
      NumWords = TargetWords;
      return;
    }

    if (IsHeap && Data.Heap->RefCount.load(std::memory_order_acquire) == 1 &&
        Data.Heap->Capacity >= TargetWords) {
      std::uint64_t *W = Data.Heap->words();
      for (std::uint32_t I = CopyCount; I < TargetWords; ++I)
        W[I] = 0;
      NumWords = TargetWords;
      return;
    }

    WordBlock *NewB = allocBlock(TargetCap);
    std::uint64_t *NewW = NewB->words();
    const std::uint64_t *OldW = readWords();
    for (std::uint32_t I = 0; I < CopyCount; ++I)
      NewW[I] = OldW[I];
    for (std::uint32_t I = CopyCount; I < TargetWords; ++I)
      NewW[I] = 0;
    if (IsHeap)
      releaseHeap();
    Data.Heap = NewB;
    IsHeap = true;
    NumWords = TargetWords;
  }

  void ensureWordsExact(std::uint32_t Required) {
    if (Required <= NumWords &&
        (!IsHeap || Data.Heap->RefCount.load(std::memory_order_acquire) == 1)) {
      return;
    }
    const std::uint32_t Target = std::max(NumWords, Required);
    detachForWrite(Target, Target);
  }

  void ensureWordsGeometric(std::uint32_t Required) {
    if (Required <= NumWords &&
        (!IsHeap || Data.Heap->RefCount.load(std::memory_order_acquire) == 1)) {
      return;
    }
    const std::uint32_t Target = std::max(NumWords, Required);
    std::uint32_t Cap = Target;
    if (Cap > kInlineWords) {
      const std::uint32_t CurCap = IsHeap ? Data.Heap->Capacity : kInlineWords;
      if (Target > CurCap)
        Cap = std::max(Target, CurCap * 2);
      else
        Cap = CurCap;
    }
    detachForWrite(Target, Cap);
  }

  void trim() noexcept {
    const std::uint64_t *W = readWords();
    while (NumWords > 0 && W[NumWords - 1] == 0)
      --NumWords;
    if (NumWords == 0) {
      if (IsHeap)
        releaseHeap();
      return;
    }
    if (IsHeap && NumWords <= kInlineWords) {
      WordBlock *Old = Data.Heap;
      const std::uint64_t *OldW = Old->words();
      for (std::uint32_t I = 0; I < NumWords; ++I)
        Data.Inline[I] = OldW[I];
      IsHeap = false;
      if (Old->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        freeBlock(Old);
    }
  }

  void clearUnusedBits() {
    if (NumWords == 0)
      return;
    const auto Used = U->Values.size() % kBitsPerWord;
    if (Used != 0)
      writeWords()[NumWords - 1] &= (std::uint64_t{1} << Used) - 1;
  }

  universe_ptr U;
  std::uint32_t NumWords = 0;
  bool IsHeap = false;
  union Storage {
    std::uint64_t Inline[kInlineWords];
    WordBlock *Heap;
    Storage() : Inline{} {}
  } Data;
};

template <typename T> class IndexedUnionDomain {
public:
  using value_type = IndexedSet<T>;

  IndexedUnionDomain() : U(value_type::makeUniverse()) {}
  explicit IndexedUnionDomain(typename value_type::universe_ptr U)
      : U(std::move(U)) {}

  value_type bottom() const { return value_type(U); }
  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    return value_type::joinUnion(Lhs, Rhs);
  }
  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    return Lhs == Rhs;
  }

  typename value_type::universe_ptr universe() const { return U; }

private:
  typename value_type::universe_ptr U;
};

template <typename T> class IndexedIntersectionDomain {
public:
  using value_type = IndexedSet<T>;

  IndexedIntersectionDomain() : U(value_type::makeUniverse()) {}
  explicit IndexedIntersectionDomain(typename value_type::universe_ptr U)
      : U(std::move(U)) {}
  explicit IndexedIntersectionDomain(const value_type &Universe)
      : U(Universe.universe()) {}

  void setUniverse(const value_type &Universe) { U = Universe.universe(); }

  value_type bottom() const { return value_type::full(U); }
  value_type empty() const { return value_type(U); }
  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    return value_type::joinIntersection(Lhs, Rhs);
  }
  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    return Lhs == Rhs;
  }

  typename value_type::universe_ptr universe() const { return U; }

private:
  typename value_type::universe_ptr U;
};

} // namespace elimination
