#include "Verification/Transform/ExplicitConsdes.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>

using namespace llvm;

namespace {

struct FunctionEntry {
  uint32_t priority;
  Function *function;
  Value *param;
};

static bool priorityAsc(const FunctionEntry &a, const FunctionEntry &b) {
  return a.priority < b.priority;
}

static bool priorityDesc(const FunctionEntry &a, const FunctionEntry &b) {
  return a.priority > b.priority;
}

void fillFromInitializer(SmallVectorImpl<FunctionEntry> &target,
                         Constant *init) {
  auto *ty = init->getType();
  if (!ty->isArrayTy()) {
    errs() << "explicit-consdes: unexpected type of global var "
              "initializer\n";
    return;
  }

  auto *inner = ty->getArrayElementType();
  if (inner->getStructNumElements() != 3 ||
      !inner->getStructElementType(0)->isIntegerTy() ||
      !inner->getStructElementType(1)
           ->getPointerElementType()
           ->isFunctionTy() ||
      !inner->getStructElementType(2)->isPointerTy()) {
    errs() << "explicit-consdes: unexpected type of element in global "
              "var initializer\n";
    return;
  }

  const unsigned numElems = ty->getArrayNumElements();
  target.reserve(target.size() + numElems);
  for (unsigned i = 0; i < numElems; ++i) {
    // type { i32, void ()*, i8* }
    auto *elem = init->getAggregateElement(i);

    FunctionEntry entry{};
    entry.priority =
        dyn_cast<ConstantInt>(elem->getAggregateElement(0u))->getZExtValue();
    entry.function = dyn_cast<Function>(elem->getAggregateElement(1));
    entry.param = elem->getAggregateElement(2);
    target.push_back(std::move(entry));
  }
}

void markUnused(GlobalVariable *gv) {
  if (!gv)
    return;

  gv->setName(gv->getName() + "_unused");
}

void insertCalls(ArrayRef<FunctionEntry> entries, Instruction *before) {
  if (entries.empty() || !before)
    return;

  const DebugLoc &dl = before->getDebugLoc();
  for (const auto &entry : entries) {
    if (!entry.function)
      continue;

    auto *call = CallInst::Create(entry.function->getFunctionType(),
                                  entry.function, "", before);
    call->setDebugLoc(dl);
  }
}

bool isExit(const Function *f) {
  const FunctionType *fty = f->getFunctionType();
  return f->hasName() && f->getName() == "exit" &&
         fty->getNumParams() == 1 && fty->getParamType(0)->isIntegerTy();
}

bool isMarkExit(const Function *f) {
  const FunctionType *fty = f->getFunctionType();
  return f->hasName() && f->getName() == "__INSTR_mark_exit" &&
         fty->getNumParams() == 0;
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

char ExplicitConsdesPass::ID = 0;

bool ExplicitConsdesPass::runOnModule(Module &mod) {
  SmallVector<FunctionEntry, 8> ctors, dtors;

  GlobalVariable *dtorsVar = mod.getNamedGlobal("llvm.global_dtors");
  GlobalVariable *ctorsVar = mod.getNamedGlobal("llvm.global_ctors");

  if (!ctorsVar && !dtorsVar)
    return false;

  if (dtorsVar) {
    fillFromInitializer(dtors, dtorsVar->getInitializer());
  }

  if (ctorsVar) {
    fillFromInitializer(ctors, ctorsVar->getInitializer());
  }

  // sort them to call order
  std::sort(ctors.begin(), ctors.end(), priorityAsc);
  std::sort(dtors.begin(), dtors.end(), priorityDesc);

  // call constructors at the beginning of main
  auto *main = mod.getFunction("main");
  if (!main || main->isDeclaration()) {
    // No main function, skip constructor insertion
    if (!ctors.empty() || !dtors.empty()) {
      errs() << "explicit-consdes: warning: found ctors/dtors but no main "
                "function\n";
    }
    return false;
  }

  auto *ctorsBefore = main->getEntryBlock().getFirstNonPHIOrDbgOrLifetime();
  if (ctorsBefore)
    insertCalls(ctors, ctorsBefore);

  SmallVector<Instruction *, 16> dtorsBefore;

  if (!dtors.empty()) {
    // search for returns in main
    for (auto &block : *main) {
      if (isa<ReturnInst>(block.getTerminator())) {
        dtorsBefore.push_back(block.getTerminator());
      }
    }
  }

  // Walk only users of exit() instead of scanning every operand of every
  // instruction in the entire module.
  if (Function *exitFn = mod.getFunction("exit")) {
    if (isExit(exitFn)) {
      Function *markExitFn = mod.getFunction("__INSTR_mark_exit");
      const bool hasMarkExit = (markExitFn != nullptr);
      for (User *U : exitFn->users()) {
        if (auto *call = dyn_cast<CallInst>(U)) {
          if (call->getCalledFunction() != exitFn)
            continue;
          if (dtors.empty())
            continue;
          if (!hasMarkExit) {
            dtorsBefore.push_back(call);
          } else {
            auto *prev = call->getPrevNonDebugInstruction();
            auto *markCall = prev ? dyn_cast<CallInst>(prev) : nullptr;
            if (!markCall)
              continue;
            Function *markCalled = markCall->getCalledFunction();
            if (!markCalled || markCalled != markExitFn ||
                !isMarkExit(markCalled))
              continue;
            dtorsBefore.push_back(markCall);
          }
        } else if (isa<Instruction>(U)) {
          errs() << "explicit-consdes: warning: indirect call of exit is "
                    "possible in the program\n";
        }
      }
    }
  }

  for (auto *before : dtorsBefore) {
    insertCalls(dtors, before);
  }

  markUnused(ctorsVar);
  markUnused(dtorsVar);

  return true;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static RegisterPass<lotus::verification::transform::ExplicitConsdesPass>
    X("explicit-consdes",
      "Insert explicit calls of module constructors and destructors", false,
      false);

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createExplicitConsdesPass() { return new ExplicitConsdesPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
