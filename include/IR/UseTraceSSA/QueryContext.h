#pragma once

#include "IR/UseTraceSSA/TraceFlowGraph.h"

#include <stdexcept>
#include <unordered_map>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/Hashing.h>
#include <llvm/ADT/SmallVector.h>

namespace lotus {
namespace usetracessa {
namespace detail {

inline std::uint64_t mix64(std::uint64_t x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}

// Preserve the complete flow-node ID; packing two IDs into a uint64_t would
// discard the upper half of a 64-bit node ID.
struct FlowStateKey {
  FlowNodeID node;
  ID state;
  bool operator==(const FlowStateKey &other) const {
    return node == other.node && state == other.state;
  }
};
struct FlowStateHash {
  std::size_t operator()(const FlowStateKey &key) const {
    return static_cast<std::size_t>(
        mix64(key.node ^ (static_cast<std::uint64_t>(key.state) * 0x9e3779b97f4a7c15ULL)));
  }
};
struct FlowStateKeyInfo {
  static inline FlowStateKey getEmptyKey() { return {InvalidFlowID, 0}; }
  static inline FlowStateKey getTombstoneKey() { return {InvalidFlowID, 1}; }
  static unsigned getHashValue(const FlowStateKey &key) {
    return static_cast<unsigned>(FlowStateHash{}(key));
  }
  static bool isEqual(const FlowStateKey &lhs, const FlowStateKey &rhs) {
    return lhs == rhs;
  }
};

// Most bounded queries retain only a few calls. Keep these stacks inline and
// hash the full state, avoiding tree comparisons and temporary stack allocations.
struct ContextState {
  ID product;
  llvm::SmallVector<CallSiteID, 4> calls;
  bool truncated = false;
  bool positive = false;

  bool operator==(const ContextState &other) const {
    return product == other.product && truncated == other.truncated &&
           positive == other.positive && calls == other.calls;
  }
};

struct ContextStateHash {
  std::size_t operator()(const ContextState &state) const {
    return llvm::hash_combine(state.product, state.truncated, state.positive,
                             llvm::hash_combine_range(state.calls.begin(), state.calls.end()));
  }
};

// Intern call strings once per query. Ordinary CFG steps then copy/hash a
// stack ID, rather than copying the same call string at every product state.
class CallStrings {
  using Calls = llvm::SmallVector<CallSiteID, 4>;
  struct CallsHash {
    std::size_t operator()(const Calls &calls) const {
      std::uint64_t h = calls.size();
      for (CallSiteID c : calls)
        h = mix64(h ^ c);
      return static_cast<std::size_t>(h);
    }
  };
  struct PushKey {
    ID stack;
    CallSiteID site;
    bool operator==(const PushKey &other) const {
      return stack == other.stack && site == other.site;
    }
  };
  struct PushKeyInfo {
    static inline PushKey getEmptyKey() { return {InvalidID, 0}; }
    static inline PushKey getTombstoneKey() { return {InvalidID, 1}; }
    static unsigned getHashValue(const PushKey &key) {
      return static_cast<unsigned>(
          mix64(key.site ^ (static_cast<std::uint64_t>(key.stack) * 0x9e3779b97f4a7c15ULL)));
    }
    static bool isEqual(const PushKey &lhs, const PushKey &rhs) {
      return lhs == rhs;
    }
  };
  struct Entry {
    Calls calls;
    ID parent = InvalidID;
  };
  llvm::SmallVector<Entry, 16> Entries;
  std::unordered_map<Calls, ID, CallsHash> Known;
  llvm::SmallDenseMap<PushKey, ID, 8, PushKeyInfo> Pushes;
  std::size_t Limit;
  ID intern(Calls calls) {
    if (calls.empty())
      return 0;
    auto found = Known.find(calls);
    if (found != Known.end())
      return found->second;
    if (Entries.size() >= InvalidID)
      throw std::length_error("UseTraceSSA: call-string identifier overflow");
    ID id = static_cast<ID>(Entries.size());
    Known.emplace(calls, id);
    Entries.push_back({std::move(calls), InvalidID});
    return id;
  }

public:
  explicit CallStrings(std::size_t limit) : Limit(limit) {
    Entries.push_back({{}, InvalidID});
  }
  bool empty(ID stack) const { return stack == 0; }
  CallSiteID top(ID stack) const { return Entries[stack].calls.back(); }
  ID push(ID stack, CallSiteID site, bool &truncated) {
    truncated |= Entries[stack].calls.size() >= Limit;
    PushKey key{stack, site};
    auto cached = Pushes.find(key);
    if (cached != Pushes.end())
      return cached->second;
    Calls calls = Entries[stack].calls;
    if (calls.size() >= Limit && !calls.empty())
      calls.erase(calls.begin());
    calls.push_back(site);
    ID id = intern(std::move(calls));
    Pushes.try_emplace(key, id);
    return id;
  }
  ID pop(ID stack) {
    if (Entries[stack].parent != InvalidID)
      return Entries[stack].parent;
    Calls calls = Entries[stack].calls;
    calls.pop_back();
    ID parent = intern(std::move(calls));
    Entries[stack].parent = parent;
    return parent;
  }
};

struct InternedContextState {
  ID product, stack = 0;
  bool truncated = false, positive = false;
  bool operator==(const InternedContextState &other) const {
    return product == other.product && stack == other.stack &&
           truncated == other.truncated && positive == other.positive;
  }
};
struct InternedContextHash {
  std::size_t operator()(const InternedContextState &state) const {
    std::uint64_t packed =
        (static_cast<std::uint64_t>(state.product) << 32) | state.stack;
    packed ^= (static_cast<std::uint64_t>(state.truncated) << 1) |
              static_cast<std::uint64_t>(state.positive);
    return static_cast<std::size_t>(mix64(packed));
  }
};
struct InternedContextStateInfo {
  static inline InternedContextState getEmptyKey() {
    return {InvalidID, 0, false, false};
  }
  static inline InternedContextState getTombstoneKey() {
    return {InvalidID, 1, false, false};
  }
  static unsigned getHashValue(const InternedContextState &state) {
    return static_cast<unsigned>(InternedContextHash{}(state));
  }
  static bool isEqual(const InternedContextState &lhs,
                      const InternedContextState &rhs) {
    return lhs == rhs;
  }
};

} // namespace detail
} // namespace usetracessa
} // namespace lotus
