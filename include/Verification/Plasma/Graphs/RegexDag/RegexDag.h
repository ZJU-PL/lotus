//===-- Verification/Plasma/Graphs/RegexDag/RegexDag.h -----------------------------===//
//
// RegexDAG container
//
// Owns all nodes and keeps track of a single source and sink.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Utils/Algorithms/PathExpressions/Regex.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDagNode.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_set>
#include <vector>

namespace lotus {
namespace plasma {

template <typename L> class RegexDag final {
public:
  using Node = RegexDagNode<L>;
  using RegexRef = typename Node::RegexRef;

  RegexDag()
      : id_(nextId().fetch_add(1, std::memory_order_relaxed)),
        version_(std::make_unique<std::uint64_t>(1)) {}

  RegexDag(RegexDag &&) noexcept = default;
  RegexDag &operator=(RegexDag &&) noexcept = default;

  RegexDag(const RegexDag &) = delete;
  RegexDag &operator=(const RegexDag &) = delete;

  std::uint64_t id() const { return id_; }
  std::uint64_t version() const { return version_ ? *version_ : 0; }

  Node *getSource() const { return source_; }
  Node *getSink() const { return sink_; }
  void setSource(Node *n) {
    if (source_ != n) {
      source_ = n;
      bumpVersion();
    }
  }
  void setSink(Node *n) {
    if (sink_ != n) {
      sink_ = n;
      bumpVersion();
    }
  }

  Node *makeNode(RegexRef content) {
    if (!version_) {
      version_ = std::make_unique<std::uint64_t>(1);
    }
    nodes_.push_back(std::make_unique<Node>(std::move(content), version_.get()));
    bumpVersion();
    return nodes_.back().get();
  }

  Node *makeEpsilonNode() {
    return makeNode(lotus::pathexpressions::Regex<L>::epsilon());
  }

  Node *makeEmptySetNode() {
    return makeNode(lotus::pathexpressions::Regex<L>::emptySet());
  }

  static RegexDag singleNodeDag(RegexRef sourceSinkLabel) {
    RegexDag dag;
    Node *n = dag.makeNode(std::move(sourceSinkLabel));
    dag.setSource(n);
    dag.setSink(n);
    return dag;
  }
  static RegexDag makeEpsilon() {
    return singleNodeDag(lotus::pathexpressions::Regex<L>::epsilon());
  }

  static RegexDag makeEmptySet() {
    return singleNodeDag(lotus::pathexpressions::Regex<L>::emptySet());
  }

  std::vector<Node *> collectNodes() const {
    std::vector<Node *> out;
    std::unordered_set<Node *> visited;
    collectNodesFrom(source_, visited, out);
    return out;
  }

  const std::vector<std::unique_ptr<Node>> &nodes() const { return nodes_; }

private:
  static void collectNodesFrom(Node *cur, std::unordered_set<Node *> &visited,
                               std::vector<Node *> &out) {
    if (!cur || !visited.insert(cur).second)
      return;
    out.push_back(cur);
    for (Node *succ : cur->getOutgoingNodes()) {
      collectNodesFrom(succ, visited, out);
    }
  }

  static std::atomic<std::uint64_t> &nextId() {
    static std::atomic<std::uint64_t> counter{1};
    return counter;
  }

  void bumpVersion() {
    if (version_) {
      ++(*version_);
    }
  }

  std::uint64_t id_ = 0;
  std::unique_ptr<std::uint64_t> version_;
  std::vector<std::unique_ptr<Node>> nodes_;
  Node *source_ = nullptr;
  Node *sink_ = nullptr;
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/Support/Transition.h"
extern template class lotus::plasma::RegexDag<lotus::plasma::Transition>;

