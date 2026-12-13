#include "Verification/Transform/MakeNondet.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"

#include <string>

using namespace llvm;

static cl::opt<std::string> MakeNondetTargets(
    "make-nondet-targets",
    cl::desc("Comma-separated list of input functions "
             "to replace with nondet (default: rand,getchar,fgetc)"),
    cl::init("rand,getchar,fgetc"));

namespace lotus {
namespace verification {
namespace transform {

char MakeNondetPass::ID = 0;

bool MakeNondetPass::runOnModule(Module &M) {
  SmallVector<StringRef, 8> tokens;
  StringRef(MakeNondetTargets).split(tokens, ',', -1, false);
  if (tokens.empty())
    return false;

  SmallVector<CallInst *, 32> toReplace;
  SmallPtrSet<Function *, 8> seenTargets;
  for (StringRef t : tokens) {
    StringRef name = t.trim();
    if (name.empty())
      continue;
    Function *Callee = M.getFunction(name);
    if (!Callee || !seenTargets.insert(Callee).second)
      continue;
    for (User *U : Callee->users()) {
      auto *CI = dyn_cast<CallInst>(U);
      if (!CI || CI->isInlineAsm() || CI->getCalledFunction() != Callee)
        continue;
      if (CI->getType()->isVoidTy())
        continue;
      Function *Parent = CI->getFunction();
      if (!Parent || Parent->isDeclaration())
        continue;
      toReplace.push_back(CI);
    }
  }

  if (toReplace.empty())
    return false;

  DenseMap<Type *, FunctionCallee> NondetCache;
  IRBuilder<> B(M.getContext());
  bool changed = false;

  for (CallInst *CI : toReplace) {
    Type *RetTy = CI->getType();
    B.SetInsertPoint(CI);

    FunctionCallee ND;
    auto It = NondetCache.find(RetTy);
    if (It != NondetCache.end()) {
      ND = It->second;
    } else {
      SmallString<40> NondetName("verifier.nondet.input.");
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
      ND = M.getOrInsertFunction(NondetName, FunctionType::get(RetTy, false));
      NondetCache.try_emplace(RetTy, ND);
    }

    Value *V = B.CreateCall(ND);
    CI->replaceAllUsesWith(V);
    CI->eraseFromParent();
    changed = true;
  }

  return changed;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<lotus::verification::transform::MakeNondetPass>
    Y("make-nondet",
      "Replace selected input functions with nondeterministic values");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createMakeNondetPass() { return new MakeNondetPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
