/*
 * Thread-Safe Data Structures
 *
 * This header provides generic thread-safe container wrappers for concurrent
 * programming. These data structures use fine-grained locking to ensure
 * thread safety while maintaining good performance in multi-threaded contexts.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lotus {

namespace detail {
inline size_t mixShardHash(size_t h) noexcept {
  // Avalanche bits so aligned pointers (whose low 3-4 bits are always 0)
  // distribute uniformly across power-of-two shard counts.
  uint64_t x = static_cast<uint64_t>(h);
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return static_cast<size_t>(x);
}
} // namespace detail

// ============================================================================
// Thread-Safe Set
// ============================================================================

template <typename T> class ThreadSafeSet {
private:
  mutable std::mutex m_mutex;
  std::unordered_set<T> m_set;

public:
  bool insert(const T &value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_set.insert(value).second;
  }

  bool insert(T &&value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_set.insert(std::move(value)).second;
  }

  bool erase(const T &value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_set.erase(value) != 0;
  }

  bool contains(const T &value) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_set.find(value) != m_set.end();
  }

  size_t size() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_set.size();
  }

  void clear() {
    std::unordered_set<T> old;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      old.swap(m_set);
    }
  }

  std::vector<T> snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<T> result;
    result.reserve(m_set.size());
    for (const auto &item : m_set)
      result.push_back(item);
    return result;
  }

  // For iteration (read-only operations). The callback executes while the set
  // remains locked.
  template <typename Func> void for_each(Func func) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto &item : m_set) {
      func(item);
    }
  }
};

// ============================================================================
// Thread-Safe Map
// ============================================================================

template <typename K, typename V> class ThreadSafeMap {
private:
  mutable std::mutex m_mutex;
  std::unordered_map<K, V> m_map;

public:
  bool insert_or_assign(const K &key, const V &value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_map.insert_or_assign(key, value).second;
  }

  bool insert_or_assign(const K &key, V &&value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_map.insert_or_assign(key, std::move(value)).second;
  }

  bool erase(const K &key) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_map.erase(key) != 0;
  }

  std::optional<V> get(const K &key) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_map.find(key);
    return it != m_map.end() ? std::optional<V>(it->second) : std::nullopt;
  }

  bool contains(const K &key) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_map.find(key) != m_map.end();
  }

  size_t size() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_map.size();
  }

  void clear() {
    std::unordered_map<K, V> old;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      old.swap(m_map);
    }
  }

  std::unordered_map<K, V> snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_map;
  }

  template <typename Func> bool update(const K &key, Func func) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_map.find(key);
    if (it == m_map.end())
      return false;
    func(it->second);
    return true;
  }

  // For iteration (read-only operations). The callback executes while the map
  // remains locked.
  template <typename Func> void for_each(Func func) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto &item : m_map) {
      func(item);
    }
  }

  // Union operation for set-valued maps
  // Returns true if any new element was added
  template <typename T> bool union_with(const K &key, const T &new_element) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_map.try_emplace(key).first->second.insert(new_element).second;
  }
};

// ============================================================================
// Thread-Safe Vector
// ============================================================================

template <typename T> class ThreadSafeVector {
private:
  mutable std::mutex m_mutex;
  std::vector<T> m_vector;

public:
  void push_back(const T &value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vector.push_back(value);
  }

  void push_back(T &&value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vector.push_back(std::move(value));
  }

  template <typename... Args> void emplace_back(Args &&...args) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vector.emplace_back(std::forward<Args>(args)...);
  }

  size_t size() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_vector.size();
  }

  bool empty() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_vector.empty();
  }

  std::optional<T> pop_back() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_vector.empty()) {
      return std::nullopt;
    }
    T value = std::move(m_vector.back());
    m_vector.pop_back();
    return value;
  }

  // Bulk pop for better performance
  std::vector<T> pop_batch(size_t max_count) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<T> batch;
    size_t count = std::min(max_count, m_vector.size());
    if (count > 0) {
      batch.reserve(count);
      auto begin_it = m_vector.end() - count;
      batch.insert(batch.end(), std::make_move_iterator(begin_it),
                   std::make_move_iterator(m_vector.end()));
      m_vector.erase(begin_it, m_vector.end());
    }
    return batch;
  }

  void clear() {
    std::vector<T> old;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      old.swap(m_vector);
    }
  }

  std::vector<T> snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_vector;
  }
};

// ============================================================================
// Sharded Map for Reduced Lock Contention
// ============================================================================

// Sharded map uses multiple independent cache-line-isolated locks to reduce
// contention in highly concurrent scenarios.
template <typename K, typename V, size_t NumShards = 64> class ShardedMap {
private:
  struct alignas(64) Shard {
    mutable std::mutex mutex;
    std::unordered_map<K, V> map;
  };

  std::array<Shard, NumShards> m_shards;

  size_t get_shard_index(const K &key) const {
    return detail::mixShardHash(std::hash<K>{}(key)) % NumShards;
  }

  Shard &get_shard(const K &key) { return m_shards[get_shard_index(key)]; }

  const Shard &get_shard(const K &key) const {
    return m_shards[get_shard_index(key)];
  }

public:
  bool insert_or_assign(const K &key, const V &value) {
    auto &shard = get_shard(key);
    std::lock_guard<std::mutex> lock(shard.mutex);
    return shard.map.insert_or_assign(key, value).second;
  }

  bool insert_or_assign(const K &key, V &&value) {
    auto &shard = get_shard(key);
    std::lock_guard<std::mutex> lock(shard.mutex);
    return shard.map.insert_or_assign(key, std::move(value)).second;
  }

  std::optional<V> get(const K &key) const {
    const auto &shard = get_shard(key);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.map.find(key);
    return it != shard.map.end() ? std::optional<V>(it->second) : std::nullopt;
  }

  bool contains(const K &key) const {
    const auto &shard = get_shard(key);
    std::lock_guard<std::mutex> lock(shard.mutex);
    return shard.map.find(key) != shard.map.end();
  }

  size_t size() const {
    size_t total = 0;
    for (const auto &shard : m_shards) {
      std::lock_guard<std::mutex> lock(shard.mutex);
      total += shard.map.size();
    }
    return total;
  }

  void clear() {
    for (auto &shard : m_shards) {
      std::unordered_map<K, V> old;
      {
        std::lock_guard<std::mutex> lock(shard.mutex);
        old.swap(shard.map);
      }
    }
  }

  template <typename Func> void for_each(Func func) const {
    for (const auto &shard : m_shards) {
      std::lock_guard<std::mutex> lock(shard.mutex);
      for (const auto &item : shard.map) {
        func(item);
      }
    }
  }

  // Union operation for set-valued maps
  template <typename T> bool union_with(const K &key, const T &new_element) {
    auto &shard = get_shard(key);
    std::lock_guard<std::mutex> lock(shard.mutex);
    return shard.map.try_emplace(key).first->second.insert(new_element).second;
  }
};

} // namespace lotus
