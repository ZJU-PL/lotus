//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Pass.h"

#include <cassert>
#include <set>
#include <vector>
#if LLVM_VERSION_MAJOR >= 4 ||                                                 \
    (LLVM_VERSION_MAJOR == 3 && LLVM_VERSION_MINOR >= 5)
#include "llvm/IR/InstIterator.h"
#else
#include "llvm/Support/InstIterator.h"
#endif
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include <llvm/IR/DebugInfoMetadata.h>

using namespace llvm;

llvm::cl::opt<std::string> assert_fn(
    "replace-asserts-fn",
    llvm::cl::desc("Insert a function that marks the header of the loop"),
    llvm::cl::init("__assert_fail"));

bool CloneMetadata(const llvm::Instruction *i1, llvm::Instruction *i2);

namespace {

class ReplaceAsserts : public FunctionPass {
public:
  static char ID;

  ReplaceAsserts() : FunctionPass(ID) {}

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
  }

  bool runOnFunction(Function &F) override;
};

bool ReplaceAsserts::runOnFunction(Function &F) {
  if (F.isDeclaration())
    return false;

  Module *M = F.getParent();
  const Function *targetAssert = M->getFunction(assert_fn);
  if (!targetAssert || targetAssert->isIntrinsic() ||
      !targetAssert->isDeclaration())
    return false;

  bool modified = false;
  Function *ver_err = nullptr;

  for (inst_iterator I = inst_begin(F), E = inst_end(F); I != E;) {
    Instruction *ins = &*I++;
    if (CallInst *CI = dyn_cast<CallInst>(ins)) {
      if (CI->isInlineAsm())
        continue;

      const Function *callee = CI->getCalledFunction();
      if (!callee) {
#if LLVM_VERSION_MAJOR >= 8
        const Value *val = CI->getCalledOperand()->stripPointerCasts();
#else
        const Value *val = CI->getCalledValue()->stripPointerCasts();
#endif
        callee = dyn_cast<Function>(val);
      }
      if (callee != targetAssert)
        continue;

      if (!ver_err) {
        LLVMContext &Ctx = M->getContext();
        auto C = M->getOrInsertFunction("__VERIFIER_error", Type::getVoidTy(Ctx)
#if LLVM_VERSION_MAJOR < 5
                                                                ,
                                        nullptr
#endif
        );
#if LLVM_VERSION_MAJOR >= 9
        ver_err = cast<Function>(C.getCallee()->stripPointerCasts());
#else
        ver_err = cast<Function>(C);
#endif
      }

      auto *CI2 = CallInst::Create(ver_err, "", CI);
      CloneMetadata(CI, CI2);
      CI->eraseFromParent();

      modified = true;
    }
  }
  return modified;
}

static RegisterPass<ReplaceAsserts>
    RASS("replace-asserts",
         "Replace assert calls with calls to __VERIFIER_error");
char ReplaceAsserts::ID;
} // namespace
