#pragma once

#include "Dataflow/VASCO/Core/DirectedGraph.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <set>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vasco {

namespace detail {

template <typename T, typename = void>
struct IsStdHashable : std::false_type {};

template <typename T>
struct IsStdHashable<
    T, std::void_t<decltype(std::declval<const std::hash<T> &>()(
           std::declval<const T &>()))>> : std::true_type {};

template <typename N>
using VisitedSet =
    std::conditional_t<IsStdHashable<N>::value, std::unordered_set<N>,
                       std::set<N>>;

template <typename N>
void iterativeDfsPseudoTopological(const DirectedGraph<N> &Graph,
                                   const N &StartNode, bool Reverse,
                                   VisitedSet<N> &Visited,
                                   std::vector<N> &PostOrder) {
  if (!Visited.insert(StartNode).second) {
    return;
  }

  struct Frame {
    N Node;
    std::vector<N> NextNodes;
    std::size_t NextIndex = 0;
  };

  std::vector<Frame> Stack;
  Stack.push_back(Frame{
      StartNode, Reverse ? Graph.predsOf(StartNode) : Graph.succsOf(StartNode),
      0});

  while (!Stack.empty()) {
    auto &Top = Stack.back();
    if (Top.NextIndex < Top.NextNodes.size()) {
      const N Next = Top.NextNodes[Top.NextIndex++];
      if (Visited.insert(Next).second) {
        auto NextAdj = Reverse ? Graph.predsOf(Next) : Graph.succsOf(Next);
        Stack.push_back(Frame{Next, std::move(NextAdj), 0});
      }
    } else {
      PostOrder.push_back(std::move(Top.Node));
      Stack.pop_back();
    }
  }
}

} // namespace detail

template <typename N>
std::vector<N> computePseudoTopologicalOrder(const DirectedGraph<N> &Graph,
                                             bool Reverse) {
  detail::VisitedSet<N> Visited;
  std::vector<N> PostOrder;
  const std::size_t ExpectedSize = Graph.size();
  PostOrder.reserve(ExpectedSize);
  if constexpr (detail::IsStdHashable<N>::value) {
    Visited.reserve(ExpectedSize);
  }

  const auto Seeds = Reverse ? Graph.tails() : Graph.heads();
  for (const auto &Seed : Seeds) {
    detail::iterativeDfsPseudoTopological(Graph, Seed, Reverse, Visited,
                                          PostOrder);
  }

  for (const auto &Node : Graph.nodes()) {
    detail::iterativeDfsPseudoTopological(Graph, Node, Reverse, Visited,
                                          PostOrder);
  }

  std::reverse(PostOrder.begin(), PostOrder.end());
  return PostOrder;
}

} // namespace vasco
