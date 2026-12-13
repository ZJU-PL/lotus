//===- ElimPhi.cpp - Convert SSA PHIs to stores/loads ----------*- C++ -*-===//
// This file transforms PHI nodes into explicit memory operations,
// yielding IR that is no longer in SSA form (useful for visualisation
// or certain back-ends; never run this late in the real LLVM pipeline).
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Pass.h"
#include "llvm/Support/Debug.h"
// #include "llvm/Support/raw_ostream.h"

#define DEBUG_TYPE "elim-phi"

using namespace llvm;

namespace {

class EliminatePHIPass : public PassInfoMixin<EliminatePHIPass> {
  DenseMap<PHINode *, AllocaInst *> SlotForPhi;

  /* Create (or reuse) the stack slot that will represent the PHI and
     replace all uses of the PHI with a load in the PHI block. */
  AllocaInst *materialiseSlot(PHINode *PN, IRBuilder<> &EntryBuilder,
                              Instruction *FirstNonPhi, IRBuilder<> &Builder) {
    auto It = SlotForPhi.find(PN);
    if (It != SlotForPhi.end())
      return It->second;

    AllocaInst *AI = EntryBuilder.CreateAlloca(
        PN->getType(), nullptr,
        PN->hasName() ? PN->getName() + ".slot" : "phi.slot");

    /* Insert a load right after the last PHI in the PHI block. */
    Builder.SetInsertPoint(FirstNonPhi);
    LoadInst *Ld = Builder.CreateLoad(
        PN->getType(), AI, PN->hasName() ? PN->getName() + ".val" : "phi.val");
    PN->replaceAllUsesWith(Ld);

    SlotForPhi[PN] = AI;
    return AI;
  }

  /* Ensure the edge PredBB -> SuccBB is split so we can safely insert a store.
     Returns the block we should insert into (either PredBB or the new one). */
  BasicBlock *ensureEdgeForStore(BasicBlock *PredBB, BasicBlock *SuccBB,
                                 unsigned SuccIdx) {
    auto *TI = PredBB->getTerminator();

    /* An edge is critical if the predecessor has >1 successor and the successor
       has >1 predecessor. */
    bool Critical =
        (TI->getNumSuccessors() > 1) && !SuccBB->getSinglePredecessor();

    if (!Critical)
      return PredBB; // we can insert the store *before* the terminator

    LLVM_DEBUG(dbgs() << "  splitting critical edge " << PredBB->getName()
                      << " -> " << SuccBB->getName() << '\n');

    Function *F = PredBB->getParent();
    BasicBlock *EdgeBB =
        BasicBlock::Create(F->getContext(), "phi.store", F, SuccBB);
    IRBuilder<> B(EdgeBB);
    B.CreateBr(SuccBB);

    TI->setSuccessor(SuccIdx, EdgeBB);
    return EdgeBB;
  }

public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
    if (F.isDeclaration() || F.empty())
      return PreservedAnalyses::all();

    bool Changed = false;
    SlotForPhi.clear();

    // Conservative safety check: this transform currently handles only
    // predecessor edges from BranchInst terminators.
    SmallVector<BasicBlock *, 16> PhiBlocks;
    for (auto &BB : F)
      if (isa<PHINode>(BB.begin()))
        PhiBlocks.push_back(&BB);

    if (PhiBlocks.empty())
      return PreservedAnalyses::all();

    for (BasicBlock *SuccBB : PhiBlocks) {
      for (BasicBlock *PredBB : predecessors(SuccBB)) {
        if (!isa<BranchInst>(PredBB->getTerminator())) {
          LLVM_DEBUG(dbgs()
                     << "  skipping elim-phi for function " << F.getName()
                     << ": unsupported non-branch predecessor edge\n");
          return PreservedAnalyses::all();
        }
      }
    }

    // Cache each PHI block's first non-PHI insertion point once to avoid
    // O(#PHIs^2) scans in materialiseSlot().
    DenseMap<BasicBlock *, Instruction *> FirstNonPhiMap;
    FirstNonPhiMap.reserve(PhiBlocks.size());
    for (BasicBlock *SuccBB : PhiBlocks)
      FirstNonPhiMap[SuccBB] = SuccBB->getFirstNonPHI();

    IRBuilder<> EntryBuilder(&*F.getEntryBlock().getFirstInsertionPt());
    IRBuilder<> LoadBuilder(F.getContext());

    /* Collect only branch terminators that feed a PHI block (iterator
       invalidation safety). */
    SmallVector<BranchInst *, 16> WorkList;
    for (auto &BB : F) {
      auto *BI = dyn_cast<BranchInst>(BB.getTerminator());
      if (!BI)
        continue;
      for (BasicBlock *SuccBB : BI->successors()) {
        if (isa<PHINode>(SuccBB->begin())) {
          WorkList.push_back(BI);
          break;
        }
      }
    }

    SmallVector<PHINode *, 16> Phis;
    for (BranchInst *BI : WorkList) {
      BasicBlock *PredBB = BI->getParent();
      for (unsigned i = 0, e = BI->getNumSuccessors(); i != e; ++i) {
        BasicBlock *SuccBB = BI->getSuccessor(i);
        if (!isa<PHINode>(SuccBB->begin()))
          continue; // nothing to do

        /* Choose the block in which we will emit the store(s). */
        BasicBlock *StoreBB = ensureEdgeForStore(PredBB, SuccBB, i);
        IRBuilder<> StoreBuilder(StoreBB == PredBB
                                     ? static_cast<Instruction *>(BI)
                                     : &*StoreBB->getFirstInsertionPt());

        Instruction *FirstNonPhi = FirstNonPhiMap[SuccBB];

        /* Rewrite every PHI in the successor. */
        Phis.clear();
        for (PHINode &PN : SuccBB->phis())
          Phis.push_back(&PN);

        for (PHINode *PN : Phis) {
          AllocaInst *Slot =
              materialiseSlot(PN, EntryBuilder, FirstNonPhi, LoadBuilder);
          int Idx = PN->getBasicBlockIndex(PredBB);
          Value *Incoming = PN->getIncomingValue(Idx);
          StoreBuilder.CreateStore(Incoming, Slot);
          PN->removeIncomingValue(Idx, /*DeletePHIIfEmpty=*/false);
          Changed = true;
        }
      }
    }

    /* Any PHI that has lost all incoming edges can now be deleted. */
    SmallVector<PHINode *, 16> DeadPhis;
    for (BasicBlock *BB : PhiBlocks)
      for (PHINode &PN : BB->phis())
        if (PN.getNumIncomingValues() == 0)
          DeadPhis.push_back(&PN);
    for (PHINode *PN : DeadPhis)
      PN->eraseFromParent();

    return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
  }
};

} // end anonymous namespace

//===----------------------------------------------------------------------===//
//                     Pass registration glue
//===----------------------------------------------------------------------===//

/* --- Legacy Pass Manager (opt -elim-phi) --------------------------------- */
namespace {
struct LegacyEliminatePHIPass : public FunctionPass {
  static char ID;
  LegacyEliminatePHIPass() : FunctionPass(ID) {}

  bool runOnFunction(Function &F) override {
    EliminatePHIPass Impl;
    FunctionAnalysisManager DummyFAM;
    PreservedAnalyses PA = Impl.run(F, DummyFAM);
    return !PA.areAllPreserved();
  }
};
} // end anonymous namespace

char LegacyEliminatePHIPass::ID = 0;
static RegisterPass<LegacyEliminatePHIPass>
    X("elim-phi", "Eliminate PHI nodes (non-SSA transform)");

FunctionPass *createEliminatePHIPass() {
  return new LegacyEliminatePHIPass();
}
