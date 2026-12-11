#pragma once

#include "Dataflow/NPA/Core/Domain.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace npa {

template <class Op, class OpLess = std::less<Op>> struct TransformerLess {
  bool operator()(const std::vector<Op> &lhs,
                  const std::vector<Op> &rhs) const {
    return std::lexicographical_compare(lhs.begin(), lhs.end(), rhs.begin(),
                                        rhs.end(), OpLess{});
  }
};

namespace detail {

inline uint64_t splitMix64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

constexpr uint64_t kPolyBase = 0xbf58476d1ce4e5b9ULL;

constexpr uint64_t modInv64(uint64_t a) {
  uint64_t x = 1;
  for (int i = 0; i < 6; ++i)
    x *= 2 - a * x;
  return x;
}

constexpr uint64_t kPolyBaseInv = modInv64(kPolyBase);

constexpr std::array<uint64_t, 321> makePolyPowers() {
  std::array<uint64_t, 321> powers{};
  powers[0] = 1;
  for (std::size_t i = 1; i < powers.size(); ++i)
    powers[i] = powers[i - 1] * kPolyBase;
  return powers;
}

inline uint64_t polyPow(std::size_t n) {
  static constexpr auto kPowers = makePolyPowers();
  if (n < kPowers.size())
    return kPowers[n];
  uint64_t result = 1;
  uint64_t base = kPolyBase;
  while (n > 0) {
    if (n & 1U)
      result *= base;
    base *= base;
    n >>= 1U;
  }
  return result;
}

template <typename... Ts> using ts_void_t = void;

template <typename T, typename = void>
struct HasSummaryHash : std::false_type {};

template <typename T>
struct HasSummaryHash<
    T, ts_void_t<decltype(std::declval<const T &>().summaryHash())>>
    : std::true_type {};

template <typename T, typename = void>
struct HasStdHash : std::false_type {};

template <typename T>
struct HasStdHash<
    T, ts_void_t<decltype(std::declval<const std::hash<T> &>()(
           std::declval<const T &>()))>> : std::true_type {};

template <typename T, typename = void>
struct HasEqualityOp : std::false_type {};

template <typename T>
struct HasEqualityOp<
    T, ts_void_t<decltype(std::declval<const T &>() == std::declval<const T &>())>>
    : std::true_type {};

template <typename Op>
typename std::enable_if<HasSummaryHash<Op>::value, uint64_t>::type
hashOp(const Op &op) {
  return splitMix64(static_cast<uint64_t>(op.summaryHash()));
}

template <typename Op>
typename std::enable_if<!HasSummaryHash<Op>::value && HasStdHash<Op>::value,
                        uint64_t>::type
hashOp(const Op &op) {
  return splitMix64(static_cast<uint64_t>(std::hash<Op>{}(op)));
}

template <typename Op>
typename std::enable_if<!HasSummaryHash<Op>::value && !HasStdHash<Op>::value,
                        uint64_t>::type
hashOp(const Op &) {
  return 0x9e3779b97f4a7c15ULL;
}

template <typename Op, typename OpLess>
typename std::enable_if<HasEqualityOp<Op>::value, bool>::type
opsEqual(const Op &lhs, const Op &rhs) {
  return lhs == rhs;
}

template <typename Op, typename OpLess>
typename std::enable_if<!HasEqualityOp<Op>::value, bool>::type
opsEqual(const Op &lhs, const Op &rhs) {
  return !OpLess{}(lhs, rhs) && !OpLess{}(rhs, lhs);
}

inline uint64_t finalSeqHash(uint64_t poly, std::size_t len) {
  return splitMix64(poly ^ (static_cast<uint64_t>(len) * 0x9e3779b97f4a7c15ULL));
}

template <typename... Ts> using op_void_t = void;

template <typename T, typename = void>
struct HasOpPointerDest : std::false_type {};

template <typename T>
struct HasOpPointerDest<T, op_void_t<decltype(std::declval<T>().dest)>>
    : std::integral_constant<
          bool, std::is_pointer<decltype(std::declval<T>().dest)>::value> {};

template <typename T, typename = void>
struct HasOpSummaryCanBeOverwritten : std::false_type {};

template <typename T>
struct HasOpSummaryCanBeOverwritten<
    T, op_void_t<decltype(std::declval<const T &>().summaryCanBeOverwritten())>>
    : std::true_type {};

template <typename T, typename = void>
struct HasOpSummaryCanOverwritePrevious : std::false_type {};

template <typename T>
struct HasOpSummaryCanOverwritePrevious<
    T,
    op_void_t<decltype(std::declval<const T &>().summaryCanOverwritePrevious())>>
    : std::true_type {};

template <typename T>
typename std::enable_if<HasOpPointerDest<T>::value, const void *>::type
extractOpDest(const T &op) {
  return op.dest;
}

template <typename T>
typename std::enable_if<!HasOpPointerDest<T>::value, const void *>::type
extractOpDest(const T &) {
  return nullptr;
}

template <typename T>
typename std::enable_if<HasOpSummaryCanBeOverwritten<T>::value, bool>::type
opSummaryCanBeOverwritten(const T &op) {
  return op.summaryCanBeOverwritten();
}

template <typename T>
typename std::enable_if<!HasOpSummaryCanBeOverwritten<T>::value, bool>::type
opSummaryCanBeOverwritten(const T &) {
  return false;
}

template <typename T>
typename std::enable_if<HasOpSummaryCanOverwritePrevious<T>::value, bool>::type
opSummaryCanOverwritePrevious(const T &op) {
  return op.summaryCanOverwritePrevious();
}

template <typename T>
typename std::enable_if<!HasOpSummaryCanOverwritePrevious<T>::value, bool>::type
opSummaryCanOverwritePrevious(const T &) {
  return false;
}

struct OpMeta {
  uint64_t hash = 0;
  const void *dest = nullptr;
  uint8_t flags = 0; // bit 0: canBeOverwritten, bit 1: canOverwritePrev
};

template <class Op, class OpLess> class OpRegistry {
public:
  static constexpr uint32_t kChunkShift = 10;
  static constexpr uint32_t kChunkSize = 1u << kChunkShift;
  static constexpr uint32_t kChunkMask = kChunkSize - 1u;
  static constexpr uint32_t kMaxChunks = 4096;
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();

  static OpRegistry &instance() {
    static OpRegistry registry;
    return registry;
  }

  ~OpRegistry() {
    for (uint32_t i = 0; i < kMaxChunks; ++i) {
      OpChunk *chunk = chunks_[i].load(std::memory_order_relaxed);
      if (!chunk)
        break;
      delete chunk;
    }
  }

  const Op &opAt(uint32_t id) const {
    const OpChunk *chunk =
        chunks_[id >> kChunkShift].load(std::memory_order_acquire);
    return *chunk->opPtr(id & kChunkMask);
  }

  const OpMeta &metaAt(uint32_t id) const {
    const OpChunk *chunk =
        chunks_[id >> kChunkShift].load(std::memory_order_acquire);
    return chunk->meta[id & kChunkMask];
  }

  bool canFold(uint32_t prevId, uint32_t currId) const {
    if (!HasOpPointerDest<Op>::value)
      return false;
    const OpMeta &prevMeta = metaAt(prevId);
    if (!prevMeta.dest || !(prevMeta.flags & 1u))
      return false;
    const OpMeta &currMeta = metaAt(currId);
    return prevMeta.dest == currMeta.dest && (currMeta.flags & 2u) != 0;
  }

  bool canFoldWithOp(uint32_t prevId, const Op &currOp,
                     const OpMeta &currMeta) const {
    if (!HasOpPointerDest<Op>::value || !currMeta.dest ||
        !(currMeta.flags & 2u))
      return false;
    (void)currOp;
    const OpMeta &prevMeta = metaAt(prevId);
    return prevMeta.dest == currMeta.dest && (prevMeta.flags & 1u) != 0;
  }

  static OpMeta buildMeta(const Op &op, uint64_t h) {
    OpMeta meta;
    meta.hash = h;
    meta.dest = extractOpDest(op);
    meta.flags = static_cast<uint8_t>(
        (opSummaryCanBeOverwritten(op) ? 1u : 0u) |
        (opSummaryCanOverwritePrevious(op) ? 2u : 0u));
    return meta;
  }

  uint32_t find(const Op &op) const {
    const uint64_t h = hashOp(op);
    std::lock_guard<std::mutex> lock(mu_);
    return findLocked(op, h);
  }

  uint32_t intern(const Op &op) {
    const uint64_t h = hashOp(op);
    std::lock_guard<std::mutex> lock(mu_);
    const uint32_t existing = findLocked(op, h);
    if (existing != kEmpty)
      return existing;

    if (buckets_.empty() && size_ >= 8)
      rehashLocked(32);
    else if (!buckets_.empty() && (size_ + 1) * 2 > buckets_.size())
      rehashLocked(buckets_.size() * 2);

    const uint32_t id = size_;
    const uint32_t chunkIdx = id >> kChunkShift;
    const uint32_t slot = id & kChunkMask;
    OpChunk *chunk = chunks_[chunkIdx].load(std::memory_order_relaxed);
    if (!chunk) {
      chunk = new OpChunk();
      chunks_[chunkIdx].store(chunk, std::memory_order_release);
    }
    new (chunk->opPtr(slot)) Op(op);
    chunk->meta[slot] = buildMeta(*chunk->opPtr(slot), h);
    chunk->initialized = slot + 1;
    ++size_;

    if (!buckets_.empty()) {
      const std::size_t mask = buckets_.size() - 1;
      std::size_t bucketSlot = static_cast<std::size_t>(h) & mask;
      while (buckets_[bucketSlot] != kEmpty)
        bucketSlot = (bucketSlot + 1) & mask;
      buckets_[bucketSlot] = id;
    }
    return id;
  }

private:
  struct OpChunk {
    alignas(Op) unsigned char ops_storage[kChunkSize * sizeof(Op)];
    OpMeta meta[kChunkSize]{};
    uint32_t initialized = 0;

    Op *opPtr(uint32_t i) {
      return reinterpret_cast<Op *>(ops_storage) + i;
    }
    const Op *opPtr(uint32_t i) const {
      return reinterpret_cast<const Op *>(ops_storage) + i;
    }
    ~OpChunk() {
      for (uint32_t i = 0; i < initialized; ++i)
        opPtr(i)->~Op();
    }
  };

  OpRegistry() {
    for (auto &c : chunks_)
      c.store(nullptr, std::memory_order_relaxed);
  }

  uint32_t findLocked(const Op &op, uint64_t h) const {
    if (buckets_.empty()) {
      for (uint32_t i = 0; i < size_; ++i) {
        if (metaAt(i).hash == h && opsEqual<Op, OpLess>(opAt(i), op))
          return i;
      }
      return kEmpty;
    }
    const std::size_t mask = buckets_.size() - 1;
    std::size_t slot = static_cast<std::size_t>(h) & mask;
    while (buckets_[slot] != kEmpty) {
      const uint32_t idx = buckets_[slot];
      if (metaAt(idx).hash == h && opsEqual<Op, OpLess>(opAt(idx), op))
        return idx;
      slot = (slot + 1) & mask;
    }
    return kEmpty;
  }

  void rehashLocked(std::size_t newSize) {
    buckets_.assign(newSize, kEmpty);
    const std::size_t mask = newSize - 1;
    for (uint32_t i = 0; i < size_; ++i) {
      std::size_t slot = static_cast<std::size_t>(metaAt(i).hash) & mask;
      while (buckets_[slot] != kEmpty)
        slot = (slot + 1) & mask;
      buckets_[slot] = i;
    }
  }

  mutable std::mutex mu_;
  std::array<std::atomic<OpChunk *>, kMaxChunks> chunks_;
  std::vector<uint32_t> buckets_;
  uint32_t size_ = 0;
};

template <class Op, class OpLess = std::less<Op>> class OpViewIterator {
public:
  using iterator_category = std::random_access_iterator_tag;
  using value_type = Op;
  using difference_type = std::ptrdiff_t;
  using pointer = const Op *;
  using reference = const Op &;

  OpViewIterator() = default;
  explicit OpViewIterator(const uint32_t *ids) : ids_(ids) {}

  reference operator*() const {
    return OpRegistry<Op, OpLess>::instance().opAt(*ids_);
  }
  pointer operator->() const {
    return &OpRegistry<Op, OpLess>::instance().opAt(*ids_);
  }
  reference operator[](difference_type n) const {
    return OpRegistry<Op, OpLess>::instance().opAt(ids_[n]);
  }

  OpViewIterator &operator++() {
    ++ids_;
    return *this;
  }
  OpViewIterator operator++(int) {
    OpViewIterator tmp = *this;
    ++ids_;
    return tmp;
  }
  OpViewIterator &operator--() {
    --ids_;
    return *this;
  }
  OpViewIterator operator--(int) {
    OpViewIterator tmp = *this;
    --ids_;
    return tmp;
  }
  OpViewIterator &operator+=(difference_type n) {
    ids_ += n;
    return *this;
  }
  OpViewIterator &operator-=(difference_type n) {
    ids_ -= n;
    return *this;
  }
  OpViewIterator operator+(difference_type n) const {
    return OpViewIterator(ids_ + n);
  }
  OpViewIterator operator-(difference_type n) const {
    return OpViewIterator(ids_ - n);
  }
  difference_type operator-(const OpViewIterator &other) const {
    return ids_ - other.ids_;
  }
  bool operator==(const OpViewIterator &other) const {
    return ids_ == other.ids_;
  }
  bool operator!=(const OpViewIterator &other) const {
    return ids_ != other.ids_;
  }
  bool operator<(const OpViewIterator &other) const {
    return ids_ < other.ids_;
  }

private:
  const uint32_t *ids_ = nullptr;
};

template <class Op, class OpLess = std::less<Op>> class TransformerView {
public:
  using value_type = Op;
  using const_iterator = OpViewIterator<Op, OpLess>;
  using iterator = const_iterator;
  using size_type = std::size_t;

  TransformerView() = default;
  TransformerView(const uint32_t *ids, uint32_t len) : ids_(ids), len_(len) {}

  bool empty() const { return len_ == 0; }
  std::size_t size() const { return len_; }
  const Op &front() const {
    return OpRegistry<Op, OpLess>::instance().opAt(ids_[0]);
  }
  const Op &back() const {
    return OpRegistry<Op, OpLess>::instance().opAt(ids_[len_ - 1]);
  }
  const Op &operator[](std::size_t i) const {
    return OpRegistry<Op, OpLess>::instance().opAt(ids_[i]);
  }
  const_iterator begin() const { return const_iterator(ids_); }
  const_iterator end() const { return const_iterator(ids_ + len_); }

private:
  const uint32_t *ids_ = nullptr;
  uint32_t len_ = 0;
};

template <class Op, class OpLess = std::less<Op>> class TransformerSet {
public:
  using Reg = OpRegistry<Op, OpLess>;

  struct Entry {
    uint32_t loc = 0; // bit 31 = inline; else (slab << 12) | offset (or fallback long slab)
    uint32_t length = 0;
    uint64_t poly = 0;
    uint64_t final_hash = 0;
  };

  struct Slab {
    uint32_t used = 0;
    uint32_t cap = 0;
    std::unique_ptr<uint32_t[]> data;

    Slab() = default;
    explicit Slab(uint32_t c)
        : used(0), cap(c), data(c ? new uint32_t[c] : nullptr) {}
    Slab(const Slab &other)
        : used(other.used), cap(other.used),
          data(other.used ? new uint32_t[other.used] : nullptr) {
      if (used > 0)
        std::memcpy(data.get(), other.data.get(), used * sizeof(uint32_t));
    }
    Slab(Slab &&) noexcept = default;
    Slab &operator=(Slab &&) noexcept = default;
    Slab &operator=(const Slab &other) {
      if (this != &other) {
        Slab tmp(other);
        *this = std::move(tmp);
      }
      return *this;
    }
  };

  static constexpr uint32_t kInlineWords = 16;
  static constexpr uint32_t kInlineFlag = 0x80000000u;
  static constexpr uint32_t kSlabWords = 4096;
  static constexpr uint32_t kOffsetBits = 12;
  static constexpr uint32_t kOffsetMask = (1u << kOffsetBits) - 1u;

  class const_iterator {
  public:
    using iterator_category = std::random_access_iterator_tag;
    using value_type = TransformerView<Op, OpLess>;
    using difference_type = std::ptrdiff_t;
    struct ArrowProxy {
      TransformerView<Op, OpLess> value;
      const TransformerView<Op, OpLess> *operator->() const { return &value; }
    };
    using pointer = ArrowProxy;
    using reference = TransformerView<Op, OpLess>;

    const_iterator() = default;
    const_iterator(const TransformerSet *owner, std::size_t idx)
        : owner_(owner), idx_(idx) {}

    reference operator*() const { return owner_->viewAt(idx_); }
    pointer operator->() const { return ArrowProxy{owner_->viewAt(idx_)}; }
    reference operator[](difference_type n) const {
      return owner_->viewAt(static_cast<std::size_t>(
          static_cast<difference_type>(idx_) + n));
    }

    const_iterator &operator++() {
      ++idx_;
      return *this;
    }
    const_iterator operator++(int) {
      const_iterator tmp = *this;
      ++idx_;
      return tmp;
    }
    const_iterator &operator--() {
      --idx_;
      return *this;
    }
    const_iterator operator--(int) {
      const_iterator tmp = *this;
      --idx_;
      return tmp;
    }
    const_iterator &operator+=(difference_type n) {
      idx_ = static_cast<std::size_t>(static_cast<difference_type>(idx_) + n);
      return *this;
    }
    const_iterator &operator-=(difference_type n) {
      idx_ = static_cast<std::size_t>(static_cast<difference_type>(idx_) - n);
      return *this;
    }
    const_iterator operator+(difference_type n) const {
      return const_iterator(owner_, static_cast<std::size_t>(
                                        static_cast<difference_type>(idx_) +
                                        n));
    }
    const_iterator operator-(difference_type n) const {
      return const_iterator(owner_, static_cast<std::size_t>(
                                        static_cast<difference_type>(idx_) -
                                        n));
    }
    difference_type operator-(const const_iterator &other) const {
      return static_cast<difference_type>(idx_) -
             static_cast<difference_type>(other.idx_);
    }
    bool operator==(const const_iterator &other) const {
      return idx_ == other.idx_ && owner_ == other.owner_;
    }
    bool operator!=(const const_iterator &other) const {
      return !(*this == other);
    }
    bool operator<(const const_iterator &other) const {
      return idx_ < other.idx_;
    }

  private:
    const TransformerSet *owner_ = nullptr;
    std::size_t idx_ = 0;
  };

  using value_type = std::vector<Op>;
  using iterator = const_iterator;
  using size_type = std::size_t;

  static constexpr uint32_t kEmpty = Reg::kEmpty;

  static bool entryKeyLess(const Entry &a, const Entry &b) {
    if (a.length != b.length)
      return a.length < b.length;
    return a.final_hash < b.final_hash;
  }

  static bool entryKeyEqual(const Entry &a, const Entry &b) {
    return a.length == b.length && a.final_hash == b.final_hash;
  }

  bool empty() const { return entries_.empty(); }
  std::size_t size() const { return entries_.size(); }
  const_iterator begin() const { return const_iterator(this, 0); }
  const_iterator end() const { return const_iterator(this, entries_.size()); }

  const std::vector<Entry> &entries() const { return entries_; }
  uint64_t xorHash() const { return xor_hash_; }

  const uint32_t *entryData(const Entry &e) const {
    if (e.length == 0)
      return nullptr;
    if (e.loc & kInlineFlag)
      return inline_buf_.data() + (e.loc & ~kInlineFlag);
    const uint32_t slab = e.loc >> kOffsetBits;
    const uint32_t off = e.loc & kOffsetMask;
    return slabs_[slab].data.get() + off;
  }

  TransformerView<Op, OpLess> viewAt(std::size_t idx) const {
    const Entry &e = entries_[idx];
    return TransformerView<Op, OpLess>(entryData(e), e.length);
  }

  void reserve(std::size_t expected, std::size_t arenaWords = 0) {
    entries_.reserve(expected);
    if (arenaWords > init_slab_hint_)
      init_slab_hint_ = static_cast<uint32_t>(
          std::min<std::size_t>(arenaWords, kSlabWords));
  }

  void reserveArenaWords(std::size_t totalWords) {
    if (inline_used_ + totalWords > kInlineWords && totalWords > init_slab_hint_)
      init_slab_hint_ = static_cast<uint32_t>(
          std::min<std::size_t>(totalWords, kSlabWords));
  }

  std::size_t arenaWordCount() const { return total_words_; }

  std::size_t count(const value_type &v) const {
    if (entries_.empty())
      return 0;
    const std::size_t len = v.size();
    std::array<uint32_t, 320> stackIds;
    std::vector<uint32_t> heapIds;
    uint32_t *ids = stackIds.data();
    if (len > stackIds.size()) {
      heapIds.resize(len);
      ids = heapIds.data();
    }
    const auto &reg = Reg::instance();
    uint64_t p = 0;
    for (std::size_t i = 0; i < len; ++i) {
      const uint32_t id = reg.find(v[i]);
      if (id == kEmpty)
        return 0;
      p = p * kPolyBase + reg.metaAt(id).hash;
      ids[i] = id;
    }
    const uint64_t fh = finalSeqHash(p, len);
    const Entry key{0, static_cast<uint32_t>(len), p, fh};
    auto it = std::lower_bound(entries_.begin(), entries_.end(), key,
                               entryKeyLess);
    while (it != entries_.end() && entryKeyEqual(*it, key)) {
      if (idsEq(*it, ids, static_cast<uint32_t>(len)))
        return 1;
      ++it;
    }
    return 0;
  }

  void insert(const value_type &v) {
    std::array<uint32_t, 320> stackIds;
    std::vector<uint32_t> heapIds;
    uint32_t *ids = stackIds.data();
    const std::size_t n = v.size();
    if (n > stackIds.size()) {
      heapIds.resize(n);
      ids = heapIds.data();
    }
    auto &reg = Reg::instance();
    uint64_t p = 0;
    for (std::size_t i = 0; i < n; ++i) {
      const uint32_t id = reg.intern(v[i]);
      p = p * kPolyBase + reg.metaAt(id).hash;
      ids[i] = id;
    }
    insertIds(ids, static_cast<uint32_t>(n), p);
  }

  void insertIds(const uint32_t *ids, uint32_t len, uint64_t p) {
    const uint64_t fh = finalSeqHash(p, len);
    const Entry key{0, len, p, fh};
    auto it = std::lower_bound(entries_.begin(), entries_.end(), key,
                               entryKeyLess);
    for (auto probe = it; probe != entries_.end() && entryKeyEqual(*probe, key);
         ++probe) {
      if (idsEq(*probe, ids, len))
        return;
    }
    uint32_t encodedOffset = 0;
    uint32_t *dst = allocSeqSpace(len, encodedOffset);
    if (len > 0)
      std::memcpy(dst, ids, len * sizeof(uint32_t));
    entries_.insert(it, Entry{encodedOffset, len, p, fh});
    xor_hash_ ^= fh;
  }

  void appendPreSortedUnique(uint64_t poly, uint64_t fh, const uint32_t *ids,
                             uint32_t len) {
    uint32_t encodedOffset = 0;
    uint32_t *dst = allocSeqSpace(len, encodedOffset);
    if (len > 0)
      std::memcpy(dst, ids, len * sizeof(uint32_t));
    entries_.push_back(Entry{encodedOffset, len, poly, fh});
    xor_hash_ ^= fh;
  }

  void appendPreSortedSplit(uint64_t poly, uint64_t fh, const uint32_t *a,
                            uint32_t aLen, const uint32_t *b, uint32_t bLen) {
    const uint32_t totalLen = aLen + bLen;
    uint32_t encodedOffset = 0;
    uint32_t *dst = allocSeqSpace(totalLen, encodedOffset);
    if (aLen > 0)
      std::memcpy(dst, a, aLen * sizeof(uint32_t));
    if (bLen > 0)
      std::memcpy(dst + aLen, b, bLen * sizeof(uint32_t));
    entries_.push_back(Entry{encodedOffset, totalLen, poly, fh});
    xor_hash_ ^= fh;
  }

  bool containsEntry(const Entry &target, const uint32_t *targetIds) const {
    auto it = std::lower_bound(entries_.begin(), entries_.end(), target,
                               entryKeyLess);
    while (it != entries_.end() && entryKeyEqual(*it, target)) {
      if (idsEq(*it, targetIds, target.length))
        return true;
      ++it;
    }
    return false;
  }

  bool idsEq(const Entry &e, const uint32_t *ids, uint32_t len) const {
    if (e.length != len)
      return false;
    return len == 0 ||
           std::memcmp(entryData(e), ids, len * sizeof(uint32_t)) == 0;
  }

  bool operator==(const TransformerSet &other) const {
    if (entries_.size() != other.entries_.size() || xor_hash_ != other.xor_hash_)
      return false;
    if (entries_.empty())
      return true;
    const std::size_t n = entries_.size();
    for (std::size_t i = 0; i < n; ++i) {
      if (!entryKeyEqual(entries_[i], other.entries_[i]))
        return false;
    }
    std::size_t i = 0;
    while (i < n) {
      std::size_t j = i + 1;
      while (j < n && entryKeyEqual(entries_[i], entries_[j]))
        ++j;
      if (j == i + 1) {
        if (!other.idsEq(other.entries_[i], entryData(entries_[i]),
                         entries_[i].length))
          return false;
      } else {
        for (std::size_t a = i; a < j; ++a) {
          bool matched = false;
          const uint32_t *aData = entryData(entries_[a]);
          const uint32_t aLen = entries_[a].length;
          for (std::size_t b = i; b < j; ++b) {
            if (other.idsEq(other.entries_[b], aData, aLen)) {
              matched = true;
              break;
            }
          }
          if (!matched)
            return false;
        }
      }
      i = j;
    }
    return true;
  }

private:
  uint32_t *allocSeqSpace(uint32_t len, uint32_t &encodedLoc) {
    if (len == 0) {
      encodedLoc = 0;
      return nullptr;
    }
    total_words_ += len;
    if (inline_used_ + len <= kInlineWords) {
      const uint32_t off = inline_used_;
      inline_used_ += len;
      encodedLoc = kInlineFlag | off;
      return inline_buf_.data() + off;
    }
    if (slabs_.empty()) {
      const uint32_t hint = init_slab_hint_ ? init_slab_hint_ : 256u;
      const uint32_t cap = std::max(len, std::min(hint, kSlabWords));
      slabs_.emplace_back(cap);
    } else if (len > kSlabWords || slabs_.back().used + len > slabs_.back().cap ||
               slabs_.back().used >= kSlabWords) {
      const uint32_t doubled =
          std::min<uint32_t>(kSlabWords, std::max<uint32_t>(256u, slabs_.back().cap * 2u));
      slabs_.emplace_back(std::max(len, doubled));
    }
    const uint32_t slabIdx = static_cast<uint32_t>(slabs_.size() - 1);
    Slab &s = slabs_.back();
    const uint32_t off = s.used;
    s.used += len;
    encodedLoc = (slabIdx << kOffsetBits) | off;
    return s.data.get() + off;
  }

  std::array<uint32_t, kInlineWords> inline_buf_{};
  uint32_t inline_used_ = 0;
  uint32_t init_slab_hint_ = 0;
  std::size_t total_words_ = 0;
  std::vector<Slab> slabs_;
  std::vector<Entry> entries_;
  uint64_t xor_hash_ = 0;
};

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
inline bool splitSeqEq(const uint32_t *li, uint32_t lk, const uint32_t *lo,
                       uint32_t riLen, const uint32_t *ri, uint32_t rk,
                       const uint32_t *ro, uint32_t total) {
  (void)riLen;
  if (lk == rk) {
    return (lk == 0 || std::memcmp(li, ri, lk * sizeof(uint32_t)) == 0) &&
           (total == lk ||
            std::memcmp(lo, ro, (total - lk) * sizeof(uint32_t)) == 0);
  }
  for (uint32_t i = 0; i < total; ++i) {
    const uint32_t lId = i < lk ? li[i] : lo[i - lk];
    const uint32_t rId = i < rk ? ri[i] : ro[i - rk];
    if (lId != rId)
      return false;
  }
  return true;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
inline bool splitSeqLess(const uint32_t *li, uint32_t lk, const uint32_t *lo,
                         const uint32_t *ri, uint32_t rk, const uint32_t *ro,
                         uint32_t total) {
  for (uint32_t i = 0; i < total; ++i) {
    const uint32_t lId = i < lk ? li[i] : lo[i - lk];
    const uint32_t rId = i < rk ? ri[i] : ro[i - rk];
    if (lId != rId)
      return lId < rId;
  }
  return false;
}

} // namespace detail

template <class Op, class OpLess = std::less<Op>>
class TransformerSummaryValue {
public:
  using transformer_type = std::vector<Op>;
  using transformer_set = detail::TransformerSet<Op, OpLess>;
  using write_set = std::vector<const void *>;

  struct Storage {
    transformer_set transformers;
    bool overflow = false;
    write_set may_write;

    bool operator==(const Storage &other) const {
      return overflow == other.overflow &&
             may_write == other.may_write &&
             transformers == other.transformers;
    }
  };

  TransformerSummaryValue() = default;

  explicit TransformerSummaryValue(std::shared_ptr<const Storage> storage)
      : storage_(std::move(storage)) {}

  const transformer_set &transformers() const {
    static const transformer_set empty;
    return storage_ ? storage_->transformers : empty;
  }

  bool overflow() const { return storage_ && storage_->overflow; }

  const write_set &mayWrites() const {
    static const write_set empty;
    return storage_ ? storage_->may_write : empty;
  }

  bool mayWrite(const void *value) const {
    return storage_ &&
           std::binary_search(storage_->may_write.begin(),
                              storage_->may_write.end(), value);
  }

  bool operator==(const TransformerSummaryValue &other) const {
    if (storage_ == other.storage_)
      return true;
    if (!storage_ || !other.storage_)
      return false;
    return *storage_ == *other.storage_;
  }

  bool operator!=(const TransformerSummaryValue &other) const {
    return !(*this == other);
  }

private:
  template <class, class> friend class TransformerSummary;
  std::shared_ptr<const Storage> storage_;
};

/// Bounded, immutable abstract-summary domain for subdistributive analyses.
template <class Op, class OpLess = std::less<Op>> class TransformerSummary {
public:
  using value_type = TransformerSummaryValue<Op, OpLess>;
  using test_type = bool;
  static constexpr bool idempotent = true;
  static constexpr bool sparse_npa_zero_left_annihilator = true;
  static constexpr bool sparse_npa_zero_right_annihilator = true;
  static constexpr std::size_t max_transformers = 4096;
  static constexpr std::size_t max_transformer_length = 320;

  static value_type zero() { return {}; }

  static value_type one() {
    static const value_type cached = []() {
      typename value_type::Storage storage;
      storage.transformers.insertIds(nullptr, 0, 0);
      return freeze(std::move(storage));
    }();
    return cached;
  }

  static value_type singleton(const Op &op) {
    typename value_type::Storage storage;
    auto &reg = detail::OpRegistry<Op, OpLess>::instance();
    const uint32_t id = reg.intern(op);
    const auto &meta = reg.metaAt(id);
    if (meta.dest)
      storage.may_write.push_back(meta.dest);
    storage.transformers.insertIds(&id, 1, meta.hash);
    return freeze(std::move(storage));
  }

  static bool equal(const value_type &a, const value_type &b) { return a == b; }

  static value_type combine(const value_type &a, const value_type &b) {
    if (a.storage_ == b.storage_)
      return a;
    if (isZero(a))
      return b;
    if (isZero(b))
      return a;

    const value_type *base = &a;
    const value_type *added = &b;
    if (b.transformers().size() > a.transformers().size())
      std::swap(base, added);

    const auto &baseSet = base->transformers();
    const auto &addedSet = added->transformers();
    const auto &baseEntries = baseSet.entries();
    const auto &addedEntries = addedSet.entries();

    if ((!added->overflow() || base->overflow()) &&
        writesCoveredBy(added->mayWrites(), base->mayWrites())) {
      const bool baseFullOverflow =
          base->overflow() && baseEntries.size() >= max_transformers;
      bool covered = true;
      if (addedEntries.size() * 8 < baseEntries.size()) {
        for (const auto &eb : addedEntries) {
          if (baseFullOverflow &&
              value_type::transformer_set::entryKeyLess(baseEntries.back(),
                                                        eb)) {
            break;
          }
          if (!baseSet.containsEntry(eb, addedSet.entryData(eb))) {
            covered = false;
            break;
          }
        }
      } else {
        std::size_t ia = 0;
        for (const auto &eb : addedEntries) {
          if (baseFullOverflow &&
              value_type::transformer_set::entryKeyLess(baseEntries.back(),
                                                        eb)) {
            break;
          }
          while (ia < baseEntries.size() &&
                 value_type::transformer_set::entryKeyLess(baseEntries[ia], eb))
            ++ia;
          bool found = false;
          for (std::size_t p = ia;
               p < baseEntries.size() &&
               value_type::transformer_set::entryKeyEqual(baseEntries[p], eb);
               ++p) {
            if (baseSet.idsEq(baseEntries[p], addedSet.entryData(eb),
                              eb.length)) {
              found = true;
              break;
            }
          }
          if (!found) {
            covered = false;
            break;
          }
        }
      }
      if (covered)
        return *base;
    }

    typename value_type::Storage storage;
    storage.overflow = a.overflow() || b.overflow();
    mergeWrites(storage.may_write, base->mayWrites(), added->mayWrites());

    const std::size_t expected =
        std::min<std::size_t>(max_transformers,
                              baseEntries.size() + addedEntries.size());
    storage.transformers.reserve(
        expected,
        std::max(baseSet.arenaWordCount(), addedSet.arenaWordCount()));

    const auto &aEntries = baseEntries;
    const auto &bEntries = addedEntries;
    std::size_t ia = 0;
    std::size_t ib = 0;

    while (ia < aEntries.size() || ib < bEntries.size()) {
      if (storage.transformers.size() >= max_transformers) {
        storage.overflow = true;
        break;
      }

      const bool takeA =
          ib == bEntries.size() ||
          (ia < aEntries.size() &&
           value_type::transformer_set::entryKeyLess(aEntries[ia], bEntries[ib]));
      if (takeA) {
        const auto &ea = aEntries[ia++];
        storage.transformers.appendPreSortedUnique(
            ea.poly, ea.final_hash, baseSet.entryData(ea), ea.length);
        continue;
      }

      const bool takeB =
          ia == aEntries.size() ||
          value_type::transformer_set::entryKeyLess(bEntries[ib], aEntries[ia]);
      if (takeB) {
        const auto &eb = bEntries[ib++];
        storage.transformers.appendPreSortedUnique(
            eb.poly, eb.final_hash, addedSet.entryData(eb), eb.length);
        continue;
      }

      const auto groupKey = aEntries[ia];
      const std::size_t groupStartInOut = storage.transformers.size();
      while (ia < aEntries.size() &&
             value_type::transformer_set::entryKeyEqual(aEntries[ia],
                                                        groupKey)) {
        if (storage.transformers.size() >= max_transformers) {
          storage.overflow = true;
          return freeze(std::move(storage));
        }
        const auto &ea = aEntries[ia++];
        storage.transformers.appendPreSortedUnique(
            ea.poly, ea.final_hash, baseSet.entryData(ea), ea.length);
      }
      while (ib < bEntries.size() &&
             value_type::transformer_set::entryKeyEqual(bEntries[ib],
                                                        groupKey)) {
        const auto &eb = bEntries[ib++];
        const uint32_t *ebIds = addedSet.entryData(eb);
        bool duplicate = false;
        const auto &outEntries = storage.transformers.entries();
        for (std::size_t k = groupStartInOut; k < outEntries.size(); ++k) {
          if (storage.transformers.idsEq(outEntries[k], ebIds, eb.length)) {
            duplicate = true;
            break;
          }
        }
        if (duplicate)
          continue;
        if (storage.transformers.size() >= max_transformers) {
          storage.overflow = true;
          return freeze(std::move(storage));
        }
        storage.transformers.appendPreSortedUnique(
            eb.poly, eb.final_hash, ebIds, eb.length);
      }
    }
    return freeze(std::move(storage));
  }

  static value_type ndetCombine(const value_type &a, const value_type &b) {
    return combine(a, b);
  }

  static value_type condCombine(bool phi, const value_type &t,
                                const value_type &e) {
    return phi ? t : e;
  }

  static value_type extend(const value_type &a, const value_type &b) {
    if (isZero(a) || isZero(b))
      return zero();
    if (isOne(a))
      return b;
    if (isOne(b))
      return a;

    typename value_type::Storage storage;
    storage.overflow = a.overflow() || b.overflow();
    mergeWrites(storage.may_write, a.mayWrites(), b.mayWrites());

    const auto &bSet = b.transformers();
    const auto &aSet = a.transformers();
    const auto &bEntries = bSet.entries();
    const auto &aEntries = aSet.entries();
    if (bEntries.empty() || aEntries.empty())
      return freeze(std::move(storage));

    const auto &reg = detail::OpRegistry<Op, OpLess>::instance();

    // Small fast path: product <= max_transformers cannot overflow by count.
    if (aEntries.size() <= max_transformers / bEntries.size()) {
      const std::size_t expected = aEntries.size() * bEntries.size();

      // Ultra-fast single-outer-entry path (e.g., edge/block * 4096 summary).
      if (aEntries.size() == 1) {
        const auto &outer = aEntries[0];
        const uint32_t *outerIds = aSet.entryData(outer);
        const uint32_t outerLen = outer.length;
        const uint64_t outerPoly = outer.poly;
        const uint64_t powOuter = detail::polyPow(outerLen);
        const detail::OpMeta outerFirstMeta =
            outerLen > 0 ? reg.metaAt(outerIds[0]) : detail::OpMeta{};
        const bool outerCanFold =
            outerLen > 0 && outerFirstMeta.dest != nullptr &&
            (outerFirstMeta.flags & 2u) != 0;

        struct SingleOuterCand {
          uint64_t poly;
          uint64_t fh;
          uint32_t innerIdx;
          uint16_t innerKeep;
          uint16_t totalLen;
        };
        thread_local std::vector<SingleOuterCand> tlsCands;
        thread_local std::vector<SingleOuterCand> tlsSorted;
        tlsCands.clear();

        auto candLess = [&](const SingleOuterCand &lhs,
                            const SingleOuterCand &rhs) {
          if (lhs.fh != rhs.fh)
            return lhs.fh < rhs.fh;
          return detail::splitSeqLess(
              bSet.entryData(bEntries[lhs.innerIdx]), lhs.innerKeep, outerIds,
              bSet.entryData(bEntries[rhs.innerIdx]), rhs.innerKeep, outerIds,
              lhs.totalLen);
        };

        auto candEq = [&](const SingleOuterCand &lhs,
                          const SingleOuterCand &rhs) {
          if (lhs.fh != rhs.fh)
            return false;
          return detail::splitSeqEq(
              bSet.entryData(bEntries[lhs.innerIdx]), lhs.innerKeep, outerIds,
              bEntries[rhs.innerIdx].length,
              bSet.entryData(bEntries[rhs.innerIdx]), rhs.innerKeep, outerIds,
              lhs.totalLen);
        };

        if (!outerCanFold) {
          std::size_t totalWords = 0;
          const uint32_t maxInner = max_transformer_length - outerLen;
          for (uint32_t bi = 0; bi < bEntries.size(); ++bi) {
            const auto &inner = bEntries[bi];
            if (inner.length > maxInner) {
              storage.overflow = true;
              break;
            }
            const uint16_t tLen =
                static_cast<uint16_t>(inner.length + outerLen);
            const uint64_t poly = inner.poly * powOuter + outerPoly;
            const uint64_t fh = detail::finalSeqHash(poly, tLen);
            tlsCands.push_back(
                SingleOuterCand{poly, fh, bi, static_cast<uint16_t>(inner.length), tLen});
            totalWords += tLen;
          }
          if (tlsCands.empty())
            return freeze(std::move(storage));

          storage.transformers.reserve(tlsCands.size());
          storage.transformers.reserveArenaWords(totalWords);
          std::size_t pos = 0;
          const std::size_t nCands = tlsCands.size();
          while (pos < nCands) {
            const uint16_t curLen = tlsCands[pos].totalLen;
            std::size_t endPos = pos + 1;
            while (endPos < nCands && tlsCands[endPos].totalLen == curLen)
              ++endPos;
            if (endPos - pos > 1)
              std::sort(tlsCands.begin() + pos, tlsCands.begin() + endPos,
                        candLess);
            for (std::size_t k = pos; k < endPos; ++k) {
              const auto &c = tlsCands[k];
              storage.transformers.appendPreSortedSplit(
                  c.poly, c.fh, bSet.entryData(bEntries[c.innerIdx]),
                  c.innerKeep, outerIds, outerLen);
            }
            pos = endPos;
          }
          return freeze(std::move(storage));
        }

        std::array<uint32_t, max_transformer_length + 1> lenCounts{};
        uint32_t minLen = max_transformer_length + 1;
        uint32_t maxLen = 0;
        bool sawFold = false;
        std::size_t totalWords = 0;

        for (uint32_t bi = 0; bi < bEntries.size(); ++bi) {
          const auto &inner = bEntries[bi];
          if (inner.length > max_transformer_length + 1 - outerLen) {
            storage.overflow = true;
            break;
          }
          const uint32_t *innerIds = bSet.entryData(inner);
          bool foldSeam = false;
          uint32_t innerLastId = 0;
          detail::OpMeta lastMeta{};
          if (inner.length > 0) {
            innerLastId = innerIds[inner.length - 1];
            lastMeta = reg.metaAt(innerLastId);
            foldSeam = (lastMeta.flags & 1u) != 0 &&
                       lastMeta.dest == outerFirstMeta.dest;
          }
          const uint16_t innerKeep =
              static_cast<uint16_t>(foldSeam ? inner.length - 1 : inner.length);
          const std::size_t composedLen =
              static_cast<std::size_t>(innerKeep) + outerLen;
          if (composedLen > max_transformer_length) {
            storage.overflow = true;
            continue;
          }
          sawFold |= foldSeam;
          const uint64_t innerPoly =
              foldSeam ? (inner.poly - lastMeta.hash) * detail::kPolyBaseInv
                       : inner.poly;
          const uint64_t poly = innerPoly * powOuter + outerPoly;
          const uint64_t fh = detail::finalSeqHash(poly, composedLen);
          const uint16_t tLen = static_cast<uint16_t>(composedLen);
          tlsCands.push_back(SingleOuterCand{poly, fh, bi, innerKeep, tLen});
          ++lenCounts[tLen];
          if (tLen < minLen)
            minLen = tLen;
          if (tLen > maxLen)
            maxLen = tLen;
          totalWords += tLen;
        }

        if (tlsCands.empty())
          return freeze(std::move(storage));

        storage.transformers.reserve(tlsCands.size());
        storage.transformers.reserveArenaWords(totalWords);

        if (!sawFold) {
          std::size_t pos = 0;
          const std::size_t nCands = tlsCands.size();
          while (pos < nCands) {
            const uint16_t curLen = tlsCands[pos].totalLen;
            std::size_t endPos = pos + 1;
            while (endPos < nCands && tlsCands[endPos].totalLen == curLen)
              ++endPos;
            if (endPos - pos > 1)
              std::sort(tlsCands.begin() + pos, tlsCands.begin() + endPos,
                        candLess);
            for (std::size_t k = pos; k < endPos; ++k) {
              const auto &c = tlsCands[k];
              storage.transformers.appendPreSortedSplit(
                  c.poly, c.fh, bSet.entryData(bEntries[c.innerIdx]),
                  c.innerKeep, outerIds, outerLen);
            }
            pos = endPos;
          }
          return freeze(std::move(storage));
        }

        if (tlsSorted.capacity() < tlsCands.size())
          tlsSorted.reserve(tlsCands.size());
        tlsSorted.resize(tlsCands.size());
        std::array<uint32_t, max_transformer_length + 2> offsets{};
        uint32_t acc = 0;
        for (uint32_t l = minLen; l <= maxLen; ++l) {
          offsets[l] = acc;
          acc += lenCounts[l];
        }
        offsets[maxLen + 1] = acc;
        std::array<uint32_t, max_transformer_length + 1> cursors{};
        for (uint32_t l = minLen; l <= maxLen; ++l)
          cursors[l] = offsets[l];
        for (const auto &c : tlsCands)
          tlsSorted[cursors[c.totalLen]++] = c;

        for (uint32_t l = minLen; l <= maxLen; ++l) {
          const uint32_t bIdx = offsets[l];
          const uint32_t eIdx = offsets[l + 1];
          if (bIdx == eIdx)
            continue;
          if (bIdx + 1 == eIdx) {
            const auto &c = tlsSorted[bIdx];
            storage.transformers.appendPreSortedSplit(
                c.poly, c.fh, bSet.entryData(bEntries[c.innerIdx]),
                c.innerKeep, outerIds, outerLen);
            continue;
          }
          std::sort(tlsSorted.begin() + bIdx, tlsSorted.begin() + eIdx,
                    candLess);
          for (uint32_t k = bIdx; k < eIdx; ++k) {
            if (k > bIdx && candEq(tlsSorted[k], tlsSorted[k - 1]))
              continue;
            const auto &c = tlsSorted[k];
            storage.transformers.appendPreSortedSplit(
                c.poly, c.fh, bSet.entryData(bEntries[c.innerIdx]),
                c.innerKeep, outerIds, outerLen);
          }
        }
        return freeze(std::move(storage));
      }

      struct OuterPrep {
        const uint32_t *ids;
        uint32_t len;
        uint64_t poly;
        uint64_t powLen;
        const void *firstDest;
        bool canFoldFirst;
      };
      thread_local std::vector<OuterPrep> outers;
      outers.clear();
      uint32_t minOuterLen = max_transformer_length + 1;
      for (const auto &outer : aEntries) {
        const uint32_t *outerIds = aSet.entryData(outer);
        detail::OpMeta fm{};
        bool canFold = false;
        if (outer.length > 0) {
          fm = reg.metaAt(outerIds[0]);
          canFold = fm.dest != nullptr && (fm.flags & 2u) != 0;
        }
        outers.push_back(OuterPrep{outerIds, outer.length, outer.poly,
                                   detail::polyPow(outer.length), fm.dest,
                                   canFold});
        if (outer.length < minOuterLen)
          minOuterLen = outer.length;
      }

      struct SmallCand {
        uint64_t poly;
        uint64_t fh;
        uint32_t innerIdx;
        uint16_t outerIdx;
        uint16_t innerKeep;
        uint16_t totalLen;
      };
      thread_local std::vector<SmallCand> cands;
      thread_local std::vector<SmallCand> sorted;
      cands.clear();
      std::array<uint32_t, max_transformer_length + 1> lenCounts{};
      uint32_t minLen = max_transformer_length + 1;
      uint32_t maxLen = 0;

      for (uint32_t bi = 0; bi < bEntries.size(); ++bi) {
        const auto &inner = bEntries[bi];
        if (inner.length > max_transformer_length + 1 - minOuterLen) {
          storage.overflow = true;
          break;
        }
        const uint32_t *innerIds = bSet.entryData(inner);
        const uint64_t innerPolyFull = inner.poly;
        detail::OpMeta lastMeta{};
        bool innerCanBeOverwritten = false;
        uint64_t innerPolyDropped = 0;
        if (inner.length > 0) {
          lastMeta = reg.metaAt(innerIds[inner.length - 1]);
          innerCanBeOverwritten =
              lastMeta.dest != nullptr && (lastMeta.flags & 1u) != 0;
          if (innerCanBeOverwritten) {
            innerPolyDropped =
                (innerPolyFull - lastMeta.hash) * detail::kPolyBaseInv;
          }
        }
        for (uint16_t ai = 0; ai < outers.size(); ++ai) {
          const auto &outer = outers[ai];
          const bool foldSeam =
              innerCanBeOverwritten && outer.canFoldFirst &&
              lastMeta.dest == outer.firstDest;
          const uint16_t innerKeep =
              static_cast<uint16_t>(foldSeam ? inner.length - 1 : inner.length);
          const std::size_t composedLen =
              static_cast<std::size_t>(innerKeep) + outer.len;
          if (composedLen > max_transformer_length) {
            storage.overflow = true;
            continue;
          }
          const uint64_t innerPoly =
              foldSeam ? innerPolyDropped : innerPolyFull;
          const uint64_t poly = innerPoly * outer.powLen + outer.poly;
          const uint64_t fh = detail::finalSeqHash(poly, composedLen);
          const uint16_t tLen = static_cast<uint16_t>(composedLen);
          cands.push_back(SmallCand{poly, fh, bi, ai, innerKeep, tLen});
          ++lenCounts[tLen];
          if (tLen < minLen)
            minLen = tLen;
          if (tLen > maxLen)
            maxLen = tLen;
        }
      }

      if (cands.empty())
        return freeze(std::move(storage));

      auto candEq = [&](const SmallCand &lhs, const SmallCand &rhs) {
        if (lhs.fh != rhs.fh)
          return false;
        return detail::splitSeqEq(
            bSet.entryData(bEntries[lhs.innerIdx]), lhs.innerKeep,
            outers[lhs.outerIdx].ids, bEntries[rhs.innerIdx].length,
            bSet.entryData(bEntries[rhs.innerIdx]), rhs.innerKeep,
            outers[rhs.outerIdx].ids, lhs.totalLen);
      };

      auto candLess = [&](const SmallCand &lhs, const SmallCand &rhs) {
        if (lhs.fh != rhs.fh)
          return lhs.fh < rhs.fh;
        return detail::splitSeqLess(
            bSet.entryData(bEntries[lhs.innerIdx]), lhs.innerKeep,
            outers[lhs.outerIdx].ids, bSet.entryData(bEntries[rhs.innerIdx]),
            rhs.innerKeep, outers[rhs.outerIdx].ids, lhs.totalLen);
      };

      if (cands.size() <= 16) {
        std::sort(cands.begin(), cands.end(),
                  [&](const SmallCand &lhs, const SmallCand &rhs) {
                    if (lhs.totalLen != rhs.totalLen)
                      return lhs.totalLen < rhs.totalLen;
                    return candLess(lhs, rhs);
                  });
        std::size_t totalWords = 0;
        for (std::size_t i = 0; i < cands.size(); ++i) {
          if (i == 0 || cands[i].totalLen != cands[i - 1].totalLen ||
              !candEq(cands[i], cands[i - 1]))
            totalWords += cands[i].totalLen;
        }
        storage.transformers.reserve(cands.size());
        storage.transformers.reserveArenaWords(totalWords);
        for (std::size_t i = 0; i < cands.size(); ++i) {
          if (i > 0 && cands[i].totalLen == cands[i - 1].totalLen &&
              candEq(cands[i], cands[i - 1]))
            continue;
          const auto &c = cands[i];
          const auto &outer = outers[c.outerIdx];
          storage.transformers.appendPreSortedSplit(
              c.poly, c.fh, bSet.entryData(bEntries[c.innerIdx]), c.innerKeep,
              outer.ids, outer.len);
        }
        return freeze(std::move(storage));
      }

      std::array<uint32_t, max_transformer_length + 2> offsets{};
      uint32_t acc = 0;
      for (uint32_t l = minLen; l <= maxLen; ++l) {
        offsets[l] = acc;
        acc += lenCounts[l];
      }
      offsets[maxLen + 1] = acc;
      std::array<uint32_t, max_transformer_length + 1> cursors{};
      for (uint32_t l = minLen; l <= maxLen; ++l)
        cursors[l] = offsets[l];
      if (sorted.capacity() < acc)
        sorted.reserve(acc);
      sorted.resize(acc);
      for (const auto &c : cands)
        sorted[cursors[c.totalLen]++] = c;

      std::size_t estWords = 0;
      for (const auto &c : sorted)
        estWords += c.totalLen;
      storage.transformers.reserve(cands.size());
      storage.transformers.reserveArenaWords(estWords);

      for (uint32_t l = minLen; l <= maxLen; ++l) {
        const uint32_t beginIdx = offsets[l];
        const uint32_t endIdx = offsets[l + 1];
        if (beginIdx == endIdx)
          continue;
        if (beginIdx + 1 == endIdx) {
          const auto &c = sorted[beginIdx];
          const auto &outer = outers[c.outerIdx];
          storage.transformers.appendPreSortedSplit(
              c.poly, c.fh, bSet.entryData(bEntries[c.innerIdx]), c.innerKeep,
              outer.ids, outer.len);
          continue;
        }
        std::sort(sorted.begin() + beginIdx, sorted.begin() + endIdx, candLess);
        for (uint32_t idx = beginIdx; idx < endIdx; ++idx) {
          if (idx > beginIdx && candEq(sorted[idx], sorted[idx - 1]))
            continue;
          const auto &c = sorted[idx];
          const auto &outer = outers[c.outerIdx];
          storage.transformers.appendPreSortedSplit(
              c.poly, c.fh, bSet.entryData(bEntries[c.innerIdx]), c.innerKeep,
              outer.ids, outer.len);
        }
      }
      return freeze(std::move(storage));
    }

    // Large path: shortest-first enumeration by composed length guarantees
    // monotone convergence on loops while preserving exact short paths.
    storage.transformers.reserve(max_transformers);

    const uint32_t bMaxLen = bEntries.back().length;
    const uint32_t aMaxLen = aEntries.back().length;
    const uint32_t bCap = std::min<uint32_t>(bMaxLen, max_transformer_length);
    const uint32_t aCap = std::min<uint32_t>(aMaxLen, max_transformer_length);

    std::array<uint32_t, max_transformer_length + 1> bStart{};
    std::array<uint32_t, max_transformer_length + 1> bEnd{};
    std::array<uint32_t, max_transformer_length + 1> aStart{};
    std::array<uint32_t, max_transformer_length + 1> aEnd{};
    bStart.fill(static_cast<uint32_t>(bEntries.size()));
    aStart.fill(static_cast<uint32_t>(aEntries.size()));

    for (uint32_t i = 0; i < bEntries.size(); ++i) {
      const uint32_t l = bEntries[i].length;
      if (l <= bCap) {
        if (bStart[l] > i)
          bStart[l] = i;
        bEnd[l] = i + 1;
      }
    }
    for (uint32_t i = 0; i < aEntries.size(); ++i) {
      const uint32_t l = aEntries[i].length;
      if (l <= aCap) {
        if (aStart[l] > i)
          aStart[l] = i;
        aEnd[l] = i + 1;
      }
    }

    if (!storage.overflow &&
        static_cast<std::size_t>(bMaxLen) + aMaxLen >
            max_transformer_length + 1) {
      storage.overflow = true;
    }

    struct SplitCandidate {
      uint64_t poly;
      uint64_t fh;
      const uint32_t *innerIds;
      const uint32_t *outerIds;
      uint32_t innerKeep;
      uint32_t outerLen;
    };

    auto candEq = [](const SplitCandidate &lhs, const SplitCandidate &rhs) {
      if (lhs.fh != rhs.fh ||
          lhs.innerKeep + lhs.outerLen != rhs.innerKeep + rhs.outerLen)
        return false;
      return detail::splitSeqEq(lhs.innerIds, lhs.innerKeep, lhs.outerIds, 0,
                                rhs.innerIds, rhs.innerKeep, rhs.outerIds,
                                lhs.innerKeep + lhs.outerLen);
    };

    auto candLess = [](const SplitCandidate &lhs, const SplitCandidate &rhs) {
      if (lhs.fh != rhs.fh)
        return lhs.fh < rhs.fh;
      return detail::splitSeqLess(lhs.innerIds, lhs.innerKeep, lhs.outerIds,
                                  rhs.innerIds, rhs.innerKeep, rhs.outerIds,
                                  lhs.innerKeep + lhs.outerLen);
    };

    thread_local std::vector<SplitCandidate> levelPool;
    levelPool.clear();
    const uint32_t minTarget =
        std::min<uint32_t>(max_transformer_length,
                           (bEntries.front().length + aEntries.front().length > 0
                                ? bEntries.front().length + aEntries.front().length - 1
                                : 0));

    for (uint32_t targetLen = minTarget; targetLen <= max_transformer_length;
         ++targetLen) {
      const std::size_t rem = max_transformers - storage.transformers.size();
      if (rem == 0) {
        storage.overflow = true;
        break;
      }

      levelPool.clear();
      uint64_t threshold = std::numeric_limits<uint64_t>::max();
      bool trimmedLevel = false;

      auto compactPool = [&](bool finalCompact) {
        std::sort(levelPool.begin(), levelPool.end(), candLess);
        levelPool.erase(std::unique(levelPool.begin(), levelPool.end(), candEq),
                        levelPool.end());
        if (levelPool.size() > rem) {
          trimmedLevel = true;
          storage.overflow = true;
          levelPool.resize(rem);
          threshold = levelPool.back().fh;
        } else if (finalCompact && trimmedLevel && levelPool.size() == rem) {
          threshold = levelPool.back().fh;
        }
      };

      const uint32_t minB = targetLen > aCap ? targetLen - aCap : 0;
      const uint32_t maxB = std::min<uint32_t>(targetLen + 1, bCap);

      for (uint32_t lenB = minB; lenB <= maxB; ++lenB) {
        if (bStart[lenB] >= bEnd[lenB])
          continue;

        // Non-folding pairs: lenB + lenA == targetLen
        if (lenB <= targetLen) {
          const uint32_t lenA = targetLen - lenB;
          if (lenA <= aCap && aStart[lenA] < aEnd[lenA]) {
            const uint64_t powA = detail::polyPow(lenA);
            for (uint32_t bi = bStart[lenB]; bi < bEnd[lenB]; ++bi) {
              const auto &inner = bEntries[bi];
              const uint32_t *innerIds = bSet.entryData(inner);
              const uint32_t innerLastId = lenB > 0 ? innerIds[lenB - 1] : 0;
              const uint64_t basePoly = inner.poly * powA;
              for (uint32_t ai = aStart[lenA]; ai < aEnd[lenA]; ++ai) {
                const auto &outer = aEntries[ai];
                const uint32_t *outerIds = aSet.entryData(outer);
                if (lenB > 0 && lenA > 0 &&
                    reg.canFold(innerLastId, outerIds[0]))
                  continue;
                const uint64_t poly = basePoly + outer.poly;
                const uint64_t fh = detail::finalSeqHash(poly, targetLen);
                if (fh > threshold) {
                  storage.overflow = true;
                  continue;
                }
                levelPool.push_back(SplitCandidate{
                    poly, fh, innerIds, outerIds, lenB, lenA});
                if (levelPool.size() >= rem * 2 && levelPool.size() >= 64)
                  compactPool(false);
              }
            }
          }
        }

        // Folding pairs: lenB + lenA == targetLen + 1
        if (lenB > 0) {
          const uint32_t lenA = targetLen + 1 - lenB;
          if (lenA > 0 && lenA <= aCap && aStart[lenA] < aEnd[lenA]) {
            const uint64_t powA = detail::polyPow(lenA);
            for (uint32_t bi = bStart[lenB]; bi < bEnd[lenB]; ++bi) {
              const auto &inner = bEntries[bi];
              const uint32_t *innerIds = bSet.entryData(inner);
              const uint32_t innerLastId = innerIds[lenB - 1];
              const uint64_t droppedPoly =
                  (inner.poly - reg.metaAt(innerLastId).hash) *
                  detail::kPolyBaseInv;
              const uint64_t basePoly = droppedPoly * powA;
              for (uint32_t ai = aStart[lenA]; ai < aEnd[lenA]; ++ai) {
                const auto &outer = aEntries[ai];
                const uint32_t *outerIds = aSet.entryData(outer);
                if (!reg.canFold(innerLastId, outerIds[0]))
                  continue;
                const uint64_t poly = basePoly + outer.poly;
                const uint64_t fh = detail::finalSeqHash(poly, targetLen);
                if (fh > threshold) {
                  storage.overflow = true;
                  continue;
                }
                levelPool.push_back(SplitCandidate{
                    poly, fh, innerIds, outerIds, lenB - 1, lenA});
                if (levelPool.size() >= rem * 2 && levelPool.size() >= 64)
                  compactPool(false);
              }
            }
          }
        }
      }

      if (!levelPool.empty()) {
        compactPool(true);
        for (const auto &c : levelPool) {
          storage.transformers.appendPreSortedSplit(
              c.poly, c.fh, c.innerIds, c.innerKeep, c.outerIds, c.outerLen);
        }
        if (storage.transformers.size() >= max_transformers && storage.overflow)
          break;
      }
    }

    if (!storage.overflow &&
        static_cast<std::size_t>(bMaxLen) + aMaxLen ==
            max_transformer_length + 1) {
      for (uint32_t lenB = 1; lenB <= bCap && !storage.overflow; ++lenB) {
        const uint32_t lenA = max_transformer_length + 1 - lenB;
        if (lenA > aCap || bStart[lenB] >= bEnd[lenB] ||
            aStart[lenA] >= aEnd[lenA])
          continue;
        for (uint32_t bi = bStart[lenB]; bi < bEnd[lenB] && !storage.overflow;
             ++bi) {
          const uint32_t lastId = bSet.entryData(bEntries[bi])[lenB - 1];
          for (uint32_t ai = aStart[lenA]; ai < aEnd[lenA]; ++ai) {
            if (!reg.canFold(lastId, aSet.entryData(aEntries[ai])[0])) {
              storage.overflow = true;
              break;
            }
          }
        }
      }
    }

    return freeze(std::move(storage));
  }

  /// Composes a single outer op after `inner` (`extend(singleton(outerOp),
  /// inner)`) without allocating a temporary singleton summary.
  static value_type extendOp(const Op &outerOp, const value_type &inner) {
    if (isZero(inner))
      return zero();
    if (isOne(inner))
      return singleton(outerOp);

    auto &reg = detail::OpRegistry<Op, OpLess>::instance();
    const uint32_t outerOpId = reg.intern(outerOp);
    const auto &outerMeta = reg.metaAt(outerOpId);

    typename value_type::Storage storage;
    storage.overflow = inner.overflow();
    insertWrite(storage.may_write, inner.mayWrites(), outerMeta.dest);

    const auto &innerSet = inner.transformers();
    const auto &innerEntries = innerSet.entries();
    const std::size_t reserveEntries =
        std::min<std::size_t>(max_transformers, innerEntries.size());
    storage.transformers.reserve(reserveEntries);

    struct OpCand {
      uint64_t poly;
      uint64_t fh;
      uint32_t innerIdx;
      uint16_t keep;
      uint16_t totalLen;
    };
    std::vector<OpCand> cands;
    cands.reserve(innerEntries.size());
    std::array<uint32_t, max_transformer_length + 1> lenCounts{};

    for (uint32_t ti = 0; ti < innerEntries.size(); ++ti) {
      const auto &t = innerEntries[ti];
      const uint32_t *tIds = innerSet.entryData(t);
      const uint32_t tLastId = t.length > 0 ? tIds[t.length - 1] : 0;
      const bool foldSeam =
          t.length > 0 && reg.canFoldWithOp(tLastId, outerOp, outerMeta);
      const uint16_t keep =
          static_cast<uint16_t>(foldSeam ? t.length - 1 : t.length);
      const std::size_t composedSize = static_cast<std::size_t>(keep) + 1;
      if (composedSize > max_transformer_length) {
        storage.overflow = true;
        continue;
      }
      const uint64_t basePoly =
          foldSeam
              ? (t.poly - reg.metaAt(tLastId).hash) * detail::kPolyBaseInv
              : t.poly;
      const uint64_t poly = basePoly * detail::kPolyBase + outerMeta.hash;
      const uint64_t fh = detail::finalSeqHash(poly, composedSize);
      const uint16_t tLen = static_cast<uint16_t>(composedSize);
      cands.push_back(OpCand{poly, fh, ti, keep, tLen});
      ++lenCounts[tLen];
    }

    if (cands.empty())
      return freeze(std::move(storage));

    auto candEq = [&](const OpCand &lhs, const OpCand &rhs) {
      if (lhs.fh != rhs.fh)
        return false;
      const uint32_t *li = innerSet.entryData(innerEntries[lhs.innerIdx]);
      const uint32_t *ri = innerSet.entryData(innerEntries[rhs.innerIdx]);
      return lhs.keep == rhs.keep &&
             (lhs.keep == 0 ||
              std::memcmp(li, ri, lhs.keep * sizeof(uint32_t)) == 0);
    };

    auto candLess = [&](const OpCand &lhs, const OpCand &rhs) {
      if (lhs.fh != rhs.fh)
        return lhs.fh < rhs.fh;
      const uint32_t *li = innerSet.entryData(innerEntries[lhs.innerIdx]);
      const uint32_t *ri = innerSet.entryData(innerEntries[rhs.innerIdx]);
      const uint32_t minKeep = std::min(lhs.keep, rhs.keep);
      for (uint32_t i = 0; i < minKeep; ++i) {
        if (li[i] != ri[i])
          return li[i] < ri[i];
      }
      const uint32_t lAt = lhs.keep <= minKeep ? outerOpId : li[minKeep];
      const uint32_t rAt = rhs.keep <= minKeep ? outerOpId : ri[minKeep];
      return lAt < rAt;
    };

    if (cands.size() <= 16) {
      std::sort(cands.begin(), cands.end(),
                [&](const OpCand &lhs, const OpCand &rhs) {
                  if (lhs.totalLen != rhs.totalLen)
                    return lhs.totalLen < rhs.totalLen;
                  return candLess(lhs, rhs);
                });
      for (std::size_t i = 0; i < cands.size(); ++i) {
        if (i > 0 && cands[i].totalLen == cands[i - 1].totalLen &&
            candEq(cands[i], cands[i - 1]))
          continue;
        if (storage.transformers.size() >= max_transformers) {
          storage.overflow = true;
          break;
        }
        const auto &c = cands[i];
        storage.transformers.appendPreSortedSplit(
            c.poly, c.fh, innerSet.entryData(innerEntries[c.innerIdx]),
            c.keep, &outerOpId, 1);
      }
      return freeze(std::move(storage));
    }

    std::array<uint32_t, max_transformer_length + 2> offsets{};
    uint32_t acc = 0;
    for (uint32_t l = 1; l <= max_transformer_length; ++l) {
      offsets[l] = acc;
      acc += lenCounts[l];
    }
    offsets[max_transformer_length + 1] = acc;
    std::array<uint32_t, max_transformer_length + 1> cursors{};
    std::memcpy(cursors.data(), offsets.data(),
                (max_transformer_length + 1) * sizeof(uint32_t));
    std::vector<OpCand> sorted(acc);
    for (const auto &c : cands)
      sorted[cursors[c.totalLen]++] = c;

    for (uint32_t l = 1; l <= max_transformer_length; ++l) {
      const uint32_t beginIdx = offsets[l];
      const uint32_t endIdx = offsets[l + 1];
      if (beginIdx == endIdx)
        continue;
      if (beginIdx + 1 == endIdx) {
        if (storage.transformers.size() >= max_transformers) {
          storage.overflow = true;
          break;
        }
        const auto &c = sorted[beginIdx];
        storage.transformers.appendPreSortedSplit(
            c.poly, c.fh, innerSet.entryData(innerEntries[c.innerIdx]),
            c.keep, &outerOpId, 1);
        continue;
      }
      std::sort(sorted.begin() + beginIdx, sorted.begin() + endIdx, candLess);
      for (uint32_t idx = beginIdx; idx < endIdx; ++idx) {
        if (idx > beginIdx && candEq(sorted[idx], sorted[idx - 1]))
          continue;
        if (storage.transformers.size() >= max_transformers) {
          storage.overflow = true;
          break;
        }
        const auto &c = sorted[idx];
        storage.transformers.appendPreSortedSplit(
            c.poly, c.fh, innerSet.entryData(innerEntries[c.innerIdx]),
            c.keep, &outerOpId, 1);
      }
      if (storage.transformers.size() >= max_transformers && storage.overflow)
        break;
    }
    return freeze(std::move(storage));
  }

  static value_type extend_lin(const value_type &a, const value_type &b) {
    return extend(a, b);
  }

  static value_type subtract(const value_type &a, const value_type &) {
    return a;
  }

private:
  static bool isZero(const value_type &value) { return !value.storage_; }

  static bool isOne(const value_type &value) {
    return !value.overflow() && value.mayWrites().empty() &&
           value.transformers().size() == 1 &&
           value.transformers().entries().front().length == 0;
  }

  static value_type freeze(typename value_type::Storage storage) {
    if (!storage.overflow && storage.transformers.empty() &&
        storage.may_write.empty()) {
      return zero();
    }
    return value_type(
        std::make_shared<const typename value_type::Storage>(
            std::move(storage)));
  }

  static bool writesCoveredBy(const typename value_type::write_set &sub,
                              const typename value_type::write_set &sup) {
    if (sub.empty())
      return true;
    if (sub.size() > sup.size())
      return false;
    return std::includes(sup.begin(), sup.end(), sub.begin(), sub.end());
  }

  static void mergeWrites(typename value_type::write_set &dst,
                          const typename value_type::write_set &a,
                          const typename value_type::write_set &b) {
    if (a.empty()) {
      dst = b;
      return;
    }
    if (b.empty() || a == b) {
      dst = a;
      return;
    }
    dst.reserve(a.size() + b.size());
    std::set_union(a.begin(), a.end(), b.begin(), b.end(),
                   std::back_inserter(dst));
  }

  static void insertWrite(typename value_type::write_set &dst,
                          const typename value_type::write_set &src,
                          const void *ptr) {
    dst = src;
    if (!ptr)
      return;
    auto it = std::lower_bound(dst.begin(), dst.end(), ptr);
    if (it == dst.end() || *it != ptr)
      dst.insert(it, ptr);
  }

  static void insertTransformer(
      typename value_type::Storage &storage,
      typename value_type::transformer_type transformer) {
    auto &reg = detail::OpRegistry<Op, OpLess>::instance();
    std::vector<uint32_t> ids;
    ids.reserve(transformer.size());
    for (const auto &op : transformer) {
      const uint32_t id = reg.intern(op);
      const void *dest = reg.metaAt(id).dest;
      if (dest) {
        auto it = std::lower_bound(storage.may_write.begin(),
                                   storage.may_write.end(), dest);
        if (it == storage.may_write.end() || *it != dest)
          storage.may_write.insert(it, dest);
      }
      if (!ids.empty() && reg.canFold(ids.back(), id))
        ids.back() = id;
      else
        ids.push_back(id);
    }
    if (ids.size() > max_transformer_length) {
      storage.overflow = true;
      return;
    }
    uint64_t poly = 0;
    for (uint32_t id : ids)
      poly = poly * detail::kPolyBase + reg.metaAt(id).hash;
    const uint64_t fh = detail::finalSeqHash(poly, ids.size());
    const typename value_type::transformer_set::Entry key{
        0, static_cast<uint32_t>(ids.size()), poly, fh};
    if (storage.transformers.size() >= max_transformers &&
        !storage.transformers.containsEntry(key, ids.data())) {
      storage.overflow = true;
      return;
    }
    storage.transformers.insertIds(ids.data(), static_cast<uint32_t>(ids.size()),
                                   poly);
  }
};

} // namespace npa

