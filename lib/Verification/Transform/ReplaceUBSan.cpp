//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.

#include "llvm/ADT/DenseMap.h"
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

bool CloneMetadata(const llvm::Instruction *i1, llvm::Instruction *i2);

namespace {

llvm::cl::opt<bool>
    justRemove("replace-ubsan-just-remove",
               llvm::cl::desc("Just remove the UBSan checks instead of "
                              "replacing them with error call\n"),
               llvm::cl::init(false));

llvm::cl::opt<bool>
    keepShifts("replace-ubsan-keep-shifts",
               llvm::cl::desc("Keep checks for shifts (i.e., replace them with "
                              "error call, the rest of ubsan is removed"),
               llvm::cl::init(false));

class ReplaceUBSan : public FunctionPass {
  SmallDenseMap<const Function *, bool, 8> ubsanDecls;

public:
  static char ID;

  ReplaceUBSan() : FunctionPass(ID) {}

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
  }

  bool doInitialization(Module &M) override {
    ubsanDecls.clear();
    for (const Function &F : M) {
      if (F.isIntrinsic() || !F.isDeclaration() || !F.hasName())
        continue;
      StringRef name = F.getName();
      if (name.startswith("__ubsan_handle")) {
        ubsanDecls.try_emplace(&F, name.startswith("__ubsan_handle_shift"));
      }
    }
    return false;
  }

  bool runOnFunction(Function &F) override;
};

bool ReplaceUBSan::runOnFunction(Function &F) {
  if (F.isDeclaration() || ubsanDecls.empty())
    return false;

  bool modified = false;
  Module *M = F.getParent();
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
      if (!callee)
        continue;

      auto It = ubsanDecls.find(callee);
      if (It == ubsanDecls.end())
        continue;

      const bool isshift = It->second;
      // just remove ?
      if (justRemove && (!keepShifts || !isshift)) {
        CI->eraseFromParent();
        modified = true;
        continue;
      }

      // replace
      if (!ver_err) {
        LLVMContext &Ctx = M->getContext();
        auto C =
            M->getOrInsertFunction("__VERIFIER_error", Type::getVoidTy(Ctx)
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

} // namespace

static RegisterPass<ReplaceUBSan>
    RUBS("replace-ubsan", "Replace ubsan calls with calls to __VERIFIER_error");
char ReplaceUBSan::ID;
