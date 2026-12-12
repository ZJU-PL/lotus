/*
 * Sequential IFDS Solver Implementation
 *
 * High-performance sequential IFDS tabulation solver using dense instruction,
 * function, and fact interners with flat open-addressed tables and slice-based
 * flow-function caching.
 */

#pragma once

#include "Utils/Platform/ProgressBar.h"

#include <algorithm>
#include <llvm/Support/raw_ostream.h>

namespace ifds {

// ============================================================================
// IFDSSolver Interning & Storage Helpers
// ============================================================================

template <typename Problem>
IFDSSolver<Problem>::IFDSSolver(Problem &problem) : m_problem(problem) {}

template <typename Problem> IFDSSolver<Problem>::~IFDSSolver() {
  if (m_injected_alias_analysis) {
    m_problem.set_alias_analysis(nullptr);
  }
}

template <typename Problem>
uint32_t
IFDSSolver<Problem>::get_or_add_inst_id(const llvm::Instruction *inst) {
  auto it = m_inst_to_id.find(inst);
  if (it != m_inst_to_id.end()) {
    return it->second;
  }
  const uint32_t id = static_cast<uint32_t>(m_id_to_inst.size());
  m_id_to_inst.push_back(inst);
  m_inst_to_id.try_emplace(inst, id);
  m_inst_paths.emplace_back();
  m_inst_succ.emplace_back();
  if constexpr (!kExactFactEq) {
    m_entry_fact_ids.emplace_back();
  }
  m_exit_fact_ids.emplace_back();
  return id;
}

template <typename Problem>
uint32_t IFDSSolver<Problem>::resolve_single_return_site_id(
    uint32_t call_id, const llvm::Instruction *ret_site) {
  auto &sc = m_inst_succ[call_id];
  if (sc.succ == ret_site && sc.id != kInvalidId) {
    return sc.id;
  }
  const uint32_t rid = get_or_add_inst_id(ret_site);
  m_inst_succ[call_id] = InstSuccCache{ret_site, rid};
  return rid;
}

template <typename Problem>
uint32_t
IFDSSolver<Problem>::lookup_inst_id(const llvm::Instruction *inst) const {
  if (!inst) {
    return kInvalidId;
  }
  auto it = m_inst_to_id.find(inst);
  return it != m_inst_to_id.end() ? it->second : kInvalidId;
}

template <typename Problem>
uint32_t IFDSSolver<Problem>::get_or_add_func_id(const llvm::Function *func) {
  auto it = m_func_to_id.find(func);
  if (it != m_func_to_id.end()) {
    return it->second;
  }
  const uint32_t id = static_cast<uint32_t>(m_id_to_func.size());
  m_id_to_func.push_back(func);
  m_func_to_id.try_emplace(func, id);
  FuncMeta meta;
  if (func && !func->isDeclaration() && !func->empty()) {
    meta.is_defined = true;
    meta.entry = &func->getEntryBlock().front();
    meta.entry_id = get_or_add_inst_id(meta.entry);
  }
  m_func_meta.push_back(meta);
  return id;
}

template <typename Problem>
uint32_t IFDSSolver<Problem>::get_or_add_fact_id(const Fact &fact) {
  auto res = m_fact_to_id.try_emplace(
      fact, static_cast<uint32_t>(m_id_to_fact.size()));
  if (res.second) {
    m_id_to_fact.push_back(fact);
  }
  return *res.first;
}

template <typename Problem>
typename IFDSSolver<Problem>::FactSet
IFDSSolver<Problem>::extract_id_set(const FlatU32Set &ids) const {
  FactSet out;
  ids.for_each([&](uint32_t fid) { out.insert(m_id_to_fact[fid]); });
  return out;
}

template <typename Problem>
typename IFDSSolver<Problem>::FactSet
IFDSSolver<Problem>::extract_id_set_with_overrides(
    uint32_t inst_id, const FlatU32Set &ids,
    const FlatHashMap<uint64_t, Fact, U64Hash> &overrides) const {
  if (overrides.empty()) {
    return extract_id_set(ids);
  }
  FactSet out;
  ids.for_each([&](uint32_t fid) {
    if (const Fact *over = overrides.find(pack_pair_id(inst_id, fid))) {
      out.insert(*over);
    } else {
      out.insert(m_id_to_fact[fid]);
    }
  });
  return out;
}

template <typename Problem>
uint32_t IFDSSolver<Problem>::store_flow_slice_id(const FactSet &facts,
                                                  uint32_t input_fact_id,
                                                  const Fact &input_fact) {
  if (facts.empty()) {
    return kEmptySliceId;
  }
  if (facts.size() == 1 &&
      fact_payload_traits<Fact>::exact_equal(*facts.begin(), input_fact)) {
    return kIdentitySliceId;
  }
  if (m_flow_slices.size() >= kIdentitySliceId) {
    return BoundedFlowCache::kMiss;
  }
  CachedFlowSlice slice;
  if constexpr (kExactFactEq) {
    slice.offset = static_cast<uint32_t>(m_flow_arena_ids.size());
    for (const auto &f : facts) {
      m_flow_arena_ids.push_back(
          f == input_fact ? input_fact_id : get_or_add_fact_id(f));
    }
    slice.count = static_cast<uint32_t>(facts.size());
  } else {
    slice.offset = static_cast<uint32_t>(m_flow_arena_facts.size());
    for (const auto &f : facts) {
      const uint32_t fid =
          (f == input_fact) ? input_fact_id : get_or_add_fact_id(f);
      m_flow_arena_ids.push_back(fid);
      m_flow_arena_facts.push_back(f);
    }
    slice.count = static_cast<uint32_t>(facts.size());
  }
  const uint32_t idx = static_cast<uint32_t>(m_flow_slices.size());
  m_flow_slices.push_back(slice);
  return idx;
}

template <typename Problem>
template <typename OnTransition>
void IFDSSolver<Problem>::propagate_flow_slice_id(
    uint32_t slice_id, uint32_t start_inst_id, uint32_t start_fact_id,
    uint32_t curr_id, const llvm::Instruction *curr, uint32_t next_id,
    const llvm::Instruction *next, uint32_t src_fact_id, const Fact &src_fact,
    OnTransition &&on_transition) {
  if (slice_id == kEmptySliceId) {
    return;
  }
  if (slice_id == kIdentitySliceId) {
    record_exit_fact(curr_id, src_fact_id, src_fact);
    on_transition(curr, src_fact, next, src_fact);
    propagate_path_edge_ids(start_inst_id, start_fact_id, next_id, next,
                            src_fact_id, src_fact);
    return;
  }
  const CachedFlowSlice slice = m_flow_slices[slice_id];
  if constexpr (kExactFactEq) {
    for (uint32_t i = 0; i < slice.count; ++i) {
      const uint32_t tgt_id = m_flow_arena_ids[slice.offset + i];
      m_exit_fact_ids[curr_id].insert(tgt_id);
      const Fact &tgt_fact = m_id_to_fact[tgt_id];
      on_transition(curr, src_fact, next, tgt_fact);
      propagate_path_edge_ids(start_inst_id, start_fact_id, next_id, next,
                              tgt_id, tgt_fact);
    }
  } else {
    for (uint32_t i = 0; i < slice.count; ++i) {
      const uint32_t tgt_id = m_flow_arena_ids[slice.offset + i];
      const Fact &tgt_fact = m_flow_arena_facts[slice.offset + i];
      record_exit_fact(curr_id, tgt_id, tgt_fact);
      on_transition(curr, src_fact, next, tgt_fact);
      propagate_path_edge_ids(start_inst_id, start_fact_id, next_id, next,
                              tgt_id, m_flow_arena_facts[slice.offset + i]);
    }
  }
}

template <typename Problem>
template <typename OnTransition>
void IFDSSolver<Problem>::propagate_flow_set(
    const FactSet &facts, uint32_t start_inst_id, uint32_t start_fact_id,
    uint32_t curr_id, const llvm::Instruction *curr, uint32_t next_id,
    const llvm::Instruction *next, uint32_t src_fact_id, const Fact &src_fact,
    OnTransition &&on_transition) {
  for (const auto &tgt_fact : facts) {
    const uint32_t tgt_id =
        (tgt_fact == src_fact) ? src_fact_id : get_or_add_fact_id(tgt_fact);
    record_exit_fact(curr_id, tgt_id, tgt_fact);
    on_transition(curr, src_fact, next, tgt_fact);
    propagate_path_edge_ids(start_inst_id, start_fact_id, next_id, next, tgt_id,
                            tgt_fact);
  }
}

// ============================================================================
// Public Solve & Query Methods
// ============================================================================

template <typename Problem>
void IFDSSolver<Problem>::solve(const llvm::Module &module) {
  auto session = m_problem.analysis_session();
  if (session && &session->module() != &module)
    throw std::invalid_argument(
        "Analysis session belongs to a different module");
  if (m_injected_alias_analysis) {
    m_problem.set_alias_analysis(nullptr);
    m_owned_alias_analysis.reset();
    m_injected_alias_analysis = false;
  }
  if (m_config.auto_inject_alias_analysis() &&
      !m_problem.has_alias_analysis_configured()) {
    m_owned_alias_analysis = std::make_unique<lotus::AliasAnalysisWrapper>(
        const_cast<llvm::Module &>(module), m_config.alias_analysis_config());
    m_problem.set_alias_analysis(m_owned_alias_analysis.get());
    m_injected_alias_analysis = true;
  }

  m_steps_performed = 0;
  m_sparse_transfers = 0;
  m_bound_reached = false;

  // Initialize data structures
  m_graph_context.initialize(module, session);
  initialize_worklist(module);

  // Run sequential tabulation algorithm
  run_tabulation();
}

template <typename Problem>
typename IFDSSolver<Problem>::FactSet IFDSSolver<Problem>::get_facts_at_entry(
    const llvm::Instruction *inst) const {
  const uint32_t id = lookup_inst_id(inst);
  if (id == kInvalidId) {
    return FactSet{};
  }
  if constexpr (kExactFactEq) {
    FactSet out;
    m_inst_paths[id].for_each_edge([&](uint32_t /*s_inst*/,
                                       uint32_t /*s_fact*/, uint32_t t_fact) {
      out.insert(m_id_to_fact[t_fact]);
    });
    return out;
  } else {
    return extract_id_set_with_overrides(id, m_entry_fact_ids[id],
                                         m_entry_fact_overrides);
  }
}

template <typename Problem>
typename IFDSSolver<Problem>::FactSet
IFDSSolver<Problem>::get_facts_at_exit(const llvm::Instruction *inst) const {
  const uint32_t id = lookup_inst_id(inst);
  if (id == kInvalidId) {
    return FactSet{};
  }
  if constexpr (kExactFactEq) {
    return extract_id_set(m_exit_fact_ids[id]);
  } else {
    return extract_id_set_with_overrides(id, m_exit_fact_ids[id],
                                         m_exit_fact_overrides);
  }
}

template <typename Problem>
void IFDSSolver<Problem>::get_path_edges(
    std::vector<PathEdge<Fact>> &out_edges) const {
  out_edges.clear();
  out_edges.reserve(m_path_edge_count);
  const size_t num_insts = m_inst_paths.size();
  for (size_t id = 0; id < num_insts; ++id) {
    const llvm::Instruction *target_inst = m_id_to_inst[id];
    m_inst_paths[id].for_each_edge(
        [&](uint32_t s_inst, uint32_t s_fact, uint32_t t_fact) {
          out_edges.emplace_back(m_id_to_inst[s_inst], m_id_to_fact[s_fact],
                                 target_inst, m_id_to_fact[t_fact]);
        });
  }
}

template <typename Problem>
void IFDSSolver<Problem>::get_summary_edges(
    std::vector<SummaryEdge<Fact>> &out_edges) const {
  out_edges.clear();
  out_edges.reserve(m_summary_edges.size());
  m_summary_edges.for_each([&](const PackedEdge4 &e) {
    out_edges.emplace_back(
        llvm::cast_or_null<llvm::CallBase>(m_id_to_inst[e.a]),
        m_id_to_inst[e.c], m_id_to_fact[e.b], m_id_to_fact[e.d]);
  });
  std::sort(out_edges.begin(), out_edges.end());
}

template <typename Problem>
bool IFDSSolver<Problem>::fact_reaches(const Fact &fact,
                                       const llvm::Instruction *inst) const {
  const uint32_t id = lookup_inst_id(inst);
  if (id == kInvalidId) {
    return false;
  }
  const uint32_t *fid = m_fact_to_id.find(fact);
  return fid && m_exit_fact_ids[id].contains(*fid);
}

template <typename Problem>
std::unordered_map<typename IFDSSolver<Problem>::Node,
                   typename IFDSSolver<Problem>::FactSet,
                   typename IFDSSolver<Problem>::NodeHash>
IFDSSolver<Problem>::get_all_results() const {
  std::unordered_map<Node, FactSet, NodeHash> results;
  typename Problem::FactType zero = m_problem.zero_fact();

  const size_t num_insts = m_id_to_inst.size();
  for (size_t id = 0; id < num_insts; ++id) {
    if (m_exit_fact_ids[id].empty()) {
      continue;
    }
    if constexpr (kExactFactEq) {
      results.emplace(Node(m_id_to_inst[id], zero),
                      extract_id_set(m_exit_fact_ids[id]));
    } else {
      results.emplace(
          Node(m_id_to_inst[id], zero),
          extract_id_set_with_overrides(static_cast<uint32_t>(id),
                                        m_exit_fact_ids[id],
                                        m_exit_fact_overrides));
    }
  }

  return results;
}

template <typename Problem>
typename IFDSSolver<Problem>::FactSet
IFDSSolver<Problem>::get_facts_at(const Node &node) const {
  return get_facts_at_exit(node.instruction);
}

template <typename Problem>
typename IFDSSolver<Problem>::FactSet
IFDSSolver<Problem>::get_facts_at_in_llvm_ssa(
    const llvm::Instruction *inst) const {
  if (inst->getType()->isVoidTy()) {
    return get_facts_at_exit(inst);
  }
  const llvm::Instruction *next = inst->getNextNode();
  if (next) {
    return get_facts_at_entry(next);
  }
  if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(inst)) {
    llvm::BasicBlock *normal = invoke->getNormalDest();
    if (normal && !normal->empty()) {
      return get_facts_at_entry(&normal->front());
    }
  }
  return get_facts_at_exit(inst);
}

// ============================================================================
// Core IFDS Tabulation Algorithm Methods
// ============================================================================

template <typename Problem>
bool IFDSSolver<Problem>::propagate_path_edge(const PathEdgeType &edge) {
  const uint32_t s_inst = get_or_add_inst_id(edge.start_node);
  const uint32_t s_fact = get_or_add_fact_id(edge.start_fact);
  const uint32_t t_inst = get_or_add_inst_id(edge.target_node);
  const uint32_t t_fact = get_or_add_fact_id(edge.target_fact);
  return propagate_path_edge_ids(s_inst, s_fact, t_inst, edge.target_node,
                                 t_fact, edge.target_fact);
}

template <typename Problem>
bool IFDSSolver<Problem>::propagate_path_edge_ids(
    uint32_t start_inst_id, uint32_t start_fact_id, uint32_t target_inst_id,
    const llvm::Instruction *target_inst, uint32_t target_fact_id,
    const Fact &target_fact) {
  bool inserted = false;
  uint32_t curr_id = target_inst_id;
  const llvm::Instruction *curr = target_inst;
  while (true) {
    const llvm::Instruction *next = nullptr;
    if (m_config.sparse_execution()) {
      next = m_graph_context.sparse_next(
          curr, m_problem.sparse_fact_value(target_fact),
          [&](const llvm::Instruction *inst, const llvm::Instruction *succ) {
            return m_problem.is_identity_flow(inst, succ, target_fact);
          });
    }
    if (!m_inst_paths[curr_id].insert(start_inst_id, start_fact_id,
                                      target_fact_id)) {
      return inserted;
    }
    inserted = true;
    ++m_path_edge_count;
    if constexpr (!kExactFactEq) {
      if (m_entry_fact_ids[curr_id].insert(target_fact_id) &&
          !fact_payload_traits<Fact>::exact_equal(
              target_fact, m_id_to_fact[target_fact_id])) {
        m_entry_fact_overrides.try_emplace(
            pack_pair_id(curr_id, target_fact_id), target_fact);
      }
    }
    if (!next) {
      m_worklist.push_back(make_work_item(start_inst_id, start_fact_id, curr_id,
                                          target_fact_id, target_fact));
      return true;
    }
    // Keep dense query and ESG semantics while avoiding worklist jobs and
    // flow-function evaluation for certified identity transfers.
    record_exit_fact(curr_id, target_fact_id, target_fact);
    on_normal_transition(Node(curr, target_fact), Node(next, target_fact));
    ++m_sparse_transfers;
    curr = next;
    curr_id = get_or_add_inst_id(next);
  }
}

template <typename Problem>
void IFDSSolver<Problem>::process_normal_edge(const WorkItem &current_item,
                                              const llvm::Instruction *curr,
                                              const llvm::Instruction *next,
                                              uint32_t next_id) {
  const uint32_t curr_id = current_item.target_inst;
  const uint32_t src_fact_id = item_target_fact_id(current_item);

  auto emit_normal = [this](const llvm::Instruction *s, const Fact &sf,
                            const llvm::Instruction *t, const Fact &tf) {
    on_normal_transition(Node(s, sf), Node(t, tf));
  };

  if (m_config.enable_flow_function_caching()) {
    const uint32_t cached_id =
        m_normal_flow_cache.lookup(curr_id, next_id, src_fact_id);
    if (cached_id != BoundedFlowCache::kMiss) {
      const Fact src_fact_copy = item_target_fact(current_item);
      propagate_flow_slice_id(cached_id, current_item.start_inst,
                              current_item.start_fact, curr_id, curr, next_id,
                              next, src_fact_id, src_fact_copy, emit_normal);
      return;
    }

    Fact src_fact_copy = item_target_fact(current_item);
    FactSet new_facts = m_problem.normal_flow(curr, next, src_fact_copy);
    if (m_problem.auto_add_zero() && m_problem.is_zero_fact(src_fact_copy)) {
      new_facts.insert(m_problem.zero_fact());
    }
    const uint32_t slice_id =
        store_flow_slice_id(new_facts, src_fact_id, src_fact_copy);
    if (slice_id != BoundedFlowCache::kMiss) {
      m_normal_flow_cache.insert(curr_id, next_id, src_fact_id, slice_id);
      propagate_flow_slice_id(slice_id, current_item.start_inst,
                              current_item.start_fact, curr_id, curr, next_id,
                              next, src_fact_id, src_fact_copy, emit_normal);
      return;
    }
    propagate_flow_set(new_facts, current_item.start_inst,
                       current_item.start_fact, curr_id, curr, next_id, next,
                       src_fact_id, src_fact_copy, emit_normal);
    return;
  }

  Fact src_fact_copy = item_target_fact(current_item);
  FactSet new_facts = m_problem.normal_flow(curr, next, src_fact_copy);
  if (m_problem.auto_add_zero() && m_problem.is_zero_fact(src_fact_copy)) {
    new_facts.insert(m_problem.zero_fact());
  }
  propagate_flow_set(new_facts, current_item.start_inst,
                     current_item.start_fact, curr_id, curr, next_id, next,
                     src_fact_id, src_fact_copy, emit_normal);
}

template <typename Problem>
void IFDSSolver<Problem>::process_call_edge(const WorkItem &current_item,
                                            const llvm::CallBase *call,
                                            const llvm::Function *callee) {
  if (!callee) {
    return;
  }
  const uint32_t func_id = get_or_add_func_id(callee);
  const FuncMeta fmeta = m_func_meta[func_id];
  if (!fmeta.is_defined) {
    return;
  }

  const llvm::Instruction *callee_entry = fmeta.entry;
  const uint32_t callee_entry_id = fmeta.entry_id;
  const uint32_t call_id = current_item.target_inst;
  const uint32_t call_fact_id = item_target_fact_id(current_item);
  const Fact call_fact_copy = item_target_fact(current_item);
  const WorkTargetFact call_work_fact =
      to_work_fact(call_fact_id, call_fact_copy);

  FactSet call_facts = m_problem.call_flow(call, callee, call_fact_copy);
  if (m_problem.auto_add_zero() && m_problem.is_zero_fact(call_fact_copy)) {
    call_facts.insert(m_problem.zero_fact());
  }

  const llvm::Instruction *single_ret_buf = nullptr;
  const auto return_sites =
      m_graph_context.get_return_sites_view(call, single_ret_buf);

  for (const auto &entry_fact : call_facts) {
    const uint32_t entry_fact_id = get_or_add_fact_id(entry_fact);
    const uint64_t key = pack_pair_id(func_id, entry_fact_id);

    auto &call_list = *m_call_edge_info.try_emplace(key).first;
    call_list.insert(call_id, call_fact_id, current_item.start_inst,
                     current_item.start_fact, call_work_fact);

    on_call_transition(Node(call, call_fact_copy),
                       Node(callee_entry, entry_fact));
    propagate_path_edge_ids(callee_entry_id, entry_fact_id, callee_entry_id,
                            callee_entry, entry_fact_id, entry_fact);

    if (const ExitSummaryList *summary_list = m_summaries.find(key)) {
      for (const ExitSummaryItem &summary : summary_list->items) {
        const llvm::Instruction *exit_inst =
            m_id_to_inst[summary.exit_inst_id];
        const Fact exit_fact = stored_work_fact(summary.exit_fact);
        for (const llvm::Instruction *return_site : return_sites) {
          const uint32_t ret_site_id =
              resolve_single_return_site_id(call_id, return_site);
          FactSet return_facts = m_problem.return_flow(
              call, exit_inst, return_site, callee, exit_fact, call_fact_copy);
          if (m_problem.auto_add_zero() && m_problem.is_zero_fact(exit_fact)) {
            return_facts.insert(m_problem.zero_fact());
          }
          for (const auto &rf : return_facts) {
            const uint32_t rf_id = get_or_add_fact_id(rf);
            m_summary_edges.insert(call_id, call_fact_id, ret_site_id, rf_id);
            on_summary_transition(Node(call, call_fact_copy),
                                  Node(return_site, rf));
            on_return_transition(Node(exit_inst, exit_fact),
                                 Node(return_site, rf));
            propagate_path_edge_ids(current_item.start_inst,
                                    current_item.start_fact, ret_site_id,
                                    return_site, rf_id, rf);
          }
        }
      }
    }
  }
}

template <typename Problem>
void IFDSSolver<Problem>::process_return_edge(const WorkItem &current_item,
                                              const llvm::ReturnInst *ret) {
  const llvm::Function *func = ret->getFunction();
  if (!func || func->empty()) {
    return;
  }

  const uint32_t func_id = get_or_add_func_id(func);
  const uint32_t ret_id = current_item.target_inst;
  const uint32_t exit_fact_id = item_target_fact_id(current_item);
  const Fact exit_fact = item_target_fact(current_item);
  const uint32_t start_fact_id = current_item.start_fact;
  bool had_incoming = false;

  const uint64_t summary_key = pack_pair_id(func_id, start_fact_id);
  m_summaries.try_emplace(summary_key)
      .first->insert(ret_id, exit_fact_id,
                     to_work_fact(exit_fact_id, exit_fact));

  if (const CallEdgeList *call_edges = m_call_edge_info.find(summary_key)) {
    had_incoming = true;
    for (const CallEdgeItem &edge_info : call_edges->items) {
      const auto *call_inst =
          llvm::cast<llvm::CallBase>(m_id_to_inst[edge_info.call_id]);
      const Fact call_fact = stored_work_fact(edge_info.call_fact);
      const llvm::Instruction *single_ret_buf = nullptr;
      const auto return_sites =
          m_graph_context.get_return_sites_view(call_inst, single_ret_buf);
      for (const llvm::Instruction *return_site : return_sites) {
        const uint32_t ret_site_id =
            resolve_single_return_site_id(edge_info.call_id, return_site);
        FactSet return_facts = m_problem.return_flow(
            call_inst, ret, return_site, func, exit_fact, call_fact);
        if (m_problem.auto_add_zero() && m_problem.is_zero_fact(exit_fact)) {
          return_facts.insert(m_problem.zero_fact());
        }
        for (const Fact &return_fact : return_facts) {
          const uint32_t rf_id = get_or_add_fact_id(return_fact);
          m_summary_edges.insert(edge_info.call_id, edge_info.call_fact_id,
                                 ret_site_id, rf_id);
          on_summary_transition(Node(call_inst, call_fact),
                                Node(return_site, return_fact));
          on_return_transition(Node(ret, exit_fact),
                               Node(return_site, return_fact));
          propagate_path_edge_ids(edge_info.src_inst_id, edge_info.src_fact_id,
                                  ret_site_id, return_site, rf_id, return_fact);
        }
      }
    }
  }

  auto callee_calls_it = m_graph_context.callee_to_calls().find(func);
  if (m_config.follow_returns_past_seeds() && !had_incoming &&
      callee_calls_it != m_graph_context.callee_to_calls().end()) {
    const Fact zero = m_problem.zero_fact();
    const uint32_t zero_id = get_or_add_fact_id(zero);
    for (const llvm::CallBase *call : callee_calls_it->second) {
      const uint32_t call_id = get_or_add_inst_id(call);
      const llvm::Instruction *single_ret_buf = nullptr;
      const auto return_sites =
          m_graph_context.get_return_sites_view(call, single_ret_buf);
      for (const llvm::Instruction *return_site : return_sites) {
        const uint32_t ret_site_id =
            resolve_single_return_site_id(call_id, return_site);
        FactSet return_facts =
            m_problem.return_flow(call, ret, return_site, func, exit_fact, zero);
        for (const Fact &rf : return_facts) {
          if (m_problem.is_zero_fact(rf)) {
            continue;
          }
          const uint32_t rf_id = get_or_add_fact_id(rf);
          on_return_transition(Node(ret, exit_fact), Node(return_site, rf));
          propagate_path_edge_ids(call_id, zero_id, ret_site_id, return_site,
                                  rf_id, rf);
        }
      }
    }
  }
}

template <typename Problem>
void IFDSSolver<Problem>::process_call_to_return_edge(
    const WorkItem &current_item, const llvm::CallBase *call) {
  const llvm::Instruction *single_ret_buf = nullptr;
  const auto return_sites =
      m_graph_context.get_return_sites_view(call, single_ret_buf);
  if (return_sites.empty()) {
    return;
  }

  const llvm::Function *null_callee = nullptr;
  llvm::ArrayRef<const llvm::Function *> callees(&null_callee, 1);
  auto callees_it = m_graph_context.call_to_callees().find(call);
  if (callees_it != m_graph_context.call_to_callees().end() &&
      !callees_it->second.empty()) {
    callees = callees_it->second;
  }

  const uint32_t call_id = current_item.target_inst;
  const uint32_t src_fact_id = item_target_fact_id(current_item);
  const Fact src_fact_copy = item_target_fact(current_item);

  for (const llvm::Function *callee : callees) {
    FactSet summary_facts =
        m_problem.summary_flow(call, callee, src_fact_copy);
    if (m_problem.auto_add_zero() && m_problem.is_zero_fact(src_fact_copy)) {
      summary_facts.insert(m_problem.zero_fact());
    }
    if (summary_facts.empty()) {
      continue;
    }
    for (const llvm::Instruction *return_site : return_sites) {
      const uint32_t ret_site_id = get_or_add_inst_id(return_site);
      for (const auto &summary_fact : summary_facts) {
        const uint32_t sf_id = get_or_add_fact_id(summary_fact);
        on_summary_transition(Node(call, src_fact_copy),
                              Node(return_site, summary_fact));
        propagate_path_edge_ids(current_item.start_inst,
                                current_item.start_fact, ret_site_id,
                                return_site, sf_id, summary_fact);
      }
    }
  }

  auto emit_ctr = [this](const llvm::Instruction *s, const Fact &sf,
                         const llvm::Instruction *t, const Fact &tf) {
    on_call_to_return_transition(Node(s, sf), Node(t, tf));
  };

  for (const llvm::Instruction *return_site : return_sites) {
    const uint32_t ret_site_id =
        resolve_single_return_site_id(call_id, return_site);
    if (m_config.enable_flow_function_caching()) {
      const uint32_t cached_id =
          m_call_to_return_flow_cache.lookup(call_id, ret_site_id, src_fact_id);
      if (cached_id != BoundedFlowCache::kMiss) {
        propagate_flow_slice_id(cached_id, current_item.start_inst,
                                current_item.start_fact, call_id, call,
                                ret_site_id, return_site, src_fact_id,
                                src_fact_copy, emit_ctr);
        continue;
      }

      FactSet ctr_facts = m_problem.call_to_return_flow(
          call, return_site, callees, src_fact_copy);
      if (m_problem.auto_add_zero() && m_problem.is_zero_fact(src_fact_copy)) {
        ctr_facts.insert(m_problem.zero_fact());
      }
      const uint32_t slice_id =
          store_flow_slice_id(ctr_facts, src_fact_id, src_fact_copy);
      if (slice_id != BoundedFlowCache::kMiss) {
        m_call_to_return_flow_cache.insert(call_id, ret_site_id, src_fact_id,
                                           slice_id);
        propagate_flow_slice_id(slice_id, current_item.start_inst,
                                current_item.start_fact, call_id, call,
                                ret_site_id, return_site, src_fact_id,
                                src_fact_copy, emit_ctr);
        continue;
      }
      propagate_flow_set(ctr_facts, current_item.start_inst,
                         current_item.start_fact, call_id, call, ret_site_id,
                         return_site, src_fact_id, src_fact_copy, emit_ctr);
    } else {
      FactSet ctr_facts = m_problem.call_to_return_flow(
          call, return_site, callees, src_fact_copy);
      if (m_problem.auto_add_zero() && m_problem.is_zero_fact(src_fact_copy)) {
        ctr_facts.insert(m_problem.zero_fact());
      }
      propagate_flow_set(ctr_facts, current_item.start_inst,
                         current_item.start_fact, call_id, call, ret_site_id,
                         return_site, src_fact_id, src_fact_copy, emit_ctr);
    }
  }
}

// ============================================================================
// Helper Methods
// ============================================================================

template <typename Problem>
std::vector<const llvm::Instruction *>
IFDSSolver<Problem>::get_return_sites(const llvm::CallBase *call) const {
  return m_graph_context.get_return_sites(call);
}

template <typename Problem>
std::vector<const llvm::Instruction *>
IFDSSolver<Problem>::get_successors(const llvm::Instruction *inst) const {
  return m_graph_context.get_successors(inst);
}

// ============================================================================
// Initialization Methods
// ============================================================================

template <typename Problem>
void IFDSSolver<Problem>::initialize_call_graph(const llvm::Module &module) {
  m_graph_context.initialize(module, m_problem.analysis_session());
}

template <typename Problem>
void IFDSSolver<Problem>::build_cfg_successors(const llvm::Module &module) {
  (void)module;
}

template <typename Problem>
void IFDSSolver<Problem>::initialize_worklist(const llvm::Module &module) {
  m_inst_to_id.clear();
  m_id_to_inst.clear();
  m_inst_succ.clear();
  m_func_to_id.clear();
  m_id_to_func.clear();
  m_func_meta.clear();
  m_fact_to_id.clear();
  m_id_to_fact.clear();

  m_inst_paths.clear();
  m_path_edge_count = 0;
  m_summary_edges.clear();
  m_worklist.clear();
  m_entry_fact_ids.clear();
  m_exit_fact_ids.clear();
  m_entry_fact_overrides.clear();
  m_exit_fact_overrides.clear();
  m_summaries.clear();
  m_call_edge_info.clear();
  m_normal_flow_cache.clear();
  m_call_to_return_flow_cache.clear();
  m_flow_slices.clear();
  m_flow_arena_ids.clear();
  m_flow_arena_facts.clear();

  auto seeds = m_graph_context.build_initial_seeds(m_problem, module);
  const bool auto_zero = m_problem.auto_add_zero();

  for (const auto &pair : seeds.get_seeds()) {
    const llvm::Instruction *entry = pair.first;
    const uint32_t entry_id = get_or_add_inst_id(entry);
    bool has_zero = false;
    for (const auto &fact : pair.second) {
      if (auto_zero && !has_zero && m_problem.is_zero_fact(fact)) {
        has_zero = true;
      }
      const uint32_t fid = get_or_add_fact_id(fact);
      propagate_path_edge_ids(entry_id, fid, entry_id, entry, fid, fact);
    }
    if (auto_zero && !has_zero) {
      const Fact zero = m_problem.zero_fact();
      const uint32_t zero_id = get_or_add_fact_id(zero);
      propagate_path_edge_ids(entry_id, zero_id, entry_id, entry, zero_id,
                              zero);
    }
  }
}

template <typename Problem> void IFDSSolver<Problem>::run_tabulation() {
  std::unique_ptr<ProgressBar> progress;
  size_t processed_edges = 0;
  size_t last_update = 0;
  const size_t update_interval = 100;

  if (m_config.enable_progress_reporting()) {
    progress = std::make_unique<ProgressBar>(
        "Sequential IFDS Analysis", ProgressBar::PBS_CharacterStyle, 0.01);
    llvm::outs() << "\n";
  }

  while (!m_worklist.empty()) {
    if (m_max_steps != 0 && m_steps_performed >= m_max_steps) {
      m_bound_reached = true;
      break;
    }

    WorkItem current_item = std::move(m_worklist.back());
    m_worklist.pop_back();

    const llvm::Instruction *curr = m_id_to_inst[current_item.target_inst];

    if (auto *call = llvm::dyn_cast<llvm::CallBase>(curr)) {
      process_call_to_return_edge(current_item, call);
      auto it = m_graph_context.call_to_callees().find(call);
      if (it != m_graph_context.call_to_callees().end()) {
        for (const llvm::Function *callee : it->second) {
          process_call_edge(current_item, call, callee);
        }
      }
    } else if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(curr)) {
      process_return_edge(current_item, ret);
    } else {
      const InstSuccCache sc = m_inst_succ[current_item.target_inst];
      if (sc.id != kInvalidId) {
        process_normal_edge(current_item, curr, sc.succ, sc.id);
      } else {
        const llvm::Instruction *single_succ_buf = nullptr;
        const auto succs =
            m_graph_context.get_successors_view(curr, single_succ_buf);
        if (succs.size() == 1) {
          const llvm::Instruction *succ = succs[0];
          const uint32_t succ_id = get_or_add_inst_id(succ);
          m_inst_succ[current_item.target_inst] = InstSuccCache{succ, succ_id};
          process_normal_edge(current_item, curr, succ, succ_id);
        } else {
          for (const llvm::Instruction *succ : succs) {
            process_normal_edge(current_item, curr, succ,
                                get_or_add_inst_id(succ));
          }
        }
      }
    }

    processed_edges++;
    m_steps_performed = processed_edges;

    if (m_config.enable_progress_reporting() &&
        processed_edges - last_update >= update_interval) {
      last_update = processed_edges;
      size_t total_path_edges = m_path_edge_count;
      size_t worklist_size = m_worklist.size();

      llvm::outs() << "\r\033[KProcessed: " << processed_edges
                   << " | Path edges: " << total_path_edges
                   << " | Worklist: " << worklist_size;
      llvm::outs().flush();
    }
  }

  if (m_config.enable_progress_reporting()) {
    llvm::outs() << "\r\033[K";
    progress->showProgress(1.0);
    llvm::outs() << "\nCompleted! Processed " << processed_edges
                 << " edges, discovered " << m_path_edge_count
                 << " path edges";
    if (m_bound_reached) {
      llvm::outs() << " (step bound " << m_max_steps << " reached)";
    }
    llvm::outs() << "\n";
  }
}

template <typename Problem>
const llvm::Function *
IFDSSolver<Problem>::get_main_function(const llvm::Module &module) {
  return module.getFunction("main");
}

} // namespace ifds
