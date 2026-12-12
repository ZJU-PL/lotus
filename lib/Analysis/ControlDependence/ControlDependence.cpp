//===- ControlDependence.cpp - LLVM control-dependence adapter ------------===//

#include "Analysis/ControlDependence/ControlDependence.h"

#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"

#include "Analysis/ControlDependence/CompactControlDependence.h"
#include "Analysis/ControlDependence/ControlClosure.h"
#include "Analysis/ControlDependence/ControlDependenceGraph.h"
#include "Analysis/ControlDependence/DOD.h"
#include "Analysis/ControlDependence/NTSCD.h"
#include "Analysis/ControlDependence/SCD.h"

#include <algorithm>
#include <cassert>
#include <utility>
#include <vector>

namespace lotus::cd {

using detail::DependenceResult;
using detail::Graph;
using detail::GraphNode;
using detail::NodeSet;

class ControlDependenceAnalysis::Impl {
public:
  Impl(llvm::Function &function, ControlDependenceOptions options)
      : m_function(function), m_options(options),
        m_graph(function.getName().str()) {
    buildGraph();
    if (!function.isDeclaration())
      compute();
  }

  llvm::ArrayRef<const llvm::BasicBlock *>
  getDependencies(const llvm::BasicBlock *block) const {
    auto it = m_dependencies.find(block);
    return it == m_dependencies.end()
               ? llvm::ArrayRef<const llvm::BasicBlock *>()
               : llvm::ArrayRef<const llvm::BasicBlock *>(it->second);
  }

  llvm::ArrayRef<const llvm::BasicBlock *>
  getDependents(const llvm::BasicBlock *block) const {
    auto it = m_dependents.find(block);
    return it == m_dependents.end()
               ? llvm::ArrayRef<const llvm::BasicBlock *>()
               : llvm::ArrayRef<const llvm::BasicBlock *>(it->second);
  }

  BlockVector
  getClosure(llvm::ArrayRef<const llvm::BasicBlock *> blocks) const {
    assert(m_options.algorithm == Algorithm::StrongControlClosure &&
           "getClosure requires StrongControlClosure");
    if (m_options.algorithm != Algorithm::StrongControlClosure)
      return {};

    NodeSet initial;
    for (const llvm::BasicBlock *block : blocks) {
      auto it = m_blockToNode.find(block);
      if (it != m_blockToNode.end())
        initial.insert(it->second);
    }
    NodeSet closure = detail::computeStrongControlClosure(
        const_cast<Graph &>(m_graph), initial);

    std::vector<unsigned> ids;
    ids.reserve(closure.size());
    for (const GraphNode *node : closure)
      ids.push_back(node->getID());
    std::sort(ids.begin(), ids.end());

    BlockVector result;
    result.reserve(ids.size());
    for (unsigned id : ids)
      result.push_back(m_nodeToBlock[id - 1]);
    return result;
  }

  bool hasDODBiclique(const llvm::BasicBlock *decision) const {
    auto nodeIt = m_blockToNode.find(decision);
    return nodeIt != m_blockToNode.end() &&
           m_bicliques.count(nodeIt->second) != 0;
  }

  BlockVector getDODSide(const llvm::BasicBlock *decision, bool left) const {
    BlockVector result;
    auto nodeIt = m_blockToNode.find(decision);
    if (nodeIt == m_blockToNode.end())
      return result;
    auto bicliqueIt = m_bicliques.find(nodeIt->second);
    if (bicliqueIt == m_bicliques.end())
      return result;
    const auto &side =
        left ? bicliqueIt->second.left : bicliqueIt->second.right;
    result.reserve(side.count());
    for (unsigned id : side)
      result.push_back(m_nodeToBlock[id - 1]);
    return result;
  }

  bool isDOD(const llvm::BasicBlock *decision, const llvm::BasicBlock *first,
             const llvm::BasicBlock *second) const {
    auto decisionIt = m_blockToNode.find(decision);
    auto firstIt = m_blockToNode.find(first);
    auto secondIt = m_blockToNode.find(second);
    if (decisionIt == m_blockToNode.end() || firstIt == m_blockToNode.end() ||
        secondIt == m_blockToNode.end())
      return false;
    auto bicliqueIt = m_bicliques.find(decisionIt->second);
    return bicliqueIt != m_bicliques.end() &&
           bicliqueIt->second.contains(firstIt->second, secondIt->second);
  }

  bool dependsOn(const llvm::BasicBlock *block,
                 const llvm::BasicBlock *predicate) const {
    auto deps = getDependencies(block);
    if (deps.empty())
      return false;
    auto predIt = m_blockToNode.find(predicate);
    if (predIt == m_blockToNode.end())
      return false;
    const unsigned targetID = predIt->second->getID();
    auto it = std::lower_bound(
        deps.begin(), deps.end(), targetID,
        [&](const llvm::BasicBlock *lhs, unsigned id) {
          return m_blockToNode.lookup(lhs)->getID() < id;
        });
    return it != deps.end() && *it == predicate;
  }

  BlockVector
  getDependencyClosure(llvm::ArrayRef<const llvm::BasicBlock *> seed) const {
    if (m_options.algorithm != Algorithm::DODNTSCDCompact)
      return {};
    ensureClosureIncidence();

    const size_t nodeCount = m_graph.size();
    std::vector<uint8_t> inClosure(nodeCount + 1, 0);
    std::vector<uint8_t> leftHit(nodeCount + 1, 0);
    std::vector<uint8_t> rightHit(nodeCount + 1, 0);
    std::vector<unsigned> worklist;
    std::vector<unsigned> closureIDs;

    auto add = [&](unsigned id) {
      if (!inClosure[id]) {
        inClosure[id] = 1;
        worklist.push_back(id);
        closureIDs.push_back(id);
      }
    };

    for (const llvm::BasicBlock *block : seed) {
      auto it = m_blockToNode.find(block);
      if (it != m_blockToNode.end())
        add(it->second->getID());
    }

    size_t head = 0;
    while (head < worklist.size()) {
      const unsigned id = worklist[head++];
      for (unsigned decisionID : m_ntscdByTarget[id])
        add(decisionID);
      for (unsigned decisionID : m_leftOf[id]) {
        if (!leftHit[decisionID]) {
          leftHit[decisionID] = 1;
          if (rightHit[decisionID])
            add(decisionID);
        }
      }
      for (unsigned decisionID : m_rightOf[id]) {
        if (!rightHit[decisionID]) {
          rightHit[decisionID] = 1;
          if (leftHit[decisionID])
            add(decisionID);
        }
      }
    }

    std::sort(closureIDs.begin(), closureIDs.end());
    BlockVector result;
    result.reserve(closureIDs.size());
    for (unsigned id : closureIDs)
      result.push_back(m_nodeToBlock[id - 1]);
    return result;
  }

  llvm::Function &m_function;
  ControlDependenceOptions m_options;

private:
  void ensureClosureIncidence() const {
    if (m_closureIncidenceBuilt)
      return;
    const size_t nodeCount = m_graph.size();
    m_ntscdByTarget.assign(nodeCount + 1, {});
    m_leftOf.assign(nodeCount + 1, {});
    m_rightOf.assign(nodeCount + 1, {});
    for (const auto &entry : m_compactNTSCD.first) {
      auto &targets = m_ntscdByTarget[entry.first->getID()];
      targets.reserve(entry.second.size());
      for (GraphNode *decision : entry.second)
        targets.push_back(decision->getID());
    }
    for (const auto &entry : m_bicliques) {
      const unsigned decisionID = entry.first->getID();
      for (unsigned id : entry.second.left)
        m_leftOf[id].push_back(decisionID);
      for (unsigned id : entry.second.right)
        m_rightOf[id].push_back(decisionID);
    }
    m_closureIncidenceBuilt = true;
  }

  void buildGraph() {
    m_nodeToBlock.reserve(m_function.size());
    m_blockToNode.reserve(m_function.size());
    for (llvm::BasicBlock &block : m_function) {
      GraphNode *node = &m_graph.createNode();
      m_blockToNode[&block] = node;
      m_nodeToBlock.push_back(&block);
    }
    for (llvm::BasicBlock &block : m_function) {
      GraphNode *source = m_blockToNode.lookup(&block);
      for (llvm::BasicBlock *successor : llvm::successors(&block))
        m_graph.addEdge(*source, *m_blockToNode.lookup(successor));
    }
  }

  void compute() {
    switch (m_options.algorithm) {
    case Algorithm::Standard:
      materialize(detail::computeSCD(m_function, m_blockToNode));
      return;
    case Algorithm::NTSCD:
      materialize(detail::computeNTSCD(m_graph));
      return;
    case Algorithm::NTSCD2:
      materialize(detail::computeNTSCD2(m_graph));
      return;
    case Algorithm::NTSCDLegacy:
      // dg's legacy intraprocedural implementation is the same backwards
      // counter algorithm as NTSCD2; only its old ICFG adapter differed.
      materialize(detail::computeNTSCD2(m_graph));
      return;
    case Algorithm::NTSCDRanganath:
      materialize(detail::computeNTSCDRanganath(m_graph, true));
      return;
    case Algorithm::NTSCDRanganathOriginal:
      materialize(detail::computeNTSCDRanganath(m_graph, false));
      return;
    case Algorithm::DOD:
      materialize(detail::computeDOD(m_graph));
      return;
    case Algorithm::DODRanganath:
      materialize(detail::computeDODRanganath(m_graph));
      return;
    case Algorithm::DODNTSCD:
      materialize(detail::computeDODNTSCD(m_graph));
      return;
    case Algorithm::StrongControlClosure:
      return;
    case Algorithm::NTSCDCompact: {
      detail::Inevitability inevitability =
          detail::computeInevitability(m_graph);
      m_compactNTSCD = detail::computeCompactNTSCD(m_graph, inevitability);
      materialize(m_compactNTSCD);
      return;
    }
    case Algorithm::DODCompact: {
      detail::Inevitability inevitability =
          detail::computeInevitability(m_graph);
      m_bicliques = detail::computeCompactDOD(m_graph, inevitability);
      materializeCompactDODOnly(m_bicliques);
      return;
    }
    case Algorithm::DODNTSCDCompact: {
      detail::Inevitability inevitability =
          detail::computeInevitability(m_graph);
      m_compactNTSCD = detail::computeCompactNTSCD(m_graph, inevitability);
      m_bicliques = detail::computeCompactDOD(m_graph, inevitability);
      materializeCombined(m_compactNTSCD, m_bicliques);
      return;
    }
    }
  }

  void materializeCompactDODOnly(const detail::DODBicliqueMap &bicliques) {
    const size_t nodeCount = m_graph.size();
    std::vector<std::vector<unsigned>> depIDs(nodeCount + 1);
    std::vector<std::vector<unsigned>> revIDs(nodeCount + 1);
    for (const auto &entry : bicliques) {
      const unsigned decisionID = entry.first->getID();
      llvm::SparseBitVector<> endpoints = entry.second.left;
      endpoints |= entry.second.right;
      auto &rev = revIDs[decisionID];
      for (unsigned id : endpoints) {
        depIDs[id].push_back(decisionID);
        rev.push_back(id);
      }
    }
    finalizeMaterializedIDs(depIDs, m_dependencies);
    finalizeMaterializedIDs(revIDs, m_dependents);
  }

  void materializeCombined(const DependenceResult &ntscd,
                           const detail::DODBicliqueMap &bicliques) {
    const size_t nodeCount = m_graph.size();
    std::vector<std::vector<unsigned>> depIDs(nodeCount + 1);
    std::vector<std::vector<unsigned>> revIDs(nodeCount + 1);
    for (const auto &entry : ntscd.first) {
      auto &dst = depIDs[entry.first->getID()];
      dst.reserve(entry.second.size());
      for (GraphNode *related : entry.second)
        dst.push_back(related->getID());
    }
    for (const auto &entry : ntscd.second) {
      auto &dst = revIDs[entry.first->getID()];
      dst.reserve(entry.second.size());
      for (GraphNode *related : entry.second)
        dst.push_back(related->getID());
    }
    for (const auto &entry : bicliques) {
      const unsigned decisionID = entry.first->getID();
      llvm::SparseBitVector<> endpoints = entry.second.left;
      endpoints |= entry.second.right;
      auto &rev = revIDs[decisionID];
      for (unsigned id : endpoints) {
        depIDs[id].push_back(decisionID);
        rev.push_back(id);
      }
    }
    finalizeMaterializedIDs(depIDs, m_dependencies);
    finalizeMaterializedIDs(revIDs, m_dependents);
  }

  void finalizeMaterializedIDs(
      std::vector<std::vector<unsigned>> &idLists,
      llvm::DenseMap<const llvm::BasicBlock *, BlockVector> &destination) {
    for (unsigned id = 1; id < idLists.size(); ++id) {
      auto &ids = idLists[id];
      if (ids.empty())
        continue;
      std::sort(ids.begin(), ids.end());
      ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
      BlockVector &blocks = destination[m_nodeToBlock[id - 1]];
      blocks.reserve(ids.size());
      for (unsigned relID : ids)
        blocks.push_back(m_nodeToBlock[relID - 1]);
    }
  }

  void materialize(const DependenceResult &result) {
    std::vector<unsigned> ids;
    auto materializeMap = [&](const detail::DependenceMap &source,
                              auto &destination) {
      for (const auto &entry : source) {
        ids.clear();
        ids.reserve(entry.second.size());
        for (GraphNode *related : entry.second)
          ids.push_back(related->getID());
        std::sort(ids.begin(), ids.end());
        const llvm::BasicBlock *block = blockFor(entry.first);
        BlockVector &blocks = destination[block];
        blocks.reserve(ids.size());
        for (unsigned id : ids)
          blocks.push_back(m_nodeToBlock[id - 1]);
      }
    };
    materializeMap(result.first, m_dependencies);
    materializeMap(result.second, m_dependents);
  }

  const llvm::BasicBlock *blockFor(const GraphNode *node) const {
    assert(node && node->getID() > 0 && node->getID() <= m_nodeToBlock.size());
    return m_nodeToBlock[node->getID() - 1];
  }

  Graph m_graph;
  llvm::DenseMap<const llvm::BasicBlock *, GraphNode *> m_blockToNode;
  std::vector<const llvm::BasicBlock *> m_nodeToBlock;
  llvm::DenseMap<const llvm::BasicBlock *, BlockVector> m_dependencies;
  llvm::DenseMap<const llvm::BasicBlock *, BlockVector> m_dependents;
  DependenceResult m_compactNTSCD;
  detail::DODBicliqueMap m_bicliques;
  mutable bool m_closureIncidenceBuilt{false};
  mutable std::vector<std::vector<unsigned>> m_ntscdByTarget;
  mutable std::vector<std::vector<unsigned>> m_leftOf;
  mutable std::vector<std::vector<unsigned>> m_rightOf;
};

ControlDependenceAnalysis::ControlDependenceAnalysis(
    llvm::Function &function, ControlDependenceOptions options)
    : m_impl(std::make_unique<Impl>(function, options)) {}

ControlDependenceAnalysis::~ControlDependenceAnalysis() = default;

ControlDependenceAnalysis::ControlDependenceAnalysis(
    ControlDependenceAnalysis &&) noexcept = default;

ControlDependenceAnalysis &ControlDependenceAnalysis::operator=(
    ControlDependenceAnalysis &&) noexcept = default;

llvm::Function &ControlDependenceAnalysis::getFunction() const {
  return m_impl->m_function;
}

Algorithm ControlDependenceAnalysis::getAlgorithm() const {
  return m_impl->m_options.algorithm;
}

llvm::ArrayRef<const llvm::BasicBlock *>
ControlDependenceAnalysis::getDependencies(
    const llvm::BasicBlock *block) const {
  return m_impl->getDependencies(block);
}

llvm::ArrayRef<const llvm::BasicBlock *>
ControlDependenceAnalysis::getDependents(const llvm::BasicBlock *block) const {
  return m_impl->getDependents(block);
}

bool ControlDependenceAnalysis::dependsOn(
    const llvm::BasicBlock *block, const llvm::BasicBlock *predicate) const {
  return m_impl->dependsOn(block, predicate);
}

ControlDependenceAnalysis::BlockVector ControlDependenceAnalysis::getClosure(
    llvm::ArrayRef<const llvm::BasicBlock *> blocks) const {
  return m_impl->getClosure(blocks);
}

bool ControlDependenceAnalysis::hasDODBiclique(
    const llvm::BasicBlock *decision) const {
  return m_impl->hasDODBiclique(decision);
}

ControlDependenceAnalysis::BlockVector
ControlDependenceAnalysis::getDODLeft(const llvm::BasicBlock *decision) const {
  return m_impl->getDODSide(decision, true);
}

ControlDependenceAnalysis::BlockVector
ControlDependenceAnalysis::getDODRight(const llvm::BasicBlock *decision) const {
  return m_impl->getDODSide(decision, false);
}

bool ControlDependenceAnalysis::isDOD(const llvm::BasicBlock *decision,
                                      const llvm::BasicBlock *first,
                                      const llvm::BasicBlock *second) const {
  return m_impl->isDOD(decision, first, second);
}

ControlDependenceAnalysis::BlockVector
ControlDependenceAnalysis::getDependencyClosure(
    llvm::ArrayRef<const llvm::BasicBlock *> seed) const {
  return m_impl->getDependencyClosure(seed);
}

} // namespace lotus::cd
