#include "Analysis/CFG/CFGReachability.h"

#include <mutex>

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>

using namespace llvm;

CFGReachability::CFGReachability(Function &F) : ReachableRows(F.size()) {
  const size_t NumBlocks = F.size();
  ID2BB.reserve(NumBlocks);
  BB2ID.reserve(NumBlocks);
  unsigned Idx = 0;
  for (auto &B : F) {
    ID2BB.push_back(&B);
    BB2ID[&B] = Idx;
    ++Idx;
  }
}

// Returns true if there is a path from From to To in the CFG.
bool CFGReachability::reachable(BasicBlock *From, BasicBlock *To) {
  assert(From && To);
  auto FromIt = BB2ID.find(From);
  auto ToIt = BB2ID.find(To);
  assert(FromIt != BB2ID.end() &&
         "CFGReachability: 'From' block not found — object may be stale");
  assert(ToIt != BB2ID.end() &&
         "CFGReachability: 'To' block not found — object may be stale");

  if (From == To)
    return true;

  const unsigned SrcBlockID = FromIt->second;
  const unsigned DstBlockID = ToIt->second;

  {
    std::shared_lock<std::shared_mutex> lock(CacheMutex);
    const auto &Row = ReachableRows[DstBlockID];
    if (Row)
      return (*Row)[SrcBlockID];
  }

  std::unique_lock<std::shared_mutex> lock(CacheMutex);
  auto &Row = ReachableRows[DstBlockID];
  if (!Row) {
    Row.emplace(static_cast<unsigned>(ID2BB.size()), false);
    analyze(To, DstBlockID); // analyze() must be called with the lock held
  }

  return (*Row)[SrcBlockID];
}

// Returns true if there is a path from instruction From to instruction To.
bool CFGReachability::reachable(Instruction *From, Instruction *To) {
  assert(From && To);
  BasicBlock *FromB = From->getParent();
  BasicBlock *ToB = To->getParent();
  assert(FromB && ToB);
  assert(
      containsBlock(FromB) &&
      "CFGReachability: 'From' instruction is outside the analyzed function");
  assert(containsBlock(ToB) &&
         "CFGReachability: 'To' instruction is outside the analyzed function");

  if (From == To)
    return true;

  if (FromB == ToB) {
    if (From->comesBefore(To))
      return true;

    // To is before From in the block. Reachable only if the block is on a
    // non-empty cycle. Block reachability itself is reflexive, so it cannot be
    // used to answer this question directly.
    return isOnCycle(FromB);
  }

  // Different blocks: delegate to block-level reachability.
  return reachable(FromB, ToB);
}

bool CFGReachability::isOnCycle(BasicBlock *BB) {
  auto It = BB2ID.find(BB);
  assert(It != BB2ID.end());
  const unsigned BBID = It->second;

  {
    std::shared_lock<std::shared_mutex> lock(CacheMutex);
    const auto &Row = ReachableRows[BBID];
    if (Row)
      return (*Row)[BBID];
  }

  std::unique_lock<std::shared_mutex> lock(CacheMutex);
  auto &Row = ReachableRows[BBID];
  if (!Row) {
    Row.emplace(static_cast<unsigned>(ID2BB.size()), false);
    analyze(BB, BBID);
  }
  return (*Row)[BBID];
}

void CFGReachability::analyze(BasicBlock *ToBB, unsigned ToBBID) {
  BitVector VisitedVec(static_cast<unsigned>(ID2BB.size()), false);
  assert(ReachableRows[ToBBID]);
  ReachableVec &ToReachability = *ReachableRows[ToBBID];

  SmallVector<BasicBlock *, 32> Worklist;
  Worklist.push_back(ToBB);
  VisitedVec[ToBBID] = true;

  while (!Worklist.empty()) {
    BasicBlock *BB = Worklist.pop_back_val();
    for (BasicBlock *Pred : predecessors(BB)) {
      const unsigned PredID = BB2ID.lookup(Pred);
      if (PredID == ToBBID) {
        // Non-empty cycle from ToBB back to ToBB; used by isOnCycle().
        // reachable(BB, BB) returns true before reading ReachableRows.
        ToReachability[ToBBID] = true;
        continue;
      }
      if (!VisitedVec[PredID]) {
        VisitedVec[PredID] = true;
        ToReachability[PredID] = true;
        Worklist.push_back(Pred);
      }
    }
  }
}
