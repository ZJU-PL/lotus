// Clone-and-wrap transformation for modular trimming (paper §5, Interprocedural
// instrumentation).
//
// Paper: create prc' (safe clone) with assert→assume and calls→prc'; at each
// call site replace
//   v := call prc(e)  by  if(⋆) { v := call prc'(e) } else { v := call prc(e);
//   assume false }.
// This allows local trimming assumptions inside prc while preserving failing
// executions.

#include "Verification/Transform/FailureDirectedTrimming/FailureDirectedTrimmingImpl.h"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>

using namespace llvm;

static bool passesNameFiltersForSafeClone(const Function &F) {
  // Safe clones are intended to represent "cannot fail" executions.
  // We exclude verifier intrinsics/annotations and other special functions from
  // cloning to avoid interfering with the verification/runtime API.
  if (F.isDeclaration())
    return false;
  StringRef Name = F.getName();
  if (Name.startswith("verifier.") || Name.startswith("__CRAB_") ||
      Name.startswith("__VERIFIER_") || Name.startswith("llvm."))
    return false;
  if (isAssumeFunctionName(Name) || isErrorFunctionName(Name) ||
      isAssumeNotFunctionName(Name) || isAssertFunctionName(Name) ||
      isNondetFunctionName(Name))
    return false;
  if (Name.endswith(".fdtrim.safe"))
    return false;
  return true;
}

// Paper §5: create prc' for each prc with assert φ → assume φ, error → assume
// false; replace calls to prc inside prc' with calls to prc'.
DenseMap<Function *, Function *> cloneSafeFunctions(Module &M,
                                                    FunctionCallee AssumeFn) {
  // Safe clone f.fdtrim.safe: cannot exhibit assertion failure (assert→assume,
  // error→assume(false)). After wrapCallsInOriginalFunctions, executions either
  // follow safe clones or enter failure context.
  DenseMap<Function *, Function *> SafeOf;

  SmallVector<Function *, 32> CandidateList;
  DenseSet<Function *> Candidates;
  DenseMap<Function *, SmallVector<Function *, 8>> DirectCallees;

  for (Function &F : M) {
    if (!passesNameFiltersForSafeClone(F))
      continue;

    // The safe clone transformation below assumes simple direct calls.
    // If a function contains indirect calls, invoke/callbr, or inline asm, we
    // conservatively skip it to avoid changing exception edges or unknown
    // side effects.
    bool Unsupported = false;
    SmallPtrSet<Function *, 8> SeenCallees;
    SmallVector<Function *, 8> Callees;

    for (Instruction &I : instructions(F)) {
      if (isa<InvokeInst>(&I) || isa<CallBrInst>(&I)) {
        Unsupported = true;
        break;
      }
      auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      if (CB->isInlineAsm()) {
        Unsupported = true;
        break;
      }
      Function *CF = getDirectCalledFunctionMatchingType(*CB);
      if (!CF) {
        Unsupported = true;
        break;
      }
      if (!CF->isDeclaration() && passesNameFiltersForSafeClone(*CF) &&
          SeenCallees.insert(CF).second) {
        Callees.push_back(CF);
      }
    }
    if (Unsupported)
      continue;
    Candidates.insert(&F);
    CandidateList.push_back(&F);
    if (!Callees.empty())
      DirectCallees.try_emplace(&F, std::move(Callees));
  }

  // Ensure safe-clone candidates are closed under direct calls to defined
  // functions via an O(V + E) reverse-BFS worklist: if a candidate calls a
  // defined non-special function that we can't safely clone, remove it and
  // transitively remove its callers.
  DenseMap<Function *, SmallVector<Function *, 8>> CallersOf;
  SmallVector<Function *, 16> RemoveWL;
  for (Function *F : CandidateList) {
    auto It = DirectCallees.find(F);
    if (It == DirectCallees.end())
      continue;
    bool CallsInvalid = false;
    for (Function *CF : It->second) {
      if (!Candidates.count(CF)) {
        CallsInvalid = true;
      } else {
        CallersOf[CF].push_back(F);
      }
    }
    if (CallsInvalid && Candidates.erase(F))
      RemoveWL.push_back(F);
  }

  while (!RemoveWL.empty()) {
    Function *Bad = RemoveWL.pop_back_val();
    auto It = CallersOf.find(Bad);
    if (It == CallersOf.end())
      continue;
    for (Function *Caller : It->second) {
      if (Candidates.erase(Caller))
        RemoveWL.push_back(Caller);
    }
  }

  // Clone in deterministic Module order.
  SmallVector<Function *, 32> ClonedFns;
  ClonedFns.reserve(Candidates.size());
  for (Function *F : CandidateList) {
    if (!Candidates.count(F))
      continue;
    ValueToValueMapTy VMap;
    Function *Clone = CloneFunction(F, VMap);
    Clone->setName(F->getName() + ".fdtrim.safe");
    SafeOf[F] = Clone;
    ClonedFns.push_back(Clone);
  }

  LLVMContext &Ctx = M.getContext();
  Value *FalseVal = ConstantInt::getFalse(Ctx);
  Value *TrueVal = ConstantInt::getTrue(Ctx);
  SmallVector<std::pair<CallInst *, Function *>, 16> CallsToRewrite;

  for (Function *Safe : ClonedFns) {
    CallsToRewrite.clear();
    for (Instruction &I : instructions(Safe)) {
      if (auto *CI = dyn_cast<CallInst>(&I)) {
        if (Function *CF = getDirectCalledFunctionMatchingType(*CI))
          CallsToRewrite.push_back({CI, CF});
      }
    }

    for (auto &Entry : CallsToRewrite) {
      CallInst *CI = Entry.first;
      Function *CF = Entry.second;

      // Fast path: cloned user functions are strictly disjoint from special
      // verifier/assert/error/assume/nondet names.
      auto SafeIt = SafeOf.find(CF);
      if (SafeIt != SafeOf.end()) {
        CI->setCalledFunction(SafeIt->second);
        continue;
      }

      StringRef Name = CF->getName();
      if (isErrorFunctionName(Name)) {
        // error() in the safe clone becomes assume(false): block the path.
        IRBuilder<> B(CI);
        B.CreateCall(AssumeFn, FalseVal);
        CI->eraseFromParent();
        continue;
      }

      if (isAssertFunctionName(Name)) {
        // assert(c) in the safe clone becomes assume(c): the safe clone cannot
        // fail via this check.
        IRBuilder<> B(CI);
        Value *CondV = (CI->arg_size() >= 1) ? CI->getArgOperand(0) : nullptr;
        if (!CondV) {
          CondV = TrueVal;
        } else if (CondV->getType()->isIntegerTy(1)) {
          // ok
        } else if (CondV->getType()->isIntegerTy()) {
          CondV = B.CreateICmpNE(CondV, ConstantInt::get(CondV->getType(), 0));
        } else if (CondV->getType()->isPointerTy()) {
          CondV = B.CreateICmpNE(
              CondV,
              ConstantPointerNull::get(cast<PointerType>(CondV->getType())));
        } else {
          CondV = FalseVal;
        }
        B.CreateCall(AssumeFn, CondV);
        CI->eraseFromParent();
        continue;
      }
    }
  }

  return SafeOf;
}

// Paper §5: at call site v := call prc(e), replace with
//   if(⋆) v := call prc'(e) else { v := call prc(e); assume false };
//   unreachable on else.
// Failure branch ensures every entry to prc is followed by assume false
// (justifies local trimming).
bool wrapCallsInOriginalFunctions(Module &M, FunctionCallee AssumeFn,
                                  DenseMap<Function *, Function *> &SafeOf,
                                  NondetFactory &Nondet) {
  if (SafeOf.empty())
    return false;

  // For each call f(args) with safe clone: if (nondet) call f.safe(args) else {
  // call f(args); assume(false); unreachable }.
  bool Changed = false;
  LLVMContext &Ctx = M.getContext();
  Value *FalseVal = ConstantInt::getFalse(Ctx);
  SmallVector<std::pair<CallInst *, Function *>, 16> Calls;
  SmallVector<Value *, 8> CallArgs;

  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    if (F.getName().endswith(".fdtrim.safe"))
      continue;

    Calls.clear();
    for (Instruction &I : instructions(F)) {
      auto *CI = dyn_cast<CallInst>(&I);
      if (!CI)
        continue;
      Function *CF = CI->getCalledFunction();
      if (!CF)
        continue;
      auto SafeIt = SafeOf.find(CF);
      if (SafeIt == SafeOf.end())
        continue;
      Calls.push_back({CI, SafeIt->second});
    }

    for (auto RIt = Calls.rbegin(), REnd = Calls.rend(); RIt != REnd; ++RIt) {
      CallInst *CI = RIt->first;
      Function *SafeFn = RIt->second;
      if (!CI->getParent())
        continue;
      Function *CF = CI->getCalledFunction();
      if (!CF)
        continue;

      BasicBlock *OrigBB = CI->getParent();
      Function *Fn = OrigBB->getParent();

      BasicBlock *ContBB =
          OrigBB->splitBasicBlock(CI->getIterator(), "fdtrim.cont");
      OrigBB->getTerminator()->eraseFromParent();

      BasicBlock *SafeBB = BasicBlock::Create(Ctx, "fdtrim.safe", Fn, ContBB);
      BasicBlock *FailBB = BasicBlock::Create(Ctx, "fdtrim.fail", Fn, ContBB);

      IRBuilder<> B(OrigBB);
      Value *Nd = Nondet.nondetBool(B);
      B.CreateCondBr(Nd, SafeBB, FailBB);

      CallArgs.clear();
      CallArgs.reserve(CI->arg_size());
      for (Use &U : CI->args())
        CallArgs.push_back(U.get());

      IRBuilder<> BS(SafeBB);
      CallInst *SafeCall = BS.CreateCall(SafeFn, CallArgs);
      SafeCall->setCallingConv(CI->getCallingConv());
      SafeCall->setTailCallKind(CI->getTailCallKind());
      SafeCall->setAttributes(CI->getAttributes());
      if (!CI->getType()->isVoidTy())
        CI->replaceAllUsesWith(SafeCall);
      BS.CreateBr(ContBB);

      IRBuilder<> BF(FailBB);
      CallInst *OrigCall = BF.CreateCall(CF, CallArgs);
      OrigCall->setCallingConv(CI->getCallingConv());
      OrigCall->setTailCallKind(CI->getTailCallKind());
      OrigCall->setAttributes(CI->getAttributes());
      BF.CreateCall(AssumeFn, FalseVal);
      BF.CreateUnreachable();

      CI->eraseFromParent();
      Changed = true;
    }
  }

  return Changed;
}
