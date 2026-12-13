#include "Verification/Transform/InternalizeGlobals.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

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

char InternalizeGlobalsPass::ID = 0;

static Function *get_verifier_make_nondet(Module *M, const DataLayout &DL,
                                          Type *i8PtrTy) {
  LLVMContext &Ctx = M->getContext();
  auto C = M->getOrInsertFunction(
      "__VERIFIER_make_nondet", Type::getVoidTy(Ctx),
      i8PtrTy,                                                // addr
      Type::getIntNTy(Ctx, DL.getPointerSizeInBits()),        // nbytes
      i8PtrTy                                                 // name
  );
  return cast<Function>(C.getCallee());
}

static Type *get_size_t(LLVMContext &Ctx, const DataLayout &DL) {
  return DL.getPointerSizeInBits() > 32 ? Type::getInt64Ty(Ctx)
                                        : Type::getInt32Ty(Ctx);
}

bool InternalizeGlobalsPass::runOnModule(Module &M) {
  Function *main = M.getFunction("main");
  if (!main || main->isDeclaration())
    return false;

  // Collect external globals upfront so newly created PrivateLinkage globals
  // are not revisited during iteration.
  SmallVector<GlobalVariable *, 16> ExternGlobals;
  for (GlobalVariable &GV : M.globals()) {
    if (GV.hasInitializer())
      continue;
    if (GV.hasName()) {
      StringRef name = GV.getName();
      if (name == "stdin" || name == "stderr" || name == "stdout")
        continue;
    }
    ExternGlobals.push_back(&GV);
  }
  if (ExternGlobals.empty())
    return false;

  bool modified = false;
  LLVMContext &Ctx = M.getContext();
  const DataLayout &DL = M.getDataLayout();
  Type *i8PtrTy = Type::getInt8PtrTy(Ctx);
  Type *size_t_Ty = get_size_t(Ctx, DL);
  Function *vms = nullptr;
  BasicBlock &entryBlock = main->getEntryBlock();

  for (GlobalVariable *GVP : ExternGlobals) {
    GlobalVariable &GV = *GVP;

    // GV is a pointer to some memory, we want the size of the memory
    Type *Ty = GV.getValueType();
    if (!Ty->isSized()) {
      errs() << "ERROR: failed making global variable symbolic "
                "(type is unsized): "
             << GV.getName() << "\n";
      continue;
    }

    // What memory will be made symbolic
    Value *memory = &GV;

    // The global is a pointer, so create an object that it can point to
    if (Ty->isPointerTy()) {
      Type *PointeeTy = Ty->getPointerElementType();
      if (!PointeeTy->isSized()) {
        errs() << "ERROR: failed making global variable symbolic "
                  "(referenced type is unsized): "
               << GV.getName() << "\n";
        continue;
      }

      Constant *init = Constant::getNullValue(PointeeTy);
      GlobalVariable *pointedG =
          new GlobalVariable(M, PointeeTy, false /*constant*/,
                             GlobalVariable::PrivateLinkage, init);
      GV.setInitializer(pointedG);

      memory = pointedG;
      Ty = PointeeTy;
    } else {
      // Set initializer (will be overwritten at beginning of main)
      if (GV.hasName() && GV.getName() == "optind") {
        GV.setInitializer(ConstantInt::get(Type::getInt32Ty(Ctx), 1));
      } else {
        GV.setInitializer(Constant::getNullValue(Ty));
      }
    }

    // Skip optind and optarg (keep their initializers)
    if (GV.hasName()) {
      StringRef name = GV.getName();
      if (name == "optind" || name == "optarg")
        continue;
    }

    if (!vms)
      vms = get_verifier_make_nondet(&M, DL, i8PtrTy);

    CastInst *CastI = CastInst::CreatePointerCast(memory, i8PtrTy);

    StringRef nameRef = GV.hasName() ? GV.getName() : StringRef("extern-global");
    Constant *name = ConstantDataArray::getString(Ctx, nameRef);
    GlobalVariable *nameG =
        new GlobalVariable(M, name->getType(), true /*constant*/,
                           GlobalVariable::PrivateLinkage, name);
    Value *args[] = {CastI, ConstantInt::get(size_t_Ty, DL.getTypeAllocSize(Ty)),
                     ConstantExpr::getPointerCast(nameG, i8PtrTy)};
    CallInst *CI = CallInst::Create(vms, args);

    Instruction &Inst = *(entryBlock.begin());
    CastI->insertBefore(&Inst);
    CI->insertBefore(&Inst);

    CloneMetadata(&Inst, CI);

    modified = true;

    GV.setExternallyInitialized(false);
    GV.setConstant(false);
    errs() << "Made global variable '" << GV.getName() << "' non-extern\n";
  }

  return modified;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<
    lotus::verification::transform::InternalizeGlobalsPass>
    X("internalize-globals",
      "Internalize and make non-deterministic external globals");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createInternalizeGlobalsPass() {
  return new InternalizeGlobalsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
