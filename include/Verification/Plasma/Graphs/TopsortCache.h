//===-- Verification/Plasma/Graphs/TopsortCache.h ---------------------------===//
//
// Topological sort cache for RegexDags.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Graphs/RegexDag/RegexDag.h"
#include "Verification/Plasma/Support/Transition.h"

#include <cstdint>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lotus {
namespace plasma {

template <typename L> class TopsortCache final {
public:
  using Dag = RegexDag<L>;
  using Node = RegexDagNode<L>;

  const std::vector<Node *> &topsort(const Dag &dag) {
    const std::uint64_t id = dag.id();
    const std::uint64_t version = dag.version();
    const auto it = cache_.find(&dag);
    if (it != cache_.end() && it->second.id == id &&
        it->second.version == version) {
      return it->second.order;
    }
    CacheEntry &entry = cache_[&dag];
    entry.id = id;
    entry.version = version;
    entry.order = compute(dag);
    return entry.order;
  }

private:
  struct CacheEntry {
    std::uint64_t id = 0;
    std::uint64_t version = 0;
    std::vector<Node *> order;
  };

  std::vector<Node *> compute(const Dag &dag);

  std::unordered_map<const Dag *, CacheEntry> cache_;
};

template <typename L>
std::vector<typename TopsortCache<L>::Node *>
TopsortCache<L>::compute(const Dag &dag) {
  using Node = typename TopsortCache<L>::Node;
  // Work on reachable subgraph from source in deterministic BFS order.
  std::unordered_set<Node *> seen;
  std::vector<Node *> nodes;
  std::queue<Node *> q;
  if (dag.getSource()) {
    q.push(dag.getSource());
    seen.insert(dag.getSource());
    nodes.push_back(dag.getSource());
  }
  while (!q.empty()) {
    Node *cur = q.front();
    q.pop();
    for (Node *n : cur->getOutgoingNodes()) {
      if (seen.insert(n).second) {
        q.push(n);
        nodes.push_back(n);
      }
    }
  }

  std::unordered_map<Node *, int> indeg;
  indeg.reserve(nodes.size());
  for (Node *n : nodes) {
    indeg[n] = 0;
  }
  for (Node *n : nodes) {
    for (Node *m : n->getOutgoingNodes()) {
      if (seen.count(m)) {
        indeg[m] += 1;
      }
    }
  }

  std::queue<Node *> zeros;
  for (Node *n : nodes) {
    if (indeg[n] == 0)
      zeros.push(n);
  }

  std::vector<Node *> out;
  out.reserve(nodes.size());
  while (!zeros.empty()) {
    Node *n = zeros.front();
    zeros.pop();
    out.push_back(n);
    for (Node *m : n->getOutgoingNodes()) {
      if (!seen.count(m))
        continue;
      int &next = indeg[m];
      next -= 1;
      if (next == 0)
        zeros.push(m);
    }
  }
  return out;
}

extern template class TopsortCache<Transition>;

} // namespace plasma
} // namespace lotus

