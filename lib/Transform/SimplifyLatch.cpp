
// SimplifyLatch pass simplifies loop latches by making them unconditional.
// This can help with loop analysis by ensuring latch blocks have predictable
// control flow.

#include "Transform/SimplifyLatch.h"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Debug.h>

#define DEBUG_TYPE "simplify-latch"

// Transform a latch block to make it unconditional by inserting a new latch
// block. Updates PHI nodes in the header to point to the new latch block.
static void transform(BasicBlock *Latch, unsigned ToHeader) {
  auto *NewLatch =
      BasicBlock::Create(Latch->getContext(), "", Latch->getParent(), Latch);
  auto *Term = Latch->getTerminator();
  auto *Header = Term->getSuccessor(ToHeader);
  Term->setSuccessor(ToHeader, NewLatch);
  BranchInst::Create(Header, NewLatch);

  for (PHINode &Phi : Header->phis()) {
    Phi.replaceIncomingBlockWith(Latch, NewLatch);
  }
}

// New Pass Manager entry point. Identifies loops with conditional latches and
// transforms them to have unconditional latches for easier loop analysis.
PreservedAnalyses SimplifyLatchPass::run(Module &M,
                                         ModuleAnalysisManager &MAM) {
  auto &FAM = MAM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();

  SmallVector<std::pair<BasicBlock *, unsigned>, 16> LatchVector;
  SmallPtrSet<Function *, 8> ModifiedFuncs;
  for (auto &F : M) {
    if (F.empty())
      continue;
    auto &LI = FAM.getResult<LoopAnalysis>(F);
    if (LI.empty())
      continue;
    const size_t PrevCount = LatchVector.size();
    auto AllLoops = LI.getLoopsInPreorder();
    for (auto *Loop : AllLoops) {
      auto *Latch = Loop->getLoopLatch();
      if (!Latch)
        continue;
      auto *Term = Latch->getTerminator();
      const unsigned NumSucc = Term->getNumSuccessors();
      if (NumSucc > 1) {
        BasicBlock *Header = Loop->getHeader();
        for (unsigned K = 0; K < NumSucc; ++K) {
          if (Term->getSuccessor(K) == Header) {
            LatchVector.emplace_back(Latch, K);
            break;
          }
        }
      }
    }
    if (LatchVector.size() > PrevCount)
      ModifiedFuncs.insert(&F);
  }

  if (LatchVector.empty())
    return PreservedAnalyses::all();

  for (auto &It : LatchVector) {
    transform(It.first, It.second);
  }

  for (Function *F : ModifiedFuncs) {
    if (verifyFunction(*F, &errs())) {
      llvm_unreachable("Error: SimplifyLatch fails...");
    }
  }
  // Loop structure modified
  return PreservedAnalyses::none();
}