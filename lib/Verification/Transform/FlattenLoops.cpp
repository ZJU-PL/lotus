#include "Verification/Transform/FlattenLoops.h"

#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/LoopPass.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

char FlattenLoopsPass::ID = 0;

bool FlattenLoopsPass::runOnLoop(Loop *L, LPPassManager & /*LPM*/) {
  auto *PL = L->getParentLoop();
  if (!PL)
    return false;

  auto *parentheader = PL->getHeader();
  auto *innerheader = L->getHeader();
  auto *fun = parentheader->getParent();
  auto &M = *fun->getParent();
  auto &Ctx = M.getContext();

  BasicBlock *flaginit =
      BasicBlock::Create(Ctx, "flatten.init", fun, parentheader);
  BasicBlock *newheaderbb =
      BasicBlock::Create(Ctx, "flatten.loop.header", fun, parentheader);

  // Flag whether we are in the inner or outer loop
  // Initialize "inner" to 0
  auto &entrybb = fun->getEntryBlock();
  auto *allocaTy = Type::getInt8Ty(Ctx);
  Constant *zero8 = ConstantInt::get(allocaTy, 0);
  Constant *one8 = ConstantInt::get(allocaTy, 1);

  AllocaInst *flag =
      new AllocaInst(allocaTy, 0, nullptr,
                     M.getDataLayout().getPrefTypeAlign(allocaTy), "inner");
  flag->insertBefore(&*entrybb.getFirstInsertionPt());
  auto *SI = new StoreInst(zero8, flag, /*isVolatile=*/false, flag->getAlign());
  SI->insertAfter(flag);
  BranchInst::Create(newheaderbb, flaginit);

  SmallVector<BasicBlock *, 4> exits;
  L->getUniqueExitBlocks(exits);
  for (auto *outbb : exits) {
    // Set inner to 0
    new StoreInst(zero8, flag, &*outbb->getFirstInsertionPt());
  }

  // Redirect edges that jump to the inner header
  SmallSetVector<BranchInst *, 8> jumpsToHeader;
  for (auto *pred : predecessors(innerheader)) {
    jumpsToHeader.insert(cast<BranchInst>(pred->getTerminator()));
  }

  for (auto *pBI : jumpsToHeader) {
    const bool fromOutside = !L->contains(pBI->getParent());
    for (unsigned idx = 0, e = pBI->getNumSuccessors(); idx < e; ++idx) {
      if (pBI->getSuccessor(idx) == innerheader) {
        pBI->setSuccessor(idx, newheaderbb);
        // Set inner flag to true
        if (fromOutside) {
          new StoreInst(one8, flag, pBI);
        }
      }
    }
  }

  // Redirect edges that go to parent header to the new header
  SmallSetVector<BranchInst *, 8> jumpsToParentHeader;
  SmallSetVector<BranchInst *, 8> backedgesToParentHeader;
  for (auto *pred : predecessors(parentheader)) {
    if (PL->contains(pred))
      backedgesToParentHeader.insert(cast<BranchInst>(pred->getTerminator()));
    else
      jumpsToParentHeader.insert(cast<BranchInst>(pred->getTerminator()));
  }

  for (auto *pBI : jumpsToParentHeader) {
    for (unsigned idx = 0, e = pBI->getNumSuccessors(); idx < e; ++idx) {
      if (pBI->getSuccessor(idx) == parentheader) {
        pBI->setSuccessor(idx, flaginit);
      }
    }
  }

  for (auto *pBI : backedgesToParentHeader) {
    for (unsigned idx = 0, e = pBI->getNumSuccessors(); idx < e; ++idx) {
      if (pBI->getSuccessor(idx) == parentheader) {
        pBI->setSuccessor(idx, newheaderbb);
      }
    }
  }

  // Create the branch instruction
  auto *LI = new LoadInst(allocaTy, flag, "innerval", newheaderbb);
  auto *Cmp = new ICmpInst(ICmpInst::ICMP_EQ, one8, LI);
  Cmp->insertAfter(LI);
  BranchInst::Create(innerheader, parentheader, Cmp, newheaderbb);

  // Update LoopInfo
  LoopInfo &loopinfo = getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
  PL->removeChildLoop(L);
  PL->addBasicBlockToLoop(newheaderbb, loopinfo);
  PL->moveToHeader(newheaderbb);

  return true;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<lotus::verification::transform::FlattenLoopsPass>
    X("flatten-loops", "Flatten nested loops into non-nested loops");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createFlattenLoopsPass() { return new FlattenLoopsPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
