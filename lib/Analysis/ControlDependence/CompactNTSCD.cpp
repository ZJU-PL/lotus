//===- CompactNTSCD.cpp - Inevitability-based NTSCD ----------------------===//

#include "Analysis/ControlDependence/CompactControlDependence.h"

#include <cassert>
#include <cstdint>
#include <vector>

namespace lotus::cd::detail {

bool Inevitability::contains(const GraphNode *source,
                             const GraphNode *target) const {
  if (!source || !target || source->getID() == 0 ||
      source->getID() > m_rows.size())
    return false;
  return m_rows[source->getID() - 1].test(target->getID());
}

const llvm::SparseBitVector<> &
Inevitability::row(const GraphNode *source) const {
  assert(source && source->getID() > 0 && source->getID() <= m_rows.size());
  return m_rows[source->getID() - 1];
}

Inevitability computeInevitability(Graph &graph) {
  const size_t nodeCount = graph.size();
  Inevitability result(nodeCount);
  std::vector<size_t> baseRemaining(nodeCount, 0);
  for (GraphNode *node : graph.nodes())
    baseRemaining[node->getID() - 1] = node->successors().size();

  std::vector<uint32_t> markedStamp(nodeCount, 0);
  std::vector<size_t> remaining(nodeCount, 0);
  std::vector<GraphNode *> worklist;
  worklist.reserve(nodeCount);
  uint32_t stamp = 0;

  for (GraphNode *target : graph.nodes()) {
    const uint32_t curStamp = ++stamp;
    remaining = baseRemaining;
    worklist.clear();

    const unsigned targetID = target->getID();
    markedStamp[targetID - 1] = curStamp;
    result.m_rows[targetID - 1].set(targetID);
    worklist.push_back(target);

    while (!worklist.empty()) {
      GraphNode *current = worklist.back();
      worklist.pop_back();
      for (GraphNode *predecessor : current->predecessors()) {
        const size_t index = predecessor->getID() - 1;
        // This guard is part of the counter invariant: a marked source must
        // never be counted or propagated a second time.
        if (markedStamp[index] == curStamp)
          continue;
        assert(remaining[index] > 0);
        --remaining[index];
        if (remaining[index] == 0 && baseRemaining[index] != 0) {
          markedStamp[index] = curStamp;
          result.m_rows[index].set(targetID);
          worklist.push_back(predecessor);
        }
      }
    }
  }
  return result;
}

DependenceResult computeCompactNTSCD(Graph &graph,
                                     const Inevitability &inevitability) {
  assert(inevitability.size() == graph.size());
  DependenceMap dependencies;
  DependenceMap dependents;

  for (GraphNode *decision : graph.predicates()) {
    const auto &succs = decision->successors();
    const size_t successorCount = succs.size();
    if (successorCount < 2)
      continue;

    llvm::SparseBitVector<> unionSet = inevitability.row(succs[0]);
    llvm::SparseBitVector<> interSet = unionSet;
    for (size_t i = 1; i < successorCount; ++i) {
      const auto &row = inevitability.row(succs[i]);
      unionSet |= row;
      interSet &= row;
    }
    unionSet.intersectWithComplement(interSet);

    if (unionSet.empty())
      continue;
    auto &decisionDependents = dependents[decision];
    for (unsigned targetID : unionSet) {
      GraphNode *target = graph.getNode(targetID);
      dependencies[target].insert(decision);
      decisionDependents.insert(target);
    }
  }
  return {std::move(dependencies), std::move(dependents)};
}

} // namespace lotus::cd::detail
