#pragma once

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace util {

namespace detail {

template <typename PtrT> class PriorityPointerSet {
  static_assert(std::is_pointer_v<PtrT>, "PriorityPointerSet requires pointer");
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

// This worklist implementation is a priority queue with an additional set to
// help remove duplicate entries.
template <typename T, typename Compare = std::less<T>,
          typename Hasher = std::hash<T>>
class PriorityWorkList {
public:
  using ElemType = T;

private:
  static constexpr bool kUsePointerSet =
      std::is_pointer_v<ElemType> &&
      std::is_same_v<Hasher, std::hash<ElemType>>;
  using SetType =
      std::conditional_t<kUsePointerSet, detail::PriorityPointerSet<ElemType>,
                         std::unordered_set<ElemType, Hasher>>;

  // Binary max-heap stored contiguously with explicit siftUp/siftDown so
  // peek() can fast-path unique priorities in O(k log k) and fall back to
  // exact tie-preserving simulation when priority ties occur.
  std::vector<ElemType> heap;
  Compare comp;
  // Avoid duplicate entries in the priority queue.
  SetType set;

  void siftUp(std::size_t idx) {
    ElemType val = std::move(heap[idx]);
    while (idx > 0) {
      const std::size_t parent = (idx - 1) >> 1;
      if (!comp(heap[parent], val))
        break;
      heap[idx] = std::move(heap[parent]);
      idx = parent;
    }
    heap[idx] = std::move(val);
  }

  void siftDown(std::vector<ElemType> &h, std::size_t idx, std::size_t n) const {
    ElemType val = std::move(h[idx]);
    while (true) {
      std::size_t child = (idx << 1) + 1;
      if (child >= n)
        break;
      if (child + 1 < n && comp(h[child], h[child + 1]))
        ++child;
      if (!comp(val, h[child]))
        break;
      h[idx] = std::move(h[child]);
      idx = child;
    }
    h[idx] = std::move(val);
  }

public:
  PriorityWorkList() = default;
  explicit PriorityWorkList(const Compare &cmp) : comp(cmp) {}

  bool enqueue(ElemType elem) {
    if constexpr (kUsePointerSet) {
      if (!set.insert(elem))
        return false;
    } else {
      if (!set.insert(elem).second)
        return false;
    }
    heap.push_back(std::move(elem));
    siftUp(heap.size() - 1);
    return true;
  }

  ElemType dequeue() {
    assert(!heap.empty() && "Trying to dequeue an empty queue!");
    ElemType ret = std::move(heap.front());
    if (heap.size() > 1) {
      heap.front() = std::move(heap.back());
      heap.pop_back();
      siftDown(heap, 0, heap.size());
    } else {
      heap.pop_back();
    }
    set.erase(ret);
    return ret;
  }

  ElemType front() const {
    assert(!heap.empty() && "Trying to dequeue an empty queue!");
    return heap.front();
  }

  bool empty() const { return heap.empty(); }

  // Preview up to `limit` elements in exact dequeue() order (including priority
  // ties) without copying the full heap when limit << heap.size().
  std::vector<ElemType> peek(std::size_t limit) const {
    std::vector<ElemType> result;
    if (!limit || heap.empty())
      return result;
    if (limit == 1) {
      result.push_back(heap.front());
      return result;
    }

    const std::size_t k = std::min(limit, heap.size());
    result.reserve(k);

    // Fast O(k log k) best-first heap scan when top-k elements have strictly
    // distinct priorities (zero heap copy, zero hash table). If any priority
    // tie is encountered in the frontier, fall back to exact siftDown replay.
    {
      llvm::SmallVector<std::size_t, 64> frontier;
      auto idxLess = [&](std::size_t a, std::size_t b) {
        return comp(heap[a], heap[b]);
      };
      frontier.push_back(0);
      bool hasTie = false;
      while (result.size() < k) {
        std::pop_heap(frontier.begin(), frontier.end(), idxLess);
        const std::size_t idx = frontier.back();
        frontier.pop_back();
        const std::size_t left = (idx << 1) + 1;
        if (left < heap.size()) {
          frontier.push_back(left);
          std::push_heap(frontier.begin(), frontier.end(), idxLess);
          const std::size_t right = left + 1;
          if (right < heap.size()) {
            frontier.push_back(right);
            std::push_heap(frontier.begin(), frontier.end(), idxLess);
          }
        }
        if (!frontier.empty() && !comp(heap[frontier.front()], heap[idx])) {
          hasTie = true;
          break;
        }
        result.push_back(heap[idx]);
      }
      if (!hasTie)
        return result;
      result.clear();
    }

    if (k * 4 >= heap.size() || heap.size() <= 4096) {
      auto pending = heap;
      while (result.size() < k) {
        result.push_back(std::move(pending.front()));
        if (pending.size() > 1) {
          pending.front() = std::move(pending.back());
          pending.pop_back();
          siftDown(pending, 0, pending.size());
        } else {
          pending.pop_back();
        }
      }
      return result;
    }

    // Sparse overlay over the read-only heap: O(k log N) time & space, exact
    // same siftDown comparisons and tie-breaking as dequeue().
    llvm::DenseMap<std::size_t, ElemType> overlay;
    overlay.reserve(k * 20);
    auto readAt = [&](std::size_t idx) -> ElemType {
      auto it = overlay.find(idx);
      return it != overlay.end() ? it->second : heap[idx];
    };

    std::size_t n = heap.size();
    while (result.size() < k) {
      result.push_back(readAt(0));
      if (result.size() == k)
        break;
      --n;
      ElemType val = readAt(n);
      std::size_t idx = 0;
      while (true) {
        std::size_t child = (idx << 1) + 1;
        if (child >= n)
          break;
        ElemType childVal = readAt(child);
        if (child + 1 < n) {
          ElemType rightVal = readAt(child + 1);
          if (comp(childVal, rightVal)) {
            ++child;
            childVal = std::move(rightVal);
          }
        }
        if (!comp(val, childVal))
          break;
        overlay[idx] = std::move(childVal);
        idx = child;
      }
      overlay[idx] = std::move(val);
    }
    return result;
  }
};

} // namespace util
