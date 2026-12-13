#pragma once

#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/Allocator.h>

namespace annotation {
namespace detail {

/// Fast, header-only 64-bit string hash for open-addressed string tables.
/// Always returns a non-zero hash value so 0 can act as an empty sentinel.
inline uint64_t hashStringRef(llvm::StringRef s) noexcept {
  const char *p = s.data();
  size_t n = s.size();
  uint64_t h =
      0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(n) * 0xbf58476d1ce4e5b9ULL);
  while (n >= 8) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    h ^= v;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    p += 8;
    n -= 8;
  }
  if (n >= 4) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    h ^= v;
    h *= 0x94d049bb133111ebULL;
    p += 4;
    n -= 4;
  }
  while (n > 0) {
    h ^= static_cast<unsigned char>(*p++);
    h *= 0x100000001b3ULL;
    --n;
  }
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return h == 0 ? 1 : h;
}

/// Non-owning flat open-addressed map keyed by llvm::StringRef.
/// Keys must outlive the map (e.g. owned by another container).
template <typename ValueT> class BorrowedStringMap {
private:
  struct Slot {
    uint64_t hash = 0;
    const char *keyPtr = nullptr;
    uint32_t keyLen = 0;
    ValueT value{};
  };

  std::vector<Slot> slots_;
  size_t size_ = 0;

  void rehash(size_t newCap) {
    std::vector<Slot> newSlots(newCap);
    const size_t mask = newCap - 1;
    for (auto &slot : slots_) {
      if (slot.hash == 0)
        continue;
      size_t idx = static_cast<size_t>(slot.hash) & mask;
      while (newSlots[idx].hash != 0)
        idx = (idx + 1) & mask;
      newSlots[idx] = std::move(slot);
    }
    slots_ = std::move(newSlots);
  }

  void ensureCapacityForInsert() {
    if (slots_.empty()) {
      slots_.resize(64);
      return;
    }
    if ((size_ + 1) * 2 > slots_.size())
      rehash(slots_.size() * 2);
  }

public:
  void clear() {
    slots_.clear();
    size_ = 0;
  }

  void reserve(size_t expected) {
    size_t needed = 64;
    while (needed < expected * 2)
      needed *= 2;
    if (needed > slots_.size())
      rehash(needed);
  }

  size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  const ValueT *findPtr(llvm::StringRef key) const noexcept {
    if (slots_.empty())
      return nullptr;
    const uint64_t h = hashStringRef(key);
    const size_t mask = slots_.size() - 1;
    const size_t kLen = key.size();
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      const Slot &slot = slots_[idx];
      if (slot.hash == 0)
        return nullptr;
      if (slot.hash == h && slot.keyLen == kLen &&
          (kLen == 0 || std::memcmp(slot.keyPtr, key.data(), kLen) == 0)) {
        return &slot.value;
      }
      idx = (idx + 1) & mask;
    }
  }

  ValueT lookup(llvm::StringRef key) const noexcept {
    const ValueT *p = findPtr(key);
    return p ? *p : ValueT{};
  }

  void insertOrAssign(llvm::StringRef key, ValueT value) {
    ensureCapacityForInsert();
    const uint64_t h = hashStringRef(key);
    const size_t mask = slots_.size() - 1;
    const size_t kLen = key.size();
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      Slot &slot = slots_[idx];
      if (slot.hash == 0) {
        slot.hash = h;
        slot.keyPtr = key.data();
        slot.keyLen = static_cast<uint32_t>(kLen);
        slot.value = std::move(value);
        ++size_;
        return;
      }
      if (slot.hash == h && slot.keyLen == kLen &&
          (kLen == 0 || std::memcmp(slot.keyPtr, key.data(), kLen) == 0)) {
        slot.keyPtr = key.data();
        slot.value = std::move(value);
        return;
      }
      idx = (idx + 1) & mask;
    }
  }
};

/// Non-owning flat open-addressed string set keyed by llvm::StringRef.
/// Keys must outlive the set.
class BorrowedStringSet {
private:
  struct Slot {
    uint64_t hash = 0;
    uint32_t keyLen = 0;
    const char *keyPtr = nullptr;
  };

  std::vector<Slot> slots_;
  size_t size_ = 0;

  void rehash(size_t newCap) {
    std::vector<Slot> newSlots(newCap);
    const size_t mask = newCap - 1;
    for (const auto &slot : slots_) {
      if (slot.hash == 0)
        continue;
      size_t idx = static_cast<size_t>(slot.hash) & mask;
      while (newSlots[idx].hash != 0)
        idx = (idx + 1) & mask;
      newSlots[idx] = slot;
    }
    slots_ = std::move(newSlots);
  }

public:
  void clear() {
    slots_.clear();
    size_ = 0;
  }

  void reserve(size_t expected) {
    size_t needed = 64;
    while (needed < expected * 2)
      needed *= 2;
    if (needed > slots_.size())
      rehash(needed);
  }

  bool contains(llvm::StringRef key) const noexcept {
    if (slots_.empty())
      return false;
    const uint64_t h = hashStringRef(key);
    const size_t mask = slots_.size() - 1;
    const size_t kLen = key.size();
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      const Slot &slot = slots_[idx];
      if (slot.hash == 0)
        return false;
      if (slot.hash == h && slot.keyLen == kLen &&
          (kLen == 0 || std::memcmp(slot.keyPtr, key.data(), kLen) == 0)) {
        return true;
      }
      idx = (idx + 1) & mask;
    }
  }

  void insert(llvm::StringRef key) {
    if (slots_.empty()) {
      slots_.resize(64);
    } else if ((size_ + 1) * 2 > slots_.size()) {
      rehash(slots_.size() * 2);
    }
    const uint64_t h = hashStringRef(key);
    const size_t mask = slots_.size() - 1;
    const size_t kLen = key.size();
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      Slot &slot = slots_[idx];
      if (slot.hash == 0) {
        slot.hash = h;
        slot.keyLen = static_cast<uint32_t>(kLen);
        slot.keyPtr = key.data();
        ++size_;
        return;
      }
      if (slot.hash == h && slot.keyLen == kLen &&
          (kLen == 0 || std::memcmp(slot.keyPtr, key.data(), kLen) == 0)) {
        return;
      }
      idx = (idx + 1) & mask;
    }
  }
};

/// Owning dense-vector + flat-index string map.
/// Copies keys into a BumpPtrAllocator so lookups never allocate std::string
/// and iteration traverses a contiguous entry array.
template <typename ValueT> class OwnedStringMap {
public:
  struct Entry {
    llvm::StringRef key;
    ValueT second;

    llvm::StringRef first() const noexcept { return key; }
  };

private:
  struct IndexSlot {
    uint64_t hash = 0;
    uint32_t keyLen = 0;
    uint32_t indexPlusOne = 0;
  };

  std::vector<Entry> entries_;
  std::vector<IndexSlot> buckets_;
  llvm::BumpPtrAllocator alloc_;

  llvm::StringRef internKey(llvm::StringRef key) {
    char *buf = alloc_.Allocate<char>(key.size() + 1);
    if (!key.empty())
      std::memcpy(buf, key.data(), key.size());
    buf[key.size()] = '\0';
    return llvm::StringRef(buf, key.size());
  }

  void rehash(size_t newCap) {
    std::vector<IndexSlot> newBuckets(newCap);
    const size_t mask = newCap - 1;
    for (const auto &slot : buckets_) {
      if (slot.indexPlusOne == 0)
        continue;
      size_t idx = static_cast<size_t>(slot.hash) & mask;
      while (newBuckets[idx].indexPlusOne != 0)
        idx = (idx + 1) & mask;
      newBuckets[idx] = slot;
    }
    buckets_ = std::move(newBuckets);
  }

  void ensureCapacityForInsert() {
    if (buckets_.empty()) {
      buckets_.resize(64);
      return;
    }
    if ((entries_.size() + 1) * 2 > buckets_.size())
      rehash(buckets_.size() * 2);
  }

public:
  using const_iterator = typename std::vector<Entry>::const_iterator;

  OwnedStringMap() = default;
  OwnedStringMap(const OwnedStringMap &other) {
    reserve(other.size());
    for (const auto &entry : other.entries_)
      try_emplace(entry.key, entry.second);
  }
  OwnedStringMap &operator=(const OwnedStringMap &other) {
    if (this != &other) {
      clear();
      reserve(other.size());
      for (const auto &entry : other.entries_)
        try_emplace(entry.key, entry.second);
    }
    return *this;
  }
  OwnedStringMap(OwnedStringMap &&) noexcept = default;
  OwnedStringMap &operator=(OwnedStringMap &&) noexcept = default;

  void clear() {
    entries_.clear();
    buckets_.clear();
    alloc_.Reset();
  }

  void reserve(size_t expected) {
    entries_.reserve(expected);
    size_t needed = 64;
    while (needed < expected * 2)
      needed *= 2;
    if (needed > buckets_.size())
      rehash(needed);
  }

  const_iterator begin() const noexcept { return entries_.begin(); }
  const_iterator end() const noexcept { return entries_.end(); }
  size_t size() const noexcept { return entries_.size(); }
  bool empty() const noexcept { return entries_.empty(); }

  const ValueT *findPtr(llvm::StringRef key) const noexcept {
    if (buckets_.empty())
      return nullptr;
    const uint64_t h = hashStringRef(key);
    const size_t mask = buckets_.size() - 1;
    const size_t kLen = key.size();
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      const IndexSlot &slot = buckets_[idx];
      if (slot.indexPlusOne == 0)
        return nullptr;
      if (slot.hash == h && slot.keyLen == kLen) {
        const Entry &entry = entries_[slot.indexPlusOne - 1];
        if (kLen == 0 || std::memcmp(entry.key.data(), key.data(), kLen) == 0)
          return &entry.second;
      }
      idx = (idx + 1) & mask;
    }
  }

  template <typename... Args>
  std::pair<ValueT *, bool> try_emplace(llvm::StringRef key, Args &&...args) {
    ensureCapacityForInsert();
    const uint64_t h = hashStringRef(key);
    const size_t mask = buckets_.size() - 1;
    const size_t kLen = key.size();
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      IndexSlot &slot = buckets_[idx];
      if (slot.indexPlusOne == 0) {
        entries_.push_back(Entry{internKey(key), ValueT(std::forward<Args>(args)...)});
        slot.hash = h;
        slot.keyLen = static_cast<uint32_t>(kLen);
        slot.indexPlusOne = static_cast<uint32_t>(entries_.size());
        return {&entries_.back().second, true};
      }
      if (slot.hash == h && slot.keyLen == kLen) {
        Entry &entry = entries_[slot.indexPlusOne - 1];
        if (kLen == 0 || std::memcmp(entry.key.data(), key.data(), kLen) == 0)
          return {&entry.second, false};
      }
      idx = (idx + 1) & mask;
    }
  }

  ValueT &operator[](llvm::StringRef key) {
    return *try_emplace(key).first;
  }
};

} // namespace detail
} // namespace annotation
