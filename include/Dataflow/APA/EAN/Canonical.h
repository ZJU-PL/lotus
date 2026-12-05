#pragma once

// Canonical e-node builders shared by Import (raw DAG -> e-graph) and Factorize
// (rewrite passes). These enforce the profile-relative canonical form (paper
// invariant I2) at the point of construction:
//   - join: canonicalize children to reps, drop 0, sort, dedup (ACI);
//           empty -> 0, singleton -> the element itself.
//   - seq:  canonicalize children, drop 1, annihilate on 0, keep order (no
//           dedup); empty -> 1, singleton -> the element itself.
//   - star: (A*)* = A*, 0* = 1* = 1.
//
// These are the universally-valid Kleene simplifications (the same ones the
// baseline PathExprFactory applies), so they are unconditional. Exploratory,
// profile-gated rewrites live elsewhere (see Factorize.h, LawProfile.h).

#include "Dataflow/APA/EAN/PathLang.h"
#include "Solvers/EGraph/Analysis.h"
#include "Solvers/EGraph/EGraph.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

namespace elimination {
namespace ean {

// The concrete e-graph type EAN builds. No e-class analysis data is needed for
// import, canonicalization, or factorization.
using Graph = ::lotus::egraph::EGraph<PathLang, ::lotus::egraph::NoAnalysis<PathLang>>;

namespace detail {

// Retain deterministic tie/rewrite order while sorting only node handles.
// Unlike an EClass view this does not copy variadic child arrays, materialize
// parents, or construct matching indexes.
template <typename Fn> void forEachNodeInOrder(const Graph &g, Id c, Fn fn) {
  llvm::SmallVector<uint32_t, 4> nodes;
  g.forEachClassNode(g.find(c), [&](uint32_t nidx, const PathLang &) {
    nodes.push_back(nidx);
  });
  std::sort(nodes.begin(), nodes.end(), [&](uint32_t lhs, uint32_t rhs) {
    bool less = false;
    g.visitEnode(lhs, [&](const PathLang &left) {
      g.visitEnode(rhs, [&](const PathLang &right) { less = left < right; });
    });
    return less;
  });
  for (uint32_t nidx : nodes)
    g.visitEnode(nidx, [&](const PathLang &node) { fn(nidx, node); });
}

// Preserve the sorted EClass view's "first matching node" choice without
// copying all nodes, sorting/materializing parents, or building a match index.
// The callback borrows the node only for this read-only visit.
template <typename Pred, typename Fn>
bool withSmallestNode(const Graph &g, Id c, Pred pred, Fn fn) {
  std::optional<uint32_t> selected;
  g.forEachClassNode(g.find(c), [&](uint32_t nidx, const PathLang &node) {
    if (!pred(node))
      return;
    if (!selected) {
      selected = nidx;
    } else {
      g.visitEnode(*selected, [&](const PathLang &old) {
        if (node < old)
          selected = nidx;
      });
    }
  });
  if (selected)
    g.visitEnode(*selected, fn);
  return selected.has_value();
}

} // namespace detail

namespace canon {

inline Id zeroId(Graph &g) { return g.add(makeZero()); }
inline Id oneId(Graph &g) { return g.add(makeOne()); }

// Build a canonical JOIN (⊕) e-class from `members`.
inline Id join(Graph &g, std::vector<Id> members) {
  const Id zero = zeroId(g);
  std::vector<Id> kept;
  kept.reserve(members.size());
  for (Id m : members) {
    m = g.find(m);
    if (m != zero) {
      kept.push_back(m);
    }
  }
  std::sort(kept.begin(), kept.end());
  kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
  if (kept.empty()) {
    return zero;
  }
  if (kept.size() == 1) {
    return kept.front();
  }
  return g.add(makeJoin(std::move(kept)));
}

// Build a canonical SEQ (·) e-class from `members` (order preserved).
inline Id seq(Graph &g, std::vector<Id> members) {
  const Id zero = zeroId(g);
  const Id one = oneId(g);
  std::vector<Id> kept;
  kept.reserve(members.size());
  for (Id m : members) {
    m = g.find(m);
    if (m == zero) {
      return zero; // 0 · x = x · 0 = 0
    }
    if (m == one) {
      continue; // 1 · x = x · 1 = x
    }
    kept.push_back(m);
  }
  if (kept.empty()) {
    return one;
  }
  if (kept.size() == 1) {
    return kept.front();
  }
  return g.add(makeSeq(std::move(kept)));
}

// Build a canonical STAR (*) e-class from body `sub`.
inline Id star(Graph &g, Id sub) {
  sub = g.find(sub);
  PathKind kind = PathKind::Zero;
  detail::withSmallestNode(
      g, sub, [](const PathLang &) { return true; },
      [&](const PathLang &n) { kind = n.kind(); });
  if (kind == PathKind::Star) {
    return sub; // (A*)* = A*
  }
  if (kind == PathKind::Zero || kind == PathKind::One) {
    return oneId(g); // 0* = 1* = 1
  }
  return g.add(makeStar(sub));
}

} // namespace canon
} // namespace ean
} // namespace elimination

