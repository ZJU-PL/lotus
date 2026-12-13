#pragma once

#include "Utils/Algorithms/Graph/SCCGraph.h"

#include <memory>
#include <optional>
#include <utility>

namespace lotus {
namespace graph {

/// Half-open interval of target ranks, not vertex IDs.
struct RankInterval {
  Vertex begin, end;
  bool operator==(const RankInterval &other) const {
    return begin == other.begin && end == other.end;
  }
};

/// Exact, reflexive reachability in an immutable directed graph. Inspired by
/// PhASAR's IntervalReachabilityIndex; C++17 implementation using Lotus Tarjan
/// and bottom-up interval unions on the condensation DAG. Not a realizable-path
/// query for an ICFG: call/return matching must be encoded by the graph owner.
///
/// Build cost depends on the merged interval sets (worst-case quadratic space).
/// A query takes O(log K), where K is the source SCC's interval count.
/// Restricted construction indexes only vertices reachable from roots and only
/// selected target vertices. An unindexed source or unselected target returns
/// false.
class IntervalReachabilityIndex {
  static constexpr Vertex kInvalidRank = std::numeric_limits<Vertex>::max();
  static constexpr Vertex kUnindexed = std::numeric_limits<Vertex>::max();

public:
  explicit IntervalReachabilityIndex(const Adjacency &graph)
      : IntervalReachabilityIndex(std::make_shared<SCCGraph>(graph)) {}
  explicit IntervalReachabilityIndex(std::shared_ptr<const SCCGraph> sccs)
      : m_sccs(std::move(sccs)) {
    if (!m_sccs)
      throw std::invalid_argument("Missing SCC graph");
    std::vector<uint8_t> indexed(m_sccs->size(), 1);
    initialize(std::move(indexed), {}, {});
  }
  IntervalReachabilityIndex(const Adjacency &graph,
                            const std::vector<Vertex> &roots,
                            const std::vector<bool> &targets = {})
      : m_sccs(std::make_shared<SCCGraph>(graph)) {
    std::vector<uint8_t> indexed(m_sccs->size(), 0);
    std::vector<Vertex> rootComponents;
    rootComponents.reserve(roots.size());
    std::vector<Vertex> work;
    work.reserve(roots.size());
    for (auto root : roots) {
      auto c = m_sccs->componentOf(root);
      if (!indexed[c]) {
        indexed[c] = 1;
        rootComponents.push_back(c);
        work.push_back(c);
      }
    }
    while (!work.empty()) {
      auto c = work.back();
      work.pop_back();
      for (auto next : m_sccs->successorsUnchecked(c))
        if (!indexed[next]) {
          indexed[next] = 1;
          work.push_back(next);
        }
    }
    initialize(std::move(indexed), rootComponents, targets);
  }
  size_t numVertices() const { return m_rank.size(); }
  size_t numTargets() const { return m_targets.size(); }
  size_t numSCCs() const { return m_rangeId.size(); }
  bool isIndexed(Vertex v) const {
    return v < m_rank.size() &&
           m_rangeId[m_sccs->componentOfUnchecked(v)] != kUnindexed;
  }
  bool isTarget(Vertex v) const {
    return v < m_rank.size() && m_rank[v] != kInvalidRank;
  }
  std::optional<Vertex> rankOf(Vertex v) const {
    if (v >= m_rank.size() || m_rank[v] == kInvalidRank)
      return std::nullopt;
    return m_rank[v];
  }
  bool reaches(Vertex from, Vertex to) const {
    if (from >= m_rank.size() || to >= m_rank.size())
      return false;
    const Vertex rank = m_rank[to];
    if (rank == kInvalidRank)
      return false;
    const Vertex rid = m_rangeId[m_sccs->componentOfUnchecked(from)];
    if (rid == kUnindexed || rid == 0)
      return false;
    const auto &ranges = m_rangePool[rid];
    if (ranges.size() == 1)
      return rank >= ranges[0].begin && rank < ranges[0].end;
    auto it = std::upper_bound(
        ranges.begin(), ranges.end(), rank,
        [](Vertex r, RankInterval interval) { return r < interval.begin; });
    return it != ranges.begin() && rank < std::prev(it)->end;
  }
  const std::vector<RankInterval> &intervalsFrom(Vertex from) const {
    if (from >= m_rank.size())
      return m_rangePool[0];
    const Vertex rid = m_rangeId[m_sccs->componentOfUnchecked(from)];
    return rid == kUnindexed ? m_rangePool[0] : m_rangePool[rid];
  }
  template <typename Callback>
  void forEachReachableTarget(Vertex from, Callback callback) const {
    for (auto interval : intervalsFrom(from))
      for (auto rank = interval.begin; rank < interval.end; ++rank)
        callback(m_targets[rank]);
  }
  size_t numIntervals() const { return m_totalIntervals; }
  std::shared_ptr<const SCCGraph> components() const { return m_sccs; }

private:
  static void mergeTwo(const RankInterval *a, size_t na, const RankInterval *b,
                       size_t nb, std::vector<RankInterval> &out) {
    out.clear();
    out.reserve(na + nb);
    size_t i = 0, j = 0;
    auto push = [&](RankInterval iv) {
      if (!out.empty() && iv.begin <= out.back().end) {
        if (iv.end > out.back().end)
          out.back().end = iv.end;
      } else {
        out.push_back(iv);
      }
    };
    while (i < na && j < nb) {
      if (a[i].begin <= b[j].begin)
        push(a[i++]);
      else
        push(b[j++]);
    }
    while (i < na)
      push(a[i++]);
    while (j < nb)
      push(b[j++]);
  }

  void initialize(std::vector<uint8_t> indexed,
                  const std::vector<Vertex> &rootComponents,
                  const std::vector<bool> &targets) {
    const size_t nVerts = m_sccs->numVertices();
    const size_t nSCCs = m_sccs->size();
    if (!targets.empty() && targets.size() != nVerts)
      throw std::invalid_argument("Target mask has incorrect size");

    m_rank.assign(nVerts, kInvalidRank);
    m_rangeId.assign(nSCCs, kUnindexed);
    m_rangePool.clear();
    m_rangePool.emplace_back(); // Slot 0: shared empty interval list
    m_totalIntervals = 0;

    for (size_t c = 0; c < nSCCs; ++c) {
      if (indexed[c])
        m_rangeId[c] = 0;
    }

    // Assign target ranks in iterative DFS postorder over the indexed
    // condensation DAG so spanning-tree subtrees occupy single contiguous
    // intervals even on reversed or BFS-numbered DAGs.
    std::vector<RankInterval> ownInterval(nSCCs, {0, 0});
    std::vector<uint8_t> visited(nSCCs, 0);
    std::vector<std::pair<Vertex, size_t>> dfsStack;
    dfsStack.reserve(nSCCs);

    auto visitFrom = [&](Vertex rootC) {
      if (!indexed[rootC] || visited[rootC])
        return;
      visited[rootC] = 1;
      dfsStack.push_back({rootC, 0});
      while (!dfsStack.empty()) {
        auto &frame = dfsStack.back();
        const auto &succs = m_sccs->successorsUnchecked(frame.first);
        if (frame.second < succs.size()) {
          const Vertex next = succs[frame.second++];
          if (indexed[next] && !visited[next]) {
            visited[next] = 1;
            dfsStack.push_back({next, 0});
          }
        } else {
          const Vertex finished = frame.first;
          dfsStack.pop_back();
          const Vertex start = static_cast<Vertex>(m_targets.size());
          for (Vertex v : m_sccs->membersUnchecked(finished)) {
            if (targets.empty() || targets[v]) {
              m_rank[v] = static_cast<Vertex>(m_targets.size());
              m_targets.push_back(v);
            }
          }
          ownInterval[finished] = {start, static_cast<Vertex>(m_targets.size())};
        }
      }
    };

    if (!rootComponents.empty()) {
      for (Vertex rootC : rootComponents)
        visitFrom(rootC);
    } else {
      // Visit DAG sources first (in descending SCC ID order so roots go first).
      for (size_t i = nSCCs; i > 0; --i) {
        const Vertex c = static_cast<Vertex>(i - 1);
        if (indexed[c] && m_sccs->predecessorsUnchecked(c).empty())
          visitFrom(c);
      }
    }
    // Cover any remaining indexed SCCs.
    for (size_t i = nSCCs; i > 0; --i) {
      const Vertex c = static_cast<Vertex>(i - 1);
      if (indexed[c] && !visited[c])
        visitFrom(c);
    }

    // Bottom-up linear interval merge-and-coalesce in sinks-first SCC order.
    std::vector<Vertex> childIds;
    std::vector<RankInterval> scratchA, scratchB;
    for (Vertex c = 0; c < nSCCs; ++c) {
      if (!indexed[c])
        continue;
      const RankInterval own = ownInterval[c];
      const bool hasOwn = own.begin < own.end;
      const auto &succs = m_sccs->successorsUnchecked(c);

      childIds.clear();
      for (Vertex next : succs) {
        const Vertex cid = m_rangeId[next];
        if (cid != 0 && cid != kUnindexed)
          childIds.push_back(cid);
      }
      if (childIds.size() == 2) {
        if (childIds[0] == childIds[1])
          childIds.pop_back();
      } else if (childIds.size() > 2) {
        std::sort(childIds.begin(), childIds.end());
        childIds.erase(std::unique(childIds.begin(), childIds.end()),
                       childIds.end());
      }

      if (childIds.empty()) {
        if (!hasOwn) {
          m_rangeId[c] = 0;
        } else {
          m_rangeId[c] = static_cast<Vertex>(m_rangePool.size());
          m_rangePool.push_back({own});
        }
      } else if (childIds.size() == 1 && !hasOwn) {
        // Pass-through SCC: share child's interval list in O(1) with zero copy.
        m_rangeId[c] = childIds[0];
      } else {
        const std::vector<RankInterval> *cur = &m_rangePool[childIds[0]];
        std::vector<RankInterval> *dst = &scratchA;
        std::vector<RankInterval> *alt = &scratchB;
        if (childIds.size() == 1) {
          mergeTwo(cur->data(), cur->size(), &own, 1, *dst);
          cur = dst;
        } else {
          for (size_t k = 1; k < childIds.size(); ++k) {
            const auto &rhs = m_rangePool[childIds[k]];
            mergeTwo(cur->data(), cur->size(), rhs.data(), rhs.size(), *dst);
            cur = dst;
            std::swap(dst, alt);
          }
          if (hasOwn) {
            mergeTwo(cur->data(), cur->size(), &own, 1, *dst);
            cur = dst;
          }
        }

        // Reuse an existing child pool entry if the merged range equals it.
        Vertex reused = kUnindexed;
        if (!hasOwn) {
          for (Vertex cid : childIds) {
            if (m_rangePool[cid] == *cur) {
              reused = cid;
              break;
            }
          }
        }
        if (reused != kUnindexed) {
          m_rangeId[c] = reused;
        } else {
          m_rangeId[c] = static_cast<Vertex>(m_rangePool.size());
          m_rangePool.emplace_back(cur->begin(), cur->end());
        }
      }

      m_totalIntervals += m_rangePool[m_rangeId[c]].size();
    }
  }
  std::shared_ptr<const SCCGraph> m_sccs;
  std::vector<Vertex> m_rank;
  std::vector<Vertex> m_targets;
  std::vector<Vertex> m_rangeId;
  std::vector<std::vector<RankInterval>> m_rangePool;
  size_t m_totalIntervals = 0;
};
} // namespace graph
} // namespace lotus
