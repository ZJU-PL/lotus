#include "Verification/Transform/RemoveConstantExprs.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

char RemoveConstantExprsPass::ID = 0;

static inline bool hasLowerableCEOperand(const Instruction &I) {
  const auto *Call = dyn_cast<CallInst>(&I);
  for (unsigned k = 0, e = I.getNumOperands(); k < e; ++k) {
    Value *op = I.getOperand(k);
    if (!isa_and_nonnull<ConstantExpr>(op))
      continue;
    if (Call && Call->getCalledOperand() == op)
      continue;
    return true;
  }
  return false;
}

bool RemoveConstantExprsPass::runOnModule(Module &M) {
  bool changed = false;
  SmallVector<Instruction *, 32> worklist;

  for (Function &F : M) {
    if (F.isDeclaration())
      continue;

    worklist.clear();
    for (auto &I : instructions(F)) {
      if (hasLowerableCEOperand(I))
        worklist.push_back(&I);
    }

    while (!worklist.empty()) {
      Instruction *I = worklist.pop_back_val();
      auto *Call = dyn_cast<CallInst>(I);

      for (unsigned k = 0, e = I->getNumOperands(); k < e; ++k) {
        auto *CE = dyn_cast_or_null<ConstantExpr>(I->getOperand(k));
        if (!CE)
          continue;
        // Skip if this CE is a cast of the function in a function call
        // (some tools handle this differently).
        if (Call && Call->getCalledOperand() == CE)
          continue;

        Instruction *newI = CE->getAsInstruction();
        newI->insertBefore(I);
        I->setOperand(k, newI);
        // Replace any other identical CE operands of I (excluding callee)
        for (unsigned j = k + 1; j < e; ++j) {
          if (I->getOperand(j) == CE &&
              !(Call && Call->getCalledOperand() == CE)) {
            I->setOperand(j, newI);
          }
        }
        if (hasLowerableCEOperand(*newI))
          worklist.push_back(newI);
        changed = true;
      }
    }
  }

  return changed;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<
    lotus::verification::transform::RemoveConstantExprsPass>
    X("remove-constant-exprs",
      "Transform constant expressions to instructions");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createRemoveConstantExprsPass() {
  return new RemoveConstantExprsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
