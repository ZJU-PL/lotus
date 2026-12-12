/*
 *
 * Author: rainoftime
 */
#include "Dataflow/WPDS/Core/DataFlowFacts.h"

#include "llvm/ADT/DenseMap.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <vector>

namespace wpds {

namespace {

inline unsigned popcount64(std::uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<unsigned>(__builtin_popcountll(x));
#else
  x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
  x = (x & UINT64_C(0x3333333333333333)) +
      ((x >> 2) & UINT64_C(0x3333333333333333));
  return static_cast<unsigned>(
      (((x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f)) *
       UINT64_C(0x0101010101010101)) >>
      56);
#endif
}

inline unsigned ctz64(std::uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<unsigned>(__builtin_ctzll(x));
#else
  unsigned bit = 0;
  while ((x & 1ULL) == 0ULL) {
    x >>= 1;
    ++bit;
  }
  return bit;
#endif
}

inline std::uint32_t mixWordHash32(std::uint32_t wIdx,
                                   std::uint64_t bits) noexcept {
  std::uint64_t h =
      bits ^ (static_cast<std::uint64_t>(wIdx) * UINT64_C(0x9e3779b97f4a7c15));
  h ^= h >> 30;
  h *= UINT64_C(0xbf58476d1ce4e5b9);
  h ^= h >> 27;
  h *= UINT64_C(0x94d049bb133111eb);
  h ^= h >> 31;
  return static_cast<std::uint32_t>(h ^ (h >> 32));
}

class FactUniverse {
public:
  static FactUniverse &instance() {
    static FactUniverse universe;
    return universe;
  }

  std::uint32_t intern(Value *val) {
    if (val == nullptr) {
      std::uint32_t existing = nullId.load(std::memory_order_acquire);
      if (existing != DataFlowFacts::kInvalidId) {
        return existing;
      }
      std::unique_lock<std::shared_mutex> lock(mutex);
      existing = nullId.load(std::memory_order_relaxed);
      if (existing != DataFlowFacts::kInvalidId) {
        return existing;
      }
      const std::uint32_t id = allocateSlotLocked(nullptr);
      nullId.store(id, std::memory_order_release);
      return id;
    }

    {
      std::shared_lock<std::shared_mutex> lock(mutex);
      auto it = valueToId.find(val);
      if (it != valueToId.end()) {
        return it->second;
      }
    }

    std::unique_lock<std::shared_mutex> lock(mutex);
    auto it = valueToId.find(val);
    if (it != valueToId.end()) {
      return it->second;
    }
    const std::uint32_t id = allocateSlotLocked(val);
    valueToId.try_emplace(val, id);
    return id;
  }

  std::uint32_t find(Value *val) const {
    if (val == nullptr) {
      return nullId.load(std::memory_order_acquire);
    }
    std::shared_lock<std::shared_mutex> lock(mutex);
    auto it = valueToId.find(val);
    return it == valueToId.end() ? DataFlowFacts::kInvalidId : it->second;
  }

  void internBatch(const std::set<Value *> &values,
                   std::vector<std::uint32_t> &ids) {
    ids.clear();
    ids.reserve(values.size());
    std::unique_lock<std::shared_mutex> lock(mutex);
    for (Value *val : values) {
      if (val == nullptr) {
        std::uint32_t id = nullId.load(std::memory_order_relaxed);
        if (id == DataFlowFacts::kInvalidId) {
          id = allocateSlotLocked(nullptr);
          nullId.store(id, std::memory_order_release);
        }
        ids.push_back(id);
        continue;
      }
      auto it = valueToId.find(val);
      if (it != valueToId.end()) {
        ids.push_back(it->second);
      } else {
        const std::uint32_t id = allocateSlotLocked(val);
        valueToId.try_emplace(val, id);
        ids.push_back(id);
      }
    }
  }

  Value *valueAt(std::uint32_t id) const {
    const std::uint32_t blockIdx = id >> kBlockShift;
    const ValueBlock *block = blocks[blockIdx].load(std::memory_order_acquire);
    return block->values[id & kBlockMask].load(std::memory_order_relaxed);
  }

private:
  static constexpr std::uint32_t kBlockShift = 12;
  static constexpr std::uint32_t kBlockSize = 1u << kBlockShift;
  static constexpr std::uint32_t kBlockMask = kBlockSize - 1u;
  static constexpr std::uint32_t kMaxBlocks = 4096;

  struct ValueBlock {
    std::atomic<Value *> values[kBlockSize];
    ValueBlock() {
      for (auto &slot : values) {
        slot.store(nullptr, std::memory_order_relaxed);
      }
    }
  };

  FactUniverse() = default;
  ~FactUniverse() {
    for (auto &ptr : blocks) {
      delete ptr.load(std::memory_order_relaxed);
    }
  }

  std::uint32_t allocateSlotLocked(Value *val) {
    const std::uint32_t id = nextId++;
    const std::uint32_t blockIdx = id >> kBlockShift;
    ValueBlock *block = blocks[blockIdx].load(std::memory_order_relaxed);
    if (block == nullptr) {
      block = new ValueBlock();
      blocks[blockIdx].store(block, std::memory_order_release);
    }
    block->values[id & kBlockMask].store(val, std::memory_order_relaxed);
    return id;
  }

  mutable std::shared_mutex mutex;
  llvm::DenseMap<Value *, std::uint32_t> valueToId;
  std::array<std::atomic<ValueBlock *>, kMaxBlocks> blocks{};
  std::atomic<std::uint32_t> nullId{DataFlowFacts::kInvalidId};
  std::uint32_t nextId = 0;
};

constexpr std::uint32_t kStackWordCap = 128;

std::uint32_t binarySearchWord(const std::uint32_t *idx, std::uint32_t n,
                               std::uint32_t target) {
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

} // namespace

DataFlowFacts::HeapBlock *DataFlowFacts::allocHeapBlock(std::uint32_t numWords,
                                                        std::uint32_t popcount) {
  const std::size_t bytes =
      sizeof(HeapBlock) +
      static_cast<std::size_t>(numWords) *
          (sizeof(std::uint64_t) + sizeof(std::uint32_t));
  void *mem = ::operator new(bytes);
  auto *blk = new (mem) HeapBlock{};
  blk->refCount.store(1, std::memory_order_relaxed);
  blk->numWords = numWords;
  blk->popcount = popcount;
  blk->hash32 = 0;
  return blk;
}

void DataFlowFacts::clearCachedFacts() noexcept {
  if (cachedFacts.load(std::memory_order_acquire) != nullptr) {
    if (auto *old = cachedFacts.exchange(nullptr, std::memory_order_acq_rel)) {
      delete old;
    }
  }
}

void DataFlowFacts::freeHeapBlock(HeapBlock *blk) noexcept {
  blk->~HeapBlock();
  ::operator delete(blk);
}

DataFlowFacts DataFlowFacts::fromSortedIds(const std::uint32_t *ids,
                                           std::size_t n) {
  if (n == 0) {
    return DataFlowFacts();
  }
  std::uint32_t stackIdx[kStackWordCap];
  std::uint64_t stackBits[kStackWordCap];
  std::vector<std::uint32_t> heapIdxVec;
  std::vector<std::uint64_t> heapBitsVec;

  std::uint32_t *outIdx = stackIdx;
  std::uint64_t *outBits = stackBits;
  std::uint32_t outCap = kStackWordCap;
  std::uint32_t outLen = 0;
  bool onHeapVec = false;

  auto pushWord = [&](std::uint32_t wIdx, std::uint64_t wBits) {
    if (outLen == outCap) {
      if (!onHeapVec) {
        heapIdxVec.assign(stackIdx, stackIdx + outLen);
        heapBitsVec.assign(stackBits, stackBits + outLen);
        onHeapVec = true;
      }
      heapIdxVec.push_back(wIdx);
      heapBitsVec.push_back(wBits);
      outIdx = heapIdxVec.data();
      outBits = heapBitsVec.data();
      outCap = static_cast<std::uint32_t>(heapIdxVec.capacity());
      ++outLen;
    } else {
      outIdx[outLen] = wIdx;
      outBits[outLen] = wBits;
      ++outLen;
    }
  };

  std::uint32_t curWord = ids[0] >> 6;
  std::uint64_t curBits = 0;
  std::uint32_t uniqueCount = 0;
  for (std::size_t k = 0; k < n; ++k) {
    const std::uint32_t id = ids[k];
    const std::uint32_t w = id >> 6;
    if (w != curWord) {
      pushWord(curWord, curBits);
      curWord = w;
      curBits = 0;
    }
    const std::uint64_t mask = std::uint64_t{1} << (id & 63u);
    if ((curBits & mask) == 0) {
      curBits |= mask;
      ++uniqueCount;
    }
  }
  if (curBits != 0) {
    pushWord(curWord, curBits);
  }
  return fromRawWords(false, outIdx, outBits, outLen, uniqueCount);
}

DataFlowFacts::UnionScratch::UnionScratch() noexcept {
  std::memset(inlineMask, 0, sizeof(inlineMask));
}

void DataFlowFacts::UnionScratch::growTo(std::uint32_t maxW) {
  std::uint32_t newCap = capWords * 2u;
  const std::uint32_t needed = (maxW + 64u) & ~63u;
  if (newCap < needed) {
    newCap = needed;
  }
  const std::uint32_t oldMaskWords = capWords >> 6;
  const std::uint32_t newMaskWords = newCap >> 6;
  if (wordsPtr == inlineWords) {
    heapWords.assign(newCap, 0);
    if (zeroedWords > 0) {
      std::memcpy(heapWords.data(), inlineWords,
                  static_cast<std::size_t>(zeroedWords) * sizeof(std::uint64_t));
    }
    heapMask.assign(newMaskWords, 0);
    std::memcpy(heapMask.data(), inlineMask,
                static_cast<std::size_t>(oldMaskWords) * sizeof(std::uint64_t));
  } else {
    heapWords.resize(newCap, 0);
    heapMask.resize(newMaskWords, 0);
  }
  wordsPtr = heapWords.data();
  maskPtr = heapMask.data();
  capWords = newCap;
  zeroedWords = newCap;
}

void DataFlowFacts::UnionScratch::ensureWords(std::uint32_t maxW) {
  if (maxW < zeroedWords) {
    return;
  }
  if (maxW >= capWords) {
    growTo(maxW);
    return;
  }
  const std::uint32_t newZeroEnd = std::min(capWords, (maxW + 64u) & ~63u);
  std::memset(wordsPtr + zeroedWords, 0,
              static_cast<std::size_t>(newZeroEnd - zeroedWords) *
                  sizeof(std::uint64_t));
  zeroedWords = newZeroEnd;
}

void DataFlowFacts::UnionScratch::clear() noexcept {
  if (minMaskWord > maxMaskWord) {
    return;
  }
  for (std::uint32_t mw = minMaskWord; mw <= maxMaskWord; ++mw) {
    std::uint64_t m = maskPtr[mw];
    if (m == 0) {
      continue;
    }
    maskPtr[mw] = 0;
    const std::uint32_t wordBase = mw << 6;
    while (m != 0) {
      const unsigned tz = ctz64(m);
      m &= (m - 1);
      wordsPtr[wordBase + tz] = 0;
    }
  }
  minMaskWord = 0xFFFFFFFFu;
  maxMaskWord = 0;
}

void DataFlowFacts::UnionScratch::addId(std::uint32_t id) {
  const std::uint32_t w = id >> 6;
  const std::uint64_t mask = std::uint64_t{1} << (id & 63u);
  ensureWords(w);
  wordsPtr[w] |= mask;
  const std::uint32_t mw = w >> 6;
  maskPtr[mw] |= (std::uint64_t{1} << (w & 63u));
  if (mw < minMaskWord) {
    minMaskWord = mw;
  }
  if (mw > maxMaskWord) {
    maxMaskWord = mw;
  }
}

void DataFlowFacts::UnionScratch::addRawSet(const DataFlowFacts &set) {
  if (set.wordCount == 0) {
    return;
  }
  if (set.wordCount == 1) {
    const std::uint32_t w = set.inlineData.wordIdx[0];
    ensureWords(w);
    wordsPtr[w] |= set.inlineData.bits[0];
    const std::uint32_t mw = w >> 6;
    maskPtr[mw] |= (std::uint64_t{1} << (w & 63u));
    if (mw < minMaskWord) {
      minMaskWord = mw;
    }
    if (mw > maxMaskWord) {
      maxMaskWord = mw;
    }
    return;
  }
  if (set.wordCount == 2) {
    const std::uint32_t w0 = set.inlineData.wordIdx[0];
    const std::uint32_t w1 = set.inlineData.wordIdx[1];
    ensureWords(w1);
    wordsPtr[w0] |= set.inlineData.bits[0];
    wordsPtr[w1] |= set.inlineData.bits[1];
    const std::uint32_t mw0 = w0 >> 6;
    const std::uint32_t mw1 = w1 >> 6;
    maskPtr[mw0] |= (std::uint64_t{1} << (w0 & 63u));
    maskPtr[mw1] |= (std::uint64_t{1} << (w1 & 63u));
    if (mw0 < minMaskWord) {
      minMaskWord = mw0;
    }
    if (mw1 > maxMaskWord) {
      maxMaskWord = mw1;
    }
    return;
  }
  const std::uint32_t *idx = set.heap->idxPtr();
  const std::uint64_t *bits = set.heap->bitsPtr();
  const std::uint32_t n = set.heap->numWords;
  const std::uint32_t firstW = idx[0];
  const std::uint32_t maxW = idx[n - 1];
  ensureWords(maxW);
  const std::uint32_t firstMw = firstW >> 6;
  const std::uint32_t lastMw = maxW >> 6;
  if (firstMw < minMaskWord) {
    minMaskWord = firstMw;
  }
  if (lastMw > maxMaskWord) {
    maxMaskWord = lastMw;
  }
  if (maxW - firstW == n - 1u) {
    for (std::uint32_t i = 0; i < n; ++i) {
      wordsPtr[firstW + i] |= bits[i];
    }
    for (std::uint32_t mw = firstMw; mw <= lastMw; ++mw) {
      const std::uint32_t startBit = (mw == firstMw) ? (firstW & 63u) : 0u;
      const std::uint32_t endBit = (mw == lastMw) ? (maxW & 63u) : 63u;
      const unsigned span = endBit - startBit + 1u;
      const std::uint64_t rangeMask =
          (span == 64u) ? ~std::uint64_t{0}
                        : (((std::uint64_t{1} << span) - 1u) << startBit);
      maskPtr[mw] |= rangeMask;
    }
    return;
  }
  std::uint32_t curMw = firstMw;
  std::uint64_t curMask = 0;
  for (std::uint32_t i = 0; i < n; ++i) {
    const std::uint32_t w = idx[i];
    wordsPtr[w] |= bits[i];
    const std::uint32_t mw = w >> 6;
    if (mw != curMw) {
      maskPtr[curMw] |= curMask;
      curMw = mw;
      curMask = 0;
    }
    curMask |= (std::uint64_t{1} << (w & 63u));
  }
  maskPtr[curMw] |= curMask;
}

void DataFlowFacts::UnionScratch::subtractSet(const DataFlowFacts &sub) {
  if (minMaskWord > maxMaskWord || sub.isEmpty()) {
    return;
  }
  if (sub.wordCount == 0) {
    clear();
    return;
  }
  const std::uint32_t *idx = nullptr;
  const std::uint64_t *bits = nullptr;
  std::uint32_t n = 0;
  sub.getRawSpan(idx, bits, n);
  if (!sub.isUniverse()) {
    for (std::uint32_t i = 0; i < n; ++i) {
      const std::uint32_t w = idx[i];
      if (w >= zeroedWords) {
        break;
      }
      wordsPtr[w] &= ~bits[i];
    }
    return;
  }
  for (std::uint32_t mw = minMaskWord; mw <= maxMaskWord; ++mw) {
    std::uint64_t m = maskPtr[mw];
    const std::uint32_t wordBase = mw << 6;
    while (m != 0) {
      const unsigned tz = ctz64(m);
      m &= (m - 1);
      const std::uint32_t w = wordBase + tz;
      const std::uint32_t pos = binarySearchWord(idx, n, w);
      if (pos < n && idx[pos] == w) {
        wordsPtr[w] &= bits[pos];
      } else {
        wordsPtr[w] = 0;
      }
    }
  }
}

bool DataFlowFacts::UnionScratch::testAndClearId(std::uint32_t id) noexcept {
  const std::uint32_t w = id >> 6;
  if (w >= zeroedWords) {
    return false;
  }
  const std::uint64_t mask = std::uint64_t{1} << (id & 63u);
  const bool present = (wordsPtr[w] & mask) != 0;
  wordsPtr[w] &= ~mask;
  return present;
}

DataFlowFacts DataFlowFacts::UnionScratch::extractAndClear() {
  if (minMaskWord > maxMaskWord) {
    return DataFlowFacts::EmptySet();
  }
  std::uint32_t stackIdx[kStackWordCap];
  std::uint64_t stackBits[kStackWordCap];
  std::uint32_t *outIdx = stackIdx;
  std::uint64_t *outBits = stackBits;
  std::uint32_t outCap = kStackWordCap;
  std::uint32_t outN = 0;
  std::uint32_t pop = 0;
  bool onHeapVec = false;

  for (std::uint32_t mw = minMaskWord; mw <= maxMaskWord; ++mw) {
    std::uint64_t m = maskPtr[mw];
    if (m == 0) {
      continue;
    }
    maskPtr[mw] = 0;
    const std::uint32_t wordBase = mw << 6;
    while (m != 0) {
      const unsigned tz = ctz64(m);
      m &= (m - 1);
      const std::uint32_t w = wordBase + tz;
      const std::uint64_t val = wordsPtr[w];
      wordsPtr[w] = 0;
      if (val != 0) {
        if (outN == outCap) {
          if (!onHeapVec) {
            extractIdx.assign(stackIdx, stackIdx + outN);
            extractBits.assign(stackBits, stackBits + outN);
            onHeapVec = true;
          }
          outCap = std::max(outCap * 2u, outN + 64u);
          extractIdx.resize(outCap);
          extractBits.resize(outCap);
          outIdx = extractIdx.data();
          outBits = extractBits.data();
        }
        outIdx[outN] = w;
        outBits[outN] = val;
        pop += popcount64(val);
        ++outN;
      }
    }
  }
  minMaskWord = 0xFFFFFFFFu;
  maxMaskWord = 0;
  return fromRawWords(false, outIdx, outBits, outN, pop);
}

DataFlowFacts::DataFlowFacts(const std::set<Value *> &facts) {
  if (facts.empty()) {
    return;
  }
  std::vector<std::uint32_t> ids;
  FactUniverse::instance().internBatch(facts, ids);
  std::sort(ids.begin(), ids.end());
  *this = fromSortedIds(ids.data(), ids.size());
}

bool DataFlowFacts::operator==(const DataFlowFacts &other) const {
  if (is_universe != other.is_universe) {
    return false;
  }
  return rawEq(*this, other);
}

DataFlowFacts DataFlowFacts::EmptySet() { return DataFlowFacts(); }

DataFlowFacts DataFlowFacts::UniverseSet() {
  DataFlowFacts result;
  result.is_universe = true;
  return result;
}

void DataFlowFacts::ClearUniverse() {
  // No-op: Universe is represented symbolically and interned IDs stay valid.
}

DataFlowFacts DataFlowFacts::fromRawWords(bool universe,
                                          const std::uint32_t *idx,
                                          const std::uint64_t *bits,
                                          std::uint32_t n,
                                          std::uint32_t popcount) {
  DataFlowFacts result;
  result.is_universe = universe;
  if (n == 0) {
    return result;
  }
  if (n <= 2) {
    result.wordCount = static_cast<std::uint8_t>(n);
    for (std::uint32_t i = 0; i < n; ++i) {
      result.inlineData.wordIdx[i] = idx[i];
      result.inlineData.bits[i] = bits[i];
    }
    return result;
  }
  HeapBlock *blk = allocHeapBlock(n, popcount);
  std::memcpy(blk->bitsPtr(), bits, n * sizeof(std::uint64_t));
  std::memcpy(blk->idxPtr(), idx, n * sizeof(std::uint32_t));
  std::uint32_t h = 0;
  for (std::uint32_t i = 0; i < n; ++i) {
    h ^= mixWordHash32(idx[i], bits[i]);
  }
  blk->hash32 = h;
  result.wordCount = kHeapMode;
  result.heap = blk;
  return result;
}

std::uint64_t DataFlowFacts::fastHash() const noexcept {
  std::uint64_t h = is_universe ? UINT64_C(0x517cc1b727220a95) : 0ULL;
  h ^= static_cast<std::uint64_t>(wordCount) * UINT64_C(0x9e3779b97f4a7c15);
  if (wordCount == 0) {
    return h;
  }
  if (wordCount == kHeapMode) {
    h ^= static_cast<std::uint64_t>(heap->numWords) * UINT64_C(0xbf58476d1ce4e5b9);
    h ^= static_cast<std::uint64_t>(heap->popcount) * UINT64_C(0x94d049bb133111eb);
    h ^= static_cast<std::uint64_t>(heap->hash32) * UINT64_C(0x2545F4914F6CDD1D);
    return h;
  }
  for (std::uint8_t i = 0; i < wordCount; ++i) {
    h ^= static_cast<std::uint64_t>(
             mixWordHash32(inlineData.wordIdx[i], inlineData.bits[i])) *
         UINT64_C(0x9e3779b97f4a7c15);
    h = (h << 13) | (h >> 51);
  }
  return h;
}

bool DataFlowFacts::rawEq(const DataFlowFacts &x, const DataFlowFacts &y) {
  if (x.wordCount != y.wordCount) {
    return false;
  }
  if (x.wordCount == 0) {
    return true;
  }
  if (x.wordCount == kHeapMode) {
    if (x.heap == y.heap) {
      return true;
    }
    if (x.heap->numWords != y.heap->numWords ||
        x.heap->popcount != y.heap->popcount ||
        x.heap->hash32 != y.heap->hash32) {
      return false;
    }
    const std::uint32_t n = x.heap->numWords;
    return std::memcmp(x.heap->idxPtr(), y.heap->idxPtr(),
                       n * sizeof(std::uint32_t)) == 0 &&
           std::memcmp(x.heap->bitsPtr(), y.heap->bitsPtr(),
                       n * sizeof(std::uint64_t)) == 0;
  }
  for (std::uint8_t i = 0; i < x.wordCount; ++i) {
    if (x.inlineData.wordIdx[i] != y.inlineData.wordIdx[i] ||
        x.inlineData.bits[i] != y.inlineData.bits[i]) {
      return false;
    }
  }
  return true;
}

bool DataFlowFacts::rawIsSubsetOf(const DataFlowFacts &sub,
                                  const DataFlowFacts &sup) {
  if (sub.wordCount == 0) {
    return true;
  }
  if (sup.wordCount == 0) {
    return false;
  }
  if (sub.wordCount <= 2 && sup.wordCount <= 2) {
    if (sub.wordCount == 1 && sup.wordCount == 1) {
      return sub.inlineData.wordIdx[0] == sup.inlineData.wordIdx[0] &&
             (sup.inlineData.bits[0] & sub.inlineData.bits[0]) ==
                 sub.inlineData.bits[0];
    }
    if (sub.wordCount == 1) {
      const std::uint32_t w = sub.inlineData.wordIdx[0];
      const std::uint64_t b = sub.inlineData.bits[0];
      if (w == sup.inlineData.wordIdx[0]) {
        return (sup.inlineData.bits[0] & b) == b;
      }
      if (w == sup.inlineData.wordIdx[1]) {
        return (sup.inlineData.bits[1] & b) == b;
      }
      return false;
    }
    if (sup.wordCount == 1) {
      return false;
    }
    return sub.inlineData.wordIdx[0] == sup.inlineData.wordIdx[0] &&
           sub.inlineData.wordIdx[1] == sup.inlineData.wordIdx[1] &&
           (sup.inlineData.bits[0] & sub.inlineData.bits[0]) ==
               sub.inlineData.bits[0] &&
           (sup.inlineData.bits[1] & sub.inlineData.bits[1]) ==
               sub.inlineData.bits[1];
  }
  if (sub.wordCount == kHeapMode && sup.wordCount == kHeapMode) {
    if (sub.heap == sup.heap) {
      return true;
    }
    if (sub.heap->numWords > sup.heap->numWords ||
        sub.heap->popcount > sup.heap->popcount) {
      return false;
    }
    if (sub.heap->numWords == sup.heap->numWords &&
        sub.heap->popcount == sup.heap->popcount &&
        sub.heap->hash32 != sup.heap->hash32) {
      return false;
    }
  }

  const std::uint32_t *subIdx = nullptr;
  const std::uint64_t *subBits = nullptr;
  std::uint32_t subN = 0;
  sub.getRawSpan(subIdx, subBits, subN);

  const std::uint32_t *supIdx = nullptr;
  const std::uint64_t *supBits = nullptr;
  std::uint32_t supN = 0;
  sup.getRawSpan(supIdx, supBits, supN);

  if (subN > supN || subIdx[0] < supIdx[0] ||
      subIdx[subN - 1] > supIdx[supN - 1]) {
    return false;
  }

  if (subN == supN) {
    for (std::uint32_t k = 0; k < subN; ++k) {
      if (subIdx[k] != supIdx[k] ||
          (supBits[k] & subBits[k]) != subBits[k]) {
        return false;
      }
    }
    return true;
  }

  if (subN <= 4 && supN > 4) {
    for (std::uint32_t i = 0; i < subN; ++i) {
      const std::uint32_t pos = binarySearchWord(supIdx, supN, subIdx[i]);
      if (pos >= supN || supIdx[pos] != subIdx[i] ||
          (supBits[pos] & subBits[i]) != subBits[i]) {
        return false;
      }
    }
    return true;
  }

  std::uint32_t i = 0;
  std::uint32_t j = 0;
  while (i < subN && j < supN) {
    if (subIdx[i] < supIdx[j]) {
      return false;
    }
    if (subIdx[i] > supIdx[j]) {
      const std::uint32_t remSub = subN - i;
      const std::uint32_t remSup = supN - j;
      if (remSub >= remSup) {
        return false;
      }
      ++j;
      if (j < supN && subIdx[i] > supIdx[j]) {
        std::uint32_t step = 2;
        std::uint32_t lo = j;
        std::uint32_t hi = std::min(supN, j + step);
        while (hi < supN && supIdx[hi] < subIdx[i]) {
          lo = hi;
          step <<= 1;
          hi = std::min(supN, lo + step);
        }
        j = lo + binarySearchWord(supIdx + lo, hi - lo, subIdx[i]);
        if (j >= supN || remSub > (supN - j)) {
          return false;
        }
      }
    } else {
      if ((supBits[j] & subBits[i]) != subBits[i]) {
        return false;
      }
      ++i;
      ++j;
    }
  }
  return i == subN;
}

bool DataFlowFacts::rawDisjoint(const DataFlowFacts &x,
                                const DataFlowFacts &y) {
  if (x.wordCount == 0 || y.wordCount == 0) {
    return true;
  }
  if (x.wordCount == 1 && y.wordCount == 1) {
    return x.inlineData.wordIdx[0] != y.inlineData.wordIdx[0] ||
           (x.inlineData.bits[0] & y.inlineData.bits[0]) == 0;
  }
  if (x.wordCount == kHeapMode && y.wordCount == kHeapMode &&
      x.heap == y.heap) {
    return false;
  }

  const std::uint32_t *xIdx = nullptr;
  const std::uint64_t *xBits = nullptr;
  std::uint32_t xN = 0;
  x.getRawSpan(xIdx, xBits, xN);

  const std::uint32_t *yIdx = nullptr;
  const std::uint64_t *yBits = nullptr;
  std::uint32_t yN = 0;
  y.getRawSpan(yIdx, yBits, yN);

  if (xIdx[xN - 1] < yIdx[0] || yIdx[yN - 1] < xIdx[0]) {
    return true;
  }

  if (xN > yN) {
    std::swap(xIdx, yIdx);
    std::swap(xBits, yBits);
    std::swap(xN, yN);
  }
  if (xN <= 4 && yN > 4) {
    for (std::uint32_t i = 0; i < xN; ++i) {
      const std::uint32_t pos = binarySearchWord(yIdx, yN, xIdx[i]);
      if (pos < yN && yIdx[pos] == xIdx[i] &&
          (xBits[i] & yBits[pos]) != 0) {
        return false;
      }
    }
    return true;
  }

  std::uint32_t i = 0;
  std::uint32_t j = 0;
  while (i < xN && j < yN) {
    if (xIdx[i] < yIdx[j]) {
      ++i;
    } else if (yIdx[j] < xIdx[i]) {
      ++j;
    } else {
      if ((xBits[i] & yBits[j]) != 0) {
        return false;
      }
      ++i;
      ++j;
    }
  }
  return true;
}

DataFlowFacts DataFlowFacts::unionRaw(bool resultUniverse,
                                      const DataFlowFacts &x,
                                      const DataFlowFacts &y) {
  auto withUniverse = [resultUniverse](const DataFlowFacts &src) {
    if (src.is_universe == resultUniverse) {
      return src;
    }
    DataFlowFacts copy(src);
    copy.is_universe = resultUniverse;
    return copy;
  };

  if (x.wordCount == 0) {
    return withUniverse(y);
  }
  if (y.wordCount == 0) {
    return withUniverse(x);
  }
  if (x.wordCount == kHeapMode && y.wordCount == kHeapMode &&
      x.heap == y.heap) {
    return withUniverse(x);
  }

  const std::uint32_t *xIdx = nullptr;
  const std::uint64_t *xBits = nullptr;
  std::uint32_t xN = 0;
  x.getRawSpan(xIdx, xBits, xN);

  const std::uint32_t *yIdx = nullptr;
  const std::uint64_t *yBits = nullptr;
  std::uint32_t yN = 0;
  y.getRawSpan(yIdx, yBits, yN);

  if (yN <= 2 && xN > 8) {
    bool contained = true;
    for (std::uint32_t k = 0; k < yN; ++k) {
      const std::uint32_t pos = binarySearchWord(xIdx, xN, yIdx[k]);
      if (pos >= xN || xIdx[pos] != yIdx[k] ||
          (xBits[pos] & yBits[k]) != yBits[k]) {
        contained = false;
        break;
      }
    }
    if (contained) {
      return withUniverse(x);
    }
  } else if (xN <= 2 && yN > 8) {
    bool contained = true;
    for (std::uint32_t k = 0; k < xN; ++k) {
      const std::uint32_t pos = binarySearchWord(yIdx, yN, xIdx[k]);
      if (pos >= yN || yIdx[pos] != xIdx[k] ||
          (yBits[pos] & xBits[k]) != xBits[k]) {
        contained = false;
        break;
      }
    }
    if (contained) {
      return withUniverse(y);
    }
  }

  std::uint32_t stackIdx[kStackWordCap];
  std::uint64_t stackBits[kStackWordCap];
  std::vector<std::uint32_t> vecIdx;
  std::vector<std::uint64_t> vecBits;

  const std::uint32_t maxOut = xN + yN;
  std::uint32_t *outIdx = stackIdx;
  std::uint64_t *outBits = stackBits;
  if (maxOut > kStackWordCap) {
    vecIdx.resize(maxOut);
    vecBits.resize(maxOut);
    outIdx = vecIdx.data();
    outBits = vecBits.data();
  }

  std::uint32_t outN = 0;
  std::uint32_t pop = 0;
  bool eqX = true;
  bool eqY = true;
  std::uint32_t i = 0;
  std::uint32_t j = 0;

  while (i < xN && j < yN) {
    if (xIdx[i] < yIdx[j]) {
      outIdx[outN] = xIdx[i];
      outBits[outN] = xBits[i];
      pop += popcount64(xBits[i]);
      ++outN;
      eqY = false;
      ++i;
    } else if (yIdx[j] < xIdx[i]) {
      outIdx[outN] = yIdx[j];
      outBits[outN] = yBits[j];
      pop += popcount64(yBits[j]);
      ++outN;
      eqX = false;
      ++j;
    } else {
      const std::uint64_t merged = xBits[i] | yBits[j];
      outIdx[outN] = xIdx[i];
      outBits[outN] = merged;
      pop += popcount64(merged);
      ++outN;
      if (merged != xBits[i]) {
        eqX = false;
      }
      if (merged != yBits[j]) {
        eqY = false;
      }
      ++i;
      ++j;
    }
  }
  while (i < xN) {
    outIdx[outN] = xIdx[i];
    outBits[outN] = xBits[i];
    pop += popcount64(xBits[i]);
    ++outN;
    eqY = false;
    ++i;
  }
  while (j < yN) {
    outIdx[outN] = yIdx[j];
    outBits[outN] = yBits[j];
    pop += popcount64(yBits[j]);
    ++outN;
    eqX = false;
    ++j;
  }

  if (eqX) {
    return withUniverse(x);
  }
  if (eqY) {
    return withUniverse(y);
  }
  return fromRawWords(resultUniverse, outIdx, outBits, outN, pop);
}

DataFlowFacts DataFlowFacts::intersectRaw(bool resultUniverse,
                                          const DataFlowFacts &x,
                                          const DataFlowFacts &y) {
  auto withUniverse = [resultUniverse](const DataFlowFacts &src) {
    if (src.is_universe == resultUniverse) {
      return src;
    }
    DataFlowFacts copy(src);
    copy.is_universe = resultUniverse;
    return copy;
  };
  auto emptyWithUniverse = [resultUniverse]() {
    return resultUniverse ? UniverseSet() : EmptySet();
  };

  if (x.wordCount == 0 || y.wordCount == 0) {
    return emptyWithUniverse();
  }
  if (x.wordCount == kHeapMode && y.wordCount == kHeapMode &&
      x.heap == y.heap) {
    return withUniverse(x);
  }

  const std::uint32_t *xIdx = nullptr;
  const std::uint64_t *xBits = nullptr;
  std::uint32_t xN = 0;
  x.getRawSpan(xIdx, xBits, xN);

  const std::uint32_t *yIdx = nullptr;
  const std::uint64_t *yBits = nullptr;
  std::uint32_t yN = 0;
  y.getRawSpan(yIdx, yBits, yN);

  if (xN <= 4 && yN > 8) {
    std::uint32_t outIdx[4];
    std::uint64_t outBits[4];
    std::uint32_t outN = 0;
    std::uint32_t pop = 0;
    bool eqX = true;
    for (std::uint32_t i = 0; i < xN; ++i) {
      const std::uint32_t pos = binarySearchWord(yIdx, yN, xIdx[i]);
      if (pos < yN && yIdx[pos] == xIdx[i]) {
        const std::uint64_t w = xBits[i] & yBits[pos];
        if (w != 0) {
          outIdx[outN] = xIdx[i];
          outBits[outN] = w;
          pop += popcount64(w);
          ++outN;
          if (w != xBits[i]) {
            eqX = false;
          }
          continue;
        }
      }
      eqX = false;
    }
    if (eqX) {
      return withUniverse(x);
    }
    return fromRawWords(resultUniverse, outIdx, outBits, outN, pop);
  }

  if (yN <= 4 && xN > 8) {
    std::uint32_t outIdx[4];
    std::uint64_t outBits[4];
    std::uint32_t outN = 0;
    std::uint32_t pop = 0;
    bool eqY = true;
    for (std::uint32_t j = 0; j < yN; ++j) {
      const std::uint32_t pos = binarySearchWord(xIdx, xN, yIdx[j]);
      if (pos < xN && xIdx[pos] == yIdx[j]) {
        const std::uint64_t w = xBits[pos] & yBits[j];
        if (w != 0) {
          outIdx[outN] = yIdx[j];
          outBits[outN] = w;
          pop += popcount64(w);
          ++outN;
          if (w != yBits[j]) {
            eqY = false;
          }
          continue;
        }
      }
      eqY = false;
    }
    if (eqY) {
      return withUniverse(y);
    }
    return fromRawWords(resultUniverse, outIdx, outBits, outN, pop);
  }

  std::uint32_t stackIdx[kStackWordCap];
  std::uint64_t stackBits[kStackWordCap];
  std::vector<std::uint32_t> vecIdx;
  std::vector<std::uint64_t> vecBits;

  const std::uint32_t maxOut = std::min(xN, yN);
  std::uint32_t *outIdx = stackIdx;
  std::uint64_t *outBits = stackBits;
  if (maxOut > kStackWordCap) {
    vecIdx.resize(maxOut);
    vecBits.resize(maxOut);
    outIdx = vecIdx.data();
    outBits = vecBits.data();
  }

  std::uint32_t outN = 0;
  std::uint32_t pop = 0;
  bool eqX = true;
  bool eqY = true;
  std::uint32_t i = 0;
  std::uint32_t j = 0;

  while (i < xN && j < yN) {
    if (xIdx[i] < yIdx[j]) {
      eqX = false;
      ++i;
    } else if (yIdx[j] < xIdx[i]) {
      eqY = false;
      ++j;
    } else {
      const std::uint64_t w = xBits[i] & yBits[j];
      if (w != 0) {
        outIdx[outN] = xIdx[i];
        outBits[outN] = w;
        pop += popcount64(w);
        ++outN;
        if (w != xBits[i]) {
          eqX = false;
        }
        if (w != yBits[j]) {
          eqY = false;
        }
      } else {
        eqX = false;
        eqY = false;
      }
      ++i;
      ++j;
    }
  }
  if (i < xN) {
    eqX = false;
  }
  if (j < yN) {
    eqY = false;
  }

  if (eqX) {
    return withUniverse(x);
  }
  if (eqY) {
    return withUniverse(y);
  }
  return fromRawWords(resultUniverse, outIdx, outBits, outN, pop);
}

DataFlowFacts DataFlowFacts::diffRaw(bool resultUniverse,
                                     const DataFlowFacts &x,
                                     const DataFlowFacts &y) {
  auto withUniverse = [resultUniverse](const DataFlowFacts &src) {
    if (src.is_universe == resultUniverse) {
      return src;
    }
    DataFlowFacts copy(src);
    copy.is_universe = resultUniverse;
    return copy;
  };
  auto emptyWithUniverse = [resultUniverse]() {
    return resultUniverse ? UniverseSet() : EmptySet();
  };

  if (x.wordCount == 0) {
    return emptyWithUniverse();
  }
  if (y.wordCount == 0) {
    return withUniverse(x);
  }
  if (x.wordCount == kHeapMode && y.wordCount == kHeapMode &&
      x.heap == y.heap) {
    return emptyWithUniverse();
  }

  const std::uint32_t *xIdx = nullptr;
  const std::uint64_t *xBits = nullptr;
  std::uint32_t xN = 0;
  x.getRawSpan(xIdx, xBits, xN);

  const std::uint32_t *yIdx = nullptr;
  const std::uint64_t *yBits = nullptr;
  std::uint32_t yN = 0;
  y.getRawSpan(yIdx, yBits, yN);

  if (yN <= 4 && xN > 8) {
    bool disjoint = true;
    for (std::uint32_t j = 0; j < yN; ++j) {
      const std::uint32_t pos = binarySearchWord(xIdx, xN, yIdx[j]);
      if (pos < xN && xIdx[pos] == yIdx[j] && (xBits[pos] & yBits[j]) != 0) {
        disjoint = false;
        break;
      }
    }
    if (disjoint) {
      return withUniverse(x);
    }
  }

  std::uint32_t stackIdx[kStackWordCap];
  std::uint64_t stackBits[kStackWordCap];
  std::vector<std::uint32_t> vecIdx;
  std::vector<std::uint64_t> vecBits;

  std::uint32_t *outIdx = stackIdx;
  std::uint64_t *outBits = stackBits;
  if (xN > kStackWordCap) {
    vecIdx.resize(xN);
    vecBits.resize(xN);
    outIdx = vecIdx.data();
    outBits = vecBits.data();
  }

  std::uint32_t outN = 0;
  std::uint32_t pop = 0;
  bool eqX = true;
  std::uint32_t i = 0;
  std::uint32_t j = 0;

  while (i < xN && j < yN) {
    if (xIdx[i] < yIdx[j]) {
      outIdx[outN] = xIdx[i];
      outBits[outN] = xBits[i];
      pop += popcount64(xBits[i]);
      ++outN;
      ++i;
    } else if (yIdx[j] < xIdx[i]) {
      ++j;
    } else {
      const std::uint64_t w = xBits[i] & ~yBits[j];
      if (w != xBits[i]) {
        eqX = false;
      }
      if (w != 0) {
        outIdx[outN] = xIdx[i];
        outBits[outN] = w;
        pop += popcount64(w);
        ++outN;
      }
      ++i;
      ++j;
    }
  }
  while (i < xN) {
    outIdx[outN] = xIdx[i];
    outBits[outN] = xBits[i];
    pop += popcount64(xBits[i]);
    ++outN;
    ++i;
  }

  if (eqX) {
    return withUniverse(x);
  }
  return fromRawWords(resultUniverse, outIdx, outBits, outN, pop);
}

DataFlowFacts DataFlowFacts::Union(const DataFlowFacts &x,
                                   const DataFlowFacts &y) {
  if (x.is_universe && y.is_universe) {
    return intersectRaw(true, x, y);
  }
  if (x.is_universe) {
    return diffRaw(true, x, y);
  }
  if (y.is_universe) {
    return diffRaw(true, y, x);
  }
  return unionRaw(false, x, y);
}

DataFlowFacts DataFlowFacts::Intersect(const DataFlowFacts &x,
                                       const DataFlowFacts &y) {
  if (x.is_universe && y.is_universe) {
    return unionRaw(true, x, y);
  }
  if (x.is_universe) {
    return diffRaw(false, y, x);
  }
  if (y.is_universe) {
    return diffRaw(false, x, y);
  }
  return intersectRaw(false, x, y);
}

DataFlowFacts DataFlowFacts::Diff(const DataFlowFacts &x,
                                  const DataFlowFacts &y) {
  if (x.is_universe && y.is_universe) {
    return diffRaw(false, y, x);
  }
  if (y.is_universe) {
    return intersectRaw(false, x, y);
  }
  if (x.is_universe) {
    return unionRaw(true, x, y);
  }
  return diffRaw(false, x, y);
}

bool DataFlowFacts::Eq(const DataFlowFacts &x, const DataFlowFacts &y) {
  return x == y;
}

bool DataFlowFacts::isSubsetOf(const DataFlowFacts &sub,
                               const DataFlowFacts &sup) {
  if (!sub.is_universe && !sup.is_universe) {
    return rawIsSubsetOf(sub, sup);
  }
  if (sub.is_universe && !sup.is_universe) {
    return false;
  }
  if (!sub.is_universe && sup.is_universe) {
    return rawDisjoint(sub, sup);
  }
  return rawIsSubsetOf(sup, sub);
}

const std::set<Value *> &DataFlowFacts::getFacts() const {
  if (wordCount == 0) {
    static const std::set<Value *> emptySet;
    return emptySet;
  }
  std::set<Value *> *cached = cachedFacts.load(std::memory_order_acquire);
  if (cached != nullptr) {
    return *cached;
  }
  auto *built = new std::set<Value *>();
  auto &universe = FactUniverse::instance();
  forEachRawFactId(
      [built, &universe](std::uint32_t id) { built->insert(universe.valueAt(id)); });
  std::set<Value *> *expected = nullptr;
  if (!cachedFacts.compare_exchange_strong(expected, built,
                                           std::memory_order_release,
                                           std::memory_order_acquire)) {
    delete built;
    return *expected;
  }
  return *built;
}

std::uint32_t DataFlowFacts::internValue(Value *val) {
  return FactUniverse::instance().intern(val);
}

std::uint32_t DataFlowFacts::findValueId(Value *val) {
  return FactUniverse::instance().find(val);
}

Value *DataFlowFacts::valueAt(std::uint32_t id) {
  return FactUniverse::instance().valueAt(id);
}

void DataFlowFacts::addRawId(std::uint32_t id) {
  const std::uint32_t wIdx = id >> 6;
  const std::uint64_t mask = std::uint64_t{1} << (id & 63u);

  if (wordCount == 0) {
    clearCachedFacts();
    wordCount = 1;
    inlineData.wordIdx[0] = wIdx;
    inlineData.bits[0] = mask;
    return;
  }

  if (wordCount == 1) {
    if (inlineData.wordIdx[0] == wIdx) {
      if ((inlineData.bits[0] & mask) != 0) {
        return;
      }
      clearCachedFacts();
      inlineData.bits[0] |= mask;
      return;
    }
    clearCachedFacts();
    if (inlineData.wordIdx[0] < wIdx) {
      inlineData.wordIdx[1] = wIdx;
      inlineData.bits[1] = mask;
    } else {
      inlineData.wordIdx[1] = inlineData.wordIdx[0];
      inlineData.bits[1] = inlineData.bits[0];
      inlineData.wordIdx[0] = wIdx;
      inlineData.bits[0] = mask;
    }
    wordCount = 2;
    return;
  }

  if (wordCount == 2) {
    for (std::uint8_t i = 0; i < 2; ++i) {
      if (inlineData.wordIdx[i] == wIdx) {
        if ((inlineData.bits[i] & mask) != 0) {
          return;
        }
        clearCachedFacts();
        inlineData.bits[i] |= mask;
        return;
      }
    }
    clearCachedFacts();
    const std::uint32_t pop =
        popcount64(inlineData.bits[0]) + popcount64(inlineData.bits[1]) + 1u;
    HeapBlock *blk = allocHeapBlock(3, pop);
    std::uint32_t *outIdx = blk->idxPtr();
    std::uint64_t *outBits = blk->bitsPtr();
    if (wIdx < inlineData.wordIdx[0]) {
      outIdx[0] = wIdx;
      outBits[0] = mask;
      outIdx[1] = inlineData.wordIdx[0];
      outBits[1] = inlineData.bits[0];
      outIdx[2] = inlineData.wordIdx[1];
      outBits[2] = inlineData.bits[1];
    } else if (wIdx < inlineData.wordIdx[1]) {
      outIdx[0] = inlineData.wordIdx[0];
      outBits[0] = inlineData.bits[0];
      outIdx[1] = wIdx;
      outBits[1] = mask;
      outIdx[2] = inlineData.wordIdx[1];
      outBits[2] = inlineData.bits[1];
    } else {
      outIdx[0] = inlineData.wordIdx[0];
      outBits[0] = inlineData.bits[0];
      outIdx[1] = inlineData.wordIdx[1];
      outBits[1] = inlineData.bits[1];
      outIdx[2] = wIdx;
      outBits[2] = mask;
    }
    blk->hash32 = mixWordHash32(outIdx[0], outBits[0]) ^
                  mixWordHash32(outIdx[1], outBits[1]) ^
                  mixWordHash32(outIdx[2], outBits[2]);
    wordCount = kHeapMode;
    heap = blk;
    return;
  }

  const std::uint32_t n = heap->numWords;
  const std::uint32_t *idx = heap->idxPtr();
  const std::uint64_t *bits = heap->bitsPtr();
  const std::uint32_t pos = binarySearchWord(idx, n, wIdx);
  if (pos < n && idx[pos] == wIdx) {
    if ((bits[pos] & mask) != 0) {
      return;
    }
    clearCachedFacts();
    const std::uint64_t oldBits = bits[pos];
    const std::uint64_t newBits = oldBits | mask;
    const std::uint32_t deltaHash =
        mixWordHash32(wIdx, oldBits) ^ mixWordHash32(wIdx, newBits);
    if (heap->refCount.load(std::memory_order_acquire) == 1) {
      heap->bitsPtr()[pos] = newBits;
      ++heap->popcount;
      heap->hash32 ^= deltaHash;
      return;
    }
    HeapBlock *blk = allocHeapBlock(n, heap->popcount + 1u);
    std::memcpy(blk->bitsPtr(), bits, n * sizeof(std::uint64_t));
    std::memcpy(blk->idxPtr(), idx, n * sizeof(std::uint32_t));
    blk->bitsPtr()[pos] = newBits;
    blk->hash32 = heap->hash32 ^ deltaHash;
    releaseStorage();
    wordCount = kHeapMode;
    heap = blk;
    return;
  }

  clearCachedFacts();
  HeapBlock *blk = allocHeapBlock(n + 1u, heap->popcount + 1u);
  std::uint32_t *outIdx = blk->idxPtr();
  std::uint64_t *outBits = blk->bitsPtr();
  if (pos > 0) {
    std::memcpy(outIdx, idx, pos * sizeof(std::uint32_t));
    std::memcpy(outBits, bits, pos * sizeof(std::uint64_t));
  }
  outIdx[pos] = wIdx;
  outBits[pos] = mask;
  if (pos < n) {
    std::memcpy(outIdx + pos + 1, idx + pos, (n - pos) * sizeof(std::uint32_t));
    std::memcpy(outBits + pos + 1, bits + pos,
                (n - pos) * sizeof(std::uint64_t));
  }
  blk->hash32 = heap->hash32 ^ mixWordHash32(wIdx, mask);
  releaseStorage();
  wordCount = kHeapMode;
  heap = blk;
}

void DataFlowFacts::removeRawId(std::uint32_t id) {
  if (wordCount == 0) {
    return;
  }
  const std::uint32_t wIdx = id >> 6;
  const std::uint64_t mask = std::uint64_t{1} << (id & 63u);

  if (wordCount == 1) {
    if (inlineData.wordIdx[0] != wIdx || (inlineData.bits[0] & mask) == 0) {
      return;
    }
    clearCachedFacts();
    inlineData.bits[0] &= ~mask;
    if (inlineData.bits[0] == 0) {
      wordCount = 0;
    }
    return;
  }

  if (wordCount == 2) {
    for (std::uint8_t i = 0; i < 2; ++i) {
      if (inlineData.wordIdx[i] == wIdx) {
        if ((inlineData.bits[i] & mask) == 0) {
          return;
        }
        clearCachedFacts();
        inlineData.bits[i] &= ~mask;
        if (inlineData.bits[i] == 0) {
          if (i == 0) {
            inlineData.wordIdx[0] = inlineData.wordIdx[1];
            inlineData.bits[0] = inlineData.bits[1];
          }
          wordCount = 1;
        }
        return;
      }
    }
    return;
  }

  const std::uint32_t n = heap->numWords;
  const std::uint32_t *idx = heap->idxPtr();
  const std::uint64_t *bits = heap->bitsPtr();
  const std::uint32_t pos = binarySearchWord(idx, n, wIdx);
  if (pos >= n || idx[pos] != wIdx || (bits[pos] & mask) == 0) {
    return;
  }

  clearCachedFacts();
  const std::uint64_t oldBits = bits[pos];
  const std::uint64_t updated = oldBits & ~mask;
  if (updated != 0) {
    const std::uint32_t deltaHash =
        mixWordHash32(wIdx, oldBits) ^ mixWordHash32(wIdx, updated);
    if (heap->refCount.load(std::memory_order_acquire) == 1) {
      heap->bitsPtr()[pos] = updated;
      --heap->popcount;
      heap->hash32 ^= deltaHash;
      return;
    }
    HeapBlock *blk = allocHeapBlock(n, heap->popcount - 1u);
    std::memcpy(blk->bitsPtr(), bits, n * sizeof(std::uint64_t));
    std::memcpy(blk->idxPtr(), idx, n * sizeof(std::uint32_t));
    blk->bitsPtr()[pos] = updated;
    blk->hash32 = heap->hash32 ^ deltaHash;
    releaseStorage();
    wordCount = kHeapMode;
    heap = blk;
    return;
  }

  if (n - 1u <= 2u) {
    InlineStorage tmp{};
    std::uint32_t k = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
      if (i == pos) {
        continue;
      }
      tmp.wordIdx[k] = idx[i];
      tmp.bits[k] = bits[i];
      ++k;
    }
    const bool keepUniverse = is_universe;
    releaseStorage();
    is_universe = keepUniverse;
    wordCount = static_cast<std::uint8_t>(k);
    inlineData = tmp;
    return;
  }

  HeapBlock *blk = allocHeapBlock(n - 1u, heap->popcount - 1u);
  std::uint32_t *outIdx = blk->idxPtr();
  std::uint64_t *outBits = blk->bitsPtr();
  if (pos > 0) {
    std::memcpy(outIdx, idx, pos * sizeof(std::uint32_t));
    std::memcpy(outBits, bits, pos * sizeof(std::uint64_t));
  }
  if (pos + 1 < n) {
    std::memcpy(outIdx + pos, idx + pos + 1,
                (n - pos - 1) * sizeof(std::uint32_t));
    std::memcpy(outBits + pos, bits + pos + 1,
                (n - pos - 1) * sizeof(std::uint64_t));
  }
  blk->hash32 = heap->hash32 ^ mixWordHash32(wIdx, oldBits);
  releaseStorage();
  wordCount = kHeapMode;
  heap = blk;
}

bool DataFlowFacts::rawContainsId(std::uint32_t id) const {
  if (id == kInvalidId || wordCount == 0) {
    return false;
  }
  const std::uint32_t wIdx = id >> 6;
  const std::uint64_t mask = std::uint64_t{1} << (id & 63u);

  if (wordCount == 1) {
    return inlineData.wordIdx[0] == wIdx && (inlineData.bits[0] & mask) != 0;
  }
  if (wordCount == 2) {
    for (std::uint8_t i = 0; i < 2; ++i) {
      if (inlineData.wordIdx[i] == wIdx) {
        return (inlineData.bits[i] & mask) != 0;
      }
    }
    return false;
  }
  const std::uint32_t n = heap->numWords;
  const std::uint32_t *idx = heap->idxPtr();
  const std::uint32_t pos = binarySearchWord(idx, n, wIdx);
  return pos < n && idx[pos] == wIdx && (heap->bitsPtr()[pos] & mask) != 0;
}

std::size_t DataFlowFacts::rawSize() const {
  if (wordCount == 0) {
    return 0;
  }
  if (wordCount == 1) {
    return popcount64(inlineData.bits[0]);
  }
  if (wordCount == 2) {
    return popcount64(inlineData.bits[0]) + popcount64(inlineData.bits[1]);
  }
  return heap->popcount;
}

void DataFlowFacts::addFactId(std::uint32_t id) {
  if (id == kInvalidId) {
    return;
  }
  if (is_universe) {
    removeRawId(id);
    return;
  }
  addRawId(id);
}

void DataFlowFacts::removeFactId(std::uint32_t id) {
  if (id == kInvalidId) {
    return;
  }
  if (is_universe) {
    addRawId(id);
    return;
  }
  removeRawId(id);
}

bool DataFlowFacts::containsFactId(std::uint32_t id) const {
  if (id == kInvalidId) {
    return is_universe;
  }
  const bool found = rawContainsId(id);
  return is_universe ? !found : found;
}

void DataFlowFacts::addFact(Value *val) { addFactId(internValue(val)); }

void DataFlowFacts::removeFact(Value *val) {
  if (is_universe) {
    addRawId(internValue(val));
    return;
  }
  const std::uint32_t id = findValueId(val);
  if (id != kInvalidId) {
    removeRawId(id);
  }
}

bool DataFlowFacts::containsFact(Value *val) const {
  const std::uint32_t id = findValueId(val);
  return containsFactId(id);
}

std::size_t DataFlowFacts::size() const {
  if (is_universe) {
    return 0;
  }
  return rawSize();
}

std::ostream &DataFlowFacts::print(std::ostream &os) const {
  const std::set<Value *> &facts = getFacts();
  if (is_universe) {
    os << "DataFlowFacts{<universe>";
    if (!facts.empty()) {
      os << " minus " << facts.size() << " fact(s)";
    }
    os << "}";
    return os;
  }
  os << "DataFlowFacts{";
  bool first = true;
  for (auto *val : facts) {
    if (!first) {
      os << ", ";
    }
    first = false;

    if (val == nullptr) {
      os << "null";
      continue;
    }

    if (auto *inst = dyn_cast<Instruction>(val)) {
      if (inst->getName().empty()) {
        os << "<unnamed-inst>";
      } else {
        os << inst->getName().str();
      }
    } else if (auto *arg = dyn_cast<Argument>(val)) {
      if (arg->getName().empty()) {
        os << "<unnamed-arg>";
      } else {
        os << arg->getName().str();
      }
    } else if (auto *global = dyn_cast<GlobalValue>(val)) {
      os << global->getName().str();
    } else {
      os << "<unknown-value>";
    }
  }
  os << "}";
  return os;
}

} // namespace wpds
