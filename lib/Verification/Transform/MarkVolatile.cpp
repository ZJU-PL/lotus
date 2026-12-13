#include "Verification/Transform/MarkVolatile.h"

#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

llvm::PreservedAnalyses MarkVolatilePass::run(Function &F,
                                              FunctionAnalysisManager &) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  bool modified = false;
  LLVMContext &ctx = F.getParent()->getContext();
  ConstantInt *trueVal = nullptr;

  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *CI = dyn_cast<CallInst>(&I);
      if (!CI || CI->isInlineAsm())
        continue;

      const Function *callee = CI->getCalledFunction();
      if (!callee)
        callee =
            dyn_cast<Function>(CI->getCalledOperand()->stripPointerCasts());
      if (!callee || callee->isIntrinsic() || !callee->hasName())
        continue;

      if (!callee->getName().startswith("__INSTR_mark_"))
        continue;

      // Found a marked instruction; make the next instruction volatile
      // if it is a store, load, or memory intrinsic.
      Instruction *nextInst = I.getNextNode();
      if (!nextInst)
        continue;

      if (auto *SI = dyn_cast<StoreInst>(nextInst)) {
        SI->setVolatile(true);
        modified = true;
      } else if (auto *LI = dyn_cast<LoadInst>(nextInst)) {
        LI->setVolatile(true);
        modified = true;
      } else if (auto *MI = dyn_cast<MemIntrinsic>(nextInst)) {
        if (!trueVal)
          trueVal = ConstantInt::getTrue(ctx);
        MI->setVolatile(trueVal);
        modified = true;
      }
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

MarkVolatilePass createMarkVolatilePass() { return MarkVolatilePass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
