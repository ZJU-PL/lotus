#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/STLExtras.h"

#include "Optimization/Prefetch/PrefetchHints.h"

#include <algorithm>
#include <cassert>

namespace llvm {

namespace {

static bool searchAlgorithmImpl(
    Instruction *I, LoopInfo &LI, Loop *CurInstrLoop, Instruction *&Phi,
    SmallVector<Instruction *, 10> &Loads,
    SmallVector<Instruction *, 20> &Instrs,
    SmallVector<Instruction *, 10> &Phis,
    SmallPtrSetImpl<Instruction *> &SeenPhis,
    SmallPtrSetImpl<Instruction *> &SeenLoads,
    SmallVectorImpl<Instruction *> &WorkBuf) {
  bool PhiFound = false;
  Use *OperandList = I->getOperandList();
  Use *NumOfOperands = OperandList + I->getNumOperands();
  BasicBlock *CurBB = I->getParent();
  const size_t Base = WorkBuf.size();

  for (Use *op = OperandList; op < NumOfOperands; ++op) {
    Value *V = op->get();
    if (auto *CurOpIsPhiNode = dyn_cast<PHINode>(V)) {
      Phi = CurOpIsPhiNode;
      if (SeenPhis.insert(CurOpIsPhiNode).second)
        Phis.push_back(CurOpIsPhiNode);
      PhiFound = true;
    } else if (auto *curOperandIsLoad = dyn_cast<LoadInst>(V)) {
      if (SeenLoads.insert(curOperandIsLoad).second)
        Loads.push_back(curOperandIsLoad);
      WorkBuf.push_back(curOperandIsLoad);
    } else if (auto *OtherTypeInstr = dyn_cast<Instruction>(V)) {
      BasicBlock *OpBB = OtherTypeInstr->getParent();
      if (OpBB == CurBB || LI.getLoopFor(OpBB) == CurInstrLoop)
        WorkBuf.push_back(OtherTypeInstr);
    }
  }

  const size_t End = WorkBuf.size();
  for (size_t idx = Base; idx < End; ++idx) {
    Instruction *Next = WorkBuf[idx];
    Instrs.push_back(Next);
    Loop *NextLoop =
        (Next->getParent() == CurBB) ? CurInstrLoop
                                     : (isa<LoadInst>(Next)
                                            ? LI.getLoopFor(Next->getParent())
                                            : CurInstrLoop);
    searchAlgorithmImpl(Next, LI, NextLoop, Phi, Loads, Instrs, Phis, SeenPhis,
                        SeenLoads, WorkBuf);
    PhiFound = true;
  }
  WorkBuf.truncate(Base);
  return PhiFound;
}

static bool isDepImpl(Instruction *I, LoopInfo &LI, Loop *CurInstrLoop,
                      Instruction *&Phi,
                      SmallVector<Instruction *, 10> &DependentLoadsToCurLoad,
                      SmallVector<Instruction *, 20> &DependentInstrsToCurLoad,
                      SmallVector<Instruction *, 10> &Phis) {
  bool PhiFound = false;
  Use *OperandList = I->getOperandList();
  Use *NumOfOperands = OperandList + I->getNumOperands();
  BasicBlock *CurBB = I->getParent();

  for (Use *op = OperandList; op < NumOfOperands; ++op) {
    Value *V = op->get();
    if (auto *CurOpIsPhiNode = dyn_cast<PHINode>(V)) {
      BasicBlock *OpBB = CurOpIsPhiNode->getParent();
      if (OpBB == CurBB || LI.getLoopFor(OpBB) == CurInstrLoop) {
        Phi = CurOpIsPhiNode;
        DependentInstrsToCurLoad.push_back(CurOpIsPhiNode);
        Phis.push_back(CurOpIsPhiNode);
        PhiFound = true;
      }
    } else if (auto *curOperandIsLoad = dyn_cast<LoadInst>(V)) {
      BasicBlock *OpBB = curOperandIsLoad->getParent();
      if (OpBB == CurBB || LI.getLoopFor(OpBB) == CurInstrLoop) {
        DependentLoadsToCurLoad.push_back(curOperandIsLoad);
        DependentInstrsToCurLoad.push_back(curOperandIsLoad);
        if (isDepImpl(curOperandIsLoad, LI, CurInstrLoop, Phi,
                      DependentLoadsToCurLoad, DependentInstrsToCurLoad,
                      Phis)) {
          PhiFound = true;
        }
      }
    } else if (auto *OtherTypeInstr = dyn_cast<Instruction>(V)) {
      BasicBlock *OpBB = OtherTypeInstr->getParent();
      if (OpBB == CurBB || LI.getLoopFor(OpBB) == CurInstrLoop) {
        DependentInstrsToCurLoad.push_back(OtherTypeInstr);
        if (isDepImpl(OtherTypeInstr, LI, CurInstrLoop, Phi,
                      DependentLoadsToCurLoad, DependentInstrsToCurLoad,
                      Phis)) {
          PhiFound = true;
        }
      }
    }
  }
  return PhiFound;
}

static CmpInst *findCompareInstrForOp(Loop *L, Instruction *nextInd,
                                      unsigned ExpectedOpcode) {
  if (!nextInd || nextInd->getOpcode() != ExpectedOpcode)
    return nullptr;
  BasicBlock *B = L->getExitingBlock();
  if (!B)
    return nullptr;

  // Fast path: check nextInd's direct users first (usually 1-2 users).
  CmpInst *SingleMatch = nullptr;
  unsigned MatchCount = 0;
  for (User *U : nextInd->users()) {
    auto *CI = dyn_cast<CmpInst>(U);
    if (CI && CI->getParent() == B &&
        (CI->getOperand(0) == nextInd || CI->getOperand(1) == nextInd)) {
      SingleMatch = CI;
      if (++MatchCount > 1)
        break;
    }
  }
  if (MatchCount == 0)
    return nullptr;
  if (MatchCount == 1)
    return SingleMatch;

  // Multiple matching CmpInsts in B: preserve exact last-in-block selection.
  for (Instruction &Inst : llvm::reverse(*B)) {
    if (auto *CI = dyn_cast<CmpInst>(&Inst)) {
      if (CI->getOperand(0) == nextInd || CI->getOperand(1) == nextInd)
        return CI;
    }
  }
  return nullptr;
}

} // namespace

bool SWPrefetchingLLVMPass::SearchAlgorithm(
    Instruction *I, LoopInfo &LI, Instruction *&Phi,
    SmallVector<Instruction *, 10> &Loads,
    SmallVector<Instruction *, 20> &Instrs,
    SmallVector<Instruction *, 10> &Phis) {
  SmallPtrSet<Instruction *, 16> SeenPhis(Phis.begin(), Phis.end());
  SmallPtrSet<Instruction *, 16> SeenLoads(Loads.begin(), Loads.end());
  SmallVector<Instruction *, 32> WorkBuf;
  return searchAlgorithmImpl(I, LI, LI.getLoopFor(I->getParent()), Phi, Loads,
                             Instrs, Phis, SeenPhis, SeenLoads, WorkBuf);
}

bool SWPrefetchingLLVMPass::IsDep(
    Instruction *I, LoopInfo &LI, Instruction *&Phi,
    SmallVector<Instruction *, 10> &DependentLoadsToCurLoad,
    SmallVector<Instruction *, 20> &DependentInstrsToCurLoad,
    SmallVector<Instruction *, 10> &Phis) {
  return isDepImpl(I, LI, LI.getLoopFor(I->getParent()), Phi,
                   DependentLoadsToCurLoad, DependentInstrsToCurLoad, Phis);
}

ConstantInt *
SWPrefetchingLLVMPass::getValueAddedToIndVarInLoopIterxxx(Loop *L) {
  BasicBlock *B = L->getExitingBlock();
  if (!B)
    return nullptr;

  // Snapshot (CmpInst, predecessor instruction) pairs in reverse order before
  // any makeLoopInvariant hoisting can mutate *B.
  SmallVector<std::pair<CmpInst *, Instruction *>, 4> CmpPairs;
  Instruction *Prev = nullptr;
  for (Instruction &J : *B) {
    if (auto *CI = dyn_cast<CmpInst>(&J))
      CmpPairs.push_back({CI, Prev});
    Prev = &J;
  }

  bool Changed = false;
  for (auto It = CmpPairs.rbegin(), End = CmpPairs.rend(); It != End; ++It) {
    Instruction *AddI = It->second;
    if (AddI && AddI->getOpcode() == Instruction::Add) {
      if (L->makeLoopInvariant(AddI->getOperand(1), Changed)) {
        if (auto *constInt = dyn_cast<ConstantInt>(AddI->getOperand(1)))
          return constInt;
      }
      if (L->makeLoopInvariant(AddI->getOperand(0), Changed)) {
        if (auto *constInt = dyn_cast<ConstantInt>(AddI->getOperand(1)))
          return constInt;
      }
    }
  }
  return nullptr;
}

PHINode *SWPrefetchingLLVMPass::getCanonicalishInductionVariable(Loop *L) {
  BasicBlock *H = L->getHeader();
  BasicBlock *Incoming = nullptr;
  BasicBlock *Backedge = nullptr;
  pred_iterator PI = pred_begin(H);
  assert(PI != pred_end(H) && "Loop must have at least one backedge!");
  Backedge = *PI++;
  if (PI == pred_end(H))
    return nullptr;
  Incoming = *PI++;
  if (PI != pred_end(H))
    return nullptr;
  if (L->contains(Incoming)) {
    if (L->contains(Backedge))
      return nullptr;
    std::swap(Incoming, Backedge);
  } else if (!L->contains(Backedge)) {
    return nullptr;
  }
  for (BasicBlock::iterator I = H->begin(); isa<PHINode>(I); ++I) {
    PHINode *PN = cast<PHINode>(I);
    if (Instruction *Inc =
            dyn_cast<Instruction>(PN->getIncomingValueForBlock(Backedge))) {
      if (Inc->getOpcode() == Instruction::Add && Inc->getOperand(0) == PN &&
          isa<ConstantInt>(Inc->getOperand(1))) {
        return PN;
      }
    }
  }
  return nullptr;
}

Value *SWPrefetchingLLVMPass::getLoopEndCondxxx(Loop *L) {
  BasicBlock *B = L->getExitingBlock();
  if (!B)
    return nullptr;

  SmallVector<CmpInst *, 4> Cmps;
  for (Instruction &J : llvm::reverse(*B)) {
    if (auto *CI = dyn_cast<CmpInst>(&J))
      Cmps.push_back(CI);
  }

  bool Changed = false;
  for (CmpInst *CI : Cmps) {
    if (L->makeLoopInvariant(CI->getOperand(1), Changed))
      return CI->getOperand(1);
    if (L->makeLoopInvariant(CI->getOperand(0), Changed))
      return CI->getOperand(0);
  }
  return nullptr;
}

CmpInst *SWPrefetchingLLVMPass::getCompareInstrADD(Loop *L,
                                                   Instruction *nextInd) {
  return findCompareInstrForOp(L, nextInd, Instruction::Add);
}

CmpInst *
SWPrefetchingLLVMPass::getCompareInstrGetElememntPtr(Loop *L,
                                                     Instruction *nextInd) {
  return findCompareInstrForOp(L, nextInd, Instruction::GetElementPtr);
}

bool SWPrefetchingLLVMPass::CheckLoopCond(Loop *L) {
  BasicBlock *H = L->getHeader();
  pred_iterator PI = pred_begin(H);
  assert(PI != pred_end(H) && "Loop must have at least one backedge!");
  BasicBlock *Backedge = *PI++;
  if (PI == pred_end(H))
    return false;
  BasicBlock *Incoming = *PI++;
  if (PI != pred_end(H))
    return false;

  if (L->contains(Incoming)) {
    if (L->contains(Backedge))
      return false;
    std::swap(Incoming, Backedge);
  } else if (!L->contains(Backedge)) {
    return false;
  }
  return true;
}

Instruction *SWPrefetchingLLVMPass::GetIncomingValue(Loop *L,
                                                     Instruction *curPN) {
  BasicBlock *H = L->getHeader();
  BasicBlock *Backedge = *pred_begin(H);
  if (auto *PN = dyn_cast<PHINode>(curPN)) {
    if (PN->getParent() == H)
      return dyn_cast<Instruction>(PN->getIncomingValueForBlock(Backedge));
  }
  return nullptr;
}

ConstantInt *
SWPrefetchingLLVMPass::getValueAddedToIndVar(Loop *L, Instruction *nextInd) {
  bool Changed = false;
  if (L->makeLoopInvariant(nextInd->getOperand(1), Changed)) {
    if (auto *constInt = dyn_cast<ConstantInt>(nextInd->getOperand(1)))
      return constInt;
  }
  if (L->makeLoopInvariant(nextInd->getOperand(0), Changed)) {
    if (auto *constInt = dyn_cast<ConstantInt>(nextInd->getOperand(1)))
      return constInt;
  }
  return nullptr;
}

} // namespace llvm
