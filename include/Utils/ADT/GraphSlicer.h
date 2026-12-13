/**
 * Generic graph slice and prune utilities (borrowed from WALA's GraphSlicer).
 *
 * - slice_backward: nodes backward-reachable from roots (following predecessor
 * edges).
 * - slice_forward: nodes forward-reachable from roots (following successor
 * edges).
 * - prune_nodes: subset of nodes satisfying a predicate (e.g. for subgraph
 * views).
 */

#pragma once

#include <iterator>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lotus {

/**
 * Backward slice: from \p roots, follow \p get_predecessors until fixpoint.
 * \p get_predecessors(n) must return an iterable of nodes (e.g.
 * std::vector<Node>).
 */
template <typename Node, typename GetPred>
std::unordered_set<Node> slice_backward(const std::vector<Node> &roots,
                                        GetPred get_predecessors) {
  std::unordered_set<Node> result;
  if (roots.empty())
    return result;
  result.reserve(roots.size() * 2);
  std::vector<Node> worklist;
  worklist.reserve(roots.size());
  for (const Node &n : roots) {
    if (result.insert(n).second)
      worklist.push_back(n);
  }
  while (!worklist.empty()) {
    Node n = std::move(worklist.back());
    worklist.pop_back();
    for (const auto &pred : get_predecessors(n)) {
      if (result.insert(pred).second)
        worklist.push_back(pred);
    }
  }
  return result;
}

/**
 * Backward slice from a single root.
 */
template <typename Node, typename GetPred>
std::unordered_set<Node> slice_backward(Node root, GetPred get_predecessors) {
  std::unordered_set<Node> result;
  result.reserve(16);
  std::vector<Node> worklist;
  worklist.reserve(16);
  result.insert(root);
  worklist.push_back(std::move(root));
  while (!worklist.empty()) {
    Node n = std::move(worklist.back());
    worklist.pop_back();
    for (const auto &pred : get_predecessors(n)) {
      if (result.insert(pred).second)
        worklist.push_back(pred);
    }
  }
  return result;
}

/**
 * Forward slice: from \p roots, follow \p get_successors until fixpoint.
 */
template <typename Node, typename GetSucc>
std::unordered_set<Node> slice_forward(const std::vector<Node> &roots,
                                       GetSucc get_successors) {
  std::unordered_set<Node> result;
  if (roots.empty())
    return result;
  result.reserve(roots.size() * 2);
  std::vector<Node> worklist;
  worklist.reserve(roots.size());
  for (const Node &n : roots) {
    if (result.insert(n).second)
      worklist.push_back(n);
  }
  while (!worklist.empty()) {
    Node n = std::move(worklist.back());
    worklist.pop_back();
    for (const auto &succ : get_successors(n)) {
      if (result.insert(succ).second)
        worklist.push_back(succ);
    }
  }
  return result;
}

/**
 * Forward slice from a single root.
 */
template <typename Node, typename GetSucc>
std::unordered_set<Node> slice_forward(Node root, GetSucc get_successors) {
  std::unordered_set<Node> result;
  result.reserve(16);
  std::vector<Node> worklist;
  worklist.reserve(16);
  result.insert(root);
  worklist.push_back(std::move(root));
  while (!worklist.empty()) {
    Node n = std::move(worklist.back());
    worklist.pop_back();
    for (const auto &succ : get_successors(n)) {
      if (result.insert(succ).second)
        worklist.push_back(succ);
    }
  }
  return result;
}

/**
 * Prune: return the set of nodes in \p nodes that satisfy \p pred.
 * Use with slice results to restrict to a subgraph (e.g. only certain kinds of
 * nodes).
 */
template <typename Node, typename Predicate>
std::unordered_set<Node> prune_nodes(const std::unordered_set<Node> &nodes,
                                     Predicate pred) {
  std::unordered_set<Node> result;
  result.reserve(nodes.size());
  for (const Node &n : nodes) {
    if (pred(n))
      result.insert(n);
  }
  return result;
}

/**
 * Prune (iterator version): return nodes from \p begin..\p end that satisfy \p
 * pred.
 */
template <typename Iterator, typename Node, typename Predicate>
std::unordered_set<Node> prune_nodes(Iterator begin, Iterator end,
                                     Predicate pred) {
  std::unordered_set<Node> result;
  if constexpr (std::is_base_of_v<
                    std::random_access_iterator_tag,
                    typename std::iterator_traits<Iterator>::iterator_category>) {
    result.reserve(static_cast<std::size_t>(std::distance(begin, end)));
  }
  for (; begin != end; ++begin) {
    const auto &n = *begin;
    if (pred(n))
      result.insert(n);
  }
  return result;
}

} // namespace lotus
