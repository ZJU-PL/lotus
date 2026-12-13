//===-- PathExpressions/PathExpressionComputer.h - Tarjan path expressions ===//
//
// Computes path expressions for a labeled graph (regular expression describing
// all paths between two nodes). Algorithm: Tarjan, "Fast Algorithms for
// Solving Path Problems", 1981, Chapter 2.
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Utils/Algorithms/PathExpressions/LabeledGraph.h"
#include "Utils/Algorithms/PathExpressions/Regex.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <limits>
#include <memory>
#include <queue>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace pathexpressions {

namespace detail {
struct UInt64Hash {
  std::size_t operator()(std::uint64_t x) const noexcept {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    x = x ^ (x >> 31);
    return static_cast<std::size_t>(x);
  }
};
} // namespace detail

/// Computes path expressions for a labeled graph.
/// For a fixed source node, returns a regex describing all paths to each node.
/// Complexity: O(n^3 + m) for n nodes, m edges (Tarjan Chapter 2).
template <typename N, typename L> class PathExpressionComputer {
public:
  using RegexRefT = RegexRef<L>;
  using Graph = ILabeledGraph<N, L>;

  explicit PathExpressionComputer(const Graph &graph) : graph_(graph) {
    mapNodesToInt();
  }

  /// Path expression (regex) from \p source to \p target.
  /// Nodes must be in the graph.
  RegexRefT exprBetween(const N &source, const N &target) {
    assert(nodeToInt_.count(source) &&
           "Tried to compute path expression starting at non-existing node");
    assert(nodeToInt_.count(target) &&
           "Tried to compute path expression ending at non-existing node");

    const int sIdx = intOf(source);
    const int tIdx = intOf(target);
    auto &paths = allPathsFromNode_[static_cast<std::size_t>(sIdx)];
    if (paths.empty()) {
      eliminate();
      paths = solve(sIdx, pathSequence_);
    }
    return paths[static_cast<std::size_t>(tIdx)];
  }

private:
  struct PathExpression {
    RegexRefT expr;
    int source;
    int target;
  };

  static constexpr std::size_t kDenseThreshold = 1024;

  static std::uint64_t packPair(int u, int v) noexcept {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(u)) << 32) |
           static_cast<std::uint32_t>(v);
  }

  const Graph &graph_;
  std::unordered_map<N, int> nodeToInt_;
  std::vector<RegexRefT> denseP_;
  std::unordered_map<std::uint64_t, RegexRefT, detail::UInt64Hash> sparseP_;
  std::vector<std::vector<int>> outSuccs_;
  std::vector<std::vector<int>> inPreds_;
  std::vector<PathExpression> pathSequence_;
  std::vector<std::vector<RegexRefT>> allPathsFromNode_;
  std::size_t numNodes_ = 0;
  bool eliminated_ = false;

  void mapNodesToInt() {
    std::vector<N> nodes;
    if (const auto *ordered = graph_.getOrderedNodes()) {
      nodes = *ordered;
    } else {
      const auto &rawNodes = graph_.getNodes();
      nodes.assign(rawNodes.begin(), rawNodes.end());
      if constexpr (!std::is_pointer<N>::value) {
        std::sort(nodes.begin(), nodes.end());
      }
    }

    const std::size_t n = nodes.size();
    numNodes_ = n;
    if (n == 0) {
      return;
    }
    allPathsFromNode_.resize(n);
    nodeToInt_.reserve(n);

    std::unordered_map<N, std::size_t> rawIdx;
    rawIdx.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      rawIdx.emplace(nodes[i], i);
    }

    // Build a deterministic min-fill (minimum inDeg * outDeg) elimination order,
    // keeping entry (inDeg == 0) and exit (outDeg == 0) nodes last so interior
    // diamonds/loops contract locally before reaching source/sink.
    std::vector<std::vector<std::size_t>> succs(n), preds(n);
    auto addAdj = [&](const auto &edge) {
      auto itS = rawIdx.find(edge->getSource());
      auto itT = rawIdx.find(edge->getTarget());
      if (itS == rawIdx.end() || itT == rawIdx.end()) {
        return;
      }
      const std::size_t u = itS->second;
      const std::size_t v = itT->second;
      if (u == v) {
        return;
      }
      succs[u].push_back(v);
      preds[v].push_back(u);
    };
    if (const auto *orderedEdges = graph_.getOrderedEdges()) {
      for (const auto &edge : *orderedEdges) {
        addAdj(edge);
      }
    } else {
      for (const auto &edge : graph_.getEdges()) {
        addAdj(edge);
      }
    }
    for (std::size_t i = 0; i < n; ++i) {
      std::sort(succs[i].begin(), succs[i].end());
      succs[i].erase(std::unique(succs[i].begin(), succs[i].end()),
                     succs[i].end());
      std::sort(preds[i].begin(), preds[i].end());
      preds[i].erase(std::unique(preds[i].begin(), preds[i].end()),
                     preds[i].end());
    }

    std::vector<std::size_t> order;
    order.reserve(n);
    std::vector<std::uint8_t> eliminated(n, 0);
    std::vector<std::size_t> inDeg(n, 0), outDeg(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
      inDeg[i] = preds[i].size();
      outDeg[i] = succs[i].size();
    }

    auto computeTier = [&](std::size_t v) -> std::uint8_t {
      return (inDeg[v] == 0) ? 2 : ((outDeg[v] == 0) ? 1 : 0);
    };

    struct HeapEntry {
      std::uint8_t tier;
      std::size_t score;
      std::size_t v;
      bool operator>(const HeapEntry &o) const noexcept {
        if (tier != o.tier)
          return tier > o.tier;
        if (score != o.score)
          return score > o.score;
        return v > o.v;
      }
    };

    std::priority_queue<HeapEntry, std::vector<HeapEntry>,
                        std::greater<HeapEntry>>
        pq;
    for (std::size_t v = 0; v < n; ++v) {
      pq.push({computeTier(v), inDeg[v] * outDeg[v], v});
    }

    // Dense adjacency byte table for O(1) edge lookup on medium-sized graphs;
    // sorted succs[u] binary search for larger graphs.
    const bool useDenseAdj = (n <= kDenseThreshold);
    std::vector<std::uint8_t> hasEdge;
    if (useDenseAdj) {
      hasEdge.assign(n * n, 0);
      for (std::size_t u = 0; u < n; ++u) {
        for (std::size_t v : succs[u]) {
          hasEdge[u * n + v] = 1;
        }
      }
    }

    std::vector<std::size_t> livePreds, liveSuccs;
    std::vector<std::uint8_t> oldTier(n, 0);
    std::vector<std::size_t> oldScore(n, 0);
    std::vector<std::uint32_t> pushedMark(n, 0);
    std::uint32_t stepStamp = 0;

    while (order.size() < n && !pq.empty()) {
      const HeapEntry top = pq.top();
      pq.pop();
      const std::size_t best = top.v;
      if (eliminated[best]) {
        continue;
      }
      if (top.tier != computeTier(best) ||
          top.score != inDeg[best] * outDeg[best]) {
        continue;
      }

      eliminated[best] = 1;
      order.push_back(best);

      livePreds.clear();
      liveSuccs.clear();
      for (std::size_t u : preds[best]) {
        if (!eliminated[u]) {
          livePreds.push_back(u);
          oldTier[u] = computeTier(u);
          oldScore[u] = inDeg[u] * outDeg[u];
        }
      }
      for (std::size_t w : succs[best]) {
        if (!eliminated[w]) {
          liveSuccs.push_back(w);
          oldTier[w] = computeTier(w);
          oldScore[w] = inDeg[w] * outDeg[w];
        }
      }
      for (std::size_t u : livePreds) {
        if (outDeg[u] > 0) {
          --outDeg[u];
        }
      }
      for (std::size_t w : liveSuccs) {
        if (inDeg[w] > 0) {
          --inDeg[w];
        }
      }
      for (std::size_t u : livePreds) {
        if (!useDenseAdj && succs[u].size() > outDeg[u] * 2 + 16) {
          succs[u].erase(
              std::remove_if(succs[u].begin(), succs[u].end(),
                             [&](std::size_t v) { return eliminated[v] != 0; }),
              succs[u].end());
        }
        for (std::size_t w : liveSuccs) {
          if (u == w) {
            continue;
          }
          if (useDenseAdj) {
            if (!hasEdge[u * n + w]) {
              hasEdge[u * n + w] = 1;
              succs[u].push_back(w);
              preds[w].push_back(u);
              ++outDeg[u];
              ++inDeg[w];
            }
          } else {
            auto it = std::lower_bound(succs[u].begin(), succs[u].end(), w);
            if (it == succs[u].end() || *it != w) {
              succs[u].insert(it, w);
              preds[w].push_back(u);
              ++outDeg[u];
              ++inDeg[w];
            }
          }
        }
      }
      ++stepStamp;
      auto maybePush = [&](std::size_t v) {
        if (pushedMark[v] == stepStamp)
          return;
        pushedMark[v] = stepStamp;
        const std::uint8_t newTier = computeTier(v);
        const std::size_t newScore = inDeg[v] * outDeg[v];
        if (newTier != oldTier[v] || newScore != oldScore[v]) {
          pq.push({newTier, newScore, v});
        }
      };
      for (std::size_t u : livePreds) {
        maybePush(u);
      }
      for (std::size_t w : liveSuccs) {
        maybePush(w);
      }
    }

    for (std::size_t i = 0; i < n; ++i) {
      nodeToInt_[nodes[order[i]]] = static_cast<int>(i);
    }
  }

  int intOf(const N &node) const {
    auto it = nodeToInt_.find(node);
    if (it == nodeToInt_.end()) {
      throw std::invalid_argument(
          "Tried to access node which is not in the graph");
    }
    return it->second;
  }

  bool useDenseP() const noexcept { return numNodes_ <= kDenseThreshold; }

  const RegexRefT *findPathExpr(const int source, const int target) const {
    if (useDenseP()) {
      const RegexRefT &ref =
          denseP_[static_cast<std::size_t>(source) * numNodes_ +
                  static_cast<std::size_t>(target)];
      return ref ? &ref : nullptr;
    }
    const auto it = sparseP_.find(packPair(source, target));
    return (it != sparseP_.end()) ? &it->second : nullptr;
  }

  RegexRefT pathExpr(const int source, const int target) const {
    if (const RegexRefT *p = findPathExpr(source, target)) {
      return *p;
    }
    return Regex<L>::emptySet();
  }

  void updatePathExpr(const int source, const int target, RegexRefT newExpr) {
    if (useDenseP()) {
      RegexRefT &slot =
          denseP_[static_cast<std::size_t>(source) * numNodes_ +
                  static_cast<std::size_t>(target)];
      if (!slot && source != target) {
        outSuccs_[static_cast<std::size_t>(source)].push_back(target);
        inPreds_[static_cast<std::size_t>(target)].push_back(source);
      }
      slot = std::move(newExpr);
    } else {
      auto [it, inserted] =
          sparseP_.emplace(packPair(source, target), std::move(newExpr));
      if (inserted) {
        if (source != target) {
          outSuccs_[static_cast<std::size_t>(source)].push_back(target);
          inPreds_[static_cast<std::size_t>(target)].push_back(source);
        }
      } else {
        it->second = std::move(newExpr);
      }
    }
  }

  void mergeOrSetPathExpr(const int source, const int target, RegexRefT expr,
                          const bool newFirst) {
    if (useDenseP()) {
      RegexRefT &slot =
          denseP_[static_cast<std::size_t>(source) * numNodes_ +
                  static_cast<std::size_t>(target)];
      if (!slot) {
        if (source != target) {
          outSuccs_[static_cast<std::size_t>(source)].push_back(target);
          inPreds_[static_cast<std::size_t>(target)].push_back(source);
        }
        slot = std::move(expr);
      } else {
        slot = newFirst
                   ? Regex<L>::simplifiedUnion(std::move(expr), std::move(slot))
                   : Regex<L>::simplifiedUnion(std::move(slot), std::move(expr));
      }
    } else {
      auto [it, inserted] =
          sparseP_.try_emplace(packPair(source, target), nullptr);
      if (inserted) {
        if (source != target) {
          outSuccs_[static_cast<std::size_t>(source)].push_back(target);
          inPreds_[static_cast<std::size_t>(target)].push_back(source);
        }
        it->second = std::move(expr);
      } else {
        it->second = newFirst ? Regex<L>::simplifiedUnion(
                                    std::move(expr), std::move(it->second))
                              : Regex<L>::simplifiedUnion(
                                    std::move(it->second), std::move(expr));
      }
    }
  }

  /// Tarjan's elimination phase: fill P(u,v) for all u,v.
  void eliminate() {
    if (eliminated_)
      return;

    const int n = static_cast<int>(numNodes_);
    outSuccs_.assign(numNodes_, {});
    inPreds_.assign(numNodes_, {});
    if (useDenseP()) {
      denseP_.assign(numNodes_ * numNodes_, nullptr);
    } else {
      sparseP_.clear();
      sparseP_.reserve(numNodes_ * 4 + graph_.getEdges().size() * 2);
    }

    auto insertEdge = [&](const auto &edge) {
      const int head = intOf(edge->getSource());
      const int tail = intOf(edge->getTarget());
      mergeOrSetPathExpr(head, tail, Regex<L>::literal(edge->getLabel()),
                         /*newFirst=*/true);
    };
    if (const auto *orderedEdges = graph_.getOrderedEdges()) {
      for (const auto &edge : *orderedEdges) {
        insertEdge(edge);
      }
    } else {
      for (const auto &edge : graph_.getEdges()) {
        insertEdge(edge);
      }
    }

    std::vector<std::pair<int, RegexRefT>> highSuccs;
    for (int v = 0; v < n; v++) {
      RegexRefT pvv = Regex<L>::simplifiedStar(pathExpr(v, v));
      const bool pvvIsEps = (pvv->getKind() == RegexKind::Epsilon);
      if (!pvvIsEps) {
        updatePathExpr(v, v, pvv);
      }

      const auto &predsV = inPreds_[static_cast<std::size_t>(v)];
      const auto &succsV = outSuccs_[static_cast<std::size_t>(v)];

      // Hoist high successors (w > v) and their P(v, w) lookups out of the u loop.
      highSuccs.clear();
      for (int w : succsV) {
        if (w <= v) {
          continue;
        }
        if (const RegexRefT *pvwPtr = findPathExpr(v, w)) {
          highSuccs.emplace_back(w, *pvwPtr);
        }
      }

      if (highSuccs.empty() && pvvIsEps) {
        continue;
      }

      for (int u : predsV) {
        if (u <= v) {
          continue;
        }
        RegexRefT puv = pathExpr(u, v);
        if (!pvvIsEps) {
          puv = Regex<L>::simplifiedConcatenation(std::move(puv), pvv);
          updatePathExpr(u, v, puv);
        }
        for (const auto &hw : highSuccs) {
          RegexRefT a = Regex<L>::simplifiedConcatenation(puv, hw.second);
          mergeOrSetPathExpr(u, hw.first, std::move(a), /*newFirst=*/false);
        }
      }
    }
    buildPathSequence();

    // Release temporary elimination tables; only pathSequence_ is needed by solve().
    std::vector<RegexRefT>().swap(denseP_);
    std::unordered_map<std::uint64_t, RegexRefT, detail::UInt64Hash>().swap(
        sparseP_);
    std::vector<std::vector<int>>().swap(outSuccs_);
    std::vector<std::vector<int>>().swap(inPreds_);
    eliminated_ = true;
  }

  void buildPathSequence() {
    const int n = static_cast<int>(numNodes_);
    pathSequence_.clear();
    for (int u = 0; u < n; u++) {
      auto &succs = outSuccs_[static_cast<std::size_t>(u)];
      std::sort(succs.begin(), succs.end());
      if (const RegexRefT *diag = findPathExpr(u, u)) {
        if ((*diag)->getKind() != RegexKind::EmptySet &&
            (*diag)->getKind() != RegexKind::Epsilon) {
          pathSequence_.push_back({*diag, u, u});
        }
      }
      for (int w : succs) {
        if (w > u) {
          if (const RegexRefT *reg = findPathExpr(u, w)) {
            if ((*reg)->getKind() != RegexKind::EmptySet &&
                (*reg)->getKind() != RegexKind::Epsilon) {
              pathSequence_.push_back({*reg, u, w});
            }
          }
        }
      }
    }
    for (int u = n - 1; u >= 0; u--) {
      for (int w : outSuccs_[static_cast<std::size_t>(u)]) {
        if (w >= u) {
          break;
        }
        if (const RegexRefT *reg = findPathExpr(u, w)) {
          if ((*reg)->getKind() != RegexKind::EmptySet) {
            pathSequence_.push_back({*reg, u, w});
          }
        }
      }
    }
  }

  std::vector<RegexRefT>
  solve(const int sourceIdx,
        const std::vector<PathExpression> &pathSequence) const {
    std::vector<RegexRefT> allPathsFromSource(numNodes_, Regex<L>::emptySet());
    allPathsFromSource[static_cast<std::size_t>(sourceIdx)] =
        Regex<L>::epsilon();

    for (const auto &seqElement : pathSequence) {
      const int vi = seqElement.source;
      const auto &regexVi = allPathsFromSource[static_cast<std::size_t>(vi)];
      if (regexVi->getKind() == RegexKind::EmptySet) {
        continue;
      }
      if (seqElement.source == seqElement.target) {
        allPathsFromSource[static_cast<std::size_t>(vi)] =
            Regex<L>::simplifiedConcatenation(regexVi, seqElement.expr);
      } else {
        const int wi = seqElement.target;
        auto inter =
            Regex<L>::simplifiedConcatenation(regexVi, seqElement.expr);
        auto &regexWi = allPathsFromSource[static_cast<std::size_t>(wi)];
        regexWi = Regex<L>::simplifiedUnion(std::move(regexWi), std::move(inter));
      }
    }
    return allPathsFromSource;
  }
};

} // namespace pathexpressions
} // namespace lotus

