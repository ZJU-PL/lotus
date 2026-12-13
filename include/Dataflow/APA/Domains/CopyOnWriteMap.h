#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace elimination {

// Indexed, paged map for sparse value domains. A fact copy shares the page
// table and all pages; updating one entry clones only the table (if shared)
// and the small 16-entry page that contains it, skipping clones on no-op sets.
template <typename KeyT, typename ValueT> class CopyOnWriteMap {
private:
  template <typename K, typename = void>
  struct HasDenseMapInfo : std::false_type {};

  template <typename K>
  struct HasDenseMapInfo<
      K, std::void_t<decltype(llvm::DenseMapInfo<K>::getEmptyKey()),
                     decltype(llvm::DenseMapInfo<K>::getTombstoneKey()),
                     decltype(llvm::DenseMapInfo<K>::getHashValue(
                         std::declval<const K &>())),
                     decltype(llvm::DenseMapInfo<K>::isEqual(
                         std::declval<const K &>(),
                         std::declval<const K &>()))>> : std::true_type {};

public:
  using key_type = KeyT;
  using mapped_type = ValueT;
  using value_type = std::pair<KeyT, ValueT>;
  static constexpr std::size_t PAGE_SIZE = 16;
  static constexpr std::size_t CHUNK_PAGES = 32;

  struct Universe {
    using IndexMapT =
        std::conditional_t<HasDenseMapInfo<key_type>::value,
                           llvm::DenseMap<key_type, std::size_t>,
                           std::unordered_map<key_type, std::size_t>>;
    IndexMapT Indices;
    std::vector<key_type> Keys;

    std::size_t intern(const key_type &Key) {
      auto It = Indices.find(Key);
      if (It != Indices.end())
        return It->second;
      const auto Index = Keys.size();
      Keys.push_back(Key);
      Indices.try_emplace(Key, Index);
      return Index;
    }

    std::size_t find(const key_type &Key) const {
      auto It = Indices.find(Key);
      return It == Indices.end() ? npos : It->second;
    }

    std::size_t size() const { return Keys.size(); }

    void padToPageBoundary() {
      static constexpr std::size_t ChunkStride = PAGE_SIZE * CHUNK_PAGES;
      const std::size_t Rem = Keys.size() % ChunkStride;
      if (Rem != 0)
        Keys.resize(Keys.size() + (ChunkStride - Rem), key_type{});
    }

    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
  };

  using universe_ptr = std::shared_ptr<Universe>;

private:
  struct Page {
    mutable std::atomic<std::uint32_t> RefCount{1};
    std::uint16_t Present = 0;
    std::array<mapped_type, PAGE_SIZE> Values{};
  };

  struct Chunk {
    mutable std::atomic<std::uint32_t> RefCount{1};
    std::uint32_t NonNullMask = 0;
    std::array<Page *, CHUNK_PAGES> Pages{};

    Chunk() = default;
    Chunk(const Chunk &Other)
        : NonNullMask(Other.NonNullMask), Pages(Other.Pages) {
      unsigned M = NonNullMask;
      while (M != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(M));
        M &= (M - 1);
        Pages[Sub]->RefCount.fetch_add(1, std::memory_order_relaxed);
      }
    }
    ~Chunk() {
      unsigned M = NonNullMask;
      while (M != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(M));
        M &= (M - 1);
        Page *P = Pages[Sub];
        if (P != nullptr &&
            P->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
          delete P;
        }
      }
    }
  };

  struct ChunkSlot {
    std::uint32_t ChunkIdx = 0;
    Chunk *Ptr = nullptr;
  };

  struct PageTable {
    mutable std::atomic<std::uint32_t> RefCount{1};
    llvm::SmallVector<ChunkSlot, 4> Chunks;

    PageTable() = default;
    PageTable(const PageTable &Other) : Chunks(Other.Chunks) {
      for (const ChunkSlot &S : Chunks) {
        if (S.Ptr != nullptr)
          S.Ptr->RefCount.fetch_add(1, std::memory_order_relaxed);
      }
    }
    ~PageTable() {
      for (const ChunkSlot &S : Chunks) {
        if (S.Ptr != nullptr &&
            S.Ptr->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
          delete S.Ptr;
        }
      }
    }

    const Chunk *findChunk(std::uint32_t ChunkIdx) const noexcept {
      const std::size_t N = Chunks.size();
      if (N <= 8) {
        for (std::size_t I = 0; I < N; ++I) {
          if (Chunks[I].ChunkIdx >= ChunkIdx)
            return Chunks[I].ChunkIdx == ChunkIdx ? Chunks[I].Ptr : nullptr;
        }
        return nullptr;
      }
      auto It = std::lower_bound(
          Chunks.begin(), Chunks.end(), ChunkIdx,
          [](const ChunkSlot &S, std::uint32_t Idx) { return S.ChunkIdx < Idx; });
      return (It != Chunks.end() && It->ChunkIdx == ChunkIdx) ? It->Ptr
                                                              : nullptr;
    }

    Chunk *findChunkMut(std::uint32_t ChunkIdx,
                        std::size_t &PosOut) noexcept {
      const std::size_t N = Chunks.size();
      if (N <= 8) {
        for (std::size_t I = 0; I < N; ++I) {
          if (Chunks[I].ChunkIdx >= ChunkIdx) {
            PosOut = I;
            return Chunks[I].ChunkIdx == ChunkIdx ? Chunks[I].Ptr : nullptr;
          }
        }
        PosOut = N;
        return nullptr;
      }
      auto It = std::lower_bound(
          Chunks.begin(), Chunks.end(), ChunkIdx,
          [](const ChunkSlot &S, std::uint32_t Idx) { return S.ChunkIdx < Idx; });
      PosOut = static_cast<std::size_t>(It - Chunks.begin());
      return (It != Chunks.end() && It->ChunkIdx == ChunkIdx) ? It->Ptr
                                                              : nullptr;
    }
  };

public:
  class const_iterator {
  public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = typename CopyOnWriteMap::value_type;
    using difference_type = std::ptrdiff_t;
    using pointer = const value_type *;
    using reference = value_type;

    const_iterator() = default;
    value_type operator*() const {
      return {Owner->U->Keys[Index], Owner->valueAt(Index)};
    }
    pointer operator->() const {
      Cache.emplace(Owner->U->Keys[Index], Owner->valueAt(Index));
      return &*Cache;
    }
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
    friend class CopyOnWriteMap;
    const_iterator(const CopyOnWriteMap *Owner, std::size_t Index)
        : Owner(Owner), Index(Index) {
      advance();
    }
    void advance() {
      if (!Owner)
        return;
      const std::size_t EndIndex = Owner->U->Keys.size();
      if (!Owner->Table || Owner->Table->Chunks.empty() || Index >= EndIndex) {
        Index = EndIndex;
        return;
      }
      const std::size_t StartPageIdx = Index / PAGE_SIZE;
      const std::uint32_t StartChunkIdx =
          static_cast<std::uint32_t>(StartPageIdx / CHUNK_PAGES);
      std::size_t StartSub = StartPageIdx % CHUNK_PAGES;
      unsigned StartBit = static_cast<unsigned>(Index % PAGE_SIZE);
      const auto &Chunks = Owner->Table->Chunks;
      std::size_t Pos = 0;
      if (Chunks.size() <= 8) {
        while (Pos < Chunks.size() && Chunks[Pos].ChunkIdx < StartChunkIdx)
          ++Pos;
      } else {
        auto It = std::lower_bound(
            Chunks.begin(), Chunks.end(), StartChunkIdx,
            [](const ChunkSlot &S, std::uint32_t Idx) {
              return S.ChunkIdx < Idx;
            });
        Pos = static_cast<std::size_t>(It - Chunks.begin());
      }
      for (; Pos < Chunks.size(); ++Pos) {
        const auto &Slot = Chunks[Pos];
        if (Slot.ChunkIdx > StartChunkIdx) {
          StartSub = 0;
          StartBit = 0;
        }
        std::uint32_t SubMask =
            Slot.Ptr->NonNullMask & (~std::uint32_t{0} << StartSub);
        while (SubMask != 0) {
          const unsigned Sub = static_cast<unsigned>(__builtin_ctz(SubMask));
          SubMask &= (SubMask - 1);
          const Page *P = Slot.Ptr->Pages[Sub];
          const unsigned BitShift =
              (Slot.ChunkIdx == StartChunkIdx && Sub == StartSub) ? StartBit
                                                                  : 0u;
          const unsigned Mask =
              static_cast<unsigned>(P->Present) & (~0u << BitShift);
          if (Mask != 0) {
            const std::size_t Next =
                ((static_cast<std::size_t>(Slot.ChunkIdx) * CHUNK_PAGES + Sub) *
                 PAGE_SIZE) +
                static_cast<std::size_t>(__builtin_ctz(Mask));
            Index = Next < EndIndex ? Next : EndIndex;
            return;
          }
        }
        StartBit = 0;
      }
      Index = EndIndex;
    }

    const CopyOnWriteMap *Owner = nullptr;
    std::size_t Index = 0;
    mutable std::optional<value_type> Cache;
  };

  using iterator = const_iterator;

  class value_proxy {
  public:
    value_proxy(CopyOnWriteMap &Owner, key_type Key)
        : Owner(Owner), Key(std::move(Key)) {}
    value_proxy &operator=(const mapped_type &Value) {
      Owner.set(Key, Value);
      return *this;
    }
    value_proxy &operator=(mapped_type &&Value) {
      Owner.set(Key, std::move(Value));
      return *this;
    }
    operator mapped_type() const {
      auto *Value = Owner.lookup(Key);
      return Value != nullptr ? *Value : mapped_type{};
    }

  private:
    CopyOnWriteMap &Owner;
    key_type Key;
  };

  CopyOnWriteMap() : CopyOnWriteMap(std::make_shared<Universe>()) {}
  explicit CopyOnWriteMap(universe_ptr U)
      : U(U ? std::move(U) : std::make_shared<Universe>()) {}
  CopyOnWriteMap(std::initializer_list<value_type> Init) : CopyOnWriteMap() {
    for (const auto &Entry : Init)
      set(Entry.first, Entry.second);
  }

  CopyOnWriteMap(const CopyOnWriteMap &Other)
      : U(Other.U), Table(Other.Table) {
    if (Table != nullptr)
      Table->RefCount.fetch_add(1, std::memory_order_relaxed);
  }

  CopyOnWriteMap(CopyOnWriteMap &&Other) noexcept
      : U(std::move(Other.U)), Table(Other.Table) {
    Other.Table = nullptr;
  }

  CopyOnWriteMap &operator=(const CopyOnWriteMap &Other) {
    if (this == &Other)
      return *this;
    releaseTable();
    U = Other.U;
    Table = Other.Table;
    if (Table != nullptr)
      Table->RefCount.fetch_add(1, std::memory_order_relaxed);
    return *this;
  }

  CopyOnWriteMap &operator=(CopyOnWriteMap &&Other) noexcept {
    if (this == &Other)
      return *this;
    releaseTable();
    U = std::move(Other.U);
    Table = Other.Table;
    Other.Table = nullptr;
    return *this;
  }

  ~CopyOnWriteMap() { releaseTable(); }

  static universe_ptr makeUniverse() { return std::make_shared<Universe>(); }
  universe_ptr universe() const { return U; }

  std::size_t internIndex(const key_type &Key) const { return U->intern(Key); }
  std::size_t findIndex(const key_type &Key) const { return U->find(Key); }

  bool empty() const {
    if (Table == nullptr || Table->Chunks.empty())
      return true;
    for (const ChunkSlot &S : Table->Chunks) {
      unsigned CM = S.Ptr->NonNullMask;
      while (CM != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
        CM &= (CM - 1);
        if (S.Ptr->Pages[Sub]->Present != 0)
          return false;
      }
    }
    return true;
  }

  std::size_t size() const {
    if (Table == nullptr)
      return 0;
    std::size_t Count = 0;
    for (const ChunkSlot &S : Table->Chunks) {
      unsigned CM = S.Ptr->NonNullMask;
      while (CM != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
        CM &= (CM - 1);
        Count += static_cast<std::size_t>(
            __builtin_popcount(static_cast<unsigned>(S.Ptr->Pages[Sub]->Present)));
      }
    }
    return Count;
  }

  std::size_t count(const key_type &Key) const {
    const auto Index = U->find(Key);
    return Index != Universe::npos && presentAt(Index) ? 1u : 0u;
  }

  const_iterator begin() const { return const_iterator(this, 0); }
  const_iterator end() const { return const_iterator(this, U->Keys.size()); }
  const_iterator begin() { return const_iterator(this, 0); }
  const_iterator end() { return const_iterator(this, U->Keys.size()); }

  const_iterator find(const key_type &Key) const {
    const auto Index = U->find(Key);
    return Index != Universe::npos && presentAt(Index)
               ? const_iterator(this, Index)
               : end();
  }
  const_iterator find(const key_type &Key) {
    return static_cast<const CopyOnWriteMap &>(*this).find(Key);
  }

  const mapped_type *lookupByIndex(std::size_t Index) const {
    if (Table == nullptr)
      return nullptr;
    const std::size_t PageIndex = Index / PAGE_SIZE;
    const Chunk *C =
        Table->findChunk(static_cast<std::uint32_t>(PageIndex / CHUNK_PAGES));
    if (C == nullptr)
      return nullptr;
    const Page *P = C->Pages[PageIndex % CHUNK_PAGES];
    const auto Bit = Index % PAGE_SIZE;
    if (P == nullptr || ((P->Present >> Bit) & 1u) == 0)
      return nullptr;
    return &P->Values[Bit];
  }

  const mapped_type *lookup(const key_type &Key) const {
    const auto Index = U->find(Key);
    return Index != Universe::npos ? lookupByIndex(Index) : nullptr;
  }

  value_proxy operator[](const key_type &Key) {
    return value_proxy(*this, Key);
  }
  const mapped_type &at(const key_type &Key) const {
    auto *Value = lookup(Key);
    assert(Value && "key is not present");
    return *Value;
  }

  void setByIndex(std::size_t Index, const mapped_type &Value) {
    setImplByIndex(Index, Value);
  }
  void setByIndex(std::size_t Index, mapped_type &&Value) {
    setImplByIndex(Index, std::move(Value));
  }

  void set(const key_type &Key, const mapped_type &Value) {
    setImplByIndex(U->intern(Key), Value);
  }
  void set(const key_type &Key, mapped_type &&Value) {
    setImplByIndex(U->intern(Key), std::move(Value));
  }

  std::pair<const_iterator, bool> insert(const value_type &Value) {
    const auto Index = U->intern(Value.first);
    const bool Inserted = !presentAt(Index);
    setImplByIndex(Index, Value.second);
    return {const_iterator(this, Index), Inserted};
  }
  template <typename It> void insert(It Begin, It End) {
    for (; Begin != End; ++Begin)
      set(Begin->first, Begin->second);
  }

  std::size_t eraseByIndex(std::size_t Index) {
    if (!presentAt(Index))
      return 0;
    const std::size_t PageIndex = Index / PAGE_SIZE;
    const std::uint32_t ChunkIdx =
        static_cast<std::uint32_t>(PageIndex / CHUNK_PAGES);
    const std::size_t SubIdx = PageIndex % CHUNK_PAGES;
    ensureMutableTable();
    std::size_t Pos = 0;
    Chunk *ExistingC = Table->findChunkMut(ChunkIdx, Pos);
    Chunk *C = mutableChunkAtPos(Pos);
    (void)ExistingC;
    Page *P = mutablePageInChunk(C, SubIdx);
    P->Present &=
        static_cast<std::uint16_t>(~(std::uint16_t{1} << (Index % PAGE_SIZE)));
    if (P->Present == 0) {
      if (P->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete P;
      C->Pages[SubIdx] = nullptr;
      C->NonNullMask &= ~(std::uint32_t{1} << SubIdx);
      if (C->NonNullMask == 0) {
        if (C->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
          delete C;
        Table->Chunks.erase(Table->Chunks.begin() + Pos);
        if (Table->Chunks.empty())
          releaseTable();
      }
    }
    return 1;
  }

  std::size_t erase(const key_type &Key) {
    const auto Index = U->find(Key);
    if (Index == Universe::npos)
      return 0;
    return eraseByIndex(Index);
  }

  void clear() { releaseTable(); }

  void setMatchingPresent(const std::vector<std::uint16_t> &MaskPages,
                          const mapped_type &NewVal) {
    if (Table == nullptr || MaskPages.empty())
      return;
    const std::size_t MaskSize = MaskPages.size();
    const std::uint32_t MaxChunkIdx =
        static_cast<std::uint32_t>((MaskSize - 1) / CHUNK_PAGES);
    for (std::size_t SlotPos = 0; SlotPos < Table->Chunks.size(); ++SlotPos) {
      const std::uint32_t CIdx = Table->Chunks[SlotPos].ChunkIdx;
      if (CIdx > MaxChunkIdx)
        break;
      const Chunk *C = Table->Chunks[SlotPos].Ptr;
      unsigned CM = C->NonNullMask;
      const std::size_t BasePageIdx =
          static_cast<std::size_t>(CIdx) * CHUNK_PAGES;
      Chunk *MutC = nullptr;
      while (CM != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
        CM &= (CM - 1);
        const std::size_t PageIdx = BasePageIdx + Sub;
        if (PageIdx >= MaskSize)
          break;
        const std::uint16_t Mask = MaskPages[PageIdx];
        if (Mask == 0)
          continue;
        const Page *P = MutC != nullptr ? MutC->Pages[Sub] : C->Pages[Sub];
        unsigned M = static_cast<unsigned>(P->Present) & Mask;
        if (M == 0)
          continue;
        Page *MutP = nullptr;
        while (M != 0) {
          const unsigned Bit = static_cast<unsigned>(__builtin_ctz(M));
          M &= (M - 1);
          const Page *CurP = MutP != nullptr ? MutP : P;
          if (!(CurP->Values[Bit] == NewVal)) {
            if (MutP == nullptr) {
              if (MutC == nullptr) {
                MutC = mutableChunkAtPos(SlotPos);
                C = MutC;
              }
              MutP = mutablePageInChunk(MutC, Sub);
            }
            MutP->Values[Bit] = NewVal;
          }
        }
      }
    }
  }

  void eraseMatchingPresent(const std::vector<std::uint16_t> &MaskPages) {
    if (Table == nullptr || MaskPages.empty())
      return;
    const std::size_t MaskSize = MaskPages.size();
    const std::uint32_t MaxChunkIdx =
        static_cast<std::uint32_t>((MaskSize - 1) / CHUNK_PAGES);
    std::size_t SlotPos = 0;
    while (SlotPos < Table->Chunks.size()) {
      const std::uint32_t CIdx = Table->Chunks[SlotPos].ChunkIdx;
      if (CIdx > MaxChunkIdx)
        break;
      const Chunk *C = Table->Chunks[SlotPos].Ptr;
      unsigned CM = C->NonNullMask;
      const std::size_t BasePageIdx =
          static_cast<std::size_t>(CIdx) * CHUNK_PAGES;
      Chunk *MutC = nullptr;
      bool ChunkRemoved = false;
      while (CM != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
        CM &= (CM - 1);
        const std::size_t PageIdx = BasePageIdx + Sub;
        if (PageIdx >= MaskSize)
          break;
        const std::uint16_t Mask = MaskPages[PageIdx];
        if (Mask == 0)
          continue;
        const Page *P = MutC != nullptr ? MutC->Pages[Sub] : C->Pages[Sub];
        const std::uint16_t Remaining =
            static_cast<std::uint16_t>(P->Present & ~Mask);
        if (Remaining == P->Present)
          continue;
        if (MutC == nullptr) {
          MutC = mutableChunkAtPos(SlotPos);
          C = MutC;
        }
        if (Remaining == 0) {
          if (P->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete const_cast<Page *>(P);
          MutC->Pages[Sub] = nullptr;
          MutC->NonNullMask &= ~(std::uint32_t{1} << Sub);
          if (MutC->NonNullMask == 0) {
            if (MutC->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
              delete MutC;
            Table->Chunks.erase(Table->Chunks.begin() + SlotPos);
            ChunkRemoved = true;
            if (Table->Chunks.empty()) {
              releaseTable();
              return;
            }
            break;
          }
        } else {
          Page *MutP = mutablePageInChunk(MutC, Sub);
          MutP->Present = Remaining;
        }
      }
      if (!ChunkRemoved)
        ++SlotPos;
    }
  }

  static CopyOnWriteMap
  filterByMask(const CopyOnWriteMap &In,
               const std::vector<std::uint16_t> &MaskPages) {
    if (In.Table == nullptr || MaskPages.empty())
      return CopyOnWriteMap(In.U);
    std::size_t MaskSize = MaskPages.size();
    while (MaskSize > 0 && MaskPages[MaskSize - 1] == 0)
      --MaskSize;
    if (MaskSize == 0)
      return CopyOnWriteMap(In.U);
    const std::uint32_t MaxChunkIdx =
        static_cast<std::uint32_t>((MaskSize - 1) / CHUNK_PAGES);
    const auto &InChunks = In.Table->Chunks;
    bool AllKept = true;
    bool AnyKept = false;
    for (const ChunkSlot &S : InChunks) {
      if (S.ChunkIdx > MaxChunkIdx) {
        AllKept = false;
        break;
      }
      const std::size_t BasePageIdx =
          static_cast<std::size_t>(S.ChunkIdx) * CHUNK_PAGES;
      unsigned CM = S.Ptr->NonNullMask;
      while (CM != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
        CM &= (CM - 1);
        const Page *P = S.Ptr->Pages[Sub];
        const std::size_t PageIdx = BasePageIdx + Sub;
        const std::uint16_t Mask =
            PageIdx < MaskSize ? MaskPages[PageIdx] : 0;
        const std::uint16_t KeptMask =
            static_cast<std::uint16_t>(P->Present & Mask);
        if (KeptMask != P->Present)
          AllKept = false;
        if (KeptMask != 0)
          AnyKept = true;
      }
    }
    if (AllKept)
      return In;
    CopyOnWriteMap Out(In.U);
    if (!AnyKept)
      return Out;
    Out.ensureMutableTable();
    for (const ChunkSlot &S : InChunks) {
      if (S.ChunkIdx > MaxChunkIdx)
        break;
      const std::size_t BasePageIdx =
          static_cast<std::size_t>(S.ChunkIdx) * CHUNK_PAGES;
      bool ChunkAllKept = true;
      std::uint32_t KeptSubMask = 0;
      unsigned CM = S.Ptr->NonNullMask;
      while (CM != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
        CM &= (CM - 1);
        const Page *P = S.Ptr->Pages[Sub];
        const std::size_t PageIdx = BasePageIdx + Sub;
        const std::uint16_t Mask =
            PageIdx < MaskSize ? MaskPages[PageIdx] : 0;
        const std::uint16_t KeptMask =
            static_cast<std::uint16_t>(P->Present & Mask);
        if (KeptMask != P->Present)
          ChunkAllKept = false;
        if (KeptMask != 0)
          KeptSubMask |= (std::uint32_t{1} << Sub);
      }
      if (KeptSubMask == 0)
        continue;
      if (ChunkAllKept) {
        S.Ptr->RefCount.fetch_add(1, std::memory_order_relaxed);
        Out.Table->Chunks.push_back(S);
      } else {
        Chunk *NewC = new Chunk();
        NewC->NonNullMask = KeptSubMask;
        unsigned KM = KeptSubMask;
        while (KM != 0) {
          const unsigned Sub = static_cast<unsigned>(__builtin_ctz(KM));
          KM &= (KM - 1);
          Page *P = S.Ptr->Pages[Sub];
          const std::size_t PageIdx = BasePageIdx + Sub;
          const std::uint16_t KeptMask =
              static_cast<std::uint16_t>(P->Present & MaskPages[PageIdx]);
          if (KeptMask == P->Present) {
            P->RefCount.fetch_add(1, std::memory_order_relaxed);
            NewC->Pages[Sub] = P;
          } else {
            Page *NewP = new Page();
            NewP->Present = KeptMask;
            unsigned M = KeptMask;
            while (M != 0) {
              const unsigned Bit = static_cast<unsigned>(__builtin_ctz(M));
              M &= (M - 1);
              NewP->Values[Bit] = P->Values[Bit];
            }
            NewC->Pages[Sub] = NewP;
          }
        }
        Out.Table->Chunks.push_back(ChunkSlot{S.ChunkIdx, NewC});
      }
    }
    return Out;
  }

  template <typename JoinValueFn>
  static CopyOnWriteMap joinWithFn(const CopyOnWriteMap &Lhs,
                                   const CopyOnWriteMap &Rhs,
                                   JoinValueFn &&JoinValue) {
    if (Lhs.Table == Rhs.Table && Lhs.U == Rhs.U)
      return Lhs;
    if (Lhs.Table == nullptr)
      return Rhs;
    if (Rhs.Table == nullptr)
      return Lhs;
    if (Lhs.U != Rhs.U) {
      if (Lhs.empty())
        return Rhs;
      if (Rhs.empty())
        return Lhs;
      CopyOnWriteMap Out = Lhs;
      for (const auto &Entry : Rhs) {
        if (const auto *Existing = Out.lookup(Entry.first)) {
          auto Joined = JoinValue(*Existing, Entry.second);
          if (!(*Existing == Joined))
            Out.set(Entry.first, std::move(Joined));
        } else {
          Out.set(Entry.first, Entry.second);
        }
      }
      return Out;
    }

    if (Lhs.Table == Rhs.Table)
      return Lhs;
    if (Lhs.empty())
      return Rhs;
    if (Rhs.empty())
      return Lhs;

    CopyOnWriteMap Out = Lhs;
    const auto &LChunks = Lhs.Table->Chunks;
    const auto &RChunks = Rhs.Table->Chunks;
    const std::size_t LSize = LChunks.size();
    const std::size_t RSize = RChunks.size();
    std::size_t I = 0;
    std::size_t J = 0;
    std::size_t OutPos = 0;
    while (I < LSize && J < RSize) {
      const std::uint32_t LCIdx = LChunks[I].ChunkIdx;
      const std::uint32_t RCIdx = RChunks[J].ChunkIdx;
      if (LCIdx < RCIdx) {
        ++I;
        ++OutPos;
      } else if (RCIdx < LCIdx) {
        Out.ensureMutableTable();
        Chunk *RC = RChunks[J].Ptr;
        RC->RefCount.fetch_add(1, std::memory_order_relaxed);
        Out.Table->Chunks.insert(Out.Table->Chunks.begin() + OutPos,
                                 ChunkSlot{RCIdx, RC});
        ++J;
        ++OutPos;
      } else {
        const Chunk *LC = LChunks[I].Ptr;
        Chunk *RC = RChunks[J].Ptr;
        if (LC != RC) {
          Chunk *MutC = nullptr;
          unsigned CM = RC->NonNullMask;
          while (CM != 0) {
            const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
            CM &= (CM - 1);
            Page *RP = RC->Pages[Sub];
            const Page *LP = LC->Pages[Sub];
            if (LP == RP)
              continue;
            if (LP == nullptr || LP->Present == 0) {
              if (MutC == nullptr) {
                MutC = Out.mutableChunkAtPos(OutPos);
              }
              if (MutC->Pages[Sub] != nullptr &&
                  MutC->Pages[Sub]->RefCount.fetch_sub(
                      1, std::memory_order_acq_rel) == 1) {
                delete MutC->Pages[Sub];
              }
              RP->RefCount.fetch_add(1, std::memory_order_relaxed);
              MutC->Pages[Sub] = RP;
              MutC->NonNullMask |= (std::uint32_t{1} << Sub);
              continue;
            }
            Page *MutP = nullptr;
            unsigned M = RP->Present;
            while (M != 0) {
              const unsigned Bit = static_cast<unsigned>(__builtin_ctz(M));
              M &= (M - 1);
              const bool InL = ((LP->Present >> Bit) & 1u) != 0;
              mapped_type Joined = InL ? JoinValue(LP->Values[Bit], RP->Values[Bit])
                                       : RP->Values[Bit];
              if (!InL || !(LP->Values[Bit] == Joined)) {
                if (MutP == nullptr) {
                  if (MutC == nullptr) {
                    MutC = Out.mutableChunkAtPos(OutPos);
                  }
                  MutP = Out.mutablePageInChunk(MutC, Sub);
                }
                MutP->Values[Bit] = std::move(Joined);
                MutP->Present |=
                    static_cast<std::uint16_t>(std::uint16_t{1} << Bit);
              }
            }
          }
        }
        ++I;
        ++J;
        ++OutPos;
      }
    }
    if (J < RSize) {
      Out.ensureMutableTable();
      for (; J < RSize; ++J) {
        Chunk *RC = RChunks[J].Ptr;
        RC->RefCount.fetch_add(1, std::memory_order_relaxed);
        Out.Table->Chunks.push_back(ChunkSlot{RChunks[J].ChunkIdx, RC});
      }
    }
    return Out;
  }

  template <typename ValueEqFn>
  static bool equalWithDefault(const CopyOnWriteMap &Lhs,
                               const CopyOnWriteMap &Rhs,
                               const mapped_type &DefaultVal,
                               ValueEqFn &&ValEq) {
    if (Lhs.Table == Rhs.Table && (Lhs.Table == nullptr || Lhs.U == Rhs.U))
      return true;
    if (Lhs.U != Rhs.U) {
      if (Lhs.Table == nullptr || Lhs.empty()) {
        for (const auto &Entry : Rhs) {
          if (!ValEq(Entry.second, DefaultVal))
            return false;
        }
        return true;
      }
      if (Rhs.Table == nullptr || Rhs.empty()) {
        for (const auto &Entry : Lhs) {
          if (!ValEq(Entry.second, DefaultVal))
            return false;
        }
        return true;
      }
      for (const auto &Entry : Lhs) {
        const auto *RVal = Rhs.lookup(Entry.first);
        if (RVal == nullptr) {
          if (!ValEq(Entry.second, DefaultVal))
            return false;
          continue;
        }
        if (!ValEq(Entry.second, *RVal))
          return false;
      }
      for (const auto &Entry : Rhs) {
        if (Lhs.lookup(Entry.first) == nullptr &&
            !ValEq(Entry.second, DefaultVal))
          return false;
      }
      return true;
    }

    if (Lhs.Table == Rhs.Table)
      return true;
    auto pageEq = [&](const Page *LP, const Page *RP) -> bool {
      if (LP == RP)
        return true;
      const unsigned LM = LP != nullptr ? LP->Present : 0;
      const unsigned RM = RP != nullptr ? RP->Present : 0;
      unsigned Both = LM & RM;
      while (Both != 0) {
        const unsigned Bit = static_cast<unsigned>(__builtin_ctz(Both));
        Both &= (Both - 1);
        if (!ValEq(LP->Values[Bit], RP->Values[Bit]))
          return false;
      }
      unsigned OnlyL = LM & ~RM;
      while (OnlyL != 0) {
        const unsigned Bit = static_cast<unsigned>(__builtin_ctz(OnlyL));
        OnlyL &= (OnlyL - 1);
        if (!ValEq(LP->Values[Bit], DefaultVal))
          return false;
      }
      unsigned OnlyR = RM & ~LM;
      while (OnlyR != 0) {
        const unsigned Bit = static_cast<unsigned>(__builtin_ctz(OnlyR));
        OnlyR &= (OnlyR - 1);
        if (!ValEq(DefaultVal, RP->Values[Bit]))
          return false;
      }
      return true;
    };
    auto chunkEqDefault = [&](const Chunk *C, bool LhsIsChunk) -> bool {
      unsigned CM = C->NonNullMask;
      while (CM != 0) {
        const unsigned Sub = static_cast<unsigned>(__builtin_ctz(CM));
        CM &= (CM - 1);
        const Page *P = C->Pages[Sub];
        unsigned M = P->Present;
        while (M != 0) {
          const unsigned Bit = static_cast<unsigned>(__builtin_ctz(M));
          M &= (M - 1);
          const bool Match = LhsIsChunk ? ValEq(P->Values[Bit], DefaultVal)
                                        : ValEq(DefaultVal, P->Values[Bit]);
          if (!Match)
            return false;
        }
      }
      return true;
    };

    static const llvm::SmallVector<ChunkSlot, 4> EmptyChunks;
    const auto &LChunks = Lhs.Table != nullptr ? Lhs.Table->Chunks : EmptyChunks;
    const auto &RChunks = Rhs.Table != nullptr ? Rhs.Table->Chunks : EmptyChunks;
    const std::size_t LSize = LChunks.size();
    const std::size_t RSize = RChunks.size();
    std::size_t I = 0;
    std::size_t J = 0;
    while (I < LSize && J < RSize) {
      const std::uint32_t LIdx = LChunks[I].ChunkIdx;
      const std::uint32_t RIdx = RChunks[J].ChunkIdx;
      if (LIdx < RIdx) {
        if (!chunkEqDefault(LChunks[I].Ptr, true))
          return false;
        ++I;
      } else if (RIdx < LIdx) {
        if (!chunkEqDefault(RChunks[J].Ptr, false))
          return false;
        ++J;
      } else {
        const Chunk *LC = LChunks[I].Ptr;
        const Chunk *RC = RChunks[J].Ptr;
        if (LC != RC) {
          unsigned BothC = LC->NonNullMask & RC->NonNullMask;
          while (BothC != 0) {
            const unsigned Sub = static_cast<unsigned>(__builtin_ctz(BothC));
            BothC &= (BothC - 1);
            if (!pageEq(LC->Pages[Sub], RC->Pages[Sub]))
              return false;
          }
          unsigned OnlyLC = LC->NonNullMask & ~RC->NonNullMask;
          while (OnlyLC != 0) {
            const unsigned Sub = static_cast<unsigned>(__builtin_ctz(OnlyLC));
            OnlyLC &= (OnlyLC - 1);
            if (!pageEq(LC->Pages[Sub], nullptr))
              return false;
          }
          unsigned OnlyRC = RC->NonNullMask & ~LC->NonNullMask;
          while (OnlyRC != 0) {
            const unsigned Sub = static_cast<unsigned>(__builtin_ctz(OnlyRC));
            OnlyRC &= (OnlyRC - 1);
            if (!pageEq(nullptr, RC->Pages[Sub]))
              return false;
          }
        }
        ++I;
        ++J;
      }
    }
    for (; I < LSize; ++I) {
      if (!chunkEqDefault(LChunks[I].Ptr, true))
        return false;
    }
    for (; J < RSize; ++J) {
      if (!chunkEqDefault(RChunks[J].Ptr, false))
        return false;
    }
    return true;
  }

private:
  void releaseTable() noexcept {
    if (Table != nullptr) {
      PageTable *T = Table;
      Table = nullptr;
      if (T->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete T;
    }
  }

  void ensureMutableTable() {
    if (Table == nullptr) {
      Table = new PageTable();
    } else if (Table->RefCount.load(std::memory_order_acquire) != 1) {
      PageTable *NewT = new PageTable(*Table);
      releaseTable();
      Table = NewT;
    }
  }

  Chunk *mutableChunkAtPos(std::size_t SlotPos) {
    ensureMutableTable();
    Chunk *C = Table->Chunks[SlotPos].Ptr;
    if (C->RefCount.load(std::memory_order_acquire) != 1) {
      Chunk *NewC = new Chunk(*C);
      if (C->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete C;
      Table->Chunks[SlotPos].Ptr = NewC;
      return NewC;
    }
    return C;
  }

  Chunk *mutableChunk(std::uint32_t ChunkIdx) {
    ensureMutableTable();
    std::size_t Pos = 0;
    Chunk *Existing = Table->findChunkMut(ChunkIdx, Pos);
    if (Existing == nullptr) {
      Chunk *NewC = new Chunk();
      Table->Chunks.insert(Table->Chunks.begin() + Pos,
                           ChunkSlot{ChunkIdx, NewC});
      return NewC;
    }
    if (Existing->RefCount.load(std::memory_order_acquire) != 1) {
      Chunk *NewC = new Chunk(*Existing);
      if (Existing->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete Existing;
      Table->Chunks[Pos].Ptr = NewC;
      return NewC;
    }
    return Existing;
  }

  Page *mutablePageInChunk(Chunk *C, std::size_t SubIdx) {
    Page *&P = C->Pages[SubIdx];
    if (P == nullptr) {
      P = new Page();
      C->NonNullMask |= (std::uint32_t{1} << SubIdx);
    } else if (P->RefCount.load(std::memory_order_acquire) != 1) {
      Page *NewP = new Page();
      NewP->Present = P->Present;
      NewP->Values = P->Values;
      if (P->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete P;
      P = NewP;
    }
    return P;
  }

  bool presentAt(std::size_t Index) const {
    if (Table == nullptr)
      return false;
    const std::size_t PageIndex = Index / PAGE_SIZE;
    const Chunk *C =
        Table->findChunk(static_cast<std::uint32_t>(PageIndex / CHUNK_PAGES));
    if (C == nullptr)
      return false;
    const Page *P = C->Pages[PageIndex % CHUNK_PAGES];
    return P != nullptr &&
           ((P->Present >> (Index % PAGE_SIZE)) & 1u) != 0;
  }
  const mapped_type &valueAt(std::size_t Index) const {
    const std::size_t PageIndex = Index / PAGE_SIZE;
    const Chunk *C =
        Table->findChunk(static_cast<std::uint32_t>(PageIndex / CHUNK_PAGES));
    return C->Pages[PageIndex % CHUNK_PAGES]->Values[Index % PAGE_SIZE];
  }

  Page *mutablePage(std::size_t PageIndex) {
    Chunk *C = mutableChunk(static_cast<std::uint32_t>(PageIndex / CHUNK_PAGES));
    return mutablePageInChunk(C, PageIndex % CHUNK_PAGES);
  }

  template <typename V>
  void setImplByIndex(std::size_t Index, V &&Value) {
    if (const mapped_type *Existing = lookupByIndex(Index)) {
      if (*Existing == Value)
        return;
    }
    Page *P = mutablePage(Index / PAGE_SIZE);
    const std::size_t Bit = Index % PAGE_SIZE;
    P->Values[Bit] = std::forward<V>(Value);
    P->Present |= static_cast<std::uint16_t>(std::uint16_t{1} << Bit);
  }

  universe_ptr U;
  PageTable *Table = nullptr;
};

} // namespace elimination
