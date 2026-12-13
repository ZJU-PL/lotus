//===-- VerificationPreprocess.cpp - Verification IR preprocessing ----------===//
//
// Canonicalizes LLVM IR before Plasma and SymAbsAI analysis while preserving
// program semantics (with opt-out via --no-preprocess).
//
//===----------------------------------------------------------------------===//

#include "Verification/Transform/VerificationPreprocess.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Alias/UnificationBased/seadsa/CompleteCallGraph.hh"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "Alias/UnificationBased/seadsa/Graph.hh"
#include "Transform/MergeGEP.h"
#include "Transform/RemoveUnreachableBlocks.h"
#include "Transform/SimplifyExtractValue.h"
#include "Transform/SimplifyInsertValue.h"
#include "Verification/Transform/DevirtFunctions.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar/LoopPassManager.h"
#include "llvm/Transforms/Utils/CallPromotionUtils.h"
#include "llvm/Transforms/Utils/LCSSA.h"
#include "llvm/Transforms/Utils/LoopPeel.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"

#include <algorithm>
#include <utility>
#include <vector>

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

namespace {

bool isAliasAnalysisOff(StringRef variant) {
  StringRef v = variant.trim();
  return v.equals_insensitive("off") || v.equals_insensitive("none") ||
         v.equals_insensitive("false");
}

bool isDefinitelyNonNullPtrImpl(const Value *V, const DataLayout &DL,
                                DenseMap<const Value *, bool> &Memo,
                                SmallPtrSetImpl<const Value *> &Visiting,
                                unsigned depth) {
  if (!V || !V->getType()->isPointerTy() || depth > 8)
    return false;
  auto It = Memo.find(V);
  if (It != Memo.end())
    return It->second;
  if (!Visiting.insert(V).second)
    return false;

  bool Result = false;
  if (isa<AllocaInst>(V)) {
    Result = true;
  } else if (const auto *GV = dyn_cast<GlobalValue>(V)) {
    Result = !GV->hasExternalWeakLinkage();
  } else if (const auto *Arg = dyn_cast<Argument>(V)) {
    Result = Arg->hasNonNullAttr() || Arg->getDereferenceableBytes() > 0;
  } else if (const auto *CB = dyn_cast<CallBase>(V)) {
    Result = CB->hasRetAttr(Attribute::NonNull) ||
             CB->getRetDereferenceableBytes() > 0;
  } else if (const auto *BC = dyn_cast<BitCastOperator>(V)) {
    Result = isDefinitelyNonNullPtrImpl(BC->getOperand(0), DL, Memo, Visiting,
                                        depth + 1);
  } else if (const auto *ASC = dyn_cast<AddrSpaceCastOperator>(V)) {
    Result = isDefinitelyNonNullPtrImpl(ASC->getOperand(0), DL, Memo, Visiting,
                                        depth + 1);
  } else if (const auto *GEP = dyn_cast<GEPOperator>(V)) {
    if (GEP->hasAllZeroIndices() || GEP->isInBounds()) {
      Result = isDefinitelyNonNullPtrImpl(GEP->getPointerOperand(), DL, Memo,
                                          Visiting, depth + 1);
    }
  } else if (const auto *Sel = dyn_cast<SelectInst>(V)) {
    Result = isDefinitelyNonNullPtrImpl(Sel->getTrueValue(), DL, Memo, Visiting,
                                        depth + 1) &&
             isDefinitelyNonNullPtrImpl(Sel->getFalseValue(), DL, Memo,
                                        Visiting, depth + 1);
  } else if (const auto *Phi = dyn_cast<PHINode>(V)) {
    const unsigned NumIn = Phi->getNumIncomingValues();
    if (NumIn > 0) {
      Result = true;
      for (unsigned i = 0; i < NumIn; ++i) {
        if (!isDefinitelyNonNullPtrImpl(Phi->getIncomingValue(i), DL, Memo,
                                        Visiting, depth + 1)) {
          Result = false;
          break;
        }
      }
    }
  }

  if (!Result) {
    Result = llvm::isKnownNonZero(V, DL);
  }

  Visiting.erase(V);
  // Only cache results computed without hitting the depth cap or an active
  // cycle so shallower queries don't pollute deeper ones.
  if (depth == 0 || Result)
    Memo[V] = Result;
  return Result;
}

bool isDefinitelyNonNullPtr(const Value *V, const DataLayout &DL,
                            DenseMap<const Value *, bool> &Memo) {
  SmallPtrSet<const Value *, 16> Visiting;
  return isDefinitelyNonNullPtrImpl(V, DL, Memo, Visiting, 0);
}

bool hasAnyIndirectCallSite(const Module &M) {
  for (const Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    for (const Instruction &I : instructions(F)) {
      const auto *CB = dyn_cast<CallBase>(&I);
      if (!CB || CB->isInlineAsm())
        continue;
      const Value *Called = CB->getCalledOperand();
      if (Called && !isa<Function>(Called->stripPointerCastsAndAliases()))
        return true;
    }
  }
  return false;
}

struct CtorEntry {
  uint32_t priority = 65535;
  Function *fn = nullptr;
};

bool parseCtorArray(GlobalVariable *gv, SmallVectorImpl<CtorEntry> &out) {
  if (!gv || !gv->hasInitializer())
    return true;
  Constant *init = gv->getInitializer();
  if (isa<ConstantAggregateZero>(init))
    return true;
  auto *arrTy = dyn_cast<ArrayType>(init->getType());
  if (!arrTy)
    return false;
  out.reserve(out.size() + arrTy->getNumElements());
  for (unsigned i = 0, e = arrTy->getNumElements(); i < e; ++i) {
    Constant *elem = init->getAggregateElement(i);
    if (!elem || !elem->getType()->isStructTy() ||
        elem->getType()->getStructNumElements() < 2) {
      return false;
    }
    auto *prioCI = dyn_cast_or_null<ConstantInt>(elem->getAggregateElement(0u));
    Constant *rawFn = elem->getAggregateElement(1);
    if (!prioCI || !rawFn)
      return false;
    if (isa<ConstantPointerNull>(rawFn) || isa<UndefValue>(rawFn))
      continue;
    Function *fn = dyn_cast<Function>(rawFn->stripPointerCasts());
    if (!fn || fn->isDeclaration() || fn->isVarArg() || !fn->arg_empty() ||
        !fn->getReturnType()->isVoidTy()) {
      return false;
    }
    if (elem->getType()->getStructNumElements() >= 3) {
      Constant *data = elem->getAggregateElement(2);
      if (data && !isa<ConstantPointerNull>(data) && !isa<UndefValue>(data))
        return false;
    }
    out.push_back({static_cast<uint32_t>(prioCI->getZExtValue()), fn});
  }
  return true;
}

bool lowerGlobalCtorsDtorsSafely(Module &M) {
  GlobalVariable *ctorsVar = M.getNamedGlobal("llvm.global_ctors");
  GlobalVariable *dtorsVar = M.getNamedGlobal("llvm.global_dtors");
  if (!ctorsVar && !dtorsVar)
    return false;

  Function *mainFn = M.getFunction("main");
  if (!mainFn || mainFn->isDeclaration() || mainFn->empty())
    return false;

  SmallVector<CtorEntry, 8> ctors, dtors;
  if (!parseCtorArray(ctorsVar, ctors) || !parseCtorArray(dtorsVar, dtors))
    return false;

  std::stable_sort(ctors.begin(), ctors.end(),
                   [](const CtorEntry &a, const CtorEntry &b) {
                     return a.priority < b.priority;
                   });
  std::stable_sort(dtors.begin(), dtors.end(),
                   [](const CtorEntry &a, const CtorEntry &b) {
                     return a.priority > b.priority;
                   });

  bool changed = false;
  if (!ctors.empty()) {
    Instruction *entryPt =
        mainFn->getEntryBlock().getFirstNonPHIOrDbgOrLifetime();
    if (!entryPt)
      entryPt = mainFn->getEntryBlock().getTerminator();
    if (entryPt) {
      for (const CtorEntry &c : ctors) {
        auto *call = CallInst::Create(c.fn->getFunctionType(), c.fn, "", entryPt);
        call->setDebugLoc(entryPt->getDebugLoc());
      }
      changed = true;
    }
  }

  if (!dtors.empty()) {
    SmallVector<Instruction *, 16> dtorPoints;
    for (BasicBlock &BB : *mainFn) {
      if (auto *RI = dyn_cast<ReturnInst>(BB.getTerminator()))
        dtorPoints.push_back(RI);
    }
    if (Function *exitFn = M.getFunction("exit")) {
      for (User *U : exitFn->users()) {
        auto *CI = dyn_cast<CallInst>(U);
        if (!CI || CI->getCalledFunction() != exitFn)
          continue;
        Function *parentFn = CI->getFunction();
        if (!parentFn || parentFn->isDeclaration())
          continue;
        dtorPoints.push_back(CI);
      }
    }
    for (Instruction *pt : dtorPoints) {
      for (const CtorEntry &d : dtors) {
        auto *call = CallInst::Create(d.fn->getFunctionType(), d.fn, "", pt);
        call->setDebugLoc(pt->getDebugLoc());
      }
      changed = true;
    }
  }

  if (ctorsVar) {
    if (ctorsVar->use_empty())
      ctorsVar->eraseFromParent();
    else
      ctorsVar->setName("llvm.global_ctors_lowered");
    changed = true;
  }
  if (dtorsVar) {
    if (dtorsVar->use_empty())
      dtorsVar->eraseFromParent();
    else
      dtorsVar->setName("llvm.global_dtors_lowered");
    changed = true;
  }

  return changed;
}

inline bool hasNonCalleeConstantExprOperand(const Instruction &I) {
  if (const auto *CB = dyn_cast<CallBase>(&I)) {
    if (CB->isInlineAsm())
      return false;
    for (unsigned k = 0, e = I.getNumOperands(); k < e; ++k) {
      if (CB->isCallee(&I.getOperandUse(k)))
        continue;
      if (isa_and_nonnull<ConstantExpr>(I.getOperand(k)))
        return true;
    }
    return false;
  }
  for (const Use &U : I.operands()) {
    if (isa_and_nonnull<ConstantExpr>(U.get()))
      return true;
  }
  return false;
}

bool lowerConstantExprsSafely(Module &M) {
  bool changed = false;

  // Promote direct calls through ConstantExpr bitcasts when legal.
  SmallVector<std::pair<CallBase *, Function *>, 16> ceCalls;
  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    for (Instruction &I : instructions(F)) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!CB || CB->isInlineAsm() || CB->getCalledFunction())
        continue;
      if (auto *ce = dyn_cast_or_null<ConstantExpr>(CB->getCalledOperand())) {
        if (auto *target =
                dyn_cast<Function>(ce->stripPointerCastsAndAliases())) {
          if (!target->isIntrinsic() && llvm::isLegalToPromote(*CB, target))
            ceCalls.emplace_back(CB, target);
        }
      }
    }
  }
  for (const auto &entry : ceCalls) {
    llvm::promoteCall(*entry.first, entry.second);
    changed = true;
  }

  // Lower ConstantExpr operands inside normal instructions and PHIs.
  // Only enqueue instructions that actually contain ConstantExpr operands,
  // avoiding inserting all instructions into a std::set.
  SmallVector<Instruction *, 32> worklist;
  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    worklist.clear();
    for (Instruction &I : instructions(F)) {
      if (!I.isEHPad() && hasNonCalleeConstantExprOperand(I))
        worklist.push_back(&I);
    }

    while (!worklist.empty()) {
      Instruction *I = worklist.pop_back_val();

      if (auto *phi = dyn_cast<PHINode>(I)) {
        SmallDenseMap<std::pair<ConstantExpr *, BasicBlock *>, Instruction *, 4>
            incomeCache;
        for (unsigned k = 0, e = phi->getNumIncomingValues(); k < e; ++k) {
          auto *ce = dyn_cast_or_null<ConstantExpr>(phi->getIncomingValue(k));
          if (!ce)
            continue;
          BasicBlock *predBB = phi->getIncomingBlock(k);
          auto key = std::make_pair(ce, predBB);
          auto it = incomeCache.find(key);
          Instruction *inst = (it != incomeCache.end()) ? it->second : nullptr;
          if (!inst) {
            inst = ce->getAsInstruction();
            if (!inst)
              continue;
            inst->insertBefore(predBB->getTerminator());
            inst->setDebugLoc(phi->getDebugLoc());
            incomeCache.try_emplace(key, inst);
            if (!inst->isEHPad() && hasNonCalleeConstantExprOperand(*inst))
              worklist.push_back(inst);
          }
          phi->setIncomingValue(k, inst);
          changed = true;
        }
        continue;
      }

      auto *CB = dyn_cast<CallBase>(I);
      if (CB && CB->isInlineAsm())
        continue;

      for (unsigned k = 0, e = I->getNumOperands(); k < e; ++k) {
        if (CB && CB->isCallee(&I->getOperandUse(k)))
          continue;
        auto *ce = dyn_cast_or_null<ConstantExpr>(I->getOperand(k));
        if (!ce)
          continue;
        Instruction *newInst = ce->getAsInstruction();
        if (!newInst)
          continue;
        newInst->insertBefore(I);
        newInst->setDebugLoc(I->getDebugLoc());
        I->setOperand(k, newInst);
        if (!newInst->isEHPad() && hasNonCalleeConstantExprOperand(*newInst))
          worklist.push_back(newInst);
        changed = true;
      }
    }
  }

  return changed;
}

bool lowerUnsignedICmpExprs(Module &M) {
  bool changed = false;
  SmallVector<ICmpInst *, 16> work;
  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    work.clear();
    for (Instruction &I : instructions(F)) {
      if (auto *CI = dyn_cast<ICmpInst>(&I)) {
        if (CI->getPredicate() == ICmpInst::ICMP_ULT &&
            CI->getOperand(0)->getType()->isIntegerTy() &&
            CI->getOperand(0)->getType()->getIntegerBitWidth() <= 64) {
          work.push_back(CI);
        }
      }
    }
    for (ICmpInst *CI : work) {
      auto *bo = dyn_cast<BinaryOperator>(CI->getOperand(0));
      if (!bo || bo->getOpcode() != Instruction::Add)
        continue;
      auto *offCI = dyn_cast<ConstantInt>(bo->getOperand(1));
      auto *spanCI = dyn_cast<ConstantInt>(CI->getOperand(1));
      if (!offCI || !spanCI)
        continue;
      // Only rewrite small non-overflowing signed ranges safely.
      if (offCI->getBitWidth() < 2 || spanCI->getBitWidth() > 64)
        continue;
      const int64_t lo = -offCI->getSExtValue();
      const int64_t span = spanCI->getSExtValue();
      if (span < 0 || lo < -1000000000LL || lo > 1000000000LL ||
          span > 1000000000LL)
        continue;
      Value *x = bo->getOperand(0);
      Type *ty = x->getType();
      auto *loVal = ConstantInt::getSigned(ty, lo);
      auto *hiVal = ConstantInt::getSigned(ty, lo + span);
      auto *cLo =
          new ICmpInst(CI, ICmpInst::ICMP_SGE, x, loVal, "ulower.ge");
      auto *cHi =
          new ICmpInst(CI, ICmpInst::ICMP_SLT, x, hiVal, "ulower.lt");
      auto *andInst =
          BinaryOperator::CreateAnd(cLo, cHi, "ulower.inrange", CI);
      cLo->setDebugLoc(CI->getDebugLoc());
      cHi->setDebugLoc(CI->getDebugLoc());
      andInst->setDebugLoc(CI->getDebugLoc());
      CI->replaceAllUsesWith(andInst);
      CI->eraseFromParent();
      changed = true;
    }
  }
  return changed;
}

bool lowerWithOverflowIntrinsics(Module &M) {
  SmallVector<IntrinsicInst *, 16> work;
  for (Function &F : M) {
    if (!F.isIntrinsic() || F.use_empty())
      continue;
    switch (F.getIntrinsicID()) {
    case Intrinsic::sadd_with_overflow:
    case Intrinsic::uadd_with_overflow:
    case Intrinsic::ssub_with_overflow:
    case Intrinsic::usub_with_overflow:
    case Intrinsic::smul_with_overflow:
    case Intrinsic::umul_with_overflow:
      for (User *U : F.users()) {
        auto *II = dyn_cast<IntrinsicInst>(U);
        if (!II || !II->getParent() || II->getFunction()->isDeclaration())
          continue;
        Type *ArgTy = II->getArgOperand(0)->getType();
        if (ArgTy->isIntegerTy() && ArgTy->getIntegerBitWidth() <= 64)
          work.push_back(II);
      }
      break;
    default:
      break;
    }
  }
  if (work.empty())
    return false;

  bool changed = false;
  for (IntrinsicInst *II : work) {
    Value *a = II->getArgOperand(0);
    Value *b = II->getArgOperand(1);
    auto *intTy = dyn_cast<IntegerType>(a->getType());
    if (!intTy)
      continue;
    const unsigned bw = intTy->getBitWidth();
    IRBuilder<> B(II);
    Value *resVal = nullptr;
    Value *ovfVal = nullptr;
    Value *zero = ConstantInt::get(intTy, 0);

    switch (II->getIntrinsicID()) {
    case Intrinsic::uadd_with_overflow:
      resVal = B.CreateAdd(a, b, "uadd.val");
      ovfVal = B.CreateICmpULT(resVal, a, "uadd.ovf");
      break;
    case Intrinsic::sadd_with_overflow: {
      resVal = B.CreateAdd(a, b, "sadd.val");
      Value *aNeg = B.CreateICmpSLT(a, zero);
      Value *bNeg = B.CreateICmpSLT(b, zero);
      Value *rNeg = B.CreateICmpSLT(resVal, zero);
      ovfVal = B.CreateAnd(B.CreateICmpEQ(aNeg, bNeg),
                           B.CreateICmpNE(rNeg, aNeg), "sadd.ovf");
      break;
    }
    case Intrinsic::usub_with_overflow:
      resVal = B.CreateSub(a, b, "usub.val");
      ovfVal = B.CreateICmpULT(a, b, "usub.ovf");
      break;
    case Intrinsic::ssub_with_overflow: {
      resVal = B.CreateSub(a, b, "ssub.val");
      Value *aNeg = B.CreateICmpSLT(a, zero);
      Value *bNeg = B.CreateICmpSLT(b, zero);
      Value *rNeg = B.CreateICmpSLT(resVal, zero);
      ovfVal = B.CreateAnd(B.CreateICmpNE(aNeg, bNeg),
                           B.CreateICmpNE(rNeg, aNeg), "ssub.ovf");
      break;
    }
    case Intrinsic::umul_with_overflow: {
      resVal = B.CreateMul(a, b, "umul.val");
      BasicBlock *curBB = II->getParent();
      BasicBlock *contBB = curBB->splitBasicBlock(II, "umul.cont");
      curBB->getTerminator()->eraseFromParent();
      Function *fn = curBB->getParent();
      LLVMContext &ctx = curBB->getContext();
      BasicBlock *nzBB = BasicBlock::Create(ctx, "umul.nz", fn, contBB);
      IRBuilder<> CB(curBB);
      Value *bNonZero = CB.CreateICmpNE(b, zero, "umul.bnz");
      CB.CreateCondBr(bNonZero, nzBB, contBB);
      IRBuilder<> NZB(nzBB);
      Value *quot = NZB.CreateUDiv(resVal, b, "umul.quot");
      Value *nzOvf = NZB.CreateICmpNE(quot, a, "umul.ovf.nz");
      NZB.CreateBr(contBB);
      PHINode *phi = PHINode::Create(B.getInt1Ty(), 2, "umul.ovf", II);
      phi->addIncoming(B.getFalse(), curBB);
      phi->addIncoming(nzOvf, nzBB);
      ovfVal = phi;
      break;
    }
    case Intrinsic::smul_with_overflow: {
      resVal = B.CreateMul(a, b, "smul.val");
      BasicBlock *curBB = II->getParent();
      BasicBlock *contBB = curBB->splitBasicBlock(II, "smul.cont");
      curBB->getTerminator()->eraseFromParent();
      Function *fn = curBB->getParent();
      LLVMContext &ctx = curBB->getContext();
      BasicBlock *checkMinBB =
          BasicBlock::Create(ctx, "smul.checkmin", fn, contBB);
      BasicBlock *divBB = BasicBlock::Create(ctx, "smul.div", fn, contBB);

      IRBuilder<> CB(curBB);
      Value *eitherZero =
          CB.CreateOr(CB.CreateICmpEQ(a, zero), CB.CreateICmpEQ(b, zero));
      CB.CreateCondBr(eitherZero, contBB, checkMinBB);

      IRBuilder<> MB(checkMinBB);
      Value *minSigned =
          ConstantInt::get(intTy, APInt::getSignedMinValue(bw));
      Value *minusOne = ConstantInt::getAllOnesValue(intTy);
      Value *isMinMulNegOne = MB.CreateOr(
          MB.CreateAnd(MB.CreateICmpEQ(a, minSigned),
                       MB.CreateICmpEQ(b, minusOne)),
          MB.CreateAnd(MB.CreateICmpEQ(b, minSigned),
                       MB.CreateICmpEQ(a, minusOne)));
      MB.CreateCondBr(isMinMulNegOne, contBB, divBB);

      IRBuilder<> DB(divBB);
      Value *quot = DB.CreateSDiv(resVal, b, "smul.quot");
      Value *divOvf = DB.CreateICmpNE(quot, a, "smul.ovf.div");
      DB.CreateBr(contBB);

      PHINode *phi = PHINode::Create(B.getInt1Ty(), 3, "smul.ovf", II);
      phi->addIncoming(B.getFalse(), curBB);
      phi->addIncoming(B.getTrue(), checkMinBB);
      phi->addIncoming(divOvf, divBB);
      ovfVal = phi;
      break;
    }
    default:
      break;
    }

    if (!resVal || !ovfVal)
      continue;

    SmallVector<ExtractValueInst *, 4> evs;
    bool hasOtherUsers = false;
    for (User *U : II->users()) {
      if (auto *EV = dyn_cast<ExtractValueInst>(U)) {
        if (EV->getNumIndices() == 1 && (*EV->idx_begin() == 0 || *EV->idx_begin() == 1)) {
          evs.push_back(EV);
          continue;
        }
      }
      hasOtherUsers = true;
    }
    for (ExtractValueInst *EV : evs) {
      EV->replaceAllUsesWith((*EV->idx_begin() == 0) ? resVal : ovfVal);
      EV->eraseFromParent();
    }
    if (!hasOtherUsers) {
      II->eraseFromParent();
    } else {
      IRBuilder<> RB(II);
      Value *agg = UndefValue::get(II->getType());
      agg = RB.CreateInsertValue(agg, resVal, {0});
      agg = RB.CreateInsertValue(agg, ovfVal, {1});
      II->replaceAllUsesWith(agg);
      II->eraseFromParent();
    }
    changed = true;
  }

  return changed;
}

struct SharedPassAnalyses {
  PassBuilder PB;
  LoopAnalysisManager LAM;
  FunctionAnalysisManager FAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;

  SharedPassAnalyses() {
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  }
};

bool peelEligibleLoops(Module &M, FunctionAnalysisManager &FAM) {
  bool changed = false;
  SmallVector<Loop *, 8> candidates;
  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    auto &LI = FAM.getResult<LoopAnalysis>(F);
    if (LI.empty())
      continue;

    candidates.clear();
    for (Loop *L : LI) {
      if (!L || L->getBlocks().size() > 8)
        continue;
      if (!L->isLoopSimplifyForm() || !llvm::canPeel(L))
        continue;
      candidates.push_back(L);
    }
    if (candidates.empty())
      continue;

    auto &DT = FAM.getResult<DominatorTreeAnalysis>(F);
    auto &SE = FAM.getResult<ScalarEvolutionAnalysis>(F);
    auto &AC = FAM.getResult<AssumptionAnalysis>(F);
    for (Loop *L : candidates) {
      if (llvm::peelLoop(L, /*PeelCount=*/1, &LI, &SE, DT, &AC,
                         /*PreserveLCSSA=*/true)) {
        changed = true;
      }
    }
  }
  return changed;
}

} // namespace

bool preprocessVerificationModule(
    Module &M, const VerificationPreprocessOptions &opts,
    lotus::AliasAnalysisWrapper *AA,
    std::shared_ptr<lotus::AliasAnalysisWrapper> *outReusableAA) {
  if (outReusableAA)
    outReusableAA->reset();
  if (!opts.enable)
    return false;

  if (!M.isMaterialized()) {
    if (Error err = M.materializeAll()) {
      consumeError(std::move(err));
      return false;
    }
  }

  bool changed = false;

  // 1. Strip optnone so mem2reg and loop canonicalizers run on -O0 bitcode.
  if (opts.stripOptNone) {
    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      if (F.hasFnAttribute(Attribute::OptimizeNone)) {
        F.removeFnAttr(Attribute::OptimizeNone);
        changed = true;
      }
    }
  }

  // 2. Materialize llvm.global_ctors / llvm.global_dtors cleanly into main().
  if (opts.lowerCtorsDtors) {
    if (lowerGlobalCtorsDtorsSafely(M))
      changed = true;
  }

  // 3. Lower llvm.*.with.overflow intrinsics into scalar integer ops, then
  // prune unreachable blocks and promote allocas before ConstantExpr lowering.
  if (opts.simplifyAggregates) {
    if (lowerWithOverflowIntrinsics(M))
      changed = true;
  }

  std::unique_ptr<SharedPassAnalyses> sharedAM;
  auto getSharedAM = [&]() -> SharedPassAnalyses & {
    if (!sharedAM)
      sharedAM = std::make_unique<SharedPassAnalyses>();
    return *sharedAM;
  };

  if (opts.removeUnreachableBlocks || opts.promoteMem2Reg) {
    auto &AM = getSharedAM();
    FunctionPassManager FPM;
    if (opts.removeUnreachableBlocks)
      FPM.addPass(RemoveUnreachableBlocksPass());
    if (opts.promoteMem2Reg)
      FPM.addPass(PromotePass());
    ModulePassManager MPM;
    MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));
    PreservedAnalyses pa = MPM.run(M, AM.MAM);
    if (!pa.areAllPreserved())
      changed = true;
  }

  // 4. Lower ConstantExprs safely (after mem2reg promotes allocas).
  if (opts.lowerConstantExprs) {
    if (lowerConstantExprsSafely(M)) {
      changed = true;
      if (sharedAM)
        sharedAM->MAM.invalidate(M, PreservedAnalyses::allInSet<CFGAnalyses>());
    }
  }

  // 5. Run aggregate simplification / GEP merging / loop canonicalization once.
  if (opts.simplifyAggregates || opts.mergeGEPs || opts.simplifyLoops) {
    auto &AM = getSharedAM();
    ModulePassManager MPM;
    if (opts.simplifyAggregates) {
      MPM.addPass(SimplifyIV());
      MPM.addPass(SimplifyEV());
    }
    if (opts.mergeGEPs) {
      MPM.addPass(MergeArrayGEP());
    }
    if (opts.simplifyLoops) {
      FunctionPassManager FPM;
      FPM.addPass(LoopSimplifyPass());
      FPM.addPass(LCSSAPass());
      MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));
    }
    PreservedAnalyses pa = MPM.run(M, AM.MAM);
    if (!pa.areAllPreserved())
      changed = true;
  }

  // 6. Optional unsigned range-check lowering and loop peeling.
  if (opts.lowerUnsignedICmp) {
    if (lowerUnsignedICmpExprs(M)) {
      changed = true;
      if (sharedAM)
        sharedAM->MAM.invalidate(M, PreservedAnalyses::allInSet<CFGAnalyses>());
    }
  }
  if (opts.peelLoops) {
    auto &AM = getSharedAM();
    if (peelEligibleLoops(M, AM.FAM))
      changed = true;
  }

  // 7. Closed indirect-call devirtualization backed by SeaDsa.
  if (opts.devirtualize && !isAliasAnalysisOff(opts.aliasAnalysis)) {
    const StringRef aaVariant = StringRef(opts.aliasAnalysis).trim();
    const bool isSeaDsaCS = aaVariant.empty() ||
                            aaVariant.equals_insensitive("seadsa") ||
                            aaVariant.equals_insensitive("seadsa-cs");
    const bool isSeaDsaCI = aaVariant.equals_insensitive("seadsa-ci");
    const bool isRequestedSeaDsa = isSeaDsaCS || isSeaDsaCI;
    const bool mustBuildReusableAA = (outReusableAA != nullptr) && isRequestedSeaDsa;

    const bool hasIndirectCalls = hasAnyIndirectCallSite(M);
    if (!hasIndirectCalls && !mustBuildReusableAA)
      return changed;

    std::shared_ptr<lotus::AliasAnalysisWrapper> ownedAA;
    lotus::AliasAnalysisWrapper *useAA = AA;
    // Always run SeaDsa after steps 1-6 so call graph and indirect-call sets
    // see post-mem2reg/post-ctor IR.
    if (!useAA || changed) {
      auto cfg =
          isSeaDsaCS ? lotus::AAConfig::SeaDsa() : lotus::AAConfig::SeaDsa_CI();
      try {
        ownedAA = lotus::AliasAnalysisFactory::create(M, cfg);
        if ((!ownedAA || !ownedAA->isInitialized()) && isSeaDsaCS) {
          ownedAA =
              lotus::AliasAnalysisFactory::create(M, lotus::AAConfig::SeaDsa_CI());
        }
        if (ownedAA && ownedAA->isInitialized())
          useAA = ownedAA.get();
        else
          ownedAA.reset();
      } catch (...) {
        ownedAA.reset();
      }
    }

    if (hasIndirectCalls && useAA && useAA->isInitialized()) {
      if (seadsa::CompleteCallGraphAnalysis *ccg =
              useAA->getSeaDsaCompleteCallGraph()) {
        const DataLayout &dl = M.getDataLayout();
        DenseMap<const Value *, bool> nonNullMemo;
        auto resolver = [&](CallBase &CB, std::vector<Function *> &outTargets,
                            bool &outIsClosed, bool &outMayBeNull) -> bool {
          if (!ccg->isComplete(CB))
            return false;
          for (auto it = ccg->begin(CB), et = ccg->end(CB); it != et; ++it) {
            if (const Function *F = *it) {
              outTargets.push_back(const_cast<Function *>(F));
            }
          }
          outIsClosed = true;
          outMayBeNull =
              CB.getCalledOperand()
                  ? !isDefinitelyNonNullPtr(CB.getCalledOperand(), dl,
                                            nonNullMemo)
                  : true;
          return true;
        };
        std::vector<std::pair<CallBase *, Instruction *>> derivedValues;
        auto onDerivedValue = [&](CallBase &origCB, Instruction &derivedInst) {
          derivedValues.emplace_back(&origCB, &derivedInst);
        };
        if (devirtualizeIndirectCalls(M, resolver, opts.maxDevirtTargets,
                                      nullptr, onDerivedValue)) {
          changed = true;
          // Bind Sea-DSA cells on cloned calls/PHIs/casts so downstream
          // queries see consistent points-to cells without re-running Sea-DSA.
          if (seadsa::GlobalAnalysis *ga = useAA->getSeaDsaGlobalAnalysis()) {
            CallBase *lastOrigCB = nullptr;
            seadsa::Graph *lastGraph = nullptr;
            seadsa::Cell lastOrigCell;
            for (const auto &kv : derivedValues) {
              CallBase *origCB = kv.first;
              Instruction *derived = kv.second;
              if (!origCB || !derived)
                continue;
              if (origCB != lastOrigCB) {
                lastOrigCB = origCB;
                lastGraph = nullptr;
                lastOrigCell = seadsa::Cell();
                if (Function *caller = origCB->getFunction()) {
                  if (ga->hasGraph(*caller)) {
                    seadsa::Graph &G = ga->getGraph(*caller);
                    if (G.hasCell(*origCB)) {
                      seadsa::Cell c = G.getCell(*origCB);
                      if (!c.isNull()) {
                        lastGraph = &G;
                        lastOrigCell = c;
                      }
                    }
                  }
                }
              }
              if (lastGraph && !lastGraph->hasCell(*derived))
                lastGraph->mkCell(*derived, lastOrigCell);
            }
          }
        }
      }
    }

    if (outReusableAA && ownedAA && isRequestedSeaDsa) {
      *outReusableAA = std::move(ownedAA);
    }
  }

  return changed;
}

} // namespace transform
} // namespace verification
} // namespace lotus
