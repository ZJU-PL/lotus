/**
 * @file StaticVectorClockMHP.cpp
 * @brief Implementation of the static vector clock based MHP analysis (CGO 1).
 */

#include "Concurrency/MHP/StaticVectorClockMHP.h"

#include "Concurrency/Core/ConcurrencyContext.h"

#include <algorithm>
#include <deque>
#include <set>
#include <tuple>
#include <unordered_set>

#include <llvm/Analysis/CFG.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using namespace mhp;

namespace {
bool isOnlyUsedInVTableOrTypeInfo(const Function &func) {
  bool sawNonCallUse = false;
  std::deque<const Value *> worklist;
  std::unordered_set<const Value *> visited;
  for (const Use &u : func.uses()) {
    const User *user = u.getUser();
    if (const auto *cb = dyn_cast<CallBase>(user)) {
      if (cb->isCallee(&u)) {
        continue;
      }
    }
    sawNonCallUse = true;
    if (visited.insert(user).second) {
      worklist.push_back(user);
    }
  }
  if (!sawNonCallUse) {
    return true;
  }
  while (!worklist.empty()) {
    const Value *cur = worklist.front();
    worklist.pop_front();
    if (const auto *gv = dyn_cast<GlobalVariable>(cur)) {
      StringRef name = gv->getName();
      if (name.startswith("_ZTV") || name.startswith("_ZTI") ||
          name.startswith("_ZTC") || name.startswith("_ZTS")) {
        continue;
      }
      return false;
    }
    if (isa<ConstantAggregate>(cur) || isa<ConstantExpr>(cur)) {
      if (cur->use_empty()) {
        return false;
      }
      for (const User *u : cur->users()) {
        if (visited.insert(u).second) {
          worklist.push_back(u);
        }
      }
      continue;
    }
    return false;
  }
  return true;
}

bool isLikelyThreadEntryCandidate(const Function &func,
                                  bool pthreadOnlyForks = false) {
  if (func.isDeclaration() || func.arg_size() > 1) {
    return false;
  }
  if (isOnlyUsedInVTableOrTypeInfo(func)) {
    return false;
  }
  if (pthreadOnlyForks) {
    if (func.arg_size() != 1) {
      return false;
    }
    return func.getFunctionType()->getParamType(0)->isPointerTy() &&
           func.getReturnType()->isPointerTy();
  }
  if (func.arg_size() == 1 &&
      !func.getFunctionType()->getParamType(0)->isPointerTy()) {
    return false;
  }
  Type *retTy = func.getReturnType();
  return retTy->isPointerTy() || retTy->isVoidTy() || retTy->isIntegerTy();
}
} // namespace

StaticVectorClockMHP::StaticVectorClockMHP(Module &module)
    : m_module(module), m_context(nullptr),
      m_thread_api(ThreadAPI::getThreadAPI()) {
  m_tfg = std::make_unique<ThreadFlowGraph>();
}

StaticVectorClockMHP::StaticVectorClockMHP(
    concurrency::ConcurrencyContext &context)
    : m_module(context.getModule()), m_context(&context),
      m_thread_api(context.getThreadAPI()) {
  m_tfg = std::make_unique<ThreadFlowGraph>();
}

void StaticVectorClockMHP::analyze() {
  m_ctx_to_stid.clear();
  m_static_threads.clear();
  m_sync_node_to_static_nodes.clear();
  m_inst_to_static_nodes.clear();
  m_static_node_predecessors.clear();
  m_static_node_successors.clear();
  m_static_node_keys.clear();
  m_static_node_clocks.clear();
  m_mhp_pairs.clear();
  m_thread_instruction_cache.clear();
  m_parallel_instruction_cache.clear();
  m_reachable_node_ids.clear();
  m_static_node_to_id.clear();
  m_static_node_by_id.clear();
  m_ret_to_call.clear();
  m_inst_to_thread.clear();
  m_thread_fork_sites.clear();
  m_thread_parents.clear();
  m_thread_children.clear();
  m_fork_to_thread.clear();
  m_join_to_thread.clear();
  m_detached_threads.clear();
  m_pthread_value_to_threads.clear();
  m_thread_to_pthread_value.clear();
  m_visited_functions_by_thread.clear();
  m_active_call_stack_by_thread.clear();
  m_condvar_signals.clear();
  m_condvar_waits.clear();
  m_barrier_waits.clear();
  m_barrier_phase_by_thread.clear();
  m_pending_split_barrier_phase_by_thread.clear();
  m_barrier_expected_counts.clear();
  m_uncertain_barrier_counts.clear();
  m_multi_instance_threads.clear();
  m_cuda_kernel_threads.clear();
  m_pending_joins.clear();
  m_pending_detaches.clear();
  m_thread_entry_candidates.clear();
  m_has_unresolved_fork = false;
  m_module_may_spawn_threads =
      m_context
          ? m_context->hasPotentialThreadCreation()
          : concurrency::ConcurrencyContext::moduleHasPotentialThreadCreation(
                m_module, m_thread_api);
  m_next_thread_id = 1;
  m_post_dom_cache.clear();
  if (m_context) {
    m_conservative_mhp = std::make_unique<MHPAnalysis>(*m_context);
  } else {
    m_conservative_mhp = std::make_unique<MHPAnalysis>(m_module);
  }
  if (m_enable_lockset) {
    m_conservative_mhp->enableLockSetAnalysis();
  }
  m_conservative_mhp->analyze();
  m_tfg = std::make_unique<ThreadFlowGraph>();
  if (m_conservative_mhp->isSingleMainThreadOnly()) {
    return;
  }
  if (m_context) {
    m_call_graph = &m_context->getCallGraph();
    m_thread_multiplicity = &m_context->getThreadMultiplicity();
  } else {
    m_owned_call_graph = std::make_unique<CallGraph>(m_module);
    m_call_graph = m_owned_call_graph.get();
    m_owned_thread_multiplicity =
        std::make_unique<concurrency::ThreadMultiplicityAnalysis>(m_module,
                                                                  m_call_graph);
    m_thread_multiplicity = m_owned_thread_multiplicity.get();
  }
  m_join_target_analysis = std::make_unique<JoinTargetAnalysis>(
      m_module,
      m_context ? m_context->getOrCreateAliasAnalysis()
                : (m_conservative_mhp ? m_conservative_mhp->getAliasAnalysis()
                                      : nullptr));
  buildThreadFlowGraph();
  buildStaticThreads();
  buildStaticEdges();
  computeReachabilityPerStaticThread();
  initializeNodeClocks();
  computeStaticVectorClocks();
  computeMHPPairs();
}

// === StaticVectorClock helpers =============================================

bool StaticVectorClockMHP::StaticVectorClock::mergeFrom(
    const StaticVectorClock &other) {
  bool changed = false;
  for (const auto &kv : other.entries) {
    auto &dest = entries[kv.first];
    for (const auto &elem : kv.second) {
      changed |= dest.insert(elem).second;
    }
  }
  return changed;
}

bool StaticVectorClockMHP::StaticVectorClock::leq(
    const StaticVectorClock &other) const {
  for (const auto &kv : entries) {
    auto it = other.entries.find(kv.first);
    if (it == other.entries.end()) {
      if (!kv.second.empty())
        return false;
      continue;
    }
    const auto &rhs = it->second;
    for (const auto &elem : kv.second) {
      if (rhs.find(elem) == rhs.end())
        return false;
    }
  }
  return true;
}

StaticVectorClockMHP::StaticVectorClock
StaticVectorClockMHP::initialClockFor(const StaticThread &st) const {
  StaticVectorClock init;
  init.entries[st.id].insert({LogicClockElem::Kind::Start, 0});
  // Paper: SV = {T_main → {S}, T → {⊤}} for others. ⊤ = not yet started.
  LogicClockElem::Kind otherKind = LogicClockElem::Kind::Top;
  for (const auto &s : m_static_threads) {
    if (s.id != st.id)
      init.entries[s.id].insert({otherKind, 0});
  }
  return init;
}

StaticThreadID StaticVectorClockMHP::getOrCreateStaticThread(
    const Context &ctx, ThreadID base_tid, const SyncNode *entry) {
  auto it = m_ctx_to_stid.find(ctx);
  if (it != m_ctx_to_stid.end())
    return it->second;

  StaticThreadID new_id = m_static_threads.size();
  StaticThread st;
  st.id = new_id;
  st.ctx = ctx;
  st.base_tid = base_tid;
  st.entry = entry;
  m_static_threads.push_back(st);
  m_ctx_to_stid[ctx] = new_id;
  return new_id;
}

void StaticVectorClockMHP::buildStaticThreads() {
  m_static_threads.clear();
  m_ctx_to_stid.clear();
  m_sync_node_to_static_nodes.clear();
  m_inst_to_static_nodes.clear();
  m_static_node_predecessors.clear();
  m_static_node_successors.clear();
  m_static_node_keys.clear();
  m_static_node_clocks.clear();
  m_static_node_to_id.clear();
  m_static_node_by_id.clear();

  if (!m_tfg)
    return;

  const SyncNode *main_entry = m_tfg->getThreadEntryNode(0);
  Context root;
  root.call_sites.clear();
  root.fork_sites.clear();
  StaticThreadID root_id = getOrCreateStaticThread(root, 0, main_entry);

  using WorkItem =
      std::tuple<StaticThreadID, const SyncNode *, std::vector<size_t>>;
  std::deque<WorkItem> worklist;
  worklist.push_back({root_id, main_entry, {}});

  using VisitKey = std::tuple<StaticThreadID, const SyncNode *, CallString>;
  std::set<VisitKey> visited;
  while (!worklist.empty()) {
    StaticThreadID stid;
    const SyncNode *node;
    std::vector<size_t> call_sites;
    std::tie(stid, node, call_sites) = worklist.front();
    worklist.pop_front();

    if (!node || !visited.insert({stid, node, call_sites}).second)
      continue;

    StaticThread &st = m_static_threads[stid];
    StaticNodeKey key{node, stid, call_sites};
    if (!m_static_node_to_id.count(key)) {
      const size_t static_node_id = m_static_node_by_id.size();
      m_static_node_to_id[key] = static_node_id;
      m_static_node_by_id.push_back(key);
      st.nodes.push_back(key);
      m_static_node_keys.push_back(key);
      m_sync_node_to_static_nodes[node].push_back(key);
      if (const Instruction *inst = node->getInstruction()) {
        m_inst_to_static_nodes[inst].push_back(key);
      }
    }

    for (SyncNode *succ : node->getSuccessors()) {
      EdgeKind kind = m_tfg->getEdgeKind(node, succ).value_or(EdgeKind::Control);
      std::vector<size_t> new_call_sites = call_sites;
      if (kind == EdgeKind::Call) {
        if (new_call_sites.size() >= kCallContextLimit)
          new_call_sites.erase(new_call_sites.begin());
        new_call_sites.push_back(node->getNodeID());
      } else if (kind == EdgeKind::Ret) {
        if (!new_call_sites.empty())
          new_call_sites.pop_back();
      }
      if (succ->getThreadID() == st.base_tid) {
        worklist.push_back({stid, succ, new_call_sites});
      } else if (kind == EdgeKind::Create) {
        Context child_ctx;
        child_ctx.call_sites = call_sites;
        child_ctx.fork_sites = st.ctx.fork_sites;
        child_ctx.fork_sites.push_back(node->getNodeID());
        StaticThreadID child_stid =
            getOrCreateStaticThread(child_ctx, succ->getThreadID(), succ);
        worklist.push_back({child_stid, succ, {}});
      }
    }
  }
}

void StaticVectorClockMHP::buildStaticEdges() {
  m_static_node_predecessors.clear();
  m_static_node_successors.clear();

  auto pushUnique = [](StaticNodeList &list, const StaticNodeKey &key) {
    if (std::find(list.begin(), list.end(), key) == list.end()) {
      list.push_back(key);
    }
  };
  auto addEdge = [&](const StaticNodeKey &from, const StaticNodeKey &to) {
    pushUnique(m_static_node_successors[from], to);
    pushUnique(m_static_node_predecessors[to], from);
  };

  for (const StaticNodeKey &current : m_static_node_keys) {
    if (!current.node || current.stid >= m_static_threads.size()) {
      continue;
    }
    const StaticThread &st = m_static_threads[current.stid];

    for (SyncNode *succ : current.node->getSuccessors()) {
      const EdgeKind kind =
          m_tfg->getEdgeKind(current.node, succ).value_or(EdgeKind::Control);

      if (succ->getThreadID() == st.base_tid) {
        CallString new_call_sites = current.call_sites;
        if (kind == EdgeKind::Call) {
          if (new_call_sites.size() >= kCallContextLimit) {
            new_call_sites.erase(new_call_sites.begin());
          }
          new_call_sites.push_back(current.node->getNodeID());
        } else if (kind == EdgeKind::Ret) {
          auto rit = m_ret_to_call.find(succ);
          if (rit == m_ret_to_call.end() || new_call_sites.empty() ||
              new_call_sites.back() != rit->second->getNodeID()) {
            continue;
          }
          new_call_sites.pop_back();
        }

        StaticNodeKey target{succ, current.stid, new_call_sites};
        if (m_static_node_to_id.count(target)) {
          addEdge(current, target);
        }
        continue;
      }

      if (kind == EdgeKind::Create) {
        Context child_ctx;
        child_ctx.call_sites = current.call_sites;
        child_ctx.fork_sites = st.ctx.fork_sites;
        child_ctx.fork_sites.push_back(current.node->getNodeID());
        auto child_it = m_ctx_to_stid.find(child_ctx);
        if (child_it == m_ctx_to_stid.end()) {
          continue;
        }
        StaticNodeKey target{succ, child_it->second, {}};
        if (m_static_node_to_id.count(target)) {
          addEdge(current, target);
        }
        continue;
      }

      if (kind == EdgeKind::Join) {
        std::vector<size_t> parent_forks = st.ctx.fork_sites;
        if (!parent_forks.empty()) {
          parent_forks.pop_back();
        }
        const auto succ_it = m_sync_node_to_static_nodes.find(succ);
        if (succ_it == m_sync_node_to_static_nodes.end()) {
          continue;
        }
        for (const StaticNodeKey &candidate : succ_it->second) {
          const StaticThread &succ_st = m_static_threads[candidate.stid];
          if (succ_st.base_tid != succ->getThreadID()) {
            continue;
          }
          if (succ_st.ctx.call_sites == st.ctx.call_sites &&
              succ_st.ctx.fork_sites == parent_forks &&
              candidate.call_sites == st.ctx.call_sites) {
            addEdge(current, candidate);
          }
        }
        continue;
      }

      if (kind == EdgeKind::Signal || kind == EdgeKind::Barrier ||
          kind == EdgeKind::TaskDepend || kind == EdgeKind::TaskWait ||
          kind == EdgeKind::TaskCompletion) {
        const auto succ_it = m_sync_node_to_static_nodes.find(succ);
        if (succ_it == m_sync_node_to_static_nodes.end()) {
          continue;
        }
        for (const StaticNodeKey &candidate : succ_it->second) {
          const StaticThread &succ_st = m_static_threads[candidate.stid];
          if (succ_st.base_tid != succ->getThreadID()) {
            continue;
          }
          if (succ_st.ctx.call_sites == st.ctx.call_sites) {
            addEdge(current, candidate);
          }
        }
      }
    }
  }
}

void StaticVectorClockMHP::initializeNodeClocks() {
  for (const StaticNodeKey &key : m_static_node_keys) {
    if (key.stid < m_static_threads.size()) {
      m_static_node_clocks[key] = initialClockFor(m_static_threads[key.stid]);
    }
  }
}

StaticVectorClockMHP::StaticVectorClock
StaticVectorClockMHP::mergePredecessorClocks(const StaticNodeKey &key) const {
  StaticVectorClock merged;
  if (!key.node)
    return merged;

  auto pred_it = m_static_node_predecessors.find(key);
  if (pred_it == m_static_node_predecessors.end()) {
    return merged;
  }
  for (const StaticNodeKey &pred_key : pred_it->second) {
    auto it = m_static_node_clocks.find(pred_key);
    if (it != m_static_node_clocks.end()) {
      merged.mergeFrom(it->second);
    }
  }
  return merged;
}

bool StaticVectorClockMHP::logicClockLeq(const LogicClockElem &a,
                                         const LogicClockElem &b,
                                         StaticThreadID stid) const {
  // Paper partial order: ⊤ ≤ S ≤ n@c ≤ ⊥ (⊤ min, ⊥ max). leq(a,b) = true iff a
  // ≤ b.
  using K = LogicClockElem::Kind;
  if (a.kind == K::Top)
    return true; // ⊤ ≤ anything
  if (b.kind == K::Terminated)
    return true; // anything ≤ ⊥
  if (a.kind == K::Terminated)
    return (b.kind == K::Terminated); // ⊥ ≤ only ⊥
  if (b.kind == K::Top)
    return (a.kind == K::Top); // a ≤ ⊤ only when a = ⊤
  if (a.kind == K::Start && b.kind == K::Start)
    return true;
  if (a.kind == K::Node && b.kind == K::Start)
    return false;
  if (a.kind == K::Start && b.kind == K::Node)
    return true;
  if (a.kind == K::Start && b.kind == K::Terminated)
    return true;
  if (a.kind == K::Node && b.kind == K::Terminated)
    return true;
  if (a.kind == K::Node && b.kind == K::Node) {
    return nodeReachesInStaticThread(a.node_id, b.node_id, stid);
  }
  return false;
}

void StaticVectorClockMHP::logicClockMax(const LogicClockSet &la,
                                         const LogicClockSet &lb,
                                         StaticThreadID stid,
                                         LogicClockSet &out) const {
  LogicClockSet candidates = la;
  candidates.insert(lb.begin(), lb.end());
  out.clear();
  if (la.empty() || lb.empty())
    candidates.insert({LogicClockElem::Kind::Top, 0});

  auto canonicalLess = [](const LogicClockElem &lhs,
                          const LogicClockElem &rhs) {
    if (lhs.kind != rhs.kind)
      return lhs.kind < rhs.kind;
    return lhs.node_id < rhs.node_id;
  };

  for (const auto &candidate : candidates) {
    bool dominated = false;
    for (const auto &other : candidates) {
      if (candidate == other ||
          !logicClockLeq(candidate, other, stid))
        continue;
      const bool equivalent = logicClockLeq(other, candidate, stid);
      if (!equivalent || canonicalLess(other, candidate)) {
        dominated = true;
        break;
      }
    }
    if (!dominated)
      out.insert(candidate);
  }
}

bool StaticVectorClockMHP::nodeReachesInStaticThread(
    size_t from_node_id, size_t to_node_id, StaticThreadID stid) const {
  if (from_node_id == to_node_id)
    return true;
  auto it = m_reachable_node_ids.find(stid);
  if (it == m_reachable_node_ids.end())
    return false;
  auto it2 = it->second.find(from_node_id);
  if (it2 == it->second.end())
    return false;
  return it2->second.count(to_node_id) != 0;
}

void StaticVectorClockMHP::computeReachabilityPerStaticThread() {
  m_reachable_node_ids.clear();
  if (!m_tfg)
    return;

  for (const auto &st : m_static_threads) {
    for (const StaticNodeKey &start_key : st.nodes) {
      const auto start_it = m_static_node_to_id.find(start_key);
      if (start_it == m_static_node_to_id.end()) {
        continue;
      }
      const size_t start_id = start_it->second;

      std::unordered_set<size_t> &reached =
          m_reachable_node_ids[st.id][start_id];
      std::deque<StaticNodeKey> worklist;
      std::unordered_set<StaticNodeKey, StaticNodeKeyHash> visited;
      worklist.push_back(start_key);
      visited.insert(start_key);
      reached.insert(start_id);

      while (!worklist.empty()) {
        StaticNodeKey current = worklist.front();
        worklist.pop_front();

        const auto succ_it = m_static_node_successors.find(current);
        if (succ_it == m_static_node_successors.end()) {
          continue;
        }

        for (const StaticNodeKey &succ : succ_it->second) {
          if (succ.stid != st.id) {
            continue;
          }
          const auto succ_id_it = m_static_node_to_id.find(succ);
          if (succ_id_it == m_static_node_to_id.end()) {
            continue;
          }
          reached.insert(succ_id_it->second);
          if (visited.insert(succ).second) {
            worklist.push_back(succ);
          }
        }
      }
    }
  }
}

bool StaticVectorClockMHP::svcLeq(const StaticVectorClock &lhs,
                                  const StaticVectorClock &rhs) const {
  const LogicClockSet top_set{{LogicClockElem::Kind::Top, 0}};
  for (const auto &kv : lhs.entries) {
    StaticThreadID stid = kv.first;
    auto it = rhs.entries.find(stid);
    const LogicClockSet &rhs_set =
        (it != rhs.entries.end() && !it->second.empty()) ? it->second : top_set;
    for (const auto &l1 : kv.second) {
      bool found = false;
      for (const auto &l2 : rhs_set) {
        if (logicClockLeq(l1, l2, stid)) {
          found = true;
          break;
        }
      }
      if (!found)
        return false;
    }
  }
  return true;
}

void StaticVectorClockMHP::computeSVMax(const StaticVectorClock &sv1,
                                        const StaticVectorClock &sv2,
                                        StaticVectorClock &out) const {
  out.entries.clear();
  for (const auto &kv : sv1.entries) {
    StaticThreadID stid = kv.first;
    auto it = sv2.entries.find(stid);
    if (it == sv2.entries.end()) {
      out.entries[stid] = kv.second;
      continue;
    }
    logicClockMax(kv.second, it->second, stid, out.entries[stid]);
  }
  for (const auto &kv : sv2.entries) {
    if (sv1.entries.count(kv.first))
      continue;
    out.entries[kv.first] = kv.second;
  }
}

std::unordered_set<ThreadID>
StaticVectorClockMHP::getDescendantThreadIDs(ThreadID tid) const {
  std::unordered_set<ThreadID> result;
  std::deque<ThreadID> worklist;
  auto it = m_thread_children.find(tid);
  if (it != m_thread_children.end()) {
    for (ThreadID c : it->second)
      worklist.push_back(c);
  }
  while (!worklist.empty()) {
    ThreadID cur = worklist.front();
    worklist.pop_front();
    if (!result.insert(cur).second)
      continue;
    auto cit = m_thread_children.find(cur);
    if (cit != m_thread_children.end()) {
      for (ThreadID c : cit->second)
        worklist.push_back(c);
    }
  }
  return result;
}

void StaticVectorClockMHP::addEventToClock(const StaticNodeKey &key,
                                           StaticVectorClock &sv) const {
  if (!key.node || key.stid >= m_static_threads.size())
    return;

  const SyncNode *node = key.node;
  StaticThreadID stid = key.stid;
  auto static_node_it = m_static_node_to_id.find(key);
  if (static_node_it != m_static_node_to_id.end()) {
    // Replace current thread's own frontier clock with this event so it
    // represents the current position rather than accumulating stale history.
    sv.entries[stid].clear();
    sv.entries[stid].insert(
        {LogicClockElem::Kind::Node, static_node_it->second});
  }

  if (node->getType() == SyncNodeType::THREAD_EXIT) {
    sv.entries[stid].clear();
    sv.entries[stid].insert({LogicClockElem::Kind::Terminated, 0});
  }
  // Paper Figure 4 [CREATE]: at fork set T(n2) and all descendant T' to {S}.
  if (node->getType() == SyncNodeType::THREAD_FORK) {
    ThreadID child_tid = node->getForkedThread();
    std::unordered_set<ThreadID> desc_tids = getDescendantThreadIDs(child_tid);
    desc_tids.insert(child_tid);
    for (const auto &st : m_static_threads) {
      if (!desc_tids.count(st.base_tid))
        continue;
      // Direct child: only the static thread created at this fork site.
      // Descendants: all static threads with that base_tid.
      bool isDirectChild = (st.base_tid == child_tid);
      bool matchesFork = !st.ctx.fork_sites.empty() &&
                         st.ctx.fork_sites.back() == node->getNodeID();
      if ((isDirectChild && matchesFork) || (!isDirectChild)) {
        sv.entries[st.id].clear();
        sv.entries[st.id].insert({LogicClockElem::Kind::Start, 0});
      }
    }
  }
}

StaticVectorClockMHP::StaticVectorClock
StaticVectorClockMHP::mergePredecessorClocksWithRules(
    const StaticNodeKey &key) const {
  StaticVectorClock merged;
  if (!key.node)
    return merged;

  // Paper [JOIN]/[SIGNAL]: SVn2@c = SVMax(SVn1@Ø, SVn2@c)[...]. We must first
  // take the meet (greatest lower bound / minimal frontier) across intra-thread
  // predecessors so conditional sync/join on one branch never leaks past a
  // merge, then apply SVMax with incoming synchronization edges.
  auto pred_it = m_static_node_predecessors.find(key);
  if (pred_it == m_static_node_predecessors.end()) {
    return merged;
  }
  std::vector<const StaticVectorClock *> intra_preds;
  for (const StaticNodeKey &pred_key : pred_it->second) {
    auto it = m_static_node_clocks.find(pred_key);
    if (it == m_static_node_clocks.end())
      continue;
    EdgeKind kind = m_tfg->getEdgeKind(pred_key.node, key.node)
                        .value_or(EdgeKind::Control);
    if (kind == EdgeKind::Join || kind == EdgeKind::Signal ||
        kind == EdgeKind::Barrier || kind == EdgeKind::TaskDepend ||
        kind == EdgeKind::TaskWait || kind == EdgeKind::TaskCompletion)
      continue;
    intra_preds.push_back(&it->second);
  }
  if (intra_preds.size() == 1) {
    merged = *intra_preds.front();
  } else if (intra_preds.size() > 1) {
    std::unordered_set<StaticThreadID> all_stids;
    for (const StaticVectorClock *pred_sv : intra_preds) {
      for (const auto &kv : pred_sv->entries) {
        all_stids.insert(kv.first);
      }
    }
    const LogicClockSet top_set{{LogicClockElem::Kind::Top, 0}};
    for (StaticThreadID stid : all_stids) {
      LogicClockSet combined;
      for (const StaticVectorClock *pred_sv : intra_preds) {
        auto it = pred_sv->entries.find(stid);
        const LogicClockSet &pset =
            (it != pred_sv->entries.end() && !it->second.empty()) ? it->second
                                                                  : top_set;
        combined.insert(pset.begin(), pset.end());
      }
      // Retain only minimal elements (GLB antichain) under logicClockLeq.
      LogicClockSet minimal;
      for (const auto &a : combined) {
        bool dominated_by_smaller = false;
        for (const auto &b : combined) {
          if (a == b)
            continue;
          if (logicClockLeq(b, a, stid) && !logicClockLeq(a, b, stid)) {
            dominated_by_smaller = true;
            break;
          }
        }
        if (!dominated_by_smaller) {
          minimal.insert(a);
        }
      }
      merged.entries[stid] = std::move(minimal);
    }
  }
  for (const StaticNodeKey &pred_key : pred_it->second) {
    auto it = m_static_node_clocks.find(pred_key);
    if (it == m_static_node_clocks.end())
      continue;
    EdgeKind kind = m_tfg->getEdgeKind(pred_key.node, key.node)
                        .value_or(EdgeKind::Control);
    if (kind != EdgeKind::Join && kind != EdgeKind::Signal &&
        kind != EdgeKind::Barrier && kind != EdgeKind::TaskDepend &&
        kind != EdgeKind::TaskWait && kind != EdgeKind::TaskCompletion)
      continue;
    StaticVectorClock maxClock;
    computeSVMax(merged, it->second, maxClock);
    merged = std::move(maxClock);
  }
  return merged;
}

bool StaticVectorClockMHP::shouldAddEventAtNode(
    const StaticNodeKey &key) const {
  // Paper Figure 4: [CALL] SV_n2@c' = SV_n1@c (no add); [RET] SV_n2@c =
  // SV_n1@c' (no add); [CREATE] at child entry SV_n2@Ø = SV_before[...] (no
  // add). Only [DEFAULT], [JOIN], [SIGNAL] add the current event.
  if (!key.node || !m_tfg)
    return true;
  auto pred_it = m_static_node_predecessors.find(key);
  if (pred_it == m_static_node_predecessors.end()) {
    return true;
  }
  for (const StaticNodeKey &pred_key : pred_it->second) {
    EdgeKind kind = m_tfg->getEdgeKind(pred_key.node, key.node)
                        .value_or(EdgeKind::Control);
    if (kind == EdgeKind::Control || kind == EdgeKind::Join ||
        kind == EdgeKind::Signal || kind == EdgeKind::Barrier ||
        kind == EdgeKind::TaskDepend || kind == EdgeKind::TaskWait ||
        kind == EdgeKind::TaskCompletion)
      return true;
  }
  return false;
}

bool StaticVectorClockMHP::transfer(const StaticNodeKey &key) {
  if (!key.node)
    return false;

  // Figure 4: merge/Max from predecessors; then add current event only when not
  // Call/Ret/Create target.
  StaticVectorClock incoming = mergePredecessorClocksWithRules(key);

  if (incoming.entries.empty()) {
    if (key.stid < m_static_threads.size()) {
      incoming = initialClockFor(m_static_threads[key.stid]);
    }
  }

  if (shouldAddEventAtNode(key))
    addEventToClock(key, incoming);

  StaticVectorClock &current = m_static_node_clocks[key];
  bool changed = !incoming.leq(current) || !current.leq(incoming);
  if (changed) {
    current = incoming;
  }
  return changed;
}

void StaticVectorClockMHP::computeStaticVectorClocks() {
  if (!m_tfg)
    return;

  bool changed = true;
  while (changed) {
    changed = false;
    for (const StaticNodeKey &key : m_static_node_keys) {
      changed |= transfer(key);
    }
  }
}

bool StaticVectorClockMHP::happensBefore(const StaticVectorClock &lhs,
                                         const StaticVectorClock &rhs) const {
  // Returns true if lhs happens-before rhs (strictly ordered).
  // Paper: use pointwise logic-clock order (svcLeq), not set inclusion.
  return svcLeq(lhs, rhs) && !svcLeq(rhs, lhs);
}

bool StaticVectorClockMHP::happensBefore(const Instruction *i1,
                                         const Instruction *i2) const {
  if (!m_tfg)
    return false;

  if (!i1 || !i2 || i1 == i2)
    return false;

  if (isInstructionThreadAmbiguous(i1) || isInstructionThreadAmbiguous(i2))
    return false;

  auto tid1 = m_inst_to_thread.find(i1);
  auto tid2 = m_inst_to_thread.find(i2);
  if (tid1 == m_inst_to_thread.end() || tid2 == m_inst_to_thread.end()) {
    return false;
  }
  if (isMultiInstanceThread(tid1->second) ||
      isMultiInstanceThread(tid2->second)) {
    return false;
  }

  auto keys_it1 = m_inst_to_static_nodes.find(i1);
  auto keys_it2 = m_inst_to_static_nodes.find(i2);
  if (keys_it1 == m_inst_to_static_nodes.end() ||
      keys_it2 == m_inst_to_static_nodes.end() || keys_it1->second.empty() ||
      keys_it2->second.empty()) {
    return false;
  }

  for (const StaticNodeKey &key1 : keys_it1->second) {
    auto it1 = m_static_node_clocks.find(key1);
    if (it1 == m_static_node_clocks.end()) {
      return false;
    }
    for (const StaticNodeKey &key2 : keys_it2->second) {
      auto it2 = m_static_node_clocks.find(key2);
      if (it2 == m_static_node_clocks.end()) {
        return false;
      }
      if (!m_tfg->canReach(key1.node, key2.node) ||
          m_tfg->canReach(key2.node, key1.node)) {
        return false;
      }
      if (!(svcLeq(it1->second, it2->second) &&
            !svcLeq(it2->second, it1->second))) {
        return false;
      }
    }
  }

  return true;
}

void StaticVectorClockMHP::computeMHPPairs() {
  std::vector<const Instruction *> all_insts;
  all_insts.reserve(m_inst_to_thread.size());
  for (Function &func : m_module) {
    for (inst_iterator I = inst_begin(func), E = inst_end(func); I != E; ++I) {
      const Instruction *inst = &*I;
      if (m_inst_to_thread.count(inst)) {
        all_insts.push_back(inst);
      }
    }
  }

  for (size_t i = 0; i < all_insts.size(); ++i) {
    for (size_t j = i + 1; j < all_insts.size(); ++j) {
      const Instruction *a = all_insts[i];
      const Instruction *b = all_insts[j];

      ThreadID tid_a = getThreadID(a);
      ThreadID tid_b = getThreadID(b);
      if (tid_a != kUnknownThread && tid_a == tid_b &&
          !m_multi_instance_threads.count(tid_a)) {
        continue;
      }

      if (happensBefore(a, b) || happensBefore(b, a)) {
        continue;
      }

      const Instruction *first = a < b ? a : b;
      const Instruction *second = a < b ? b : a;
      m_mhp_pairs.insert({first, second});
    }
  }
}

bool StaticVectorClockMHP::mayHappenInParallel(const Instruction *i1,
                                               const Instruction *i2) const {
  if (m_conservative_mhp) {
    return m_conservative_mhp->mayHappenInParallel(i1, i2);
  }
  if (!i1 || !i2 || i1 == i2)
    return false;

  ThreadID tid1 = getThreadID(i1);
  ThreadID tid2 = getThreadID(i2);
  if (tid1 != kUnknownThread && tid1 == tid2 &&
      !m_multi_instance_threads.count(tid1)) {
    return false;
  }

  const Instruction *a = i1 < i2 ? i1 : i2;
  const Instruction *b = i1 < i2 ? i2 : i1;
  if (m_mhp_pairs.count({a, b}))
    return true;

  return !happensBefore(i1, i2) && !happensBefore(i2, i1);
}

bool StaticVectorClockMHP::isPrecomputedMHP(const Instruction *i1,
                                            const Instruction *i2) const {
  if (!i1 || !i2) {
    return false;
  }
  const Instruction *a = i1 < i2 ? i1 : i2;
  const Instruction *b = i1 < i2 ? i2 : i1;
  if (m_mhp_pairs.count({a, b}) != 0) {
    return true;
  }
  if (m_conservative_mhp) {
    return m_conservative_mhp->isPrecomputedMHP(i1, i2);
  }
  return false;
}

InstructionSet
StaticVectorClockMHP::getParallelInstructions(const Instruction *inst) const {
  if (m_conservative_mhp) {
    return m_conservative_mhp->getParallelInstructions(inst);
  }
  auto cache_it = m_parallel_instruction_cache.find(inst);
  if (cache_it != m_parallel_instruction_cache.end()) {
    return cache_it->second;
  }

  InstructionSet result;
  for (const auto &pair : m_mhp_pairs) {
    if (pair.first == inst) {
      result.insert(pair.second);
    } else if (pair.second == inst) {
      result.insert(pair.first);
    }
  }
  if (inst) {
    m_parallel_instruction_cache[inst] = result;
  }
  return result;
}

ThreadID StaticVectorClockMHP::getThreadID(const Instruction *inst) const {
  if (m_conservative_mhp) {
    return m_conservative_mhp->getThreadID(inst);
  }
  auto it = m_inst_to_thread.find(inst);
  return it != m_inst_to_thread.end() ? it->second : kUnknownThread;
}

bool StaticVectorClockMHP::isMultiInstanceThread(ThreadID tid) const {
  return m_multi_instance_threads.count(tid) != 0;
}

InstructionSet
StaticVectorClockMHP::getInstructionsInThread(ThreadID tid) const {
  if (m_conservative_mhp) {
    return m_conservative_mhp->getInstructionsInThread(tid);
  }
  auto cache_it = m_thread_instruction_cache.find(tid);
  if (cache_it != m_thread_instruction_cache.end()) {
    return cache_it->second;
  }

  InstructionSet result;
  for (const auto &entry : m_inst_to_thread) {
    if (entry.second == tid) {
      result.insert(entry.first);
    }
  }
  m_thread_instruction_cache[tid] = result;
  return result;
}

void StaticVectorClockMHP::printStatistics(raw_ostream &os) const {
  size_t num_static_threads = m_static_threads.size();
  size_t num_nodes = m_static_node_clocks.size();

  os << "SVC-MHP Statistics:\n";
  os << "===================\n";
  os << "Static Threads: " << num_static_threads << "\n";
  os << "TFG Nodes:      " << num_nodes << "\n";
  os << "MHP Pairs:      " << m_mhp_pairs.size() << "\n";
}

void StaticVectorClockMHP::printResults(raw_ostream &os) const {
  printStatistics(os);
  os << "\nSample MHP pairs (up to 10):\n";
  int shown = 0;
  for (const auto &p : m_mhp_pairs) {
    os << "MHP: ";
    p.first->print(os);
    os << " || ";
    p.second->print(os);
    os << "\n";
    if (++shown >= 10) {
      if (m_mhp_pairs.size() > 10) {
        os << "... (" << (m_mhp_pairs.size() - 10) << " more)\n";
      }
      break;
    }
  }
}

// === Thread-flow graph construction (self contained, no MHPAnalysis) ========

void StaticVectorClockMHP::buildThreadFlowGraph() {
  Function *main_func = m_module.getFunction("main");
  if (!main_func) {
    errs() << "SVC-MHP: no main function found\n";
    return;
  }

  if (m_join_target_analysis) {
    m_join_target_analysis->analyze();
  }

  m_tfg->addThread(0, main_func);
  processFunction(main_func, 0, 0);
  wireSynchronizationEdges();
}

void StaticVectorClockMHP::processFunction(const Function *func, ThreadID tid,
                                           CallContextID ctx) {
  if (!func || func->isDeclaration())
    return;

  auto &active_stack = m_active_call_stack_by_thread[tid];
  if (std::find(active_stack.begin(), active_stack.end(), func) !=
      active_stack.end()) {
    return;
  }
  if (active_stack.size() >= kCallContextLimit) {
    // Merge deep call contexts instead of dropping callees so nested forks,
    // detaches, and barriers remain modeled soundly.
    ctx = (uint64_t{1} << 63) | reinterpret_cast<uintptr_t>(func);
  }

  auto &visited = m_visited_functions_by_thread[tid][ctx];
  if (!visited.insert(func).second)
    return;
  active_stack.push_back(func);

  // --- Pass 1: Create all nodes for this function ---
  for (const BasicBlock &bb : *func) {
    for (const Instruction &inst : bb) {
      mapInstructionToThread(&inst, tid);
      SyncNodeType node_type = SyncNodeType::REGULAR_INST;

      if (const CallBase *cb = dyn_cast<CallBase>(&inst)) {
        ThreadAPI::TD_TYPE type = m_thread_api->getType(cb);
        if (type == ThreadAPI::TD_BAR_INIT) {
          if (const Value *barrier = m_thread_api->getBarrierVal(&inst)) {
            const Value *key = barrier->stripPointerCasts();
            if (cb->arg_size() >= 3) {
              if (const auto *count =
                      dyn_cast<ConstantInt>(cb->getArgOperand(2))) {
                m_barrier_expected_counts[key] =
                    static_cast<size_t>(count->getZExtValue());
              } else {
                m_uncertain_barrier_counts.insert(key);
                m_barrier_expected_counts.erase(key);
              }
            } else {
              m_uncertain_barrier_counts.insert(key);
              m_barrier_expected_counts.erase(key);
            }
          }
        }
        if (m_thread_api->isTDFork(&inst)) {
          node_type = SyncNodeType::THREAD_FORK;
        } else if (m_thread_api->isTDJoin(&inst)) {
          node_type = SyncNodeType::THREAD_JOIN;
        } else if (m_thread_api->isTDAcquire(&inst)) {
          node_type = SyncNodeType::LOCK_ACQUIRE;
        } else if (m_thread_api->isTDRelease(&inst)) {
          node_type = SyncNodeType::LOCK_RELEASE;
        } else if (m_thread_api->isTDExit(&inst)) {
          node_type = SyncNodeType::THREAD_EXIT;
        } else if (m_thread_api->isTDCondWait(&inst)) {
          node_type = SyncNodeType::COND_WAIT;
        } else if (m_thread_api->isTDCondSignal(&inst)) {
          node_type = SyncNodeType::COND_SIGNAL;
        } else if (m_thread_api->isTDCondBroadcast(&inst)) {
          node_type = SyncNodeType::COND_BROADCAST;
        } else if (type == ThreadAPI::TD_LATCH_ARRIVE_WAIT ||
                   type == ThreadAPI::TD_BARRIER_ARRIVE ||
                   m_thread_api->isTDBarWait(&inst)) {
          node_type = SyncNodeType::BARRIER_WAIT;
        }
      }
      m_tfg->createNode(&inst, node_type, tid, ctx);
    }
  }

  // --- Pass 2: Add edges and handle synchronization logic ---
  SyncNode *entry_node = nullptr;
  if (!func->empty() && !func->front().empty()) {
    entry_node = m_tfg->getNode(&func->front().front(), tid, ctx);
    if (entry_node && ctx == 0) {
      m_tfg->setThreadEntryNode(tid, entry_node);
    }
  }

  for (const BasicBlock &bb : *func) {
    for (const Instruction &inst : bb) {
      SyncNode *node = m_tfg->getNode(&inst, tid, ctx);
      if (!node) {
        continue;
      }

      if (&inst != &bb.front()) {
        const Instruction *prev_inst = inst.getPrevNode();
        if (prev_inst) {
          SyncNode *prev_node = m_tfg->getNode(prev_inst, tid, ctx);
          if (prev_node) {
            m_tfg->addIntraThreadEdge(prev_node, node);
          }
        }
      }

      if (inst.isTerminator()) {
        for (const BasicBlock *succ : successors(inst.getParent())) {
          if (!succ->empty()) {
            SyncNode *succ_node = m_tfg->getNode(&succ->front(), tid, ctx);
            if (succ_node) {
              m_tfg->addIntraThreadEdge(node, succ_node);
            }
          }
        }
      }

      if (const CallBase *cb = dyn_cast<CallBase>(&inst)) {
        ThreadAPI::TD_TYPE type = m_thread_api->getType(cb);
        if (m_thread_api->isTDFork(&inst)) {
          handleThreadFork(&inst, node, tid);
        } else if (m_thread_api->isTDJoin(&inst)) {
          m_pending_joins.push_back({&inst, node, tid});
        } else if (m_thread_api->isTDAcquire(&inst)) {
          handleLockAcquire(&inst, node);
        } else if (m_thread_api->isTDRelease(&inst)) {
          handleLockRelease(&inst, node);
        } else if (m_thread_api->isTDCondWait(&inst)) {
          handleCondWait(&inst, node);
        } else if (m_thread_api->isTDCondSignal(&inst)) {
          handleCondSignal(&inst, node);
        } else if (m_thread_api->isTDCondBroadcast(&inst)) {
          handleCondSignal(&inst, node);
        } else if (type == ThreadAPI::TD_LATCH_ARRIVE_WAIT ||
                   type == ThreadAPI::TD_BARRIER_ARRIVE ||
                   m_thread_api->isTDBarWait(&inst)) {
          handleBarrier(&inst, node);
        } else if (type == ThreadAPI::TD_DETACH) {
          m_pending_detaches.push_back(&inst);
        } else {
          if (m_thread_api->isCUDAKernelCallImmediatelyAfterLaunch(&inst)) {
            continue;
          }
          auto processCallee = [&](const Function *callee) {
            if (!callee || callee->isDeclaration())
              return;

            CallContextID callee_ctx =
                active_stack.size() >= kCallContextLimit
                    ? ((uint64_t{1} << 63) |
                       reinterpret_cast<uintptr_t>(callee))
                    : node->getNodeID();
            processFunction(callee, tid, callee_ctx);
            SyncNode *callee_entry =
                m_tfg->getNode(&callee->front().front(), tid, callee_ctx);
            if (callee_entry) {
              m_tfg->addCallEdge(node, callee_entry);
            }
            std::vector<SyncNode *> callee_exits =
                m_tfg->getFunctionExitNodes(tid, callee, callee_ctx);
            if (callee_exits.empty()) {
              return;
            }

            const Instruction *next_inst = inst.getNextNode();
            if (next_inst) {
              SyncNode *return_site = m_tfg->getNode(next_inst, tid, ctx);
              if (return_site) {
                for (SyncNode *callee_exit : callee_exits) {
                  m_tfg->addRetEdge(callee_exit, return_site);
                }
                m_ret_to_call[return_site] = node;
              }
            } else if (inst.isTerminator()) {
              for (const BasicBlock *succ : successors(inst.getParent())) {
                if (succ->empty()) {
                  continue;
                }
                SyncNode *return_site =
                    m_tfg->getNode(&succ->front(), tid, ctx);
                if (return_site) {
                  for (SyncNode *callee_exit : callee_exits) {
                    m_tfg->addRetEdge(callee_exit, return_site);
                  }
                  m_ret_to_call[return_site] = node;
                }
              }
            }
          };

          if (const Function *direct = m_thread_api->getCallee(cb)) {
            processCallee(direct);
          } else if (!m_module_may_spawn_threads) {
            // Single-threaded modules cannot spawn threads through indirect
            // calls.
          } else if (m_context) {
            const auto resolved = m_context->resolveCallees(cb);
            for (const Function *target : resolved.targets) {
              processCallee(target);
            }
            if (resolved.targets.empty() || resolved.has_unresolved) {
              enableIndirectForkConservatism();
            }
          } else if (m_call_graph) {
            bool resolved_indirect_target = false;
            bool has_unresolved_indirect_target = false;
            if (CallGraphNode *cgNode = (*m_call_graph)[cb->getFunction()]) {
              for (auto &callRecord : *cgNode) {
                if (!callRecord.first.hasValue() ||
                    dyn_cast_or_null<CallBase>(*callRecord.first) != cb) {
                  continue;
                }
                CallGraphNode *calleeNode = callRecord.second;
                if (!calleeNode) {
                  has_unresolved_indirect_target = true;
                  continue;
                }
                Function *callee = calleeNode->getFunction();
                if (!callee) {
                  has_unresolved_indirect_target = true;
                  continue;
                }
                if (callee->isDeclaration()) {
                  if (!concurrency::ConcurrencyContext::
                          isKnownSyncFreeExternalFunction(callee)) {
                    has_unresolved_indirect_target = true;
                  }
                  continue;
                }
                resolved_indirect_target = true;
                processCallee(callee);
              }
            }
            if (m_module_may_spawn_threads &&
                (!resolved_indirect_target || has_unresolved_indirect_target)) {
              enableIndirectForkConservatism();
            }
          } else if (m_module_may_spawn_threads) {
            enableIndirectForkConservatism();
          }
        }
      }

      if (isa<ReturnInst>(inst) || m_thread_api->isTDExit(&inst)) {
        m_tfg->setFunctionExitNode(tid, func, node, ctx);
        if (ctx == 0 && m_tfg->getThreadEntry(tid) == func) {
          m_tfg->setThreadExitNode(tid, node);
        }
      }
    }
  }

  active_stack.pop_back();
}

void StaticVectorClockMHP::mapInstructionToThread(const Instruction *inst,
                                                  ThreadID tid) {
  if (!inst) {
    return;
  }

  if (m_has_unresolved_fork &&
      m_thread_entry_candidates.find(inst->getFunction()) !=
          m_thread_entry_candidates.end()) {
    m_inst_to_thread[inst] = kUnknownThread;
    return;
  }

  auto it = m_inst_to_thread.find(inst);
  if (it == m_inst_to_thread.end()) {
    m_inst_to_thread[inst] = tid;
    return;
  }

  if (it->second == kUnknownThread || it->second == tid) {
    return;
  }

  it->second = kUnknownThread;
}

bool StaticVectorClockMHP::isInstructionThreadAmbiguous(
    const Instruction *inst) const {
  if (!inst) {
    return true;
  }
  auto static_it = m_inst_to_static_nodes.find(inst);
  if (static_it == m_inst_to_static_nodes.end() || static_it->second.empty()) {
    return true;
  }
  auto it = m_inst_to_thread.find(inst);
  if (it == m_inst_to_thread.end()) {
    return true;
  }
  return it->second == kUnknownThread;
}

bool StaticVectorClockMHP::isMustIntraThreadEdge(const SyncNode *from,
                                                 const SyncNode *to) const {
  if (!from || !to) {
    return false;
  }
  if (from->getThreadID() != to->getThreadID()) {
    return false;
  }

  const Instruction *from_inst = from->getInstruction();
  const Instruction *to_inst = to->getInstruction();
  if (!from_inst || !to_inst) {
    return false;
  }

  if (from_inst->getParent() == to_inst->getParent()) {
    return from_inst->getNextNode() == to_inst;
  }

  const Function *func = from_inst->getFunction();
  if (!func || func != to_inst->getFunction()) {
    return false;
  }

  const PostDominatorTree &PDT = getPostDomTree(func);
  return PDT.dominates(to_inst->getParent(), from_inst->getParent());
}

const PostDominatorTree &
StaticVectorClockMHP::getPostDomTree(const Function *func) const {
  auto it = m_post_dom_cache.find(func);
  if (it != m_post_dom_cache.end()) {
    return *(it->second);
  }
  auto PDT = std::make_unique<PostDominatorTree>();
  PDT->recalculate(*const_cast<Function *>(func));
  auto *pdtPtr = PDT.get();
  m_post_dom_cache[func] = std::move(PDT);
  return *pdtPtr;
}

void StaticVectorClockMHP::enableIndirectForkConservatism() {
  if (m_has_unresolved_fork) {
    return;
  }
  m_has_unresolved_fork = true;

  bool has_indirect_or_addr_taken_fork = false;
  std::deque<const Function *> seed_targets;
  std::unordered_set<const Function *> marked_funcs;

  auto markFunctionUnknown = [&](const Function *fn) {
    if (!fn || fn->isDeclaration() || !marked_funcs.insert(fn).second) {
      return;
    }
    m_thread_entry_candidates.insert(fn);
    for (const Instruction &inst : instructions(*fn)) {
      m_inst_to_thread[&inst] = kUnknownThread;
    }
  };

  for (const Function &func : m_module) {
    if (func.isDeclaration()) {
      if (func.hasAddressTaken()) {
        const ThreadAPI::TD_TYPE ty = m_thread_api->getType(&func);
        if (ty == ThreadAPI::TD_FORK || ty == ThreadAPI::TD_OMP_TASK ||
            ty == ThreadAPI::TD_OMP_TASKLOOP) {
          has_indirect_or_addr_taken_fork = true;
        }
      }
      continue;
    }
    for (const Instruction &inst : instructions(func)) {
      const auto *cb = dyn_cast<CallBase>(&inst);
      if (!cb || !m_thread_api->isTDFork(cb)) {
        continue;
      }
      const Value *forked = m_thread_api->getForkedFun(cb);
      if (const auto *direct = dyn_cast_or_null<Function>(
              forked ? forked->stripPointerCasts() : nullptr)) {
        if (!direct->isDeclaration()) {
          seed_targets.push_back(direct);
        } else {
          has_indirect_or_addr_taken_fork = true;
        }
      } else {
        has_indirect_or_addr_taken_fork = true;
      }
    }
  }

  if (!has_indirect_or_addr_taken_fork && !seed_targets.empty()) {
    while (!seed_targets.empty()) {
      const Function *cur = seed_targets.front();
      seed_targets.pop_front();
      if (!cur || cur->isDeclaration() || marked_funcs.count(cur)) {
        continue;
      }
      markFunctionUnknown(cur);
      for (const Instruction &inst : instructions(*cur)) {
        if (const auto *cb = dyn_cast<CallBase>(&inst)) {
          if (const Function *callee = m_thread_api->getCallee(cb)) {
            if (!callee->isDeclaration() && !marked_funcs.count(callee)) {
              seed_targets.push_back(callee);
            }
          }
        }
      }
    }
    return;
  }

  bool has_non_pthread_fork = false;
  for (const Function &func : m_module) {
    if (func.isDeclaration()) {
      continue;
    }
    for (const Instruction &inst : instructions(func)) {
      const auto *cb = dyn_cast<CallBase>(&inst);
      if (!cb || !m_thread_api->isTDFork(cb)) {
        continue;
      }
      const Function *callee = m_thread_api->getCallee(cb);
      if (!callee || callee->getName() != "pthread_create") {
        has_non_pthread_fork = true;
      }
    }
  }
  const bool pthread_only_forks = !has_non_pthread_fork;

  std::deque<const Function *> fallback_worklist;
  for (Function &func : m_module) {
    if (func.isDeclaration()) {
      continue;
    }
    if (!func.hasAddressTaken() ||
        !isLikelyThreadEntryCandidate(func, pthread_only_forks)) {
      continue;
    }
    fallback_worklist.push_back(&func);
  }
  while (!fallback_worklist.empty()) {
    const Function *cur = fallback_worklist.front();
    fallback_worklist.pop_front();
    if (!cur || cur->isDeclaration() || marked_funcs.count(cur)) {
      continue;
    }
    markFunctionUnknown(cur);
    for (const Instruction &inst : instructions(*cur)) {
      if (const auto *cb = dyn_cast<CallBase>(&inst)) {
        if (const Function *callee = m_thread_api->getCallee(cb)) {
          if (!callee->isDeclaration() && !marked_funcs.count(callee)) {
            fallback_worklist.push_back(callee);
          }
        }
      }
    }
    if (m_call_graph) {
      if (CallGraphNode *cgNode =
              (*m_call_graph)[const_cast<Function *>(cur)]) {
        for (auto &record : *cgNode) {
          if (record.second) {
            if (const Function *callee = record.second->getFunction()) {
              if (!callee->isDeclaration() && !marked_funcs.count(callee)) {
                fallback_worklist.push_back(callee);
              }
            }
          }
        }
      }
    }
  }
}

ThreadID StaticVectorClockMHP::allocateThreadID() { return m_next_thread_id++; }

void StaticVectorClockMHP::handleThreadFork(const Instruction *fork_inst,
                                            SyncNode *node,
                                            ThreadID parent_tid) {
  ThreadID new_tid = allocateThreadID();

  const bool multi_instance =
      (fork_inst && m_thread_multiplicity &&
       m_thread_multiplicity->instructionMayExecuteMultipleTimes(fork_inst)) ||
      isMultiInstanceThread(parent_tid);
  if (multi_instance) {
    m_multi_instance_threads.insert(new_tid);
  }

  node->setForkedThread(new_tid);

  m_thread_fork_sites[new_tid] = fork_inst;
  m_thread_parents[new_tid] = parent_tid;
  m_thread_children[parent_tid].push_back(new_tid);
  m_fork_to_thread[fork_inst] = new_tid;

  const Value *pthread_ptr = m_thread_api->getForkedThread(fork_inst);
  if (pthread_ptr) {
    m_pthread_value_to_threads[pthread_ptr].insert(new_tid);
    m_thread_to_pthread_value[new_tid] = pthread_ptr;
  }

  const auto *fork_cb = dyn_cast_or_null<CallBase>(fork_inst);
  const ThreadAPI::TD_TYPE fork_type =
      fork_cb ? m_thread_api->getType(fork_cb) : ThreadAPI::TD_DUMMY;
  if (fork_type == ThreadAPI::TD_CUDA_KERNEL_LAUNCH ||
      fork_type == ThreadAPI::TD_CUDA_MULTI_DEVICE_LAUNCH ||
      (fork_cb &&
       m_thread_api->isCUDAKernelCallImmediatelyAfterLaunch(fork_cb))) {
    m_cuda_kernel_threads.insert(new_tid);
  }

  const Value *forked_fun_val = m_thread_api->getForkedFun(fork_inst);
  if (const Function *forked_fun = dyn_cast_or_null<Function>(
          forked_fun_val ? forked_fun_val->stripPointerCastsAndAliases()
                         : nullptr)) {
    if (forked_fun->hasFnAttribute("nvvm.kernel") ||
        forked_fun->getCallingConv() == CallingConv::PTX_Kernel) {
      m_cuda_kernel_threads.insert(new_tid);
    }
    ThreadID anc = parent_tid;
    std::unordered_set<ThreadID> seen;
    bool recursive_fork = false;
    while (seen.insert(anc).second) {
      if (m_tfg->getThreadEntry(anc) == forked_fun) {
        m_multi_instance_threads.insert(anc);
        m_multi_instance_threads.insert(new_tid);
        if (SyncNode *entry = m_tfg->getThreadEntryNode(anc)) {
          m_tfg->addInterThreadEdge(node, entry);
        }
        recursive_fork = true;
        break;
      }
      auto pIt = m_thread_parents.find(anc);
      if (pIt == m_thread_parents.end()) {
        break;
      }
      anc = pIt->second;
    }
    if (!recursive_fork) {
      m_tfg->addThread(new_tid, forked_fun);
      processFunction(forked_fun, new_tid, 0);
      if (SyncNode *child_entry = m_tfg->getThreadEntryNode(new_tid)) {
        m_tfg->addInterThreadEdge(node, child_entry);
      }
    }
  } else {
    enableIndirectForkConservatism();
    m_multi_instance_threads.insert(new_tid);
  }
}

void StaticVectorClockMHP::handleThreadJoin(const Instruction *join_inst,
                                            SyncNode *node,
                                            ThreadID parent_tid) {
  if (m_thread_api->getType(dyn_cast<CallBase>(join_inst)) ==
      ThreadAPI::TD_CUDA_DEVICE_SYNC) {
    for (const auto &fork_entry : m_thread_parents) {
      ThreadID child_tid = fork_entry.first;
      if (fork_entry.second != parent_tid ||
          !m_cuda_kernel_threads.count(child_tid) ||
          isMultiInstanceThread(child_tid) ||
          m_detached_threads.count(child_tid)) {
        continue;
      }
      auto fork_it = m_thread_fork_sites.find(child_tid);
      if (fork_it == m_thread_fork_sites.end() || !fork_it->second ||
          fork_it->second->getFunction() != join_inst->getFunction()) {
        continue;
      }
      DominatorTree DT(*const_cast<Function *>(join_inst->getFunction()));
      LoopInfo LI(DT);
      if (!DT.dominates(fork_it->second, join_inst) ||
          isPotentiallyReachable(join_inst, fork_it->second, nullptr, &DT,
                                 &LI)) {
        continue;
      }
      std::vector<SyncNode *> child_exits = m_tfg->getThreadExitNodes(child_tid);
      for (SyncNode *child_exit : child_exits) {
        if (child_exit) {
          m_tfg->addInterThreadEdge(child_exit, node, EdgeKind::Join);
        }
      }
    }
    return;
  }

  ThreadID joined_tid = 0;
  bool found = false;

  if (m_join_target_analysis) {
    if (const Instruction *definite_fork =
            m_join_target_analysis->getDefiniteFeasibleJoinedFork(join_inst)) {
      auto it = m_fork_to_thread.find(definite_fork);
      if (it != m_fork_to_thread.end() &&
          !isMultiInstanceThread(it->second) &&
          !m_detached_threads.count(it->second)) {
        joined_tid = it->second;
        found = true;
      }
    }
  }

  auto add_join_edge = [&](ThreadID tid) {
    std::vector<SyncNode *> child_exits = m_tfg->getThreadExitNodes(tid);
    if (!child_exits.empty()) {
      for (SyncNode *child_exit : child_exits) {
        m_tfg->addInterThreadEdge(child_exit, node, EdgeKind::Join);
      }
      node->setJoinedThread(tid);
      m_join_to_thread[join_inst] = tid;
    }
  };

  if (found && joined_tid != 0) {
    add_join_edge(joined_tid);
  } else {
    (void)parent_tid;
  }
}

void StaticVectorClockMHP::handleThreadDetach(const Instruction *detach_inst) {
  const auto *call = dyn_cast<CallBase>(detach_inst);
  if (!call || call->arg_size() < 1) {
    return;
  }

  const Value *detached_thread_val = call->getArgOperand(0);
  std::unordered_set<const Value *> detached_roots;
  JoinTargetAnalysis::traceThreadHandleRoots(detached_thread_val, &m_module,
                                             detached_roots);
  if (detached_roots.empty()) {
    if (const Value *root = JoinTargetAnalysis::traceThreadHandleRoot(
            detached_thread_val, &m_module)) {
      detached_roots.insert(root);
    } else if (detached_thread_val) {
      detached_roots.insert(detached_thread_val->stripPointerCasts());
    }
  }

  for (const Value *root : detached_roots) {
    auto it = m_pthread_value_to_threads.find(root);
    if (it == m_pthread_value_to_threads.end()) {
      continue;
    }
    m_detached_threads.insert(it->second.begin(), it->second.end());
  }
}

void StaticVectorClockMHP::handleLockAcquire(const Instruction *lock_inst,
                                             SyncNode *node) {
  const Value *lock = m_thread_api->getAnalysisLockIdentity(lock_inst);
  node->setLockValue(lock);
}

void StaticVectorClockMHP::handleLockRelease(const Instruction *unlock_inst,
                                             SyncNode *node) {
  const Value *lock = m_thread_api->getAnalysisLockIdentity(unlock_inst);
  node->setLockValue(lock);
}

void StaticVectorClockMHP::handleCondWait(const Instruction *wait_inst,
                                          SyncNode *node) {
  const Value *cond = m_thread_api->getCondVal(wait_inst);
  const Value *mutex = m_thread_api->getCondMutex(wait_inst);
  node->setCondValue(cond);
  node->setLockValue(mutex);
  m_condvar_waits[cond].push_back(node);
}

void StaticVectorClockMHP::handleCondSignal(const Instruction *signal_inst,
                                            SyncNode *node) {
  const Value *cond = m_thread_api->getCondVal(signal_inst);
  node->setCondValue(cond);
  m_condvar_signals[cond].push_back(node);
}

void StaticVectorClockMHP::handleBarrier(const Instruction *barrier_inst,
                                         SyncNode *node) {
  const Value *barrier = m_thread_api->getBarrierVal(barrier_inst);
  if (!barrier) {
    barrier = barrier_inst;
  }
  node->setLockValue(barrier);

  BarrierParticipant current;
  current.arrival = node;
  const auto *call = dyn_cast<CallBase>(barrier_inst);
  const ThreadAPI::TD_TYPE type =
      call ? m_thread_api->getType(call) : ThreadAPI::TD_DUMMY;
  current.is_arrival = (type != ThreadAPI::TD_BARRIER_WAIT_CPP20);
  if (type != ThreadAPI::TD_BARRIER_ARRIVE) {
    current.continuations = getBarrierContinuations(barrier_inst);
  }
  if (node->getCallContextID() != 0) {
    return;
  }
  auto &next_phase_by_thread = m_barrier_phase_by_thread[barrier];
  auto &pending_phase_by_thread =
      m_pending_split_barrier_phase_by_thread[barrier];
  size_t &next_phase = next_phase_by_thread[node->getThreadID()];
  size_t phase = next_phase;

  if (type == ThreadAPI::TD_BARRIER_ARRIVE) {
    pending_phase_by_thread[node->getThreadID()] = phase;
  } else if (type == ThreadAPI::TD_BARRIER_WAIT_CPP20) {
    auto pending_it = pending_phase_by_thread.find(node->getThreadID());
    if (pending_it != pending_phase_by_thread.end()) {
      phase = pending_it->second;
      pending_phase_by_thread.erase(pending_it);
      next_phase = std::max(next_phase, phase + 1);
    } else {
      phase = next_phase++;
    }
  } else {
    pending_phase_by_thread.erase(node->getThreadID());
    phase = next_phase++;
  }
  m_barrier_waits[barrier][phase].push_back(std::move(current));
}

void StaticVectorClockMHP::wireSynchronizationEdges() {
  if (!m_tfg)
    return;

  errs() << "Wiring synchronization edges for SVC-MHP...\n";
  for (const Instruction *detach_inst : m_pending_detaches) {
    handleThreadDetach(detach_inst);
  }
  for (const PendingJoin &pj : m_pending_joins) {
    handleThreadJoin(pj.inst, pj.node, pj.tid);
  }
  m_pending_detaches.clear();
  m_pending_joins.clear();
  auto phaseMayContainRepeatedParticipant =
      [this](const std::vector<BarrierParticipant> &participants) {
        for (const BarrierParticipant &participant : participants) {
          const SyncNode *arrival = participant.arrival;
          const Instruction *inst = arrival ? arrival->getInstruction() : nullptr;
          if (!inst || !m_thread_multiplicity) {
            continue;
          }
          if (m_thread_multiplicity->instructionMayExecuteMultipleTimes(inst)) {
            return true;
          }
        }
        return false;
      };

  for (const auto &barrier_entry : m_barrier_waits) {
    const Value *barrier_key = barrier_entry.first
                                   ? barrier_entry.first->stripPointerCasts()
                                   : nullptr;
    std::unordered_set<ThreadID> all_threads_for_barrier;
    for (const auto &phase_entry : barrier_entry.second) {
      for (const BarrierParticipant &participant : phase_entry.second) {
        if (participant.arrival) {
          all_threads_for_barrier.insert(participant.arrival->getThreadID());
        }
      }
    }

    const size_t expected_count =
        barrier_key && m_barrier_expected_counts.count(barrier_key)
            ? m_barrier_expected_counts.at(barrier_key)
            : 0;

    for (const auto &phase_entry : barrier_entry.second) {
      const std::vector<BarrierParticipant> &participants = phase_entry.second;
      std::unordered_set<ThreadID> distinct_threads;
      for (const BarrierParticipant &participant : participants) {
        if (participant.arrival) {
          distinct_threads.insert(participant.arrival->getThreadID());
        }
      }

      bool phase_has_multi_instance_thread = false;
      for (ThreadID tid : distinct_threads) {
        if (isMultiInstanceThread(tid)) {
          phase_has_multi_instance_thread = true;
          break;
        }
      }
      if (!phase_has_multi_instance_thread &&
          phaseMayContainRepeatedParticipant(participants)) {
        phase_has_multi_instance_thread = true;
      }

      const bool phase_complete =
          !m_uncertain_barrier_counts.count(barrier_key) &&
          !phase_has_multi_instance_thread && !distinct_threads.empty() &&
          (expected_count != 0
               ? distinct_threads.size() == expected_count
               : !m_has_unresolved_fork &&
                     distinct_threads.size() == all_threads_for_barrier.size());
      if (!phase_complete) {
        continue;
      }

      for (size_t i = 0; i < participants.size(); ++i) {
        const BarrierParticipant &lhs = participants[i];
        if (!lhs.arrival || !lhs.is_arrival) {
          continue;
        }
        for (size_t j = 0; j < participants.size(); ++j) {
          if (i == j) {
            continue;
          }
          const BarrierParticipant &rhs = participants[j];
          if (!rhs.arrival ||
              lhs.arrival->getThreadID() == rhs.arrival->getThreadID()) {
            continue;
          }
          for (SyncNode *cont : rhs.continuations) {
            if (cont) {
              m_tfg->addInterThreadEdge(lhs.arrival, cont, EdgeKind::Barrier);
            }
          }
        }
      }
    }
  }

  // Condition variable and atomic synchronization stay in
  // HappensBeforeAnalysis. Adding unconditional TFG edges here would be
  // stronger than the witness-based HB model and can suppress real MHP/race
  // candidates.
}

std::vector<SyncNode *> StaticVectorClockMHP::getBarrierContinuations(
    const Instruction *barrier_inst) const {
  std::vector<SyncNode *> continuations;
  if (!barrier_inst) {
    return continuations;
  }

  bool stopped_at_next_wait = false;
  if (const Instruction *next = barrier_inst->getNextNode()) {
    if (m_thread_api->isTDBarWait(next)) {
      stopped_at_next_wait = true;
    } else {
      for (SyncNode *next_node :
           m_tfg->getNodes(next, m_inst_to_thread.at(barrier_inst))) {
        continuations.push_back(next_node);
      }
    }
  }

  if (barrier_inst->isTerminator()) {
    for (const BasicBlock *succ : successors(barrier_inst->getParent())) {
      if (succ->empty()) {
        continue;
      }
      if (m_thread_api->isTDBarWait(&succ->front())) {
        stopped_at_next_wait = true;
        continue;
      }
      for (SyncNode *succ_node :
           m_tfg->getNodes(&succ->front(), m_inst_to_thread.at(barrier_inst))) {
        continuations.push_back(succ_node);
      }
    }
  }

  if (continuations.empty() && !stopped_at_next_wait) {
    for (SyncNode *self :
         m_tfg->getNodes(barrier_inst, m_inst_to_thread.at(barrier_inst))) {
      continuations.push_back(self);
    }
  }

  return continuations;
}
