#include "Verification/Transform/InstrumentAlloc.h"

#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

char InstrumentAllocPass::ID = 0;
char InstrumentAllocNeverFailsPass::ID = 0;

static void replace_malloc(Module *M, CallInst *CI, bool never_fails,
                           Function *&cachedMalloc) {
  if (!cachedMalloc) {
    FunctionCallee F = M->getOrInsertFunction(
        never_fails ? "__VERIFIER_malloc0" : "__VERIFIER_malloc",
        CI->getType(), CI->getOperand(0)->getType());
    cachedMalloc = cast<Function>(F.getCallee());
  }

  if (cachedMalloc->getFunctionType() == CI->getFunctionType()) {
    CI->setCalledFunction(cachedMalloc);
    return;
  }

  Value *args[] = {CI->getOperand(0)};
  CallInst *new_CI = CallInst::Create(cachedMalloc, args, "", CI);
  if (CI->hasMetadata())
    new_CI->copyMetadata(*CI);
  new_CI->setAttributes(CI->getAttributes());
  CI->replaceAllUsesWith(new_CI);
  CI->eraseFromParent();
}

static void replace_calloc(Module *M, CallInst *CI, bool never_fails,
                           Function *&cachedCalloc) {
  if (!cachedCalloc) {
    FunctionCallee F = M->getOrInsertFunction(
        never_fails ? "__VERIFIER_calloc0" : "__VERIFIER_calloc",
        CI->getType(), CI->getOperand(0)->getType(),
        CI->getOperand(1)->getType());
    cachedCalloc = cast<Function>(F.getCallee());
  }

  if (cachedCalloc->getFunctionType() == CI->getFunctionType()) {
    CI->setCalledFunction(cachedCalloc);
    return;
  }

  Value *args[] = {CI->getOperand(0), CI->getOperand(1)};
  CallInst *new_CI = CallInst::Create(cachedCalloc, args, "", CI);
  if (CI->hasMetadata())
    new_CI->copyMetadata(*CI);
  new_CI->setAttributes(CI->getAttributes());
  CI->replaceAllUsesWith(new_CI);
  CI->eraseFromParent();
}

static bool instrument_alloc(Function &F, bool never_fails) {
  if (F.isDeclaration())
    return false;

  // Do not run on __VERIFIER and __INSTR functions
  const StringRef fname = F.getName();
  if (fname.startswith("__VERIFIER_") || fname.startswith("__INSTR_"))
    return false;

  Module *M = F.getParent();
  const Function *mallocFn = M->getFunction("malloc");
  const Function *callocFn = M->getFunction("calloc");
  if (!mallocFn && !callocFn)
    return false;

  bool modified = false;
  Function *cachedMalloc = nullptr;
  Function *cachedCalloc = nullptr;

  for (inst_iterator I = inst_begin(F), E = inst_end(F); I != E;) {
    Instruction *ins = &*I++;
    if (CallInst *CI = dyn_cast<CallInst>(ins)) {
      if (CI->isInlineAsm())
        continue;

      const Function *callee = CI->getCalledFunction();
      if (!callee)
        callee = dyn_cast<Function>(CI->getCalledOperand()->stripPointerCasts());
      if (!callee)
        continue;

      if (callee == mallocFn) {
        replace_malloc(M, CI, never_fails, cachedMalloc);
        modified = true;
      } else if (callee == callocFn) {
        replace_calloc(M, CI, never_fails, cachedCalloc);
        modified = true;
      }
    }
  }
  return modified;
}

bool InstrumentAllocPass::runOnFunction(Function &F) {
  return instrument_alloc(F, false /* never fails */);
}

bool InstrumentAllocNeverFailsPass::runOnFunction(Function &F) {
  return instrument_alloc(F, true /* never fails */);
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<lotus::verification::transform::InstrumentAllocPass>
    X("instrument-alloc",
      "Replace calls to malloc and calloc with verifier functions");

static llvm::RegisterPass<
    lotus::verification::transform::InstrumentAllocNeverFailsPass>
    Y("instrument-alloc-nf",
      "Replace calls to malloc/calloc with verifier functions (never fails)");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createInstrumentAllocPass() { return new InstrumentAllocPass(); }

llvm::Pass *createInstrumentAllocNeverFailsPass() {
  return new InstrumentAllocNeverFailsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
