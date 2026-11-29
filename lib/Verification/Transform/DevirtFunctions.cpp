//===-- DevirtFunctions.cpp - Sound closed indirect-call devirtualization ---===//
//
// Implements guarded/direct promotion for indirect calls whose target sets are
// closed. Deterministically orders candidate callees without relying on pointer
// hash addresses.
//
//===----------------------------------------------------------------------===//

#include "Verification/Transform/DevirtFunctions.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/CallPromotionUtils.h"

#include <algorithm>
#include <unordered_map>

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

namespace {

bool isIndirectCallSite(const CallBase &CB) {
  if (CB.isInlineAsm())
    return false;
  const Value *called = CB.getCalledOperand();
  if (!called)
    return false;
  return !isa<Function>(called->stripPointerCastsAndAliases());
}

void splitNullGuardForCallInst(CallInst *CI, CallInst *&nonNullCall) {
  nonNullCall = CI;
  if (!CI)
    return;
  Value *calledOp = CI->getCalledOperand();
  auto *ptrTy = dyn_cast<PointerType>(calledOp->getType());
  if (!ptrTy)
    return;

  Instruction *splitBefore = nullptr;
  auto *nullPtr = ConstantPointerNull::get(ptrTy);
  auto *cmpNull =
      new ICmpInst(CI, ICmpInst::ICMP_EQ, calledOp, nullPtr, "devirt.isnull");

  // Split after cmpNull so `else` executes original CI as non-null path, and
  // `then` calls null deref cleanly so NullDereference reports it.
  BasicBlock *origBB = CI->getParent();
  BasicBlock *contBB = origBB->splitBasicBlock(CI, "devirt.cont");
  origBB->getTerminator()->eraseFromParent();

  LLVMContext &ctx = origBB->getContext();
  Function *F = origBB->getParent();
  BasicBlock *nullBB = BasicBlock::Create(ctx, "devirt.null", F, contBB);
  BasicBlock *nonNullBB = BasicBlock::Create(ctx, "devirt.nonnull", F, contBB);
  BranchInst::Create(nullBB, nonNullBB, cmpNull, origBB);

  Instruction *nullCall = CI->clone();
  nullCall->insertBefore(BranchInst::Create(contBB, nullBB));

  CI->moveBefore(BranchInst::Create(contBB, nonNullBB));
  nonNullCall = CI;

  if (!CI->getType()->isVoidTy()) {
    auto *phi = PHINode::Create(CI->getType(), 2, "", contBB->getFirstNonPHI());
    CI->replaceAllUsesWith(phi);
    phi->addIncoming(nullCall, nullBB);
    phi->addIncoming(CI, nonNullBB);
  }
  (void)splitBefore;
}

} // namespace

bool devirtualizeIndirectCalls(Module &M,
                               const IndirectCallTargetResolver &resolver,
                               unsigned maxTargets, DevirtStats *stats) {
  if (!resolver || maxTargets == 0)
    return false;

  std::unordered_map<const Function *, unsigned> funcOrder;
  unsigned idx = 0;
  for (const Function &F : M)
    funcOrder.emplace(&F, idx++);

  std::vector<CallBase *> worklist;
  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    for (Instruction &I : instructions(F)) {
      if (auto *CB = dyn_cast<CallBase>(&I)) {
        if (isIndirectCallSite(*CB))
          worklist.push_back(CB);
      }
    }
  }

  bool changed = false;
  for (CallBase *CB : worklist) {
    if (!CB || !CB->getParent())
      continue;
    if (stats)
      ++stats->numIndirectCalls;

    std::vector<Function *> targets;
    bool isClosed = false;
    bool mayBeNull = true;
    if (!resolver(*CB, targets, isClosed, mayBeNull) || !isClosed ||
        targets.empty() || targets.size() > maxTargets) {
      if (stats)
        ++stats->numSkipped;
      continue;
    }

    // Deduplicate and order deterministically by module order + name.
    std::sort(targets.begin(), targets.end(),
              [&](const Function *a, const Function *b) {
                auto ia = funcOrder.find(a);
                auto ib = funcOrder.find(b);
                unsigned oa = (ia != funcOrder.end()) ? ia->second : ~0u;
                unsigned ob = (ib != funcOrder.end()) ? ib->second : ~0u;
                if (oa != ob)
                  return oa < ob;
                return a->getName() < b->getName();
              });
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());

    bool allLegal = true;
    for (Function *F : targets) {
      if (!F || F->isIntrinsic() || !llvm::isLegalToPromote(*CB, F)) {
        allLegal = false;
        break;
      }
    }
    if (!allLegal) {
      if (stats)
        ++stats->numSkipped;
      continue;
    }

    // For InvokeInst when called pointer might be null, keep guarded
    // promoteCallWithIfThenElse chain leaving original invoke in else.
    if (isa<InvokeInst>(CB) && mayBeNull) {
      for (Function *F : targets) {
        llvm::promoteCallWithIfThenElse(*CB, F);
      }
      changed = true;
      if (stats) {
        ++stats->numResolvedCalls;
        ++stats->numPromotedMulti;
      }
      continue;
    }

    CallBase *targetCB = CB;
    if (mayBeNull) {
      if (auto *CI = dyn_cast<CallInst>(CB)) {
        CallInst *nonNullCI = nullptr;
        splitNullGuardForCallInst(CI, nonNullCI);
        targetCB = nonNullCI;
      }
    }

    if (targets.size() == 1) {
      llvm::promoteCall(*targetCB, targets.front());
      changed = true;
      if (stats) {
        ++stats->numResolvedCalls;
        ++stats->numPromotedSingle;
      }
      continue;
    }

    for (size_t i = 0; i + 1 < targets.size(); ++i) {
      llvm::promoteCallWithIfThenElse(*targetCB, targets[i]);
    }
    llvm::promoteCall(*targetCB, targets.back());

    changed = true;
    if (stats) {
      ++stats->numResolvedCalls;
      ++stats->numPromotedMulti;
    }
  }

  return changed;
}

} // namespace transform
} // namespace verification
} // namespace lotus
