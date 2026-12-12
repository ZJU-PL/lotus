//===- ControlClosure.cpp - Strong control closure ------------------------===//
//
//===----------------------------------------------------------------------===//

#include "Analysis/ControlDependence/ControlClosure.h"

#include <cassert>
#include <cstdint>
#include <utility>
#include <vector>

namespace lotus::cd::detail {
namespace {

constexpr int EMPTY = -1;
constexpr int MANY = -2;

int joinCapped(int left, int right) {
  if (left == MANY || right == MANY)
    return MANY;
  if (left == EMPTY)
    return right;
  if (right == EMPTY)
    return left;
  return left == right ? left : MANY;
}

} // namespace

NodeSet computeStrongControlClosure(Graph &graph, const NodeSet &nodes) {
  const size_t nodeCount = graph.size();
  NodeSet closure = nodes;
  if (nodeCount == 0 || closure.empty())
    return closure;

  std::vector<uint8_t> inClosure(nodeCount + 1, 0);
  for (GraphNode *node : closure)
    inClosure[node->getID()] = 1;

  std::vector<size_t> baseCounters(nodeCount + 1, 0);
  for (GraphNode *node : graph.nodes())
    baseCounters[node->getID()] = node->successors().size();

  // Reusable scratch buffers across outer iterations.
  std::vector<size_t> counters(nodeCount + 1, 0);
  std::vector<uint32_t> coloredStamp(nodeCount + 1, 0);
  std::vector<uint32_t> seenStamp(nodeCount + 1, 0);
  std::vector<uint32_t> queuedStamp(nodeCount + 1, 0);
  std::vector<int> component(nodeCount + 1, -1);
  std::vector<int> thetaCap(nodeCount + 1, EMPTY);
  std::vector<GraphNode *> worklist;
  std::vector<GraphNode *> finish;
  std::vector<std::pair<GraphNode *, size_t>> dfsStack;
  std::vector<GraphNode *> queue;
  std::vector<std::vector<unsigned>> dag;
  std::vector<int> sccLabels;
  worklist.reserve(nodeCount);
  finish.reserve(nodeCount);
  dfsStack.reserve(nodeCount);
  queue.reserve(nodeCount);

  uint32_t stamp = 0;

  while (true) {
    // 1. Compute gamma(closure) once for this outer iteration in O(V + E).
    const uint32_t curColorStamp = ++stamp;
    counters = baseCounters;
    worklist.clear();
    for (GraphNode *target : closure) {
      coloredStamp[target->getID()] = curColorStamp;
      worklist.push_back(target);
    }
    while (!worklist.empty()) {
      GraphNode *node = worklist.back();
      worklist.pop_back();
      for (GraphNode *pred : node->predecessors()) {
        const unsigned predID = pred->getID();
        size_t &counter = counters[predID];
        assert(counter > 0);
        --counter;
        if (counter == 0 && coloredStamp[predID] != curColorStamp) {
          coloredStamp[predID] = curColorStamp;
          worklist.push_back(pred);
        }
      }
    }
    auto inGamma = [&](const GraphNode *node) {
      return coloredStamp[node->getID()] != curColorStamp;
    };

    // 2. Compute capped theta(closure, v) for all v in O(V + E) via Kosaraju
    //    SCC condensation on G \ closure.
    const uint32_t curSeenStamp = ++stamp;
    finish.clear();
    for (GraphNode *root : graph.nodes()) {
      const unsigned rootID = root->getID();
      if (inClosure[rootID] || seenStamp[rootID] == curSeenStamp)
        continue;
      seenStamp[rootID] = curSeenStamp;
      dfsStack.clear();
      dfsStack.push_back({root, 0});
      while (!dfsStack.empty()) {
        GraphNode *node = dfsStack.back().first;
        size_t &nextIndex = dfsStack.back().second;
        const auto &succs = node->successors();
        while (nextIndex < succs.size() && inClosure[succs[nextIndex]->getID()])
          ++nextIndex;
        if (nextIndex == succs.size()) {
          finish.push_back(node);
          dfsStack.pop_back();
          continue;
        }
        GraphNode *succ = succs[nextIndex++];
        const unsigned succID = succ->getID();
        if (seenStamp[succID] != curSeenStamp) {
          seenStamp[succID] = curSeenStamp;
          dfsStack.push_back({succ, 0});
        }
      }
    }

    std::fill(component.begin(), component.end(), -1);
    int componentCount = 0;
    for (auto it = finish.rbegin(); it != finish.rend(); ++it) {
      GraphNode *root = *it;
      if (component[root->getID()] != -1)
        continue;
      component[root->getID()] = componentCount;
      worklist.clear();
      worklist.push_back(root);
      while (!worklist.empty()) {
        GraphNode *node = worklist.back();
        worklist.pop_back();
        for (GraphNode *pred : node->predecessors()) {
          const unsigned predID = pred->getID();
          if (inClosure[predID] || component[predID] != -1)
            continue;
          component[predID] = componentCount;
          worklist.push_back(pred);
        }
      }
      ++componentCount;
    }

    dag.assign(componentCount, {});
    sccLabels.assign(componentCount, EMPTY);
    for (GraphNode *node : graph.nodes()) {
      const unsigned nodeID = node->getID();
      if (inClosure[nodeID])
        continue;
      const int srcComp = component[nodeID];
      assert(srcComp >= 0);
      for (GraphNode *succ : node->successors()) {
        const unsigned succID = succ->getID();
        if (inClosure[succID]) {
          sccLabels[srcComp] =
              joinCapped(sccLabels[srcComp], static_cast<int>(succID));
        } else {
          const int dstComp = component[succID];
          assert(dstComp >= 0);
          if (srcComp != dstComp) {
            assert(srcComp < dstComp);
            dag[srcComp].push_back(static_cast<unsigned>(dstComp));
          }
        }
      }
    }

    // Kosaraju pass 2 produces components in topological order.
    for (int c = componentCount - 1; c >= 0; --c) {
      int label = sccLabels[c];
      for (unsigned target : dag[c])
        label = joinCapped(label, sccLabels[target]);
      sccLabels[c] = label;
    }

    for (GraphNode *node : graph.nodes()) {
      const unsigned nodeID = node->getID();
      if (inClosure[nodeID])
        thetaCap[nodeID] = static_cast<int>(nodeID);
      else
        thetaCap[nodeID] = sccLabels[component[nodeID]];
    }

    // 3. Search for the next predicate to add (same order as SetQueue).
    const uint32_t curQueueStamp = ++stamp;
    queue.clear();
    for (GraphNode *node : closure) {
      for (GraphNode *succ : node->successors()) {
        const unsigned succID = succ->getID();
        if (queuedStamp[succID] != curQueueStamp) {
          queuedStamp[succID] = curQueueStamp;
          queue.push_back(succ);
        }
      }
    }

    GraphNode *toAdd = nullptr;
    while (!queue.empty() && !toAdd) {
      GraphNode *predicate = queue.back();
      queue.pop_back();
      const unsigned predID = predicate->getID();
      const bool predQualifies =
          (thetaCap[predID] == MANY) || inGamma(predicate);
      for (GraphNode *succ : predicate->successors()) {
        const unsigned succID = succ->getID();
        if (thetaCap[succID] <= 0) // size != 1 (EMPTY or MANY)
          continue;
        if (inGamma(succ))
          continue;
        if (!predQualifies)
          continue;
        toAdd = predicate;
        break;
      }
      if (!toAdd) {
        for (GraphNode *succ : predicate->successors()) {
          const unsigned succID = succ->getID();
          if (queuedStamp[succID] != curQueueStamp) {
            queuedStamp[succID] = curQueueStamp;
            queue.push_back(succ);
          }
        }
      }
    }

    if (!toAdd || !closure.insert(toAdd).second)
      break;
    inClosure[toAdd->getID()] = 1;
  }
  return closure;
}

} // namespace lotus::cd::detail
