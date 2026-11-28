//===-- Verification/Sifa/RegexDag/RegexDagCompressor.h -------------------===//
//
// RegexDag compression by node merging (ported from Ultimate Library-Sifa).
//
// Best-effort compression:
//  - not necessarily minimal,
//  - not canonical,
//  - but idempotent.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/RegexDag/RegexDag.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lotus {
namespace sifa {

template <typename L> struct MergeKey {
  lotus::pathexpressions::RegexRef<L> regex;
  const RegexDag<L> *subDag = nullptr;
};

template <typename L> struct MergeKeyHash {
  std::size_t operator()(const MergeKey<L> &k) const {
    std::size_t h = k.regex ? k.regex->hashCode() : 0;
    std::size_t p = reinterpret_cast<std::uintptr_t>(k.subDag);
    return h ^ (p + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
  }
};

template <typename L> struct MergeKeyEq {
  bool operator()(const MergeKey<L> &a, const MergeKey<L> &b) const {
    if (a.subDag != b.subDag) {
      return false;
    }
    if (a.regex == b.regex)
      return true;
    if (!a.regex || !b.regex)
      return false;
    return a.regex->equals(*b.regex);
  }
};

template <typename L> class RegexDagCompressor final {
public:
  using Node = RegexDagNode<L>;
  using Dag = RegexDag<L>;
  using RegexRef = lotus::pathexpressions::RegexRef<L>;

  Dag &compress(Dag &dag) {
    dag_ = &dag;
    removed_.clear();
    nodeToId_.clear();
    topoRank_.clear();
    seenStamp_.clear();
    candStamp_.clear();
    elimStamp_.clear();
    inGroupStamp_.clear();
    seenInStamp_.clear();
    seenOutStamp_.clear();
    nextNodeId_ = 0;
    stampCounter_ = 1;
    topoValid_ = false;
    mergedFlag_ = true;
    while (mergedFlag_) {
      mergedFlag_ = false;
      searchAndMerge(dag_->getSource(), /*forward=*/true);
      searchAndMerge(dag_->getSink(), /*forward=*/false);
    }
    return *dag_;
  }

private:
  void ensureStampCapacity(std::uint32_t idCount) {
    if (seenStamp_.size() < idCount) {
      seenStamp_.resize(idCount, 0);
      candStamp_.resize(idCount, 0);
      elimStamp_.resize(idCount, 0);
      inGroupStamp_.resize(idCount, 0);
      seenInStamp_.resize(idCount, 0);
      seenOutStamp_.resize(idCount, 0);
      topoRank_.resize(idCount, 0);
    }
  }

  std::uint32_t nextStamp() {
    if (stampCounter_ >= std::numeric_limits<std::uint32_t>::max() - 8) {
      std::fill(seenStamp_.begin(), seenStamp_.end(), 0);
      std::fill(candStamp_.begin(), candStamp_.end(), 0);
      std::fill(elimStamp_.begin(), elimStamp_.end(), 0);
      std::fill(inGroupStamp_.begin(), inGroupStamp_.end(), 0);
      std::fill(seenInStamp_.begin(), seenInStamp_.end(), 0);
      std::fill(seenOutStamp_.begin(), seenOutStamp_.end(), 0);
      stampCounter_ = 1;
    }
    return ++stampCounter_;
  }

  std::uint32_t getOrAssignId(const Node *n) {
    auto it = nodeToId_.find(n);
    if (it != nodeToId_.end()) {
      return it->second;
    }
    const std::uint32_t id = nextNodeId_++;
    nodeToId_.emplace(n, id);
    ensureStampCapacity(nextNodeId_);
    return id;
  }

  void ensureTopoValid() {
    if (topoValid_ || !dag_) {
      return;
    }
    nodeToId_.clear();
    const auto &allNodes = dag_->nodes();
    std::vector<Node *> activeNodes;
    activeNodes.reserve(allNodes.size());
    for (const auto &up : allNodes) {
      Node *n = up.get();
      if (n && !removed_.count(n)) {
        const std::uint32_t id = static_cast<std::uint32_t>(activeNodes.size());
        nodeToId_.emplace(n, id);
        activeNodes.push_back(n);
      }
    }
    nextNodeId_ = static_cast<std::uint32_t>(activeNodes.size());
    ensureStampCapacity(nextNodeId_);

    std::vector<std::uint32_t> indeg(nextNodeId_, 0);
    for (std::uint32_t u = 0; u < nextNodeId_; ++u) {
      for (Node *succ : activeNodes[u]->getOutgoingNodes()) {
        if (!succ || removed_.count(succ)) {
          continue;
        }
        auto it = nodeToId_.find(succ);
        if (it != nodeToId_.end()) {
          ++indeg[it->second];
        }
      }
    }

    topoQueue_.clear();
    for (std::uint32_t u = 0; u < nextNodeId_; ++u) {
      if (indeg[u] == 0) {
        topoQueue_.push_back(u);
      }
    }

    std::size_t qHead = 0;
    std::uint64_t nextRank = 1024ULL;
    std::uint32_t visitedCount = 0;
    while (qHead < topoQueue_.size()) {
      const std::uint32_t u = topoQueue_[qHead++];
      topoRank_[u] = nextRank;
      nextRank += 1024ULL;
      ++visitedCount;
      for (Node *succ : activeNodes[u]->getOutgoingNodes()) {
        if (!succ || removed_.count(succ)) {
          continue;
        }
        auto it = nodeToId_.find(succ);
        if (it != nodeToId_.end()) {
          if (--indeg[it->second] == 0) {
            topoQueue_.push_back(it->second);
          }
        }
      }
    }

    topoValid_ = (visitedCount == nextNodeId_);
  }

  void searchAndMerge(Node *startNode, bool forward) {
    if (!startNode || removed_.count(startNode)) {
      return;
    }
    std::unordered_set<Node *> visited;
    std::vector<Node *> work;
    visited.insert(startNode);
    work.push_back(startNode);

    for (std::size_t head = 0; head < work.size(); ++head) {
      Node *predator = work[head];
      if (removed_.count(predator)) {
        continue;
      }

      mergeInDirection(predator, forward);
      if (removed_.count(predator)) {
        continue;
      }

      const auto &next =
          forward ? predator->getOutgoingNodes() : predator->getIncomingNodes();
      for (Node *n : next) {
        if (!removed_.count(n) && visited.insert(n).second) {
          work.push_back(n);
        }
      }
      eliminateIfEpsilon(predator);
    }
  }

  void mergeInDirection(Node *baseNode, bool forward) {
    fillSafeCandidates(baseNode, forward, safeCands_);
    if (safeCands_.size() <= 1) {
      return;
    }
    mergeTable_.clear();
    for (Node *c : safeCands_) {
      mergeTable_[MergeKey<L>{c->getContent(), c->getSubDag().get()}].push_back(
          c);
    }
    for (auto &kv : mergeTable_) {
      if (kv.second.size() > 1) {
        groupToSingleNode(kv.first.regex, kv.second);
      }
    }
  }

  void fillSafeCandidates(Node *base, bool forward,
                          std::vector<Node *> &outCandidates) {
    outCandidates.clear();
    const auto &direct =
        forward ? base->getOutgoingNodes() : base->getIncomingNodes();
    if (direct.size() <= 1) {
      return;
    }

    candVec_.clear();
    candKeys_.clear();
    for (Node *n : direct) {
      if (!n || removed_.count(n)) {
        continue;
      }
      candVec_.push_back(n);
      candKeys_.push_back(MergeKey<L>{n->getContent(), n->getSubDag().get()});
    }
    if (candVec_.size() <= 1) {
      return;
    }

    // Fast duplicate-label detection (and track which candidates actually
    // belong to a multi-node MergeKey group).
    bool hasDuplicateLabel = false;
    candIsDup_.assign(candVec_.size(), 0);
    if (candVec_.size() <= 8) {
      const MergeKeyEq<L> eq;
      for (std::size_t i = 0; i < candKeys_.size(); ++i) {
        for (std::size_t j = i + 1; j < candKeys_.size(); ++j) {
          if (eq(candKeys_[i], candKeys_[j])) {
            candIsDup_[i] = 1;
            candIsDup_[j] = 1;
            hasDuplicateLabel = true;
          }
        }
      }
    } else {
      seenFirstIdx_.clear();
      seenFirstIdx_.reserve(candKeys_.size());
      for (std::size_t i = 0; i < candKeys_.size(); ++i) {
        auto ins = seenFirstIdx_.emplace(candKeys_[i], i);
        if (!ins.second) {
          candIsDup_[ins.first->second] = 1;
          candIsDup_[i] = 1;
          hasDuplicateLabel = true;
        }
      }
    }

    if (!hasDuplicateLabel) {
      return;
    }

    // Lazily build/refresh topological rank array for bounded local BFS.
    ensureTopoValid();

    const std::uint32_t cStamp = nextStamp();
    const std::uint32_t sStamp = nextStamp();
    const std::uint32_t eStamp = nextStamp();

    std::uint64_t maxDupTopo = 0;
    std::uint64_t minDupTopo = std::numeric_limits<std::uint64_t>::max();
    candIds_.resize(candVec_.size());
    for (std::size_t i = 0; i < candVec_.size(); ++i) {
      const std::uint32_t cid = getOrAssignId(candVec_[i]);
      candIds_[i] = cid;
      candStamp_[cid] = cStamp;
      if (topoValid_ && candIsDup_[i]) {
        const std::uint64_t rank = topoRank_[cid];
        if (rank > maxDupTopo)
          maxDupTopo = rank;
        if (rank < minDupTopo)
          minDupTopo = rank;
      }
    }

    bfsQueue_.clear();
    for (std::size_t i = 0; i < candVec_.size(); ++i) {
      Node *start = candVec_[i];
      if (topoValid_) {
        const std::uint64_t sRank = topoRank_[candIds_[i]];
        if ((forward && sRank >= maxDupTopo) ||
            (!forward && sRank <= minDupTopo)) {
          continue;
        }
      }
      const auto &nbrs =
          forward ? start->getOutgoingNodes() : start->getIncomingNodes();
      for (Node *n : nbrs) {
        if (!n || removed_.count(n)) {
          continue;
        }
        const std::uint32_t nId = getOrAssignId(n);
        if (topoValid_) {
          const std::uint64_t nRank = topoRank_[nId];
          if ((forward && nRank > maxDupTopo) ||
              (!forward && nRank < minDupTopo)) {
            continue;
          }
          if (candStamp_[nId] == cStamp) {
            elimStamp_[nId] = eStamp;
          }
          const bool canContinue =
              forward ? (nRank < maxDupTopo) : (nRank > minDupTopo);
          if (canContinue && seenStamp_[nId] != sStamp) {
            seenStamp_[nId] = sStamp;
            bfsQueue_.push_back(n);
          }
        } else {
          if (candStamp_[nId] == cStamp) {
            elimStamp_[nId] = eStamp;
          }
          if (seenStamp_[nId] != sStamp) {
            seenStamp_[nId] = sStamp;
            bfsQueue_.push_back(n);
          }
        }
      }
    }

    for (std::size_t qHead = 0; qHead < bfsQueue_.size(); ++qHead) {
      Node *cur = bfsQueue_[qHead];
      const auto &nbrs =
          forward ? cur->getOutgoingNodes() : cur->getIncomingNodes();
      for (Node *n : nbrs) {
        if (!n || removed_.count(n)) {
          continue;
        }
        const std::uint32_t nId = getOrAssignId(n);
        if (topoValid_) {
          const std::uint64_t nRank = topoRank_[nId];
          if ((forward && nRank > maxDupTopo) ||
              (!forward && nRank < minDupTopo)) {
            continue;
          }
          if (candStamp_[nId] == cStamp) {
            elimStamp_[nId] = eStamp;
          }
          const bool canContinue =
              forward ? (nRank < maxDupTopo) : (nRank > minDupTopo);
          if (canContinue && seenStamp_[nId] != sStamp) {
            seenStamp_[nId] = sStamp;
            bfsQueue_.push_back(n);
          }
        } else {
          if (candStamp_[nId] == cStamp) {
            elimStamp_[nId] = eStamp;
          }
          if (seenStamp_[nId] != sStamp) {
            seenStamp_[nId] = sStamp;
            bfsQueue_.push_back(n);
          }
        }
      }
    }

    for (std::size_t i = 0; i < candVec_.size(); ++i) {
      if (candIsDup_[i] && elimStamp_[candIds_[i]] != eStamp) {
        outCandidates.push_back(candVec_[i]);
      }
    }
  }

  Node *groupToSingleNode(const RegexRef &label,
                          const std::vector<Node *> &mergeGroup) {
    if (mergeGroup.size() <= 1) {
      return mergeGroup.empty() ? nullptr : mergeGroup.front();
    }
    mergedFlag_ = true;
    Node *merged = dag_->makeNode(label);
    if (mergeGroup.front()) {
      merged->setSubDag(mergeGroup.front()->getSubDag());
    }

    const std::uint32_t gStamp = nextStamp();
    const std::uint32_t inStamp = nextStamp();
    const std::uint32_t outStamp = nextStamp();
    for (Node *prey : mergeGroup) {
      if (prey) {
        inGroupStamp_[getOrAssignId(prey)] = gStamp;
      }
    }

    std::vector<Node *> touchedInNeighbors;
    std::vector<Node *> touchedOutNeighbors;

    for (Node *prey : mergeGroup) {
      if (!prey || prey == merged || removed_.count(prey))
        continue;
      for (Node *in : prey->getIncomingNodes()) {
        if (!in || removed_.count(in))
          continue;
        const std::uint32_t inId = getOrAssignId(in);
        if (inGroupStamp_[inId] != gStamp && seenInStamp_[inId] != inStamp) {
          seenInStamp_[inId] = inStamp;
          touchedInNeighbors.push_back(in);
        }
      }
      for (Node *out : prey->getOutgoingNodes()) {
        if (!out || removed_.count(out))
          continue;
        const std::uint32_t outId = getOrAssignId(out);
        if (inGroupStamp_[outId] != gStamp && seenOutStamp_[outId] != outStamp) {
          seenOutStamp_[outId] = outStamp;
          touchedOutNeighbors.push_back(out);
        }
      }
    }

    // Batch-strip all merged prey nodes from each touched neighbor in one scan,
    // then connect `merged` in O(1) per unique neighbor (`merged` is brand-new).
    for (Node *in : touchedInNeighbors) {
      in->removeOutgoingIf([&](const Node *n) {
        auto it = nodeToId_.find(n);
        return it != nodeToId_.end() && inGroupStamp_[it->second] == gStamp;
      });
      merged->connectIncomingUnique(in);
    }
    for (Node *out : touchedOutNeighbors) {
      out->removeIncomingIf([&](const Node *n) {
        auto it = nodeToId_.find(n);
        return it != nodeToId_.end() && inGroupStamp_[it->second] == gStamp;
      });
      merged->connectOutgoingUnique(out);
    }

    if (topoValid_) {
      std::uint64_t lo = 0;
      std::uint64_t hi = std::numeric_limits<std::uint64_t>::max();
      for (Node *in : touchedInNeighbors) {
        auto it = nodeToId_.find(in);
        if (it == nodeToId_.end()) {
          topoValid_ = false;
          break;
        }
        lo = std::max(lo, topoRank_[it->second]);
      }
      if (topoValid_) {
        for (Node *out : touchedOutNeighbors) {
          auto it = nodeToId_.find(out);
          if (it == nodeToId_.end()) {
            topoValid_ = false;
            break;
          }
          hi = std::min(hi, topoRank_[it->second]);
        }
      }
      if (topoValid_) {
        if (lo + 1 < hi) {
          const std::uint32_t mId = getOrAssignId(merged);
          topoRank_[mId] = (hi == std::numeric_limits<std::uint64_t>::max())
                               ? (lo + 1024ULL)
                               : (lo + (hi - lo) / 2);
        } else {
          topoValid_ = false;
        }
      }
    }

    for (Node *prey : mergeGroup) {
      if (!prey || prey == merged)
        continue;
      if (prey == dag_->getSink()) {
        dag_->setSink(merged);
      }
      if (prey == dag_->getSource()) {
        dag_->setSource(merged);
      }
      prey->clearEdges();
      removed_.insert(prey);
    }
    return merged;
  }

  void merge(Node *predator, Node *prey) {
    if (!predator || !prey || predator == prey || removed_.count(prey)) {
      return;
    }
    mergedFlag_ = true;

    // Remove prey from its neighbors.
    for (Node *in : prey->getIncomingNodes()) {
      in->removeOutgoing(prey);
    }
    for (Node *out : prey->getOutgoingNodes()) {
      out->removeIncoming(prey);
    }

    // Copy incoming edges to predator.
    std::unordered_set<Node *> ignore(predator->getIncomingNodes().begin(),
                                      predator->getIncomingNodes().end());
    ignore.insert(predator);
    for (Node *in : prey->getIncomingNodes()) {
      if (!removed_.count(in) && !ignore.count(in)) {
        predator->connectIncoming(in);
      }
    }

    // Copy outgoing edges to predator.
    ignore.clear();
    ignore.insert(predator->getOutgoingNodes().begin(),
                  predator->getOutgoingNodes().end());
    ignore.insert(predator);
    for (Node *out : prey->getOutgoingNodes()) {
      if (!removed_.count(out) && !ignore.count(out)) {
        predator->connectOutgoing(out);
      }
    }

    if (prey == dag_->getSink()) {
      dag_->setSink(predator);
    }
    if (prey == dag_->getSource()) {
      dag_->setSource(predator);
    }

    prey->clearEdges();
    removed_.insert(prey);
  }

  void eliminateIfEpsilon(Node *eps) {
    if (!eps || removed_.count(eps) || !eps->isEpsilon()) {
      return;
    }

    const auto &in0 = eps->getIncomingNodes();
    const auto &out0 = eps->getOutgoingNodes();
    if (in0.empty() && out0.empty()) {
      return;
    }
    // Avoid quadratic bipartite edge blowup when eliminating a high-degree join
    // epsilon node (compression is best-effort).
    if (in0.size() > 1 && out0.size() > 1 &&
        in0.size() * out0.size() > in0.size() + out0.size()) {
      return;
    }

    if (eps == dag_->getSource()) {
      if (out0.size() != 1) {
        return;
      }
      dag_->setSource(out0.front());
    } else if (eps == dag_->getSink()) {
      if (in0.size() != 1) {
        return;
      }
      dag_->setSink(in0.front());
    }

    std::vector<Node *> in(in0.begin(), in0.end());
    std::vector<Node *> out(out0.begin(), out0.end());
    for (Node *inNode : in) {
      for (Node *outNode : out) {
        inNode->connectOutgoing(outNode);
      }
    }
    for (Node *inNode : in) {
      inNode->removeOutgoing(eps);
    }
    for (Node *outNode : out) {
      outNode->removeIncoming(eps);
    }
    eps->clearEdges();
    removed_.insert(eps);
    mergedFlag_ = true;
  }

  Dag *dag_ = nullptr;
  bool mergedFlag_ = false;
  bool topoValid_ = false;
  std::uint32_t nextNodeId_ = 0;
  std::uint32_t stampCounter_ = 1;
  std::unordered_set<Node *> removed_;

  std::unordered_map<const Node *, std::uint32_t> nodeToId_;
  std::vector<std::uint64_t> topoRank_;
  std::vector<std::uint32_t> seenStamp_;
  std::vector<std::uint32_t> candStamp_;
  std::vector<std::uint32_t> elimStamp_;
  std::vector<std::uint32_t> inGroupStamp_;
  std::vector<std::uint32_t> seenInStamp_;
  std::vector<std::uint32_t> seenOutStamp_;

  std::vector<std::uint32_t> topoQueue_;
  std::vector<Node *> candVec_;
  std::vector<MergeKey<L>> candKeys_;
  std::vector<std::uint8_t> candIsDup_;
  std::vector<std::uint32_t> candIds_;
  std::vector<Node *> bfsQueue_;
  std::vector<Node *> safeCands_;
  std::unordered_map<MergeKey<L>, std::size_t, MergeKeyHash<L>, MergeKeyEq<L>>
      seenFirstIdx_;

  std::unordered_map<MergeKey<L>, std::vector<Node *>, MergeKeyHash<L>,
                     MergeKeyEq<L>>
      mergeTable_;
};

} // namespace sifa
} // namespace lotus

