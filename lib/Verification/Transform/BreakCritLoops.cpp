#include "Verification/Transform/BreakCritLoops.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

using namespace llvm;

namespace {

bool CloneMetadata(const Instruction *src, Instruction *dst) {
  if (src->hasMetadata()) {
    dst->copyMetadata(*src);
    return true;
  }
  return false;
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

llvm::PreservedAnalyses BreakCritLoopsPass::run(Function &F,
                                                FunctionAnalysisManager &) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  SmallVector<BasicBlock *, 16> toProcess;

  for (BasicBlock &BB : F) {
    // O(1) check for <= 1 instruction instead of O(|BB|) BasicBlock::size().
    if (BB.empty() || &BB.front() == &BB.back())
      continue;

    auto *Term = BB.getTerminator();
    if (auto *BI = dyn_cast<BranchInst>(Term)) {
      if (BI->isUnconditional())
        continue;

      for (BasicBlock *SuccBB : BI->successors()) {
        BasicBlock *UniqueSucc = SuccBB->getUniqueSuccessor();
        if (UniqueSucc && UniqueSucc == &BB) {
          toProcess.push_back(&BB);
          break;
        }
      }
    }
  }

  if (toProcess.empty())
    return PreservedAnalyses::all();

  for (BasicBlock *BB : toProcess) {
    Instruction *OrigTerm = BB->getTerminator();
    BB->splitBasicBlock(OrigTerm, "crit.blk.split");
    CloneMetadata(OrigTerm, BB->getTerminator());
  }

  return PreservedAnalyses::none();
}

} // namespace transform
} // namespace verification
} // namespace lotus

namespace lotus {
namespace verification {
namespace transform {

BreakCritLoopsPass createBreakCritLoopsPass() { return BreakCritLoopsPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
