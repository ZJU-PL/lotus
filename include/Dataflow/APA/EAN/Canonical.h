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
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace elimination {
namespace ean {

// The concrete e-graph type EAN builds. No e-class analysis data is needed for
// import, canonicalization, or factorization.
using Graph = ::lotus::egraph::EGraph<PathLang, ::lotus::egraph::NoAnalysis<PathLang>>;

namespace detail {

// Retain deterministic tie/rewrite order while filtering/sorting only matching
// nodes. Unlike an EClass view this does not copy variadic child arrays,
// materialize parents, or construct matching indexes. When the graph stores
// general nodes in place, borrow node pointers directly during the read-only
// scan to avoid repeated `visitEnode` lookups inside sorting and dispatch.
template <typename Pred, typename Fn>
void forEachMatchingNodeInOrder(const Graph &g, Id c, Pred pred, Fn fn) {
  const Id rep = g.find(c);
  if constexpr (!Graph::kSupportsCompactMemo) {
    struct Entry {
      uint32_t nidx;
      const PathLang *node;
    };
    llvm::SmallVector<Entry, 4> nodes;
    g.forEachClassNode(rep, [&](uint32_t nidx, const PathLang &node) {
      if (pred(node)) {
        nodes.push_back({nidx, &node});
      }
    });
    if (nodes.empty()) {
      return;
    }
    if (nodes.size() > 1) {
      std::sort(nodes.begin(), nodes.end(),
                [](const Entry &lhs, const Entry &rhs) {
                  return *lhs.node < *rhs.node;
                });
    }
    for (const Entry &entry : nodes) {
      fn(entry.nidx, *entry.node);
    }
  } else {
    llvm::SmallVector<uint32_t, 4> nodes;
    g.forEachClassNode(rep, [&](uint32_t nidx, const PathLang &node) {
      if (pred(node)) {
        nodes.push_back(nidx);
      }
    });
    if (nodes.empty()) {
      return;
    }
    if (nodes.size() > 1) {
      std::sort(nodes.begin(), nodes.end(), [&](uint32_t lhs, uint32_t rhs) {
        bool less = false;
        g.visitEnode(lhs, [&](const PathLang &left) {
          g.visitEnode(rhs, [&](const PathLang &right) { less = left < right; });
        });
        return less;
      });
    }
    for (uint32_t nidx : nodes) {
      g.visitEnode(nidx, [&](const PathLang &node) { fn(nidx, node); });
    }
  }
}

template <typename Fn> void forEachNodeInOrder(const Graph &g, Id c, Fn fn) {
  forEachMatchingNodeInOrder(
      g, c, [](const PathLang &) noexcept { return true; }, std::move(fn));
}

// Preserve the sorted EClass view's "first matching node" choice without
// copying all nodes, sorting/materializing parents, or building a match index.
// The callback borrows the node only for this read-only visit.
template <typename Pred, typename Fn>
bool withSmallestNode(const Graph &g, Id c, Pred pred, Fn fn) {
  const Id rep = g.find(c);
  if constexpr (!Graph::kSupportsCompactMemo) {
    const PathLang *best = nullptr;
    g.forEachClassNode(rep, [&](uint32_t, const PathLang &node) {
      if (!pred(node)) {
        return;
      }
      if (!best || node < *best) {
        best = &node;
      }
    });
    if (best) {
      fn(*best);
      return true;
    }
    return false;
  } else {
    std::optional<uint32_t> selected;
    g.forEachClassNode(rep, [&](uint32_t nidx, const PathLang &node) {
      if (!pred(node)) {
        return;
      }
      if (!selected) {
        selected = nidx;
      } else {
        g.visitEnode(*selected, [&](const PathLang &old) {
          if (node < old) {
            selected = nidx;
          }
        });
      }
    });
    if (selected) {
      g.visitEnode(*selected, fn);
      return true;
    }
    return false;
  }
}

// Lazy per-class slice into a flat `pool`, caching the canonicalized children
// of the smallest node matching `pred` (read-only phase helper).
struct CachedClassSlice {
  static constexpr std::uint32_t kUnvisited =
      std::numeric_limits<std::uint32_t>::max();
  std::uint32_t offset = kUnvisited;
  std::uint32_t len = 0;
};

template <typename Pred>
inline CachedClassSlice cachedClassChildren(
    const Graph &g, Id c, Pred pred, std::vector<CachedClassSlice> &cache,
    std::vector<Id> &pool) {
  const std::uint32_t cid = c.value();
  CachedClassSlice &entry = cache[cid];
  if (entry.offset != CachedClassSlice::kUnvisited) {
    return entry;
  }
  const std::uint32_t start = static_cast<std::uint32_t>(pool.size());
  if (withSmallestNode(g, c, pred, [&](const PathLang &n) {
        for (Id child : n.children()) {
          pool.push_back(g.find(child));
        }
      })) {
    entry.offset = start;
    entry.len = static_cast<std::uint32_t>(pool.size()) - start;
  } else {
    entry.offset = 0;
    entry.len = 0;
  }
  return entry;
}

// Per-pass cache for Zero and One e-class ids, operator ids, and reusable
// child scratch buffers, avoiding repeated `g.add(...)` allocations and
// `op_ids_` hash lookups inside `canon::join` / `canon::seq` / `canon::star`.
struct CanonCache {
  static constexpr std::size_t kInlineOpCache = 32;

  Graph &g;
  std::optional<Id> zero;
  std::optional<Id> one;
  std::uint32_t starOpId = Graph::kInvalidOpId;
  std::array<std::uint32_t, kInlineOpCache> seqOpIds;
  std::array<std::uint32_t, kInlineOpCache> joinOpIds;
  PathLang seqScratch = makeSeq({});
  PathLang joinScratch = makeJoin({});

  explicit CanonCache(Graph &graph)
      : g(graph), zero(graph.lookupCanonical(makeZero())),
        one(graph.lookupCanonical(makeOne())) {
    seqOpIds.fill(Graph::kInvalidOpId);
    joinOpIds.fill(Graph::kInvalidOpId);
  }

  Id zeroId() {
    if (!zero) {
      zero = g.add(makeZero());
      return *zero;
    }
    *zero = g.find(*zero);
    return *zero;
  }

  Id oneId() {
    if (!one) {
      one = g.add(makeOne());
      return *one;
    }
    *one = g.find(*one);
    return *one;
  }

  std::optional<Id> findZero() {
    if (zero) {
      *zero = g.find(*zero);
    }
    return zero;
  }

  std::optional<Id> findOne() {
    if (one) {
      *one = g.find(*one);
    }
    return one;
  }

  Id addSeqScratch() {
    const std::size_t n = seqScratch.children().size();
    if (n < kInlineOpCache) {
      return g.addCanonicalWithOpId(seqScratch, seqOpIds[n]);
    }
    return g.add(seqScratch);
  }

  Id addJoinScratch() {
    const std::size_t n = joinScratch.children().size();
    if (n < kInlineOpCache) {
      return g.addCanonicalWithOpId(joinScratch, joinOpIds[n]);
    }
    return g.add(joinScratch);
  }

  Id addStarWithCache(Id sub) {
    return g.addCanonicalWithOpId(makeStar(sub), starOpId);
  }
};

inline PathKind smallestNodeKind(const Graph &g, Id canon) {
  PathKind minKind = PathKind::Star;
  bool any = false;
  g.forEachClassNode(canon, [&](uint32_t, const PathLang &n) {
    if (!any || n.kind() < minKind) {
      minKind = n.kind();
      any = true;
    }
  });
  return any ? minKind : PathKind::Zero;
}

} // namespace detail

namespace canon {

inline Id zeroId(Graph &g) { return g.add(makeZero()); }
inline Id oneId(Graph &g) { return g.add(makeOne()); }

// Build a canonical JOIN (⊕) e-class from `members`, using cached Zero.
inline Id join(detail::CanonCache &cache, llvm::ArrayRef<Id> members) {
  const std::optional<Id> zero = cache.findZero();
  auto &kept = cache.joinScratch.childrenMut();
  kept.clear();
  kept.reserve(members.size());
  for (Id m : members) {
    m = cache.g.find(m);
    if (!zero || m != *zero) {
      kept.push_back(m);
    }
  }
  const std::size_t count = kept.size();
  if (count == 0) {
    return cache.zeroId();
  }
  if (count == 1) {
    return kept.front();
  }
  if (count == 2) {
    if (kept[0] == kept[1]) {
      return kept[0];
    }
    if (kept[1] < kept[0]) {
      std::swap(kept[0], kept[1]);
    }
  } else if (count <= 8) {
    for (std::size_t i = 1; i < count; ++i) {
      const Id v = kept[i];
      std::size_t j = i;
      while (j > 0 && v < kept[j - 1]) {
        kept[j] = kept[j - 1];
        --j;
      }
      kept[j] = v;
    }
    std::size_t w = 1;
    for (std::size_t i = 1; i < count; ++i) {
      if (kept[i] != kept[w - 1]) {
        kept[w++] = kept[i];
      }
    }
    kept.resize(w);
    if (w == 1) {
      return kept.front();
    }
  } else {
    std::sort(kept.begin(), kept.end());
    kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
    if (kept.size() == 1) {
      return kept.front();
    }
  }
  return cache.addJoinScratch();
}

// Build a canonical JOIN (⊕) e-class from `members`.
inline Id join(Graph &g, llvm::ArrayRef<Id> members) {
  detail::CanonCache cache(g);
  return join(cache, members);
}

// Build a canonical SEQ (·) e-class from `members` (order preserved), using
// cached Zero and One.
inline Id seq(detail::CanonCache &cache, llvm::ArrayRef<Id> members) {
  const std::optional<Id> zero = cache.findZero();
  const std::optional<Id> one = cache.findOne();
  auto &kept = cache.seqScratch.childrenMut();
  kept.clear();
  kept.reserve(members.size());
  for (Id m : members) {
    m = cache.g.find(m);
    if (zero && m == *zero) {
      return *zero; // 0 · x = x · 0 = 0
    }
    if (one && m == *one) {
      continue; // 1 · x = x · 1 = x
    }
    kept.push_back(m);
  }
  if (kept.empty()) {
    return cache.oneId();
  }
  if (kept.size() == 1) {
    return kept.front();
  }
  return cache.addSeqScratch();
}

// Build a canonical SEQ (·) e-class from `members` (order preserved).
inline Id seq(Graph &g, llvm::ArrayRef<Id> members) {
  detail::CanonCache cache(g);
  return seq(cache, members);
}

// Build a canonical STAR (*) e-class from body `sub`, using cached One.
inline Id star(detail::CanonCache &cache, Id sub) {
  sub = cache.g.find(sub);
  const PathKind kind = detail::smallestNodeKind(cache.g, sub);
  if (kind == PathKind::Star) {
    return sub; // (A*)* = A*
  }
  if (kind == PathKind::Zero || kind == PathKind::One) {
    return cache.oneId(); // 0* = 1* = 1
  }
  return cache.addStarWithCache(sub);
}

// Build a canonical STAR (*) e-class from body `sub`.
inline Id star(Graph &g, Id sub) {
  sub = g.find(sub);
  const PathKind kind = detail::smallestNodeKind(g, sub);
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

