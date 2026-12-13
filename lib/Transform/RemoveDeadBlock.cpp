
// RemoveDeadBlock pass removes unreachable basic blocks that have no
// predecessors (except for the entry block). This is a more aggressive dead
// code elimination than the standard SimplifyCFG pass.

#include "Transform/RemoveDeadBlock.h"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Debug.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

#define DEBUG_TYPE "remove-dead-block"

// New Pass Manager entry point. Identifies and removes dead blocks
// transitively. A block is considered dead if it has no predecessors (except
// self-loops).
PreservedAnalyses RemoveDeadBlockPass::run(Module &M, ModuleAnalysisManager &) {
  SmallVector<BasicBlock *, 16> Block2Remove;
  SmallPtrSet<BasicBlock *, 16> Visited;
  SmallPtrSet<BasicBlock *, 8> SuccVec;
  bool Changed = false;

  for (auto &F : M) {
    if (F.empty())
      continue;
    BasicBlock *Entry = &F.getEntryBlock();
    Block2Remove.clear();
    for (auto &B : F) {
      if (pred_empty(&B) && &B != Entry) {
        Block2Remove.push_back(&B);
      }
    }
    if (Block2Remove.empty())
      continue;

    bool FuncChanged = false;
    // Do transitive removal
    Visited.clear();
    while (!Block2Remove.empty()) {
      auto *B = Block2Remove.pop_back_val();
      if (!Visited.insert(B).second)
        continue;

      SuccVec.clear();
      for (BasicBlock *Succ : successors(B)) {
        SuccVec.insert(Succ);
      }
      DeleteDeadBlock(B);
      FuncChanged = true;

      for (auto *Succ : SuccVec) {
        if (pred_empty(Succ) && Succ != Entry) {
          Block2Remove.push_back(Succ);
        }
      }
    }

    if (FuncChanged) {
      Changed = true;
      if (verifyFunction(F, &errs())) {
        llvm_unreachable("Error: RemoveDeadBlock fails...");
      }
    }
  }

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}