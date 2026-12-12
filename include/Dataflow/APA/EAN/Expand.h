#pragma once

// Expand: guarded expansion — the Explore-phase primitive (paper §III.C,
// Table III). It is the REVERSE of factorization: distribute a JOIN that sits
// inside a SEQ so a shared sub-product can be exposed and reused,
//
//     P·(r1 ⊕ … ⊕ rk)·S   =   (P·r1·S) ⊕ … ⊕ (P·rk·S)
//
// added as an equivalent representation of the SEQ's e-class (the original is
// retained; extraction chooses). Because expansion is the inverse of the Factor
// phase it can, unguarded, undo factorization or explode the e-graph. It is
// therefore admitted only under an OPPORTUNITY GUARD: at least
// `expandMinAligned` of the produced branches P·rm·S must ALREADY exist as
// e-classes (i.e. the expansion aligns with structure already present, so it
// exposes real sharing rather than inventing new terms), and the expansion adds
// at most `expandGrowthCap` new e-nodes. Expansion at a trailing JOIN (P·(⊕r))
// uses left distributivity; at a leading JOIN ((⊕r)·S) it uses right
// distributivity; a JOIN in the middle needs both — the same law gating as
// factorization, so soundness is inherited.
//
// Termination: both forms are retained and hash-consed, so re-expanding an
// existing form is a uniteChecked no-op, and a Factor/Explore alternation
// converges (the reversed form already exists); the round/e-node budget is the
// backstop. Two phases (scan read-only, then materialize) mirror Factorize.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "llvm/ADT/SmallVector.h"

#include "Dataflow/APA/EAN/Canonical.h"
#include "Dataflow/APA/EAN/ExtractOptions.h"
#include "Dataflow/APA/EAN/LawProfile.h"
#include "Dataflow/APA/EAN/PathLang.h"

namespace elimination {
namespace ean {
namespace detail {

// Append `id`'s SEQ elements (flattened one level) to `out`, or `id` itself when
// its class is not a sequence. Mirrors the flattened form the original
// (pre-factorization) sequence had, so a reversed factorization aligns with it.
template <typename Vec>
inline void appendClassElems(Graph &g, Id id, Vec &out) {
  const Id c = g.find(id);
  if (withSmallestNode(g, c, isSeq, [&](const PathLang &n) {
        for (Id e : n.children()) {
          out.push_back(g.find(e));
        }
      })) {
    return;
  }
  out.push_back(c);
}

// If class `c` contains a JOIN e-node, copy its (canonicalized) member ids into
// `out` and return true (first join node wins).
template <typename Vec>
inline bool joinMembers(Graph &g, Id c, Vec &out) {
  return withSmallestNode(g, c, isJoin, [&](const PathLang &n) {
    out.clear();
    out.reserve(n.children().size());
    for (Id m : n.children()) {
      out.push_back(g.find(m));
    }
  });
}

// Read-only mirror of canon::seq: the canonical e-class id of the sequence over
// `elems` IF it already exists, else nullopt. `elems` must be canonical
// (find'd) and flattened. Never mutates the e-graph.
class CanonicalSeqLookup {
public:
  explicit CanonicalSeqLookup(const Graph &g)
      : g_(g), zero_(g.lookupCanonical(makeZero())),
        one_(g.lookupCanonical(makeOne())), key_(makeSeq({})) {}

  PathLang::Children &elems() { return key_.childrenMut(); }

  std::optional<Id> lookup() {
    auto &kept = elems();
    size_t size = 0;
    for (Id m : kept) {
      const Id mc = g_.find(m);
      if (zero_ && mc == *zero_)
        return zero_;
      if (!one_ || mc != *one_)
        kept[size++] = mc;
    }
    kept.resize(size);
    if (kept.empty())
      return one_;
    if (kept.size() == 1)
      return kept.front();
    // The scan is read-only and every child above is canonical. Avoid the
    // extra node copy and canonicalization performed by Graph::lookup().
    return g_.lookupCanonical(key_);
  }

private:
  const Graph &g_;
  std::optional<Id> zero_, one_;
  PathLang key_;
};

template <typename Vec>
inline void appendCachedClassElems(const Graph &g, Id id,
                                   std::vector<CachedClassSlice> &cache,
                                   std::vector<Id> &pool, Vec &out) {
  const Id c = g.find(id);
  const CachedClassSlice entry =
      cachedClassChildren(g, c, isSeq, cache, pool);
  if (entry.len == 0) {
    out.push_back(c);
  } else {
    const Id *p = pool.data() + entry.offset;
    out.append(p, p + entry.len);
  }
}

// A recorded expansion opportunity (a JOIN element inside a SEQ), already passed
// through the law gate and the alignment/growth guard.
struct ExpandAction {
  Id classId;
  std::uint32_t prefixOff = 0;
  std::uint32_t prefixLen = 0;
  std::uint32_t branchesOff = 0;
  std::uint32_t branchesLen = 0;
  std::uint32_t suffixOff = 0;
  std::uint32_t suffixLen = 0;
};

} // namespace detail

// One round of guarded expansion over the whole e-graph. Returns the number of
// e-classes that gained a genuinely new representation.
inline std::size_t expandRound(Graph &g, const LawProfile &L,
                               const ExtractOptions &opts) {
  const bool hasLeft = L.has(Law::LeftDistributive);
  const bool hasRight = L.has(Law::RightDistributive);
  if (!hasLeft && !hasRight) {
    return 0;
  }

  // Phase A: scan (read-only). Collect admitted expansion actions.
  const std::size_t id_space = g.idSpaceSize();
  std::vector<detail::CachedClassSlice> join_cache(id_space);
  std::vector<Id> join_pool;
  std::vector<detail::CachedClassSlice> seq_cache(id_space);
  std::vector<Id> seq_pool;
  std::vector<Id> action_pool;
  std::vector<detail::ExpandAction> actions;
  detail::CanonicalSeqLookup lookup(g);
  llvm::SmallVector<Id, 16> elems;

  for (Id c : g.classIds()) {
    detail::forEachMatchingNodeInOrder(
        g, c, [](const PathLang &n) { return isSeq(n) && !n.children().empty(); },
        [&](uint32_t, const PathLang &node) {
          const auto &rawChildren = node.children();
          const std::size_t arity = rawChildren.size();
          // When only one distributivity side is active and arity >= 2, only
          // the boundary index (last for Left, first for Right) can pass the
          // law gate. Pre-check join_cache before copying all children.
          if (arity >= 2 && !(hasLeft && hasRight)) {
            const std::size_t onlyIdx = hasLeft ? (arity - 1) : 0;
            const detail::CachedClassSlice probe = detail::cachedClassChildren(
                g, g.find(rawChildren[onlyIdx]), isJoin, join_cache, join_pool);
            if (probe.len == 0 || probe.len < opts.expandMinAligned ||
                opts.expandGrowthCap == 0) {
              return;
            }
          }

          elems.clear();
          elems.reserve(arity);
          for (Id e : rawChildren) {
            elems.push_back(g.find(e));
          }
          const std::size_t iBegin =
              (arity >= 2 && !hasLeft) ? 0 : (hasRight ? 0 : arity - 1);
          const std::size_t iEnd =
              (arity >= 2 && !hasRight) ? arity : (hasLeft ? arity : 1);
          for (std::size_t i = iBegin; i < iEnd; ++i) {
            const bool hasPrefix = i > 0;
            const bool hasSuffix = i + 1 < elems.size();
            // Law gate: pulling a prefix into the join needs left
            // distributivity; pulling a suffix in needs right distributivity.
            if (hasPrefix && !hasLeft) {
              continue;
            }
            if (hasSuffix && !hasRight) {
              continue;
            }

            const detail::CachedClassSlice branches =
                detail::cachedClassChildren(g, elems[i], isJoin, join_cache,
                                            join_pool);
            if (branches.len == 0 || branches.len < opts.expandMinAligned ||
                opts.expandGrowthCap == 0) {
              continue;
            }

            // Opportunity guard: count branches whose expanded product already
            // exists (alignment), and the new e-nodes the expansion would add.
            std::size_t aligned = 0;
            std::size_t newNodes = 1; // the produced JOIN itself
            for (std::uint32_t b = 0; b < branches.len; ++b) {
              const Id rm = join_pool[branches.offset + b];
              auto &flat = lookup.elems();
              flat.assign(elems.begin(), elems.begin() + i);
              detail::appendCachedClassElems(g, rm, seq_cache, seq_pool, flat);
              flat.append(elems.begin() + i + 1, elems.end());
              if (lookup.lookup()) {
                ++aligned;
              } else {
                ++newNodes;
              }
              if (newNodes > opts.expandGrowthCap)
                break;
            }
            if (aligned < opts.expandMinAligned ||
                newNodes > opts.expandGrowthCap) {
              continue;
            }

            detail::ExpandAction a;
            a.classId = c;
            a.branchesOff = branches.offset;
            a.branchesLen = branches.len;
            a.prefixLen = static_cast<std::uint32_t>(i);
            if (a.prefixLen > 0) {
              a.prefixOff = static_cast<std::uint32_t>(action_pool.size());
              action_pool.insert(action_pool.end(), elems.begin(),
                                 elems.begin() + i);
            }
            a.suffixLen =
                static_cast<std::uint32_t>(elems.size() - (i + 1));
            if (a.suffixLen > 0) {
              a.suffixOff = static_cast<std::uint32_t>(action_pool.size());
              action_pool.insert(action_pool.end(), elems.begin() + i + 1,
                                 elems.end());
            }
            actions.push_back(a);
          }
        });
  }

  // Phase B: materialize the expanded (distributed) join and unite it in.
  detail::CanonCache canon(g);
  llvm::SmallVector<Id, 16> flat;
  llvm::SmallVector<Id, 16> branchSeqs;
  std::size_t changes = 0;
  for (const auto &a : actions) {
    branchSeqs.clear();
    branchSeqs.reserve(a.branchesLen);
    for (std::uint32_t b = 0; b < a.branchesLen; ++b) {
      const Id rm = join_pool[a.branchesOff + b];
      flat.clear();
      if (a.prefixLen > 0) {
        const Id *p = action_pool.data() + a.prefixOff;
        flat.append(p, p + a.prefixLen);
      }
      detail::appendCachedClassElems(g, rm, seq_cache, seq_pool, flat);
      if (a.suffixLen > 0) {
        const Id *s = action_pool.data() + a.suffixOff;
        flat.append(s, s + a.suffixLen);
      }
      branchSeqs.push_back(canon::seq(canon, flat));
    }
    const Id newJoin = canon::join(canon, branchSeqs);
    if (g.uniteChecked(a.classId, newJoin).second) {
      ++changes;
    }
  }

  // canon::* dirties the e-graph even on memo hits; restore clean state.
  g.rebuild();
  return changes;
}

} // namespace ean
} // namespace elimination

