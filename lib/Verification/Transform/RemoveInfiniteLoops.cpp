#include "Verification/Transform/RemoveInfiniteLoops.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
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

bool blockHasSideEffectOrReturn(const BasicBlock *BB) {
  for (const Instruction &I : *BB) {
    if (I.mayWriteToMemory() || isa<CallInst>(&I) || isa<ReturnInst>(&I))
      return true;
  }
  return false;
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

llvm::PreservedAnalyses RemoveInfiniteLoopsPass::run(
    Function &F, FunctionAnalysisManager &) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  // Memoized O(B + |I|) classification along unique-successor chains:
  //   0 = unvisited, 1 = on current path, 2 = not pure infinite loop, 3 = loop
  DenseMap<BasicBlock *, uint8_t> State;
  State.reserve(F.size());
  SmallVector<BasicBlock *, 16> Path;
  SmallVector<BasicBlock *, 16> to_process;

  for (BasicBlock &block : F) {
    auto It = State.find(&block);
    uint8_t St = (It != State.end()) ? It->second : 0;
    if (St == 0) {
      Path.clear();
      BasicBlock *cur = &block;
      uint8_t result = 2;
      while (true) {
        auto CurIt = State.find(cur);
        if (CurIt != State.end()) {
          // If cur is on the current path (1), we hit a pure cycle (3).
          // Otherwise inherit its already-memoized result (2 or 3).
          result = (CurIt->second == 1) ? 3 : CurIt->second;
          break;
        }
        State[cur] = 1;
        Path.push_back(cur);

        BasicBlock *next = cur->getUniqueSuccessor();
        if (!next || blockHasSideEffectOrReturn(cur)) {
          result = 2;
          break;
        }
        cur = next;
      }
      for (BasicBlock *BB : Path)
        State[BB] = result;
      St = result;
    }

    if (St == 3)
      to_process.push_back(&block);
  }

  if (to_process.empty())
    return PreservedAnalyses::all();

  Module *M = F.getParent();
  LLVMContext &Ctx = M->getContext();
  Type *argTy = Type::getInt32Ty(Ctx);
  auto C =
      M->getOrInsertFunction("__VERIFIER_assume", Type::getVoidTy(Ctx), argTy);
  auto *extF = cast<Function>(C.getCallee()->stripPointerCasts());

  Value *zeroArg = ConstantInt::get(argTy, 0);

  for (BasicBlock *block : to_process) {
    Instruction *T = block->getTerminator();
    auto *ext = CallInst::Create(extF, {zeroArg});
    CloneMetadata(&*(block->begin()), ext);
    ext->insertBefore(T);

    // Replace the jump with unreachable,
    // since the assume(0) will terminate the computation
    new UnreachableInst(Ctx, T);
    T->eraseFromParent();
  }

  errs() << "Removed infinite loop in " << F.getName() << "\n";
  return PreservedAnalyses::none();
}

} // namespace transform
} // namespace verification
} // namespace lotus

namespace lotus {
namespace verification {
namespace transform {

RemoveInfiniteLoopsPass createRemoveInfiniteLoopsPass() {
  return RemoveInfiniteLoopsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus
