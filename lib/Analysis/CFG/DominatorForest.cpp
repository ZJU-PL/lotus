/*
 * Copyright 2016 - 2024  Angelo Matni, Simone Campanoni
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights to
 use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 of the Software, and to permit persons to whom the Software is furnished to do
 so, subject to the following conditions:

 * The above copyright notice and this permission notice shall be included in
 all copies or substantial portions of the Software.

 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
 OR OTHER DEALINGS IN THE SOFTWARE.
 */
#include "Analysis/CFG/DominatorForest.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"

#include <algorithm>

namespace noelle {

DominatorForest::DominatorForest(llvm::DominatorTree &DT)
    : nodes{}, bbNodeMap{}, post{false} {
  buildFromLLVMTree(DT);
}

DominatorForest::DominatorForest(llvm::PostDominatorTree &PDT)
    : nodes{}, bbNodeMap{}, post{true} {
  buildFromLLVMTree(PDT);
}

DominatorForest::DominatorForest(DominatorForest &DTS,
                                 std::set<BasicBlock *> &bbSubset)
    : nodes{}, bbNodeMap{}, post{DTS.post} {
  if (bbSubset.empty() || DTS.nodes.empty())
    return;

  llvm::SmallPtrSet<BasicBlock *, 32> retained(bbSubset.begin(),
                                               bbSubset.end());
  nodes.reserve(std::min(DTS.nodes.size(), bbSubset.size()));
  bbNodeMap.reserve(bbSubset.size());

  // Top-down DFS over DTS carrying the nearest retained ancestor clone.
  llvm::SmallVector<std::pair<DominatorNode *, DominatorNode *>, 64> stack;
  for (auto *root : DTS.nodes) {
    if (root->parent != nullptr)
      continue;
    stack.push_back({root, nullptr});
    while (!stack.empty()) {
      auto [src, nearestParent] = stack.pop_back_val();
      DominatorNode *nextParent = nearestParent;
      if (retained.count(src->B)) {
        auto *clone = new DominatorNode(*src);
        clone->parent = nearestParent;
        if (nearestParent)
          nearestParent->children.push_back(clone);
        nodes.push_back(clone);
        if (clone->B)
          bbNodeMap[clone->B] = clone;
        nextParent = clone;
      }
      for (auto it = src->children.rbegin(); it != src->children.rend(); ++it) {
        stack.push_back({*it, nextParent});
      }
    }
  }

  recomputeLevels();
}

DominatorForest::~DominatorForest() { destroyNodes(); }

// destroyNodes() centralises the cleanup logic used by both the
// destructor and the copy-assignment operator.
void DominatorForest::destroyNodes() {
  for (auto *node : nodes)
    delete node;
  nodes.clear();
  bbNodeMap.clear();
}

// Deep-copy helper. Clones every DominatorNode, rebuilds the
// bbNodeMap, and re-wires parent/child pointers so the copy is fully
// independent of the source.
void DominatorForest::copyFrom(const DominatorForest &other) {
  post = other.post;
  nodes.reserve(other.nodes.size());
  bbNodeMap.reserve(other.bbNodeMap.size());

  // First pass: clone every node (parent/children not yet wired).
  llvm::DenseMap<const DominatorNode *, DominatorNode *> nodeMap;
  nodeMap.reserve(other.nodes.size());
  for (auto *src : other.nodes) {
    auto *copy = new DominatorNode(*src);
    nodeMap[src] = copy;
    nodes.push_back(copy);
    if (copy->B)
      bbNodeMap[copy->B] = copy;
  }

  // Second pass: wire parent and children using the clone map.
  for (auto *src : other.nodes) {
    auto *copy = nodeMap.lookup(src);
    if (src->parent) {
      copy->parent = nodeMap.lookup(src->parent);
    }
    copy->children.reserve(src->children.size());
    for (auto *child : src->children) {
      if (auto *clonedChild = nodeMap.lookup(child))
        copy->children.push_back(clonedChild);
    }
  }
}

// performs a deep copy via copyFrom().
DominatorForest::DominatorForest(const DominatorForest &other)
    : nodes{}, bbNodeMap{}, post{false} {
  copyFrom(other);
}

// copy-assignment operator — destroy existing nodes, then deep
// copy.
DominatorForest &DominatorForest::operator=(const DominatorForest &other) {
  if (this != &other) {
    destroyNodes();
    copyFrom(other);
  }
  return *this;
}

// Move constructor: steal the source's data, leave it in a valid empty state.
DominatorForest::DominatorForest(DominatorForest &&other) noexcept
    : nodes{std::move(other.nodes)}, bbNodeMap{std::move(other.bbNodeMap)},
      post{other.post} {
  other.post = false;
}

// Move-assignment operator.
DominatorForest &DominatorForest::operator=(DominatorForest &&other) noexcept {
  if (this != &other) {
    destroyNodes();
    nodes = std::move(other.nodes);
    bbNodeMap = std::move(other.bbNodeMap);
    post = other.post;
    other.post = false;
  }
  return *this;
}

void DominatorForest::transferToClones(
    std::unordered_map<BasicBlock *, BasicBlock *> &bbCloneMap) {
  bbNodeMap.clear();
  bbNodeMap.reserve(nodes.size());

  for (auto *node : nodes) {
    // A post-dominator tree may contain a virtual root with no basic block.
    if (!node->B)
      continue;

    auto cloneIt = bbCloneMap.find(node->B);
    assert(cloneIt != bbCloneMap.end());
    node->B = cloneIt->second;
    bbNodeMap[node->B] = node;
  }
}

template <typename TreeType>
void DominatorForest::buildFromLLVMTree(TreeType &T) {
  llvm::SmallVector<DTAliases::Node *, 8> roots;
  if (auto *rootNode = T.getRootNode())
    roots.push_back(rootNode);
  for (BasicBlock *b : T.roots()) {
    if (auto *node = T.getNode(b))
      roots.push_back(node);
  }

  llvm::DenseMap<DTAliases::Node *, DominatorNode *> nodeMap;
  llvm::SmallVector<std::pair<DTAliases::Node *, DominatorNode *>, 64> stack;

  for (auto *root : roots) {
    if (!root || nodeMap.count(root))
      continue;
    stack.push_back({root, nullptr});
    while (!stack.empty()) {
      auto [llvmNode, parentSummary] = stack.pop_back_val();
      auto *summary = new DominatorNode(*llvmNode);
      nodeMap[llvmNode] = summary;
      nodes.push_back(summary);
      if (summary->B)
        bbNodeMap[summary->B] = summary;

      if (parentSummary) {
        summary->parent = parentSummary;
        parentSummary->children.push_back(summary);
      }

      summary->children.reserve(llvmNode->getNumChildren());
      // Push children in reverse order so summary->children preserves order.
      for (auto *child : llvm::reverse(llvmNode->children())) {
        if (child && !nodeMap.count(child))
          stack.push_back({child, summary});
      }
    }
  }

  recomputeLevels();
}

void DominatorForest::recomputeLevels() {
  uint32_t timer = 0;
  llvm::SmallVector<std::pair<DominatorNode *, size_t>, 64> stack;
  for (auto *root : nodes) {
    if (root->parent != nullptr)
      continue;
    root->level = 0;
    root->dfsIn = ++timer;
    stack.push_back({root, 0});
    while (!stack.empty()) {
      auto &frame = stack.back();
      DominatorNode *cur = frame.first;
      if (frame.second < cur->children.size()) {
        DominatorNode *child = cur->children[frame.second++];
        child->level = cur->level + 1;
        child->dfsIn = ++timer;
        stack.push_back({child, 0});
      } else {
        cur->dfsOut = timer;
        stack.pop_back();
      }
    }
  }
}

DominatorNode *DominatorForest::getNode(BasicBlock *B) const {
  if (!B)
    return nullptr;
  return bbNodeMap.lookup(B);
}

bool DominatorForest::dominates(Instruction *I, Instruction *J) const {
  if (I == J)
    return true;

  auto *B1 = I->getParent();
  auto *B2 = J->getParent();

  /*
   * Check if the instructions belong to the same basic block.
   */
  if (B1 == B2) {
    bool iBeforeJ = I->comesBefore(J);
    return this->post ? !iBeforeJ : iBeforeJ;
  }

  /*
   * The instructions belong to different basic blocks.
   *
   * Check if B1 dominates B2.
   */
  return this->dominates(B1, B2);
}

bool DominatorForest::dominates(BasicBlock *B1, BasicBlock *B2) const {
  auto *nodeB1 = this->getNode(B1);
  auto *nodeB2 = this->getNode(B2);
  // when either block is absent from the forest (e.g., because this
  // is a subset forest and the block was pruned out), return false instead of
  // asserting. A missing block cannot dominate or be dominated within this
  // forest, so false is the correct conservative answer.
  if (!nodeB1 || !nodeB2)
    return false;
  return this->dominates(nodeB1, nodeB2);
}

bool DominatorForest::strictlyDominates(Instruction *I, Instruction *J) const {
  if (I == J) {
    return false;
  }

  return this->dominates(I, J);
}

bool DominatorForest::strictlyDominates(BasicBlock *B1, BasicBlock *B2) const {
  if (B1 == B2) {
    return false;
  }

  return this->dominates(B1, B2);
}

bool DominatorForest::dominates(DominatorNode *node1,
                                DominatorNode *node2) const {
  if (!node1 || !node2)
    return false;
  return node1->dfsIn <= node2->dfsIn && node2->dfsOut <= node1->dfsOut;
}

std::set<DominatorNode *>
DominatorForest::dominates(DominatorNode *node) const {
  std::set<DominatorNode *> dominators;
  while (node) {
    dominators.insert(node);
    node = node->parent;
  }
  return dominators;
}

std::set<Instruction *>
DominatorForest::getDominatorsOf(const std::set<Instruction *> &s,
                                 BasicBlock *dominatedBB) const {
  std::set<Instruction *> r{};
  auto *dominatedNode = this->getNode(dominatedBB);
  if (!dominatedNode)
    return r;

  /*
   * Consider all elements of the set.
   */
  for (auto *value : s) {
    if (auto *valueNode = this->getNode(value->getParent())) {
      if (this->dominates(valueNode, dominatedNode)) {
        r.insert(value);
      }
    }
  }

  return r;
}

std::set<BasicBlock *> DominatorForest::getDescendants(BasicBlock *bb) const {
  std::set<BasicBlock *> ds;

  /*
   * Fetch the node that represents @bb.
   */
  auto *bbNode = this->getNode(bb);
  assert(bbNode != nullptr);

  this->addDescendants(bbNode, ds);

  return ds;
}

void DominatorForest::addDescendants(DominatorNode *n,
                                     std::set<BasicBlock *> &ds) const {

  /*
   * Add itself.
   */
  ds.insert(n->getBlock());

  /*
   * Iterate over children.
   */
  for (auto *child : n->getChildren()) {
    this->addDescendants(child, ds);
  }

  return;
}

std::set<Instruction *>
DominatorForest::getInstructionsThatDoNotDominateAnyOther(
    const std::set<Instruction *> &s) const {
  if (s.size() <= 1)
    return s;

  // Keep only the extremal instruction per basic block:
  // for DT (post == false), the last instruction in BB order;
  // for PDT (post == true), the first instruction in BB order.
  llvm::DenseMap<BasicBlock *, Instruction *> extremalByBB;
  extremalByBB.reserve(s.size());
  for (auto *inst : s) {
    auto *bb = inst->getParent();
    auto [it, inserted] = extremalByBB.try_emplace(bb, inst);
    if (!inserted) {
      bool replace = this->post ? inst->comesBefore(it->second)
                                : it->second->comesBefore(inst);
      if (replace)
        it->second = inst;
    }
  }

  std::set<Instruction *> r{};
  llvm::SmallVector<std::pair<DominatorNode *, Instruction *>, 32> presentNodes;
  presentNodes.reserve(extremalByBB.size());

  for (const auto &entry : extremalByBB) {
    if (auto *node = this->getNode(entry.first)) {
      presentNodes.push_back({node, entry.second});
    } else {
      // Blocks absent from the forest cannot dominate other blocks.
      r.insert(entry.second);
    }
  }

  std::sort(presentNodes.begin(), presentNodes.end(),
            [](const auto &lhs, const auto &rhs) {
              return lhs.first->dfsIn < rhs.first->dfsIn;
            });

  // In a forest sorted by dfsIn, a node has a proper descendant in the set iff
  // the immediately following node lies within its [dfsIn, dfsOut] interval.
  for (size_t i = 0; i < presentNodes.size(); ++i) {
    auto *node = presentNodes[i].first;
    bool hasDescendant = (i + 1 < presentNodes.size()) &&
                         presentNodes[i + 1].first->dfsIn <= node->dfsOut;
    if (!hasDescendant)
      r.insert(presentNodes[i].second);
  }

  return r;
}

BasicBlock *DominatorForest::findNearestCommonDominator(BasicBlock *B1,
                                                        BasicBlock *B2) const {
  assert(B1 != nullptr);
  assert(B2 != nullptr);

  // getNode() returns nullptr for blocks absent from the forest
  // (e.g., subset forests where the true common dominator was pruned out).
  // Return nullptr instead of asserting / dereferencing a null pointer so
  // callers can handle the "no common dominator in this forest" case.
  auto *n1 = this->getNode(B1);
  auto *n2 = this->getNode(B2);
  if (!n1 || !n2)
    return nullptr;

  auto *c = findNearestCommonDominator(n1, n2);
  // c may be nullptr when the two nodes share no common ancestor within the
  // (possibly pruned) forest — return nullptr and let the caller decide.
  return c ? c->B : nullptr;
}

DominatorNode *
DominatorForest::findNearestCommonDominator(DominatorNode *node1,
                                            DominatorNode *node2) const {
  if (!node1 || !node2)
    return nullptr;

  while (node1->level > node2->level)
    node1 = node1->parent;
  while (node2->level > node1->level)
    node2 = node2->parent;
  while (node1 != node2) {
    node1 = node1->parent;
    node2 = node2->parent;
  }
  return node1;
}

raw_ostream &DominatorForest::print(raw_ostream &stream,
                                    std::string prefixToUse) const {
  for (auto *node : nodes) {
    node->print(stream, prefixToUse);
  }
  return stream;
}

} // namespace noelle
