//===-- SimplifyExtractValue.cpp - Remove extraneous extractvalue insts----===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// Simplify extractvalue
//
// Derived from InstCombine
//
//===----------------------------------------------------------------------===//
#define DEBUG_TYPE "simplifyev"

#include "Transform/SimplifyExtractValue.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Utils/Cloning.h"

using namespace llvm;

// Pass statistic
STATISTIC(numErased, "Number of Instructions Deleted");

//
// Method: runOnModule()
//
// Description:
//  Entry point for this LLVM pass. Search for insert/extractvalue instructions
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
PreservedAnalyses SimplifyEV::run(Module &M, ModuleAnalysisManager &) {
  bool erased_this_run = false;
  Type *Int32Ty = Type::getInt32Ty(M.getContext());
  Constant *Zero32 = ConstantInt::get(Int32Ty, 0);

  SmallVector<ExtractValueInst *, 32> Worklist;
  SmallPtrSet<ExtractValueInst *, 32> InWorklist;
  SmallVector<Value *, 8> GEPIndices;

  auto enqueue = [&](ExtractValueInst *EV) {
    if (EV && InWorklist.insert(EV).second)
      Worklist.push_back(EV);
  };

  auto replaceAndErase = [&](ExtractValueInst *EV, Value *Replacement) {
    for (User *U : EV->users()) {
      if (auto *UserEV = dyn_cast<ExtractValueInst>(U)) {
        if (UserEV->getAggregateOperand() == EV)
          enqueue(UserEV);
      }
    }
    EV->replaceAllUsesWith(Replacement);
    EV->eraseFromParent();
    numErased++;
    erased_this_run = true;
  };

  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    Worklist.clear();
    InWorklist.clear();

    for (BasicBlock &B : F) {
      for (Instruction &I : B) {
        if (auto *EV = dyn_cast<ExtractValueInst>(&I))
          enqueue(EV);
      }
    }

    size_t Head = 0;
    while (Head < Worklist.size()) {
      ExtractValueInst *EV = Worklist[Head++];
      InWorklist.erase(EV);

      Value *Agg = EV->getAggregateOperand();
      ArrayRef<unsigned> Idxs = EV->getIndices();

      // Iteratively peel chains of ConstantArray/ConstantStruct and
      // InsertValueInst without creating intermediate IR instructions.
      bool SimplifiedInLoop = false;
      bool Done = false;
      while (!Done) {
        if (Idxs.empty()) {
          replaceAndErase(EV, Agg);
          Done = true;
          break;
        }
        if (Constant *C = dyn_cast<Constant>(Agg)) {
          if (isa<UndefValue>(C)) {
            replaceAndErase(EV, UndefValue::get(EV->getType()));
            Done = true;
            break;
          }
          if (isa<ConstantAggregateZero>(C)) {
            replaceAndErase(EV, Constant::getNullValue(EV->getType()));
            Done = true;
            break;
          }
          if (isa<ConstantArray>(C) || isa<ConstantStruct>(C)) {
            Agg = C->getOperand(Idxs.front());
            Idxs = Idxs.slice(1);
            SimplifiedInLoop = true;
            continue;
          }
          break;
        }
        if (LoadInst *LI = dyn_cast<LoadInst>(Agg)) {
          GEPIndices.clear();
          GEPIndices.reserve(1 + Idxs.size());
          GEPIndices.push_back(Zero32);
          for (unsigned Idx : Idxs)
            GEPIndices.push_back(ConstantInt::get(Int32Ty, Idx));

          Type *PtrElemTy = cast<PointerType>(LI->getOperand(0)->getType())
                                ->getPointerElementType();
          GetElementPtrInst *GEP = GetElementPtrInst::CreateInBounds(
              PtrElemTy, LI->getOperand(0), GEPIndices, LI->getName(), LI);
          LoadInst *LINew =
              new LoadInst(GEP->getResultElementType(), GEP, "", LI);
          replaceAndErase(EV, LINew);
          Done = true;
          break;
        }
        if (InsertValueInst *IV = dyn_cast<InsertValueInst>(Agg)) {
          const unsigned *exti = Idxs.begin();
          const unsigned *exte = Idxs.end();
          const unsigned *insi = IV->idx_begin();
          const unsigned *inse = IV->idx_end();
          bool Disjoint = false;
          for (; exti != exte && insi != inse; ++exti, ++insi) {
            if (*insi != *exti) {
              Agg = IV->getAggregateOperand();
              SimplifiedInLoop = true;
              Disjoint = true;
              break;
            }
          }
          if (Disjoint)
            continue;
          if (exti == exte && insi == inse) {
            replaceAndErase(EV, IV->getInsertedValueOperand());
            Done = true;
            break;
          }
          if (exti == exte) {
            ExtractValueInst *NewEV = ExtractValueInst::Create(
                IV->getAggregateOperand(), Idxs, "", EV);
            InsertValueInst *NewIV = InsertValueInst::Create(
                NewEV, IV->getInsertedValueOperand(),
                makeArrayRef(insi, inse), "", EV);
            enqueue(NewEV);
            replaceAndErase(EV, NewIV);
            Done = true;
            break;
          }
          if (insi == inse) {
            Agg = IV->getInsertedValueOperand();
            Idxs = makeArrayRef(exti, exte);
            SimplifiedInLoop = true;
            continue;
          }
        }
        break;
      }

      if (!Done && SimplifiedInLoop) {
        ExtractValueInst *EVNew =
            ExtractValueInst::Create(Agg, Idxs, "", EV);
        enqueue(EVNew);
        replaceAndErase(EV, EVNew);
      }
    }
  }
  return erased_this_run ? PreservedAnalyses::allInSet<CFGAnalyses>()
                         : PreservedAnalyses::all();
}
