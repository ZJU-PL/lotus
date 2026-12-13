#include "Verification/Transform/DeleteCalls.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

static cl::list<std::string>
    CallsToDelete("delete-call",
                  cl::desc("Specify which calls of functions to delete"),
                  cl::CommaSeparated);

namespace lotus {
namespace verification {
namespace transform {

llvm::PreservedAnalyses DeleteCallsPass::run(Function &F,
                                             FunctionAnalysisManager &) {
  if (F.isDeclaration() || CallsToDelete.empty())
    return PreservedAnalyses::all();

  Module *M = F.getParent();
  SmallPtrSet<const Function *, 8> targetFns;
  for (const std::string &name : CallsToDelete) {
    if (const Function *fn = M->getFunction(name))
      targetFns.insert(fn);
  }
  if (targetFns.empty())
    return PreservedAnalyses::all();

  bool changed = false;
  for (auto &B : F) {
    for (auto it = B.begin(), et = B.end(); it != et;) {
      auto &I = *it++;
      auto *CI = dyn_cast<CallInst>(&I);
      if (!CI)
        continue;

      const Function *fun = CI->getCalledFunction();
      if (!fun)
        fun = dyn_cast<Function>(CI->getCalledOperand()->stripPointerCasts());
      if (!fun || !targetFns.count(fun))
        continue;

      if (!I.use_empty())
        I.replaceAllUsesWith(UndefValue::get(I.getType()));
      I.eraseFromParent();
      changed = true;
    }
  }

  return changed ? PreservedAnalyses::allInSet<CFGAnalyses>()
                 : PreservedAnalyses::all();
}

} // namespace transform
} // namespace verification
} // namespace lotus

namespace lotus {
namespace verification {
namespace transform {

DeleteCallsPass createDeleteCallsPass() { return DeleteCallsPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
