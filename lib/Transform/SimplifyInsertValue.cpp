//===-- SimplifyInsertValue.cpp - Remove extraneous insertvalue insts------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// Simplify insertvalue
// Replace insertvalue by storess where possible
//
//===----------------------------------------------------------------------===//
#define DEBUG_TYPE "simplify-iv"

#include "Transform/SimplifyInsertValue.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/FormattedStream.h"
#include "llvm/Transforms/Utils/Cloning.h"

using namespace llvm;

// Pass statistic
STATISTIC(numErased, "Number of Instructions Deleted");

//
// Method: runOnModule()
//
// Description:
//  Entry point for this LLVM pass. Search for insertvalue instructions
//  that can be simplified.
//
// Inputs:
//  M - A reference to the LLVM module to transform.
//
// Outputs:
//  M - The transformed LLVM module.
//
// Return value:
// true  - The module was modified.
// false - The module was not modified.
//
PreservedAnalyses SimplifyIV::run(Module &M, ModuleAnalysisManager &) {
  bool erased_this_run = false;
  Type *Int32Ty = Type::getInt32Ty(M.getContext());
  Constant *Zero32 = ConstantInt::get(Int32Ty, 0);
  SmallVector<StoreInst *, 16> worklist;
  SmallVector<Value *, 8> Indices;

  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    worklist.clear();
    for (BasicBlock &B : F) {
      for (BasicBlock::iterator I = B.begin(), BE = B.end(); I != BE;) {
        InsertValueInst *IV = dyn_cast<InsertValueInst>(I++);
        if (!IV)
          continue;
        // Find all insert value instructions.
        if (!IV->hasOneUse())
          continue;
        // Check that its only use is a StoreInst
        StoreInst *SI = dyn_cast<StoreInst>(IV->user_back());
        if (!SI)
          continue;
        // Check that it is the stored value
        if (SI->getOperand(0) != IV)
          continue;
        erased_this_run = true;
        numErased++;
        Type *PtrElemTy = cast<PointerType>(SI->getOperand(1)->getType())
                              ->getPointerElementType();
        do {
          // replace by a series of gep/stores
          Indices.clear();
          Indices.reserve(1 + IV->getNumIndices());
          Indices.push_back(Zero32);
          for (unsigned Idx : IV->indices())
            Indices.push_back(ConstantInt::get(Int32Ty, Idx));
          GetElementPtrInst *GEP = GetElementPtrInst::CreateInBounds(
              PtrElemTy, SI->getOperand(1), Indices, SI->getName(), SI);
          new StoreInst(IV->getInsertedValueOperand(), GEP, SI);
          IV = dyn_cast<InsertValueInst>(IV->getAggregateOperand());
        } while (IV);
        worklist.push_back(SI);
      }
    }
    for (StoreInst *SI : worklist)
      SI->eraseFromParent();
  }
  return erased_this_run ? PreservedAnalyses::allInSet<CFGAnalyses>()
                         : PreservedAnalyses::all();
}
