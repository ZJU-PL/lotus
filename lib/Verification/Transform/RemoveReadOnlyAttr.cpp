#include "Verification/Transform/RemoveReadOnlyAttr.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

char RemoveReadOnlyAttrPass::ID = 0;

bool RemoveReadOnlyAttrPass::runOnModule(Module &M) {
  bool changed = false;
  SmallPtrSet<Function *, 32> visitedFuns;
  SmallVector<Function *, 32> worklist;

  for (Function &F : M) {
    if (F.getName().startswith("__INSTR")) {
      worklist.push_back(&F);
    }
  }

  while (!worklist.empty()) {
    Function *Cur = worklist.pop_back_val();
    for (User *U : Cur->users()) {
      auto *CI = dyn_cast<CallInst>(U);
      if (!CI)
        continue;
      Function *parent = CI->getFunction();
      if (!parent)
        continue;

      // Insert before prefix check so __INSTR functions are not re-checked
      // repeatedly across call sites.
      if (!visitedFuns.insert(parent).second)
        continue;
      if (parent->getName().startswith("__INSTR"))
        continue;

      if (parent->hasFnAttribute(Attribute::ReadOnly)) {
        changed = true;
        parent->removeFnAttr(Attribute::ReadOnly);
      }

      worklist.push_back(parent);
    }
  }

  return changed;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<
    lotus::verification::transform::RemoveReadOnlyAttrPass>
    X("remove-readonly-attr",
      "Remove read-only attribute from selected functions");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createRemoveReadOnlyAttrPass() {
  return new RemoveReadOnlyAttrPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
