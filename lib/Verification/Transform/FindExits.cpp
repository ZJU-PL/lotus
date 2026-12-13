#include "Verification/Transform/FindExits.h"

#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

static cl::opt<bool>
    no_change_assumes("no-change-assumes",
                      cl::desc("Do not replace __VERIFIER_assume with "
                               "__INSTR_check_assume"),
                      cl::init(false));

static cl::opt<bool>
    use_exit("find-exits-use-exit",
             cl::desc("Use calls to __VERIFIER_exit() instead of "
                      "__VERIFIER_silent_exit"),
             cl::init(false));

namespace {

bool CloneMetadata(const Instruction *i1, Instruction *i2) {
  if (i1->hasMetadata()) {
    i2->setDebugLoc(i1->getDebugLoc());
    return true;
  }
  return false;
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

char FindExitsPass::ID = 0;

bool FindExitsPass::runOnFunction(Function &F) {
  if (F.isDeclaration())
    return false;

  bool modified = false;
  Module *M = F.getParent();
  LLVMContext &Ctx = M->getContext();
  const bool isMain = F.getName().equals("main");

  Type *argTy = Type::getInt32Ty(Ctx);
  Value *zero32 = ConstantInt::get(argTy, 0);
  Function *exitF = nullptr;
  auto getExitFn = [&]() -> Function * {
    if (!exitF) {
      FunctionCallee exitC = M->getOrInsertFunction(
          use_exit ? "__VERIFIER_exit" : "__VERIFIER_silent_exit",
          Type::getVoidTy(Ctx), argTy);
      exitF = cast<Function>(exitC.getCallee());
      exitF->addFnAttr(Attribute::NoReturn);
    }
    return exitF;
  };

  const Function *assumeFn =
      no_change_assumes ? nullptr : M->getFunction("__VERIFIER_assume");
  Function *checkAssumeF = nullptr;

  for (auto &B : F) {
    // Find exit blocks (no successors)
    if (succ_empty(&B)) {
      auto &BI = B.back();
      if (isMain || !isa<ReturnInst>(&BI)) {
        // Return inst does not abort the program (unless in main)
        auto *new_CI = CallInst::Create(getExitFn(), {zero32}, "", &BI);
        CloneMetadata(&BI, new_CI);
        modified = true;
      }
    }

    if (!assumeFn)
      continue;

    // Change __VERIFIER_assume to __INSTR_check_assume
    for (auto &I : B) {
      if (auto *CI = dyn_cast<CallInst>(&I)) {
        const Function *calledFun = CI->getCalledFunction();
        if (!calledFun)
          calledFun =
              dyn_cast<Function>(CI->getCalledOperand()->stripPointerCasts());
        if (calledFun == assumeFn) {
          if (!checkAssumeF) {
            auto ICAC = M->getOrInsertFunction("__INSTR_check_assume",
                                               Type::getVoidTy(Ctx), argTy);
            checkAssumeF = cast<Function>(ICAC.getCallee());
          }
          CI->setCalledFunction(checkAssumeF);
          modified = true;
        }
      }
    }
  }

  return modified;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<lotus::verification::transform::FindExitsPass>
    X("find-exits",
      "Put calls to __VERIFIER_silent_exit into bitcode before any exit");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createFindExitsPass() { return new FindExitsPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
