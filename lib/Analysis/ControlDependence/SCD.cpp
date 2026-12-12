//===- SCD.cpp - Standard control dependence -----------------------------===//

#include "Analysis/ControlDependence/SCD.h"

#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"

namespace lotus::cd::detail {

DependenceResult computeSCD(
    llvm::Function &function,
    const llvm::DenseMap<const llvm::BasicBlock *, GraphNode *> &blockToNode) {
  llvm::PostDominatorTree postDominators(function);
  DependenceMap dependencies;
  DependenceMap dependents;

  if (postDominators.root_size() == 0)
    return {std::move(dependencies), std::move(dependents)};

  // Compute post-dominance frontiers in O(E + |CD|) via upward PDT walk:
  // for each CFG edge predecessor -> block where block is not predecessor's
  // immediate post-dominator, every post-dominator ancestor of block that does
  // not properly post-dominate predecessor is control-dependent on predecessor.
  for (llvm::BasicBlock &block : function) {
    const llvm::DomTreeNode *blockNode = postDominators.getNode(&block);
    if (!blockNode)
      continue;

    for (llvm::BasicBlock *predecessor : llvm::predecessors(&block)) {
      const llvm::DomTreeNode *predNode = postDominators.getNode(predecessor);
      if (!predNode || predNode->getIDom() == blockNode)
        continue;

      GraphNode *predicateGraphNode = blockToNode.lookup(predecessor);
      auto &predDependents = dependents[predicateGraphNode];
      for (const llvm::DomTreeNode *runner = blockNode;
           runner && runner->getBlock() &&
           !postDominators.properlyDominates(runner, predNode);
           runner = runner->getIDom()) {
        GraphNode *dependentGraphNode = blockToNode.lookup(runner->getBlock());
        dependencies[dependentGraphNode].insert(predicateGraphNode);
        predDependents.insert(dependentGraphNode);
      }
    }
  }
  return {std::move(dependencies), std::move(dependents)};
}

} // namespace lotus::cd::detail
