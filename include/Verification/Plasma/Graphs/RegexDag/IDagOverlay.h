//===-- Verification/Plasma/Graphs/RegexDag/IDagOverlay.h --------------------------===//
//
// Overlay interface for RegexDag traversal.
//
// An overlay restricts which edges of a RegexDag are visible to an algorithm.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Graphs/RegexDag/RegexDag.h"

#include <vector>

namespace lotus {
namespace plasma {

template <typename L> class IDagOverlay {
public:
  using Node = RegexDagNode<L>;
  using Dag = RegexDag<L>;

  virtual ~IDagOverlay() = default;

  virtual std::vector<Node *> successorsOf(Node *node) const = 0;
  virtual std::vector<Node *> predecessorsOf(Node *node) const = 0;

  virtual std::vector<Node *> sources(const Dag &dag) const = 0;
  virtual std::vector<Node *> sinks(const Dag &dag) const = 0;
};

} // namespace plasma
} // namespace lotus

