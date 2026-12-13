#include "Verification/Transform/DeleteUndefined.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

static bool shouldLeaveCall(StringRef Name) {
  if (Name.startswith("__VERIFIER_"))
    return true;
  return StringSwitch<bool>(Name)
      .Cases("__assert_fail", "abort", "exit", "malloc", "calloc", "realloc",
             true)
      .Cases("free", "memset", "memcmp", "memcpy", "memmove", true)
      .Default(false);
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

char DeleteUndefinedPass::ID = 0;

static void defineAsNondet(Module &M, Function *F,
                           DenseMap<Type *, FunctionCallee> &NondetCache) {
  assert(F->isDeclaration() && !F->getReturnType()->isVoidTy());

  LLVMContext &Ctx = M.getContext();
  Type *RetTy = F->getReturnType();

  // Create function body
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> B(Entry);

  FunctionCallee NondetFn;
  auto It = NondetCache.find(RetTy);
  if (It != NondetCache.end()) {
    NondetFn = It->second;
  } else {
    SmallString<40> NondetName("verifier.nondet.undef.");
    if (RetTy->isIntegerTy()) {
      NondetName.push_back('i');
      NondetName.append(std::to_string(RetTy->getIntegerBitWidth()));
    } else if (RetTy->isFloatingPointTy()) {
      NondetName.append("fp");
    } else if (RetTy->isPointerTy()) {
      NondetName.append("ptr");
    } else {
      NondetName.append("val");
    }

    NondetFn =
        M.getOrInsertFunction(NondetName, FunctionType::get(RetTy, false));
    NondetCache.try_emplace(RetTy, NondetFn);
  }

  Value *NondetVal = B.CreateCall(NondetFn);
  B.CreateRet(NondetVal);

  F->setLinkage(GlobalValue::InternalLinkage);
}

bool DeleteUndefinedPass::runOnModule(Module &M) {
  bool Changed = false;
  SmallVector<CallInst *, 32> ToDelete;
  SmallVector<Function *, 32> ToDefine;

  // Single pass over module functions: walk direct CallInst users of undefined
  // void declarations instead of scanning every instruction in the module, and
  // collect non-void undefined declarations before mutating M's function list.
  for (Function &F : M) {
    if (F.isIntrinsic() || !F.isDeclaration())
      continue;
    if (shouldLeaveCall(F.getName()))
      continue;

    if (F.getReturnType()->isVoidTy()) {
      for (User *U : F.users()) {
        auto *CI = dyn_cast<CallInst>(U);
        if (!CI || CI->isInlineAsm() || CI->getCalledFunction() != &F)
          continue;
        if (!CI->getType()->isVoidTy())
          continue;
        Function *Parent = CI->getFunction();
        if (!Parent || Parent->isDeclaration() || Parent->isIntrinsic())
          continue;
        ToDelete.push_back(CI);
      }
    } else {
      ToDefine.push_back(&F);
    }
  }

  for (CallInst *CI : ToDelete) {
    CI->eraseFromParent();
    Changed = true;
  }

  DenseMap<Type *, FunctionCallee> NondetCache;
  for (Function *F : ToDefine) {
    defineAsNondet(M, F, NondetCache);
    Changed = true;
  }

  return Changed;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<lotus::verification::transform::DeleteUndefinedPass>
    Y("delete-undefined",
      "Delete calls to undefined functions, replace with nondet");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createDeleteUndefinedPass() { return new DeleteUndefinedPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
