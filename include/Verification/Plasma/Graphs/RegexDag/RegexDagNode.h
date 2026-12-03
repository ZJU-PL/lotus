//===-- Verification/Plasma/Graphs/RegexDag/RegexDagNode.h -------------------------===//
//
// Regex DAG node
//
// A RegexDag represents a regex where:
//  - concatenation is represented by edges (a linear chain),
//  - union is represented by forks/joins (epsilon nodes),
//  - stars are treated like literals and stored as a single node content.
//
// Node content is typically one of:
//  - Literal
//  - Star
//  - Epsilon
//  - EmptySet
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Utils/Algorithms/PathExpressions/Regex.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace lotus {
namespace plasma {

template <typename L> class RegexDag;

template <typename L> class RegexDagNode final {
public:
  using Label = L;
  using RegexRef = lotus::pathexpressions::RegexRef<L>;

  explicit RegexDagNode(RegexRef content, std::uint64_t *dagVersion = nullptr)
      : content_(std::move(content)), dagVersion_(dagVersion) {}

  const RegexRef &getContent() const { return content_; }

  void setSubDag(std::shared_ptr<const RegexDag<L>> subDag) {
    subDag_ = std::move(subDag);
  }
  const std::shared_ptr<const RegexDag<L>> &getSubDag() const {
    return subDag_;
  }

  bool isEpsilon() const { return content_ && content_->isEpsilon(); }

  const std::vector<RegexDagNode<L> *> &getOutgoingNodes() const {
    return outgoing_;
  }
  const std::vector<RegexDagNode<L> *> &getIncomingNodes() const {
    return incoming_;
  }

  void connectOutgoing(RegexDagNode<L> *succ) {
    if (!succ || succ == this) {
      return;
    }
    if (std::find(outgoing_.begin(), outgoing_.end(), succ) !=
        outgoing_.end()) {
      return;
    }
    outgoing_.push_back(succ);
    succ->connectIncomingInternal(this);
    bumpDagVersion();
  }

  void connectIncoming(RegexDagNode<L> *pred) {
    if (!pred || pred == this) {
      return;
    }
    if (std::find(incoming_.begin(), incoming_.end(), pred) !=
        incoming_.end()) {
      return;
    }
    incoming_.push_back(pred);
    pred->connectOutgoingInternal(this);
    bumpDagVersion();
  }

  /// Fast O(1) edge insertion when caller guarantees \p pred is not yet
  /// connected to this node and this node is not in \p pred's outgoing list.
  void connectIncomingUnique(RegexDagNode<L> *pred) {
    if (!pred || pred == this) {
      return;
    }
    incoming_.push_back(pred);
    pred->outgoing_.push_back(this);
    bumpDagVersion();
  }

  /// Fast O(1) edge insertion when caller guarantees \p succ is not yet
  /// connected to this node and this node is not in \p succ's incoming list.
  void connectOutgoingUnique(RegexDagNode<L> *succ) {
    if (!succ || succ == this) {
      return;
    }
    outgoing_.push_back(succ);
    succ->incoming_.push_back(this);
    bumpDagVersion();
  }

  void removeOutgoing(RegexDagNode<L> *succ) {
    const std::size_t before = outgoing_.size();
    outgoing_.erase(std::remove(outgoing_.begin(), outgoing_.end(), succ),
                    outgoing_.end());
    if (outgoing_.size() != before) {
      bumpDagVersion();
    }
  }

  template <typename Pred> void removeOutgoingIf(Pred &&pred) {
    const std::size_t before = outgoing_.size();
    outgoing_.erase(
        std::remove_if(outgoing_.begin(), outgoing_.end(), std::forward<Pred>(pred)),
        outgoing_.end());
    if (outgoing_.size() != before) {
      bumpDagVersion();
    }
  }

  void removeIncoming(RegexDagNode<L> *pred) {
    const std::size_t before = incoming_.size();
    incoming_.erase(std::remove(incoming_.begin(), incoming_.end(), pred),
                    incoming_.end());
    if (incoming_.size() != before) {
      bumpDagVersion();
    }
  }

  template <typename Pred> void removeIncomingIf(Pred &&pred) {
    const std::size_t before = incoming_.size();
    incoming_.erase(
        std::remove_if(incoming_.begin(), incoming_.end(), std::forward<Pred>(pred)),
        incoming_.end());
    if (incoming_.size() != before) {
      bumpDagVersion();
    }
  }

  void clearEdges() {
    if (!outgoing_.empty() || !incoming_.empty()) {
      outgoing_.clear();
      incoming_.clear();
      bumpDagVersion();
    }
  }

private:
  void bumpDagVersion() const {
    if (dagVersion_) {
      ++(*dagVersion_);
    }
  }

  void connectOutgoingInternal(RegexDagNode<L> *succ) {
    if (std::find(outgoing_.begin(), outgoing_.end(), succ) ==
        outgoing_.end()) {
      outgoing_.push_back(succ);
      bumpDagVersion();
    }
  }

  void connectIncomingInternal(RegexDagNode<L> *pred) {
    if (std::find(incoming_.begin(), incoming_.end(), pred) ==
        incoming_.end()) {
      incoming_.push_back(pred);
      bumpDagVersion();
    }
  }

  RegexRef content_;
  std::shared_ptr<const RegexDag<L>> subDag_;
  std::vector<RegexDagNode<L> *> outgoing_;
  std::vector<RegexDagNode<L> *> incoming_;
  std::uint64_t *dagVersion_ = nullptr;
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/Support/Transition.h"
extern template class lotus::plasma::RegexDagNode<lotus::plasma::Transition>;

