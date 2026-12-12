/*
 * Copyright 2019 - 2026 Lotus contributors
 */
#include "Analysis/Loop/LoopForest.h"

#include "Analysis/CFG/Dominator.h"

#include <cassert>

namespace lotus {
namespace analysis {
namespace loop {

LoopTree::LoopTree(LoopForest *forest, LoopStructure *loop)
    : LoopTree(forest, loop, nullptr) {}

LoopTree::LoopTree(LoopForest *forest, LoopStructure *loop, LoopTree *parent)
    : forest{forest}, loop{loop}, parent{parent} {}

LoopTree::~LoopTree() = default;

LoopStructure *LoopTree::getLoop(void) const { return this->loop; }

bool LoopTree::isIncludedInItsSubLoops(llvm::Instruction *inst) const {
  if (!this->loop->isIncluded(inst)) {
    return false;
  }

  for (auto *subLoopNode : this->children) {
    auto *subLoop = subLoopNode->getLoop();
    assert(subLoop != nullptr);
    if (subLoop->isIncluded(inst)) {
      return true;
    }
  }

  return false;
}

uint32_t LoopTree::getNumberOfSubLoops(void) const {
  uint32_t subloops = 0;
  for (auto *subLoop : this->children) {
    ++subloops;
    subloops += subLoop->getNumberOfSubLoops();
  }
  return subloops;
}

LoopStructure *LoopTree::getInnermostLoopThatContains(llvm::Instruction *inst) {
  return this->getInnermostLoopThatContains(inst->getParent());
}

LoopStructure *LoopTree::getInnermostLoopThatContains(llvm::BasicBlock *bb) {
  if (bb == nullptr || !this->loop->isIncluded(bb)) {
    return nullptr;
  }

  if (this->forest != nullptr) {
    if (auto *innerNode = this->forest->getInnermostLoopThatContains(bb)) {
      if (this->loop->isIncluded(innerNode->getLoop()->getHeader())) {
        return innerNode->getLoop();
      }
    }
  }

  LoopTree *current = this;
  while (true) {
    LoopTree *nextChild = nullptr;
    for (auto *child : current->children) {
      if (child->getLoop()->isIncluded(bb)) {
        nextChild = child;
        break;
      }
    }
    if (nextChild == nullptr) {
      return current->getLoop();
    }
    current = nextChild;
  }
}

LoopStructure *LoopTree::getOutermostLoopThatContains(llvm::Instruction *inst) {
  return this->getOutermostLoopThatContains(inst->getParent());
}

LoopStructure *LoopTree::getOutermostLoopThatContains(llvm::BasicBlock *bb) {
  if (bb == nullptr || !this->loop->isIncluded(bb)) {
    return nullptr;
  }
  return this->loop;
}

LoopTree *LoopTree::getParent(void) const { return this->parent; }

std::unordered_set<LoopTree *> LoopTree::getDescendants(void) {
  std::unordered_set<LoopTree *> descendants;
  this->visitPreOrder([this, &descendants](LoopTree *node, uint32_t) {
    if (node != this) {
      descendants.insert(node);
    }
    return false;
  });
  return descendants;
}

std::unordered_set<LoopTree *> LoopTree::getChildren(void) const {
  return this->children;
}

std::set<LoopTree *> LoopTree::getNodes(void) {
  std::set<LoopTree *> nodes;
  this->visitPreOrder([&nodes](LoopTree *node, uint32_t) {
    nodes.insert(node);
    return false;
  });
  return nodes;
}

std::set<LoopStructure *> LoopTree::getLoops(void) {
  std::set<LoopStructure *> loops;
  this->visitPreOrder([&loops](LoopTree *node, uint32_t) {
    loops.insert(node->getLoop());
    return false;
  });
  return loops;
}

bool LoopTree::visitPreOrder(
    std::function<bool(LoopTree *node, uint32_t treeLevel)> funcToInvoke) {
  return this->visitPreOrder(funcToInvoke, 1);
}

bool LoopTree::visitPostOrder(
    std::function<bool(LoopTree *node, uint32_t treeLevel)> funcToInvoke) {
  return this->visitPostOrder(funcToInvoke, 1);
}

bool LoopTree::visitPreOrder(
    const std::function<bool(LoopTree *node, uint32_t treeLevel)> &funcToInvoke,
    uint32_t treeLevel) {
  if (funcToInvoke(this, treeLevel)) {
    return true;
  }

  for (auto *child : this->children) {
    if (child->visitPreOrder(funcToInvoke, treeLevel + 1)) {
      return true;
    }
  }

  return false;
}

bool LoopTree::visitPostOrder(
    const std::function<bool(LoopTree *node, uint32_t treeLevel)> &funcToInvoke,
    uint32_t treeLevel) {
  for (auto *child : this->children) {
    if (child->visitPostOrder(funcToInvoke, treeLevel + 1)) {
      return true;
    }
  }

  return funcToInvoke(this, treeLevel);
}

LoopForest::LoopForest(
    std::vector<LoopStructure *> const &loops,
    std::unordered_map<llvm::Function *, noelle::DominatorSummary *> const
        &doms) {
  this->nodes.reserve(loops.size());
  this->headerLoops.reserve(loops.size());

  std::vector<LoopTree *> nestedNodes;
  nestedNodes.reserve(loops.size());

  for (auto *loop : loops) {
    auto *header = loop->getHeader();
    auto ownedNode = std::make_unique<LoopTree>(this, loop);
    auto *node = ownedNode.get();
    this->nodes[loop] = std::move(ownedNode);
    this->headerLoops[header] = node;

    if (loop->getNestingLevel() == 1) {
      this->trees.insert(node);
    } else {
      nestedNodes.push_back(node);
    }
  }

  // Bottom-up parent resolution in O(L * D) using the dominator tree instead of
  // O(L^2 * D) pairwise scanning.
  for (auto *node : nestedNodes) {
    auto *loop = node->getLoop();
    auto *header = loop->getHeader();
    auto *func = loop->getFunction();
    auto domIt = doms.find(func);
    LoopTree *parentNode = nullptr;
    if (domIt != doms.end() && domIt->second != nullptr) {
      auto *domNode = domIt->second->DT.getNode(header);
      if (domNode != nullptr) {
        domNode = domNode->getParent();
        while (domNode != nullptr) {
          auto it = this->headerLoops.find(domNode->getBlock());
          if (it != this->headerLoops.end() &&
              it->second->getLoop()->isIncluded(header)) {
            parentNode = it->second;
            break;
          }
          domNode = domNode->getParent();
        }
      }
    }

    if (parentNode != nullptr) {
      parentNode->children.insert(node);
      node->parent = parentNode;
    } else {
      this->trees.insert(node);
    }
  }
}

LoopForest::~LoopForest() = default;

uint64_t LoopForest::getNumberOfLoops(void) const {
  uint64_t total = 0;
  for (auto *tree : this->trees) {
    ++total;
    total += tree->getNumberOfSubLoops();
  }
  return total;
}

void LoopForest::rebuildInnermostCache(void) const {
  this->bbToInnermostLoop.clear();
  for (auto *tree : this->trees) {
    tree->visitPreOrder([this](LoopTree *node, uint32_t) {
      for (auto *bb : node->getLoop()->getBasicBlocks()) {
        this->bbToInnermostLoop[bb] = node;
      }
      return false;
    });
  }
  this->innermostCacheDirty = false;
}

std::unordered_set<LoopTree *> LoopForest::getTrees(void) const {
  return this->trees;
}

void LoopForest::removeTree(LoopTree *tree) {
  this->trees.erase(tree);
  this->innermostCacheDirty = true;
}

void LoopForest::addTree(LoopTree *tree) {
  this->trees.insert(tree);
  this->innermostCacheDirty = true;
}

LoopTree *LoopForest::getNode(LoopStructure *loop) const {
  auto it = this->headerLoops.find(loop->getHeader());
  return it == this->headerLoops.end() ? nullptr : it->second;
}

LoopTree *LoopForest::getInnermostLoopThatContains(
    llvm::Instruction *inst) const {
  if (inst == nullptr) {
    return nullptr;
  }
  return this->getInnermostLoopThatContains(inst->getParent());
}

LoopTree *LoopForest::getInnermostLoopThatContains(llvm::BasicBlock *bb) const {
  if (bb == nullptr) {
    return nullptr;
  }
  if (this->innermostCacheDirty) {
    this->rebuildInnermostCache();
  }
  auto it = this->bbToInnermostLoop.find(bb);
  return it == this->bbToInnermostLoop.end() ? nullptr : it->second;
}

} // namespace loop
} // namespace analysis
} // namespace lotus
