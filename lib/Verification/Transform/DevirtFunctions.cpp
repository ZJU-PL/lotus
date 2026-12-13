//===-- DevirtFunctions.cpp - Sound closed indirect-call devirtualization ---===//
//
// Implements guarded/direct promotion for indirect calls whose target sets are
// closed. Deterministically orders candidate callees without relying on pointer
// hash addresses.
//
//===----------------------------------------------------------------------===//

#include "Verification/Transform/DevirtFunctions.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/CallPromotionUtils.h"

#include <algorithm>
#include <utility>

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

void splitNullGuardForCallInst(CallInst *CI, CallInst *&nonNullCall,
                               CallInst *&nullCallOut, PHINode *&phiOut) {
  nonNullCall = CI;
  nullCallOut = nullptr;
  phiOut = nullptr;
  if (!CI)
    return;
  Value *calledOp = CI->getCalledOperand();
  auto *ptrTy = dyn_cast<PointerType>(calledOp->getType());
  if (!ptrTy)
    return;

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

  auto *nullCall = cast<CallInst>(CI->clone());
  nullCall->insertBefore(BranchInst::Create(contBB, nullBB));
  nullCallOut = nullCall;

  CI->moveBefore(BranchInst::Create(contBB, nonNullBB));
  nonNullCall = CI;

  if (!CI->getType()->isVoidTy()) {
    auto *phi = PHINode::Create(CI->getType(), 2, "", contBB->getFirstNonPHI());
    CI->replaceAllUsesWith(phi);
    phi->addIncoming(nullCall, nullBB);
    phi->addIncoming(CI, nonNullBB);
    phiOut = phi;
  }
}

} // namespace

bool devirtualizeIndirectCalls(Module &M,
                               const IndirectCallTargetResolver &resolver,
                               unsigned maxTargets, DevirtStats *stats,
                               const DerivedValueCallback &onDerivedValue) {
  if (!resolver || maxTargets == 0)
    return false;

  auto notifyIfThenElse = [&](CallBase &origCB, CallBase &newInst) {
    if (!onDerivedValue || origCB.getType()->isVoidTy())
      return;
    onDerivedValue(origCB, newInst);
    for (User *U : newInst.users()) {
      if (auto *UI = dyn_cast<Instruction>(U)) {
        onDerivedValue(origCB, *UI);
        if (isa<CastInst>(UI)) {
          for (User *U2 : UI->users()) {
            if (auto *UI2 = dyn_cast<Instruction>(U2))
              onDerivedValue(origCB, *UI2);
          }
        }
      }
    }
  };

  SmallVector<CallBase *, 32> worklist;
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
  if (worklist.empty())
    return false;

  // Build module function order lazily only if multi-target sorting is needed.
  DenseMap<const Function *, unsigned> funcOrder;
  bool funcOrderBuilt = false;
  auto ensureFuncOrder = [&]() {
    if (funcOrderBuilt)
      return;
    funcOrder.reserve(M.size());
    unsigned idx = 0;
    for (const Function &F : M)
      funcOrder.try_emplace(&F, idx++);
    funcOrderBuilt = true;
  };

  bool changed = false;
  std::vector<Function *> targets;
  SmallVector<std::pair<unsigned, Function *>, 16> orderedTargets;

  for (CallBase *CB : worklist) {
    if (!CB || !CB->getParent())
      continue;
    if (stats)
      ++stats->numIndirectCalls;

    targets.clear();
    bool isClosed = false;
    bool mayBeNull = true;
    if (!resolver(*CB, targets, isClosed, mayBeNull) || !isClosed ||
        targets.empty() || targets.size() > maxTargets) {
      if (stats)
        ++stats->numSkipped;
      continue;
    }

    // Deduplicate and order deterministically by module order + name.
    if (targets.size() > 1) {
      ensureFuncOrder();
      orderedTargets.clear();
      orderedTargets.reserve(targets.size());
      for (Function *F : targets) {
        auto it = funcOrder.find(F);
        unsigned ord = (it != funcOrder.end()) ? it->second : ~0u;
        orderedTargets.emplace_back(ord, F);
      }
      std::sort(orderedTargets.begin(), orderedTargets.end(),
                [](const std::pair<unsigned, Function *> &a,
                   const std::pair<unsigned, Function *> &b) {
                  if (a.first != b.first)
                    return a.first < b.first;
                  if (a.second == b.second)
                    return false;
                  if (!a.second)
                    return true;
                  if (!b.second)
                    return false;
                  return a.second->getName() < b.second->getName();
                });
      targets.clear();
      for (const auto &entry : orderedTargets) {
        if (targets.empty() || targets.back() != entry.second)
          targets.push_back(entry.second);
      }
    }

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
        CallBase &newInst = llvm::promoteCallWithIfThenElse(*CB, F);
        notifyIfThenElse(*CB, newInst);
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
        CallInst *nullCall = nullptr;
        PHINode *nullPHI = nullptr;
        splitNullGuardForCallInst(CI, nonNullCI, nullCall, nullPHI);
        targetCB = nonNullCI;
        if (onDerivedValue && !CI->getType()->isVoidTy()) {
          if (nullCall)
            onDerivedValue(*CB, *nullCall);
          if (nullPHI)
            onDerivedValue(*CB, *nullPHI);
        }
      }
    }

    if (targets.size() == 1) {
      CastInst *retBitCast = nullptr;
      llvm::promoteCall(*targetCB, targets.front(), &retBitCast);
      if (onDerivedValue && retBitCast)
        onDerivedValue(*CB, *retBitCast);
      changed = true;
      if (stats) {
        ++stats->numResolvedCalls;
        ++stats->numPromotedSingle;
      }
      continue;
    }

    for (size_t i = 0; i + 1 < targets.size(); ++i) {
      CallBase &newInst = llvm::promoteCallWithIfThenElse(*targetCB, targets[i]);
      notifyIfThenElse(*CB, newInst);
    }
    CastInst *retBitCast = nullptr;
    llvm::promoteCall(*targetCB, targets.back(), &retBitCast);
    if (onDerivedValue && retBitCast)
      onDerivedValue(*CB, *retBitCast);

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
