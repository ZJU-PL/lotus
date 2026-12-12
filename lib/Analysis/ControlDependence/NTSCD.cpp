//===- NTSCD.cpp - Non-termination-sensitive control dependence ----------===//
//
//===----------------------------------------------------------------------===//

#include "Analysis/ControlDependence/NTSCD.h"

#include "llvm/ADT/SmallBitVector.h"

#include <cassert>
#include <cstdint>
#include <deque>
#include <vector>

namespace lotus::cd::detail {

DependenceResult computeNTSCD2(Graph &graph) {
  DependenceMap dependencies;
  DependenceMap dependents;
  const size_t nodeCount = graph.size();
  if (nodeCount == 0)
    return {std::move(dependencies), std::move(dependents)};

  std::vector<size_t> baseCounters(nodeCount + 1, 0);
  std::vector<uint8_t> isPredicate(nodeCount + 1, 0);
  for (GraphNode *node : graph.nodes()) {
    const unsigned id = node->getID();
    baseCounters[id] = node->successors().size();
    isPredicate[id] = baseCounters[id] > 1 ? 1 : 0;
  }

  std::vector<uint32_t> coloredStamp(nodeCount + 1, 0);
  std::vector<size_t> counters(nodeCount + 1, 0);
  std::vector<GraphNode *> worklist;
  std::vector<GraphNode *> touchedPredicates;
  worklist.reserve(nodeCount);
  touchedPredicates.reserve(graph.predicates().size());
  uint32_t stamp = 0;

  for (GraphNode *target : graph.nodes()) {
    const uint32_t curStamp = ++stamp;
    counters = baseCounters;
    worklist.clear();
    touchedPredicates.clear();

    coloredStamp[target->getID()] = curStamp;
    worklist.push_back(target);
    while (!worklist.empty()) {
      GraphNode *node = worklist.back();
      worklist.pop_back();
      for (GraphNode *pred : node->predecessors()) {
        const unsigned predID = pred->getID();
        size_t &counter = counters[predID];
        assert(counter > 0);
        if (counter == baseCounters[predID] && isPredicate[predID])
          touchedPredicates.push_back(pred);
        --counter;
        if (counter == 0 && coloredStamp[predID] != curStamp) {
          coloredStamp[predID] = curStamp;
          worklist.push_back(pred);
        }
      }
    }

    // Because Graph deduplicates edges and each colored node is pushed once,
    // baseCounters[p] - counters[p] equals the exact count of colored
    // successors of p.
    for (GraphNode *predicate : touchedPredicates) {
      const unsigned predID = predicate->getID();
      if (counters[predID] > 0 && counters[predID] < baseCounters[predID]) {
        dependencies[target].insert(predicate);
        dependents[predicate].insert(target);
      }
    }
  }
  return {std::move(dependencies), std::move(dependents)};
}

DependenceResult computeNTSCD(Graph &graph) { return computeNTSCD2(graph); }

DependenceResult computeNTSCDRanganath(Graph &graph, bool fixed) {
  const size_t nodeCount = graph.size();
  const auto &predicates = graph.predicates();
  const size_t predCount = predicates.size();
  DependenceMap dependencies;
  DependenceMap dependents;
  if (nodeCount == 0 || predCount == 0)
    return {std::move(dependencies), std::move(dependents)};

  std::vector<int> predIndexOf(nodeCount + 1, -1);
  std::vector<size_t> predDegree(predCount, 0);
  for (size_t i = 0; i < predCount; ++i) {
    predIndexOf[predicates[i]->getID()] = static_cast<int>(i);
    predDegree[i] = predicates[i]->successors().size();
  }

  // symbols[nodeID * predCount + predIdx] is a bitset over predicate's
  // successor indices [0, predDegree[predIdx]).
  std::vector<llvm::SmallBitVector> symbols((nodeCount + 1) * predCount);
  auto getSym = [&](unsigned nodeID, size_t predIdx) -> llvm::SmallBitVector & {
    return symbols[static_cast<size_t>(nodeID) * predCount + predIdx];
  };

  std::deque<GraphNode *> workbag;
  std::vector<uint8_t> inWorkbag(nodeCount + 1, 0);
  auto pushWorkbag = [&](GraphNode *node) {
    const unsigned id = node->getID();
    if (!inWorkbag[id]) {
      inWorkbag[id] = 1;
      workbag.push_back(node);
    }
  };

  auto mergeBits = [&](unsigned dstID, unsigned srcID, size_t predIdx,
                       GraphNode *dstNode) -> bool {
    const auto &srcBits = getSym(srcID, predIdx);
    if (srcBits.empty())
      return false;
    auto &dstBits = getSym(dstID, predIdx);
    if (dstBits.empty()) {
      dstBits = srcBits;
      pushWorkbag(dstNode);
      return true;
    }
    const size_t before = dstBits.count();
    dstBits |= srcBits;
    if (dstBits.count() != before) {
      pushWorkbag(dstNode);
      return true;
    }
    return false;
  };

  auto processNode = [&](GraphNode *node) {
    bool changed = false;
    const unsigned nodeID = node->getID();
    if (node->successors().size() == 1 && node->successors().front() != node) {
      GraphNode *successor = node->successors().front();
      const unsigned succID = successor->getID();
      for (size_t pIdx = 0; pIdx < predCount; ++pIdx) {
        if (mergeBits(succID, nodeID, pIdx, successor))
          changed = true;
      }
    } else if (node->successors().size() > 1) {
      const size_t nodePredIdx = static_cast<size_t>(predIndexOf[nodeID]);
      const size_t fullDeg = predDegree[nodePredIdx];
      for (GraphNode *candidate : graph.nodes()) {
        const unsigned candID = candidate->getID();
        const auto &candNodeBits = getSym(candID, nodePredIdx);
        if (candNodeBits.count() != fullDeg)
          continue;
        for (size_t pIdx = 0; pIdx < predCount; ++pIdx) {
          if (pIdx == nodePredIdx)
            continue;
          if (mergeBits(candID, nodeID, pIdx, candidate))
            changed = true;
        }
      }
    }
    return changed;
  };

  for (size_t pIdx = 0; pIdx < predCount; ++pIdx) {
    GraphNode *predicate = predicates[pIdx];
    const auto &succs = predicate->successors();
    for (size_t sIdx = 0; sIdx < succs.size(); ++sIdx) {
      GraphNode *succ = succs[sIdx];
      auto &bits = getSym(succ->getID(), pIdx);
      if (bits.empty())
        bits.resize(static_cast<unsigned>(succs.size()));
      bits.set(static_cast<unsigned>(sIdx));
      pushWorkbag(succ);
    }
  }

  if (fixed) {
    bool changed;
    do {
      changed = false;
      for (GraphNode *node : graph.nodes())
        changed |= processNode(node);
    } while (changed);
  } else {
    while (!workbag.empty()) {
      GraphNode *node = workbag.front();
      workbag.pop_front();
      processNode(node);
    }
  }

  for (GraphNode *node : graph.nodes()) {
    const unsigned nodeID = node->getID();
    for (size_t pIdx = 0; pIdx < predCount; ++pIdx) {
      const size_t count = getSym(nodeID, pIdx).count();
      if (count > 0 && count < predDegree[pIdx]) {
        GraphNode *predicate = predicates[pIdx];
        dependencies[node].insert(predicate);
        dependents[predicate].insert(node);
      }
    }
  }
  return {std::move(dependencies), std::move(dependents)};
}

} // namespace lotus::cd::detail
