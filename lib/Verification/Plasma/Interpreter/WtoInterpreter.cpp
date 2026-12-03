//===-- Verification/Plasma/Interpreter/WtoInterpreter.cpp ------------------===//
//
// Bourdoncle (1993) Weak Topological Ordering builder and explicit template
// instantiations for WtoInterpreter / WtoIcfgInterpreter.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Interpreter/WtoInterpreter.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"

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

template class lotus::plasma::WtoInterpreter<bool>;
template class lotus::plasma::WtoInterpreter<lotus::plasma::SymAbsState>;
template class lotus::plasma::WtoIcfgInterpreter<bool>;
