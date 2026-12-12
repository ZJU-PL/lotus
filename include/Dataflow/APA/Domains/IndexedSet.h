#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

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
// universe and facts store either an inline bitmap for chunk 0 (indices < 256)
// or sorted sparse 256-bit chunks in an intrusive copy-on-write heap block.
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
      if (Owner->empty() || Index >= EndIndex) {
        Index = EndIndex;
        return;
      }
      if (!Owner->IsHeap) {
        const std::size_t Limit =
            std::min(EndIndex, static_cast<std::size_t>(Owner->InlineWords) *
                                   kBitsPerWord);
        if (Index >= Limit) {
          Index = EndIndex;
          return;
        }
        std::size_t WordIdx = Index / kBitsPerWord;
        std::uint64_t Word = Owner->Data.Inline[WordIdx] &
                             (~std::uint64_t{0} << (Index % kBitsPerWord));
        while (Word == 0) {
          ++WordIdx;
          if (WordIdx >= Owner->InlineWords) {
            Index = EndIndex;
            return;
          }
          Word = Owner->Data.Inline[WordIdx];
        }
        Index = WordIdx * kBitsPerWord +
                static_cast<std::size_t>(__builtin_ctzll(Word));
        if (Index >= Limit)
          Index = EndIndex;
        return;
      }

      const WordBlock *B = Owner->Data.Heap;
      const WordChunk *Chunks = B->chunks();
      const std::uint32_t NumChunks = B->NumChunks;
      const std::size_t MaxChunkLimit =
          (static_cast<std::size_t>(Chunks[NumChunks - 1].ChunkIdx) + 1) *
          kBitsPerChunk;
      const std::size_t Limit = std::min(EndIndex, MaxChunkLimit);
      if (Index >= Limit) {
        Index = EndIndex;
        return;
      }

      const std::uint32_t TargetChunk =
          static_cast<std::uint32_t>(Index / kBitsPerChunk);
      if (ChunkPos >= NumChunks ||
          (ChunkPos > 0 && Chunks[ChunkPos - 1].ChunkIdx >= TargetChunk)) {
        ChunkPos = 0;
      }
      if (Chunks[ChunkPos].ChunkIdx < TargetChunk) {
        ChunkPos =
            advanceChunkPos(Chunks, NumChunks, ChunkPos + 1, TargetChunk);
      }
      if (ChunkPos >= NumChunks) {
        Index = EndIndex;
        return;
      }

      std::uint32_t WordInChunk = 0;
      std::uint64_t Word = 0;
      if (Chunks[ChunkPos].ChunkIdx == TargetChunk) {
        WordInChunk = static_cast<std::uint32_t>(
            (Index % kBitsPerChunk) / kBitsPerWord);
        Word = Chunks[ChunkPos].Words[WordInChunk] &
               (~std::uint64_t{0} << (Index % kBitsPerWord));
      } else {
        WordInChunk = 0;
        Word = Chunks[ChunkPos].Words[0];
      }

      while (Word == 0) {
        ++WordInChunk;
        if (WordInChunk >= kChunkWords) {
          ++ChunkPos;
          if (ChunkPos >= NumChunks) {
            Index = EndIndex;
            return;
          }
          WordInChunk = 0;
        }
        Word = Chunks[ChunkPos].Words[WordInChunk];
      }

      Index = static_cast<std::size_t>(Chunks[ChunkPos].ChunkIdx) *
                  kBitsPerChunk +
              static_cast<std::size_t>(WordInChunk) * kBitsPerWord +
              static_cast<std::size_t>(__builtin_ctzll(Word));
      if (Index >= Limit)
        Index = EndIndex;
    }

    const IndexedSet *Owner = nullptr;
    std::size_t Index = 0;
    std::uint32_t ChunkPos = 0;
  };

  IndexedSet() : IndexedSet(std::make_shared<Universe>()) {}

  explicit IndexedSet(universe_ptr U)
      : U(U ? std::move(U) : std::make_shared<Universe>()) {}

  IndexedSet(std::initializer_list<T> Values) : IndexedSet() {
    insert(Values.begin(), Values.end());
  }

  IndexedSet(const IndexedSet &Other)
      : U(Other.U), InlineWords(Other.InlineWords), IsHeap(Other.IsHeap) {
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Data.Heap->RefCount.fetch_add(1, std::memory_order_relaxed);
    } else {
      for (std::uint32_t I = 0; I < InlineWords; ++I)
        Data.Inline[I] = Other.Data.Inline[I];
    }
  }

  IndexedSet(IndexedSet &&Other) noexcept
      : U(std::move(Other.U)), InlineWords(Other.InlineWords),
        IsHeap(Other.IsHeap) {
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Other.IsHeap = false;
      Other.InlineWords = 0;
    } else {
      for (std::uint32_t I = 0; I < InlineWords; ++I)
        Data.Inline[I] = Other.Data.Inline[I];
      Other.InlineWords = 0;
    }
  }

  IndexedSet &operator=(const IndexedSet &Other) {
    if (this == &Other)
      return *this;
    if (IsHeap)
      releaseHeap();
    U = Other.U;
    InlineWords = Other.InlineWords;
    IsHeap = Other.IsHeap;
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Data.Heap->RefCount.fetch_add(1, std::memory_order_relaxed);
    } else {
      for (std::uint32_t I = 0; I < InlineWords; ++I)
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
    InlineWords = Other.InlineWords;
    IsHeap = Other.IsHeap;
    if (IsHeap) {
      Data.Heap = Other.Data.Heap;
      Other.IsHeap = false;
      Other.InlineWords = 0;
    } else {
      for (std::uint32_t I = 0; I < InlineWords; ++I)
        Data.Inline[I] = Other.Data.Inline[I];
      Other.InlineWords = 0;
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
    if (TotalBits == 0)
      return Result;
    const std::uint32_t TotalWords = static_cast<std::uint32_t>(
        (TotalBits + kBitsPerWord - 1) / kBitsPerWord);
    const std::uint32_t NumChunks =
        (TotalWords + kChunkWords - 1) / kChunkWords;
    const auto Used = TotalBits % kBitsPerWord;
    const std::uint64_t LastWordMask =
        Used != 0 ? (std::uint64_t{1} << Used) - 1 : ~std::uint64_t{0};

    if (NumChunks == 1) {
      Result.IsHeap = false;
      Result.InlineWords = TotalWords;
      for (std::uint32_t I = 0; I + 1 < TotalWords; ++I)
        Result.Data.Inline[I] = ~std::uint64_t{0};
      Result.Data.Inline[TotalWords - 1] = LastWordMask;
      return Result;
    }

    WordBlock *B = allocBlock(NumChunks);
    WordChunk *Dst = B->chunks();
    std::uint64_t H = 0;
    for (std::uint32_t C = 0; C + 1 < NumChunks; ++C) {
      Dst[C].ChunkIdx = C;
      Dst[C].Reserved = 0;
      Dst[C].Words[0] = ~std::uint64_t{0};
      Dst[C].Words[1] = ~std::uint64_t{0};
      Dst[C].Words[2] = ~std::uint64_t{0};
      Dst[C].Words[3] = ~std::uint64_t{0};
      H ^= chunkHash(Dst[C]);
    }
    const std::uint32_t LastWords =
        TotalWords - (NumChunks - 1) * kChunkWords;
    WordChunk &Last = Dst[NumChunks - 1];
    Last = WordChunk{};
    Last.ChunkIdx = NumChunks - 1;
    for (std::uint32_t W = 0; W + 1 < LastWords; ++W)
      Last.Words[W] = ~std::uint64_t{0};
    Last.Words[LastWords - 1] = LastWordMask;
    H ^= chunkHash(Last);

    B->NumChunks = NumChunks;
    B->ContentHash = H;
    Result.Data.Heap = B;
    Result.IsHeap = true;
    Result.InlineWords = 0;
    return Result;
  }

  universe_ptr universe() const { return U; }

  bool empty() const { return !IsHeap && InlineWords == 0; }

  std::size_t size() const {
    if (!IsHeap) {
      std::size_t Count = 0;
      for (std::uint32_t I = 0; I < InlineWords; ++I)
        Count += static_cast<std::size_t>(__builtin_popcountll(Data.Inline[I]));
      return Count;
    }
    const WordChunk *Chunks = Data.Heap->chunks();
    const std::uint32_t N = Data.Heap->NumChunks;
    std::size_t Count = 0;
    for (std::uint32_t I = 0; I < N; ++I) {
      Count += static_cast<std::size_t>(__builtin_popcountll(Chunks[I].Words[0])) +
               static_cast<std::size_t>(__builtin_popcountll(Chunks[I].Words[1])) +
               static_cast<std::size_t>(__builtin_popcountll(Chunks[I].Words[2])) +
               static_cast<std::size_t>(__builtin_popcountll(Chunks[I].Words[3]));
    }
    return Count;
  }

  std::size_t internIndex(const T &Value) { return U->intern(Value); }
  std::size_t findIndex(const T &Value) const { return U->find(Value); }

  bool testIndex(std::size_t Index) const {
    const std::uint32_t ChunkIdx =
        static_cast<std::uint32_t>(Index / kBitsPerChunk);
    const std::uint32_t WordInChunk =
        static_cast<std::uint32_t>((Index % kBitsPerChunk) / kBitsPerWord);
    const std::uint64_t Mask = bitMask(Index);
    if (!IsHeap) {
      return ChunkIdx == 0 && WordInChunk < InlineWords &&
             (Data.Inline[WordInChunk] & Mask) != 0;
    }
    const WordChunk *Chunks = Data.Heap->chunks();
    const std::uint32_t N = Data.Heap->NumChunks;
    const std::uint32_t Pos = lowerBoundChunk(Chunks, N, ChunkIdx);
    return Pos < N && Chunks[Pos].ChunkIdx == ChunkIdx &&
           (Chunks[Pos].Words[WordInChunk] & Mask) != 0;
  }

  void setIndex(std::size_t Index) {
    const std::uint32_t ChunkIdx =
        static_cast<std::uint32_t>(Index / kBitsPerChunk);
    const std::uint32_t WordInChunk =
        static_cast<std::uint32_t>((Index % kBitsPerChunk) / kBitsPerWord);
    const std::uint64_t Mask = bitMask(Index);

    if (!IsHeap && ChunkIdx == 0) {
      if (WordInChunk < InlineWords) {
        Data.Inline[WordInChunk] |= Mask;
        return;
      }
      for (std::uint32_t I = InlineWords; I <= WordInChunk; ++I)
        Data.Inline[I] = 0;
      Data.Inline[WordInChunk] = Mask;
      InlineWords = WordInChunk + 1;
      return;
    }

    if (!IsHeap) {
      const bool HasInline = InlineWords > 0;
      const std::uint32_t Count = HasInline ? 2 : 1;
      const std::uint32_t Cap = std::max<std::uint32_t>(4, Count);
      WordBlock *B = allocBlock(Cap);
      WordChunk *Dst = B->chunks();
      std::uint64_t H = 0;
      std::uint32_t OutIdx = 0;
      if (HasInline) {
        Dst[0] = WordChunk{};
        Dst[0].ChunkIdx = 0;
        for (std::uint32_t I = 0; I < InlineWords; ++I)
          Dst[0].Words[I] = Data.Inline[I];
        H ^= chunkHash(Dst[0]);
        OutIdx = 1;
      }
      Dst[OutIdx] = WordChunk{};
      Dst[OutIdx].ChunkIdx = ChunkIdx;
      Dst[OutIdx].Words[WordInChunk] = Mask;
      H ^= chunkHash(Dst[OutIdx]);
      B->NumChunks = Count;
      B->ContentHash = H;
      Data.Heap = B;
      IsHeap = true;
      InlineWords = 0;
      return;
    }

    const WordChunk *CurChunks = Data.Heap->chunks();
    const std::uint32_t N = Data.Heap->NumChunks;
    const std::uint32_t Pos = lowerBoundChunk(CurChunks, N, ChunkIdx);
    const bool Exists = (Pos < N && CurChunks[Pos].ChunkIdx == ChunkIdx);
    if (Exists && (CurChunks[Pos].Words[WordInChunk] & Mask) != 0)
      return;

    if (Exists) {
      detachUniqueHeapIfShared();
      WordChunk &C = Data.Heap->chunks()[Pos];
      Data.Heap->ContentHash ^= chunkHash(C);
      C.Words[WordInChunk] |= Mask;
      Data.Heap->ContentHash ^= chunkHash(C);
      return;
    }

    WordChunk NewC{};
    NewC.ChunkIdx = ChunkIdx;
    NewC.Words[WordInChunk] = Mask;
    const std::uint64_t NewCHash = chunkHash(NewC);
    const bool Unique =
        (Data.Heap->RefCount.load(std::memory_order_acquire) == 1);
    if (Unique && N < Data.Heap->Capacity) {
      WordChunk *Chunks = Data.Heap->chunks();
      if (Pos < N)
        std::memmove(Chunks + Pos + 1, Chunks + Pos,
                     static_cast<std::size_t>(N - Pos) * sizeof(WordChunk));
      Chunks[Pos] = NewC;
      Data.Heap->NumChunks = N + 1;
      Data.Heap->ContentHash ^= NewCHash;
      return;
    }

    const std::uint32_t NewCount = N + 1;
    const std::uint32_t NewCap =
        std::max(NewCount, std::max<std::uint32_t>(4, Data.Heap->Capacity * 2));
    WordBlock *NewB = allocBlock(NewCap);
    WordChunk *Dst = NewB->chunks();
    if (Pos > 0)
      std::memcpy(Dst, CurChunks,
                  static_cast<std::size_t>(Pos) * sizeof(WordChunk));
    Dst[Pos] = NewC;
    if (Pos < N)
      std::memcpy(Dst + Pos + 1, CurChunks + Pos,
                  static_cast<std::size_t>(N - Pos) * sizeof(WordChunk));
    NewB->NumChunks = NewCount;
    NewB->ContentHash = Data.Heap->ContentHash ^ NewCHash;
    releaseHeap();
    Data.Heap = NewB;
    IsHeap = true;
    InlineWords = 0;
  }

  void resetIndex(std::size_t Index) { clearBitAt(Index); }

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
    setIndex(Index);
    return {const_iterator(this, Index), true};
  }

  template <typename It> void insert(It Begin, It End) {
    for (; Begin != End; ++Begin)
      insert(*Begin);
  }

  std::size_t erase(const T &Value) {
    const auto Index = U->find(Value);
    if (Index == Universe::npos)
      return 0;
    return clearBitAt(Index) ? 1u : 0u;
  }

  const_iterator erase(const_iterator It) {
    if (It == end())
      return It;
    const auto Index = It.Index;
    clearBitAt(Index);
    return const_iterator(this, Index + 1);
  }

  void clear() {
    if (IsHeap)
      releaseHeap();
    InlineWords = 0;
  }

  const_iterator begin() const { return const_iterator(this, 0); }
  const_iterator end() const { return const_iterator(this, U->Values.size()); }
  const_iterator begin() { return const_iterator(this, 0); }
  const_iterator end() { return const_iterator(this, U->Values.size()); }

  bool isSubsetOf(const IndexedSet &Other) const {
    if (U == Other.U)
      return isSubsetOfSameUniverse(Other);
    if (empty())
      return true;
    for (const auto &Value : *this) {
      if (Other.count(Value) == 0)
        return false;
    }
    return true;
  }

  void unionWith(const IndexedSet &Other) {
    if (Other.empty())
      return;
    if (empty()) {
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
    if (!IsHeap && !Other.IsHeap) {
      const std::uint32_t MaxW = std::max(InlineWords, Other.InlineWords);
      for (std::uint32_t I = InlineWords; I < MaxW; ++I)
        Data.Inline[I] = 0;
      for (std::uint32_t I = 0; I < Other.InlineWords; ++I)
        Data.Inline[I] |= Other.Data.Inline[I];
      InlineWords = MaxW;
      return;
    }
    if (isSubsetOfSameUniverse(Other)) {
      *this = Other;
      return;
    }
    llvm::SmallVector<WordChunk, 32> OutChunks;
    mergeUnionChunks(chunkView(), Other.chunkView(), OutChunks);
    assignNonZeroChunks(OutChunks.data(),
                        static_cast<std::uint32_t>(OutChunks.size()));
  }

  void unionWithFiltered(const IndexedSet &Other, const IndexedSet &Mask) {
    if (Other.empty() || Mask.empty())
      return;
    if (U != Other.U || U != Mask.U) {
      for (const auto &V : Other) {
        if (Mask.count(V) != 0)
          insert(V);
      }
      return;
    }
    if (!Other.IsHeap && !Mask.IsHeap) {
      const std::uint32_t Common = std::min(Other.InlineWords, Mask.InlineWords);
      if (!IsHeap) {
        std::uint32_t MaxW = InlineWords;
        for (std::uint32_t I = 0; I < Common; ++I) {
          const std::uint64_t Bits = Other.Data.Inline[I] & Mask.Data.Inline[I];
          if (Bits == 0)
            continue;
          for (std::uint32_t K = MaxW; K <= I; ++K)
            Data.Inline[K] = 0;
          MaxW = std::max(MaxW, I + 1);
          Data.Inline[I] |= Bits;
        }
        InlineWords = MaxW;
        return;
      }
    }
    llvm::SmallVector<WordChunk, 32> Filtered;
    intersectChunks(Other.chunkView(), Mask.chunkView(), Filtered);
    if (Filtered.empty())
      return;
    const ChunkView FV{Filtered.data(), static_cast<std::uint32_t>(Filtered.size()),
                       WordChunk{}};
    if (chunkViewSubset(FV, chunkView()))
      return;
    llvm::SmallVector<WordChunk, 32> Merged;
    mergeUnionChunks(chunkView(), FV, Merged);
    assignNonZeroChunks(Merged.data(),
                        static_cast<std::uint32_t>(Merged.size()));
  }

  void intersectWith(const IndexedSet &Other) {
    if (empty())
      return;
    if (Other.empty()) {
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
    if (!IsHeap && !Other.IsHeap) {
      const std::uint32_t Common = std::min(InlineWords, Other.InlineWords);
      for (std::uint32_t I = 0; I < Common; ++I)
        Data.Inline[I] &= Other.Data.Inline[I];
      InlineWords = Common;
      while (InlineWords > 0 && Data.Inline[InlineWords - 1] == 0)
        --InlineWords;
      return;
    }
    llvm::SmallVector<WordChunk, 32> OutChunks;
    intersectChunks(chunkView(), Other.chunkView(), OutChunks);
    assignNonZeroChunks(OutChunks.data(),
                        static_cast<std::uint32_t>(OutChunks.size()));
  }

  void subtract(const IndexedSet &Other) {
    if (empty() || Other.empty())
      return;
    if (U != Other.U) {
      if (size() < Other.size()) {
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
    if (IsHeap && Other.IsHeap && Data.Heap == Other.Data.Heap) {
      clear();
      return;
    }
    if (!IsHeap && !Other.IsHeap) {
      const std::uint32_t Common = std::min(InlineWords, Other.InlineWords);
      bool Overlaps = false;
      for (std::uint32_t I = 0; I < Common; ++I) {
        if ((Data.Inline[I] & Other.Data.Inline[I]) != 0) {
          Overlaps = true;
          break;
        }
      }
      if (!Overlaps)
        return;
      for (std::uint32_t I = 0; I < Common; ++I)
        Data.Inline[I] &= ~Other.Data.Inline[I];
      while (InlineWords > 0 && Data.Inline[InlineWords - 1] == 0)
        --InlineWords;
      return;
    }
    const ChunkView LV = chunkView();
    const ChunkView RV = Other.chunkView();
    if (!chunksOverlapBits(LV, RV))
      return;
    llvm::SmallVector<WordChunk, 32> OutChunks;
    subtractChunks(LV, RV, OutChunks);
    assignNonZeroChunks(OutChunks.data(),
                        static_cast<std::uint32_t>(OutChunks.size()));
  }

  static IndexedSet applyGenKill(const IndexedSet &In, const IndexedSet &Kill,
                                 const IndexedSet &Gen) {
    if (In.empty())
      return Gen;
    if (Kill.empty() && Gen.empty())
      return In;
    if ((!Kill.empty() && In.U != Kill.U) ||
        (!Gen.empty() && In.U != Gen.U)) {
      IndexedSet Out = In;
      Out.subtract(Kill);
      Out.unionWith(Gen);
      return Out;
    }
    if (!In.IsHeap && !Kill.IsHeap && !Gen.IsHeap) {
      std::uint64_t Res[kInlineWords] = {};
      bool Changed = false;
      std::uint32_t LastNonZero = 0;
      const std::uint32_t MaxW =
          std::max({In.InlineWords, Gen.InlineWords});
      for (std::uint32_t I = 0; I < MaxW; ++I) {
        const std::uint64_t IW = I < In.InlineWords ? In.Data.Inline[I] : 0;
        const std::uint64_t KW = I < Kill.InlineWords ? Kill.Data.Inline[I] : 0;
        const std::uint64_t GW = I < Gen.InlineWords ? Gen.Data.Inline[I] : 0;
        const std::uint64_t Val = (IW & ~KW) | GW;
        Res[I] = Val;
        if (Val != IW)
          Changed = true;
        if (Val != 0)
          LastNonZero = I + 1;
      }
      if (!Changed)
        return In;
      IndexedSet Out(In.U);
      Out.InlineWords = LastNonZero;
      for (std::uint32_t I = 0; I < LastNonZero; ++I)
        Out.Data.Inline[I] = Res[I];
      return Out;
    }

    const ChunkView IV = In.chunkView();
    const ChunkView KV = Kill.chunkView();
    const ChunkView GV = Gen.chunkView();
    llvm::SmallVector<WordChunk, 32> OutChunks;
    bool Changed = false;
    std::uint32_t I = 0;
    std::uint32_t K = 0;
    std::uint32_t G = 0;

    auto markChanged = [&](std::uint32_t PrefixCount) {
      if (!Changed) {
        Changed = true;
        if (PrefixCount > 0)
          OutChunks.append(IV.Ptr, IV.Ptr + PrefixCount);
      }
    };

    while (I < IV.Count || G < GV.Count) {
      const std::uint32_t InIdx =
          I < IV.Count ? IV.Ptr[I].ChunkIdx : UINT32_MAX;
      const std::uint32_t GenIdx =
          G < GV.Count ? GV.Ptr[G].ChunkIdx : UINT32_MAX;
      const std::uint32_t CurIdx = std::min(InIdx, GenIdx);
      const bool InHere = (InIdx == CurIdx);
      const bool GenHere = (GenIdx == CurIdx);

      if (!InHere) {
        markChanged(I);
        OutChunks.push_back(GV.Ptr[G]);
        ++G;
        continue;
      }

      if (K < KV.Count && KV.Ptr[K].ChunkIdx < CurIdx)
        K = advanceChunkPos(KV.Ptr, KV.Count, K, CurIdx);
      const bool KillHere = (K < KV.Count && KV.Ptr[K].ChunkIdx == CurIdx);

      if (!KillHere && !GenHere) {
        if (Changed)
          OutChunks.push_back(IV.Ptr[I]);
        ++I;
        continue;
      }

      const WordChunk &IC = IV.Ptr[I];
      WordChunk OutC;
      OutC.ChunkIdx = CurIdx;
      OutC.Reserved = 0;
      std::uint64_t Any = 0;
      bool Diff = false;
      for (std::uint32_t W = 0; W < kChunkWords; ++W) {
        const std::uint64_t KW = KillHere ? KV.Ptr[K].Words[W] : 0;
        const std::uint64_t GW = GenHere ? GV.Ptr[G].Words[W] : 0;
        const std::uint64_t Val = (IC.Words[W] & ~KW) | GW;
        OutC.Words[W] = Val;
        Any |= Val;
        if (Val != IC.Words[W])
          Diff = true;
      }
      if (Diff) {
        markChanged(I);
        if (Any != 0)
          OutChunks.push_back(OutC);
      } else if (Changed) {
        OutChunks.push_back(IC);
      }

      ++I;
      if (GenHere)
        ++G;
      if (KillHere)
        ++K;
    }

    if (!Changed)
      return In;
    return buildFromNonZeroChunks(In.U, OutChunks.data(),
                                  static_cast<std::uint32_t>(OutChunks.size()));
  }

  static IndexedSet filter(const IndexedSet &In, const IndexedSet &Mask) {
    if (In.empty() || Mask.empty())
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
    if (!In.IsHeap && !Mask.IsHeap) {
      const std::uint32_t Common = std::min(In.InlineWords, Mask.InlineWords);
      IndexedSet Out(In.U);
      std::uint32_t LastNonZero = 0;
      for (std::uint32_t I = 0; I < Common; ++I) {
        const std::uint64_t Val = In.Data.Inline[I] & Mask.Data.Inline[I];
        Out.Data.Inline[I] = Val;
        if (Val != 0)
          LastNonZero = I + 1;
      }
      Out.InlineWords = LastNonZero;
      return Out;
    }
    llvm::SmallVector<WordChunk, 32> OutChunks;
    intersectChunks(In.chunkView(), Mask.chunkView(), OutChunks);
    return buildFromNonZeroChunks(In.U, OutChunks.data(),
                                  static_cast<std::uint32_t>(OutChunks.size()));
  }

  static IndexedSet joinUnion(const IndexedSet &Lhs, const IndexedSet &Rhs) {
    if (Lhs.empty())
      return Rhs;
    if (Rhs.empty())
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
    if (!Lhs.IsHeap && !Rhs.IsHeap) {
      const std::uint32_t MaxW = std::max(Lhs.InlineWords, Rhs.InlineWords);
      IndexedSet Out(Lhs.U);
      Out.InlineWords = MaxW;
      for (std::uint32_t I = 0; I < MaxW; ++I) {
        const std::uint64_t LW = I < Lhs.InlineWords ? Lhs.Data.Inline[I] : 0;
        const std::uint64_t RW = I < Rhs.InlineWords ? Rhs.Data.Inline[I] : 0;
        Out.Data.Inline[I] = LW | RW;
      }
      return Out;
    }
    llvm::SmallVector<WordChunk, 32> OutChunks;
    mergeUnionChunks(Lhs.chunkView(), Rhs.chunkView(), OutChunks);
    return buildFromNonZeroChunks(Lhs.U, OutChunks.data(),
                                  static_cast<std::uint32_t>(OutChunks.size()));
  }

  static IndexedSet joinIntersection(const IndexedSet &Lhs,
                                     const IndexedSet &Rhs) {
    if (Lhs.empty())
      return IndexedSet(Rhs.U);
    if (Rhs.empty())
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
    if (!Lhs.IsHeap && !Rhs.IsHeap) {
      const std::uint32_t Common = std::min(Lhs.InlineWords, Rhs.InlineWords);
      IndexedSet Out(Lhs.U);
      std::uint32_t LastNonZero = 0;
      for (std::uint32_t I = 0; I < Common; ++I) {
        const std::uint64_t Val = Lhs.Data.Inline[I] & Rhs.Data.Inline[I];
        Out.Data.Inline[I] = Val;
        if (Val != 0)
          LastNonZero = I + 1;
      }
      Out.InlineWords = LastNonZero;
      return Out;
    }
    llvm::SmallVector<WordChunk, 32> OutChunks;
    intersectChunks(Lhs.chunkView(), Rhs.chunkView(), OutChunks);
    return buildFromNonZeroChunks(Lhs.U, OutChunks.data(),
                                  static_cast<std::uint32_t>(OutChunks.size()));
  }

  friend bool operator==(const IndexedSet &Lhs, const IndexedSet &Rhs) {
    const bool LEmpty = Lhs.empty();
    const bool REmpty = Rhs.empty();
    if (LEmpty || REmpty)
      return LEmpty == REmpty;
    if (Lhs.U != Rhs.U) {
      if (Lhs.size() != Rhs.size())
        return false;
      for (const auto &Value : Lhs)
        if (!Rhs.count(Value))
          return false;
      return true;
    }
    if (Lhs.IsHeap != Rhs.IsHeap)
      return false;
    if (!Lhs.IsHeap) {
      if (Lhs.InlineWords != Rhs.InlineWords)
        return false;
      for (std::uint32_t I = 0; I < Lhs.InlineWords; ++I) {
        if (Lhs.Data.Inline[I] != Rhs.Data.Inline[I])
          return false;
      }
      return true;
    }
    if (Lhs.Data.Heap == Rhs.Data.Heap)
      return true;
    const WordBlock *LB = Lhs.Data.Heap;
    const WordBlock *RB = Rhs.Data.Heap;
    if (LB->NumChunks != RB->NumChunks || LB->ContentHash != RB->ContentHash)
      return false;
    const WordChunk *LC = LB->chunks();
    const WordChunk *RC = RB->chunks();
    for (std::uint32_t I = 0; I < LB->NumChunks; ++I) {
      if (LC[I].ChunkIdx != RC[I].ChunkIdx ||
          LC[I].Words[0] != RC[I].Words[0] ||
          LC[I].Words[1] != RC[I].Words[1] ||
          LC[I].Words[2] != RC[I].Words[2] ||
          LC[I].Words[3] != RC[I].Words[3])
        return false;
    }
    return true;
  }

  friend bool operator!=(const IndexedSet &Lhs, const IndexedSet &Rhs) {
    return !(Lhs == Rhs);
  }

private:
  static constexpr std::size_t kBitsPerWord = 64;
  static constexpr std::uint32_t kInlineWords = 4;
  static constexpr std::uint32_t kChunkWords = 4;
  static constexpr std::size_t kBitsPerChunk = kBitsPerWord * kChunkWords;

  struct WordChunk {
    std::uint32_t ChunkIdx = 0;
    std::uint32_t Reserved = 0;
    std::uint64_t Words[kChunkWords] = {};

    bool isZero() const noexcept {
      return (Words[0] | Words[1] | Words[2] | Words[3]) == 0;
    }
  };

  struct alignas(std::uint64_t) WordBlock {
    std::atomic<std::uint32_t> RefCount{1};
    std::uint32_t NumChunks = 0;
    std::uint32_t Capacity = 0;
    std::uint32_t Reserved = 0;
    std::uint64_t ContentHash = 0;

    WordChunk *chunks() noexcept {
      return reinterpret_cast<WordChunk *>(this + 1);
    }
    const WordChunk *chunks() const noexcept {
      return reinterpret_cast<const WordChunk *>(this + 1);
    }
  };

  struct ChunkView {
    const WordChunk *Ptr = nullptr;
    std::uint32_t Count = 0;
    WordChunk InlineScratch{};
  };

  static std::uint64_t mix64(std::uint64_t X) noexcept {
    X ^= X >> 30;
    X *= std::uint64_t{0xbf58476d1ce4e5b9ULL};
    X ^= X >> 27;
    X *= std::uint64_t{0x94d049bb133111ebULL};
    X ^= X >> 31;
    return X;
  }

  static std::uint64_t chunkHash(const WordChunk &C) noexcept {
    std::uint64_t H = mix64(static_cast<std::uint64_t>(C.ChunkIdx) +
                            std::uint64_t{0x9e3779b97f4a7c15ULL});
    H = mix64(H ^ C.Words[0]);
    H = mix64(H ^ (C.Words[1] * std::uint64_t{0x9ddfea08eb382d69ULL}));
    H = mix64(H ^ (C.Words[2] * std::uint64_t{0xc6a4a7935bd1e995ULL}));
    H = mix64(H ^ (C.Words[3] * std::uint64_t{0xd6e8feb86659fd93ULL}));
    return H;
  }

  static WordBlock *allocBlock(std::uint32_t Cap) {
    void *Mem = ::operator new(sizeof(WordBlock) +
                               static_cast<std::size_t>(Cap) *
                                   sizeof(WordChunk));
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

  void detachUniqueHeapIfShared() {
    if (!IsHeap || Data.Heap->RefCount.load(std::memory_order_acquire) == 1)
      return;
    const WordBlock *Old = Data.Heap;
    const std::uint32_t N = Old->NumChunks;
    WordBlock *NewB = allocBlock(std::max<std::uint32_t>(4, N));
    std::memcpy(NewB->chunks(), Old->chunks(),
                static_cast<std::size_t>(N) * sizeof(WordChunk));
    NewB->NumChunks = N;
    NewB->ContentHash = Old->ContentHash;
    releaseHeap();
    Data.Heap = NewB;
    IsHeap = true;
  }

  ChunkView chunkView() const noexcept {
    ChunkView V;
    if (IsHeap) {
      V.Ptr = Data.Heap->chunks();
      V.Count = Data.Heap->NumChunks;
    } else if (InlineWords > 0) {
      V.InlineScratch.ChunkIdx = 0;
      V.InlineScratch.Reserved = 0;
      for (std::uint32_t I = 0; I < InlineWords; ++I)
        V.InlineScratch.Words[I] = Data.Inline[I];
      V.Ptr = &V.InlineScratch;
      V.Count = 1;
    }
    return V;
  }

  static std::uint64_t bitMask(std::size_t Index) {
    return std::uint64_t{1} << (Index % kBitsPerWord);
  }

  static std::uint32_t lowerBoundChunk(const WordChunk *Chunks,
                                       std::uint32_t Count,
                                       std::uint32_t TargetIdx) noexcept {
    std::uint32_t Lo = 0;
    std::uint32_t Hi = Count;
    while (Lo < Hi) {
      const std::uint32_t Mid = Lo + ((Hi - Lo) >> 1);
      if (Chunks[Mid].ChunkIdx < TargetIdx)
        Lo = Mid + 1;
      else
        Hi = Mid;
    }
    return Lo;
  }

  static std::uint32_t advanceChunkPos(const WordChunk *Chunks,
                                       std::uint32_t Count, std::uint32_t Lo,
                                       std::uint32_t TargetIdx) noexcept {
    if (Lo >= Count || Chunks[Lo].ChunkIdx >= TargetIdx)
      return Lo;
    std::uint32_t Step = 1;
    std::uint32_t Prev = Lo;
    while (Lo + Step < Count && Chunks[Lo + Step].ChunkIdx < TargetIdx) {
      Prev = Lo + Step;
      Step <<= 1;
    }
    std::uint32_t Hi = std::min(Count, Lo + Step);
    Lo = Prev + 1;
    while (Lo < Hi) {
      const std::uint32_t Mid = Lo + ((Hi - Lo) >> 1);
      if (Chunks[Mid].ChunkIdx < TargetIdx)
        Lo = Mid + 1;
      else
        Hi = Mid;
    }
    return Lo;
  }

  static bool chunkViewSubset(const ChunkView &L, const ChunkView &R) noexcept {
    if (L.Count == 0)
      return true;
    if (L.Count > R.Count)
      return false;
    if (L.Ptr[0].ChunkIdx < R.Ptr[0].ChunkIdx ||
        L.Ptr[L.Count - 1].ChunkIdx > R.Ptr[R.Count - 1].ChunkIdx)
      return false;
    std::uint32_t J = 0;
    for (std::uint32_t I = 0; I < L.Count; ++I) {
      if (L.Count - I > R.Count - J)
        return false;
      const std::uint32_t Idx = L.Ptr[I].ChunkIdx;
      J = advanceChunkPos(R.Ptr, R.Count, J, Idx);
      if (J >= R.Count || R.Ptr[J].ChunkIdx != Idx)
        return false;
      for (std::uint32_t W = 0; W < kChunkWords; ++W) {
        if ((L.Ptr[I].Words[W] & ~R.Ptr[J].Words[W]) != 0)
          return false;
      }
      ++J;
    }
    return true;
  }

  bool isSubsetOfSameUniverse(const IndexedSet &Other) const noexcept {
    if (empty())
      return true;
    if (Other.empty())
      return false;
    if (!IsHeap && !Other.IsHeap) {
      if (InlineWords > Other.InlineWords)
        return false;
      for (std::uint32_t I = 0; I < InlineWords; ++I) {
        if ((Data.Inline[I] & ~Other.Data.Inline[I]) != 0)
          return false;
      }
      return true;
    }
    if (IsHeap && !Other.IsHeap)
      return false;
    return chunkViewSubset(chunkView(), Other.chunkView());
  }

  static bool chunksOverlapBits(const ChunkView &A,
                                const ChunkView &B) noexcept {
    if (A.Count == 0 || B.Count == 0)
      return false;
    std::uint32_t I = 0;
    std::uint32_t J = 0;
    while (I < A.Count && J < B.Count) {
      const std::uint32_t IA = A.Ptr[I].ChunkIdx;
      const std::uint32_t JB = B.Ptr[J].ChunkIdx;
      if (IA < JB) {
        I = advanceChunkPos(A.Ptr, A.Count, I + 1, JB);
      } else if (JB < IA) {
        J = advanceChunkPos(B.Ptr, B.Count, J + 1, IA);
      } else {
        for (std::uint32_t W = 0; W < kChunkWords; ++W) {
          if ((A.Ptr[I].Words[W] & B.Ptr[J].Words[W]) != 0)
            return true;
        }
        ++I;
        ++J;
      }
    }
    return false;
  }

  template <typename VecT>
  static void mergeUnionChunks(const ChunkView &A, const ChunkView &B,
                               VecT &Out) {
    Out.clear();
    Out.reserve(A.Count + B.Count);
    std::uint32_t I = 0;
    std::uint32_t J = 0;
    while (I < A.Count && J < B.Count) {
      const std::uint32_t IA = A.Ptr[I].ChunkIdx;
      const std::uint32_t JB = B.Ptr[J].ChunkIdx;
      if (IA < JB) {
        Out.push_back(A.Ptr[I++]);
      } else if (JB < IA) {
        Out.push_back(B.Ptr[J++]);
      } else {
        WordChunk C;
        C.ChunkIdx = IA;
        C.Reserved = 0;
        for (std::uint32_t W = 0; W < kChunkWords; ++W)
          C.Words[W] = A.Ptr[I].Words[W] | B.Ptr[J].Words[W];
        Out.push_back(C);
        ++I;
        ++J;
      }
    }
    while (I < A.Count)
      Out.push_back(A.Ptr[I++]);
    while (J < B.Count)
      Out.push_back(B.Ptr[J++]);
  }

  template <typename VecT>
  static void intersectChunks(const ChunkView &A, const ChunkView &B,
                              VecT &Out) {
    Out.clear();
    std::uint32_t I = 0;
    std::uint32_t J = 0;
    while (I < A.Count && J < B.Count) {
      const std::uint32_t IA = A.Ptr[I].ChunkIdx;
      const std::uint32_t JB = B.Ptr[J].ChunkIdx;
      if (IA < JB) {
        I = advanceChunkPos(A.Ptr, A.Count, I + 1, JB);
      } else if (JB < IA) {
        J = advanceChunkPos(B.Ptr, B.Count, J + 1, IA);
      } else {
        WordChunk C;
        C.ChunkIdx = IA;
        C.Reserved = 0;
        std::uint64_t Any = 0;
        for (std::uint32_t W = 0; W < kChunkWords; ++W) {
          const std::uint64_t Val = A.Ptr[I].Words[W] & B.Ptr[J].Words[W];
          C.Words[W] = Val;
          Any |= Val;
        }
        if (Any != 0)
          Out.push_back(C);
        ++I;
        ++J;
      }
    }
  }

  template <typename VecT>
  static void subtractChunks(const ChunkView &A, const ChunkView &B,
                             VecT &Out) {
    Out.clear();
    Out.reserve(A.Count);
    std::uint32_t I = 0;
    std::uint32_t J = 0;
    while (I < A.Count) {
      const std::uint32_t IA = A.Ptr[I].ChunkIdx;
      if (J < B.Count && B.Ptr[J].ChunkIdx < IA)
        J = advanceChunkPos(B.Ptr, B.Count, J, IA);
      if (J >= B.Count || B.Ptr[J].ChunkIdx != IA) {
        Out.push_back(A.Ptr[I++]);
        continue;
      }
      WordChunk C;
      C.ChunkIdx = IA;
      C.Reserved = 0;
      std::uint64_t Any = 0;
      for (std::uint32_t W = 0; W < kChunkWords; ++W) {
        const std::uint64_t Val = A.Ptr[I].Words[W] & ~B.Ptr[J].Words[W];
        C.Words[W] = Val;
        Any |= Val;
      }
      if (Any != 0)
        Out.push_back(C);
      ++I;
      ++J;
    }
  }

  static IndexedSet buildFromNonZeroChunks(universe_ptr U,
                                           const WordChunk *Chunks,
                                           std::uint32_t Count) {
    IndexedSet Out(std::move(U));
    if (Count == 0)
      return Out;
    if (Count == 1 && Chunks[0].ChunkIdx == 0) {
      std::uint32_t Len = kChunkWords;
      while (Len > 0 && Chunks[0].Words[Len - 1] == 0)
        --Len;
      if (Len == 0)
        return Out;
      Out.IsHeap = false;
      Out.InlineWords = Len;
      for (std::uint32_t I = 0; I < Len; ++I)
        Out.Data.Inline[I] = Chunks[0].Words[I];
      return Out;
    }
    WordBlock *B = allocBlock(Count);
    WordChunk *Dst = B->chunks();
    std::uint64_t H = 0;
    for (std::uint32_t I = 0; I < Count; ++I) {
      Dst[I] = Chunks[I];
      H ^= chunkHash(Chunks[I]);
    }
    B->NumChunks = Count;
    B->ContentHash = H;
    Out.Data.Heap = B;
    Out.IsHeap = true;
    Out.InlineWords = 0;
    return Out;
  }

  void assignNonZeroChunks(const WordChunk *Chunks, std::uint32_t Count) {
    if (Count == 0 || (Count == 1 && Chunks[0].ChunkIdx == 0)) {
      *this = buildFromNonZeroChunks(std::move(U), Chunks, Count);
      return;
    }
    if (IsHeap && Data.Heap->RefCount.load(std::memory_order_acquire) == 1 &&
        Data.Heap->Capacity >= Count && Data.Heap->Capacity <= Count * 2) {
      WordChunk *Dst = Data.Heap->chunks();
      std::uint64_t H = 0;
      for (std::uint32_t I = 0; I < Count; ++I) {
        Dst[I] = Chunks[I];
        H ^= chunkHash(Chunks[I]);
      }
      Data.Heap->NumChunks = Count;
      Data.Heap->ContentHash = H;
      return;
    }
    *this = buildFromNonZeroChunks(std::move(U), Chunks, Count);
  }

  bool clearBitAt(std::size_t Index) {
    const std::uint32_t ChunkIdx =
        static_cast<std::uint32_t>(Index / kBitsPerChunk);
    const std::uint32_t WordInChunk =
        static_cast<std::uint32_t>((Index % kBitsPerChunk) / kBitsPerWord);
    const std::uint64_t Mask = bitMask(Index);
    if (!IsHeap) {
      if (ChunkIdx != 0 || WordInChunk >= InlineWords ||
          (Data.Inline[WordInChunk] & Mask) == 0)
        return false;
      Data.Inline[WordInChunk] &= ~Mask;
      while (InlineWords > 0 && Data.Inline[InlineWords - 1] == 0)
        --InlineWords;
      return true;
    }
    const WordChunk *CurChunks = Data.Heap->chunks();
    const std::uint32_t N = Data.Heap->NumChunks;
    const std::uint32_t Pos = lowerBoundChunk(CurChunks, N, ChunkIdx);
    if (Pos >= N || CurChunks[Pos].ChunkIdx != ChunkIdx ||
        (CurChunks[Pos].Words[WordInChunk] & Mask) == 0)
      return false;

    detachUniqueHeapIfShared();
    WordChunk *Chunks = Data.Heap->chunks();
    Data.Heap->ContentHash ^= chunkHash(Chunks[Pos]);
    Chunks[Pos].Words[WordInChunk] &= ~Mask;
    if (!Chunks[Pos].isZero()) {
      Data.Heap->ContentHash ^= chunkHash(Chunks[Pos]);
      return true;
    }

    const std::uint32_t NewN = N - 1;
    if (Pos < NewN)
      std::memmove(Chunks + Pos, Chunks + Pos + 1,
                   static_cast<std::size_t>(NewN - Pos) * sizeof(WordChunk));
    Data.Heap->NumChunks = NewN;
    if (NewN == 0) {
      releaseHeap();
      InlineWords = 0;
      return true;
    }
    if (NewN == 1 && Chunks[0].ChunkIdx == 0) {
      std::uint32_t Len = kChunkWords;
      while (Len > 0 && Chunks[0].Words[Len - 1] == 0)
        --Len;
      std::uint64_t Tmp[kChunkWords] = {};
      for (std::uint32_t I = 0; I < Len; ++I)
        Tmp[I] = Chunks[0].Words[I];
      releaseHeap();
      for (std::uint32_t I = 0; I < Len; ++I)
        Data.Inline[I] = Tmp[I];
      InlineWords = Len;
    }
    return true;
  }

  universe_ptr U;
  std::uint32_t InlineWords = 0;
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

  void setUniverse(const value_type &Universe) {
    U = Universe.universe();
    CachedFullSize = static_cast<std::size_t>(-1);
    CachedFull.clear();
  }

  value_type bottom() const {
    const std::size_t CurSize = U->size();
    if (CachedFullSize != CurSize || CachedFull.universe() != U) {
      CachedFull = value_type::full(U);
      CachedFullSize = CurSize;
    }
    return CachedFull;
  }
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
  mutable std::size_t CachedFullSize = static_cast<std::size_t>(-1);
  mutable value_type CachedFull;
};

} // namespace elimination
