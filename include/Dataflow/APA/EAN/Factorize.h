#pragma once

// Factorize: variadic prefix/suffix factorization over JOIN e-classes
// (paper §III.B.b; Table I left/right distributivity). This is the FACTOR-phase
// primitive; the saturation loop that schedules it lives in M3.
//
// Binary distributivity rules cannot express factorization once choice and
// sequence are variadic (e.g. a JOIN holding a·b·c, a·b·d, x). So this is a
// direct e-graph pass rather than a string-pattern rewrite: for each JOIN
// e-class it groups the SEQ members by their first (prefix) / last (suffix)
// element e-class, extends each group to its longest common prefix/suffix P,
// and adds
//     JOIN( P·(r1 ⊕ … ⊕ rk),  <non-participating members…> )
// as an equivalent representation of the whole class (partial grouping keeps
// members that don't share the factor). The dual holds for suffixes:
//     JOIN( (r1 ⊕ … ⊕ rk)·P,  <non-participating members…> ).
//
// The original JOIN e-node is NOT removed — equality saturation retains both
// forms; extraction (M4) later chooses. Nesting (residual joins that factor
// again) is produced by repeated rounds.
//
// Correctness gating: prefix requires Law::LeftDistributive, suffix requires
// Law::RightDistributive.
//
// Two phases avoid mutating the e-graph while scanning it: Phase A only reads
// (collects factoring "ingredients" as plain Id lists); Phase B builds nodes
// (canon::*) and unites. factorizeRound rebuilds at the end and returns the
// number of classes that actually gained a new representation, so a caller can
// iterate to a fixpoint.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

#include "Dataflow/APA/EAN/Canonical.h"
#include "Dataflow/APA/EAN/LawProfile.h"
#include "Dataflow/APA/EAN/PathLang.h"

namespace elimination {
namespace ean {
namespace detail {

struct FactorAction {
  Id classId{};
  bool prefix = true;
  std::uint32_t fixedOff = 0;
  std::uint32_t fixedLen = 0;
  std::uint32_t resFirst = 0;
  std::uint32_t resCount = 0;
  std::uint32_t passOff = 0;
  std::uint32_t passLen = 0;
};

struct FactorBuffers {
  llvm::SmallVector<std::uint64_t, 16> groupKeys;
  llvm::SmallVector<std::uint32_t, 16> inGroupStamp;
  std::uint32_t stamp = 0;
  std::vector<Id> actionPool;
  std::vector<CachedClassSlice> residualSlices;
  std::vector<FactorAction> actions;
};

// Group SEQ members of a JOIN by their first (prefix) or last (suffix) element
// without per-node hash maps, compute longest common factor, and append flat
// actions to `buf`.
inline void scanFactorGroups(bool is_prefix, Id classId,
                             llvm::ArrayRef<Id> members,
                             llvm::ArrayRef<CachedClassSlice> slices,
                             const std::vector<Id> &seq_pool,
                             FactorBuffers &buf) {
  buf.groupKeys.clear();
  for (std::uint32_t i = 0; i < members.size(); ++i) {
    const CachedClassSlice s = slices[i];
    if (s.len > 0) {
      const Id edge =
          is_prefix ? seq_pool[s.offset] : seq_pool[s.offset + s.len - 1];
      buf.groupKeys.push_back((static_cast<std::uint64_t>(edge.value()) << 32) |
                              static_cast<std::uint64_t>(i));
    }
  }
  const std::size_t nkeys = buf.groupKeys.size();
  if (nkeys < 2) {
    return;
  }
  if (nkeys == 2) {
    if ((buf.groupKeys[0] >> 32) != (buf.groupKeys[1] >> 32)) {
      return;
    }
    if (buf.groupKeys[1] < buf.groupKeys[0]) {
      std::swap(buf.groupKeys[0], buf.groupKeys[1]);
    }
  } else if (nkeys <= 8) {
    for (std::size_t i = 1; i < nkeys; ++i) {
      const std::uint64_t v = buf.groupKeys[i];
      std::size_t j = i;
      while (j > 0 && v < buf.groupKeys[j - 1]) {
        buf.groupKeys[j] = buf.groupKeys[j - 1];
        --j;
      }
      buf.groupKeys[j] = v;
    }
  } else {
    std::sort(buf.groupKeys.begin(), buf.groupKeys.end());
  }

  for (std::size_t run_start = 0; run_start < nkeys;) {
    const std::uint32_t key =
        static_cast<std::uint32_t>(buf.groupKeys[run_start] >> 32);
    std::size_t run_end = run_start + 1;
    while (run_end < nkeys &&
           static_cast<std::uint32_t>(buf.groupKeys[run_end] >> 32) == key) {
      ++run_end;
    }
    if (run_end - run_start >= 2) {
      std::uint32_t minLen = std::numeric_limits<std::uint32_t>::max();
      for (std::size_t k = run_start; k < run_end; ++k) {
        const std::uint32_t idx =
            static_cast<std::uint32_t>(buf.groupKeys[k] & 0xffffffffu);
        minLen = std::min(minLen, slices[idx].len);
      }
      const std::uint32_t firstIdx =
          static_cast<std::uint32_t>(buf.groupKeys[run_start] & 0xffffffffu);
      const CachedClassSlice firstSlice = slices[firstIdx];
      std::uint32_t lcf = 1; // first/last element already matches across run
      for (; lcf < minLen; ++lcf) {
        const Id ref =
            is_prefix ? seq_pool[firstSlice.offset + lcf]
                      : seq_pool[firstSlice.offset + firstSlice.len - 1 - lcf];
        bool allEq = true;
        for (std::size_t k = run_start + 1; k < run_end; ++k) {
          const std::uint32_t idx =
              static_cast<std::uint32_t>(buf.groupKeys[k] & 0xffffffffu);
          const CachedClassSlice s = slices[idx];
          const Id cur =
              is_prefix ? seq_pool[s.offset + lcf]
                        : seq_pool[s.offset + s.len - 1 - lcf];
          if (!(cur == ref)) {
            allEq = false;
            break;
          }
        }
        if (!allEq) {
          break;
        }
      }

      FactorAction a;
      a.classId = classId;
      a.prefix = is_prefix;
      a.fixedOff = is_prefix ? firstSlice.offset
                             : (firstSlice.offset + firstSlice.len - lcf);
      a.fixedLen = lcf;

      const bool allMembersGrouped = (run_end - run_start) == members.size();
      std::uint32_t curStamp = 0;
      if (!allMembersGrouped) {
        if (buf.inGroupStamp.size() < members.size()) {
          buf.inGroupStamp.resize(members.size(), 0);
        }
        if (++buf.stamp == 0) {
          std::fill(buf.inGroupStamp.begin(), buf.inGroupStamp.end(), 0);
          buf.stamp = 1;
        }
        curStamp = buf.stamp;
      }

      a.resFirst = static_cast<std::uint32_t>(buf.residualSlices.size());
      a.resCount = static_cast<std::uint32_t>(run_end - run_start);
      for (std::size_t k = run_start; k < run_end; ++k) {
        const std::uint32_t idx =
            static_cast<std::uint32_t>(buf.groupKeys[k] & 0xffffffffu);
        if (!allMembersGrouped) {
          buf.inGroupStamp[idx] = curStamp;
        }
        const CachedClassSlice s = slices[idx];
        const std::uint32_t rOff = is_prefix ? (s.offset + lcf) : s.offset;
        const std::uint32_t rLen = s.len - lcf;
        buf.residualSlices.push_back(CachedClassSlice{rOff, rLen});
      }

      a.passOff = static_cast<std::uint32_t>(buf.actionPool.size());
      if (!allMembersGrouped) {
        for (std::size_t i = 0; i < members.size(); ++i) {
          if (buf.inGroupStamp[i] != curStamp) {
            buf.actionPool.push_back(members[i]);
          }
        }
      }
      a.passLen = static_cast<std::uint32_t>(buf.actionPool.size()) - a.passOff;
      buf.actions.push_back(a);
    }
    run_start = run_end;
  }
}

} // namespace detail

// Run one round of prefix/suffix factorization over the whole e-graph.
// Returns the number of e-classes that gained a genuinely new representation.
inline std::size_t factorizeRound(Graph &g, const LawProfile &L) {
  const bool doPrefix = L.has(Law::LeftDistributive);
  const bool doSuffix = L.has(Law::RightDistributive);
  if (!doPrefix && !doSuffix) {
    return 0;
  }

  // Phase A: scan (read-only w.r.t. e-graph structure — no add / no unite).
  std::vector<detail::CachedClassSlice> seq_cache(g.idSpaceSize());
  std::vector<Id> seq_pool;
  detail::FactorBuffers buf;
  llvm::SmallVector<Id, 16> members;
  llvm::SmallVector<detail::CachedClassSlice, 16> slices;

  for (Id c : g.classIds()) {
    detail::forEachMatchingNodeInOrder(
        g, c,
        [](const PathLang &n) { return isJoin(n) && n.children().size() >= 2; },
        [&](uint32_t, const PathLang &node) {
          members.clear();
          members.reserve(node.children().size());
          for (Id m : node.children()) {
            members.push_back(g.find(m));
          }
          slices.clear();
          slices.reserve(members.size());
          std::size_t seqCount = 0;
          for (Id m : members) {
            const detail::CachedClassSlice s = detail::cachedClassChildren(
                g, m,
                [](const PathLang &n) {
                  return isSeq(n) && !n.children().empty();
                },
                seq_cache, seq_pool);
            if (s.len > 0) {
              ++seqCount;
            }
            slices.push_back(s);
          }
          if (seqCount < 2) {
            return;
          }
          if (doPrefix) {
            detail::scanFactorGroups(true, c, members, slices, seq_pool, buf);
          }
          if (doSuffix) {
            detail::scanFactorGroups(false, c, members, slices, seq_pool, buf);
          }
        });
  }

  // Phase B: materialize factored forms and unite them into their classes.
  detail::CanonCache canon(g);
  llvm::SmallVector<Id, 16> resids;
  llvm::SmallVector<Id, 16> factoredElems;
  llvm::SmallVector<Id, 16> newMembers;
  std::size_t changes = 0;
  for (const auto &a : buf.actions) {
    resids.clear();
    resids.reserve(a.resCount);
    for (std::uint32_t i = 0; i < a.resCount; ++i) {
      const detail::CachedClassSlice r = buf.residualSlices[a.resFirst + i];
      const llvm::ArrayRef<Id> rRef =
          r.len > 0 ? llvm::ArrayRef<Id>(seq_pool.data() + r.offset, r.len)
                    : llvm::ArrayRef<Id>();
      resids.push_back(canon::seq(canon, rRef)); // empty tail/head -> one
    }
    const Id residualJoin = canon::join(canon, resids);

    factoredElems.clear();
    factoredElems.reserve(a.fixedLen + 1);
    const Id *fixedPtr = seq_pool.data() + a.fixedOff;
    if (a.prefix) {
      factoredElems.append(fixedPtr, fixedPtr + a.fixedLen);
      factoredElems.push_back(residualJoin);
    } else {
      factoredElems.push_back(residualJoin);
      factoredElems.append(fixedPtr, fixedPtr + a.fixedLen);
    }
    const Id factoredSeq = canon::seq(canon, factoredElems);

    newMembers.clear();
    newMembers.reserve(1 + a.passLen);
    newMembers.push_back(factoredSeq);
    if (a.passLen > 0) {
      const Id *passPtr = buf.actionPool.data() + a.passOff;
      newMembers.append(passPtr, passPtr + a.passLen);
    }
    const Id newJoin = canon::join(canon, newMembers);

    if (g.uniteChecked(a.classId, newJoin).second) {
      ++changes;
    }
  }

  // canon::* uses g.add(), which marks the e-graph dirty even when nothing new
  // merges, so always restore a clean, queryable state before returning.
  g.rebuild();
  return changes;
}

// Convenience: iterate factorizeRound to a fixpoint (bounded). Returns total
// rounds that made progress. M3 will replace this with a budgeted scheduler.
inline std::size_t factorizeToFixpoint(Graph &g, const LawProfile &L,
                                       std::size_t maxRounds = 64) {
  std::size_t rounds = 0;
  for (; rounds < maxRounds; ++rounds) {
    if (factorizeRound(g, L) == 0) {
      break;
    }
  }
  return rounds;
}

} // namespace ean
} // namespace elimination

