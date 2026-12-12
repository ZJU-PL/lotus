#pragma once

#include "Utils/LLVM/SystemHeaders.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <set>
#include <vector>

namespace wpds {

/**
 * Domain of dataflow facts for WPDS-based analyses.
 *
 * Represents a set of facts (LLVM Values) with optional "universe" semantics.
 * Backed by an interned sparse 64-bit-word bitmap with 2-word inline storage
 * and copy-on-write heap blocks, while lazily materializing `std::set<Value *>`
 * when `getFacts()` is requested.
 */
class DataFlowFacts {
public:
  static constexpr std::uint32_t kInvalidId = 0xFFFFFFFFu;

  class UnionScratch {
  public:
    UnionScratch() noexcept;
    UnionScratch(const UnionScratch &) = delete;
    UnionScratch &operator=(const UnionScratch &) = delete;

    void clear() noexcept;
    void addId(std::uint32_t id);
    void addRawSet(const DataFlowFacts &set);
    void subtractSet(const DataFlowFacts &sub);
    bool testAndClearId(std::uint32_t id) noexcept;
    DataFlowFacts extractAndClear();

  private:
    void ensureWords(std::uint32_t maxW);
    void growTo(std::uint32_t maxW);

    static constexpr std::uint32_t kInlineWords = 256;
    static constexpr std::uint32_t kInlineMaskWords = kInlineWords >> 6;

    std::uint64_t inlineWords[kInlineWords];
    std::uint64_t inlineMask[kInlineMaskWords];
    std::uint64_t *wordsPtr = inlineWords;
    std::uint64_t *maskPtr = inlineMask;
    std::uint32_t capWords = kInlineWords;
    std::uint32_t zeroedWords = 0;
    std::uint32_t minMaskWord = 0xFFFFFFFFu;
    std::uint32_t maxMaskWord = 0;
    std::vector<std::uint64_t> heapWords;
    std::vector<std::uint64_t> heapMask;
    std::vector<std::uint32_t> extractIdx;
    std::vector<std::uint64_t> extractBits;
  };

  DataFlowFacts() noexcept = default;
  DataFlowFacts(const std::set<Value *> &facts);
  inline DataFlowFacts(const DataFlowFacts &other);
  inline DataFlowFacts(DataFlowFacts &&other) noexcept;
  inline ~DataFlowFacts();

  inline DataFlowFacts &operator=(const DataFlowFacts &other);
  inline DataFlowFacts &operator=(DataFlowFacts &&other) noexcept;
  bool operator==(const DataFlowFacts &other) const;

  // Required set operations for WPDS
  static DataFlowFacts EmptySet();
  static DataFlowFacts UniverseSet();
  static void ClearUniverse();
  static DataFlowFacts Union(const DataFlowFacts &x, const DataFlowFacts &y);
  static DataFlowFacts Intersect(const DataFlowFacts &x,
                                 const DataFlowFacts &y);
  static DataFlowFacts Diff(const DataFlowFacts &x, const DataFlowFacts &y);
  static bool Eq(const DataFlowFacts &x, const DataFlowFacts &y);
  static bool isSubsetOf(const DataFlowFacts &sub, const DataFlowFacts &sup);
  static bool rawDisjoint(const DataFlowFacts &x, const DataFlowFacts &y);
  static DataFlowFacts fromSortedIds(const std::uint32_t *ids, std::size_t n);

  // Get the underlying set of facts
  const std::set<Value *> &getFacts() const;
  void addFact(Value *val);
  void removeFact(Value *val);
  bool containsFact(Value *val) const;
  std::size_t size() const;
  bool isEmpty() const noexcept { return !is_universe && wordCount == 0; }
  bool isUniverse() const noexcept { return is_universe; }

  // Fast ID-level operations for client analyses and GenKillValue
  static std::uint32_t internValue(Value *val);
  static std::uint32_t findValueId(Value *val);
  static Value *valueAt(std::uint32_t id);

  void addFactId(std::uint32_t id);
  void removeFactId(std::uint32_t id);
  bool containsFactId(std::uint32_t id) const;

  bool rawContainsId(std::uint32_t id) const;
  std::size_t rawSize() const;
  std::uint64_t fastHash() const noexcept;
  void rawSpan(const std::uint32_t *&idx, const std::uint64_t *&bits,
               std::uint32_t &n) const noexcept {
    getRawSpan(idx, bits, n);
  }

  template <typename Fn>
  static void forEachRawWordIntersectionWithBIndex(const DataFlowFacts &a,
                                                   const DataFlowFacts &b,
                                                   Fn &&fn) {
    if (a.wordCount == 0 || b.wordCount == 0) {
      return;
    }
    const std::uint32_t *aIdx = nullptr;
    const std::uint64_t *aBits = nullptr;
    std::uint32_t aN = 0;
    a.getRawSpan(aIdx, aBits, aN);

    const std::uint32_t *bIdx = nullptr;
    const std::uint64_t *bBits = nullptr;
    std::uint32_t bN = 0;
    b.getRawSpan(bIdx, bBits, bN);

    if (aIdx[aN - 1] < bIdx[0] || bIdx[bN - 1] < aIdx[0]) {
      return;
    }

    if (aN <= 4 && bN > 4) {
      for (std::uint32_t i = 0; i < aN; ++i) {
        const std::uint32_t pos = searchWord(bIdx, bN, aIdx[i]);
        if (pos < bN && bIdx[pos] == aIdx[i]) {
          const std::uint64_t w = aBits[i] & bBits[pos];
          if (w != 0) {
            fn(pos, w, bBits[pos]);
          }
        }
      }
      return;
    }

    if (bN <= 4 && aN > 4) {
      for (std::uint32_t j = 0; j < bN; ++j) {
        const std::uint32_t pos = searchWord(aIdx, aN, bIdx[j]);
        if (pos < aN && aIdx[pos] == bIdx[j]) {
          const std::uint64_t w = aBits[pos] & bBits[j];
          if (w != 0) {
            fn(j, w, bBits[j]);
          }
        }
      }
      return;
    }

    std::uint32_t i = 0;
    std::uint32_t j = 0;
    while (i < aN && j < bN) {
      if (aIdx[i] < bIdx[j]) {
        ++i;
      } else if (bIdx[j] < aIdx[i]) {
        ++j;
      } else {
        const std::uint64_t w = aBits[i] & bBits[j];
        if (w != 0) {
          fn(j, w, bBits[j]);
        }
        ++i;
        ++j;
      }
    }
  }

  template <typename Fn> void forEachRawFactId(Fn &&fn) const {
    if (wordCount == 0) {
      return;
    }
    const std::uint32_t *idx = nullptr;
    const std::uint64_t *bits = nullptr;
    std::uint32_t n = 0;
    getRawSpan(idx, bits, n);
    for (std::uint32_t i = 0; i < n; ++i) {
      emitBits(idx[i], bits[i], fn);
    }
  }

  template <typename Fn>
  static void forEachRawIntersectionId(const DataFlowFacts &a,
                                       const DataFlowFacts &b, Fn &&fn) {
    if (a.wordCount == 0 || b.wordCount == 0) {
      return;
    }
    const std::uint32_t *aIdx = nullptr;
    const std::uint64_t *aBits = nullptr;
    std::uint32_t aN = 0;
    a.getRawSpan(aIdx, aBits, aN);

    const std::uint32_t *bIdx = nullptr;
    const std::uint64_t *bBits = nullptr;
    std::uint32_t bN = 0;
    b.getRawSpan(bIdx, bBits, bN);

    if (aIdx[aN - 1] < bIdx[0] || bIdx[bN - 1] < aIdx[0]) {
      return;
    }

    if (aN <= 4 && bN > 8) {
      for (std::uint32_t i = 0; i < aN; ++i) {
        const std::uint32_t pos = searchWord(bIdx, bN, aIdx[i]);
        if (pos < bN && bIdx[pos] == aIdx[i]) {
          const std::uint64_t w = aBits[i] & bBits[pos];
          if (w != 0) {
            emitBits(aIdx[i], w, fn);
          }
        }
      }
      return;
    }

    if (bN <= 4 && aN > 8) {
      for (std::uint32_t j = 0; j < bN; ++j) {
        const std::uint32_t pos = searchWord(aIdx, aN, bIdx[j]);
        if (pos < aN && aIdx[pos] == bIdx[j]) {
          const std::uint64_t w = aBits[pos] & bBits[j];
          if (w != 0) {
            emitBits(bIdx[j], w, fn);
          }
        }
      }
      return;
    }

    std::uint32_t i = 0;
    std::uint32_t j = 0;
    while (i < aN && j < bN) {
      if (aIdx[i] < bIdx[j]) {
        ++i;
      } else if (bIdx[j] < aIdx[i]) {
        ++j;
      } else {
        const std::uint64_t w = aBits[i] & bBits[j];
        if (w != 0) {
          emitBits(aIdx[i], w, fn);
        }
        ++i;
        ++j;
      }
    }
  }

  // Debug printing
  std::ostream &print(std::ostream &os) const;

private:
  static constexpr std::uint8_t kHeapMode = 0xFFu;

  struct alignas(8) HeapBlock {
    std::atomic<std::uint32_t> refCount;
    std::uint32_t numWords;
    std::uint32_t popcount;
    std::uint32_t hash32;

    std::uint64_t *bitsPtr() {
      return reinterpret_cast<std::uint64_t *>(this + 1);
    }
    const std::uint64_t *bitsPtr() const {
      return reinterpret_cast<const std::uint64_t *>(this + 1);
    }
    std::uint32_t *idxPtr() {
      return reinterpret_cast<std::uint32_t *>(bitsPtr() + numWords);
    }
    const std::uint32_t *idxPtr() const {
      return reinterpret_cast<const std::uint32_t *>(bitsPtr() + numWords);
    }
  };

  struct InlineStorage {
    std::uint64_t bits[2];
    std::uint32_t wordIdx[2];
  };

  bool is_universe = false;
  std::uint8_t wordCount = 0;
  union {
    InlineStorage inlineData;
    HeapBlock *heap;
  };
  mutable std::atomic<std::set<Value *> *> cachedFacts{nullptr};

  template <typename Fn>
  static void emitBits(std::uint32_t wordIdx, std::uint64_t w, Fn &&fn) {
    const std::uint32_t base = wordIdx << 6;
    while (w != 0) {
#if defined(__GNUC__) || defined(__clang__)
      const unsigned bit = static_cast<unsigned>(__builtin_ctzll(w));
#else
      unsigned bit = 0;
      std::uint64_t tmp = w;
      while ((tmp & 1ULL) == 0ULL) {
        tmp >>= 1;
        ++bit;
      }
#endif
      fn(base + bit);
      w &= (w - 1);
    }
  }

  static std::uint32_t searchWord(const std::uint32_t *idx, std::uint32_t n,
                                  std::uint32_t target) noexcept {
    std::uint32_t lo = 0;
    std::uint32_t hi = n;
    while (lo < hi) {
      const std::uint32_t mid = lo + ((hi - lo) >> 1);
      if (idx[mid] < target) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    return lo;
  }

  inline void releaseStorage() noexcept;
  void clearCachedFacts() noexcept;
  static void freeHeapBlock(HeapBlock *blk) noexcept;
  void getRawSpan(const std::uint32_t *&idx, const std::uint64_t *&bits,
                  std::uint32_t &n) const noexcept {
    if (wordCount == kHeapMode) {
      idx = heap->idxPtr();
      bits = heap->bitsPtr();
      n = heap->numWords;
    } else {
      idx = inlineData.wordIdx;
      bits = inlineData.bits;
      n = wordCount;
    }
  }

  void addRawId(std::uint32_t id);
  void removeRawId(std::uint32_t id);

  static DataFlowFacts fromRawWords(bool universe, const std::uint32_t *idx,
                                    const std::uint64_t *bits, std::uint32_t n,
                                    std::uint32_t popcount);
  static HeapBlock *allocHeapBlock(std::uint32_t numWords,
                                   std::uint32_t popcount);
  static DataFlowFacts unionRaw(bool resultUniverse, const DataFlowFacts &x,
                                const DataFlowFacts &y);
  static DataFlowFacts intersectRaw(bool resultUniverse, const DataFlowFacts &x,
                                    const DataFlowFacts &y);
  static DataFlowFacts diffRaw(bool resultUniverse, const DataFlowFacts &x,
                               const DataFlowFacts &y);
  static bool rawEq(const DataFlowFacts &x, const DataFlowFacts &y);
  static bool rawIsSubsetOf(const DataFlowFacts &sub, const DataFlowFacts &sup);
};

inline void DataFlowFacts::releaseStorage() noexcept {
  if (cachedFacts.load(std::memory_order_acquire) != nullptr) {
    clearCachedFacts();
  }
  if (wordCount == kHeapMode) {
    if (heap->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      freeHeapBlock(heap);
    }
    wordCount = 0;
  }
}

inline DataFlowFacts::DataFlowFacts(const DataFlowFacts &other)
    : is_universe(other.is_universe), wordCount(other.wordCount),
      cachedFacts(nullptr) {
  if (wordCount == kHeapMode) {
    heap = other.heap;
    heap->refCount.fetch_add(1, std::memory_order_relaxed);
  } else if (wordCount != 0) {
    inlineData = other.inlineData;
  }
}

inline DataFlowFacts::DataFlowFacts(DataFlowFacts &&other) noexcept
    : is_universe(other.is_universe), wordCount(other.wordCount),
      cachedFacts(other.cachedFacts.load(std::memory_order_acquire) != nullptr
                      ? other.cachedFacts.exchange(nullptr,
                                                   std::memory_order_acq_rel)
                      : nullptr) {
  if (wordCount == kHeapMode) {
    heap = other.heap;
  } else if (wordCount != 0) {
    inlineData = other.inlineData;
  }
  other.is_universe = false;
  other.wordCount = 0;
}

inline DataFlowFacts::~DataFlowFacts() { releaseStorage(); }

inline DataFlowFacts &DataFlowFacts::operator=(const DataFlowFacts &other) {
  if (this == &other) {
    return *this;
  }
  if (other.wordCount == kHeapMode) {
    other.heap->refCount.fetch_add(1, std::memory_order_relaxed);
  }
  releaseStorage();
  is_universe = other.is_universe;
  wordCount = other.wordCount;
  if (wordCount == kHeapMode) {
    heap = other.heap;
  } else if (wordCount != 0) {
    inlineData = other.inlineData;
  }
  return *this;
}

inline DataFlowFacts &DataFlowFacts::operator=(DataFlowFacts &&other) noexcept {
  if (this == &other) {
    return *this;
  }
  releaseStorage();
  is_universe = other.is_universe;
  wordCount = other.wordCount;
  if (wordCount == kHeapMode) {
    heap = other.heap;
  } else if (wordCount != 0) {
    inlineData = other.inlineData;
  }
  if (other.cachedFacts.load(std::memory_order_acquire) != nullptr) {
    cachedFacts.store(
        other.cachedFacts.exchange(nullptr, std::memory_order_acq_rel),
        std::memory_order_release);
  }
  other.is_universe = false;
  other.wordCount = 0;
  return *this;
}

} // namespace wpds
