#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <type_traits>
#include <vector>

/**
 * Implementation of Tarjan's algorithm for finding strongly connected
 * components in linear time. Each node is assigned a strongly connected
 * component (SCC), with SCC indices starting at 0. SCC indices are assigned
 * such that, for each edge A -> B in the original graph, sccIndex[A] >=
 * sccIndex[B]. They are equal iff A and B belong to the same SCC, i.e. the
 * original graph contains a path from A to B, and from B to A.
 *
 * In addition to assigning SCCs, a partial reverse topological ordering of
 * nodes is returned. The ordering is a list of all root nodes, ordered by
 * non-descending SCC index. Within a single SCC, the ordering of nodes is
 * arbitrary.
 *
 * This function also supports graphs where nodes have been unified.
 * Within such a unification, one node is the root, while all other nodes are
 * aliases for the root. The given \p unificationRoot function should return the
 * root for any node. Only root nodes will be queried about their successors.
 * Nodes that are not roots will not be given an sccIndex, and not be included
 * in topological order.
 *
 * @tparam NodeType the integer type used to index nodes
 * @tparam UnificationRootFunctor a functor with the signature (NodeType) ->
 * NodeType
 * @tparam SuccessorFunctor a functor with the signature (NodeType) ->
 * iterable<NodeType>
 * @param numNodes the total number of nodes, including non-root nodes in
 * unifications. Nodes are indexed from 0 to numNodes-1
 * @param unificationRoot an instance of the UnificationRootFunctor
 * @param successors an instance of the SuccessorFunctor, returning outgoing
 * edges from a root node.
 * @param sccIndex output vector to be filled with the index of the SCC each
 * node ends up in. Only nodes that are roots will be given an sccIndex.
 * @param reverseTopologicalOrder output vector filled with root nodes in
 * reverse topological order. In other words, a list of all root nodes, ordered
 * with non-descending sccIndex.
 * @return the number of SCCs in the graph. One more than the largest SCC index
 */
template <typename NodeType, typename UnificationRootFunctor,
          typename SuccessorFunctor>
NodeType FindStronglyConnectedComponents(
    NodeType numNodes, UnificationRootFunctor unificationRoot,
    SuccessorFunctor &successors, std::vector<NodeType> &sccIndex,
    std::vector<NodeType> &reverseTopologicalOrder) {
  NodeType sccsFinished = 0;

  // What SCC each node ends up in
  sccIndex.resize(numNodes);
  // Partially ordered topological order
  reverseTopologicalOrder.resize(0);

  // Use the max values of the NodeType as sentinel values
  const NodeType NOT_VISITED = std::numeric_limits<NodeType>::max();
  const NodeType SCC_FINISHED = NOT_VISITED - 1;
  assert(numNodes <= SCC_FINISHED);

  // Non-recursive single-pass implementation of Tarjan's SCC in strict O(V + E)
  // time and O(V) auxiliary stack space.
  std::vector<NodeType> order(numNodes, NOT_VISITED);
  NodeType nextOrder = 0;
  // The lowest order seen through any path of edges that do not enter finished
  // SCCs
  std::vector<NodeType> lowLink(numNodes);

  // The SCC stack is only popped once an SCC is found
  std::vector<NodeType> sccStack;
  sccStack.reserve(numNodes);

  using SuccRangeRef = decltype(successors(std::declval<NodeType>()));

  if constexpr (std::is_lvalue_reference_v<SuccRangeRef>) {
    using Iter = decltype(std::begin(successors(std::declval<NodeType>())));
    struct Frame {
      NodeType node;
      Iter it;
      Iter end;
    };
    std::vector<Frame> dfsStack;
    dfsStack.reserve(numNodes);

    for (NodeType startNode = 0; startNode < numNodes; ++startNode) {
      if (unificationRoot(startNode) != startNode)
        continue;
      if (order[startNode] != NOT_VISITED)
        continue;

      order[startNode] = nextOrder;
      lowLink[startNode] = nextOrder;
      ++nextOrder;
      sccStack.push_back(startNode);
      auto &startSuccs = successors(startNode);
      dfsStack.push_back(
          Frame{startNode, std::begin(startSuccs), std::end(startSuccs)});

      while (!dfsStack.empty()) {
        auto &frame = dfsStack.back();
        const NodeType node = frame.node;
        if (frame.it != frame.end) {
          NodeType next = unificationRoot(*frame.it);
          ++frame.it;
          const NodeType nextOrd = order[next];
          if (nextOrd == NOT_VISITED) {
            order[next] = nextOrder;
            lowLink[next] = nextOrder;
            ++nextOrder;
            sccStack.push_back(next);
            auto &nextSuccs = successors(next);
            dfsStack.push_back(
                Frame{next, std::begin(nextSuccs), std::end(nextSuccs)});
          } else if (nextOrd != SCC_FINISHED) {
            if (nextOrd < lowLink[node])
              lowLink[node] = nextOrd;
          }
        } else {
          dfsStack.pop_back();
          if (lowLink[node] == order[node]) {
            const auto thisSccIndex = sccsFinished++;
            while (true) {
              const auto top = sccStack.back();
              sccStack.pop_back();
              order[top] = SCC_FINISHED;
              sccIndex[top] = thisSccIndex;
              reverseTopologicalOrder.push_back(top);
              if (top == node)
                break;
            }
          } else if (!dfsStack.empty()) {
            const NodeType parent = dfsStack.back().node;
            if (lowLink[node] < lowLink[parent])
              lowLink[parent] = lowLink[node];
          }
        }
      }
    }
  } else {
    struct Frame {
      NodeType node;
      std::size_t edgeStart;
      std::size_t edgeIdx;
      std::size_t edgeEnd;
    };
    std::vector<Frame> dfsStack;
    dfsStack.reserve(numNodes);
    std::vector<NodeType> edgeBuf;

    auto pushNode = [&](NodeType n) {
      order[n] = nextOrder;
      lowLink[n] = nextOrder;
      ++nextOrder;
      sccStack.push_back(n);
      const std::size_t start = edgeBuf.size();
      for (auto next : successors(n))
        edgeBuf.push_back(unificationRoot(next));
      dfsStack.push_back(Frame{n, start, start, edgeBuf.size()});
    };

    for (NodeType startNode = 0; startNode < numNodes; ++startNode) {
      if (unificationRoot(startNode) != startNode)
        continue;
      if (order[startNode] != NOT_VISITED)
        continue;

      pushNode(startNode);
      while (!dfsStack.empty()) {
        auto &frame = dfsStack.back();
        const NodeType node = frame.node;
        if (frame.edgeIdx != frame.edgeEnd) {
          const NodeType next = edgeBuf[frame.edgeIdx++];
          const NodeType nextOrd = order[next];
          if (nextOrd == NOT_VISITED) {
            pushNode(next);
          } else if (nextOrd != SCC_FINISHED) {
            if (nextOrd < lowLink[node])
              lowLink[node] = nextOrd;
          }
        } else {
          edgeBuf.resize(frame.edgeStart);
          dfsStack.pop_back();
          if (lowLink[node] == order[node]) {
            const auto thisSccIndex = sccsFinished++;
            while (true) {
              const auto top = sccStack.back();
              sccStack.pop_back();
              order[top] = SCC_FINISHED;
              sccIndex[top] = thisSccIndex;
              reverseTopologicalOrder.push_back(top);
              if (top == node)
                break;
            }
          } else if (!dfsStack.empty()) {
            const NodeType parent = dfsStack.back().node;
            if (lowLink[node] < lowLink[parent])
              lowLink[parent] = lowLink[node];
          }
        }
      }
    }
  }
  assert(sccStack.empty());

  return sccsFinished;
}

/**
 * Implementation of Tarjan's algorithm for finding strongly connected
 * components in linear time. This overload is for use cases where node
 * unification is not used (every node is its own root). This means every node
 * will be given an sccIndex, and all nodes will be included in the reverse
 * topological order.
 *
 * @see FindStronglyConnectedComponents for details.
 *
 * @tparam NodeType the integer type used to index nodes
 * @tparam SuccessorFunctor a functor with the signature (NodeType) ->
 * iterable<NodeType>
 * @param numNodes the number of nodes, indexed from 0 to numNodes - 1.
 * @param successors a function providing the targets of all outgoing edges from
 * a given node.
 * @param sccIndex output vector to be filled with the index of the SCC each
 * node ends up in.
 * @param reverseTopologicalOrder output vector filled with nodes in reverse
 * topological order.
 * @return the number of SCCs in the graph. One more than the largest SCC index
 */
template <typename NodeType, typename SuccessorFunctor>
NodeType FindStronglyConnectedComponents(
    NodeType numNodes, SuccessorFunctor &successors,
    std::vector<NodeType> &sccIndex,
    std::vector<NodeType> &reverseTopologicalOrder) {
  const auto identity = [](NodeType n) { return n; };

  // Because all nodes are roots, we know how long this vector needs to be
  reverseTopologicalOrder.reserve(numNodes);

  return FindStronglyConnectedComponents(numNodes, identity, successors,
                                         sccIndex, reverseTopologicalOrder);
}

