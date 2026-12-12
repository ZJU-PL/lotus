#pragma once

// Reuse-aware batch extraction (paper §III.D, Algorithm 2): pick one e-node per
// e-class to minimize the shared-DAG objective (Eq. 5), not the additive tree
// cost. Two ingredients:
//
//  * cycleSafeExtract — a bounded relaxation (Bellman–Ford style) that assigns
//    each class its cheapest node, where a node is eligible only once ALL its
//    children already have a finite cost. This guarantees the selected DAG is
//    finite even when the e-graph is cyclic (star unfolding, M5). On an acyclic
//    graph it degenerates to ordinary bottom-up extraction.
//
//  * the reuse loop — starting from the tree solution, repeatedly count
//    references in the current selected DAG and re-extract with a sublinear
//    discount on multiply-referenced classes, biasing the extractor toward
//    reuse. Each candidate is scored by the TRUE Eq. 5 objective and the best
//    is kept, so an inaccurate discount can never make the result worse than
//    the initial tree extraction (paper's safety net; not a claim of DAG
//    optimality).

#include "Dataflow/APA/EAN/Canonical.h"
#include "Dataflow/APA/EAN/CostFn.h"
#include "Dataflow/APA/EAN/CostModel.h"
#include "Dataflow/APA/EAN/ExtractOptions.h"
#include "Dataflow/APA/EAN/PathLang.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace elimination {
namespace ean {

// The chosen representative e-node per (canonical) e-class id.
using Selection = std::unordered_map<std::uint32_t, PathLang>;

struct ExtractResult {
  Selection chosen;
  double dagCost = 0.0;
};

namespace detail {

constexpr double kInf = std::numeric_limits<double>::infinity();

struct RelaxState {
  Selection chosen;
  std::unordered_map<std::uint32_t, double> cost;
  double at(std::uint32_t c) const {
    auto it = cost.find(c);
    return it == cost.end() ? kInf : it->second;
  }
};

// A read-only extraction view built once for the entire reuse-refinement loop.
// Canonicalize children and sort node/parent handles once, then use dense slots
// for all relaxation, reachability, reference-count, and objective operations.
class ExtractionGraph {
public:
  static constexpr std::uint32_t None =
      std::numeric_limits<std::uint32_t>::max();
  struct Node {
    std::uint32_t enode;
    std::size_t begin, end;
    double weight;
  };
  struct Relaxation {
    std::vector<double> costs;
    std::vector<std::uint32_t> chosen;
  };
  struct Evaluation {
    double cost;
    std::vector<std::size_t> references;
  };

  template <typename WeightFn>
  ExtractionGraph(Graph &g, WeightFn weight) : graph_(g), ids_(g.classIds()) {
    slots_.assign(g.idSpaceSize(), None);
    for (std::uint32_t i = 0; i < ids_.size(); ++i)
      slots_[ids_[i].value()] = i;
    classNodes_.reserve(ids_.size() + 1);
    nodes_.reserve(g.totalSize());
    children_.reserve(g.totalSize() * 2);
    parentOffsets_.assign(ids_.size() + 2, 0);
    for (Id c : ids_) {
      classNodes_.push_back(nodes_.size());
      forEachNodeInOrder(g, c, [&](std::uint32_t enode, const PathLang &n) {
        const auto begin = children_.size();
        for (Id child : n.children()) {
          auto slot = slots_[g.find(child).value()];
          children_.push_back(slot);
          ++parentOffsets_[slot + 2];
        }
        nodes_.push_back({enode, begin, children_.size(), weight(n)});
      });
    }
    classNodes_.push_back(nodes_.size());
    for (std::size_t i = 1; i < parentOffsets_.size(); ++i)
      parentOffsets_[i] += parentOffsets_[i - 1];
    parents_.resize(parentOffsets_.back());
    for (std::uint32_t owner = 0; owner < ids_.size(); ++owner)
      for (auto n = classNodes_[owner]; n < classNodes_[owner + 1]; ++n)
        for (auto e = nodes_[n].begin; e < nodes_[n].end; ++e)
          parents_[parentOffsets_[children_[e] + 1]++] = owner;

    // Parent notifications must retain the previous sorted, unique order: it
    // determines tie-breaking in the bounded work queue. Compact in place
    // after the prefix-cursor shift (`parentOffsets_[c] .. parentOffsets_[c+1]`).
    // Because `owner` iterated `0 .. ids_.size()-1` monotonically, every slice
    // is already sorted and only needs linear deduplication.
    std::size_t write = 0;
    std::size_t range_begin = parentOffsets_[0];
    for (std::size_t c = 0; c < ids_.size(); ++c) {
      const std::size_t range_end = parentOffsets_[c + 1];
      parentOffsets_[c] = write;
      if (range_end > range_begin) {
        std::uint32_t prev = parents_[range_begin];
        parents_[write++] = prev;
        for (std::size_t idx = range_begin + 1; idx < range_end; ++idx) {
          const std::uint32_t cur = parents_[idx];
          if (cur != prev) {
            parents_[write++] = cur;
            prev = cur;
          }
        }
      }
      range_begin = range_end;
    }
    parentOffsets_[ids_.size()] = write;
    parentOffsets_.resize(ids_.size() + 1);
    parents_.resize(write);
  }

  const std::vector<Id> &ids() const { return ids_; }
  std::uint32_t slotOf(Id canon) const noexcept { return slots_[canon.value()]; }

  template <typename Fn>
  void visitNode(std::uint32_t node_idx, Fn &&fn) const {
    graph_.visitEnode(nodes_[node_idx].enode, std::forward<Fn>(fn));
  }

  template <typename DiscountFn>
  std::vector<double> discounts(DiscountFn disc) const {
    std::vector<double> values;
    values.reserve(ids_.size());
    for (Id c : ids_)
      values.push_back(disc(c.value()));
    return values;
  }

  struct RelaxScratch {
    std::vector<std::uint32_t> ring;
    std::vector<std::uint8_t> queued;
  };
  struct EvalScratch {
    struct Frame {
      std::uint32_t c;
      std::size_t next;
    };
    std::vector<std::uint8_t> visited;
    std::vector<std::uint32_t> post;
    std::vector<Frame> stack;
    std::vector<double> mult;
  };

  // Preserve the existing work-queue schedule, strict cost comparison, child
  // summation order, and step budget using a flat circular worklist buffer.
  void relaxInto(const std::vector<double> &discount, std::size_t passes,
                 Relaxation &st, RelaxScratch &ws) const {
    const std::size_t numClasses = ids_.size();
    st.costs.assign(numClasses, kInf);
    st.chosen.assign(numClasses, None);
    if (numClasses == 0) {
      return;
    }
    ws.ring.resize(numClasses);
    ws.queued.assign(numClasses, 1);
    for (std::uint32_t c = 0; c < numClasses; ++c) {
      ws.ring[c] = c;
    }
    std::size_t head = 0;
    std::size_t tail = 0;
    std::size_t qcount = numClasses;
    const auto nclasses = numClasses + 1;
    const auto cap =
        passes == 0 ||
                passes > std::numeric_limits<std::size_t>::max() / nclasses
            ? std::numeric_limits<std::size_t>::max()
            : passes * nclasses;
    std::size_t steps = 0;
    while (qcount > 0) {
      if (++steps > cap)
        break;
      const auto c = ws.ring[head];
      if (++head == numClasses)
        head = 0;
      --qcount;
      ws.queued[c] = 0;
      bool improved = false;
      for (auto n = classNodes_[c]; n < classNodes_[c + 1]; ++n) {
        const auto &node = nodes_[n];
        double cost = node.weight;
        bool eligible = true;
        for (auto e = node.begin; e < node.end; ++e) {
          const auto child = children_[e];
          const auto cc = st.costs[child];
          if (cc == kInf) {
            eligible = false;
            break;
          }
          cost += cc * discount[child];
        }
        if (eligible && cost < st.costs[c]) {
          st.costs[c] = cost;
          st.chosen[c] = static_cast<std::uint32_t>(n);
          improved = true;
        }
      }
      if (improved)
        for (auto e = parentOffsets_[c]; e < parentOffsets_[c + 1]; ++e) {
          const auto parent = parents_[e];
          if (!ws.queued[parent]) {
            ws.queued[parent] = 1;
            ws.ring[tail] = parent;
            if (++tail == numClasses)
              tail = 0;
            ++qcount;
          }
        }
    }
  }

  Relaxation relax(const std::vector<double> &discount,
                   std::size_t passes) const {
    Relaxation st;
    RelaxScratch ws;
    relaxInto(discount, passes, st, ws);
    return st;
  }

  void evaluateInto(const std::vector<std::uint32_t> &chosen,
                    const std::vector<Id> &roots, const CostModel &cm,
                    Evaluation &ev, EvalScratch &ws) const {
    ev.references.assign(ids_.size(), 0);
    ws.visited.assign(ids_.size(), 0);
    ws.post.clear();
    ws.post.reserve(ids_.size());
    ws.stack.clear();
    auto visit = [&](std::uint32_t c) {
      if (chosen[c] == None)
        throw std::out_of_range("EAN extraction has no finite representative");
      ws.visited[c] = 1;
      ws.stack.push_back({c, nodes_[chosen[c]].begin});
    };
    for (Id root : roots) {
      const auto c = slots_[graph_.find(root).value()];
      ++ev.references[c];
      if (ws.visited[c])
        continue;
      visit(c);
      while (!ws.stack.empty()) {
        auto &frame = ws.stack.back();
        const auto &node = nodes_[chosen[frame.c]];
        if (frame.next == node.end) {
          ws.post.push_back(frame.c);
          ws.stack.pop_back();
        } else {
          const auto child = children_[frame.next++];
          ++ev.references[child];
          if (!ws.visited[child])
            visit(child);
        }
      }
    }
    std::size_t edges = 0;
    double opTerm = 0.0;
    for (auto c : ws.post) {
      const auto &node = nodes_[chosen[c]];
      edges += node.end - node.begin;
      opTerm += node.weight;
    }
    const double structural = cm.alpha * static_cast<double>(ws.post.size()) +
                              cm.beta * static_cast<double>(edges) + opTerm;
    // The normal structural objectives have gamma==0. Do not propagate huge
    // expanded-tree multiplicities only to multiply their sum by zero.
    if (cm.gamma == 0.0) {
      ev.cost = structural;
      return;
    }
    ws.mult.assign(ids_.size(), 0.0);
    for (Id root : roots)
      ws.mult[slots_[graph_.find(root).value()]] += 1.0;
    for (auto it = ws.post.rbegin(); it != ws.post.rend(); ++it) {
      const auto c = *it;
      const auto &node = nodes_[chosen[c]];
      for (auto e = node.begin; e < node.end; ++e)
        ws.mult[children_[e]] += ws.mult[c];
    }
    double repeated = 0.0;
    for (auto c : ws.post)
      repeated +=
          (ws.mult[c] > 1.0 ? ws.mult[c] - 1.0 : 0.0) * nodes_[chosen[c]].weight;
    ev.cost = structural + cm.gamma * repeated;
  }

  Evaluation evaluate(const std::vector<std::uint32_t> &chosen,
                      const std::vector<Id> &roots, const CostModel &cm) const {
    Evaluation ev;
    EvalScratch ws;
    evaluateInto(chosen, roots, cm, ev, ws);
    return ev;
  }

  Selection materialize(const std::vector<std::uint32_t> &chosen) const {
    Selection result;
    result.reserve(ids_.size());
    for (std::size_t c = 0; c < ids_.size(); ++c)
      if (chosen[c] != None)
        result.emplace(ids_[c].value(),
                       graph_.materializeEnode(nodes_[chosen[c]].enode));
    return result;
  }

private:
  Graph &graph_;
  std::vector<Id> ids_;
  std::vector<std::uint32_t> slots_, children_, parents_;
  std::vector<std::size_t> classNodes_, parentOffsets_;
  std::vector<Node> nodes_;
};

template <typename WNodeFn, typename DiscFn>
RelaxState cycleSafeExtract(Graph &g, WNodeFn wNode, DiscFn disc,
                            std::size_t passes) {
  ExtractionGraph graph(g, wNode);
  auto dense = graph.relax(graph.discounts(disc), passes);
  RelaxState result;
  result.chosen = graph.materialize(dense.chosen);
  result.cost.reserve(graph.ids().size());
  for (std::size_t c = 0; c < graph.ids().size(); ++c)
    if (dense.chosen[c] != ExtractionGraph::None)
      result.cost.emplace(graph.ids()[c].value(), dense.costs[c]);
  return result;
}

// Reference count of each selected class in the DAG rooted at `roots` (roots
// count as one external reference each).
inline std::unordered_map<std::uint32_t, std::size_t>
referenceCounts(Graph &g, const std::vector<Id> &roots,
                const Selection &chosen) {
  std::unordered_map<std::uint32_t, std::size_t> freq;
  std::unordered_set<std::uint32_t> visited;
  std::vector<std::uint32_t> stack;
  for (Id r : roots) {
    const std::uint32_t rid = g.find(r).value();
    ++freq[rid];
    stack.push_back(rid);
  }
  while (!stack.empty()) {
    const std::uint32_t c = stack.back();
    stack.pop_back();
    if (!visited.insert(c).second) {
      continue;
    }
    auto it = chosen.find(c);
    if (it == chosen.end()) {
      continue;
    }
    for (Id q : it->second.children()) {
      const std::uint32_t qid = g.find(q).value();
      ++freq[qid];
      stack.push_back(qid);
    }
  }
  return freq;
}

// Eq. 5: alpha*N_unique + beta*E_unique + sum_o w_o*N_o + gamma*C_repeat.
inline double dagCost(Graph &g, const std::vector<Id> &roots,
                      const Selection &chosen, const CostModel &cm) {
  PathCostFn wf(cm);
  std::unordered_set<std::uint32_t> visited;
  std::vector<std::uint32_t> post; // post-order (children before parents)

  std::function<void(std::uint32_t)> dfs = [&](std::uint32_t c) {
    if (!visited.insert(c).second) {
      return;
    }
    auto it = chosen.find(c);
    if (it != chosen.end()) {
      for (Id q : it->second.children()) {
        dfs(g.find(q).value());
      }
    }
    post.push_back(c);
  };
  for (Id r : roots) {
    dfs(g.find(r).value());
  }

  std::size_t nUnique = post.size();
  std::size_t eUnique = 0;
  double opTerm = 0.0; // sum_o w_o * N_o
  for (std::uint32_t c : post) {
    const PathLang &n = chosen.at(c);
    eUnique += n.children().size();
    opTerm += wf.opWeight(n);
  }

  // Occurrence multiplicity via top-down path counts (reverse post-order is a
  // topological order: parents before children).
  std::unordered_map<std::uint32_t, double> mult;
  for (Id r : roots) {
    mult[g.find(r).value()] += 1.0;
  }
  for (auto it = post.rbegin(); it != post.rend(); ++it) {
    const std::uint32_t c = *it;
    const double mc = mult.count(c) ? mult[c] : 0.0;
    for (Id q : chosen.at(c).children()) {
      mult[g.find(q).value()] += mc;
    }
  }
  double cRepeat = 0.0;
  for (std::uint32_t c : post) {
    const double mc = mult.count(c) ? mult[c] : 0.0;
    cRepeat += (mc > 1.0 ? mc - 1.0 : 0.0) * wf.opWeight(chosen.at(c));
  }

  return cm.alpha * static_cast<double>(nUnique) +
         cm.beta * static_cast<double>(eUnique) + opTerm + cm.gamma * cRepeat;
}

inline bool sameSelection(const Selection &a, const Selection &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (const auto &kv : a) {
    auto it = b.find(kv.first);
    if (it == b.end() || !(it->second == kv.second)) {
      return false;
    }
  }
  return true;
}

} // namespace detail

// Run reuse-aware batch selection and invoke `on_best(graph, best_slots,
// dag_cost)` before releasing the compact ExtractionGraph.
template <typename OnBestFn>
inline void reuseAwareExtractWith(Graph &g, const std::vector<Id> &roots,
                                  const CostModel &cm,
                                  const ExtractOptions &opts,
                                  OnBestFn &&on_best) {
  PathCostFn wf(cm);
  detail::ExtractionGraph graph(
      g, [&](const PathLang &n) { return wf.opWeight(n); });
  const auto passes =
      opts.relaxPasses ? opts.relaxPasses : g.numberOfClasses() + 1;
  auto discount = graph.discounts([](std::uint32_t) { return 1.0; });
  detail::ExtractionGraph::RelaxScratch relaxWs;
  detail::ExtractionGraph::EvalScratch evalWs;
  detail::ExtractionGraph::Relaxation bestRelax;
  detail::ExtractionGraph::Evaluation bestEval;
  graph.relaxInto(discount, passes, bestRelax, relaxWs);
  graph.evaluateInto(bestRelax.chosen, roots, cm, bestEval, evalWs);
  if (opts.reuseIters > 0) {
    detail::ExtractionGraph::Relaxation candRelax;
    detail::ExtractionGraph::Evaluation candEval;
    for (std::size_t k = 0; k < opts.reuseIters; ++k) {
      bool anyShared = false;
      for (std::size_t c = 0; c < discount.size(); ++c) {
        const std::size_t f = bestEval.references[c];
        if (f > 1) {
          anyShared = true;
          discount[c] =
              1.0 / (1.0 + opts.discountLambda * static_cast<double>(f - 1));
        } else {
          discount[c] = 1.0;
        }
      }
      if (!anyShared)
        break;
      graph.relaxInto(discount, passes, candRelax, relaxWs);
      graph.evaluateInto(candRelax.chosen, roots, cm, candEval, evalWs);
      // A rejected candidate leaves both the best selection and its reference
      // counts unchanged. Every remaining iteration would repeat exactly the
      // same deterministic relaxation, so stop at the first non-improvement.
      if (!(candEval.cost < bestEval.cost))
        break;
      std::swap(bestRelax, candRelax);
      std::swap(bestEval, candEval);
    }
  }
  on_best(graph, bestRelax.chosen, bestEval.cost);
}

// Extract a reuse-aware batch selection from the (clean) e-graph.
inline ExtractResult reuseAwareExtract(Graph &g, const std::vector<Id> &roots,
                                       const CostModel &cm,
                                       const ExtractOptions &opts) {
  ExtractResult result;
  reuseAwareExtractWith(
      g, roots, cm, opts,
      [&](const detail::ExtractionGraph &graph,
          const std::vector<std::uint32_t> &best, double cost) {
        result.chosen = graph.materialize(best);
        result.dagCost = cost;
      });
  return result;
}

// Scalar Eq. 5 cost of the reuse-aware best selection (plateau signal in DAG
// mode).
inline double reuseAwareCost(Graph &g, const std::vector<Id> &roots,
                             const CostModel &cm, const ExtractOptions &opts) {
  return reuseAwareExtract(g, roots, cm, opts).dagCost;
}

} // namespace ean
} // namespace elimination
