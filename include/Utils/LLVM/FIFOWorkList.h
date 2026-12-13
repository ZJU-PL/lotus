#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace util {

namespace detail {

// Flat open-addressed pointer hash set with backward-shift deletion.
// Avoids node allocations, tombstone accumulation across long enqueue/dequeue
// runs, and alignment-induced hash collisions (e.g. 4-byte aligned pointers).
template <typename PtrT> class PointerWorkListSet {
  static_assert(std::is_pointer_v<PtrT>, "PointerWorkListSet requires pointer");
  static constexpr uintptr_t kEmpty = ~uintptr_t(0);

  std::vector<uintptr_t> table;
  std::size_t count = 0;
  unsigned shift = 64;

  std::size_t hashSlot(uintptr_t key) const noexcept {
    uint64_t x = static_cast<uint64_t>(key);
    x ^= x >> 16;
    return static_cast<std::size_t>((x * 11400714819323198485ULL) >> shift);
  }

  void rehash(std::size_t newCap) {
    std::vector<uintptr_t> newTable(newCap, kEmpty);
    unsigned log2Cap = 0;
    for (std::size_t tmp = newCap; tmp > 1; tmp >>= 1)
      ++log2Cap;
    shift = 64 - log2Cap;
    const std::size_t mask = newCap - 1;
    for (uintptr_t key : table) {
      if (key == kEmpty)
        continue;
      std::size_t pos = hashSlot(key);
      while (newTable[pos] != kEmpty)
        pos = (pos + 1) & mask;
      newTable[pos] = key;
    }
    table.swap(newTable);
  }

public:
  bool insert(PtrT elem) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(elem);
    if ((count + 1) * 2 > table.size())
      rehash(table.empty() ? 16 : table.size() * 2);
    const std::size_t mask = table.size() - 1;
    std::size_t pos = hashSlot(key);
    while (true) {
      const uintptr_t cur = table[pos];
      if (cur == kEmpty) {
        table[pos] = key;
        ++count;
        return true;
      }
      if (cur == key)
        return false;
      pos = (pos + 1) & mask;
    }
  }

  void erase(PtrT elem) {
    if (count == 0)
      return;
    const uintptr_t key = reinterpret_cast<uintptr_t>(elem);
    const std::size_t mask = table.size() - 1;
    std::size_t pos = hashSlot(key);
    while (true) {
      const uintptr_t cur = table[pos];
      if (cur == kEmpty)
        return;
      if (cur == key)
        break;
      pos = (pos + 1) & mask;
    }
    std::size_t hole = pos;
    std::size_t next = (hole + 1) & mask;
    while (table[next] != kEmpty) {
      const std::size_t ideal = hashSlot(table[next]);
      if (((next - ideal) & mask) >= ((next - hole) & mask)) {
        table[hole] = table[next];
        hole = next;
      }
      next = (next + 1) & mask;
    }
    table[hole] = kEmpty;
    --count;
  }
};

} // namespace detail

// This worklist implementation is a simple FIFO queue with an additional set to
// help remove duplicate entries.
template <typename T, typename Hasher = std::hash<T>> class FIFOWorkList {
public:
  using ElemType = T;

private:
  static constexpr bool kUsePointerSet =
      std::is_pointer_v<ElemType> &&
      std::is_same_v<Hasher, std::hash<ElemType>>;
  using SetType =
      std::conditional_t<kUsePointerSet, detail::PointerWorkListSet<ElemType>,
                         std::unordered_set<ElemType, Hasher>>;

  // Backing deque allows O(min(limit, N)) non-copying peek().
  std::deque<ElemType> list;
  // Avoid duplicate entries in FIFO queue.
  SetType set;

public:
  FIFOWorkList() = default;

  bool enqueue(ElemType elem) {
    if constexpr (kUsePointerSet) {
      if (!set.insert(elem))
        return false;
    } else {
      if (!set.insert(elem).second)
        return false;
    }
    list.push_back(std::move(elem));
    return true;
  }

  ElemType dequeue() {
    assert(!list.empty() && "Trying to dequeue an empty queue!");
    ElemType ret = std::move(list.front());
    list.pop_front();
    set.erase(ret);
    return ret;
  }

  ElemType front() const {
    assert(!list.empty() && "Trying to dequeue an empty queue!");
    return list.front();
  }

  bool empty() const { return list.empty(); }

  // Preview up to `limit` front elements in O(min(limit, N)) without copying
  // the queue or hash set.
  std::vector<ElemType> peek(std::size_t limit) const {
    std::vector<ElemType> result;
    if (!limit || list.empty())
      return result;
    const std::size_t count = std::min(limit, list.size());
    result.reserve(count);
    auto it = list.begin();
    for (std::size_t i = 0; i < count; ++i, ++it) {
      result.push_back(*it);
    }
    return result;
  }
};

} // namespace util
