/*
 *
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
/** @file DominatorForest.h @brief Dominator forest data structure for CFG
 * analysis. */
#pragma once

#include "llvm/ADT/DenseMap.h"

#include "Analysis/CFG/DominatorNode.h"

namespace noelle {

class DominatorForest {
public:
  DominatorForest(llvm::DominatorTree &DT);

  DominatorForest(llvm::PostDominatorTree &PDT);

  /// Build a relation-preserving projection over \p bbSubset. Each retained
  /// node is linked to its nearest retained ancestor in \p DTS.
  DominatorForest(DominatorForest &DTS, std::set<BasicBlock *> &bbSubset);

  // declare explicit deep-copy constructor and copy-assignment
  // operator. The compiler-generated versions perform a shallow copy of the
  // raw DominatorNode* pointers in `nodes`, causing double-free on
  // destruction. Deep copies clone every node and rebuild the bbNodeMap.
  DominatorForest(const DominatorForest &other);
  DominatorForest &operator=(const DominatorForest &other);

  // Move operations are safe and efficient.
  DominatorForest(DominatorForest &&other) noexcept;
  DominatorForest &operator=(DominatorForest &&other) noexcept;

  void
  transferToClones(std::unordered_map<BasicBlock *, BasicBlock *> &bbCloneMap);

  DominatorNode *getNode(BasicBlock *B) const;

  bool dominates(Instruction *I, Instruction *J) const;

  /// returns false (instead of asserting) when either block is
  /// absent from the forest. This is the correct behaviour for subset forests
  /// where blocks outside the subset are simply not present.
  bool dominates(BasicBlock *B1, BasicBlock *B2) const;
  bool dominates(DominatorNode *node1, DominatorNode *node2) const;

  bool strictlyDominates(BasicBlock *B1, BasicBlock *B2) const;
  bool strictlyDominates(Instruction *I, Instruction *J) const;

  std::set<BasicBlock *> getDescendants(BasicBlock *bb) const;

  std::set<DominatorNode *> dominates(DominatorNode *node) const;

  /// returns nullptr (instead of asserting) when no common
  /// dominator exists in the forest (e.g., for subset forests where the true
  /// common dominator was pruned out). Callers must check the return value.
  BasicBlock *findNearestCommonDominator(BasicBlock *B1, BasicBlock *B2) const;
  DominatorNode *findNearestCommonDominator(DominatorNode *node1,
                                            DominatorNode *node2) const;

  std::set<Instruction *> getDominatorsOf(const std::set<Instruction *> &s,
                                          BasicBlock *dominatedBB) const;
  std::set<Instruction *> getInstructionsThatDoNotDominateAnyOther(
      const std::set<Instruction *> &s) const;

  raw_ostream &print(raw_ostream &stream, std::string prefixToUse = "") const;

  ~DominatorForest();

private:
  std::vector<DominatorNode *> nodes;
  llvm::DenseMap<BasicBlock *, DominatorNode *> bbNodeMap;
  bool post;

  template <typename TreeType> void buildFromLLVMTree(TreeType &T);
  void recomputeLevels();

  void addDescendants(DominatorNode *n, std::set<BasicBlock *> &ds) const;

  /// Helper used by the copy constructor and copy-assignment operator.
  void copyFrom(const DominatorForest &other);
  /// Release all owned DominatorNode objects and clear maps.
  void destroyNodes();
};

} // namespace noelle

