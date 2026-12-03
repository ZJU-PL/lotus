//===-- Verification/Plasma/Interpreter/WtoInterpreter.cpp ------------------===//
//
// Bourdoncle (1993) Weak Topological Ordering builder and explicit template
// instantiations for WtoInterpreter / WtoIcfgInterpreter.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Engine/WtoInterpreter.h"
#include "Verification/Plasma/Domain/Core/ReachabilityDomain.h"
#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/IcfgInterpreter.h"
#include "Verification/Plasma/Engine/LoiStorage.h"
#include "Verification/Plasma/Engine/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/Engine/Worklist.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDagNode.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/IntrinsicInst.h"

#include <algorithm>
#include <limits>
#include <unordered_map>
#include <vector>

using namespace lotus::plasma;

namespace {

constexpr unsigned kSettledDfn = std::numeric_limits<unsigned>::max();

struct DfsFrame {
  const llvm::BasicBlock *bb = nullptr;
  llvm::SmallVector<const llvm::BasicBlock *, 4> succs;
  std::size_t nextSuccIdx = 0;
  unsigned headDfn = 0;
  bool loop = false;
  std::vector<WtoElement> *targetList = nullptr;
};

struct WtoBuilder {
  std::unordered_map<const llvm::BasicBlock *, unsigned> dfn;
  std::unordered_set<const llvm::BasicBlock *> reachable;
  std::vector<const llvm::BasicBlock *> tarjanStack;
  unsigned nextDfn = 0;

  static llvm::SmallVector<const llvm::BasicBlock *, 4>
  uniqueSuccessors(const llvm::BasicBlock *bb) {
    llvm::SmallVector<const llvm::BasicBlock *, 4> out;
    llvm::SmallPtrSet<const llvm::BasicBlock *, 4> seen;
    for (const llvm::BasicBlock *succ : llvm::successors(bb)) {
      if (seen.insert(succ).second)
        out.push_back(succ);
    }
    return out;
  }

  /// Iterative Bourdoncle DFS visit. Recursion occurs ONLY at finished SCC
  /// heads (depth <= loop nesting depth), never along long linear paths.
  void visitFrom(const llvm::BasicBlock *root,
                 std::vector<WtoElement> &rootPartition) {
    std::vector<DfsFrame> callStack;

    auto pushVertex = [&](const llvm::BasicBlock *u,
                          std::vector<WtoElement> *targetList) {
      reachable.insert(u);
      const unsigned d = ++nextDfn;
      dfn[u] = d;
      tarjanStack.push_back(u);
      callStack.push_back(
          DfsFrame{u, uniqueSuccessors(u), 0, d, false, targetList});
    };

    pushVertex(root, &rootPartition);

    while (!callStack.empty()) {
      DfsFrame &top = callStack.back();
      const llvm::BasicBlock *u = top.bb;

      if (top.nextSuccIdx < top.succs.size()) {
        const llvm::BasicBlock *succ = top.succs[top.nextSuccIdx++];
        const unsigned sd = dfn[succ];
        if (sd == 0) {
          pushVertex(succ, top.targetList);
          continue;
        }
        if (sd <= top.headDfn) {
          top.headDfn = sd;
          top.loop = true;
        }
        continue;
      }

      // All successors processed for `u`.
      const unsigned myDfn = dfn[u];
      const unsigned myHead = top.headDfn;
      const bool myLoop = top.loop;
      auto succsCopy = std::move(top.succs);
      std::vector<WtoElement> *myList = top.targetList;
      callStack.pop_back();

      unsigned retMin = myHead;
      if (myHead == myDfn) {
        dfn[u] = kSettledDfn;
        retMin = myDfn;

        std::vector<const llvm::BasicBlock *> compNodes;
        while (!tarjanStack.empty()) {
          const llvm::BasicBlock *w = tarjanStack.back();
          tarjanStack.pop_back();
          if (w == u)
            break;
          compNodes.push_back(w);
        }

        if (myLoop) {
          WtoElement cyc;
          cyc.isCycle = true;
          cyc.head = u;
          cyc.members.insert(u);
          for (const llvm::BasicBlock *w : compNodes) {
            dfn[w] = 0;
            cyc.members.insert(w);
          }
          for (const llvm::BasicBlock *succ : succsCopy) {
            if (dfn[succ] == 0) {
              visitFrom(succ, cyc.body);
            }
          }
          std::reverse(cyc.body.begin(), cyc.body.end());
          myList->push_back(std::move(cyc));
        } else {
          WtoElement vert;
          vert.isCycle = false;
          vert.head = u;
          myList->push_back(std::move(vert));
        }
      }

      if (!callStack.empty()) {
        DfsFrame &parent = callStack.back();
        if (retMin <= parent.headDfn) {
          parent.headDfn = retMin;
          parent.loop = true;
        }
      }
    }
  }
};

} // namespace

BourdoncleWto BourdoncleWto::build(const llvm::Function &F) {
  BourdoncleWto res;
  if (F.isDeclaration() || F.empty())
    return res;

  WtoBuilder builder;
  builder.visitFrom(&F.getEntryBlock(), res.elements);
  std::reverse(res.elements.begin(), res.elements.end());
  res.reachable = std::move(builder.reachable);
  return res;
}

FunctionSsaLiveness FunctionSsaLiveness::compute(const llvm::Function &F) {
  FunctionSsaLiveness res;
  if (F.isDeclaration() || F.empty())
    return res;

  // Iterative post-order traversal from entry over reachable blocks.
  std::vector<const llvm::BasicBlock *> postOrder;
  llvm::DenseMap<const llvm::BasicBlock *, unsigned> blockIdx;
  {
    struct PoFrame {
      const llvm::BasicBlock *bb = nullptr;
      llvm::SmallVector<const llvm::BasicBlock *, 4> succs;
      std::size_t nextSucc = 0;
    };
    llvm::SmallPtrSet<const llvm::BasicBlock *, 32> visited;
    std::vector<PoFrame> stack;
    auto pushBlock = [&](const llvm::BasicBlock *bb) {
      if (!bb || !visited.insert(bb).second)
        return;
      PoFrame f;
      f.bb = bb;
      llvm::SmallPtrSet<const llvm::BasicBlock *, 4> seenSucc;
      for (const llvm::BasicBlock *s : llvm::successors(bb)) {
        if (s && seenSucc.insert(s).second)
          f.succs.push_back(s);
      }
      stack.push_back(std::move(f));
    };
    pushBlock(&F.getEntryBlock());
    while (!stack.empty()) {
      PoFrame &top = stack.back();
      if (top.nextSucc < top.succs.size()) {
        const llvm::BasicBlock *s = top.succs[top.nextSucc++];
        pushBlock(s);
      } else {
        blockIdx.try_emplace(top.bb, static_cast<unsigned>(postOrder.size()));
        postOrder.push_back(top.bb);
        stack.pop_back();
      }
    }
  }

  constexpr unsigned kMaxSsaLivenessVars = 8192;
  std::vector<const llvm::Value *> idToVal;
  llvm::DenseMap<const llvm::Value *, unsigned> valToId;
  for (const llvm::BasicBlock *bb : postOrder) {
    for (const llvm::Instruction &I : *bb) {
      if (llvm::isa<llvm::AllocaInst>(&I))
        continue;
      llvm::Type *ty = I.getType();
      if (!ty || (!ty->isIntegerTy() && !ty->isPointerTy()))
        continue;
      if (idToVal.size() >= kMaxSsaLivenessVars)
        return res;
      valToId.try_emplace(&I, static_cast<unsigned>(idToVal.size()));
      idToVal.push_back(&I);
    }
  }

  const unsigned numVars = static_cast<unsigned>(idToVal.size());
  const unsigned numBlocks = static_cast<unsigned>(postOrder.size());
  if (numVars == 0 || numBlocks == 0)
    return res;

  std::vector<llvm::BitVector> phiDefs(numBlocks, llvm::BitVector(numVars));
  std::vector<llvm::BitVector> bodyDefs(numBlocks, llvm::BitVector(numVars));
  std::vector<llvm::BitVector> bodyUses(numBlocks, llvm::BitVector(numVars));
  std::vector<llvm::SmallVector<unsigned, 4>> succIds(numBlocks);

  for (unsigned bIdx = 0; bIdx < numBlocks; ++bIdx) {
    const llvm::BasicBlock *bb = postOrder[bIdx];
    llvm::SmallPtrSet<const llvm::BasicBlock *, 4> seenSucc;
    for (const llvm::BasicBlock *s : llvm::successors(bb)) {
      if (s && seenSucc.insert(s).second) {
        auto sIt = blockIdx.find(s);
        if (sIt != blockIdx.end())
          succIds[bIdx].push_back(sIt->second);
      }
    }
    for (const llvm::Instruction &I : *bb) {
      if (llvm::isa<llvm::PHINode>(&I)) {
        auto it = valToId.find(&I);
        if (it != valToId.end())
          phiDefs[bIdx].set(it->second);
        continue;
      }
      if (auto it = valToId.find(&I); it != valToId.end())
        bodyDefs[bIdx].set(it->second);
      if (llvm::isa<llvm::DbgInfoIntrinsic>(&I))
        continue;
      for (const llvm::Use &op : I.operands()) {
        if (auto opIt = valToId.find(op.get()); opIt != valToId.end())
          bodyUses[bIdx].set(opIt->second);
      }
    }
  }

  std::unordered_map<EdgeKey, llvm::BitVector, EdgeKeyHash> phiEdgeUses;
  for (unsigned bIdx = 0; bIdx < numBlocks; ++bIdx) {
    const llvm::BasicBlock *bb = postOrder[bIdx];
    for (unsigned sIdx : succIds[bIdx]) {
      const llvm::BasicBlock *succ = postOrder[sIdx];
      llvm::BitVector edgeUses(numVars);
      bool any = false;
      for (const llvm::PHINode &pn : succ->phis()) {
        const int incIdx = pn.getBasicBlockIndex(bb);
        if (incIdx < 0)
          continue;
        const llvm::Value *inc =
            pn.getIncomingValue(static_cast<unsigned>(incIdx));
        if (auto it = valToId.find(inc); it != valToId.end()) {
          edgeUses.set(it->second);
          any = true;
        }
      }
      if (any)
        phiEdgeUses.emplace(EdgeKey{bb, succ}, std::move(edgeUses));
    }
  }

  std::vector<llvm::BitVector> liveIn(numBlocks, llvm::BitVector(numVars));
  llvm::BitVector liveOut(numVars);
  llvm::BitVector tmp(numVars);
  llvm::BitVector nextIn(numVars);
  bool changed = true;
  while (changed) {
    changed = false;
    for (unsigned bIdx = 0; bIdx < numBlocks; ++bIdx) {
      const llvm::BasicBlock *bb = postOrder[bIdx];
      liveOut.reset();
      for (unsigned sIdx : succIds[bIdx]) {
        const llvm::BasicBlock *succ = postOrder[sIdx];
        tmp = liveIn[sIdx];
        tmp.reset(phiDefs[sIdx]);
        auto euIt = phiEdgeUses.find(EdgeKey{bb, succ});
        if (euIt != phiEdgeUses.end())
          tmp |= euIt->second;
        liveOut |= tmp;
      }
      nextIn = bodyUses[bIdx];
      nextIn |= liveOut;
      nextIn.reset(bodyDefs[bIdx]);
      if (nextIn != liveIn[bIdx]) {
        liveIn[bIdx] = nextIn;
        changed = true;
      }
    }
  }

  llvm::BitVector available(numVars);
  llvm::BitVector deadMask(numVars);
  for (unsigned bIdx = 0; bIdx < numBlocks; ++bIdx) {
    const llvm::BasicBlock *bb = postOrder[bIdx];
    available = liveIn[bIdx];
    available |= bodyDefs[bIdx];
    for (unsigned sIdx : succIds[bIdx]) {
      const llvm::BasicBlock *succ = postOrder[sIdx];
      deadMask = available;
      deadMask |= phiDefs[sIdx];
      deadMask.reset(liveIn[sIdx]);
      if (!deadMask.any())
        continue;
      std::vector<const llvm::Value *> deadVars;
      for (int bit = deadMask.find_first(); bit >= 0;
           bit = deadMask.find_next(bit)) {
        deadVars.push_back(idToVal[static_cast<std::size_t>(bit)]);
      }
      if (!deadVars.empty())
        res.deadOnEdge.emplace(EdgeKey{bb, succ}, std::move(deadVars));
    }
  }

  return res;
}

template class lotus::plasma::NeverFluid<bool>;
template class lotus::plasma::NeverFluid<lotus::plasma::SymAbsState>;
template class lotus::plasma::MapBasedStorage<const llvm::BasicBlock *, bool>;
template class lotus::plasma::MapBasedStorage<const llvm::BasicBlock *,
                                            lotus::plasma::SymAbsState>;
template class lotus::plasma::PriorityWorklist<
    lotus::plasma::RegexDagNode<lotus::plasma::Transition> *, bool>;
template class lotus::plasma::PriorityWorklist<
    lotus::plasma::RegexDagNode<lotus::plasma::Transition> *,
    lotus::plasma::SymAbsState>;
template class lotus::plasma::PriorityWorklist<const llvm::Function *, bool>;
template class lotus::plasma::FixpointLoopSummarizer<lotus::plasma::Transition,
                                                   bool>;
template class lotus::plasma::FixpointLoopSummarizer<lotus::plasma::Transition,
                                                   lotus::plasma::SymAbsState>;
template class lotus::plasma::DagInterpreter<lotus::plasma::Transition, bool>;
template class lotus::plasma::DagInterpreter<lotus::plasma::Transition,
                                           lotus::plasma::SymAbsState>;
template class lotus::plasma::IcfgInterpreter<bool>;
template class lotus::plasma::WtoInterpreter<bool>;
template class lotus::plasma::WtoInterpreter<lotus::plasma::SymAbsState>;
template class lotus::plasma::WtoIcfgInterpreter<bool>;
