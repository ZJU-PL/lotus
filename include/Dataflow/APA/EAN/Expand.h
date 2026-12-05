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
#include <optional>
#include <utility>
#include <vector>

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
inline void appendClassElems(Graph &g, Id id, std::vector<Id> &out) {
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
inline bool joinMembers(Graph &g, Id c, std::vector<Id> &out) {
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

  std::vector<Id> &elems() { return key_.childrenMut(); }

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

// A recorded expansion opportunity (a JOIN element inside a SEQ), already passed
// through the law gate and the alignment/growth guard.
struct ExpandAction {
  Id classId;              // the SEQ e-class gaining an alternative
  std::vector<Id> prefix;  // elems before the JOIN
  std::vector<Id> branches; // the JOIN's member classes
  std::vector<Id> suffix;  // elems after the JOIN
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
  std::vector<detail::ExpandAction> actions;
  detail::CanonicalSeqLookup lookup(g);
  for (Id c0 : g.classIds()) {
    const Id c = g.find(c0);
    detail::forEachNodeInOrder(g, c, [&](uint32_t, const PathLang &node) {
      if (!isSeq(node)) {
        return;
      }
      std::vector<Id> elems;
      elems.reserve(node.children().size());
      for (Id e : node.children()) {
        elems.push_back(g.find(e));
      }
      for (std::size_t i = 0; i < elems.size(); ++i) {
        const bool hasPrefix = i > 0;
        const bool hasSuffix = i + 1 < elems.size();
        // Law gate: pulling a prefix into the join needs left distributivity;
        // pulling a suffix in needs right distributivity.
        if (hasPrefix && !hasLeft) {
          continue;
        }
        if (hasSuffix && !hasRight) {
          continue;
        }

        std::vector<Id> branches;
        if (!detail::joinMembers(g, elems[i], branches) ||
            branches.size() < opts.expandMinAligned ||
            opts.expandGrowthCap == 0) {
          continue;
        }

        std::vector<Id> prefix(elems.begin(), elems.begin() + i);
        std::vector<Id> suffix(elems.begin() + i + 1, elems.end());

        // Opportunity guard: count branches whose expanded product already
        // exists (alignment), and the new e-nodes the expansion would add.
        std::size_t aligned = 0;
        std::size_t newNodes = 1; // the produced JOIN itself
        for (Id rm : branches) {
          auto &flat = lookup.elems();
          flat.assign(prefix.begin(), prefix.end());
          detail::appendClassElems(g, rm, flat);
          flat.insert(flat.end(), suffix.begin(), suffix.end());
          if (lookup.lookup()) {
            ++aligned;
          } else {
            ++newNodes;
          }
          if (newNodes > opts.expandGrowthCap)
            break;
        }
        if (aligned < opts.expandMinAligned || newNodes > opts.expandGrowthCap) {
          continue;
        }

        detail::ExpandAction a;
        a.classId = c;
        a.prefix = std::move(prefix);
        a.branches = std::move(branches);
        a.suffix = std::move(suffix);
        actions.push_back(std::move(a));
      }
    });
  }

  // Phase B: materialize the expanded (distributed) join and unite it in.
  std::size_t changes = 0;
  for (auto &a : actions) {
    std::vector<Id> branchSeqs;
    branchSeqs.reserve(a.branches.size());
    for (Id rm : a.branches) {
      std::vector<Id> flat = a.prefix;
      detail::appendClassElems(g, rm, flat);
      flat.insert(flat.end(), a.suffix.begin(), a.suffix.end());
      branchSeqs.push_back(canon::seq(g, std::move(flat)));
    }
    const Id newJoin = canon::join(g, std::move(branchSeqs));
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

