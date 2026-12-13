//===-- MergeGEP.cpp - Merge GEPs for indexing in arrays ------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// Merge chained GEPs; Specially useful for arrays inside structs
//
//===----------------------------------------------------------------------===//
#define DEBUG_TYPE "merge-gep"

#include "Transform/MergeGEP.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GetElementPtrTypeIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Utils/Cloning.h"

// Pass statistics
STATISTIC(numMerged, "Number of GEPs merged");

using namespace llvm;

static GetElementPtrInst *simplifyGEP(GetElementPtrInst *GEP);
//
// Method: runOnModule()
//
// Description:
//  Entry point for this LLVM pass.
//  Merge chained GEPs into a single GEP
//
// Inputs:
//  M - A reference to the LLVM module to transform
//
// Outputs:
//  M - The transformed LLVM module.
//
// Return value:
//  true  - The module was modified.
//  false - The module was not modified.
//
PreservedAnalyses MergeArrayGEP::run(Module &M, ModuleAnalysisManager &) {
  bool changed_any = false;
  SmallVector<GetElementPtrInst *, 32> Worklist;
  SmallPtrSet<GetElementPtrInst *, 32> InWorklist;

  auto enqueue = [&](GetElementPtrInst *G) {
    if (G && InWorklist.insert(G).second)
      Worklist.push_back(G);
  };

  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    Worklist.clear();
    InWorklist.clear();

    for (BasicBlock &B : F) {
      for (Instruction &I : B) {
        if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
          if (isa<GEPOperator>(GEP->getOperand(0)))
            enqueue(GEP);
        }
      }
    }

    size_t Head = 0;
    while (Head < Worklist.size()) {
      GetElementPtrInst *GEP = Worklist[Head++];
      InWorklist.erase(GEP);

      if (GetElementPtrInst *Result = simplifyGEP(GEP)) {
        changed_any = true;
        if (isa<GEPOperator>(Result->getOperand(0)))
          enqueue(Result);
        for (User *U : Result->users()) {
          if (auto *UserGEP = dyn_cast<GetElementPtrInst>(U)) {
            if (UserGEP->getOperand(0) == Result)
              enqueue(UserGEP);
          }
        }
      }
    }
  }
  return changed_any ? PreservedAnalyses::allInSet<CFGAnalyses>()
                     : PreservedAnalyses::all();
}

//
// Method: simplifyGEP()
//
// Description:
//  Check if this GEP's pointer argument is a GEP(Inst/ConstExpr)
//  If so check if we can merge the two GEPs into a single GEP
//
// Inputs:
//  GEP - A pointer to the GEP to simplify
//
static GetElementPtrInst *simplifyGEP(GetElementPtrInst *GEP) {
  Value *PtrOp = GEP->getOperand(0);
  if (GEPOperator *Src = dyn_cast<GEPOperator>(PtrOp)) {
    // Note that if our source is a gep chain itself that we wait for that
    // chain to be resolved before we perform this transformation.  This
    // avoids us creating a TON of code in some cases.
    //
    if (GetElementPtrInst *SrcGEP =
            dyn_cast<GetElementPtrInst>(Src->getOperand(0)))
      if (SrcGEP->getNumOperands() == 2)
        return nullptr; // Wait until our source is folded to completion.

    SmallVector<Value *, 8> Indices;

    // Find out whether the last index in the source GEP is a sequential idx.
    bool EndsWithSequential = false;
    if (Src->getNumOperands() == 2) {
      EndsWithSequential = true;
    } else {
      for (gep_type_iterator I = gep_type_begin(*Src), E = gep_type_end(*Src);
           I != E; ++I)
        EndsWithSequential = !I.isStruct();
    }

    auto isZeroConst = [](const Value *V) {
      const auto *C = dyn_cast<Constant>(V);
      return C && C->isNullValue();
    };

    // Can we combine the two pointer arithmetics offsets?
    if (EndsWithSequential) {
      // Replace: gep (gep %P, long B), long A, ...
      // With:    T = long A+B; gep %P, T, ...
      //
      Value *Sum;
      Value *SO1 = Src->getOperand(Src->getNumOperands() - 1);
      Value *GO1 = GEP->getOperand(1);
      if (isZeroConst(SO1)) {
        Sum = GO1;
      } else if (isZeroConst(GO1)) {
        Sum = SO1;
      } else {
        // If they aren't the same type, then the input hasn't been processed
        // by the loop above yet (which canonicalizes sequential index types to
        // intptr_t).  Just avoid transforming this until the input has been
        // normalized.
        if (SO1->getType() != GO1->getType())
          return nullptr;
        Sum = llvm::BinaryOperator::Create(BinaryOperator::Add, SO1, GO1,
                                           PtrOp->getName() + ".sum", GEP);
      }

      // Update the GEP in place if possible.
      if (Src->getNumOperands() == 2) {
        GEP->setOperand(0, Src->getOperand(0));
        GEP->setOperand(1, Sum);
        numMerged++;
        return GEP;
      }
      Indices.reserve(Src->getNumOperands() + GEP->getNumOperands() - 3);
      Indices.append(Src->op_begin() + 1, Src->op_end() - 1);
      Indices.push_back(Sum);
      Indices.append(GEP->op_begin() + 2, GEP->op_end());
    } else if (isa<Constant>(GEP->idx_begin()) &&
               cast<Constant>(GEP->idx_begin())->isNullValue() &&
               Src->getNumOperands() != 1) {
      // Otherwise we can do the fold if the first index of the GEP is a zero
      Indices.reserve(Src->getNumOperands() + GEP->getNumOperands() - 3);
      Indices.append(Src->op_begin() + 1, Src->op_end());
      Indices.append(GEP->idx_begin() + 1, GEP->idx_end());
    }

    if (!Indices.empty()) {
      GetElementPtrInst *GEPNew =
          (GEP->isInBounds() && Src->isInBounds())
              ? GetElementPtrInst::CreateInBounds(Src->getSourceElementType(),
                                                  Src->getOperand(0), Indices,
                                                  GEP->getName(), GEP)
              : GetElementPtrInst::Create(Src->getSourceElementType(),
                                          Src->getOperand(0), Indices,
                                          GEP->getName(), GEP);
      numMerged++;
      GEP->replaceAllUsesWith(GEPNew);
      GEP->eraseFromParent();
      return GEPNew;
    }
  }
  return nullptr;
}
