#include "Verification/Transform/BreakInfiniteLoops.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"

using namespace llvm;

namespace {

bool CloneMetadata(const Instruction *src, Instruction *dst) {
  if (src->hasMetadata()) {
    dst->copyMetadata(*src);
    return true;
  }
  return false;
}

bool loopHasAnyExit(const Loop *L) {
  for (const BasicBlock *BB : L->blocks()) {
    for (const BasicBlock *Succ : successors(BB)) {
      if (!L->contains(Succ))
        return true;
    }
  }
  return false;
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

char BreakInfiniteLoopsPass::ID = 0;

bool BreakInfiniteLoopsPass::runOnLoop(Loop *L, LPPassManager & /*LPM*/) {
  if (loopHasAnyExit(L))
    return false;

  // Found a syntactically infinite loop, like while(1){}
  // Break it by adding a conditional exit that never executes
  BasicBlock *header = L->getHeader();
  Function *F = header->getParent();
  Module *M = F->getParent();
  LLVMContext &Ctx = M->getContext();

  // Gather unique predecessor jumps to the header block
  SmallVector<std::pair<Instruction *, unsigned>, 8> to_change;
  SmallPtrSet<BasicBlock *, 8> seenPreds;
  for (BasicBlock *Pred : predecessors(header)) {
    if (!seenPreds.insert(Pred).second)
      continue;
    auto *TI = Pred->getTerminator();
    for (unsigned i = 0, e = TI->getNumSuccessors(); i < e; ++i) {
      if (TI->getSuccessor(i) == header)
        to_change.emplace_back(TI, i);
    }
  }

  // Create exit block
  BasicBlock *exitBB = BasicBlock::Create(Ctx, "inf.loop.exit", F);
  new UnreachableInst(Ctx, exitBB);

  // Reuse or create a module-level always-true constant global
  Type *i1Ty = Type::getInt1Ty(Ctx);
  GlobalVariable *trueGV = M->getGlobalVariable("always_true", /*AllowInternal=*/true);
  if (!trueGV || trueGV->getValueType() != i1Ty || !trueGV->isConstant()) {
    trueGV = new GlobalVariable(
        *M, i1Ty, true /*constant*/, GlobalVariable::PrivateLinkage,
        ConstantInt::getTrue(Ctx), "always_true");
  }

  BasicBlock *nb = BasicBlock::Create(Ctx, "break.inf.loop");
  LoadInst *LI = new LoadInst(i1Ty, trueGV, "always_true", nb);
  Instruction *HeaderTerm = header->getTerminator();
  CloneMetadata(HeaderTerm, LI);

  auto *Br = BranchInst::Create(header, exitBB, LI, nb);
  CloneMetadata(HeaderTerm, Br);

  // Insert the new block before header
  nb->insertInto(F, header);

  // Change the jump instructions
  for (auto &pr : to_change) {
    pr.first->setSuccessor(pr.second, nb);
  }

  // Update LoopInfo
  LoopInfo &LoopInfo = getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
  L->addBasicBlockToLoop(nb, LoopInfo);
  L->moveToHeader(nb);

  return true;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<
    lotus::verification::transform::BreakInfiniteLoopsPass>
    X("break-infinite-loops",
      "Transform loops that have no exit to loops that have an exit");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createBreakInfiniteLoopsPass() {
  return new BreakInfiniteLoopsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
