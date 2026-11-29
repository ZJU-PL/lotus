//===-- Verification/Sifa/CallGraph.cpp
//------------------------------------===//
//
// Call graph for interprocedural Sifa (Ultimate Library-Sifa port).
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/CallGraph.h"

#include "Verification/Sifa/HeapRegionOracle.h"

#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include <algorithm>
#include <deque>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

using namespace lotus::sifa;

namespace {

const llvm::StringRef kDefaultErrorNames[] = {
    "__VERIFIER_error", "__VERIFIER_abort", "abort",          "__assert_fail",
    "llvm.trap",        "llvm.debugtrap",   "__builtin_trap",
};

bool isErrorName(llvm::StringRef calleeName,
                 llvm::ArrayRef<llvm::StringRef> names) {
  if (names.empty()) {
    for (llvm::StringRef n : kDefaultErrorNames)
      if (n == calleeName)
        return true;
    return false;
  }
  for (llvm::StringRef n : names)
    if (n == calleeName)
      return true;
  return false;
}

bool isNoReturnCall(const llvm::CallBase &call) {
  if (call.hasFnAttr(llvm::Attribute::NoReturn)) {
    return true;
  }
  const llvm::Function *callee = call.getCalledFunction();
  return callee && callee->hasFnAttribute(llvm::Attribute::NoReturn);
}

bool isErrorLocation(const llvm::BasicBlock &BB,
                     llvm::ArrayRef<llvm::StringRef> errorNames) {
  bool endsInUnreachable = llvm::isa<llvm::UnreachableInst>(BB.getTerminator());
  for (const llvm::Instruction &I : BB) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&I);
    if (!call) {
      continue;
    }

    if (const llvm::Function *callee = call->getCalledFunction()) {
      if (isErrorName(callee->getName(), errorNames)) {
        return true;
      }
    }

    if (endsInUnreachable && isNoReturnCall(*call)) {
      return true;
    }
  }
  return false;
}

std::vector<CallGraph::LOI>
gatherErrorLocationsImpl(const llvm::Module &M,
                         llvm::ArrayRef<llvm::StringRef> errorNames) {
  std::vector<CallGraph::LOI> lois;
  for (const llvm::Function &F : M) {
    if (F.isDeclaration())
      continue;
    for (const llvm::BasicBlock &BB : F) {
      if (isErrorLocation(BB, errorNames)) {
        lois.push_back({&F, &BB});
      }
    }
  }
  return lois;
}

} // namespace

std::vector<CallGraph::LOI> CallGraph::gatherErrorLocations(
    const llvm::Module &M, llvm::ArrayRef<llvm::StringRef> errorFunctionNames) {
  return gatherErrorLocationsImpl(M, errorFunctionNames);
}

namespace {

void buildCalls(
    const llvm::Module &M,
    std::unordered_map<const llvm::Function *,
                       std::unordered_set<const llvm::Function *>> &mCalls,
    std::unordered_map<const llvm::Function *,
                       std::unordered_set<const llvm::Function *>> &mCalledBy,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const llvm::Function &F : M) {
    if (F.isDeclaration())
      continue;
    for (const llvm::BasicBlock &BB : F) {
      for (const llvm::Instruction &I : BB) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!call)
          continue;
        if (const llvm::Function *callee = call->getCalledFunction()) {
          if (!callee->isDeclaration()) {
            mCalls[&F].insert(callee);
            mCalledBy[callee].insert(&F);
          }
          continue;
        }
        if (call->isInlineAsm())
          continue;
        if (const llvm::Value *calleeOp = call->getCalledOperand()) {
          if (const auto *castCallee = llvm::dyn_cast_or_null<llvm::Function>(
                  calleeOp->stripPointerCasts())) {
            if (!castCallee->isDeclaration()) {
              mCalls[&F].insert(castCallee);
              mCalledBy[castCallee].insert(&F);
            }
            continue;
          }
        }
        if (oracle) {
          const symabs_ai::ResolvedCallTargets rct =
              oracle->resolveCallTargets(*call);
          if (rct.isClosed) {
            for (const llvm::Function *tgt : rct.targets) {
              if (tgt && !tgt->isDeclaration()) {
                mCalls[&F].insert(tgt);
                mCalledBy[tgt].insert(&F);
              }
            }
          }
        }
      }
    }
  }
}

void topsortSccsCallersFirst(
    const std::unordered_set<const llvm::Function *> &closure,
    const std::unordered_map<const llvm::Function *,
                             std::unordered_set<const llvm::Function *>>
        &mCalls,
    std::vector<const llvm::Function *> &out, bool &hasRecursion) {
  out.clear();
  hasRecursion = false;
  if (closure.empty()) {
    return;
  }

  std::vector<const llvm::Function *> nodes(closure.begin(), closure.end());
  std::sort(nodes.begin(), nodes.end());
  const std::size_t N = nodes.size();
  std::unordered_map<const llvm::Function *, std::size_t> nodeToIdx;
  nodeToIdx.reserve(N);
  for (std::size_t i = 0; i < N; ++i) {
    nodeToIdx.emplace(nodes[i], i);
  }

  std::vector<std::vector<std::size_t>> adj(N);
  for (std::size_t i = 0; i < N; ++i) {
    auto it = mCalls.find(nodes[i]);
    if (it == mCalls.end()) {
      continue;
    }
    adj[i].reserve(it->second.size());
    for (const llvm::Function *callee : it->second) {
      auto cIt = nodeToIdx.find(callee);
      if (cIt != nodeToIdx.end()) {
        if (cIt->second == i) {
          hasRecursion = true;
        }
        adj[i].push_back(cIt->second);
      }
    }
  }

  // Iterative Tarjan SCC decomposition; emits SCCs in reverse topological
  // order (callees first), so iterating revSccs in reverse puts caller SCCs
  // before callee SCCs.
  std::vector<int> dfn(N, -1);
  std::vector<int> low(N, 0);
  std::vector<std::uint8_t> onStack(N, 0);
  std::vector<std::size_t> tarjanStack;
  tarjanStack.reserve(N);
  std::vector<std::vector<std::size_t>> revSccs;
  int nextDfn = 0;

  struct Frame {
    std::size_t u;
    std::size_t edgeIdx;
  };
  std::vector<Frame> callStack;
  callStack.reserve(N);

  for (std::size_t start = 0; start < N; ++start) {
    if (dfn[start] != -1) {
      continue;
    }
    dfn[start] = low[start] = nextDfn++;
    tarjanStack.push_back(start);
    onStack[start] = 1;
    callStack.push_back({start, 0});

    while (!callStack.empty()) {
      Frame &top = callStack.back();
      const std::size_t u = top.u;
      if (top.edgeIdx < adj[u].size()) {
        const std::size_t v = adj[u][top.edgeIdx++];
        if (dfn[v] == -1) {
          dfn[v] = low[v] = nextDfn++;
          tarjanStack.push_back(v);
          onStack[v] = 1;
          callStack.push_back({v, 0});
        } else if (onStack[v]) {
          low[u] = std::min(low[u], dfn[v]);
        }
      } else {
        callStack.pop_back();
        if (!callStack.empty()) {
          const std::size_t parent = callStack.back().u;
          low[parent] = std::min(low[parent], low[u]);
        }
        if (low[u] == dfn[u]) {
          std::vector<std::size_t> scc;
          while (true) {
            const std::size_t w = tarjanStack.back();
            tarjanStack.pop_back();
            onStack[w] = 0;
            scc.push_back(w);
            if (w == u) {
              break;
            }
          }
          if (scc.size() > 1) {
            hasRecursion = true;
          }
          revSccs.push_back(std::move(scc));
        }
      }
    }
  }

  out.reserve(N);
  for (auto it = revSccs.rbegin(); it != revSccs.rend(); ++it) {
    for (std::size_t idx : *it) {
      out.push_back(nodes[idx]);
    }
  }
}

} // namespace

CallGraph::CallGraph(const llvm::Module &M,
                     const llvm::Function *entryProcedure,
                     const std::vector<LOI> &locationsOfInterest,
                     const symabs_ai::HeapRegionOracle *oracle)
    : CallGraph(M,
                entryProcedure
                    ? llvm::ArrayRef<const llvm::Function *>{entryProcedure}
                    : llvm::ArrayRef<const llvm::Function *>{},
                locationsOfInterest, oracle) {}

CallGraph::CallGraph(const llvm::Module &M,
                     llvm::ArrayRef<const llvm::Function *> initialProcedures,
                     const std::vector<LOI> &locationsOfInterest,
                     const symabs_ai::HeapRegionOracle *oracle)
    : M_(&M),
      initialProcedures_(initialProcedures.begin(), initialProcedures.end()) {
  for (const LOI &loi : locationsOfInterest) {
    if (loi.first && loi.second)
      loisInsideProcedure_[loi.first].push_back(loi.second);
  }

  buildCalls(M, mCalls_, mCalledBy_, oracle);

  // computeSuccOfInterest: iterative backward propagation from procedures with LOIs.
  std::deque<const llvm::Function *> predQueue;
  for (const auto &it : loisInsideProcedure_) {
    const llvm::Function *proc = it.first;
    if (!it.second.empty()) {
      predQueue.push_back(proc);
    }
  }
  while (!predQueue.empty()) {
    const llvm::Function *current = predQueue.front();
    predQueue.pop_front();
    auto cbIt = mCalledBy_.find(current);
    if (cbIt == mCalledBy_.end())
      continue;
    for (const llvm::Function *caller : cbIt->second) {
      if (successorsOfInterest_[caller].insert(current).second) {
        predQueue.push_back(caller);
      }
    }
  }

  std::vector<const llvm::Function *> initial = initialProceduresOfInterest();
  std::unordered_set<const llvm::Function *> closure = callClosure(initial);
  topsortSccsCallersFirst(closure, mCalls_, topsorted_, hasRecursion_);
}

std::vector<const llvm::Function *>
CallGraph::initialProceduresOfInterest() const {
  std::vector<const llvm::Function *> out;
  out.reserve(initialProcedures_.size());
  for (const llvm::Function *entryProcedure : initialProcedures_) {
    if (!entryProcedure || entryProcedure->isDeclaration()) {
      continue;
    }
    if (hasLoiOrSuccessorWithLoi(entryProcedure))
      out.push_back(entryProcedure);
  }
  return out;
}

bool CallGraph::hasLoiOrSuccessorWithLoi(const llvm::Function *F) const {
  auto it = loisInsideProcedure_.find(F);
  if (it != loisInsideProcedure_.end() && !it->second.empty())
    return true;
  auto jt = successorsOfInterest_.find(F);
  return jt != successorsOfInterest_.end() && !jt->second.empty();
}

std::vector<const llvm::BasicBlock *>
CallGraph::locationsOfInterest(const llvm::Function &procedure) const {
  auto it = loisInsideProcedure_.find(&procedure);
  if (it == loisInsideProcedure_.end())
    return {};
  return it->second;
}

std::vector<const llvm::Function *>
CallGraph::successorsOfInterest(const llvm::Function &procedure) const {
  auto it = successorsOfInterest_.find(&procedure);
  if (it == successorsOfInterest_.end())
    return {};
  return std::vector<const llvm::Function *>(it->second.begin(),
                                             it->second.end());
}

const std::vector<const llvm::Function *> &
CallGraph::relevantProceduresTopsorted() const {
  return topsorted_;
}

std::unordered_set<const llvm::Function *> CallGraph::callClosure(
    const std::vector<const llvm::Function *> &procedures) const {
  std::unordered_set<const llvm::Function *> closure;
  std::deque<const llvm::Function *> work(procedures.begin(), procedures.end());
  while (!work.empty()) {
    const llvm::Function *next = work.front();
    work.pop_front();
    if (!closure.insert(next).second)
      continue;
    auto it = mCalls_.find(next);
    if (it != mCalls_.end()) {
      for (const llvm::Function *callee : it->second)
        work.push_back(callee);
    }
  }
  return closure;
}
