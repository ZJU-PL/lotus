#include "Verification/Transform/Unrolling.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include <utility>
#include <vector>

using namespace llvm;

static cl::opt<unsigned> UnrollCount("lotus-loop-unroll-count",
                                     cl::desc("The number of loop unrollings"),
                                     cl::value_desc("N"), cl::init(1));

static cl::opt<bool>
    TerminateLoop("lotus-loop-unroll-terminate",
                  cl::desc("Terminate the paths that exceed the "
                           "unrolling count."));

namespace {

bool CloneMetadata(const Instruction *src, Instruction *dst) {
  if (!src || !dst || !src->hasMetadata())
    return false;
  dst->copyMetadata(*src);
  return true;
}

static BasicBlock *createTerminatingBlock(Function *F, Instruction *I) {
  auto *M = F->getParent();
  LLVMContext &Ctx = M->getContext();
  BasicBlock *block = BasicBlock::Create(Ctx, "loop_term", F);

  auto assume = M->getOrInsertFunction(
      "__VERIFIER_assume",
      FunctionType::get(Type::getVoidTy(Ctx), {Type::getInt32Ty(Ctx)}, false));
  // The contents of the block is:
  //  __VERIFIER_assume(0)
  //  unreachable
  auto *CI = CallInst::Create(
      assume, {ConstantInt::get(Type::getInt32Ty(Ctx), 0)}, "", block);
  new UnreachableInst(Ctx, block);

  // Copy metadata from I if available (without printing *CI via
  // ModuleSlotTracker, which is O(|F|)).
  CloneMetadata(I, CI);

  return block;
}

// Redirect cloned block successors using O(1) DenseMap lookups.
// Note: CloneBasicBlock already clones all instruction metadata via
// Instruction::clone(), so no redundant metadata copy is needed here.
static void redirectEdges(const BasicBlock *origB, BasicBlock *newB,
                          const DenseMap<BasicBlock *, BasicBlock *> &BlocksMap) {
  const auto *origTI = origB->getTerminator();
  auto *newTI = newB->getTerminator();

  for (unsigned i = 0, e = origTI->getNumSuccessors(); i < e; ++i) {
    auto it = BlocksMap.find(origTI->getSuccessor(i));
    if (it != BlocksMap.end()) {
      assert(it->second != nullptr);
      newTI->setSuccessor(i, it->second);
    }
  }
}

// Redirect value uses inside a cloned basic block using a single VMap lookup
// per operand.
static void redirectValues(BasicBlock *newB, const ValueToValueMapTy &VMap) {
  for (auto &I : *newB) {
    if (isa<PHINode>(&I)) {
      llvm::errs() << "PHI nodes are not supported yet\n";
      abort();
    }
    for (unsigned i = 0, e = I.getNumOperands(); i < e; ++i) {
      auto it = VMap.find(I.getOperand(i));
      if (it != VMap.end() && it->second) {
        I.setOperand(i, it->second);
      }
    }
  }
}

static void cloneLoopBody(
    Function *F, ArrayRef<BasicBlock *> Blocks,
    ArrayRef<std::pair<size_t, unsigned>> Backedges,
    SmallVectorImpl<BasicBlock *> &NewBlocks,
    DenseMap<BasicBlock *, BasicBlock *> &BlocksMap,
    ValueToValueMapTy &VMap) {
  VMap.clear();
  BlocksMap.clear();
  NewBlocks.clear();
  NewBlocks.reserve(Blocks.size());

  for (BasicBlock *Block : Blocks) {
    BasicBlock *Cloned = CloneBasicBlock(Block, VMap, "", F);
    NewBlocks.push_back(Cloned);
    BlocksMap.try_emplace(Block, Cloned);
  }

  for (size_t i = 0, e = Blocks.size(); i < e; ++i) {
    redirectEdges(Blocks[i], NewBlocks[i], BlocksMap);
    redirectValues(NewBlocks[i], VMap);
  }

  // Reconnect backedges from the old loop body to the header of the new body
  // in O(|Backedges|) using precomputed indices.
  BasicBlock *NewHeader = NewBlocks[0];
  for (const auto &BE : Backedges) {
    Blocks[BE.first]->getTerminator()->setSuccessor(BE.second, NewHeader);
  }
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

char UnrollingPass::ID = 0;

bool UnrollingPass::runOnLoop(Loop *L, LPPassManager & /*LPM*/) {
  if (UnrollCount <= 1)
    return false;

  auto *F = (*L->block_begin())->getParent();
  const auto &Blocks = L->getBlocks();

  SmallVector<BasicBlock *, 16> LastBlocks(Blocks.begin(), Blocks.end());
  // The code relies on the fact that the header is the first basic block.
  if (LastBlocks.empty() || LastBlocks[0] != L->getHeader())
    abort();

  // Precompute all (blockIdx, succIdx) edges jumping back to the loop header
  // once instead of scanning every block/successor on every unroll iteration.
  SmallVector<std::pair<size_t, unsigned>, 8> Backedges;
  BasicBlock *Header = LastBlocks[0];
  for (size_t i = 0, e = LastBlocks.size(); i < e; ++i) {
    Instruction *TI = LastBlocks[i]->getTerminator();
    for (unsigned s = 0, se = TI->getNumSuccessors(); s < se; ++s) {
      if (TI->getSuccessor(s) == Header)
        Backedges.emplace_back(i, s);
    }
  }

  SmallVector<BasicBlock *, 16> NextBlocks;
  DenseMap<BasicBlock *, BasicBlock *> BlocksMap;
  BlocksMap.reserve(LastBlocks.size());
  ValueToValueMapTy VMap;

  for (unsigned n = 1; n < UnrollCount; ++n) {
    cloneLoopBody(F, LastBlocks, Backedges, NextBlocks, BlocksMap, VMap);
    LastBlocks.swap(NextBlocks);
  }

  // Replace the next iterations with assume(false) if desired.
  if (TerminateLoop) {
    auto *termB = createTerminatingBlock(F, LastBlocks[0]->getTerminator());
    for (const auto &BE : Backedges) {
      LastBlocks[BE.first]->getTerminator()->setSuccessor(BE.second, termB);
    }
  }

  return true;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static RegisterPass<lotus::verification::transform::UnrollingPass>
    X("lotus-loop-unroll", "Unroll loops in the program", false, false);

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createUnrollingPass() { return new UnrollingPass(); }

} // namespace transform
} // namespace verification
} // namespace lotus
