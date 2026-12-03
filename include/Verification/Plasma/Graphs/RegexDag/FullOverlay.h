//===-- Verification/Plasma/Graphs/RegexDag/FullOverlay.h --------------------------===//
//
// Overlay exposing all edges of a RegexDag.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Graphs/RegexDag/IDagOverlay.h"

namespace lotus {
namespace plasma {

template <typename L> class FullOverlay final : public IDagOverlay<L> {
public:
  using Node = RegexDagNode<L>;
  using Dag = RegexDag<L>;

  std::vector<Node *> successorsOf(Node *node) const override {
    return node ? std::vector<Node *>(node->getOutgoingNodes().begin(),
                                      node->getOutgoingNodes().end())
                : std::vector<Node *>{};
  }

  std::vector<Node *> predecessorsOf(Node *node) const override {
    return node ? std::vector<Node *>(node->getIncomingNodes().begin(),
                                      node->getIncomingNodes().end())
                : std::vector<Node *>{};
  }

  std::vector<Node *> sources(const Dag &dag) const override {
    return {dag.getSource()};
  }
  std::vector<Node *> sinks(const Dag &dag) const override {
    return {dag.getSink()};
  }
};

} // namespace plasma
} // namespace lotus

