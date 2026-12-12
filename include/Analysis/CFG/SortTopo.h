/** @file SortTopo.h @brief Topological sorting utilities for CFG nodes. */
#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/IR/Function.h"

#include <utility>
#include <vector>

void RevTopoSort(const llvm::Function &F,
                 std::vector<const llvm::BasicBlock *> &out);

void RevTopoSort(
    const llvm::Function &F,
    llvm::ArrayRef<std::pair<const llvm::BasicBlock *, const llvm::BasicBlock *>>
        sortedBackEdges,
    std::vector<const llvm::BasicBlock *> &out);

