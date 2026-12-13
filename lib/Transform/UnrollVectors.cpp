//===- UnrollVectors.cpp - Expand vector operations to scalar operations
//------===//
//
// This file is distributed under the MIT License. See LICENSE for details.
//
//===----------------------------------------------------------------------===//
/// \file
/// \brief Vector unrolling pass implementation
///
/// This pass eliminates vector load, store, phi, insertelement, and
/// extractelement instructions by expanding them into sequences of scalar
/// instructions. This covers remaining cases that may be left over after
/// running the built-in
/// --scalarizer pass.
///
/// Note that the pass does not delete the vector operations on its own, but it
/// does leave them unused whenever possible, so that --dce can eliminate them.
///===----------------------------------------------------------------------===//

// UnrollVectors pass eliminates vector `load`, `store`, `phi`,
// `insertelement`, and `extractelement` instructions by expanding them into
// sequences of scalar instructions. This covers the remaining cases that may
// be left over after running the built-in `--scalarizer` pass.
//
// Note that the pass does not delete the vector operations on its own, but it
// does leave them unused whenever possible, so that `--dce` can eliminate
// them.
#include "Transform/UnrollVectors.h"

#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

// Check if a type is a vector that can be unrolled by this pass.
// Only fixed-size vectors with byte-aligned elements are supported.
static VectorType *unrollableVectorType(Type *Ty, const DataLayout &DL) {
  if (auto *VecTy = dyn_cast<VectorType>(Ty)) {
    if (DL.getTypeSizeInBits(VecTy->getElementType()).getFixedValue() % 8 !=
        0) {
      return nullptr;
    }
    return VecTy;
  }
  return nullptr;
}

namespace {
// Forward declaration
static bool
handleKnownInst(Instruction *I, const DataLayout &DL, Type *Int32Ty,
                DenseMap<Value *, SmallVector<Value *, 2>> &UnrollMap);

// Helper function to unroll a function (used by both legacy and new pass
// managers)
static bool unrollVectorsInFunction(Function &F,
                                    FunctionAnalysisManager *FAM) {
  if (F.isDeclaration() || F.empty()) {
    return false;
  }

  Module *M = F.getParent();
  const DataLayout &DL = M->getDataLayout();
  Type *Int32Ty = Type::getInt32Ty(M->getContext());

  bool Changed = false;
  bool HasVectorLoad = false;
  DenseMap<Value *, SmallVector<Value *, 2>> UnrollMap;
  SmallVector<PHINode *, 8> UnrolledPHIs;

  // Unroll vector-typed phi nodes and detect whether any unrollable vector
  // loads exist before constructing a DominatorTree.
  for (BasicBlock &BB : F) {
    for (PHINode &PHI : BB.phis()) {
      if (VectorType *VecTy = unrollableVectorType(PHI.getType(), DL)) {
        unsigned Count = VecTy->getElementCount().getFixedValue();
        Type *ElemTy = VecTy->getElementType();
        SmallVector<Value *, 2> Elems;
        Elems.reserve(Count);
        for (unsigned i = 0; i < Count; ++i) {
          PHINode *ElemPHI =
              PHINode::Create(ElemTy, PHI.getNumIncomingValues(),
                              Twine(PHI.getName()).concat(Twine(i)), &BB);
          Elems.push_back(ElemPHI);
        }
        UnrollMap.try_emplace(&PHI, std::move(Elems));
        UnrolledPHIs.push_back(&PHI);
        Changed = true;
      }
    }
    if (!HasVectorLoad && UnrolledPHIs.empty()) {
      for (Instruction &I : BB) {
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          if (LI->isSimple() && unrollableVectorType(LI->getType(), DL)) {
            HasVectorLoad = true;
            break;
          }
        }
      }
    }
  }

  // InsertElement and ExtractElement only rewrite values present in UnrollMap,
  // which is only seeded by vector PHIs and simple vector Loads.
  if (UnrolledPHIs.empty() && !HasVectorLoad) {
    return false;
  }

  auto processBlock = [&](BasicBlock *BB) {
    for (Instruction &I : *BB) {
      if (handleKnownInst(&I, DL, Int32Ty, UnrollMap)) {
        Changed = true;
      }
    }
  };

  if (F.size() == 1) {
    processBlock(&F.getEntryBlock());
  } else {
    // Walk all instructions in dominance order, reusing cached DT if present.
    DominatorTree *DomPtr =
        FAM ? FAM->getCachedResult<DominatorTreeAnalysis>(F) : nullptr;
    DominatorTree LocalDom;
    if (!DomPtr) {
      LocalDom.recalculate(F);
      DomPtr = &LocalDom;
    }

    SmallVector<DomTreeNode *, 32> Pending;
    DomTreeNode *Root = DomPtr->getRootNode();
    if (!Root) {
      return Changed;
    }
    Pending.push_back(Root);

    while (!Pending.empty()) {
      DomTreeNode *Node = Pending.pop_back_val();
      for (DomTreeNode *Child : *Node) {
        Pending.push_back(Child);
      }
      processBlock(Node->getBlock());
    }
  }

  // Set incoming values for all vector-typed phi nodes.
  for (PHINode *PHI : UnrolledPHIs) {
    SmallVector<Value *, 2> &Unrolled = UnrollMap[PHI];
    unsigned Count =
        cast<VectorType>(PHI->getType())->getElementCount().getFixedValue();
    SmallVector<Value *, 2> ExtractedElems;
    for (unsigned i = 0; i < PHI->getNumIncomingValues(); ++i) {
      BasicBlock *IncBB = PHI->getIncomingBlock(i);
      Value *IncVal = PHI->getIncomingValue(i);

      auto it = UnrollMap.find(IncVal);
      const SmallVectorImpl<Value *> *IncElemsPtr = nullptr;
      if (it == UnrollMap.end()) {
        ExtractedElems.clear();
        ExtractedElems.reserve(Count);
        Instruction *InsertPt = IncBB->getTerminator();
        for (unsigned j = 0; j < Count; ++j) {
          Value *Idx = ConstantInt::get(Int32Ty, j);
          auto *EE = ExtractElementInst::Create(
              IncVal, Idx, Twine(PHI->getName()).concat(".inc"), InsertPt);
          ExtractedElems.push_back(EE);
        }
        IncElemsPtr = &ExtractedElems;
        Changed = true;
      } else {
        IncElemsPtr = &it->second;
      }

      for (unsigned j = 0; j < Count; ++j) {
        PHINode *ElemPHI = cast<PHINode>(Unrolled[j]);
        ElemPHI->setIncomingBlock(i, IncBB);
        ElemPHI->setIncomingValue(i, (*IncElemsPtr)[j]);
      }
    }
  }

  return Changed;
}

static bool
handleKnownInst(Instruction *I, const DataLayout &DL, Type *Int32Ty,
                DenseMap<Value *, SmallVector<Value *, 2>> &UnrollMap) {
  switch (I->getOpcode()) {
  case Instruction::InsertElement: {
    auto *InsertElement = cast<InsertElementInst>(I);
    if (!unrollableVectorType(InsertElement->getType(), DL)) {
      return false;
    }

    Value *Vector = InsertElement->getOperand(0);
    Value *Elem = InsertElement->getOperand(1);
    Value *IndexVal = InsertElement->getOperand(2);

    auto *ConstIndexVal = dyn_cast<ConstantInt>(IndexVal);
    if (!ConstIndexVal) {
      return false;
    }
    unsigned Index = ConstIndexVal->getZExtValue();

    auto it = UnrollMap.find(Vector);
    if (it == UnrollMap.end()) {
      return false;
    }
    if (Index >= it->second.size()) {
      return false;
    }
    SmallVector<Value *, 2> Elems = it->second;
    Elems[Index] = Elem;
    UnrollMap.try_emplace(InsertElement, std::move(Elems));
    return true;
  }

  case Instruction::ExtractElement: {
    auto *ExtractElement = cast<ExtractElementInst>(I);
    if (!unrollableVectorType(ExtractElement->getVectorOperandType(), DL)) {
      return false;
    }

    Value *Vector = ExtractElement->getOperand(0);
    Value *IndexVal = ExtractElement->getOperand(1);

    auto *ConstIndexVal = dyn_cast<ConstantInt>(IndexVal);
    if (!ConstIndexVal) {
      return false;
    }
    unsigned Index = ConstIndexVal->getZExtValue();

    auto it = UnrollMap.find(Vector);
    if (it == UnrollMap.end()) {
      return false;
    }
    SmallVector<Value *, 2> &Elems = it->second;
    if (Index >= Elems.size()) {
      return false;
    }
    ExtractElement->replaceAllUsesWith(Elems[Index]);
    return true;
  }

  case Instruction::Load: {
    auto *Load = cast<LoadInst>(I);
    VectorType *VecTy = unrollableVectorType(Load->getType(), DL);
    if (!VecTy || !Load->isSimple()) {
      return false;
    }

    unsigned Count = VecTy->getElementCount().getFixedValue();
    Type *ElemTy = VecTy->getElementType();
    unsigned AddrSpace = Load->getPointerAddressSpace();
    Value *Ptr = Load->getPointerOperand();
    Ptr = CastInst::Create(Instruction::BitCast, Ptr,
                           PointerType::get(ElemTy, AddrSpace),
                           Twine(Ptr->getName(), "elem"), Load);

    MaybeAlign MAlign = Load->getAlign();
    uint64_t ElemSize = DL.getTypeStoreSize(ElemTy);
    Align LoadAlign = MAlign.valueOrOne();

    if (LoadAlign.value() > ElemSize) {
      assert(LoadAlign.value() % ElemSize == 0);
      LoadAlign = Align(ElemSize);
    }

    SmallVector<Value *, 2> Elems;
    Elems.reserve(Count);
    for (unsigned i = 0; i < Count; ++i) {
      Value *OffsetPtr;
      if (i == 0) {
        OffsetPtr = Ptr;
      } else {
        Value *Idxs[1] = {ConstantInt::get(Int32Ty, i)};
        OffsetPtr = GetElementPtrInst::CreateInBounds(
            ElemTy, Ptr, Idxs, Twine(Ptr->getName()).concat(Twine(i)), Load);
      }

      LoadInst *ElemLoad = new LoadInst(ElemTy, OffsetPtr,
                                        Twine(Load->getName()).concat(Twine(i)),
                                        false, LoadAlign, Load);

      Elems.push_back(ElemLoad);
    }
    UnrollMap.try_emplace(Load, std::move(Elems));
    return true;
  }

  default:
    return false;
  }
}

} // end of anonymous namespace

// New Pass Manager implementation
PreservedAnalyses UnrollVectorsPass::run(Function &F,
                                         FunctionAnalysisManager &FAM) {
  bool Changed = unrollVectorsInFunction(F, &FAM);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
