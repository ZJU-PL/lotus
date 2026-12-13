#include "Transform/CastElimPass.h"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Debug.h>

namespace {
llvm::Value *findSubstitute(llvm::CastInst &CI) {
  using llvm::CastInst;
  llvm::Value *src = CI.getOperand(0);
  if (auto *csrc = llvm::dyn_cast<CastInst>(src)) { /* A->B->C cast */
    if (csrc->getSrcTy() == CI.getDestTy()          /* A->B->A cast */
        && CI.getOpcode() == CastInst::Trunc &&
        (csrc->getOpcode() == CastInst::SExt ||
         csrc->getOpcode() == CastInst::ZExt)) {
      return csrc->getOperand(0);
    }
  }
  return nullptr;
}
} // namespace

llvm::PreservedAnalyses CastElimPass::run(llvm::Function &F,
                                          llvm::FunctionAnalysisManager &) {
  if (F.isDeclaration())
    return llvm::PreservedAnalyses::all();

  size_t eliminated = 0;

  for (auto &BB : F) {
    for (auto &I : BB) {
      auto *TI = llvm::dyn_cast<llvm::TruncInst>(&I);
      if (!TI)
        continue;
      if (llvm::Value *S = findSubstitute(*TI)) {
        TI->replaceAllUsesWith(S);
        ++eliminated;
      }
    }
  }

  if (eliminated == 0)
    return llvm::PreservedAnalyses::all();
  return llvm::PreservedAnalyses::allInSet<llvm::CFGAnalyses>();
}
