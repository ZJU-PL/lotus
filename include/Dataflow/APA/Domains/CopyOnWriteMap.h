#pragma once

#include "llvm/ADT/DenseMap.h"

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

    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
  };

  using universe_ptr = std::shared_ptr<Universe>;

private:
  struct Page {
    mutable std::atomic<std::uint32_t> RefCount{1};
    std::uint16_t Present = 0;
    std::array<mapped_type, PAGE_SIZE> Values{};
  };

  struct PageTable {
    mutable std::atomic<std::uint32_t> RefCount{1};
    std::vector<Page *> Pages;

    PageTable() = default;
    PageTable(const PageTable &Other) : Pages(Other.Pages) {
      for (Page *P : Pages) {
        if (P != nullptr)
          P->RefCount.fetch_add(1, std::memory_order_relaxed);
      }
    }
    ~PageTable() {
      for (Page *P : Pages) {
        if (P != nullptr &&
            P->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
          delete P;
        }
      }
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
      if (!Owner->Table) {
        Index = EndIndex;
        return;
      }
      const std::size_t Limit =
          std::min(EndIndex, Owner->Table->Pages.size() * PAGE_SIZE);
      if (Index >= Limit) {
        Index = EndIndex;
        return;
      }
      std::size_t PageIdx = Index / PAGE_SIZE;
      unsigned Bit = static_cast<unsigned>(Index % PAGE_SIZE);
      const auto &Pages = Owner->Table->Pages;
      while (PageIdx < Pages.size()) {
        const Page *P = Pages[PageIdx];
        if (P != nullptr) {
          const unsigned Mask =
              static_cast<unsigned>(P->Present) & (~0u << Bit);
          if (Mask != 0) {
            const std::size_t Next =
                PageIdx * PAGE_SIZE + static_cast<std::size_t>(__builtin_ctz(Mask));
            Index = Next < Limit ? Next : EndIndex;
            return;
          }
        }
        ++PageIdx;
        Bit = 0;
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
    if (Table == nullptr)
      return true;
    for (const Page *P : Table->Pages) {
      if (P != nullptr && P->Present != 0)
        return false;
    }
    return true;
  }

  std::size_t size() const {
    if (Table == nullptr)
      return 0;
    std::size_t Count = 0;
    for (const Page *P : Table->Pages) {
      if (P != nullptr)
        Count += static_cast<std::size_t>(
            __builtin_popcount(static_cast<unsigned>(P->Present)));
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
    const auto PageIndex = Index / PAGE_SIZE;
    if (PageIndex >= Table->Pages.size())
      return nullptr;
    const Page *P = Table->Pages[PageIndex];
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
    Page *P = mutablePage(Index / PAGE_SIZE);
    P->Present &= static_cast<std::uint16_t>(~(std::uint16_t{1} << (Index % PAGE_SIZE)));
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
    const std::size_t Limit = std::min(Table->Pages.size(), MaskPages.size());
    for (std::size_t PageIdx = 0; PageIdx < Limit; ++PageIdx) {
      const Page *P = Table->Pages[PageIdx];
      if (P == nullptr)
        continue;
      unsigned M = static_cast<unsigned>(P->Present) & MaskPages[PageIdx];
      if (M == 0)
        continue;
      Page *MutP = nullptr;
      while (M != 0) {
        const unsigned Bit = static_cast<unsigned>(__builtin_ctz(M));
        M &= (M - 1);
        const Page *CurP = MutP != nullptr ? MutP : P;
        if (!(CurP->Values[Bit] == NewVal)) {
          if (MutP == nullptr)
            MutP = mutablePage(PageIdx);
          MutP->Values[Bit] = NewVal;
        }
      }
    }
  }

  static CopyOnWriteMap
  filterByMask(const CopyOnWriteMap &In,
               const std::vector<std::uint16_t> &MaskPages) {
    CopyOnWriteMap Out(In.U);
    if (In.Table == nullptr || MaskPages.empty())
      return Out;
    const std::size_t Limit = std::min(In.Table->Pages.size(), MaskPages.size());
    for (std::size_t PageIdx = 0; PageIdx < Limit; ++PageIdx) {
      Page *P = In.Table->Pages[PageIdx];
      if (P == nullptr)
        continue;
      const std::uint16_t KeptMask =
          static_cast<std::uint16_t>(P->Present & MaskPages[PageIdx]);
      if (KeptMask == 0)
        continue;
      Out.ensureMutableTable(Limit);
      if (KeptMask == P->Present) {
        P->RefCount.fetch_add(1, std::memory_order_relaxed);
        Out.Table->Pages[PageIdx] = const_cast<Page *>(P);
      } else {
        Page *NewP = new Page();
        NewP->Present = KeptMask;
        unsigned M = KeptMask;
        while (M != 0) {
          const unsigned Bit = static_cast<unsigned>(__builtin_ctz(M));
          M &= (M - 1);
          NewP->Values[Bit] = P->Values[Bit];
        }
        Out.Table->Pages[PageIdx] = NewP;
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
    const std::size_t RPages = Rhs.Table->Pages.size();
    const std::size_t LPages = Lhs.Table->Pages.size();
    const std::size_t MaxPages = std::max(LPages, RPages);

    for (std::size_t PageIdx = 0; PageIdx < RPages; ++PageIdx) {
      Page *RP = Rhs.Table->Pages[PageIdx];
      if (RP == nullptr || RP->Present == 0)
        continue;
      const Page *LP = PageIdx < LPages ? Lhs.Table->Pages[PageIdx] : nullptr;
      if (LP == RP)
        continue;
      if (LP == nullptr || LP->Present == 0) {
        Out.ensureMutableTable(MaxPages);
        if (Out.Table->Pages[PageIdx] != nullptr &&
            Out.Table->Pages[PageIdx]->RefCount.fetch_sub(
                1, std::memory_order_acq_rel) == 1) {
          delete Out.Table->Pages[PageIdx];
        }
        RP->RefCount.fetch_add(1, std::memory_order_relaxed);
        Out.Table->Pages[PageIdx] = RP;
        continue;
      }

      Page *MutP = nullptr;
      unsigned M = RP->Present;
      while (M != 0) {
        const unsigned Bit = static_cast<unsigned>(__builtin_ctz(M));
        M &= (M - 1);
        const bool InL = ((LP->Present >> Bit) & 1u) != 0;
        mapped_type Joined =
            InL ? JoinValue(LP->Values[Bit], RP->Values[Bit]) : RP->Values[Bit];
        if (!InL || !(LP->Values[Bit] == Joined)) {
          if (MutP == nullptr) {
            Out.ensureMutableTable(MaxPages);
            MutP = Out.mutablePage(PageIdx);
          }
          MutP->Values[Bit] = std::move(Joined);
          MutP->Present |= static_cast<std::uint16_t>(std::uint16_t{1} << Bit);
        }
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
    const std::size_t LPages = Lhs.Table != nullptr ? Lhs.Table->Pages.size() : 0;
    const std::size_t RPages = Rhs.Table != nullptr ? Rhs.Table->Pages.size() : 0;
    const std::size_t MaxPages = std::max(LPages, RPages);
    for (std::size_t PageIdx = 0; PageIdx < MaxPages; ++PageIdx) {
      const Page *LP = PageIdx < LPages ? Lhs.Table->Pages[PageIdx] : nullptr;
      const Page *RP = PageIdx < RPages ? Rhs.Table->Pages[PageIdx] : nullptr;
      if (LP == RP)
        continue;
      const unsigned LM = LP != nullptr ? LP->Present : 0;
      const unsigned RM = RP != nullptr ? RP->Present : 0;
      unsigned All = LM | RM;
      while (All != 0) {
        const unsigned Bit = static_cast<unsigned>(__builtin_ctz(All));
        All &= (All - 1);
        const mapped_type &LV =
            ((LM >> Bit) & 1u) != 0 ? LP->Values[Bit] : DefaultVal;
        const mapped_type &RV =
            ((RM >> Bit) & 1u) != 0 ? RP->Values[Bit] : DefaultVal;
        if (!ValEq(LV, RV))
          return false;
      }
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

  void ensureMutableTable(std::size_t MinPages) {
    if (Table == nullptr) {
      Table = new PageTable();
    } else if (Table->RefCount.load(std::memory_order_acquire) != 1) {
      PageTable *NewT = new PageTable(*Table);
      releaseTable();
      Table = NewT;
    }
    if (Table->Pages.size() < MinPages)
      Table->Pages.resize(MinPages, nullptr);
  }

  bool presentAt(std::size_t Index) const {
    if (Table == nullptr)
      return false;
    const auto PageIndex = Index / PAGE_SIZE;
    return PageIndex < Table->Pages.size() && Table->Pages[PageIndex] != nullptr &&
           ((Table->Pages[PageIndex]->Present >> (Index % PAGE_SIZE)) & 1u) != 0;
  }
  const mapped_type &valueAt(std::size_t Index) const {
    return Table->Pages[Index / PAGE_SIZE]->Values[Index % PAGE_SIZE];
  }

  Page *mutablePage(std::size_t PageIndex) {
    ensureMutableTable(PageIndex + 1);
    Page *&P = Table->Pages[PageIndex];
    if (P == nullptr) {
      P = new Page();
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
