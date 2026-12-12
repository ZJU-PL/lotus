/*
 * Copyright 2026 Lotus contributors
 */
#include "Analysis/Loop/Dependence/LoopSCCDAG.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Value.h"

#include <algorithm>
#include <cassert>
#include <limits>

namespace lotus {
namespace analysis {
namespace loop {

namespace {

constexpr uint64_t kUnvisited = std::numeric_limits<uint64_t>::max();

struct TarjanState {
  uint64_t nextIndex{0};
  std::vector<uint64_t> index;
  std::vector<uint64_t> lowlink;
  std::vector<uint8_t> onStack;
  std::vector<LoopDependenceNode *> stack;

  explicit TarjanState(size_t numNodes)
      : index(numNodes, kUnvisited), lowlink(numNodes, 0),
        onStack(numNodes, 0) {
    stack.reserve(numNodes);
  }
};

void strongConnect(LoopDependenceNode *node,
                   TarjanState &state,
                   std::vector<std::vector<LoopDependenceNode *>> &components) {
  const uint64_t nodeID = node->getID();
  state.index[nodeID] = state.nextIndex;
  state.lowlink[nodeID] = state.nextIndex;
  state.nextIndex++;
  state.stack.push_back(node);
  state.onStack[nodeID] = 1;

  for (auto *edge : node->getOutgoingEdges()) {
    auto *succ = edge->getDst();
    if (succ == nullptr) {
      continue;
    }

    const uint64_t succID = succ->getID();
    if (state.index[succID] == kUnvisited) {
      strongConnect(succ, state, components);
      state.lowlink[nodeID] =
          std::min(state.lowlink[nodeID], state.lowlink[succID]);
    } else if (state.onStack[succID] != 0) {
      state.lowlink[nodeID] =
          std::min(state.lowlink[nodeID], state.index[succID]);
    }
  }

  if (state.lowlink[nodeID] != state.index[nodeID]) {
    return;
  }

  std::vector<LoopDependenceNode *> component;
  while (!state.stack.empty()) {
    auto *current = state.stack.back();
    state.stack.pop_back();
    state.onStack[current->getID()] = 0;
    component.push_back(current);
    if (current == node) {
      break;
    }
  }

  std::sort(component.begin(), component.end(),
            [](LoopDependenceNode *lhs, LoopDependenceNode *rhs) {
              return lhs->getID() < rhs->getID();
            });
  components.push_back(std::move(component));
}

bool componentHasCycle(std::vector<LoopDependenceNode *> const &members) {
  if (members.size() > 1) {
    return true;
  }

  auto *single = members.front();
  for (auto *edge : single->getOutgoingEdges()) {
    if (edge->getDst() == single) {
      return true;
    }
  }
  return false;
}

} // namespace

LoopSCCDAGEdge::LoopSCCDAGEdge(LoopSCC *src, LoopSCC *dst)
    : src{src}, dst{dst} {}

LoopSCC *LoopSCCDAGEdge::getSrc(void) const { return this->src; }

LoopSCC *LoopSCCDAGEdge::getDst(void) const { return this->dst; }

std::vector<LoopDependenceEdge *> LoopSCCDAGEdge::getSubEdges(void) const {
  auto edges = this->subEdges;
  std::sort(edges.begin(), edges.end(),
            [](LoopDependenceEdge *lhs, LoopDependenceEdge *rhs) {
              if (lhs->getSrc()->getID() != rhs->getSrc()->getID()) {
                return lhs->getSrc()->getID() < rhs->getSrc()->getID();
              }
              if (lhs->getDst()->getID() != rhs->getDst()->getID()) {
                return lhs->getDst()->getID() < rhs->getDst()->getID();
              }
              if (lhs->getKind() != rhs->getKind()) {
                return static_cast<int>(lhs->getKind()) <
                       static_cast<int>(rhs->getKind());
              }
              if (lhs->getMemoryKind() != rhs->getMemoryKind()) {
                return static_cast<int>(lhs->getMemoryKind()) <
                       static_cast<int>(rhs->getMemoryKind());
              }
              return static_cast<int>(lhs->getOrigin()) <
                     static_cast<int>(rhs->getOrigin());
            });
  return edges;
}

uint64_t LoopSCCDAGEdge::getNumberOfSubEdges(void) const {
  return this->subEdges.size();
}

bool LoopSCCDAGEdge::isLoopCarried(void) const {
  for (auto *edge : this->subEdges) {
    if (edge != nullptr && edge->isLoopCarried()) {
      return true;
    }
  }
  return false;
}

void LoopSCCDAGEdge::addSubEdge(LoopDependenceEdge *edge) {
  if (edge != nullptr) {
    this->subEdges.push_back(edge);
  }
}

LoopSCC::LoopSCC(uint64_t id,
                 std::vector<LoopDependenceNode *> members,
                 bool hasCycle,
                 bool includedInLoop)
    : id{id}, internalNodes{std::move(members)}, cycle{hasCycle},
      includedInLoop{includedInLoop} {}

uint64_t LoopSCC::getID(void) const { return this->id; }

bool LoopSCC::hasCycle(void) const { return this->cycle; }

bool LoopSCC::isIncludedInLoop(void) const { return this->includedInLoop; }

std::vector<LoopDependenceNode *> LoopSCC::getNodes(void) const {
  std::vector<LoopDependenceNode *> nodes;
  nodes.reserve(this->internalNodes.size() + this->externalNodes.size());
  nodes.insert(nodes.end(), this->internalNodes.begin(),
               this->internalNodes.end());
  nodes.insert(nodes.end(), this->externalNodes.begin(),
               this->externalNodes.end());
  return nodes;
}

std::vector<LoopSCC *> LoopSCC::getPredecessors(void) const {
  return this->predecessors;
}

std::vector<LoopSCC *> LoopSCC::getSuccessors(void) const {
  return this->successors;
}

std::vector<LoopSCCDAGEdge *> LoopSCC::getIncomingEdges(void) const {
  return this->incomingEdges;
}

std::vector<LoopSCCDAGEdge *> LoopSCC::getOutgoingEdges(void) const {
  return this->outgoingEdges;
}

std::vector<LoopDependenceEdge *> LoopSCC::getEdges(void) const {
  std::vector<LoopDependenceEdge *> edges;
  llvm::SmallPtrSet<LoopDependenceEdge *, 16> seen;
  for (auto *node : this->internalNodes) {
    for (auto *edge : node->getOutgoingEdges()) {
      if (edge != nullptr && seen.insert(edge).second) {
        edges.push_back(edge);
      }
    }
    for (auto *edge : node->getIncomingEdges()) {
      if (edge != nullptr && seen.insert(edge).second) {
        edges.push_back(edge);
      }
    }
  }
  return edges;
}

std::vector<std::pair<llvm::Value *, LoopDependenceNode *>>
LoopSCC::internalNodePairs(void) const {
  std::vector<std::pair<llvm::Value *, LoopDependenceNode *>> pairs;
  pairs.reserve(this->internalNodes.size());
  for (auto *node : this->internalNodes) {
    pairs.emplace_back(node->getValue(), node);
  }
  return pairs;
}

std::vector<std::pair<llvm::Value *, LoopDependenceNode *>>
LoopSCC::externalNodePairs(void) const {
  std::vector<std::pair<llvm::Value *, LoopDependenceNode *>> pairs;
  pairs.reserve(this->externalNodes.size());
  for (auto *node : this->externalNodes) {
    pairs.emplace_back(node->getValue(), node);
  }
  return pairs;
}

bool LoopSCC::isInternal(llvm::Value *value) const {
  return this->internalNodeByValue.count(value) != 0;
}

bool LoopSCC::isExternal(llvm::Value *value) const {
  return this->externalNodeByValue.count(value) != 0;
}

LoopDependenceNode *LoopSCC::fetchNode(llvm::Value *value) const {
  auto it = this->internalNodeByValue.find(value);
  if (it != this->internalNodeByValue.end()) {
    return it->second;
  }
  auto extIt = this->externalNodeByValue.find(value);
  return extIt == this->externalNodeByValue.end() ? nullptr : extIt->second;
}

int64_t LoopSCC::numberOfInstructions(void) const {
  int64_t count = 0;
  for (auto *node : this->internalNodes) {
    if (llvm::isa<llvm::Instruction>(node->getValue())) {
      ++count;
    }
  }
  return count;
}

bool LoopSCC::iterateOverInstructions(
    const std::function<bool(llvm::Instruction *)> &funcToInvoke) const {
  for (auto *node : this->internalNodes) {
    if (auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(node->getValue())) {
      if (funcToInvoke(inst)) {
        return true;
      }
    }
  }
  return false;
}

bool LoopSCC::iterateOverAllInstructions(
    const std::function<bool(llvm::Instruction *)> &funcToInvoke) const {
  for (auto *node : this->internalNodes) {
    if (auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(node->getValue())) {
      if (funcToInvoke(inst)) {
        return true;
      }
    }
  }
  for (auto *node : this->externalNodes) {
    if (auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(node->getValue())) {
      if (funcToInvoke(inst)) {
        return true;
      }
    }
  }
  return false;
}

bool LoopSCC::iterateOverValues(
    const std::function<bool(llvm::Value *)> &funcToInvoke) const {
  for (auto *node : this->internalNodes) {
    if (funcToInvoke(node->getValue())) {
      return true;
    }
  }
  return false;
}

bool LoopSCC::iterateOverAllValues(
    const std::function<bool(llvm::Value *)> &funcToInvoke) const {
  for (auto *node : this->internalNodes) {
    if (funcToInvoke(node->getValue())) {
      return true;
    }
  }
  for (auto *node : this->externalNodes) {
    if (funcToInvoke(node->getValue())) {
      return true;
    }
  }
  return false;
}

LoopSCCDAG::LoopSCCDAG(LoopDependenceGraph &graph) : graph{&graph} {
  this->internalNodes = graph.getInternalNodes();
  this->allNodes = graph.getNodes();
  uint64_t maxNodeID = 0;
  for (auto *node : this->allNodes) {
    if (node->getID() >= maxNodeID) {
      maxNodeID = node->getID() + 1;
    }
  }

  TarjanState state(static_cast<size_t>(maxNodeID));
  std::vector<std::vector<LoopDependenceNode *>> components;

  for (auto *node : this->allNodes) {
    if (state.index[node->getID()] == kUnvisited) {
      strongConnect(node, state, components);
    }
  }

  std::sort(components.begin(), components.end(),
            [](std::vector<LoopDependenceNode *> const &lhs,
               std::vector<LoopDependenceNode *> const &rhs) {
              return lhs.front()->getID() < rhs.front()->getID();
            });

  this->ownedSCCs.reserve(components.size());
  this->allSCCs.reserve(components.size());
  this->sccByNode.reserve(this->allNodes.size());
  this->sccByValue.reserve(this->allNodes.size());

  for (auto &component : components) {
    bool includedInLoop = false;
    for (auto *node : component) {
      includedInLoop |= node->isInternal();
    }
    const bool hasCycle = componentHasCycle(component);
    auto owned = std::unique_ptr<LoopSCC>(new LoopSCC(
        this->ownedSCCs.size(), std::move(component), hasCycle,
        includedInLoop));
    auto *raw = owned.get();
    this->ownedSCCs.push_back(std::move(owned));
    this->allSCCs.push_back(raw);
    if (includedInLoop) {
      this->includedSCCs.push_back(raw);
    }
    raw->internalNodeByValue.reserve(raw->internalNodes.size());
    for (auto *node : raw->internalNodes) {
      this->sccByNode[node] = raw;
      auto *value = node->getValue();
      if (value != nullptr) {
        this->sccByValue[value] = raw;
        raw->internalNodeByValue.try_emplace(value, node);
      }
    }
  }

  auto nodeSorter = [](LoopDependenceNode *lhs, LoopDependenceNode *rhs) {
    return lhs->getID() < rhs->getID();
  };
  for (auto &ownedSCC : this->ownedSCCs) {
    auto *scc = ownedSCC.get();
    llvm::SmallPtrSet<LoopDependenceNode *, 16> externalSet;
    for (auto *node : scc->internalNodes) {
      for (auto *edge : node->getOutgoingEdges()) {
        auto *dst = edge ? edge->getDst() : nullptr;
        if (dst != nullptr && this->sccByNode.lookup(dst) != scc &&
            externalSet.insert(dst).second) {
          scc->externalNodes.push_back(dst);
        }
      }
      for (auto *edge : node->getIncomingEdges()) {
        auto *src = edge ? edge->getSrc() : nullptr;
        if (src != nullptr && this->sccByNode.lookup(src) != scc &&
            externalSet.insert(src).second) {
          scc->externalNodes.push_back(src);
        }
      }
    }
    std::sort(scc->externalNodes.begin(), scc->externalNodes.end(), nodeSorter);
    scc->externalNodeByValue.reserve(scc->externalNodes.size());
    for (auto *extNode : scc->externalNodes) {
      if (auto *val = extNode->getValue()) {
        scc->externalNodeByValue.try_emplace(val, extNode);
      }
    }
  }

  for (auto *node : this->allNodes) {
    auto *srcSCC = this->sccByNode.lookup(node);
    assert(srcSCC != nullptr);
    for (auto *edge : node->getOutgoingEdges()) {
      auto *dst = edge->getDst();
      if (dst == nullptr) {
        continue;
      }
      auto dstIt = this->sccByNode.find(dst);
      if (dstIt == this->sccByNode.end()) {
        continue;
      }
      auto *dstSCC = dstIt->second;
      if (srcSCC == dstSCC) {
        continue;
      }
      auto key = std::make_pair(srcSCC, dstSCC);
      auto edgeIt = this->edgeBySCCPair.find(key);
      LoopSCCDAGEdge *sccEdge = nullptr;
      if (edgeIt == this->edgeBySCCPair.end()) {
        auto ownedEdge =
            std::unique_ptr<LoopSCCDAGEdge>(new LoopSCCDAGEdge(srcSCC, dstSCC));
        sccEdge = ownedEdge.get();
        this->ownedEdges.push_back(std::move(ownedEdge));
        this->edgeBySCCPair[key] = sccEdge;
        srcSCC->successors.push_back(dstSCC);
        dstSCC->predecessors.push_back(srcSCC);
        srcSCC->outgoingEdges.push_back(sccEdge);
        dstSCC->incomingEdges.push_back(sccEdge);
      } else {
        sccEdge = edgeIt->second;
      }
      sccEdge->addSubEdge(edge);
    }
  }

  for (auto &ownedSCC : this->ownedSCCs) {
    std::sort(ownedSCC->predecessors.begin(), ownedSCC->predecessors.end(),
              [](LoopSCC *lhs, LoopSCC *rhs) {
                return lhs->getID() < rhs->getID();
              });
    std::sort(ownedSCC->successors.begin(), ownedSCC->successors.end(),
              [](LoopSCC *lhs, LoopSCC *rhs) {
                return lhs->getID() < rhs->getID();
              });
    std::sort(ownedSCC->incomingEdges.begin(), ownedSCC->incomingEdges.end(),
              [](LoopSCCDAGEdge *lhs, LoopSCCDAGEdge *rhs) {
                return lhs->getSrc()->getID() < rhs->getSrc()->getID();
              });
    std::sort(ownedSCC->outgoingEdges.begin(), ownedSCC->outgoingEdges.end(),
              [](LoopSCCDAGEdge *lhs, LoopSCCDAGEdge *rhs) {
                return lhs->getDst()->getID() < rhs->getDst()->getID();
              });
  }

  std::sort(this->ownedEdges.begin(), this->ownedEdges.end(),
            [](const std::unique_ptr<LoopSCCDAGEdge> &lhs,
               const std::unique_ptr<LoopSCCDAGEdge> &rhs) {
              if (lhs->getSrc()->getID() != rhs->getSrc()->getID()) {
                return lhs->getSrc()->getID() < rhs->getSrc()->getID();
              }
              return lhs->getDst()->getID() < rhs->getDst()->getID();
            });
}

LoopDependenceGraph *LoopSCCDAG::getLoopDependenceGraph(void) const {
  return this->graph;
}

std::vector<LoopSCC *> LoopSCCDAG::getSCCs(void) const {
  return this->includedSCCs;
}

std::vector<LoopSCC *> LoopSCCDAG::getInternalSCCs(void) const {
  return this->includedSCCs;
}

std::vector<LoopSCC *> LoopSCCDAG::getExternalSCCs(void) const {
  std::vector<LoopSCC *> sccs;
  sccs.reserve(this->allSCCs.size() - this->includedSCCs.size());
  for (auto *scc : this->allSCCs) {
    if (scc != nullptr && !scc->isIncludedInLoop()) {
      sccs.push_back(scc);
    }
  }
  return sccs;
}

std::vector<LoopSCC *> LoopSCCDAG::getAllSCCs(void) const {
  return this->allSCCs;
}

std::vector<LoopSCCDAGEdge *> LoopSCCDAG::getEdges(void) const {
  std::vector<LoopSCCDAGEdge *> edges;
  edges.reserve(this->ownedEdges.size());
  for (const auto &edge : this->ownedEdges) {
    edges.push_back(edge.get());
  }
  return edges;
}

LoopSCC *LoopSCCDAG::getSCC(llvm::Value *value) const {
  auto it = this->sccByValue.find(value);
  return it == this->sccByValue.end() ? nullptr : it->second;
}

bool LoopSCCDAG::doesItContain(llvm::Instruction *inst) const {
  return this->getSCC(inst) != nullptr;
}

bool LoopSCCDAG::iterateOverLiveInAndLiveOut(
    const std::function<bool(llvm::Value *)> &funcToInvoke) const {
  for (auto *scc : this->allSCCs) {
    if (scc != nullptr && !scc->isIncludedInLoop() &&
        scc->iterateOverValues(funcToInvoke)) {
      return true;
    }
  }
  return false;
}

bool LoopSCCDAG::orderedBefore(const LoopSCC *early,
                               const LoopSCC *late) const {
  if (early == nullptr || late == nullptr) {
    return false;
  }
  const uint64_t earlyID = early->getID();
  const uint64_t lateID = late->getID();
  if (earlyID >= this->ownedSCCs.size() || lateID >= this->ownedSCCs.size() ||
      this->ownedSCCs[earlyID].get() != early ||
      this->ownedSCCs[lateID].get() != late) {
    return false;
  }
  if (!this->reachabilityComputed) {
    this->computeReachabilityAmongSCCs();
  }
  return this->reachableMatrix[earlyID].test(static_cast<unsigned>(lateID));
}

bool LoopSCCDAG::orderedBefore(const LoopSCC *early,
                               const SCCSet &lates) const {
  for (auto *late : lates) {
    if (this->orderedBefore(early, late)) {
      return true;
    }
  }
  return false;
}

bool LoopSCCDAG::orderedBefore(const SCCSet &earlies,
                               const LoopSCC *late) const {
  for (auto *early : earlies) {
    if (this->orderedBefore(early, late)) {
      return true;
    }
  }
  return false;
}

uint32_t LoopSCCDAG::getSCCIndex(const LoopSCC *scc) const {
  assert(scc != nullptr && scc->getID() < this->ownedSCCs.size() &&
         this->ownedSCCs[scc->getID()].get() == scc);
  return static_cast<uint32_t>(scc->getID());
}

void LoopSCCDAG::computeReachabilityAmongSCCs(void) const {
  const size_t numSCCs = this->ownedSCCs.size();
  this->reachableMatrix.assign(
      numSCCs, llvm::BitVector(static_cast<unsigned>(numSCCs), false));

  // Reverse-topological BitVector DP over the SCC DAG.
  std::vector<uint8_t> visited(numSCCs, 0);
  std::vector<size_t> postOrder;
  postOrder.reserve(numSCCs);
  llvm::SmallVector<std::pair<size_t, size_t>, 32> dfsStack;

  for (size_t root = 0; root < numSCCs; ++root) {
    if (visited[root] != 0) {
      continue;
    }
    visited[root] = 1;
    dfsStack.push_back({root, 0});
    while (!dfsStack.empty()) {
      auto &[u, nextIdx] = dfsStack.back();
      const auto &succs = this->ownedSCCs[u]->successors;
      if (nextIdx < succs.size()) {
        const size_t v = static_cast<size_t>(succs[nextIdx++]->getID());
        if (visited[v] == 0) {
          visited[v] = 1;
          dfsStack.push_back({v, 0});
        }
      } else {
        postOrder.push_back(u);
        dfsStack.pop_back();
      }
    }
  }

  for (size_t u : postOrder) {
    auto &bits = this->reachableMatrix[u];
    for (auto *succ : this->ownedSCCs[u]->successors) {
      const size_t v = static_cast<size_t>(succ->getID());
      bits.set(static_cast<unsigned>(v));
      bits |= this->reachableMatrix[v];
    }
  }

  this->reachabilityComputed = true;
}

} // namespace loop
} // namespace analysis
} // namespace lotus
