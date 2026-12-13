#include "Verification/Transform/InitializeUninitialized.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"

using namespace llvm;

namespace lotus {
namespace verification {
namespace transform {

char InitializeUninitializedPass::ID = 0;

bool InitializeUninitializedPass::runOnModule(Module &M) {
  bool changed = false;
  DenseMap<Type *, FunctionCallee> NondetCache;
  IRBuilder<> B(M.getContext());
  SmallVector<AllocaInst *, 32> Allocas;

  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    BasicBlock &Entry = F.getEntryBlock();
    Allocas.clear();
    for (Instruction &I : Entry) {
      auto *AI = dyn_cast<AllocaInst>(&I);
      if (!AI)
        continue;
      Type *Ty = AI->getAllocatedType();
      if (Ty == nullptr || !Ty->isFirstClassType() || Ty->isAggregateType())
        continue;
      if (AI->getNextNode() == nullptr)
        continue;
      Allocas.push_back(AI);
    }

    for (AllocaInst *AI : Allocas) {
      Instruction *InsertPt = AI->getNextNode();
      if (!InsertPt)
        continue;
      Type *Ty = AI->getAllocatedType();
      B.SetInsertPoint(InsertPt);

      FunctionCallee ND;
      auto It = NondetCache.find(Ty);
      if (It != NondetCache.end()) {
        ND = It->second;
      } else {
        SmallString<40> Name("verifier.nondet.init.");
        if (Ty->isIntegerTy()) {
          Name.push_back('i');
          Name.append(std::to_string(Ty->getIntegerBitWidth()));
        } else if (Ty->isFloatingPointTy()) {
          Name.append("fp");
        } else if (Ty->isPointerTy()) {
          Name.append("ptr");
        } else {
          Name.append("val");
        }
        ND = M.getOrInsertFunction(Name, FunctionType::get(Ty, false));
        NondetCache.try_emplace(Ty, ND);
      }

      Value *V = B.CreateCall(ND);
      B.CreateStore(V, AI);
      changed = true;
    }
  }
  return changed;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<
    lotus::verification::transform::InitializeUninitializedPass>
    X("initialize-uninitialized",
      "Initialize stack allocas with nondeterministic values");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createInitializeUninitializedPass() {
  return new InitializeUninitializedPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
