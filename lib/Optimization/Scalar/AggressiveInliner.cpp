//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
/// @file AggressiveInliner.cpp
/// @brief Aggressive inliner pass implementation
///===----------------------------------------------------------------------===//

#include "Optimization/Scalar/AggressiveInliner.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include <string>

llvm::cl::list<std::string> noinline(
    "ainline-noinline",
    llvm::cl::desc("Do not inline the given functions (comma-separated)\n"),
    llvm::cl::CommaSeparated);

using namespace llvm;

class AggressiveInliner : public ModulePass {
public:
  static char ID;

  AggressiveInliner() : ModulePass(ID) {}

  bool runOnModule(Module &M) override;
};

static RegisterPass<AggressiveInliner>
    DLTU("ainline", "Aggressive inliner - inline as much as you can.");

char AggressiveInliner::ID;

ModulePass *llvm::createAggressiveInlinerPass() {
  return new AggressiveInliner();
}

bool AggressiveInliner::runOnModule(Module &M) {
  DenseSet<const Function *> IgnoredFuncs;
  bool IgnoreUnnamed = false;
  if (!noinline.empty()) {
    for (const std::string &Name : noinline) {
      if (Name.empty()) {
        IgnoreUnnamed = true;
      } else if (const Function *F = M.getFunction(Name)) {
        IgnoredFuncs.insert(F);
      }
    }
  }
  const bool CheckIgnored = IgnoreUnnamed || !IgnoredFuncs.empty();

  bool changed = false;
  SmallVector<CallInst *, 64> Calls;

  for (Function &F : M) {
    if (F.isDeclaration())
      continue;

    Calls.clear();
    for (BasicBlock &B : F) {
      for (Instruction &I : B) {
        auto *CI = dyn_cast<CallInst>(&I);
        if (!CI)
          continue;
        Function *Callee = CI->getCalledFunction();
        if (!Callee || Callee->isDeclaration() || Callee == &F)
          continue;
        if (CheckIgnored &&
            ((IgnoreUnnamed && !Callee->hasName()) ||
             IgnoredFuncs.count(Callee)))
          continue;
        Calls.push_back(CI);
      }
    }

    for (CallInst *CI : Calls) {
      InlineFunctionInfo IFI;
#if LLVM_VERSION_MAJOR > 10
      auto result = InlineFunction(*CI, IFI);
      if (result.isSuccess())
        changed = true;
#else
      if (InlineFunction(CI, IFI))
        changed = true;
#endif
    }
  }

  return changed;
}
