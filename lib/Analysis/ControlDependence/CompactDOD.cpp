//===- CompactDOD.cpp - SCC-based canonical DOD bicliques ----------------===//

#include "Analysis/ControlDependence/CompactControlDependence.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <optional>
#include <utility>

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

struct CompactDODScratch {
  explicit CompactDODScratch(size_t nodeCount)
      : inSetStamp(nodeCount + 1, 0), seenStamp(nodeCount + 1, 0),
        cycleSeenStamp(nodeCount + 1, 0), component(nodeCount + 1, -1),
        successorByID(nodeCount + 1, EMPTY) {
    finish.reserve(nodeCount);
    worklist.reserve(nodeCount);
    dfsStack.reserve(nodeCount);
  }

  bool inSet(unsigned id) const { return inSetStamp[id] == curInSetStamp; }

  std::vector<uint32_t> inSetStamp;
  std::vector<uint32_t> seenStamp;
  std::vector<uint32_t> cycleSeenStamp;
  std::vector<int> component;
  std::vector<int> successorByID;
  std::vector<GraphNode *> finish;
  std::vector<GraphNode *> worklist;
  std::vector<std::pair<GraphNode *, size_t>> dfsStack;
  std::vector<std::vector<unsigned>> dag;
  std::vector<int> labels;
  uint32_t curInSetStamp = 0;
  uint32_t curSeenStamp = 0;
  uint32_t curCycleStamp = 0;
};

llvm::SparseBitVector<> firstHits(GraphNode *start,
                                  CompactDODScratch &scratch) {
  llvm::SparseBitVector<> hits;
  if (scratch.inSet(start->getID())) {
    hits.set(start->getID());
    return hits;
  }

  const uint32_t seenStamp = ++scratch.curSeenStamp;
  scratch.worklist.clear();
  scratch.worklist.push_back(start);
  scratch.seenStamp[start->getID()] = seenStamp;
  while (!scratch.worklist.empty()) {
    GraphNode *current = scratch.worklist.back();
    scratch.worklist.pop_back();
    for (GraphNode *successor : current->successors()) {
      const unsigned succID = successor->getID();
      if (scratch.inSet(succID)) {
        hits.set(succID);
      } else if (scratch.seenStamp[succID] != seenStamp) {
        scratch.seenStamp[succID] = seenStamp;
        scratch.worklist.push_back(successor);
      }
    }
  }
  return hits;
}

void computeOutsideSCCs(Graph &graph, CompactDODScratch &scratch,
                        bool exactSets) {
  const uint32_t seenStamp = ++scratch.curSeenStamp;
  scratch.finish.clear();

  // Iterative first Kosaraju pass on G[V-S].
  for (GraphNode *root : graph.nodes()) {
    const unsigned rootID = root->getID();
    if (scratch.inSet(rootID) || scratch.seenStamp[rootID] == seenStamp)
      continue;
    scratch.seenStamp[rootID] = seenStamp;
    scratch.dfsStack.clear();
    scratch.dfsStack.push_back({root, 0});
    while (!scratch.dfsStack.empty()) {
      GraphNode *node = scratch.dfsStack.back().first;
      size_t &nextIndex = scratch.dfsStack.back().second;
      const auto &successors = node->successors();
      while (nextIndex < successors.size() &&
             scratch.inSet(successors[nextIndex]->getID()))
        ++nextIndex;
      if (nextIndex == successors.size()) {
        scratch.finish.push_back(node);
        scratch.dfsStack.pop_back();
        continue;
      }
      GraphNode *successor = successors[nextIndex++];
      const unsigned succID = successor->getID();
      if (scratch.seenStamp[succID] != seenStamp) {
        scratch.seenStamp[succID] = seenStamp;
        scratch.dfsStack.push_back({successor, 0});
      }
    }
  }

  std::fill(scratch.component.begin(), scratch.component.end(), -1);
  int componentCount = 0;
  for (auto it = scratch.finish.rbegin(); it != scratch.finish.rend(); ++it) {
    GraphNode *root = *it;
    if (scratch.component[root->getID()] != -1)
      continue;
    scratch.component[root->getID()] = componentCount;
    scratch.worklist.clear();
    scratch.worklist.push_back(root);
    while (!scratch.worklist.empty()) {
      GraphNode *node = scratch.worklist.back();
      scratch.worklist.pop_back();
      for (GraphNode *predecessor : node->predecessors()) {
        const unsigned predID = predecessor->getID();
        if (scratch.inSet(predID) || scratch.component[predID] != -1)
          continue;
        scratch.component[predID] = componentCount;
        scratch.worklist.push_back(predecessor);
      }
    }
    ++componentCount;
  }

  scratch.dag.assign(componentCount, {});
  scratch.labels.assign(componentCount, EMPTY);
  std::vector<llvm::SparseBitVector<>> exactLabels;
  if (exactSets)
    exactLabels.resize(componentCount);
  for (GraphNode *node : graph.nodes()) {
    const unsigned nodeID = node->getID();
    if (scratch.inSet(nodeID))
      continue;
    const int sourceComponent = scratch.component[nodeID];
    assert(sourceComponent >= 0);
    for (GraphNode *successor : node->successors()) {
      const unsigned succID = successor->getID();
      if (scratch.inSet(succID)) {
        if (exactSets)
          exactLabels[sourceComponent].set(succID);
        else
          scratch.labels[sourceComponent] = joinCapped(
              scratch.labels[sourceComponent], static_cast<int>(succID));
      } else {
        const int targetComponent = scratch.component[succID];
        assert(targetComponent >= 0);
        if (sourceComponent != targetComponent) {
          assert(sourceComponent < targetComponent &&
                 "Kosaraju condensation edges must go forward in ID order");
          scratch.dag[sourceComponent].push_back(
              static_cast<unsigned>(targetComponent));
        }
      }
    }
  }

  // Kosaraju pass 2 assigns component IDs in topological order, so iterating
  // downward is reverse topological order with no Kahn's sort needed.
  for (int componentID = componentCount - 1; componentID >= 0; --componentID) {
    for (unsigned target : scratch.dag[componentID]) {
      if (exactSets)
        exactLabels[componentID] |= exactLabels[target];
      else
        scratch.labels[componentID] =
            joinCapped(scratch.labels[componentID], scratch.labels[target]);
    }
  }
  if (exactSets) {
    for (int componentID = 0; componentID < componentCount; ++componentID) {
      if (exactLabels[componentID].empty())
        scratch.labels[componentID] = EMPTY;
      else if (exactLabels[componentID].count() == 1)
        scratch.labels[componentID] = *exactLabels[componentID].begin();
      else
        scratch.labels[componentID] = MANY;
    }
  }
}

llvm::SparseBitVector<> cyclicInterval(llvm::ArrayRef<GraphNode *> cycle,
                                       size_t begin, size_t end) {
  llvm::SparseBitVector<> result;
  for (size_t index = begin; index != end; index = (index + 1) % cycle.size())
    result.set(cycle[index]->getID());
  return result;
}

std::optional<DODBiclique>
computeBicliqueFor(Graph &graph, GraphNode *decision,
                   const Inevitability &inevitability, bool exactSets,
                   CompactDODScratch &scratch) {
  if (decision->successors().size() != 2)
    return std::nullopt;
  const auto &set = inevitability.row(decision);
  if (!set.test(decision->getID()))
    return std::nullopt;

  const uint32_t inSetStamp = ++scratch.curInSetStamp;
  size_t setSize = 0;
  int firstCycleID = EMPTY;
  const unsigned decisionID = decision->getID();
  for (unsigned id : set) {
    scratch.inSetStamp[id] = inSetStamp;
    ++setSize;
    if (firstCycleID == EMPTY && id != decisionID)
      firstCycleID = static_cast<int>(id);
  }
  if (firstCycleID <= 0)
    return std::nullopt;

  GraphNode *firstSuccessor = decision->successors()[0];
  GraphNode *secondSuccessor = decision->successors()[1];
  llvm::SparseBitVector<> firstEntries = firstHits(firstSuccessor, scratch);
  llvm::SparseBitVector<> secondEntries = firstHits(secondSuccessor, scratch);
  llvm::SparseBitVector<> allEntries = firstEntries;
  allEntries |= secondEntries;
  if (allEntries.count() <= 1 || firstEntries.intersects(secondEntries) ||
      allEntries.test(decisionID))
    return std::nullopt;

  computeOutsideSCCs(graph, scratch, exactSets);
  for (unsigned id : set) {
    if (id == decisionID)
      continue;
    GraphNode *node = graph.getNode(id);
    int projectionSuccessor = EMPTY;
    for (GraphNode *successor : node->successors()) {
      const unsigned succID = successor->getID();
      int value = static_cast<int>(succID);
      if (!scratch.inSet(succID)) {
        const int component = scratch.component[succID];
        if (component < 0)
          return std::nullopt;
        value = scratch.labels[component];
      }
      projectionSuccessor = joinCapped(projectionSuccessor, value);
    }
    if (projectionSuccessor <= 0 ||
        projectionSuccessor == static_cast<int>(decisionID))
      return std::nullopt;
    scratch.successorByID[id] = projectionSuccessor;
  }

  std::vector<GraphNode *> cycle;
  cycle.reserve(setSize > 0 ? setSize - 1 : 0);
  const uint32_t cycleStamp = ++scratch.curCycleStamp;
  int currentID = firstCycleID;
  while (currentID > 0 && scratch.cycleSeenStamp[currentID] != cycleStamp) {
    if (currentID >= static_cast<int>(scratch.successorByID.size()) ||
        !scratch.inSet(static_cast<unsigned>(currentID)) ||
        scratch.successorByID[currentID] <= 0)
      return std::nullopt;
    scratch.cycleSeenStamp[currentID] = cycleStamp;
    cycle.push_back(graph.getNode(currentID));
    currentID = scratch.successorByID[currentID];
  }
  if (currentID != firstCycleID || cycle.size() + 1 != setSize)
    return std::nullopt;

  struct MarkedEntry {
    size_t index;
    unsigned label;
  };
  std::vector<MarkedEntry> marked;
  for (size_t index = 0; index < cycle.size(); ++index) {
    const unsigned id = cycle[index]->getID();
    if (firstEntries.test(id))
      marked.push_back({index, 1});
    else if (secondEntries.test(id))
      marked.push_back({index, 2});
  }
  if (marked.empty())
    return std::nullopt;

  struct Transition {
    MarkedEntry from;
    MarkedEntry to;
  };
  std::vector<Transition> transitions;
  for (size_t index = 0; index < marked.size(); ++index) {
    const MarkedEntry &current = marked[index];
    const MarkedEntry &next = marked[(index + 1) % marked.size()];
    if (current.label != next.label)
      transitions.push_back({current, next});
  }
  if (transitions.size() != 2)
    return std::nullopt;

  std::optional<size_t> alpha;
  std::optional<size_t> beta;
  std::optional<size_t> gamma;
  std::optional<size_t> delta;
  for (const Transition &transition : transitions) {
    if (transition.from.label == 1 && transition.to.label == 2) {
      alpha = transition.from.index;
      beta = transition.to.index;
    } else if (transition.from.label == 2 && transition.to.label == 1) {
      gamma = transition.from.index;
      delta = transition.to.index;
    }
  }
  if (!alpha || !beta || !gamma || !delta)
    return std::nullopt;

  llvm::SparseBitVector<> left = cyclicInterval(cycle, *alpha, *beta);
  llvm::SparseBitVector<> right = cyclicInterval(cycle, *gamma, *delta);
  if (left.empty() || right.empty() || left.intersects(right))
    return std::nullopt;

  return DODBiclique{
      decision,         std::move(left),         std::move(right),
      std::move(cycle), std::move(firstEntries), std::move(secondEntries)};
}

} // namespace

bool DODBiclique::contains(const GraphNode *first,
                           const GraphNode *second) const {
  if (!first || !second || first == second)
    return false;
  return (left.test(first->getID()) && right.test(second->getID())) ||
         (right.test(first->getID()) && left.test(second->getID()));
}

size_t DODBiclique::pairCount() const {
  return static_cast<size_t>(left.count()) * right.count();
}

DODBicliqueMap computeCompactDODImpl(Graph &graph,
                                     const Inevitability &inevitability,
                                     bool exactSets) {
  assert(inevitability.size() == graph.size());
  DODBicliqueMap result;
  CompactDODScratch scratch(graph.size());
  for (GraphNode *decision : graph.predicates()) {
    if (decision->successors().size() != 2)
      continue;
    std::optional<DODBiclique> biclique =
        computeBicliqueFor(graph, decision, inevitability, exactSets, scratch);
    if (biclique)
      result.emplace(decision, std::move(*biclique));
  }
  return result;
}

DODBicliqueMap computeCompactDOD(Graph &graph,
                                 const Inevitability &inevitability) {
  return computeCompactDODImpl(graph, inevitability, false);
}

DODBicliqueMap computeCompactDODExactSets(Graph &graph,
                                          const Inevitability &inevitability) {
  return computeCompactDODImpl(graph, inevitability, true);
}

DependenceResult
materializeCompactDODDependencies(Graph &graph,
                                  const DODBicliqueMap &bicliques) {
  DependenceMap dependencies;
  DependenceMap dependents;
  for (const auto &entry : bicliques) {
    GraphNode *decision = entry.first;
    llvm::SparseBitVector<> endpoints = entry.second.left;
    endpoints |= entry.second.right;
    for (unsigned id : endpoints) {
      GraphNode *dependent = graph.getNode(id);
      dependencies[dependent].insert(decision);
      dependents[decision].insert(dependent);
    }
  }
  return {std::move(dependencies), std::move(dependents)};
}

void forEachDODPair(const Graph &graph, const DODBicliqueMap &bicliques,
                    const std::function<void(GraphNode *, GraphNode *,
                                             GraphNode *)> &callback) {
  for (const auto &entry : bicliques) {
    for (unsigned leftID : entry.second.left) {
      for (unsigned rightID : entry.second.right) {
        GraphNode *left = const_cast<GraphNode *>(graph.getNode(leftID));
        GraphNode *right = const_cast<GraphNode *>(graph.getNode(rightID));
        if (left->getID() > right->getID())
          std::swap(left, right);
        callback(entry.first, left, right);
      }
    }
  }
}

} // namespace lotus::cd::detail
