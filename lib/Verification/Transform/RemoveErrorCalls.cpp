#include "Verification/Transform/RemoveErrorCalls.h"

#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

using namespace llvm;

static cl::opt<bool> useExit("remove-error-calls-use-exit",
                             cl::desc("Insert __VERIFIER_exit(0) instead of "
                                      "__VERIFIER_assume(0)"),
                             cl::init(false));

namespace {

bool CloneMetadata(const Instruction *i1, Instruction *i2) {
  if (i1->hasMetadata()) {
    i2->setDebugLoc(i1->getDebugLoc());
    return true;
  }
  return false;
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

llvm::PreservedAnalyses RemoveErrorCallsPass::run(Function &F,
                                                  FunctionAnalysisManager &) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  Module *M = F.getParent();
  const Function *errFn = M->getFunction("__VERIFIER_error");
  const Function *assertFailFn = M->getFunction("__assert_fail");
  if (!errFn && !assertFailFn)
    return PreservedAnalyses::all();

  bool modified = false;
  LLVMContext &Ctx = M->getContext();
  FunctionCallee extF;
  Value *zeroArg = nullptr;

  for (inst_iterator I = inst_begin(F), E = inst_end(F); I != E;) {
    Instruction *ins = &*I++;
    if (CallInst *CI = dyn_cast<CallInst>(ins)) {
      if (CI->isInlineAsm())
        continue;

      const Function *callee = CI->getCalledFunction();
      if (!callee)
        callee = dyn_cast<Function>(CI->getCalledOperand()->stripPointerCasts());
      if (!callee || (callee != errFn && callee != assertFailFn))
        continue;

      if (!zeroArg) {
        Type *argTy = Type::getInt32Ty(Ctx);
        extF = M->getOrInsertFunction(
            useExit ? "__VERIFIER_exit" : "__VERIFIER_assume",
            Type::getVoidTy(Ctx), argTy);
        zeroArg = ConstantInt::get(argTy, 0);
      }

      // Insert __VERIFIER_assume(0) / __VERIFIER_exit(0), which aborts the path
      auto *CI2 = CallInst::Create(extF, {zeroArg}, "", CI);
      CloneMetadata(CI, CI2);
      CI->eraseFromParent();

      modified = true;
    }
  }
  return modified ? PreservedAnalyses::allInSet<CFGAnalyses>()
                  : PreservedAnalyses::all();
}

} // namespace transform
} // namespace verification
} // namespace lotus

namespace lotus {
namespace verification {
namespace transform {

RemoveErrorCallsPass createRemoveErrorCallsPass() {
  return RemoveErrorCallsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
