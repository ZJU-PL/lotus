#include "Dataflow/WPDS/Core/GenKillValue.h"

#include "llvm/ADT/SmallVector.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace wpds {

GenKillValue::FlowBlock::FlowBlock(std::vector<FlowEntry> entriesIn,
                                   bool hasSelfFlow)
    : hasSelfFlowInKill(hasSelfFlow), entries(std::move(entriesIn)) {
  if (!entries.empty()) {
    llvm::SmallVector<std::uint32_t, 32> keyIds;
    keyIds.reserve(entries.size());
    wordStarts.reserve(entries.size());
    std::uint32_t prevWord = DataFlowFacts::kInvalidId;
    for (std::size_t idx = 0; idx < entries.size(); ++idx) {
      const std::uint32_t fid = entries[idx].factId;
      keyIds.push_back(fid);
      const std::uint32_t w = fid >> 6;
      if (w != prevWord) {
        wordStarts.push_back(static_cast<std::uint32_t>(idx));
        prevWord = w;
      }
    }
    keySet = DataFlowFacts::fromSortedIds(keyIds.data(), keyIds.size());
  }
}

GenKillValue::GenKillValue()
    : kind(Kind::Ordinary), kill(DataFlowFacts::EmptySet()),
      gen(DataFlowFacts::EmptySet()), flowBlock(nullptr) {}

GenKillValue::GenKillValue(const DataFlowFacts &kill, const DataFlowFacts &gen,
                           const std::map<Value *, DataFlowFacts> &flow)
    : kind(Kind::Ordinary), kill(DataFlowFacts::Diff(kill, gen)), gen(gen),
      flowBlock(createFlowBlock(flow, nullptr, nullptr, false)) {}

GenKillValue::GenKillValue(Kind kind, DataFlowFacts kill, DataFlowFacts gen,
                           FlowBlock *flowBlock)
    : kind(kind), kill(std::move(kill)), gen(std::move(gen)),
      flowBlock(flowBlock) {}

GenKillValue::GenKillValue(const GenKillValue &other)
    : kind(other.kind), kill(other.kill), gen(other.gen),
      flowBlock(other.flowBlock) {
  if (flowBlock != nullptr) {
    flowBlock->refCount.fetch_add(1, std::memory_order_relaxed);
  }
}

GenKillValue::GenKillValue(GenKillValue &&other) noexcept
    : kind(other.kind), kill(std::move(other.kill)), gen(std::move(other.gen)),
      flowBlock(other.flowBlock) {
  other.flowBlock = nullptr;
}

GenKillValue::~GenKillValue() { releaseFlow(); }

GenKillValue &GenKillValue::operator=(const GenKillValue &other) {
  if (this == &other) {
    return *this;
  }
  if (other.flowBlock != nullptr) {
    other.flowBlock->refCount.fetch_add(1, std::memory_order_relaxed);
  }
  releaseFlow();
  kind = other.kind;
  kill = other.kill;
  gen = other.gen;
  flowBlock = other.flowBlock;
  return *this;
}

GenKillValue &GenKillValue::operator=(GenKillValue &&other) noexcept {
  if (this == &other) {
    return *this;
  }
  releaseFlow();
  kind = other.kind;
  kill = std::move(other.kill);
  gen = std::move(other.gen);
  flowBlock = other.flowBlock;
  other.flowBlock = nullptr;
  return *this;
}

void GenKillValue::releaseFlow() noexcept {
  if (flowBlock != nullptr &&
      flowBlock->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    delete flowBlock;
  }
  flowBlock = nullptr;
}

GenKillValue::FlowBlock *
GenKillValue::createFlowBlockFromEntries(std::vector<FlowEntry> entries,
                                         bool hasSelfFlow) {
  if (entries.empty()) {
    return nullptr;
  }
  return new FlowBlock(std::move(entries), hasSelfFlow);
}

GenKillValue::FlowBlock *
GenKillValue::createFlowBlock(const std::map<Value *, DataFlowFacts> &m,
                              const DataFlowFacts *normKill,
                              const DataFlowFacts *normGen,
                              bool normalizeTargets) {
  if (m.empty()) {
    return nullptr;
  }
  std::vector<FlowEntry> entries;
  entries.reserve(m.size());
  bool hasSelfFlow = false;

  for (const auto &entry : m) {
    const std::uint32_t factId = DataFlowFacts::internValue(entry.first);
    DataFlowFacts targets = normalizeTargets
                                ? DataFlowFacts::Diff(entry.second, *normGen)
                                : entry.second;
    if (normalizeTargets) {
      if (!normKill->containsFactId(factId)) {
        targets.removeFactId(factId);
      } else if (targets.containsFactId(factId)) {
        hasSelfFlow = true;
      }
      if (targets.isEmpty()) {
        continue;
      }
    } else if (targets.containsFactId(factId)) {
      hasSelfFlow = true;
    }
    entries.push_back(FlowEntry{factId, std::move(targets)});
  }

  if (entries.empty()) {
    return nullptr;
  }
  std::sort(entries.begin(), entries.end(),
            [](const FlowEntry &a, const FlowEntry &b) {
              return a.factId < b.factId;
            });
  return new FlowBlock(std::move(entries), hasSelfFlow);
}

GenKillValue GenKillValue::fromNormalizedComponents(DataFlowFacts &&normKill,
                                                    DataFlowFacts &&normGen,
                                                    FlowBlock *flowBlock) {
  const bool flowEmpty = flowBlock == nullptr || flowBlock->entries.empty();
  if (flowEmpty) {
    if (flowBlock != nullptr &&
        flowBlock->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete flowBlock;
    }
    flowBlock = nullptr;
    if (normKill.isEmpty()) {
      if (normGen.isUniverse() && normGen.rawSize() == 0) {
        return bottom();
      }
      if (normGen.isEmpty()) {
        return one();
      }
    }
  }
  return GenKillValue(Kind::Ordinary, std::move(normKill), std::move(normGen),
                      flowBlock);
}

GenKillValue GenKillValue::one() {
  return GenKillValue(Kind::One, DataFlowFacts::EmptySet(),
                      DataFlowFacts::EmptySet(), nullptr);
}

GenKillValue GenKillValue::zero() {
  return GenKillValue(Kind::Zero, DataFlowFacts::UniverseSet(),
                      DataFlowFacts::EmptySet(), nullptr);
}

GenKillValue GenKillValue::bottom() {
  return GenKillValue(Kind::Bottom, DataFlowFacts::EmptySet(),
                      DataFlowFacts::UniverseSet(), nullptr);
}

GenKillValue
GenKillValue::normalized(const DataFlowFacts &kill, const DataFlowFacts &gen,
                         const std::map<Value *, DataFlowFacts> &flow) {
  DataFlowFacts normalizedKill = DataFlowFacts::Diff(kill, gen);
  FlowBlock *blk =
      createFlowBlock(flow, &normalizedKill, &gen, /*normalizeTargets=*/true);
  DataFlowFacts genCopy(gen);
  return fromNormalizedComponents(std::move(normalizedKill), std::move(genCopy),
                                  blk);
}

GenKillValue GenKillValue::normalized(DataFlowFacts &&kill,
                                      DataFlowFacts &&gen) {
  DataFlowFacts normalizedKill = DataFlowFacts::Diff(kill, gen);
  return fromNormalizedComponents(std::move(normalizedKill), std::move(gen),
                                  nullptr);
}

GenKillValue
GenKillValue::normalizedFlowEdges(DataFlowFacts &&kill, DataFlowFacts &&gen,
                                  const std::pair<Value *, Value *> *edges,
                                  std::size_t numEdges) {
  if (numEdges == 0) {
    return normalized(std::move(kill), std::move(gen));
  }

  DataFlowFacts normalizedKill = DataFlowFacts::Diff(kill, gen);

  struct IdPair {
    std::uint32_t src;
    std::uint32_t dst;
  };
  llvm::SmallVector<IdPair, 16> pairs;
  pairs.reserve(numEdges);
  for (std::size_t i = 0; i < numEdges; ++i) {
    pairs.push_back(IdPair{DataFlowFacts::internValue(edges[i].first),
                           DataFlowFacts::internValue(edges[i].second)});
  }
  std::sort(pairs.begin(), pairs.end(), [](const IdPair &a, const IdPair &b) {
    if (a.src != b.src) {
      return a.src < b.src;
    }
    return a.dst < b.dst;
  });

  std::vector<FlowEntry> entries;
  bool hasSelfFlow = false;
  std::size_t i = 0;
  while (i < pairs.size()) {
    const std::uint32_t srcId = pairs[i].src;
    DataFlowFacts targets;
    while (i < pairs.size() && pairs[i].src == srcId) {
      targets.addFactId(pairs[i].dst);
      ++i;
    }
    targets = DataFlowFacts::Diff(targets, gen);
    if (!normalizedKill.containsFactId(srcId)) {
      targets.removeFactId(srcId);
    } else if (targets.containsFactId(srcId)) {
      hasSelfFlow = true;
    }
    if (!targets.isEmpty()) {
      entries.push_back(FlowEntry{srcId, std::move(targets)});
    }
  }

  FlowBlock *blk = createFlowBlockFromEntries(std::move(entries), hasSelfFlow);
  return fromNormalizedComponents(std::move(normalizedKill), std::move(gen),
                                  blk);
}

std::set<Value *> GenKillValue::collectRelevantValues(const GenKillValue &lhs,
                                                      const GenKillValue &rhs) {
  std::set<Value *> values;
  auto collectFacts = [&values](const DataFlowFacts &facts) {
    facts.forEachRawFactId([&values](std::uint32_t id) {
      values.insert(DataFlowFacts::valueAt(id));
    });
  };
  auto collectFlow = [&values, &collectFacts](const FlowBlock *blk) {
    if (blk == nullptr) {
      return;
    }
    for (const FlowEntry &entry : blk->entries) {
      values.insert(DataFlowFacts::valueAt(entry.factId));
      collectFacts(entry.targets);
    }
  };

  collectFacts(lhs.kill);
  collectFacts(lhs.gen);
  collectFacts(rhs.kill);
  collectFacts(rhs.gen);
  collectFlow(lhs.flowBlock);
  collectFlow(rhs.flowBlock);
  return values;
}

namespace {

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

template <typename EntriesT>
inline std::size_t gallopEntry(const EntriesT &entries, std::size_t cursor,
                               std::uint32_t key) {
  using EntryT = typename EntriesT::value_type;
  if (cursor < entries.size() && entries[cursor].factId < key) {
    std::size_t step = 1;
    std::size_t lo = cursor;
    std::size_t hi = cursor + 1;
    while (hi < entries.size() && entries[hi].factId < key) {
      lo = hi;
      step <<= 1;
      hi = std::min(entries.size(), lo + step);
    }
    auto it = std::lower_bound(
        entries.begin() + static_cast<std::ptrdiff_t>(lo),
        entries.begin() + static_cast<std::ptrdiff_t>(hi), key,
        [](const EntryT &e, std::uint32_t k) { return e.factId < k; });
    cursor = static_cast<std::size_t>(it - entries.begin());
  }
  return cursor;
}

template <typename GetRhsFn> class RhsFlowReducer {
public:
  RhsFlowReducer(std::size_t lhsCount, GetRhsFn &getRhsFn)
      : lhsCount(lhsCount), getRhsFn(getRhsFn) {}

  const DataFlowFacts &
  reduce(const llvm::SmallVectorImpl<std::uint32_t> &hitIndices) {
    const std::size_t len = hitIndices.size();
    std::uint64_t h = 0;
    std::size_t emptySlot = kHashSlots;
    const bool useHash = lhsCount >= 4;
    if (useHash) {
      if (hashTable.empty()) {
        hashTable.assign(kHashSlots, -1);
        cachedEntries.reserve(kMaxCachedEntries);
      }
      h = static_cast<std::uint64_t>(len) * UINT64_C(0x9e3779b97f4a7c15);
      for (std::uint32_t idx : hitIndices) {
        h ^= static_cast<std::uint64_t>(idx) + UINT64_C(0x9e3779b97f4a7c15) +
             (h << 6) + (h >> 2);
      }
      for (std::uint32_t probe = 0; probe < 4; ++probe) {
        const std::uint32_t pos =
            static_cast<std::uint32_t>(h + probe) & kHashMask;
        const std::int32_t entryIdx = hashTable[pos];
        if (entryIdx < 0) {
          if (emptySlot == kHashSlots) {
            emptySlot = pos;
          }
          break;
        }
        const CachedRhs &cand = cachedEntries[entryIdx];
        if (cand.hash == h && cand.len == len &&
            std::memcmp(cachedKeyPool.data() + cand.offset, hitIndices.data(),
                        len * sizeof(std::uint32_t)) == 0) {
          return cand.flow;
        }
      }
    }

    for (std::uint32_t idx : hitIndices) {
      rhsScratch.addRawSet(getRhsFn(idx));
    }

    DataFlowFacts computed = rhsScratch.extractAndClear();
    if (useHash && emptySlot < kHashSlots &&
        cachedEntries.size() < kMaxCachedEntries) {
      const std::uint32_t offset =
          static_cast<std::uint32_t>(cachedKeyPool.size());
      cachedKeyPool.insert(cachedKeyPool.end(), hitIndices.begin(),
                           hitIndices.end());
      const std::int32_t idx = static_cast<std::int32_t>(cachedEntries.size());
      cachedEntries.push_back(CachedRhs{
          h, offset, static_cast<std::uint32_t>(len), std::move(computed)});
      hashTable[emptySlot] = idx;
      return cachedEntries[idx].flow;
    }
    scratchReturn = std::move(computed);
    return scratchReturn;
  }

private:
  static constexpr std::uint32_t kHashSlots = 2048;
  static constexpr std::uint32_t kHashMask = kHashSlots - 1u;
  static constexpr std::uint32_t kMaxCachedEntries = 1024;

  struct CachedRhs {
    std::uint64_t hash;
    std::uint32_t offset;
    std::uint32_t len;
    DataFlowFacts flow;
  };

  std::size_t lhsCount;
  GetRhsFn &getRhsFn;
  DataFlowFacts::UnionScratch rhsScratch;
  std::vector<std::int32_t> hashTable;
  std::vector<CachedRhs> cachedEntries;
  std::vector<std::uint32_t> cachedKeyPool;
  DataFlowFacts scratchReturn;
};

struct MonotonicSetCursor {
  const std::uint32_t *idx = nullptr;
  const std::uint64_t *bits = nullptr;
  std::uint32_t n = 0;
  std::uint32_t pos = 0;
  std::uint32_t curWord = 0xFFFFFFFFu;
  std::uint64_t curBits = 0;
  bool universe = false;

  explicit MonotonicSetCursor(const DataFlowFacts &set) noexcept
      : universe(set.isUniverse()) {
    set.rawSpan(idx, bits, n);
  }

  bool containsId(std::uint32_t id) noexcept {
    const std::uint32_t w = id >> 6;
    if (w != curWord) {
      if (pos < n && idx[pos] < w) {
        ++pos;
        if (pos < n && idx[pos] < w) {
          std::uint32_t step = 2;
          std::uint32_t lo = pos;
          std::uint32_t hi = std::min(n, pos + step);
          while (hi < n && idx[hi] < w) {
            lo = hi;
            step <<= 1;
            hi = std::min(n, lo + step);
          }
          while (lo < hi) {
            const std::uint32_t mid = lo + ((hi - lo) >> 1);
            if (idx[mid] < w) {
              lo = mid + 1;
            } else {
              hi = mid;
            }
          }
          pos = lo;
        }
      }
      curWord = w;
      curBits = (pos < n && idx[pos] == w) ? bits[pos] : 0;
    }
    const bool rawHit = (curBits & (std::uint64_t{1} << (id & 63u))) != 0;
    return universe ? !rawHit : rawHit;
  }
};

} // namespace

DataFlowFacts GenKillValue::applyNonConst(const DataFlowFacts &input) const {
  if (input.isEmpty()) {
    return DataFlowFacts::EmptySet();
  }
  DataFlowFacts survivors = DataFlowFacts::Diff(input, kill);
  if (flowBlock == nullptr) {
    return survivors;
  }

  const auto &entries = flowBlock->entries;
  const std::uint32_t *wordStarts = flowBlock->wordStarts.data();
  llvm::SmallVector<std::size_t, 16> hitIndices;
  DataFlowFacts::forEachRawWordIntersectionWithBIndex(
      input, flowBlock->keySet,
      [&](std::uint32_t bWordPos, std::uint64_t hitMask,
          std::uint64_t keyWordBits) {
        const std::uint32_t base = wordStarts[bWordPos];
        while (hitMask != 0) {
          const unsigned bit = ctz64(hitMask);
          hitMask &= (hitMask - 1);
          const std::uint64_t lowMask = (std::uint64_t{1} << bit) - 1;
          const std::uint32_t idx =
              base + popcount64(keyWordBits & lowMask);
          hitIndices.push_back(idx);
        }
      });

  if (hitIndices.empty()) {
    return survivors;
  }
  if (hitIndices.size() == 1) {
    return DataFlowFacts::Union(survivors, entries[hitIndices[0]].targets);
  }
  DataFlowFacts::UnionScratch scratch;
  scratch.addRawSet(survivors);
  for (std::size_t idx : hitIndices) {
    scratch.addRawSet(entries[idx].targets);
  }
  return scratch.extractAndClear();
}

GenKillValue GenKillValue::extendFallback(const GenKillValue &other) const {
  DataFlowFacts composedGen = other.apply(apply(DataFlowFacts::EmptySet()));
  const bool preservesUnknown = !kill.isUniverse() && !other.kill.isUniverse();
  DataFlowFacts composedKill = preservesUnknown ? DataFlowFacts::EmptySet()
                                                : DataFlowFacts::UniverseSet();
  std::map<Value *, DataFlowFacts> composedFlow;

  for (Value *value : collectRelevantValues(*this, other)) {
    DataFlowFacts input;
    input.addFact(value);
    DataFlowFacts output = other.apply(apply(input));
    DataFlowFacts basis = DataFlowFacts::Diff(output, composedGen);
    const bool preservesValue = basis.containsFact(value);
    if (preservesUnknown) {
      if (!preservesValue) {
        composedKill.addFact(value);
      }
    } else if (preservesValue) {
      composedKill.removeFact(value);
    }
    basis.removeFact(value);
    if (!basis.isEmpty()) {
      composedFlow[value] = std::move(basis);
    }
  }
  return normalized(composedKill, composedGen, composedFlow);
}

GenKillValue GenKillValue::combineFallback(const GenKillValue &other) const {
  DataFlowFacts joinedGen = DataFlowFacts::Union(gen, other.gen);
  const bool preservesUnknown = !kill.isUniverse() || !other.kill.isUniverse();
  DataFlowFacts joinedKill = preservesUnknown ? DataFlowFacts::EmptySet()
                                              : DataFlowFacts::UniverseSet();
  std::map<Value *, DataFlowFacts> joinedFlow;

  for (Value *value : collectRelevantValues(*this, other)) {
    DataFlowFacts input;
    input.addFact(value);
    DataFlowFacts output =
        DataFlowFacts::Union(apply(input), other.apply(input));
    DataFlowFacts basis = DataFlowFacts::Diff(output, joinedGen);
    const bool preservesValue = basis.containsFact(value);
    if (preservesUnknown) {
      if (!preservesValue) {
        joinedKill.addFact(value);
      }
    } else if (preservesValue) {
      joinedKill.removeFact(value);
    }
    basis.removeFact(value);
    if (!basis.isEmpty()) {
      joinedFlow[value] = std::move(basis);
    }
  }
  return normalized(joinedKill, joinedGen, joinedFlow);
}

GenKillValue GenKillValue::extend(const GenKillValue &other) const {
  if (kind == Kind::Zero || other.kind == Kind::Zero) {
    return zero();
  }
  if (kind == Kind::One) {
    return other;
  }
  if (other.kind == Kind::One) {
    return *this;
  }
  if (gen.isUniverse() || other.gen.isUniverse()) {
    return extendFallback(other);
  }

  if (flowBlock == nullptr && other.flowBlock == nullptr) {
    DataFlowFacts composedGen =
        DataFlowFacts::Union(DataFlowFacts::Diff(gen, other.kill), other.gen);
    DataFlowFacts composedKill = DataFlowFacts::Diff(
        DataFlowFacts::Union(kill, other.kill), composedGen);
    return fromNormalizedComponents(std::move(composedKill),
                                    std::move(composedGen), nullptr);
  }

  DataFlowFacts composedGen = gen.isEmpty() ? other.gen : other.apply(gen);
  if (composedGen.isUniverse()) {
    return extendFallback(other);
  }

  DataFlowFacts effKill1 = kill;
  if (flowBlock != nullptr && flowBlock->hasSelfFlowInKill) {
    for (const FlowEntry &e : flowBlock->entries) {
      if (e.targets.containsFactId(e.factId)) {
        effKill1.removeFactId(e.factId);
      }
    }
  }
  DataFlowFacts composedKill = DataFlowFacts::Diff(
      DataFlowFacts::Union(effKill1, other.kill), composedGen);

  std::vector<FlowEntry> composedEntries;
  const std::vector<FlowEntry> emptyEntries;
  const std::vector<FlowEntry> &lhsEntries =
      flowBlock != nullptr ? flowBlock->entries : emptyEntries;
  const std::vector<FlowEntry> &rhsEntries =
      other.flowBlock != nullptr ? other.flowBlock->entries : emptyEntries;
  composedEntries.reserve(lhsEntries.size() + rhsEntries.size());

  const DataFlowFacts killOrGen =
      composedGen.isEmpty()
          ? other.kill
          : DataFlowFacts::Union(other.kill, composedGen);

  std::vector<DataFlowFacts> rhsMinusGen;
  std::vector<std::uint8_t> rhsMinusGenReady;
  if (!rhsEntries.empty()) {
    rhsMinusGen.resize(rhsEntries.size());
    rhsMinusGenReady.assign(rhsEntries.size(), 0);
  }
  auto getRhsMinusGen = [&](std::size_t rhsIdx) -> const DataFlowFacts & {
    if (!rhsMinusGenReady[rhsIdx]) {
      rhsMinusGen[rhsIdx] =
          composedGen.isEmpty()
              ? rhsEntries[rhsIdx].targets
              : DataFlowFacts::Diff(rhsEntries[rhsIdx].targets, composedGen);
      rhsMinusGenReady[rhsIdx] = 1;
    }
    return rhsMinusGen[rhsIdx];
  };

  const bool lhsSelfFlow = flowBlock != nullptr && flowBlock->hasSelfFlowInKill;
  const bool canDisjointFilter =
      other.flowBlock != nullptr && !killOrGen.isUniverse();
  const DataFlowFacts touchedByRhs =
      canDisjointFilter
          ? (killOrGen.isEmpty()
                 ? other.flowBlock->keySet
                 : DataFlowFacts::Union(killOrGen, other.flowBlock->keySet))
          : DataFlowFacts::EmptySet();
  const std::uint32_t *rhsWordStarts =
      other.flowBlock != nullptr ? other.flowBlock->wordStarts.data() : nullptr;

  constexpr std::uint32_t kFlatWords = 512;
  std::uint64_t flatTouchedWords[kFlatWords];
  std::uint64_t flatKeyWords[kFlatWords];
  std::uint64_t flatKillOrGenWords[kFlatWords];
  std::uint32_t flatKeyStarts[kFlatWords];
  bool useFlatRhs = false;
  std::uint32_t rhsKeyMaxW = 0;
  std::uint32_t kogMaxW = 0;
  std::uint32_t touchedMaxW = 0;

  if (canDisjointFilter && lhsEntries.size() >= 8) {
    const std::uint32_t *kIdx = nullptr;
    const std::uint64_t *kBits = nullptr;
    std::uint32_t kN = 0;
    other.flowBlock->keySet.rawSpan(kIdx, kBits, kN);
    rhsKeyMaxW = kIdx[kN - 1];

    const std::uint32_t *kogIdx = nullptr;
    const std::uint64_t *kogBits = nullptr;
    std::uint32_t kogN = 0;
    if (!killOrGen.isEmpty()) {
      killOrGen.rawSpan(kogIdx, kogBits, kogN);
      kogMaxW = kogIdx[kogN - 1];
    }
    touchedMaxW = std::max(rhsKeyMaxW, kogMaxW);
    if (touchedMaxW < kFlatWords) {
      useFlatRhs = true;
      const std::size_t clrBytes =
          static_cast<std::size_t>(touchedMaxW + 1u) * sizeof(std::uint64_t);
      std::memset(flatTouchedWords, 0, clrBytes);
      std::memset(flatKeyWords, 0, clrBytes);
      std::memset(flatKillOrGenWords, 0, clrBytes);
      for (std::uint32_t p = 0; p < kN; ++p) {
        const std::uint32_t w = kIdx[p];
        flatKeyWords[w] = kBits[p];
        flatTouchedWords[w] = kBits[p];
        flatKeyStarts[w] = rhsWordStarts[p];
      }
      for (std::uint32_t p = 0; p < kogN; ++p) {
        const std::uint32_t w = kogIdx[p];
        flatKillOrGenWords[w] = kogBits[p];
        flatTouchedWords[w] |= kogBits[p];
      }
    }
  }

  auto isDisjointFromTouched = [&](const DataFlowFacts &targets) noexcept {
    if (!useFlatRhs) {
      return DataFlowFacts::rawDisjoint(targets, touchedByRhs);
    }
    const std::uint32_t *tIdx = nullptr;
    const std::uint64_t *tBits = nullptr;
    std::uint32_t tN = 0;
    targets.rawSpan(tIdx, tBits, tN);
    if (tIdx[0] > touchedMaxW) {
      return true;
    }
    for (std::uint32_t p = 0; p < tN; ++p) {
      const std::uint32_t w = tIdx[p];
      if (w > touchedMaxW) {
        break;
      }
      if ((flatTouchedWords[w] & tBits[p]) != 0) {
        return false;
      }
    }
    return true;
  };

  auto isDisjointFromKillOrGen = [&](const DataFlowFacts &targets) noexcept {
    if (killOrGen.isEmpty()) {
      return true;
    }
    if (killOrGen.isUniverse()) {
      return false;
    }
    if (!useFlatRhs) {
      return DataFlowFacts::rawDisjoint(targets, killOrGen);
    }
    const std::uint32_t *tIdx = nullptr;
    const std::uint64_t *tBits = nullptr;
    std::uint32_t tN = 0;
    targets.rawSpan(tIdx, tBits, tN);
    if (tIdx[0] > kogMaxW) {
      return true;
    }
    for (std::uint32_t p = 0; p < tN; ++p) {
      const std::uint32_t w = tIdx[p];
      if (w > kogMaxW) {
        break;
      }
      if ((flatKillOrGenWords[w] & tBits[p]) != 0) {
        return false;
      }
    }
    return true;
  };

  RhsFlowReducer<decltype(getRhsMinusGen)> reducer(lhsEntries.size(),
                                                   getRhsMinusGen);
  DataFlowFacts::UnionScratch scratch;
  llvm::SmallVector<std::uint32_t, 32> unkillIds;

  MonotonicSetCursor killCursor(kill);
  MonotonicSetCursor otherKillCursor(other.kill);
  MonotonicSetCursor killOrGenCursor(killOrGen);
  MonotonicSetCursor composedGenCursor(composedGen);

  struct TargetFlowEntry {
    std::uint64_t hash;
    DataFlowFacts targets;
    DataFlowFacts basisWithSelf;
  };
  constexpr std::uint32_t kTargetCacheMask = 255u;
  std::vector<std::int32_t> targetCacheTable;
  std::vector<TargetFlowEntry> targetCacheEntries;
  const bool useTargetCache =
      other.flowBlock != nullptr && lhsEntries.size() >= 8;

  auto recordUnkillIfNeeded = [&](std::uint32_t x, bool xSurvivesLhs) {
    if (!xSurvivesLhs || otherKillCursor.containsId(x)) {
      unkillIds.push_back(x);
    }
  };

  bool flowMatchesLhs = (flowBlock != nullptr && !lhsSelfFlow);
  llvm::SmallVector<std::uint32_t, 32> hitIndices;
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < lhsEntries.size() || j < rhsEntries.size()) {
    if (j == rhsEntries.size() ||
        (i < lhsEntries.size() &&
         lhsEntries[i].factId <= rhsEntries[j].factId)) {
      const FlowEntry &lhsEntry = lhsEntries[i++];
      std::size_t matchedRhsIdx = rhsEntries.size();
      if (j < rhsEntries.size() && rhsEntries[j].factId == lhsEntry.factId) {
        matchedRhsIdx = j;
        ++j;
      }
      const std::uint32_t x = lhsEntry.factId;
      const bool xSurvivesLhs = !killCursor.containsId(x);
      const DataFlowFacts &targets = lhsEntry.targets;

      if (other.flowBlock == nullptr) {
        if (isDisjointFromKillOrGen(targets)) {
          const bool selfInT = lhsSelfFlow && targets.rawContainsId(x);
          const bool preserves =
              selfInT || (xSurvivesLhs && !killOrGenCursor.containsId(x));
          if (preserves) {
            recordUnkillIfNeeded(x, xSurvivesLhs);
          }
          if (selfInT) {
            flowMatchesLhs = false;
            DataFlowFacts basis = targets;
            basis.removeFactId(x);
            if (!basis.isEmpty()) {
              composedEntries.push_back(FlowEntry{x, std::move(basis)});
            }
          } else {
            composedEntries.push_back(FlowEntry{x, targets});
          }
          continue;
        }
        flowMatchesLhs = false;
        DataFlowFacts basis = DataFlowFacts::Diff(targets, killOrGen);
        const bool inBasis = basis.containsFactId(x);
        const bool preserves =
            inBasis || (xSurvivesLhs && !killOrGenCursor.containsId(x));
        if (preserves) {
          recordUnkillIfNeeded(x, xSurvivesLhs);
        }
        if (inBasis) {
          basis.removeFactId(x);
        }
        if (!basis.isEmpty()) {
          composedEntries.push_back(FlowEntry{x, std::move(basis)});
        }
        continue;
      }

      if (canDisjointFilter && isDisjointFromTouched(targets)) {
        const bool xHitsRhs =
            xSurvivesLhs && (matchedRhsIdx < rhsEntries.size());
        if (!xHitsRhs) {
          const bool selfInT = lhsSelfFlow && targets.rawContainsId(x);
          const bool preserves =
              selfInT || (xSurvivesLhs && !killOrGenCursor.containsId(x));
          if (preserves) {
            recordUnkillIfNeeded(x, xSurvivesLhs);
          }
          if (selfInT) {
            flowMatchesLhs = false;
            DataFlowFacts basis = targets;
            basis.removeFactId(x);
            if (!basis.isEmpty()) {
              composedEntries.push_back(FlowEntry{x, std::move(basis)});
            }
          } else {
            composedEntries.push_back(FlowEntry{x, targets});
          }
          continue;
        }
        flowMatchesLhs = false;
        const DataFlowFacts &xRhs = getRhsMinusGen(matchedRhsIdx);
        DataFlowFacts basis =
            xRhs.isEmpty() ? targets : DataFlowFacts::Union(targets, xRhs);
        const bool inBasis = basis.rawContainsId(x);
        const bool preserves =
            inBasis || (xSurvivesLhs && !killOrGenCursor.containsId(x));
        if (preserves) {
          recordUnkillIfNeeded(x, xSurvivesLhs);
        }
        if (inBasis) {
          basis.removeFactId(x);
        }
        if (!basis.isEmpty()) {
          composedEntries.push_back(FlowEntry{x, std::move(basis)});
        }
        continue;
      }

      flowMatchesLhs = false;
      const bool xHitsRhs = xSurvivesLhs &&
                            (matchedRhsIdx < rhsEntries.size()) &&
                            !targets.rawContainsId(x);
      std::uint64_t tHash = 0;
      std::uint32_t tSlot = 0;
      if (useTargetCache) {
        if (targetCacheTable.empty()) {
          targetCacheTable.assign(kTargetCacheMask + 1u, -1);
          targetCacheEntries.reserve(kTargetCacheMask + 1u);
        }
        tHash = targets.fastHash();
        tSlot = static_cast<std::uint32_t>(tHash) & kTargetCacheMask;
        const std::int32_t cachedIdx = targetCacheTable[tSlot];
        if (cachedIdx >= 0 && targetCacheEntries[cachedIdx].hash == tHash &&
            DataFlowFacts::Eq(targetCacheEntries[cachedIdx].targets, targets)) {
          DataFlowFacts basis =
              xHitsRhs
                  ? DataFlowFacts::Union(
                        targetCacheEntries[cachedIdx].basisWithSelf,
                        getRhsMinusGen(matchedRhsIdx))
                  : targetCacheEntries[cachedIdx].basisWithSelf;
          const bool inBasis = basis.rawContainsId(x);
          const bool preserves =
              inBasis || (xSurvivesLhs && !killOrGenCursor.containsId(x));
          if (preserves) {
            recordUnkillIfNeeded(x, xSurvivesLhs);
          }
          if (inBasis) {
            basis.removeFactId(x);
          }
          if (!basis.isEmpty()) {
            composedEntries.push_back(FlowEntry{x, std::move(basis)});
          }
          continue;
        }
      }

      hitIndices.clear();
      if (useFlatRhs) {
        const std::uint32_t *tIdx = nullptr;
        const std::uint64_t *tBits = nullptr;
        std::uint32_t tN = 0;
        targets.rawSpan(tIdx, tBits, tN);
        for (std::uint32_t p = 0; p < tN; ++p) {
          const std::uint32_t w = tIdx[p];
          if (w > rhsKeyMaxW) {
            break;
          }
          const std::uint64_t kw = flatKeyWords[w];
          std::uint64_t hitMask = tBits[p] & kw;
          if (hitMask != 0) {
            const std::uint32_t base = flatKeyStarts[w];
            while (hitMask != 0) {
              const unsigned bit = ctz64(hitMask);
              hitMask &= (hitMask - 1);
              const std::uint64_t lowMask = (std::uint64_t{1} << bit) - 1;
              hitIndices.push_back(base + popcount64(kw & lowMask));
            }
          }
        }
      } else {
        DataFlowFacts::forEachRawWordIntersectionWithBIndex(
            targets, other.flowBlock->keySet,
            [&](std::uint32_t bWordPos, std::uint64_t hitMask,
                std::uint64_t keyWordBits) {
              const std::uint32_t base = rhsWordStarts[bWordPos];
              while (hitMask != 0) {
                const unsigned bit = ctz64(hitMask);
                hitMask &= (hitMask - 1);
                const std::uint64_t lowMask = (std::uint64_t{1} << bit) - 1;
                hitIndices.push_back(base + popcount64(keyWordBits & lowMask));
              }
            });
      }

      if (hitIndices.empty() && !xHitsRhs) {
        DataFlowFacts basisWithSelf = DataFlowFacts::Diff(targets, killOrGen);
        if (useTargetCache) {
          std::int32_t entryIdx = targetCacheTable[tSlot];
          if (entryIdx < 0) {
            entryIdx = static_cast<std::int32_t>(targetCacheEntries.size());
            targetCacheEntries.push_back(
                TargetFlowEntry{tHash, targets, basisWithSelf});
            targetCacheTable[tSlot] = entryIdx;
          } else {
            targetCacheEntries[entryIdx].hash = tHash;
            targetCacheEntries[entryIdx].targets = targets;
            targetCacheEntries[entryIdx].basisWithSelf = basisWithSelf;
          }
        }
        const bool inBasis = basisWithSelf.containsFactId(x);
        const bool preserves =
            inBasis || (xSurvivesLhs && !killOrGenCursor.containsId(x));
        if (preserves) {
          recordUnkillIfNeeded(x, xSurvivesLhs);
        }
        if (inBasis) {
          basisWithSelf.removeFactId(x);
        }
        if (!basisWithSelf.isEmpty()) {
          composedEntries.push_back(FlowEntry{x, std::move(basisWithSelf)});
        }
        continue;
      }

      const DataFlowFacts *rhsFlowPtr = nullptr;
      if (hitIndices.size() == 1) {
        rhsFlowPtr = &getRhsMinusGen(hitIndices[0]);
      } else if (hitIndices.size() > 1) {
        rhsFlowPtr = &reducer.reduce(hitIndices);
      }

      DataFlowFacts basisWithSelf;
      if (isDisjointFromKillOrGen(targets)) {
        basisWithSelf =
            (rhsFlowPtr == nullptr || rhsFlowPtr->isEmpty())
                ? targets
                : DataFlowFacts::Union(targets, *rhsFlowPtr);
      } else {
        scratch.addRawSet(targets);
        if (!killOrGen.isEmpty()) {
          scratch.subtractSet(killOrGen);
        }
        if (rhsFlowPtr != nullptr) {
          scratch.addRawSet(*rhsFlowPtr);
        }
        basisWithSelf = scratch.extractAndClear();
      }

      if (useTargetCache) {
        std::int32_t entryIdx = targetCacheTable[tSlot];
        if (entryIdx < 0) {
          entryIdx = static_cast<std::int32_t>(targetCacheEntries.size());
          targetCacheEntries.push_back(
              TargetFlowEntry{tHash, targets, basisWithSelf});
          targetCacheTable[tSlot] = entryIdx;
        } else {
          targetCacheEntries[entryIdx].hash = tHash;
          targetCacheEntries[entryIdx].targets = targets;
          targetCacheEntries[entryIdx].basisWithSelf = basisWithSelf;
        }
      }

      DataFlowFacts basis =
          xHitsRhs ? DataFlowFacts::Union(basisWithSelf,
                                          getRhsMinusGen(matchedRhsIdx))
                   : std::move(basisWithSelf);
      const bool inBasis = basis.rawContainsId(x);
      const bool preserves =
          inBasis || (xSurvivesLhs && !killOrGenCursor.containsId(x));
      if (preserves) {
        recordUnkillIfNeeded(x, xSurvivesLhs);
      }
      if (inBasis) {
        basis.removeFactId(x);
      }
      if (!basis.isEmpty()) {
        composedEntries.push_back(FlowEntry{x, std::move(basis)});
      }
    } else {
      const std::size_t rhsIdx = j++;
      const FlowEntry &rhsEntry = rhsEntries[rhsIdx];
      const std::uint32_t x = rhsEntry.factId;
      if (!killCursor.containsId(x)) {
        DataFlowFacts basis = getRhsMinusGen(rhsIdx);
        const bool inBasis = basis.rawContainsId(x);
        if (!composedGenCursor.containsId(x) && otherKillCursor.containsId(x) &&
            inBasis) {
          unkillIds.push_back(x);
        }
        if (inBasis) {
          basis.removeFactId(x);
        }
        if (!basis.isEmpty()) {
          flowMatchesLhs = false;
          composedEntries.push_back(FlowEntry{x, std::move(basis)});
        }
      }
    }
  }

  if (!unkillIds.empty()) {
    composedKill = DataFlowFacts::Diff(
        composedKill,
        DataFlowFacts::fromSortedIds(unkillIds.data(), unkillIds.size()));
  }

  if (flowMatchesLhs) {
    flowBlock->refCount.fetch_add(1, std::memory_order_relaxed);
    return fromNormalizedComponents(std::move(composedKill),
                                    std::move(composedGen), flowBlock);
  }

  FlowBlock *blk =
      createFlowBlockFromEntries(std::move(composedEntries), false);
  return fromNormalizedComponents(std::move(composedKill),
                                  std::move(composedGen), blk);
}

GenKillValue GenKillValue::combine(const GenKillValue &other) const {
  if (kind == Kind::Zero) {
    return other;
  }
  if (other.kind == Kind::Zero) {
    return *this;
  }
  if (kind == Kind::Bottom || other.kind == Kind::Bottom) {
    return bottom();
  }
  if (gen.isUniverse() || other.gen.isUniverse()) {
    return combineFallback(other);
  }

  if (flowBlock == nullptr && other.flowBlock == nullptr) {
    DataFlowFacts joinedGen = DataFlowFacts::Union(gen, other.gen);
    DataFlowFacts joinedKill = DataFlowFacts::Diff(
        DataFlowFacts::Intersect(kill, other.kill), joinedGen);
    return fromNormalizedComponents(std::move(joinedKill), std::move(joinedGen),
                                    nullptr);
  }

  DataFlowFacts joinedGen = DataFlowFacts::Union(gen, other.gen);
  DataFlowFacts effKill1 = kill;
  if (flowBlock != nullptr && flowBlock->hasSelfFlowInKill) {
    for (const FlowEntry &e : flowBlock->entries) {
      if (e.targets.containsFactId(e.factId)) {
        effKill1.removeFactId(e.factId);
      }
    }
  }
  DataFlowFacts effKill2 = other.kill;
  if (other.flowBlock != nullptr && other.flowBlock->hasSelfFlowInKill) {
    for (const FlowEntry &e : other.flowBlock->entries) {
      if (e.targets.containsFactId(e.factId)) {
        effKill2.removeFactId(e.factId);
      }
    }
  }
  DataFlowFacts joinedKill = DataFlowFacts::Diff(
      DataFlowFacts::Intersect(effKill1, effKill2), joinedGen);

  const bool lhsFlowDisjointGen =
      flowBlock != nullptr && !flowBlock->hasSelfFlowInKill &&
      DataFlowFacts::Eq(joinedGen, gen);
  const bool rhsFlowDisjointGen =
      other.flowBlock != nullptr && !other.flowBlock->hasSelfFlowInKill &&
      DataFlowFacts::Eq(joinedGen, other.gen);

  if (other.flowBlock == nullptr && lhsFlowDisjointGen) {
    flowBlock->refCount.fetch_add(1, std::memory_order_relaxed);
    return fromNormalizedComponents(std::move(joinedKill), std::move(joinedGen),
                                    flowBlock);
  }
  if (flowBlock == nullptr && rhsFlowDisjointGen) {
    other.flowBlock->refCount.fetch_add(1, std::memory_order_relaxed);
    return fromNormalizedComponents(std::move(joinedKill), std::move(joinedGen),
                                    other.flowBlock);
  }

  std::vector<FlowEntry> joinedEntries;
  const std::vector<FlowEntry> emptyEntries;
  const std::vector<FlowEntry> &lhsEntries =
      flowBlock != nullptr ? flowBlock->entries : emptyEntries;
  const std::vector<FlowEntry> &rhsEntries =
      other.flowBlock != nullptr ? other.flowBlock->entries : emptyEntries;

  joinedEntries.reserve(lhsEntries.size() + rhsEntries.size());
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < lhsEntries.size() || j < rhsEntries.size()) {
    std::uint32_t x = 0;
    DataFlowFacts merged;
    if (j == rhsEntries.size() ||
        (i < lhsEntries.size() && lhsEntries[i].factId < rhsEntries[j].factId)) {
      x = lhsEntries[i].factId;
      if (lhsFlowDisjointGen) {
        joinedEntries.push_back(lhsEntries[i]);
        ++i;
        continue;
      }
      merged = DataFlowFacts::Diff(lhsEntries[i].targets, joinedGen);
      ++i;
    } else if (i == lhsEntries.size() ||
               rhsEntries[j].factId < lhsEntries[i].factId) {
      x = rhsEntries[j].factId;
      if (rhsFlowDisjointGen) {
        joinedEntries.push_back(rhsEntries[j]);
        ++j;
        continue;
      }
      merged = DataFlowFacts::Diff(rhsEntries[j].targets, joinedGen);
      ++j;
    } else {
      x = lhsEntries[i].factId;
      merged = DataFlowFacts::Diff(
          DataFlowFacts::Union(lhsEntries[i].targets, rhsEntries[j].targets),
          joinedGen);
      ++i;
      ++j;
    }
    merged.removeFactId(x);
    if (!merged.isEmpty()) {
      joinedEntries.push_back(FlowEntry{x, std::move(merged)});
    }
  }

  FlowBlock *blk = createFlowBlockFromEntries(std::move(joinedEntries), false);
  return fromNormalizedComponents(std::move(joinedKill), std::move(joinedGen),
                                  blk);
}

bool GenKillValue::subsumes(const GenKillValue &other) const {
  if (kind == Kind::Zero) {
    return other.kind == Kind::Zero;
  }
  if (other.kind == Kind::Zero || kind == Kind::Bottom) {
    return true;
  }
  if (other.kind == Kind::Bottom) {
    return false;
  }
  const std::size_t lhsFlowSize =
      flowBlock != nullptr ? flowBlock->entries.size() : 0;
  const std::size_t rhsFlowSize =
      other.flowBlock != nullptr ? other.flowBlock->entries.size() : 0;
  if (rhsFlowSize > lhsFlowSize) {
    return false;
  }
  if (gen.isUniverse() || other.gen.isUniverse()) {
    return false;
  }
  if ((flowBlock != nullptr && flowBlock->hasSelfFlowInKill) ||
      (other.flowBlock != nullptr && other.flowBlock->hasSelfFlowInKill)) {
    return false;
  }
  if (!DataFlowFacts::isSubsetOf(other.gen, gen) ||
      !DataFlowFacts::isSubsetOf(kill, other.kill)) {
    return false;
  }
  if (other.flowBlock == nullptr || flowBlock == other.flowBlock) {
    return true;
  }
  const auto &lhsEntries = flowBlock->entries;
  const auto &rhsEntries = other.flowBlock->entries;
  if (lhsFlowSize == rhsFlowSize) {
    if (!DataFlowFacts::Eq(other.flowBlock->keySet, flowBlock->keySet)) {
      return false;
    }
    for (std::size_t k = 0; k < lhsFlowSize; ++k) {
      if (!DataFlowFacts::isSubsetOf(rhsEntries[k].targets,
                                     lhsEntries[k].targets)) {
        return false;
      }
    }
    return true;
  }
  if (!DataFlowFacts::isSubsetOf(other.flowBlock->keySet, flowBlock->keySet)) {
    return false;
  }
  std::size_t i = 0;
  std::size_t j = 0;
  while (j < rhsEntries.size()) {
    i = gallopEntry(lhsEntries, i, rhsEntries[j].factId);
    if (i == lhsEntries.size() || lhsEntries[i].factId != rhsEntries[j].factId) {
      return false;
    }
    if (!DataFlowFacts::isSubsetOf(rhsEntries[j].targets,
                                   lhsEntries[i].targets)) {
      return false;
    }
    ++i;
    ++j;
  }
  return true;
}

GenKillValue GenKillValue::diff(const GenKillValue &other) const {
  return equal(other) ? zero() : *this;
}

GenKillValue GenKillValue::quasiOne() const { return one(); }

bool GenKillValue::equal(const GenKillValue &other) const {
  if (kind != Kind::Ordinary || other.kind != Kind::Ordinary) {
    return kind == other.kind;
  }
  if (!DataFlowFacts::Eq(kill, other.kill) ||
      !DataFlowFacts::Eq(gen, other.gen)) {
    return false;
  }
  if (flowBlock == other.flowBlock) {
    return true;
  }
  if (flowBlock == nullptr || other.flowBlock == nullptr) {
    return false;
  }
  const auto &lhsEntries = flowBlock->entries;
  const auto &rhsEntries = other.flowBlock->entries;
  if (lhsEntries.size() != rhsEntries.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhsEntries.size(); ++i) {
    if (lhsEntries[i].factId != rhsEntries[i].factId ||
        !DataFlowFacts::Eq(lhsEntries[i].targets, rhsEntries[i].targets)) {
      return false;
    }
  }
  return true;
}

bool GenKillValue::semanticallyEqual(const GenKillValue &other) const {
  if (kind == Kind::Zero || other.kind == Kind::Zero) {
    return kind == other.kind;
  }
  if (kind == Kind::Bottom || other.kind == Kind::Bottom) {
    return kind == other.kind;
  }
  if (!DataFlowFacts::Eq(apply(DataFlowFacts::EmptySet()),
                         other.apply(DataFlowFacts::EmptySet()))) {
    return false;
  }
  for (Value *fact : collectRelevantValues(*this, other)) {
    DataFlowFacts input;
    input.addFact(fact);
    if (!DataFlowFacts::Eq(apply(input), other.apply(input))) {
      return false;
    }
  }
  return true;
}

DataFlowFacts GenKillValue::apply(const DataFlowFacts &input) const {
  if (kind == Kind::Zero) {
    return DataFlowFacts::EmptySet();
  }
  if (kind == Kind::One) {
    return input;
  }
  if (kind == Kind::Bottom) {
    return DataFlowFacts::UniverseSet();
  }
  if (input.isEmpty()) {
    return gen;
  }

  DataFlowFacts result = applyNonConst(input);
  if (!gen.isEmpty()) {
    result = DataFlowFacts::Union(result, gen);
  }
  return result;
}

GenKillValue::Kind GenKillValue::getKind() const { return kind; }

const DataFlowFacts &GenKillValue::getKill() const { return kill; }

const DataFlowFacts &GenKillValue::getGen() const { return gen; }

const std::map<Value *, DataFlowFacts> &GenKillValue::getFlow() const {
  if (flowBlock == nullptr) {
    static const std::map<Value *, DataFlowFacts> emptyMap;
    return emptyMap;
  }
  std::lock_guard<std::mutex> lock(flowBlock->mapMutex);
  if (!flowBlock->cachedMap) {
    auto built = std::make_unique<std::map<Value *, DataFlowFacts>>();
    for (const FlowEntry &entry : flowBlock->entries) {
      built->emplace(DataFlowFacts::valueAt(entry.factId), entry.targets);
    }
    flowBlock->cachedMap = std::move(built);
  }
  return *flowBlock->cachedMap;
}

std::ostream &GenKillValue::print(std::ostream &os) const {
  os << "GenKillTransformer{kill=";
  kill.print(os);
  os << ", gen=";
  gen.print(os);
  os << ", flow={";
  const auto &flowMap = getFlow();
  bool first = true;
  for (const auto &entry : flowMap) {
    if (!first) {
      os << ", ";
    }
    first = false;
    if (entry.first != nullptr && entry.first->hasName()) {
      os << entry.first->getName().str();
    } else {
      os << entry.first;
    }
    os << "->";
    entry.second.print(os);
  }
  return os << "}}";
}

} // namespace wpds
