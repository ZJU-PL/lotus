//===- DOD.cpp - Decisive-order dependence algorithms --------------------===//
//
//===----------------------------------------------------------------------===//

#include "Analysis/ControlDependence/DOD.h"

#include "Analysis/ControlDependence/CompactControlDependence.h"
#include "llvm/ADT/SparseBitVector.h"

#include <algorithm>
#include <cassert>
#include <deque>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace lotus::cd::detail {
namespace {

template <typename T> class SetQueue {
public:
  void push(T value) {
    if (m_present.insert(value).second)
      m_queue.push_back(value);
  }
  bool empty() const { return m_queue.empty(); }
  T popFront() {
    T value = m_queue.front();
    m_queue.pop_front();
    return value;
  }
  T popBack() {
    T value = m_queue.back();
    m_queue.pop_back();
    return value;
  }

private:
  std::deque<T> m_queue;
  std::unordered_set<T> m_present;
};

using IDSet = llvm::SparseBitVector<>;
using AllMaxPathResult = std::map<GraphNode *, IDSet>;

AllMaxPathResult computeAllMaxPaths(Graph &graph) {
  AllMaxPathResult result;
  std::unordered_map<GraphNode *, IDSet> colors;
  std::unordered_map<GraphNode *, size_t> counters;

  for (GraphNode *target : graph.nodes()) {
    for (GraphNode *node : graph.nodes())
      counters[node] = node->successors().size();

    colors[target].set(target->getID());
    std::vector<GraphNode *> worklist{target};
    while (!worklist.empty()) {
      GraphNode *node = worklist.back();
      worklist.pop_back();
      for (GraphNode *pred : node->predecessors()) {
        size_t &counter = counters[pred];
        assert(counter > 0);
        --counter;
        if (counter == 0 && !colors[pred].test(target->getID())) {
          colors[pred].set(target->getID());
          worklist.push_back(pred);
        }
      }
    }
  }

  for (GraphNode *node : graph.nodes())
    result.emplace(node, std::move(colors[node]));
  return result;
}

bool contains(const IDSet &set, const GraphNode *node) {
  return set.test(node->getID());
}

class DODComputer {
  struct ColoredAP;

public:
  DependenceResult compute(Graph &graph, bool includeNTSCD) {
    DependenceMap dependencies;
    DependenceMap dependents;
    AllMaxPathResult allPaths = computeAllMaxPaths(graph);

    for (GraphNode *predicate : graph.predicates()) {
      // The DOD relation is defined here for binary decisions, as in dg.
      // Multi-way LLVM switches are ignored rather than asserting.
      if (predicate->successors().size() != 2)
        continue;
      computeDOD(predicate, graph, allPaths, dependencies, dependents);
      if (includeNTSCD)
        computeNTSCD(predicate, graph, allPaths, dependencies, dependents);
    }
    return {std::move(dependencies), std::move(dependents)};
  }

  void enumerate(Graph &graph,
                 const std::function<void(GraphNode *, GraphNode *,
                                          GraphNode *)> &callback) {
    AllMaxPathResult allPaths = computeAllMaxPaths(graph);
    for (GraphNode *predicate : graph.predicates()) {
      if (predicate->successors().size() != 2)
        continue;
      ColoredAP colored = createColoredAP(allPaths, graph, predicate);
      if (!colored.graph.empty())
        enumerateDOD(colored, predicate, callback);
    }
  }

  size_t preprocess(Graph &graph) {
    size_t nonemptyDecisions = 0;
    AllMaxPathResult allPaths = computeAllMaxPaths(graph);
    for (GraphNode *predicate : graph.predicates()) {
      if (predicate->successors().size() != 2)
        continue;
      ColoredAP colored = createColoredAP(allPaths, graph, predicate);
      nonemptyDecisions +=
          !colored.graph.empty() && hasDODRangeBoundaries(colored);
    }
    return nonemptyDecisions;
  }

private:
  struct ColoredAP {
    Graph graph;
    IDSet blue;
    IDSet red;
    std::unordered_map<GraphNode *, GraphNode *> originalToAP;
    std::unordered_map<GraphNode *, GraphNode *> apToOriginal;

    GraphNode *createNode(GraphNode *original) {
      GraphNode *node = &graph.createNode();
      originalToAP[original] = node;
      apToOriginal[node] = original;
      return node;
    }
    GraphNode *getNode(GraphNode *original) const {
      auto it = originalToAP.find(original);
      return it == originalToAP.end() ? nullptr : it->second;
    }
    GraphNode *getOriginal(GraphNode *node) const {
      auto it = apToOriginal.find(node);
      return it == apToOriginal.end() ? nullptr : it->second;
    }
    bool isBlue(GraphNode *node) const { return contains(blue, node); }
    bool isRed(GraphNode *node) const { return contains(red, node); }
  };

  template <typename Callback>
  static void forEachFirstReachable(const IDSet &selected, GraphNode *from,
                                    Callback callback) {
    SetQueue<GraphNode *> queue;
    for (GraphNode *succ : from->successors())
      queue.push(succ);
    while (!queue.empty()) {
      GraphNode *current = queue.popBack();
      if (contains(selected, current)) {
        callback(current);
      } else {
        for (GraphNode *succ : current->successors())
          queue.push(succ);
      }
    }
  }

  static ColoredAP createAP(const IDSet &selected, Graph &graph,
                            GraphNode *predicate) {
    ColoredAP result;
    for (GraphNode *node : graph.nodes())
      if (contains(selected, node))
        result.createNode(node);

    GraphNode *apPredicate = result.getNode(predicate);
    if (!apPredicate || result.graph.size() < 3)
      return {};

    for (GraphNode *apNode : result.graph.nodes()) {
      GraphNode *original = result.getOriginal(apNode);
      forEachFirstReachable(selected, original, [&](GraphNode *reachable) {
        GraphNode *apReachable = result.getNode(reachable);
        assert(apReachable);
        result.graph.addEdge(*apNode, *apReachable);
      });
    }
    if (apPredicate->successors().size() < 2)
      return {};
    return result;
  }

  static ColoredAP createColoredAP(const AllMaxPathResult &allPaths,
                                   Graph &graph, GraphNode *predicate) {
    auto pathIt = allPaths.find(predicate);
    if (pathIt == allPaths.end())
      return {};
    const IDSet &selected = pathIt->second;
    ColoredAP result = createAP(selected, graph, predicate);
    if (result.graph.empty() || predicate->successors().size() != 2)
      return {};

    auto colorFromSuccessor = [&](GraphNode *successor, IDSet &color,
                                  bool &overlap) {
      auto addColor = [&](GraphNode *original) {
        GraphNode *apNode = result.getNode(original);
        assert(apNode);
        if ((&color == &result.red && result.isBlue(apNode)) ||
            (&color == &result.blue && result.isRed(apNode)))
          overlap = true;
        color.set(apNode->getID());
      };
      if (contains(selected, successor))
        addColor(successor);
      else
        forEachFirstReachable(selected, successor, addColor);
    };

    bool overlap = false;
    colorFromSuccessor(predicate->successors()[0], result.blue, overlap);
    colorFromSuccessor(predicate->successors()[1], result.red, overlap);
    if (overlap || result.blue.empty() || result.red.empty())
      return {};
    return result;
  }

  static bool isSimpleAP(const ColoredAP &colored) {
    GraphNode *entry = nullptr;
    for (GraphNode *node : colored.graph.nodes()) {
      if (node->successors().size() > 1) {
        if (entry)
          return false;
        entry = node;
      } else if (node->successors().size() != 1 ||
                 node->successors().front() == node) {
        return false;
      }
    }
    if (!entry || entry->successors().empty())
      return false;

    std::set<GraphNode *> visited;
    GraphNode *start = entry->successors().front();
    GraphNode *current = start;
    do {
      if (!current || current == entry || !visited.insert(current).second ||
          current->successors().size() != 1)
        return false;
      current = current->successors().front();
    } while (current != start);
    return visited.size() == colored.graph.size() - 1;
  }

  template <typename FirstPredicate, typename SecondPredicate>
  static std::pair<GraphNode *, GraphNode *>
  findOnCycle(GraphNode *start, GraphNode *end, FirstPredicate firstPredicate,
              SecondPredicate secondPredicate) {
    GraphNode *first = nullptr;
    GraphNode *second = nullptr;
    GraphNode *node = start;
    do {
      if (firstPredicate(node))
        first = node;
      if (secondPredicate(node)) {
        second = node;
        break;
      }
      if (node->successors().size() != 1)
        return {nullptr, nullptr};
      node = node->successors().front();
    } while (node != end);
    return {first, second};
  }

  static void materializeDOD(ColoredAP &colored, GraphNode *predicate,
                             DependenceMap &dependencies,
                             DependenceMap &dependents) {
    if (!isSimpleAP(colored))
      return;

    GraphNode *blue1 = colored.graph.getNode(*colored.blue.begin());
    auto isBlue = [&](GraphNode *node) { return colored.isBlue(node); };
    auto isRed = [&](GraphNode *node) { return colored.isRed(node); };

    GraphNode *blue2 = nullptr;
    GraphNode *red1 = nullptr;
    std::tie(blue2, red1) = findOnCycle(blue1, blue1, isBlue, isRed);
    if (!blue2 || !red1)
      return;

    GraphNode *red2 = nullptr;
    GraphNode *blue3 = nullptr;
    std::tie(red2, blue3) = findOnCycle(red1, blue1, isRed, isBlue);
    if (!red2)
      return;
    if (blue3) {
      if (findOnCycle(blue3, blue1, isRed, isRed).first)
        return;
    } else {
      blue3 = blue1;
    }

    auto addRange = [&](GraphNode *begin, GraphNode *endColor) {
      GraphNode *current = begin;
      do {
        GraphNode *original = colored.getOriginal(current);
        assert(original);
        dependencies[original].insert(predicate);
        dependents[predicate].insert(original);
        current = current->successors().front();
      } while (current != endColor);
    };
    addRange(blue2, red1);
    addRange(red2, blue3);
  }

  static bool hasDODRangeBoundaries(ColoredAP &colored) {
    if (!isSimpleAP(colored))
      return false;
    GraphNode *blue1 = colored.graph.getNode(*colored.blue.begin());
    auto isBlue = [&](GraphNode *node) { return colored.isBlue(node); };
    auto isRed = [&](GraphNode *node) { return colored.isRed(node); };
    GraphNode *blue2 = nullptr;
    GraphNode *red1 = nullptr;
    std::tie(blue2, red1) = findOnCycle(blue1, blue1, isBlue, isRed);
    if (!blue2 || !red1)
      return false;
    GraphNode *red2 = nullptr;
    GraphNode *blue3 = nullptr;
    std::tie(red2, blue3) = findOnCycle(red1, blue1, isRed, isBlue);
    if (!red2)
      return false;
    if (blue3 && findOnCycle(blue3, blue1, isRed, isRed).first)
      return false;
    return true;
  }

  static void enumerateDOD(ColoredAP &colored, GraphNode *predicate,
                           const std::function<void(GraphNode *, GraphNode *,
                                                    GraphNode *)> &callback) {
    if (!isSimpleAP(colored))
      return;

    GraphNode *blue1 = colored.graph.getNode(*colored.blue.begin());
    auto isBlue = [&](GraphNode *node) { return colored.isBlue(node); };
    auto isRed = [&](GraphNode *node) { return colored.isRed(node); };
    GraphNode *blue2 = nullptr;
    GraphNode *red1 = nullptr;
    std::tie(blue2, red1) = findOnCycle(blue1, blue1, isBlue, isRed);
    if (!blue2 || !red1)
      return;
    GraphNode *red2 = nullptr;
    GraphNode *blue3 = nullptr;
    std::tie(red2, blue3) = findOnCycle(red1, blue1, isRed, isBlue);
    if (!red2)
      return;
    if (blue3) {
      if (findOnCycle(blue3, blue1, isRed, isRed).first)
        return;
    } else {
      blue3 = blue1;
    }

    GraphNode *left = blue2;
    do {
      GraphNode *originalLeft = colored.getOriginal(left);
      assert(originalLeft);
      GraphNode *right = red2;
      do {
        GraphNode *originalRight = colored.getOriginal(right);
        assert(originalRight);
        callback(predicate, originalLeft, originalRight);
        right = right->successors().front();
      } while (right != blue3);
      left = left->successors().front();
    } while (left != red1);
  }

  static void computeDOD(GraphNode *predicate, Graph &graph,
                         const AllMaxPathResult &allPaths,
                         DependenceMap &dependencies,
                         DependenceMap &dependents) {
    ColoredAP colored = createColoredAP(allPaths, graph, predicate);
    if (!colored.graph.empty())
      materializeDOD(colored, predicate, dependencies, dependents);
  }

  static void computeNTSCD(GraphNode *predicate, Graph &graph,
                           const AllMaxPathResult &allPaths,
                           DependenceMap &dependencies,
                           DependenceMap &dependents) {
    GraphNode *first = predicate->successors()[0];
    GraphNode *second = predicate->successors()[1];
    auto firstIt = allPaths.find(first);
    auto secondIt = allPaths.find(second);
    if (firstIt == allPaths.end() || secondIt == allPaths.end())
      return;
    for (GraphNode *node : graph.nodes()) {
      if (contains(firstIt->second, node) != contains(secondIt->second, node)) {
        dependencies[node].insert(predicate);
        dependents[predicate].insert(node);
      }
    }
  }
};

} // namespace
DependenceResult computeDOD(Graph &graph) {
  return DODComputer().compute(graph, false);
}

DependenceResult computeDODNTSCD(Graph &graph) {
  return DODComputer().compute(graph, true);
}

size_t preprocessBaselineDOD(Graph &graph) {
  return DODComputer().preprocess(graph);
}

void forEachBaselineDODPair(Graph &graph,
                            const std::function<void(GraphNode *, GraphNode *,
                                                     GraphNode *)> &callback) {
  DODComputer().enumerate(graph, callback);
}

DependenceResult computeDODRanganath(Graph &graph) {
  DependenceMap dependencies;
  DependenceMap dependents;
  const size_t nodeCount = graph.size();
  if (nodeCount == 0 || graph.predicates().empty())
    return {std::move(dependencies), std::move(dependents)};

  // onAllPaths(a, b) is exact inevitability of b from a. Precompute once in
  // O(V * (V + E)) and collect unordered mutually inevitable pairs {a, b}.
  const Inevitability inev = computeInevitability(graph);
  std::vector<std::pair<GraphNode *, GraphNode *>> mutualPairs;
  for (GraphNode *first : graph.nodes()) {
    const unsigned firstID = first->getID();
    for (unsigned secondID : inev.row(first)) {
      if (secondID <= firstID)
        continue;
      GraphNode *second = graph.getNode(secondID);
      if (inev.contains(second, first))
        mutualPairs.emplace_back(first, second);
    }
  }
  if (mutualPairs.empty())
    return {std::move(dependencies), std::move(dependents)};

  enum class Color : uint8_t { Uncolored, White, Black };
  std::vector<Color> colors(nodeCount + 1, Color::Uncolored);
  std::vector<uint32_t> visitedStamp(nodeCount + 1, 0);
  uint32_t stamp = 0;

  auto hasDependence = [&](GraphNode *predicate, GraphNode *white,
                           GraphNode *black) {
    const uint32_t curStamp = ++stamp;
    visitedStamp[white->getID()] = curStamp;
    colors[white->getID()] = Color::White;
    visitedStamp[black->getID()] = curStamp;
    colors[black->getID()] = Color::Black;

    auto colorDAG = [&](auto &self, GraphNode *node) -> void {
      const unsigned id = node->getID();
      if (visitedStamp[id] == curStamp)
        return;
      visitedStamp[id] = curStamp;
      colors[id] = Color::Uncolored;
      const auto &succs = node->successors();
      if (succs.empty())
        return;
      for (GraphNode *successor : succs)
        self(self, successor);
      Color color = colors[succs.front()->getID()];
      for (size_t i = 1; i < succs.size(); ++i) {
        if (colors[succs[i]->getID()] != color) {
          color = Color::Uncolored;
          break;
        }
      }
      colors[id] = color;
    };
    colorDAG(colorDAG, predicate);

    bool whiteChild = false;
    bool blackChild = false;
    for (GraphNode *succ : predicate->successors()) {
      const unsigned succID = succ->getID();
      if (visitedStamp[succID] != curStamp)
        continue;
      whiteChild |= colors[succID] == Color::White;
      blackChild |= colors[succID] == Color::Black;
    }
    return whiteChild && blackChild;
  };

  for (GraphNode *predicate : graph.predicates()) {
    for (const auto &[first, second] : mutualPairs) {
      if (hasDependence(predicate, second, first)) {
        dependencies[first].insert(predicate);
        dependencies[second].insert(predicate);
        dependents[predicate].insert(first);
        dependents[predicate].insert(second);
      }
    }
  }
  return {std::move(dependencies), std::move(dependents)};
}

} // namespace lotus::cd::detail
