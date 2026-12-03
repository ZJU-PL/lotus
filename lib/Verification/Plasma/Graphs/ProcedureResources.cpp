#include "Verification/Plasma/Graphs/ProcedureResources.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"

#include "Utils/Algorithms/PathExpressions/Regex.h"
#include "Verification/Plasma/Graphs/ProcedureGraphBuilder.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDagCompressor.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexStatUtils.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <queue>
#include <unordered_map>
#include <vector>

using namespace lotus::plasma;

namespace {

using PgNode = ProcedureGraph::Node;
using Dag = RegexDag<Transition>;
using DagNode = RegexDagNode<Transition>;
using Regex = lotus::pathexpressions::Regex<Transition>;

struct SubEdge {
  std::size_t dst;
  Transition label;
};

struct SubGraph {
  std::size_t numVerts = 0;
  std::vector<std::size_t> globalId;
  std::vector<std::vector<SubEdge>> adj;
};

struct LoopKey {
  std::vector<std::size_t> entriesGlobal;
  std::vector<std::size_t> vertsGlobal;
  bool isIrreducibleSummary = false;

  bool operator<(const LoopKey &o) const {
    if (isIrreducibleSummary != o.isIrreducibleSummary) {
      return isIrreducibleSummary < o.isIrreducibleSummary;
    }
    if (entriesGlobal != o.entriesGlobal) {
      return entriesGlobal < o.entriesGlobal;
    }
    return vertsGlobal < o.vertsGlobal;
  }
};

using LoopDagMemo = std::map<LoopKey, std::shared_ptr<const Dag>>;

void buildIrreducibleSccDag(
    Dag &dag, const SubGraph &sg, std::size_t A,
    const std::vector<std::size_t> &localToAct,
    const std::vector<std::size_t> &actToLocal,
    const std::vector<std::uint8_t> &isTarget,
    const std::vector<std::size_t> &scc,
    const std::vector<std::size_t> &sccLocalIdx,
    const std::vector<std::size_t> &entries,
    const std::vector<std::size_t> &sortedGlobalC,
    const std::function<DagNode *(std::size_t)> &getOrMakeJoin,
    const std::function<void(std::size_t, DagNode *)> &emitOutSlot,
    LoopDagMemo &loopDagMemo) {
  const std::size_t K = scc.size();
  struct BackEdge {
    std::size_t srcK;
    std::size_t dstK;
    Transition label;
  };
  struct Frame {
    std::size_t uK;
    std::size_t edgeIdx;
  };

  std::vector<std::uint8_t> color(K, 0);
  std::vector<std::uint8_t> isCut(K, 0);
  std::vector<std::vector<SubEdge>> fwdAdj(K);
  std::vector<BackEdge> backEdges;
  std::vector<std::size_t> finishOrder;
  finishOrder.reserve(K);
  std::vector<Frame> dfsStack;
  dfsStack.reserve(K);

  std::vector<std::size_t> entriesGlobal;
  entriesGlobal.reserve(entries.size());
  for (std::size_t h : entries) {
    const std::size_t hK = sccLocalIdx[h];
    isCut[hK] = 1;
    entriesGlobal.push_back(sg.globalId[actToLocal[h]]);
  }
  std::sort(entriesGlobal.begin(), entriesGlobal.end());

  Transition headerTrans{};
  bool hasHeaderTrans = false;

  for (std::size_t h : entries) {
    const std::size_t hK = sccLocalIdx[h];
    if (color[hK] != 0) {
      continue;
    }
    color[hK] = 1;
    dfsStack.push_back({hK, 0});
    while (!dfsStack.empty()) {
      Frame &top = dfsStack.back();
      const std::size_t uK = top.uK;
      const auto &uEdges = sg.adj[actToLocal[scc[uK]]];
      if (top.edgeIdx < uEdges.size()) {
        const SubEdge &e = uEdges[top.edgeIdx++];
        const std::size_t vAct = localToAct[e.dst];
        if (vAct >= A) {
          continue;
        }
        const std::size_t vK = sccLocalIdx[vAct];
        if (vK >= K) {
          continue; // exits C
        }
        if (!hasHeaderTrans) {
          headerTrans = e.label;
          hasHeaderTrans = true;
        }
        if (color[vK] == 1) {
          backEdges.push_back({uK, vK, e.label});
          isCut[vK] = 1;
        } else {
          fwdAdj[uK].push_back({vK, e.label});
          if (color[vK] == 0) {
            color[vK] = 1;
            dfsStack.push_back({vK, 0});
          }
        }
      } else {
        dfsStack.pop_back();
        color[uK] = 2;
        finishOrder.push_back(uK);
      }
    }
  }

  const LoopKey lkey{std::move(entriesGlobal), sortedGlobalC,
                     /*isIrreducibleSummary=*/true};
  std::shared_ptr<const Dag> loopDag;
  auto memoIt = loopDagMemo.find(lkey);
  if (memoIt != loopDagMemo.end()) {
    loopDag = memoIt->second;
  } else {
    auto built = std::make_shared<Dag>();
    DagNode *src = built->makeEpsilonNode();
    DagNode *sink = built->makeEpsilonNode();
    built->setSource(src);
    built->setSink(sink);

    std::vector<std::uint8_t> canReachBack(K, 0);
    for (const BackEdge &be : backEdges) {
      canReachBack[be.srcK] = 1;
    }
    for (const std::size_t uK : finishOrder) {
      if (canReachBack[uK]) {
        continue;
      }
      for (const SubEdge &e : fwdAdj[uK]) {
        if (canReachBack[e.dst]) {
          canReachBack[uK] = 1;
          break;
        }
      }
    }

    std::vector<DagNode *> inNodes(K, nullptr);
    for (auto it = finishOrder.rbegin(); it != finishOrder.rend(); ++it) {
      const std::size_t uK = *it;
      if (!canReachBack[uK]) {
        continue;
      }
      inNodes[uK] = built->makeEpsilonNode();
      if (isCut[uK]) {
        src->connectOutgoing(inNodes[uK]);
      }
    }
    for (auto it = finishOrder.rbegin(); it != finishOrder.rend(); ++it) {
      const std::size_t uK = *it;
      DagNode *uNode = inNodes[uK];
      if (!uNode) {
        continue;
      }
      for (const SubEdge &e : fwdAdj[uK]) {
        DagNode *vNode = inNodes[e.dst];
        if (!vNode) {
          continue;
        }
        DagNode *lit = built->makeNode(Regex::literal(e.label));
        uNode->connectOutgoing(lit);
        lit->connectOutgoing(vNode);
      }
    }

    DagNode *marker =
        built->makeNode(Regex::literal(Transition::makeMarker(1, nullptr)));
    if (backEdges.empty()) {
      DagNode *empty = built->makeEmptySetNode();
      src->connectOutgoing(empty);
      empty->connectOutgoing(marker);
    } else {
      DagNode *preSink = built->makeEpsilonNode();
      for (const BackEdge &be : backEdges) {
        DagNode *bSrc = inNodes[be.srcK];
        if (!bSrc) {
          continue;
        }
        DagNode *lit = built->makeNode(Regex::literal(be.label));
        bSrc->connectOutgoing(lit);
        lit->connectOutgoing(preSink);
      }
      preSink->connectOutgoing(marker);
    }
    marker->connectOutgoing(sink);

    RegexDagCompressor<Transition> comp;
    comp.compress(*built);
    loopDag = built;
    loopDagMemo.emplace(lkey, loopDag);
  }

  DagNode *starNode = dag.makeNode(Regex::star(Regex::literal(headerTrans)));
  starNode->setSubDag(std::move(loopDag));
  for (const std::size_t h : entries) {
    getOrMakeJoin(h)->connectOutgoing(starNode);
  }

  std::vector<std::uint8_t> canReachExit(K, 0);
  for (std::size_t k = 0; k < K; ++k) {
    const std::size_t locU = actToLocal[scc[k]];
    if (isTarget[locU]) {
      canReachExit[k] = 1;
      continue;
    }
    for (const SubEdge &e : sg.adj[locU]) {
      const std::size_t vAct = localToAct[e.dst];
      if (vAct < A && sccLocalIdx[vAct] >= K) {
        canReachExit[k] = 1;
        break;
      }
    }
  }
  for (const std::size_t uK : finishOrder) {
    if (canReachExit[uK]) {
      continue;
    }
    for (const SubEdge &e : fwdAdj[uK]) {
      if (canReachExit[e.dst]) {
        canReachExit[uK] = 1;
        break;
      }
    }
  }

  std::vector<DagNode *> postNodes(K, nullptr);
  for (auto it = finishOrder.rbegin(); it != finishOrder.rend(); ++it) {
    const std::size_t uK = *it;
    if (!canReachExit[uK]) {
      continue;
    }
    postNodes[uK] = dag.makeEpsilonNode();
    if (isCut[uK]) {
      starNode->connectOutgoing(postNodes[uK]);
    }
  }
  for (auto it = finishOrder.rbegin(); it != finishOrder.rend(); ++it) {
    const std::size_t uK = *it;
    DagNode *uPost = postNodes[uK];
    if (!uPost) {
      continue;
    }
    for (const SubEdge &e : fwdAdj[uK]) {
      DagNode *vPost = postNodes[e.dst];
      if (!vPost) {
        continue;
      }
      DagNode *lit = dag.makeNode(Regex::literal(e.label));
      uPost->connectOutgoing(lit);
      lit->connectOutgoing(vPost);
    }
    const std::size_t u = scc[uK];
    const std::size_t locU = actToLocal[u];
    if (isTarget[locU]) {
      emitOutSlot(u, uPost);
    }
    for (const SubEdge &e : sg.adj[locU]) {
      const std::size_t vAct = localToAct[e.dst];
      if (vAct < A && sccLocalIdx[vAct] >= K) {
        DagNode *lit = dag.makeNode(Regex::literal(e.label));
        uPost->connectOutgoing(lit);
        lit->connectOutgoing(getOrMakeJoin(vAct));
      }
    }
  }
}

void buildSubgraphDag(Dag &dag, const SubGraph &sg, std::size_t localStart,
                      DagNode *entryDagNode,
                      const std::vector<std::uint8_t> &isTarget,
                      std::vector<DagNode *> &outSlots,
                      LoopDagMemo &loopDagMemo,
                      unsigned irreducibleDepth = 0) {
  const std::size_t M = sg.numVerts;
  outSlots.assign(M, nullptr);
  if (M == 0 || localStart >= M || !entryDagNode) {
    return;
  }

  // Forward reachability from localStart.
  std::vector<std::uint8_t> fwd(M, 0);
  std::queue<std::size_t> q;
  fwd[localStart] = 1;
  q.push(localStart);
  while (!q.empty()) {
    const std::size_t u = q.front();
    q.pop();
    for (const SubEdge &e : sg.adj[u]) {
      if (!fwd[e.dst]) {
        fwd[e.dst] = 1;
        q.push(e.dst);
      }
    }
  }

  // Backward reachability from requested targets inside fwd.
  std::vector<std::vector<std::size_t>> revAdj(M);
  std::vector<std::uint8_t> bwd(M, 0);
  for (std::size_t u = 0; u < M; ++u) {
    if (!fwd[u]) {
      continue;
    }
    if (isTarget[u]) {
      bwd[u] = 1;
      q.push(u);
    }
    for (const SubEdge &e : sg.adj[u]) {
      if (fwd[e.dst]) {
        revAdj[e.dst].push_back(u);
      }
    }
  }
  while (!q.empty()) {
    const std::size_t v = q.front();
    q.pop();
    for (const std::size_t u : revAdj[v]) {
      if (!bwd[u]) {
        bwd[u] = 1;
        q.push(u);
      }
    }
  }

  if (!bwd[localStart]) {
    return;
  }

  // Compact to active vertices [0..A-1] with bwd[u] == 1 (all reachable from
  // localStart).
  std::vector<std::size_t> actToLocal;
  std::vector<std::size_t> localToAct(M, M);
  for (std::size_t u = 0; u < M; ++u) {
    if (bwd[u]) {
      localToAct[u] = actToLocal.size();
      actToLocal.push_back(u);
    }
  }
  const std::size_t A = actToLocal.size();
  const std::size_t actStart = localToAct[localStart];

  // Iterative Tarjan SCC decomposition over [0..A-1] starting from actStart.
  std::vector<int> dfn(A, -1);
  std::vector<int> low(A, 0);
  std::vector<std::uint8_t> onStack(A, 0);
  std::vector<std::size_t> tarjanStack;
  tarjanStack.reserve(A);
  std::vector<std::vector<std::size_t>> revTopoSccs;
  int nextDfn = 0;

  struct Frame {
    std::size_t u;
    std::size_t edgeIdx;
  };
  std::vector<Frame> callStack;
  callStack.reserve(A);

  dfn[actStart] = low[actStart] = nextDfn++;
  tarjanStack.push_back(actStart);
  onStack[actStart] = 1;
  callStack.push_back({actStart, 0});

  while (!callStack.empty()) {
    Frame &top = callStack.back();
    const std::size_t u = top.u;
    const auto &uEdges = sg.adj[actToLocal[u]];
    if (top.edgeIdx < uEdges.size()) {
      const std::size_t dstLocal = uEdges[top.edgeIdx].dst;
      ++top.edgeIdx;
      const std::size_t v = localToAct[dstLocal];
      if (v >= A) {
        continue;
      }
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
        revTopoSccs.push_back(std::move(scc));
      }
    }
  }

  std::vector<DagNode *> afterEntry(A, nullptr);
  afterEntry[actStart] = entryDagNode;
  auto getOrMakeJoin = [&](std::size_t actU) -> DagNode * {
    if (!afterEntry[actU]) {
      afterEntry[actU] = dag.makeEpsilonNode();
    }
    return afterEntry[actU];
  };
  auto emitOutSlot = [&](std::size_t actU, DagNode *srcDag) {
    const std::size_t locU = actToLocal[actU];
    if (!outSlots[locU]) {
      outSlots[locU] = dag.makeEpsilonNode();
    }
    srcDag->connectOutgoing(outSlots[locU]);
  };

  std::vector<std::size_t> sccLocalIdx(A, A);

  // Process SCCs in topological order (reverse of Tarjan emission order).
  for (auto sccIt = revTopoSccs.rbegin(); sccIt != revTopoSccs.rend(); ++sccIt) {
    const std::vector<std::size_t> &scc = *sccIt;
    bool hasInternalCycle = scc.size() > 1;
    if (!hasInternalCycle && scc.size() == 1) {
      const std::size_t u = scc[0];
      const std::size_t locU = actToLocal[u];
      for (const SubEdge &e : sg.adj[locU]) {
        if (localToAct[e.dst] == u) {
          hasInternalCycle = true;
          break;
        }
      }
    }

    if (!hasInternalCycle) {
      const std::size_t u = scc[0];
      const std::size_t locU = actToLocal[u];
      DagNode *cur = getOrMakeJoin(u);
      if (isTarget[locU]) {
        outSlots[locU] = cur;
      }
      for (const SubEdge &e : sg.adj[locU]) {
        const std::size_t dstAct = localToAct[e.dst];
        if (dstAct >= A) {
          continue;
        }
        DagNode *lit = dag.makeNode(Regex::literal(e.label));
        cur->connectOutgoing(lit);
        lit->connectOutgoing(getOrMakeJoin(dstAct));
      }
      continue;
    }

    // Nontrivial SCC C: collect entries (actStart or nodes reached from
    // earlier SCCs) and index vertices of C locally [0..K-1].
    const std::size_t K = scc.size();
    std::vector<std::size_t> entries;
    for (std::size_t k = 0; k < K; ++k) {
      const std::size_t u = scc[k];
      sccLocalIdx[u] = k;
      if (u == actStart || afterEntry[u] != nullptr) {
        entries.push_back(u);
      }
    }

    // Deterministic order of sorted global vertices in C for memoizing loop
    // DAGs across enclosing levels.
    std::vector<std::size_t> sortedGlobalC;
    sortedGlobalC.reserve(K);
    for (std::size_t u : scc) {
      sortedGlobalC.push_back(sg.globalId[actToLocal[u]]);
    }
    std::sort(sortedGlobalC.begin(), sortedGlobalC.end());

    // Multi-entry irreducible SCCs inside already-irreducible regions, or with
    // high entry fan-in / large body size, would trigger exponential recursive
    // decomposition if each entry peeled independently. Summarize them in one
    // O(K + |E_C|) DFS-cut loop DAG + exit DAG instead.
    if (entries.size() > 1 &&
        (irreducibleDepth >= 1 || entries.size() > 4 || K > 32)) {
      buildIrreducibleSccDag(dag, sg, A, localToAct, actToLocal, isTarget, scc,
                             sccLocalIdx, entries, sortedGlobalC, getOrMakeJoin,
                             emitOutSlot, loopDagMemo);
      for (std::size_t u : scc) {
        sccLocalIdx[u] = A;
      }
      continue;
    }

    const unsigned nextIrreducibleDepth =
        (entries.size() > 1) ? (irreducibleDepth + 1) : irreducibleDepth;

    for (const std::size_t h : entries) {
      const std::size_t hK = sccLocalIdx[h];

      SubGraph bodySg;
      bodySg.numVerts = K;
      bodySg.globalId.resize(K);
      bodySg.adj.resize(K);
      for (std::size_t k = 0; k < K; ++k) {
        bodySg.globalId[k] = sg.globalId[actToLocal[scc[k]]];
      }

      struct BackEdge {
        std::size_t srcK;
        Transition label;
      };
      std::vector<BackEdge> backEdges;
      Transition headerTrans{};
      bool hasHeaderTrans = false;

      for (std::size_t k = 0; k < K; ++k) {
        const std::size_t u = scc[k];
        const std::size_t locU = actToLocal[u];
        for (const SubEdge &e : sg.adj[locU]) {
          const std::size_t vAct = localToAct[e.dst];
          if (vAct >= A) {
            continue;
          }
          const std::size_t vK = sccLocalIdx[vAct];
          if (vK >= K) {
            continue; // exits C
          }
          if (u == h && !hasHeaderTrans) {
            headerTrans = e.label;
            hasHeaderTrans = true;
          }
          if (vK == hK) {
            backEdges.push_back({k, e.label});
          } else {
            bodySg.adj[k].push_back({vK, e.label});
          }
        }
      }

      if (!hasHeaderTrans && !backEdges.empty()) {
        headerTrans = backEdges.front().label;
        hasHeaderTrans = true;
      }

      const LoopKey lkey{{sg.globalId[actToLocal[h]]}, sortedGlobalC,
                         /*isIrreducibleSummary=*/false};
      std::shared_ptr<const Dag> loopDag;
      auto memoIt = loopDagMemo.find(lkey);
      if (memoIt != loopDagMemo.end()) {
        loopDag = memoIt->second;
      } else {
        auto built = std::make_shared<Dag>();
        DagNode *src = built->makeEpsilonNode();
        DagNode *sink = built->makeEpsilonNode();
        built->setSource(src);
        built->setSink(sink);

        std::vector<std::uint8_t> backIsTarget(K, 0);
        for (const BackEdge &be : backEdges) {
          backIsTarget[be.srcK] = 1;
        }
        std::vector<DagNode *> backOut;
        buildSubgraphDag(*built, bodySg, hK, src, backIsTarget, backOut,
                         loopDagMemo, nextIrreducibleDepth);

        DagNode *preSink = built->makeEpsilonNode();
        for (const BackEdge &be : backEdges) {
          DagNode *bSrc = backOut[be.srcK];
          if (!bSrc) {
            continue;
          }
          DagNode *lit = built->makeNode(Regex::literal(be.label));
          bSrc->connectOutgoing(lit);
          lit->connectOutgoing(preSink);
        }
        DagNode *marker = built->makeNode(
            Regex::literal(Transition::makeMarker(1, nullptr)));
        preSink->connectOutgoing(marker);
        marker->connectOutgoing(sink);

        RegexDagCompressor<Transition> comp;
        comp.compress(*built);
        loopDag = built;
        loopDagMemo.emplace(lkey, loopDag);
      }

      DagNode *starNode = dag.makeNode(Regex::star(Regex::literal(headerTrans)));
      starNode->setSubDag(std::move(loopDag));
      getOrMakeJoin(h)->connectOutgoing(starNode);

      // Paths from h after 0+ loop iterations to internal targets and exit edges.
      std::vector<std::uint8_t> exitIsTarget(K, 0);
      bool anyExitOrTarget = false;
      for (std::size_t k = 0; k < K; ++k) {
        const std::size_t u = scc[k];
        const std::size_t locU = actToLocal[u];
        if (isTarget[locU]) {
          exitIsTarget[k] = 1;
          anyExitOrTarget = true;
          continue;
        }
        for (const SubEdge &e : sg.adj[locU]) {
          const std::size_t vAct = localToAct[e.dst];
          if (vAct < A && sccLocalIdx[vAct] >= K) {
            exitIsTarget[k] = 1;
            anyExitOrTarget = true;
            break;
          }
        }
      }

      if (anyExitOrTarget) {
        std::vector<DagNode *> exitOut;
        buildSubgraphDag(dag, bodySg, hK, starNode, exitIsTarget, exitOut,
                         loopDagMemo, nextIrreducibleDepth);
        for (std::size_t k = 0; k < K; ++k) {
          DagNode *uOut = exitOut[k];
          if (!uOut) {
            continue;
          }
          const std::size_t u = scc[k];
          const std::size_t locU = actToLocal[u];
          if (isTarget[locU]) {
            emitOutSlot(u, uOut);
          }
          for (const SubEdge &e : sg.adj[locU]) {
            const std::size_t vAct = localToAct[e.dst];
            if (vAct < A && sccLocalIdx[vAct] >= K) {
              DagNode *lit = dag.makeNode(Regex::literal(e.label));
              uOut->connectOutgoing(lit);
              lit->connectOutgoing(getOrMakeJoin(vAct));
            }
          }
        }
      }
    }

    for (std::size_t u : scc) {
      sccLocalIdx[u] = A;
    }
  }
}

struct PendingTarget {
  bool validNode = false;
  PgNode node = nullptr;
  llvm::BasicBlock *markBlock = nullptr;
  DagNode **slot = nullptr;
};

DagNode *attachMarker(Dag &dag, DagNode *pred, llvm::BasicBlock *markBlock,
                      std::uint32_t markerId) {
  DagNode *marker = dag.makeNode(
      Regex::literal(Transition::makeMarker(markerId, markBlock)));
  if (pred) {
    pred->connectOutgoing(marker);
  } else {
    DagNode *empty = dag.makeEmptySetNode();
    dag.getSource()->connectOutgoing(empty);
    empty->connectOutgoing(marker);
  }
  marker->connectOutgoing(dag.getSink());
  return marker;
}

void buildProcedureDag(PlasmaStats &stats, const ProcedureGraph &pg,
                       std::vector<PendingTarget> &pending, Dag &outDag) {
  stats.start(PlasmaStats::Key::REGEX_TO_DAG_TIME);
  outDag = Dag{};
  DagNode *src = outDag.makeEpsilonNode();
  DagNode *sink = outDag.makeEpsilonNode();
  outDag.setSource(src);
  outDag.setSink(sink);

  const auto &G = pg.graph();
  std::vector<PgNode> idxToNode;
  if (const auto *orderedNodes = G.getOrderedNodes()) {
    idxToNode = *orderedNodes;
  } else {
    const auto &raw = G.getNodes();
    idxToNode.assign(raw.begin(), raw.end());
  }

  const std::size_t N = idxToNode.size();
  std::unordered_map<PgNode, std::size_t> nodeToIdx;
  nodeToIdx.reserve(N);
  for (std::size_t i = 0; i < N; ++i) {
    nodeToIdx.emplace(idxToNode[i], i);
  }

  SubGraph rootSg;
  rootSg.numVerts = N;
  rootSg.globalId.resize(N);
  rootSg.adj.resize(N);
  for (std::size_t i = 0; i < N; ++i) {
    rootSg.globalId[i] = i;
  }
  auto addPgEdge = [&](const auto &edge) {
    auto itS = nodeToIdx.find(edge->getSource());
    auto itT = nodeToIdx.find(edge->getTarget());
    if (itS != nodeToIdx.end() && itT != nodeToIdx.end()) {
      rootSg.adj[itS->second].push_back({itT->second, edge->getLabel()});
    }
  };
  if (const auto *orderedEdges = G.getOrderedEdges()) {
    for (const auto &edge : *orderedEdges) {
      addPgEdge(edge);
    }
  } else {
    for (const auto &edge : G.getEdges()) {
      addPgEdge(edge);
    }
  }

  std::vector<std::uint8_t> isTarget(N, 0);
  for (const PendingTarget &pt : pending) {
    if (pt.validNode) {
      auto it = nodeToIdx.find(pt.node);
      if (it != nodeToIdx.end()) {
        isTarget[it->second] = 1;
      }
    }
  }

  std::vector<DagNode *> outSlots(N, nullptr);
  auto entryIt = nodeToIdx.find(pg.getEntryNode());
  if (entryIt != nodeToIdx.end()) {
    LoopDagMemo loopDagMemo;
    buildSubgraphDag(outDag, rootSg, entryIt->second, src, isTarget, outSlots,
                     loopDagMemo);
  }

  std::uint32_t nextMarkerId = 1;
  for (PendingTarget &pt : pending) {
    DagNode *pred = nullptr;
    if (pt.validNode) {
      auto it = nodeToIdx.find(pt.node);
      if (it != nodeToIdx.end()) {
        pred = outSlots[it->second];
      }
    }
    *pt.slot = attachMarker(outDag, pred, pt.markBlock, nextMarkerId++);
  }
  stats.stop(PlasmaStats::Key::REGEX_TO_DAG_TIME);

  compress(stats, outDag);
}

} // namespace

ProcedureResources::ProcedureResources(
    PlasmaStats &stats, const llvm::Function &F,
    const std::vector<llvm::BasicBlock *> &lois) {
  ProcedureGraphBuilder builder(stats, F);
  ProcedureGraph pg =
      builder.graphOfProcedure(lois, /*restrictToReachable=*/true);

  std::vector<RegexDagNode<Transition> *> loiMarkers(lois.size(), nullptr);
  RegexDagNode<Transition> *exitMarker = nullptr;

  // Distinguish missing LOI nodes (nullptr) from EXIT sentinel (nullptr).
  std::vector<PendingTarget> pending;
  pending.reserve(lois.size() + 1);
  for (std::size_t i = 0; i < lois.size(); ++i) {
    llvm::BasicBlock *loi = lois[i];
    PgNode loiNode = loi ? pg.getBlockEntryNode(*loi) : nullptr;
    const bool valid = loiNode != nullptr && pg.graph().getNodes().count(loiNode);
    pending.push_back({valid, loiNode, loi, &loiMarkers[i]});
  }
  PgNode exitNode = pg.getExitNode();
  const bool exitValid = pg.graph().getNodes().count(exitNode) > 0;
  pending.push_back({exitValid, exitNode, nullptr, &exitMarker});

  buildProcedureDag(stats, pg, pending, regexDag_);

  for (auto *m : loiMarkers) {
    overlayToLois_.addInclusive(m);
    overlayToLoisAndReturn_.addInclusive(m);
    overlayToLoisAndEnterCalls_.addInclusive(m);
  }

  overlayToReturn_.addInclusive(exitMarker);
  overlayToLoisAndReturn_.addInclusive(exitMarker);
}

ProcedureResources::ProcedureResources(
    PlasmaStats &stats, const llvm::Function &F,
    const std::vector<llvm::BasicBlock *> &lois,
    const std::vector<const llvm::Function *> &enterCallsOfInterest) {
  ProcedureGraphBuilder builder(stats, F);
  ProcedureGraph pg = builder.graphOfProcedure(lois, enterCallsOfInterest,
                                               /*restrictToReachable=*/true);

  std::vector<RegexDagNode<Transition> *> loiMarkers(lois.size(), nullptr);
  RegexDagNode<Transition> *exitMarker = nullptr;
  std::vector<RegexDagNode<Transition> *> enterCallMarkers;
  std::vector<const llvm::Function *> activeEnterCallees;
  for (const llvm::Function *callee : enterCallsOfInterest) {
    if (!callee || callee->isDeclaration() || callee->empty()) {
      continue;
    }
    auto *calleeEntry =
        const_cast<llvm::BasicBlock *>(&callee->getEntryBlock());
    auto *calleeEntryNode = pg.getBlockEntryNode(*calleeEntry);
    if (!calleeEntryNode) {
      continue;
    }
    activeEnterCallees.push_back(callee);
  }
  enterCallMarkers.assign(activeEnterCallees.size(), nullptr);

  std::vector<PendingTarget> pending;
  pending.reserve(lois.size() + 1 + activeEnterCallees.size());
  for (std::size_t i = 0; i < lois.size(); ++i) {
    llvm::BasicBlock *loi = lois[i];
    PgNode loiNode = loi ? pg.getBlockEntryNode(*loi) : nullptr;
    const bool valid = loiNode != nullptr && pg.graph().getNodes().count(loiNode);
    pending.push_back({valid, loiNode, loi, &loiMarkers[i]});
  }
  PgNode exitNode = pg.getExitNode();
  const bool exitValid = pg.graph().getNodes().count(exitNode) > 0;
  pending.push_back({exitValid, exitNode, nullptr, &exitMarker});
  for (std::size_t i = 0; i < activeEnterCallees.size(); ++i) {
    auto *calleeEntry = const_cast<llvm::BasicBlock *>(
        &activeEnterCallees[i]->getEntryBlock());
    PgNode calleeEntryNode = pg.getBlockEntryNode(*calleeEntry);
    const bool valid =
        calleeEntryNode != nullptr && pg.graph().getNodes().count(calleeEntryNode);
    pending.push_back(
        {valid, calleeEntryNode, calleeEntry, &enterCallMarkers[i]});
  }

  buildProcedureDag(stats, pg, pending, regexDag_);

  for (auto *m : loiMarkers) {
    overlayToLois_.addInclusive(m);
  }

  overlayToReturn_.addInclusive(exitMarker);

  for (auto *m : loiMarkers) {
    overlayToLoisAndReturn_.addInclusive(m);
  }
  overlayToLoisAndReturn_.addInclusive(exitMarker);
  for (auto *m : enterCallMarkers) {
    overlayToLoisAndReturn_.addExclusive(m);
  }

  // overlayToLoisAndEnterCalls_: LOI markers (inclusive) + enter-call markers
  // (exclusive). Does NOT include the EXIT marker — the interpreter stops at
  // call sites rather than propagating through to return.
  for (auto *m : loiMarkers) {
    overlayToLoisAndEnterCalls_.addInclusive(m);
  }
  for (auto *m : enterCallMarkers) {
    overlayToLoisAndEnterCalls_.addExclusive(m);
  }
}

const RegexDag<Transition> &ProcedureResources::getRegexDag() const {
  return regexDag_;
}
const BackwardClosedOverlay<Transition> &
ProcedureResources::getDagOverlayPathToLois() const {
  return overlayToLois_;
}
const BackwardClosedOverlay<Transition> &
ProcedureResources::getDagOverlayPathToReturn() const {
  return overlayToReturn_;
}
const BackwardClosedOverlay<Transition> &
ProcedureResources::getDagOverlayPathToLoisAndReturn() const {
  return overlayToLoisAndReturn_;
}
const BackwardClosedOverlay<Transition> &
ProcedureResources::getDagOverlayPathToLoisAndEnterCalls() const {
  return overlayToLoisAndEnterCalls_;
}

template class lotus::plasma::RegexDag<lotus::plasma::Transition>;
template class lotus::plasma::RegexDagNode<lotus::plasma::Transition>;
template class lotus::plasma::BackwardClosedOverlay<lotus::plasma::Transition>;
