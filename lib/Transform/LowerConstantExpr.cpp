//===- LowerConstantExpr.cpp - Convert constant expressions to instructions
//----===//
//
// This file is distributed under the MIT License. See LICENSE for details.
//
//===----------------------------------------------------------------------===//
/// \file
/// \brief Constant expression lowering pass implementation
///
/// This pass converts constant expressions to regular instructions, which
/// can simplify analysis by eliminating complex constant expressions that
/// may be difficult to handle in downstream passes.
///
/// Constant expressions are expressions that can be computed at compile time
/// but exist as values in the IR. Converting them to instructions can help:
/// - Simplify analysis passes
/// - Make the IR more uniform
/// - Enable further optimization
///===----------------------------------------------------------------------===//

// LowerConstantExpr pass converts constant expressions to regular instructions.
// This is useful for simplifying analysis by eliminating complex constant
// expressions that may be difficult to handle in downstream passes.

#include "Transform/LowerConstantExpr.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/ErrorHandling.h>

#define DEBUG_TYPE "lower-constant-expr"

// Fast pre-check to avoid exception-frame and map setup when no operand is a
// ConstantExpr (the common case for >99% of instructions).
static inline bool hasConstantExprOperand(const Instruction &I) {
  for (const Use &U : I.operands()) {
    if (isa_and_nonnull<ConstantExpr>(U.get()))
      return true;
  }
  return false;
}

// Transform an instruction by converting its constant expression operands to
// regular instructions. For PHI nodes, inserts new instructions before the
// terminator of the incoming block. For other instructions, inserts new
// instructions before the current instruction. Returns true if any
// transformation was performed.
static bool transform(Instruction &I) {
  if (!hasConstantExprOperand(I))
    return false;

  try {
    bool Changed = false;
    if (auto *Phi = dyn_cast<PHINode>(&I)) {
      SmallDenseMap<std::pair<ConstantExpr *, BasicBlock *>, Instruction *, 4>
          IncomeMap;
      for (unsigned K = 0, E = Phi->getNumIncomingValues(); K < E; ++K) {
        auto *OpK = Phi->getIncomingValue(K);
        auto *CE = dyn_cast_or_null<ConstantExpr>(OpK);
        if (!CE)
          continue;

        BasicBlock *IncBB = Phi->getIncomingBlock(K);
        auto Key = std::make_pair(CE, IncBB);
        auto It = IncomeMap.find(Key);
        Instruction *CEInst = (It != IncomeMap.end()) ? It->second : nullptr;
        if (!CEInst) {
          try {
            CEInst = CE->getAsInstruction();
            if (!CEInst)
              continue; // Skip if we can't create an instruction

            IncomeMap.try_emplace(Key, CEInst);
            CEInst->insertBefore(IncBB->getTerminator());
            transform(*CEInst);
          } catch (...) {
            errs() << "WARNING: Failed to convert constant expression to "
                      "instruction in PHI node\n";
            continue;
          }
        }
        Phi->setIncomingValue(K, CEInst);
        Changed = true;
      }
    } else {
      for (unsigned K = 0, E = I.getNumOperands(); K < E; ++K) {
        auto *CE = dyn_cast_or_null<ConstantExpr>(I.getOperand(K));
        if (!CE)
          continue;

        try {
          auto *CEInst = CE->getAsInstruction();
          if (!CEInst)
            continue; // Skip if we can't create an instruction

          CEInst->insertBefore(&I);
          transform(*CEInst);
          I.setOperand(K, CEInst);
          Changed = true;
        } catch (...) {
          errs() << "WARNING: Failed to convert constant expression to "
                    "instruction\n";
          continue;
        }
      }
    }
    return Changed;
  } catch (const std::exception &e) {
    errs() << "WARNING: Exception in transform: " << e.what() << "\n";
    return false;
  } catch (...) {
    errs() << "WARNING: Unknown exception in transform\n";
    return false;
  }
}

// Transform a call instruction with a constant expression callee into a direct
// function call. Handles type casting for arguments and return values as
// needed. Returns true if transformation was successful and appends newly
// created instructions whose operands may still hold ConstantExprs to Created.
static bool transformCall(CallInst &CI, const DataLayout &DL,
                          SmallVectorImpl<Instruction *> &Created) {
  auto *CalledOp = CI.getCalledOperand();
  if (!CalledOp || !isa<ConstantExpr>(CalledOp))
    return false;

  try {
    auto *PossibleCallee = CalledOp->stripPointerCastsAndAliases();
    if (!PossibleCallee || !isa<Function>(PossibleCallee))
      return false;

    auto *FuncTy = dyn_cast<FunctionType>(
        PossibleCallee->getType()->getPointerElementType());
    if (!FuncTy || FuncTy->getNumParams() != CI.arg_size())
      return false;

    SmallVector<Value *, 8> Args;
    Args.reserve(CI.arg_size());
    SmallVector<Instruction *, 4> ArgCasts;

    for (unsigned K = 0, E = CI.arg_size(); K < E; ++K) {
      auto *ArgK = CI.getArgOperand(K);
      if (!ArgK)
        return false;

      Type *ArgTy = ArgK->getType();
      Type *ParamTy = FuncTy->getParamType(K);
      if (!ArgTy || !ParamTy)
        return false;

      if (ArgTy == ParamTy) {
        Args.push_back(ArgK);
      } else {
        if (!ArgTy->isSized() || !ParamTy->isSized()) {
          for (Instruction *CastI : ArgCasts)
            CastI->eraseFromParent();
          return false;
        }

        const uint64_t ArgBits = DL.getTypeSizeInBits(ArgTy).getFixedValue();
        const uint64_t ParamBits =
            DL.getTypeSizeInBits(ParamTy).getFixedValue();
        Value *CastVal = nullptr;
        if (ArgBits == ParamBits) {
          CastVal = BitCastInst::CreateBitOrPointerCast(ArgK, ParamTy, "", &CI);
        } else if (ArgBits > ParamBits) {
          CastVal = TruncInst::CreateTruncOrBitCast(ArgK, ParamTy, "", &CI);
        } else {
          CastVal = ZExtInst::CreateZExtOrBitCast(ArgK, ParamTy, "", &CI);
        }
        if (auto *CastI = dyn_cast<Instruction>(CastVal))
          ArgCasts.push_back(CastI);
        Args.push_back(CastVal);
      }
    }

    auto *NewCI = CallInst::Create(FuncTy, PossibleCallee, Args, "", &CI);
    NewCI->setDebugLoc(CI.getDebugLoc());

    auto *OriginalRetTy = CI.getType();
    auto *NewRetTy = NewCI->getType();
    if (OriginalRetTy == NewRetTy) {
      CI.replaceAllUsesWith(NewCI);
    } else if (CI.use_empty()) {
      // void return or unused call result; nothing to replace.
    } else if (!OriginalRetTy->isSized() || !NewRetTy->isSized()) {
      NewCI->eraseFromParent();
      for (Instruction *CastI : ArgCasts)
        CastI->eraseFromParent();
      return false;
    } else {
      const uint64_t OrigBits =
          DL.getTypeSizeInBits(OriginalRetTy).getFixedValue();
      const uint64_t NewBits = DL.getTypeSizeInBits(NewRetTy).getFixedValue();
      if (OrigBits == NewBits) {
        auto *BCI =
            BitCastInst::CreateBitOrPointerCast(NewCI, OriginalRetTy, "", &CI);
        CI.replaceAllUsesWith(BCI);
      } else {
        LLVMContext &Ctx = CI.getContext();
        Value *Int =
            NewRetTy->isIntegerTy()
                ? static_cast<Value *>(NewCI)
                : CastInst::CreateBitOrPointerCast(
                      NewCI, IntegerType::get(Ctx, NewBits), "", &CI);
        Value *Ext =
            (OrigBits > NewBits)
                ? CastInst::CreateSExtOrBitCast(
                      Int, IntegerType::get(Ctx, OrigBits), "", &CI)
                : CastInst::CreateTruncOrBitCast(
                      Int, IntegerType::get(Ctx, OrigBits), "", &CI);
        Value *Final =
            CastInst::CreateBitOrPointerCast(Ext, OriginalRetTy, "", &CI);
        CI.replaceAllUsesWith(Final);
      }
    }

    Created.append(ArgCasts.begin(), ArgCasts.end());
    Created.push_back(NewCI);
    return true;
  } catch (const std::exception &e) {
    errs() << "WARNING: Exception in transformCall: " << e.what() << "\n";
    return false;
  } catch (...) {
    errs() << "WARNING: Unknown exception in transformCall\n";
    return false;
  }
}

// New Pass Manager entry point. Single pass over defined functions:
// 1. Transform call instructions with constant expression callees
// 2. Transform constant expression operands of each instruction (and any newly
//    created call / argument-cast instructions).
PreservedAnalyses LowerConstantExprPass::run(Module &M,
                                             ModuleAnalysisManager &) {
  try {
    bool Changed = false;
    const DataLayout &DL = M.getDataLayout();
    SmallVector<Instruction *, 8> Created;

    for (auto &F : M) {
      if (F.isDeclaration())
        continue;
      bool FuncChanged = false;
      for (auto &B : F) {
        for (auto InstIt = B.begin(), InstEnd = B.end(); InstIt != InstEnd;) {
          Instruction &Inst = *InstIt++;
          if (auto *CI = dyn_cast<CallInst>(&Inst)) {
            if (!CI->getCalledFunction()) {
              Created.clear();
              if (transformCall(*CI, DL, Created)) {
                FuncChanged = true;
                Inst.eraseFromParent();
                for (Instruction *NewInst : Created)
                  transform(*NewInst);
                continue;
              }
            }
          }
          if (transform(Inst))
            FuncChanged = true;
        }
      }
      if (FuncChanged) {
        Changed = true;
        if (verifyFunction(F, &errs())) {
          report_fatal_error(
              "LowerConstantExpr produced invalid IR; aborting optimization "
              "pipeline");
        }
      }
    }

    if (!Changed)
      return PreservedAnalyses::all();
    return PreservedAnalyses::allInSet<CFGAnalyses>();
  } catch (const std::exception &e) {
    errs() << "WARNING: Exception in LowerConstantExprPass::run: " << e.what()
           << "\n";
    errs() << "Continuing with analysis, but results may be incomplete.\n";
    return PreservedAnalyses::all();
  } catch (...) {
    errs() << "WARNING: Unknown exception in LowerConstantExprPass::run\n";
    errs() << "Continuing with analysis, but results may be incomplete.\n";
    return PreservedAnalyses::all();
  }
}
