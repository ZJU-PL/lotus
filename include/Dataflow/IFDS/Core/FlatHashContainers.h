/*
 * Compact Open-Addressed Hash Containers for IFDS/IDE Solvers
 *
 * Designed for insert-heavy tabulation workloads with zero per-element heap
 * allocations, small-set inline optimization, and fast integer/packed keys.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

namespace ifds {
namespace detail {

inline uint64_t mix_u64(uint64_t x) noexcept {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

inline uint64_t nonzero_hash(uint64_t h) noexcept {
  uint64_t mixed = mix_u64(h);
  return mixed == 0 ? 1ULL : mixed;
}

} // namespace detail

/// Compact set of uint32_t IDs (valid range: 0 .. UINT32_MAX - 1).
/// Uses inline linear storage for <= 4 elements before switching to an
/// open-addressed power-of-2 hash table.
class FlatU32Set {
public:
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();

  FlatU32Set() = default;

  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() noexcept {
    m_size = 0;
    if (!m_slots.empty()) {
      std::fill(m_slots.begin(), m_slots.end(), kEmpty);
    }
  }

  bool contains(uint32_t v) const noexcept {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        if (m_inline[i] == v)
          return true;
      }
      return false;
    }
    const uint32_t mask = static_cast<uint32_t>(m_slots.size() - 1);
    uint32_t idx = static_cast<uint32_t>(detail::mix_u64(v)) & mask;
    while (true) {
      const uint32_t cur = m_slots[idx];
      if (cur == v)
        return true;
      if (cur == kEmpty)
        return false;
      idx = (idx + 1) & mask;
    }
  }

  bool insert(uint32_t v) {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        if (m_inline[i] == v)
          return false;
      }
      if (m_size < 4) {
        m_inline[m_size++] = v;
        return true;
      }
      upgrade_to_heap(16);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }

    const uint32_t mask = static_cast<uint32_t>(m_slots.size() - 1);
    uint32_t idx = static_cast<uint32_t>(detail::mix_u64(v)) & mask;
    while (true) {
      uint32_t &cur = m_slots[idx];
      if (cur == v)
        return false;
      if (cur == kEmpty) {
        cur = v;
        ++m_size;
        return true;
      }
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        fn(m_inline[i]);
      }
      return;
    }
    for (uint32_t cur : m_slots) {
      if (cur != kEmpty) {
        fn(cur);
      }
    }
  }

private:
  void upgrade_to_heap(size_t cap) {
    m_slots.assign(cap, kEmpty);
    const uint32_t mask = static_cast<uint32_t>(cap - 1);
    for (uint32_t i = 0; i < m_size; ++i) {
      uint32_t idx = static_cast<uint32_t>(detail::mix_u64(m_inline[i])) & mask;
      while (m_slots[idx] != kEmpty)
        idx = (idx + 1) & mask;
      m_slots[idx] = m_inline[i];
    }
  }

  void rehash(size_t new_cap) {
    std::vector<uint32_t> old_slots = std::move(m_slots);
    m_slots.assign(new_cap, kEmpty);
    const uint32_t mask = static_cast<uint32_t>(new_cap - 1);
    for (uint32_t cur : old_slots) {
      if (cur == kEmpty)
        continue;
      uint32_t idx = static_cast<uint32_t>(detail::mix_u64(cur)) & mask;
      while (m_slots[idx] != kEmpty)
        idx = (idx + 1) & mask;
      m_slots[idx] = cur;
    }
  }

  uint32_t m_size = 0;
  std::array<uint32_t, 4> m_inline{};
  std::vector<uint32_t> m_slots;
};

/// Compact set of uint64_t values (valid range: 0 .. UINT64_MAX - 1).
/// Uses inline linear storage for <= 4 elements before switching to an
/// open-addressed power-of-2 hash table.
class FlatU64Set {
public:
  static constexpr uint64_t kEmpty = std::numeric_limits<uint64_t>::max();

  FlatU64Set() = default;

  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() noexcept {
    m_size = 0;
    if (!m_slots.empty()) {
      std::fill(m_slots.begin(), m_slots.end(), kEmpty);
    }
  }

  bool contains(uint64_t v) const noexcept {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        if (m_inline[i] == v)
          return true;
      }
      return false;
    }
    const uint32_t mask = static_cast<uint32_t>(m_slots.size() - 1);
    uint32_t idx = static_cast<uint32_t>(detail::mix_u64(v)) & mask;
    while (true) {
      const uint64_t cur = m_slots[idx];
      if (cur == v)
        return true;
      if (cur == kEmpty)
        return false;
      idx = (idx + 1) & mask;
    }
  }

  bool insert(uint64_t v) {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        if (m_inline[i] == v)
          return false;
      }
      if (m_size < 4) {
        m_inline[m_size++] = v;
        return true;
      }
      upgrade_to_heap(16);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }

    const uint32_t mask = static_cast<uint32_t>(m_slots.size() - 1);
    uint32_t idx = static_cast<uint32_t>(detail::mix_u64(v)) & mask;
    while (true) {
      uint64_t &cur = m_slots[idx];
      if (cur == v)
        return false;
      if (cur == kEmpty) {
        cur = v;
        ++m_size;
        return true;
      }
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        fn(m_inline[i]);
      }
      return;
    }
    for (uint64_t cur : m_slots) {
      if (cur != kEmpty) {
        fn(cur);
      }
    }
  }

private:
  void upgrade_to_heap(size_t cap) {
    m_slots.assign(cap, kEmpty);
    const uint32_t mask = static_cast<uint32_t>(cap - 1);
    for (uint32_t i = 0; i < m_size; ++i) {
      uint32_t idx = static_cast<uint32_t>(detail::mix_u64(m_inline[i])) & mask;
      while (m_slots[idx] != kEmpty)
        idx = (idx + 1) & mask;
      m_slots[idx] = m_inline[i];
    }
  }

  void rehash(size_t new_cap) {
    std::vector<uint64_t> old_slots = std::move(m_slots);
    m_slots.assign(new_cap, kEmpty);
    const uint32_t mask = static_cast<uint32_t>(new_cap - 1);
    for (uint64_t cur : old_slots) {
      if (cur == kEmpty)
        continue;
      uint32_t idx = static_cast<uint32_t>(detail::mix_u64(cur)) & mask;
      while (m_slots[idx] != kEmpty)
        idx = (idx + 1) & mask;
      m_slots[idx] = cur;
    }
  }

  uint32_t m_size = 0;
  std::array<uint64_t, 4> m_inline{};
  std::vector<uint64_t> m_slots;
};

/// Compact 12-byte packed triple (a != UINT32_MAX).
struct PackedEdge3 {
  uint32_t a = std::numeric_limits<uint32_t>::max();
  uint32_t b = 0;
  uint32_t c = 0;
};

/// Open-addressed flat hash set of 12-byte PackedEdge3 tuples.
class FlatPackedEdge3Set {
public:
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();

  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() noexcept {
    m_size = 0;
    std::vector<PackedEdge3>().swap(m_slots);
  }

  bool insert(uint32_t a, uint32_t b, uint32_t c) {
    if (m_slots.empty()) {
      rehash(16);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(hash3(a, b, c)) & mask;
    while (true) {
      PackedEdge3 &slot = m_slots[idx];
      if (slot.a == kEmpty) {
        slot = PackedEdge3{a, b, c};
        ++m_size;
        return true;
      }
      if (slot.a == a && slot.b == b && slot.c == c)
        return false;
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    for (const PackedEdge3 &slot : m_slots) {
      if (slot.a != kEmpty)
        fn(slot);
    }
  }

private:
  static uint64_t hash3(uint32_t a, uint32_t b, uint32_t c) noexcept {
    const uint64_t ab = (static_cast<uint64_t>(a) << 32) | b;
    return detail::mix_u64(ab) ^ (detail::mix_u64(c) * 0x9e3779b97f4a7c15ULL);
  }

  void rehash(size_t new_cap) {
    std::vector<PackedEdge3> old_slots = std::move(m_slots);
    m_slots.assign(new_cap, PackedEdge3{});
    const size_t mask = new_cap - 1;
    for (const PackedEdge3 &slot : old_slots) {
      if (slot.a == kEmpty)
        continue;
      size_t idx = static_cast<size_t>(hash3(slot.a, slot.b, slot.c)) & mask;
      while (m_slots[idx].a != kEmpty)
        idx = (idx + 1) & mask;
      m_slots[idx] = slot;
    }
  }

  std::vector<PackedEdge3> m_slots;
  size_t m_size = 0;
};

/// Compact 16-byte packed quadruple (a != UINT32_MAX).
struct PackedEdge4 {
  uint32_t a = std::numeric_limits<uint32_t>::max();
  uint32_t b = 0;
  uint32_t c = 0;
  uint32_t d = 0;
};

/// Open-addressed flat hash set of 16-byte PackedEdge4 tuples.
class FlatPackedEdge4Set {
public:
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();

  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() noexcept {
    m_size = 0;
    std::vector<PackedEdge4>().swap(m_slots);
  }

  void reserve(size_t expected) {
    size_t min_cap = 16;
    while (min_cap * 7 < expected * 10)
      min_cap *= 2;
    if (min_cap > m_slots.size())
      rehash(min_cap);
  }

  bool insert(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (m_slots.empty()) {
      rehash(64);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(hash4(a, b, c, d)) & mask;
    while (true) {
      PackedEdge4 &slot = m_slots[idx];
      if (slot.a == kEmpty) {
        slot = PackedEdge4{a, b, c, d};
        ++m_size;
        return true;
      }
      if (slot.a == a && slot.b == b && slot.c == c && slot.d == d)
        return false;
      idx = (idx + 1) & mask;
    }
  }

  bool contains(uint32_t a, uint32_t b, uint32_t c, uint32_t d) const noexcept {
    if (m_slots.empty())
      return false;
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(hash4(a, b, c, d)) & mask;
    while (true) {
      const PackedEdge4 &slot = m_slots[idx];
      if (slot.a == kEmpty)
        return false;
      if (slot.a == a && slot.b == b && slot.c == c && slot.d == d)
        return true;
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    for (const PackedEdge4 &slot : m_slots) {
      if (slot.a != kEmpty)
        fn(slot);
    }
  }

private:
  static uint64_t hash4(uint32_t a, uint32_t b, uint32_t c,
                        uint32_t d) noexcept {
    const uint64_t ab = (static_cast<uint64_t>(a) << 32) | b;
    const uint64_t cd = (static_cast<uint64_t>(c) << 32) | d;
    return detail::mix_u64(ab) ^ (detail::mix_u64(cd) * 0x9e3779b97f4a7c15ULL);
  }

  void rehash(size_t new_cap) {
    std::vector<PackedEdge4> old_slots = std::move(m_slots);
    m_slots.assign(new_cap, PackedEdge4{});
    const size_t mask = new_cap - 1;
    for (const PackedEdge4 &slot : old_slots) {
      if (slot.a == kEmpty)
        continue;
      size_t idx = static_cast<size_t>(hash4(slot.a, slot.b, slot.c, slot.d)) &
                   mask;
      while (m_slots[idx].a != kEmpty)
        idx = (idx + 1) & mask;
      m_slots[idx] = slot;
    }
  }

  std::vector<PackedEdge4> m_slots;
  size_t m_size = 0;
};

/// Generic small-inline + open-addressed hash set preserving exact T values.
template <typename T, typename Hash = std::hash<T>,
          typename Eq = std::equal_to<T>>
class FlatSmallHashSet {
public:
  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() {
    m_size = 0;
    std::vector<Slot>().swap(m_slots);
  }

  bool contains(const T &v) const {
    Eq eq;
    if (m_slots.empty()) {
      for (size_t i = 0; i < m_size; ++i) {
        if (eq(m_inline[i], v))
          return true;
      }
      return false;
    }
    const uint64_t h = detail::nonzero_hash(Hash{}(v));
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      const Slot &slot = m_slots[idx];
      if (slot.h == 0)
        return false;
      if (slot.h == h && eq(slot.value, v))
        return true;
      idx = (idx + 1) & mask;
    }
  }

  bool insert(const T &v) {
    Eq eq;
    if (m_slots.empty()) {
      for (size_t i = 0; i < m_size; ++i) {
        if (eq(m_inline[i], v))
          return false;
      }
      if (m_size < 4) {
        m_inline[m_size++] = v;
        return true;
      }
      upgrade_to_heap(16);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }

    const uint64_t h = detail::nonzero_hash(Hash{}(v));
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      Slot &slot = m_slots[idx];
      if (slot.h == 0) {
        slot.h = h;
        slot.value = v;
        ++m_size;
        return true;
      }
      if (slot.h == h && eq(slot.value, v))
        return false;
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    if (m_slots.empty()) {
      for (size_t i = 0; i < m_size; ++i) {
        fn(m_inline[i]);
      }
      return;
    }
    for (const Slot &slot : m_slots) {
      if (slot.h != 0)
        fn(slot.value);
    }
  }

private:
  struct Slot {
    uint64_t h = 0;
    T value{};
  };

  void upgrade_to_heap(size_t cap) {
    m_slots.clear();
    m_slots.resize(cap);
    const size_t mask = cap - 1;
    Hash hasher;
    for (size_t i = 0; i < m_size; ++i) {
      const uint64_t h = detail::nonzero_hash(hasher(m_inline[i]));
      size_t idx = static_cast<size_t>(h) & mask;
      while (m_slots[idx].h != 0)
        idx = (idx + 1) & mask;
      m_slots[idx].h = h;
      m_slots[idx].value = std::move(m_inline[i]);
    }
  }

  void rehash(size_t new_cap) {
    std::vector<Slot> old_slots = std::move(m_slots);
    m_slots.clear();
    m_slots.resize(new_cap);
    const size_t mask = new_cap - 1;
    for (Slot &slot : old_slots) {
      if (slot.h == 0)
        continue;
      size_t idx = static_cast<size_t>(slot.h) & mask;
      while (m_slots[idx].h != 0)
        idx = (idx + 1) & mask;
      m_slots[idx] = std::move(slot);
    }
  }

  size_t m_size = 0;
  std::array<T, 4> m_inline{};
  std::vector<Slot> m_slots;
};

/// Open-addressed flat hash map with cached non-zero 64-bit hashes.
template <typename Key, typename Val, typename Hash = std::hash<Key>,
          typename Eq = std::equal_to<Key>>
class FlatHashMap {
public:
  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() {
    m_size = 0;
    std::vector<Slot>().swap(m_slots);
  }

  void reserve(size_t expected) {
    size_t min_cap = 16;
    while (min_cap * 7 < expected * 10)
      min_cap *= 2;
    if (min_cap > m_slots.size())
      rehash(min_cap);
  }

  Val *find(const Key &k) {
    if (m_slots.empty())
      return nullptr;
    const uint64_t h = detail::nonzero_hash(Hash{}(k));
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    Eq eq;
    while (true) {
      Slot &slot = m_slots[idx];
      if (slot.h == 0)
        return nullptr;
      if (slot.h == h && eq(slot.key, k))
        return &slot.val;
      idx = (idx + 1) & mask;
    }
  }

  const Val *find(const Key &k) const {
    return const_cast<FlatHashMap *>(this)->find(k);
  }

  template <typename... Args>
  std::pair<Val *, bool> try_emplace(const Key &k, Args &&...args) {
    if (m_slots.empty()) {
      rehash(16);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }
    const uint64_t h = detail::nonzero_hash(Hash{}(k));
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    Eq eq;
    while (true) {
      Slot &slot = m_slots[idx];
      if (slot.h == 0) {
        slot.h = h;
        slot.key = k;
        slot.val = Val(std::forward<Args>(args)...);
        ++m_size;
        return {&slot.val, true};
      }
      if (slot.h == h && eq(slot.key, k))
        return {&slot.val, false};
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    for (const Slot &slot : m_slots) {
      if (slot.h != 0)
        fn(slot.key, slot.val);
    }
  }

private:
  struct Slot {
    uint64_t h = 0;
    Key key{};
    Val val{};
  };

  void rehash(size_t new_cap) {
    std::vector<Slot> old_slots = std::move(m_slots);
    m_slots.clear();
    m_slots.resize(new_cap);
    const size_t mask = new_cap - 1;
    for (Slot &slot : old_slots) {
      if (slot.h == 0)
        continue;
      size_t idx = static_cast<size_t>(slot.h) & mask;
      while (m_slots[idx].h != 0)
        idx = (idx + 1) & mask;
      m_slots[idx] = std::move(slot);
    }
  }

  std::vector<Slot> m_slots;
  size_t m_size = 0;
};

/// 4-way set-associative 64-byte cache-line memoization table mapping
/// (a, b, c) -> 30-bit value. Bounded memory avoids DRAM thrashing on large CFGs.
class BoundedFlowCache {
public:
  static constexpr uint32_t kEmptyKey = std::numeric_limits<uint32_t>::max();
  static constexpr uint32_t kMiss = std::numeric_limits<uint32_t>::max();
  static constexpr uint32_t kValueMask = 0x3FFFFFFFU;
  static constexpr uint32_t kRrShift = 30;

  explicit BoundedFlowCache(size_t max_lines = (1ULL << 17))
      : m_max_lines(max_lines) {}

  void clear() noexcept {
    std::vector<Line>().swap(m_lines);
    m_inserts = 0;
  }

  uint32_t lookup(uint32_t a, uint32_t b, uint32_t c) const noexcept {
    if (m_lines.empty()) {
      return kMiss;
    }
    const size_t mask = m_lines.size() - 1;
    const Line &line = m_lines[hash3(a, b, c) & mask];
    for (int i = 0; i < 4; ++i) {
      const Slot &s = line.slots[i];
      if (s.a == a && s.b == b && s.c == c) {
        return s.meta & kValueMask;
      }
    }
    return kMiss;
  }

  void insert(uint32_t a, uint32_t b, uint32_t c, uint32_t val30) {
    if (m_lines.empty()) {
      m_lines.resize(64);
    } else if (m_inserts >= m_lines.size() * 3 &&
               m_lines.size() < m_max_lines) {
      rehash(std::min(m_lines.size() * 2, m_max_lines));
    }
    insert_into_lines(m_lines, a, b, c, val30, m_inserts);
  }

private:
  struct Slot {
    uint32_t a = kEmptyKey;
    uint32_t b = 0;
    uint32_t c = 0;
    uint32_t meta = 0;
  };
  struct alignas(64) Line {
    Slot slots[4];
  };
  static_assert(sizeof(Line) == 64, "BoundedFlowCache::Line must be 64 bytes");

  static uint64_t hash3(uint32_t a, uint32_t b, uint32_t c) noexcept {
    const uint64_t ab = (static_cast<uint64_t>(a) << 32) | b;
    return detail::mix_u64(ab) ^ (detail::mix_u64(c) * 0x9e3779b97f4a7c15ULL);
  }

  static void insert_into_lines(std::vector<Line> &lines, uint32_t a,
                                uint32_t b, uint32_t c, uint32_t val30,
                                size_t &inserts) {
    const size_t mask = lines.size() - 1;
    Line &line = lines[hash3(a, b, c) & mask];
    for (int i = 0; i < 4; ++i) {
      Slot &s = line.slots[i];
      if (s.a == a && s.b == b && s.c == c) {
        s.meta = (s.meta & ~kValueMask) | (val30 & kValueMask);
        return;
      }
      if (s.a == kEmptyKey) {
        s.a = a;
        s.b = b;
        s.c = c;
        s.meta = (s.meta & ~kValueMask) | (val30 & kValueMask);
        ++inserts;
        return;
      }
    }
    const uint32_t rr = (line.slots[0].meta >> kRrShift) & 3U;
    Slot &victim = line.slots[rr];
    victim.a = a;
    victim.b = b;
    victim.c = c;
    victim.meta = (victim.meta & ~kValueMask) | (val30 & kValueMask);
    const uint32_t next_rr = (rr + 1U) & 3U;
    line.slots[0].meta =
        (next_rr << kRrShift) | (line.slots[0].meta & kValueMask);
  }

  void rehash(size_t new_cap) {
    std::vector<Line> new_lines(new_cap);
    size_t new_inserts = 0;
    for (const Line &line : m_lines) {
      for (int i = 0; i < 4; ++i) {
        const Slot &s = line.slots[i];
        if (s.a == kEmptyKey) {
          continue;
        }
        insert_into_lines(new_lines, s.a, s.b, s.c, s.meta & kValueMask,
                          new_inserts);
      }
    }
    m_lines = std::move(new_lines);
    m_inserts = new_inserts;
  }

  std::vector<Line> m_lines;
  size_t m_max_lines;
  size_t m_inserts = 0;
};

/// Compact map from uint64_t -> uint32_t (valid keys: 0 .. UINT64_MAX - 1).
/// Uses inline linear storage for <= 4 entries before switching to an
/// open-addressed power-of-2 hash table.
class FlatU64ToU32Map {
public:
  static constexpr uint64_t kEmptyKey = std::numeric_limits<uint64_t>::max();

  FlatU64ToU32Map() = default;

  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() noexcept {
    m_size = 0;
    std::vector<Slot>().swap(m_slots);
  }

  const uint32_t *find(uint64_t key) const noexcept {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        if (m_inline[i].key == key)
          return &m_inline[i].val;
      }
      return nullptr;
    }
    const uint32_t mask = static_cast<uint32_t>(m_slots.size() - 1);
    uint32_t idx = static_cast<uint32_t>(detail::mix_u64(key)) & mask;
    while (true) {
      const Slot &s = m_slots[idx];
      if (s.key == key)
        return &s.val;
      if (s.key == kEmptyKey)
        return nullptr;
      idx = (idx + 1) & mask;
    }
  }

  /// Finds an existing key or inserts (key, default_val). Returns pointer to the
  /// stored value slot (valid until next insert/rehash on this map) and whether
  /// insertion occurred.
  std::pair<uint32_t *, bool> find_or_insert(uint64_t key,
                                             uint32_t default_val) {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        if (m_inline[i].key == key)
          return {&m_inline[i].val, false};
      }
      if (m_size < 4) {
        m_inline[m_size] = Slot{key, default_val};
        return {&m_inline[m_size++].val, true};
      }
      upgrade_to_heap(16);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }

    const uint32_t mask = static_cast<uint32_t>(m_slots.size() - 1);
    uint32_t idx = static_cast<uint32_t>(detail::mix_u64(key)) & mask;
    while (true) {
      Slot &s = m_slots[idx];
      if (s.key == key)
        return {&s.val, false};
      if (s.key == kEmptyKey) {
        s.key = key;
        s.val = default_val;
        ++m_size;
        return {&s.val, true};
      }
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    if (m_slots.empty()) {
      for (uint32_t i = 0; i < m_size; ++i) {
        fn(m_inline[i].key, m_inline[i].val);
      }
      return;
    }
    for (const Slot &s : m_slots) {
      if (s.key != kEmptyKey) {
        fn(s.key, s.val);
      }
    }
  }

private:
  struct Slot {
    uint64_t key = kEmptyKey;
    uint32_t val = 0;
  };

  void upgrade_to_heap(size_t cap) {
    m_slots.assign(cap, Slot{});
    const uint32_t mask = static_cast<uint32_t>(cap - 1);
    for (uint32_t i = 0; i < m_size; ++i) {
      uint32_t idx =
          static_cast<uint32_t>(detail::mix_u64(m_inline[i].key)) & mask;
      while (m_slots[idx].key != kEmptyKey)
        idx = (idx + 1) & mask;
      m_slots[idx] = m_inline[i];
    }
  }

  void rehash(size_t new_cap) {
    std::vector<Slot> old_slots = std::move(m_slots);
    m_slots.assign(new_cap, Slot{});
    const uint32_t mask = static_cast<uint32_t>(new_cap - 1);
    for (const Slot &s : old_slots) {
      if (s.key == kEmptyKey)
        continue;
      uint32_t idx = static_cast<uint32_t>(detail::mix_u64(s.key)) & mask;
      while (m_slots[idx].key != kEmptyKey)
        idx = (idx + 1) & mask;
      m_slots[idx] = s;
    }
  }

  uint32_t m_size = 0;
  std::array<Slot, 4> m_inline{};
  std::vector<Slot> m_slots;
};

/// Open-addressed flat map from (uint32_t, uint32_t, uint32_t) -> uint32_t.
class FlatPackedEdge3ToU32Map {
public:
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();

  bool empty() const noexcept { return m_size == 0; }
  size_t size() const noexcept { return m_size; }

  void clear() noexcept {
    m_size = 0;
    std::vector<Slot>().swap(m_slots);
  }

  const uint32_t *find(uint32_t a, uint32_t b, uint32_t c) const noexcept {
    if (m_slots.empty()) {
      return nullptr;
    }
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(hash3(a, b, c)) & mask;
    while (true) {
      const Slot &s = m_slots[idx];
      if (s.a == kEmpty) {
        return nullptr;
      }
      if (s.a == a && s.b == b && s.c == c) {
        return &s.val;
      }
      idx = (idx + 1) & mask;
    }
  }

  std::pair<uint32_t *, bool> find_or_insert(uint32_t a, uint32_t b, uint32_t c,
                                             uint32_t default_val) {
    if (m_slots.empty()) {
      rehash(16);
    } else if ((m_size + 1) * 10 >= m_slots.size() * 7) {
      rehash(m_slots.size() * 2);
    }
    const size_t mask = m_slots.size() - 1;
    size_t idx = static_cast<size_t>(hash3(a, b, c)) & mask;
    while (true) {
      Slot &s = m_slots[idx];
      if (s.a == kEmpty) {
        s = Slot{a, b, c, default_val};
        ++m_size;
        return {&s.val, true};
      }
      if (s.a == a && s.b == b && s.c == c) {
        return {&s.val, false};
      }
      idx = (idx + 1) & mask;
    }
  }

  template <typename Fn> void for_each(Fn &&fn) const {
    for (const Slot &s : m_slots) {
      if (s.a != kEmpty) {
        fn(s.a, s.b, s.c, s.val);
      }
    }
  }

private:
  struct Slot {
    uint32_t a = kEmpty;
    uint32_t b = 0;
    uint32_t c = 0;
    uint32_t val = 0;
  };

  static uint64_t hash3(uint32_t a, uint32_t b, uint32_t c) noexcept {
    const uint64_t ab = (static_cast<uint64_t>(a) << 32) | b;
    return detail::mix_u64(ab) ^ (detail::mix_u64(c) * 0x9e3779b97f4a7c15ULL);
  }

  void rehash(size_t new_cap) {
    std::vector<Slot> old_slots = std::move(m_slots);
    m_slots.assign(new_cap, Slot{});
    const size_t mask = new_cap - 1;
    for (const Slot &s : old_slots) {
      if (s.a == kEmpty)
        continue;
      size_t idx = static_cast<size_t>(hash3(s.a, s.b, s.c)) & mask;
      while (m_slots[idx].a != kEmpty)
        idx = (idx + 1) & mask;
      m_slots[idx] = s;
    }
  }

  std::vector<Slot> m_slots;
  size_t m_size = 0;
};

} // namespace ifds
