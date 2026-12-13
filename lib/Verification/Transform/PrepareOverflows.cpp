#include "Verification/Transform/PrepareOverflows.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

llvm::PreservedAnalyses PrepareOverflowsPass::run(Function &F,
                                                  FunctionAnalysisManager &) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  SmallVector<BinaryOperator *, 32> work;
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *BO = dyn_cast<BinaryOperator>(&I);
      if (!BO)
        continue;
      Type *Ty = BO->getType();
      if (!Ty->isIntegerTy() || Ty->isIntegerTy(1))
        continue;
      const unsigned Op = BO->getOpcode();
      if (Op == Instruction::Add || Op == Instruction::Sub ||
          Op == Instruction::Mul)
        work.push_back(BO);
    }
  }

  if (work.empty())
    return PreservedAnalyses::all();

  Module *M = F.getParent();
  LLVMContext &Ctx = M->getContext();
  FunctionCallee VerifierError = M->getOrInsertFunction(
      "__VERIFIER_error", FunctionType::get(Type::getVoidTy(Ctx), false));

  SmallDenseMap<std::pair<unsigned, Type *>, Function *, 8> IntrinsicCache;
  IRBuilder<> B(Ctx);

  // Process in reverse instruction order so multiple splits in the same basic
  // block run in O(|BB|) instead of O(|BB|^2) instruction re-parenting.
  for (auto It = work.rbegin(), End = work.rend(); It != End; ++It) {
    BinaryOperator *BO = *It;
    B.SetInsertPoint(BO);
    Intrinsic::ID IID = Intrinsic::sadd_with_overflow;
    if (BO->getOpcode() == Instruction::Sub)
      IID = Intrinsic::ssub_with_overflow;
    else if (BO->getOpcode() == Instruction::Mul)
      IID = Intrinsic::smul_with_overflow;

    Function *&OF = IntrinsicCache[{static_cast<unsigned>(IID), BO->getType()}];
    if (!OF)
      OF = Intrinsic::getDeclaration(M, IID, BO->getType());

    Value *Pair = B.CreateCall(OF, {BO->getOperand(0), BO->getOperand(1)});
    Value *Val = B.CreateExtractValue(Pair, 0);
    Value *Ov = B.CreateExtractValue(Pair, 1);

    Instruction *ThenTerm = SplitBlockAndInsertIfThen(Ov, BO, /*Unreachable=*/true);
    B.SetInsertPoint(ThenTerm);
    B.CreateCall(VerifierError);

    BO->replaceAllUsesWith(Val);
    BO->eraseFromParent();
  }
  return PreservedAnalyses::none();
}

} // namespace transform
} // namespace verification
} // namespace lotus

namespace lotus {
namespace verification {
namespace transform {

PrepareOverflowsPass createPrepareOverflowsPass() {
  return PrepareOverflowsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
