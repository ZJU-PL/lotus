/**
 * \file ExpandAssume.cpp
 * \brief Implementation of assume expansion pass
 * \author Adapted from pagai for Lotus framework
 */

#include "Transform/ExpandAssume.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"

namespace lotus {

// ============================================================================
// ExpandAssume Implementation
// ============================================================================

llvm::PreservedAnalyses ExpandAssume::run(llvm::Function &function,
                                          llvm::FunctionAnalysisManager &) {
  return processFunction(function) ? llvm::PreservedAnalyses::none()
                                   : llvm::PreservedAnalyses::all();
}

size_t ExpandAssume::getProcessedAssumeCount() const {
  return processedAssumes.size();
}

void ExpandAssume::resetProcessedCount() { processedAssumes.clear(); }

bool ExpandAssume::isAssumeCall(llvm::Instruction *inst) {
  if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(inst)) {
    if (auto *calledFunc = callInst->getCalledFunction()) {
      // Check intrinsic ID first (O(1) integer compare) before string compare.
      if (calledFunc->getIntrinsicID() == llvm::Intrinsic::assume ||
          calledFunc->getName() == "llvm.assume") {
        return true;
      }
    }
  }
  return false;
}

llvm::Value *ExpandAssume::getAssumeCondition(llvm::CallInst *assumeCall) {
  // The first argument to assume is the condition
  if (assumeCall->arg_size() > 0) {
    return assumeCall->getArgOperand(0);
  }
  return nullptr;
}

llvm::Instruction *
ExpandAssume::createConditionalBranch(llvm::Value *condition,
                                      llvm::BasicBlock *originalBlock,
                                      llvm::Instruction *insertBefore) {
  llvm::LLVMContext &context = originalBlock->getContext();

  // Create the true and false basic blocks
  llvm::BasicBlock *trueBlock = llvm::BasicBlock::Create(
      context, "assume.true", originalBlock->getParent());
  llvm::BasicBlock *falseBlock = llvm::BasicBlock::Create(
      context, "assume.false", originalBlock->getParent());

  // Create the conditional branch
  llvm::IRBuilder<> builder(insertBefore);
  llvm::BranchInst *branch =
      builder.CreateCondBr(condition, trueBlock, falseBlock);

  // Move instructions after the assume call to the true block in O(1) via
  // intrusive list splice (preserving order and avoiding iterator invalidation).
  auto afterInsert = std::next(insertBefore->getIterator());
  if (afterInsert != originalBlock->end()) {
    trueBlock->getInstList().splice(trueBlock->end(),
                                    originalBlock->getInstList(), afterInsert,
                                    originalBlock->end());
  }

  // Add terminator to true block if none was spliced from originalBlock
  if (!trueBlock->getTerminator()) {
    llvm::IRBuilder<> trueBuilder(trueBlock);
    trueBuilder.CreateBr(falseBlock);
  }

  // Mark false block as unreachable
  llvm::IRBuilder<> falseBuilder(falseBlock);
  falseBuilder.CreateUnreachable();

  return branch;
}

llvm::Instruction *ExpandAssume::splitBlockAndInsertIfThen(
    llvm::Value *condition, llvm::Instruction *splitBefore, bool unreachable) {
  llvm::BasicBlock *originalBlock = splitBefore->getParent();
  llvm::Function *function = originalBlock->getParent();

  // Create the new basic blocks
  llvm::BasicBlock *thenBlock = llvm::BasicBlock::Create(
      originalBlock->getContext(), "assume.then", function);
  llvm::BasicBlock *elseBlock = llvm::BasicBlock::Create(
      originalBlock->getContext(), "assume.else", function);

  // Split the block at the insertion point
  llvm::BasicBlock *tailBlock =
      originalBlock->splitBasicBlock(splitBefore, "assume.tail");

  // Update the terminator of the original block to branch conditionally
  llvm::Instruction *originalTerminator = originalBlock->getTerminator();
  llvm::IRBuilder<> builder(originalTerminator);

  if (unreachable) {
    // If unreachable is true, make the else block unreachable
    builder.CreateCondBr(condition, thenBlock, elseBlock);

    // Add terminator to then block
    llvm::IRBuilder<> thenBuilder(thenBlock);
    thenBuilder.CreateBr(tailBlock);

    // Mark else block as unreachable
    llvm::IRBuilder<> elseBuilder(elseBlock);
    elseBuilder.CreateUnreachable();
  } else {
    // Normal case: both branches continue to tail
    builder.CreateCondBr(condition, thenBlock, elseBlock);

    // Add terminators to both blocks
    llvm::IRBuilder<> thenBuilder(thenBlock);
    thenBuilder.CreateBr(tailBlock);

    llvm::IRBuilder<> elseBuilder(elseBlock);
    elseBuilder.CreateBr(tailBlock);
  }

  return originalTerminator;
}

bool ExpandAssume::processFunction(llvm::Function &function) {
  if (function.isDeclaration())
    return false;

  // Fast O(1) module-level exit when no llvm.assume exists or has no uses.
  if (llvm::Module *M = function.getParent()) {
    llvm::Function *assumeFn = M->getFunction("llvm.assume");
    if (!assumeFn || assumeFn->use_empty())
      return false;
  }

  bool modified = false;
  llvm::SmallVector<llvm::CallInst *, 8> assumesToProcess;

  // First pass: collect all assume calls
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      if (isAssumeCall(&inst)) {
        assumesToProcess.push_back(llvm::cast<llvm::CallInst>(&inst));
      }
    }
  }

  if (assumesToProcess.empty())
    return false;

  // Second pass: process each assume call in reverse order to avoid quadratic
  // instruction moves when multiple assumes appear in one block.
  for (auto it = assumesToProcess.rbegin(), end = assumesToProcess.rend();
       it != end; ++it) {
    if (processAssumeCall(*it)) {
      modified = true;
    }
  }

  return modified;
}

bool ExpandAssume::processAssumeCall(llvm::CallInst *assumeCall) {
  // Check if we've already processed this assume call
  if (processedAssumes.count(assumeCall)) {
    return false;
  }

  // Get the condition from the assume call
  llvm::Value *condition = getAssumeCondition(assumeCall);
  if (!condition) {
    return false;
  }

  // Create conditional branch based on the assume condition
  (void)createConditionalBranch(condition, assumeCall->getParent(), assumeCall);

  // Remove the original assume call
  assumeCall->eraseFromParent();

  // Mark this assume as processed
  processedAssumes.insert(assumeCall);

  return true;
}

} // namespace lotus
