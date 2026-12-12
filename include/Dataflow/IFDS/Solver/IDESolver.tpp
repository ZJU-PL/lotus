/*
 * IDE Solver Implementation
 *
 * High-performance sequential IDE tabulation solver using dense instruction,
 * function, fact, and edge-function IDs, sharded jump-function maps, bounded
 * flow/edge caching, and flat Phase-2 value storage.
 */

#pragma once

#include "Dataflow/ControlFlow/InterCFG.h"
#include <llvm/IR/CFG.h>
#include <llvm/Support/raw_ostream.h>
#include <algorithm>
#include <chrono>
#include <type_traits>

namespace ifds {

// ============================================================================
// IDESolver Interning & Storage Helpers
// ============================================================================

template <typename Problem>
IDESolver<Problem>::IDESolver(Problem &problem) : m_problem(problem) {}

template <typename Problem> IDESolver<Problem>::~IDESolver() {
  if (m_injected_alias_analysis) {
    m_problem.set_alias_analysis(nullptr);
  }
}

template <typename Problem>
uint32_t
IDESolver<Problem>::get_or_add_inst_id(const llvm::Instruction *inst) {
  auto it = m_inst_to_id.find(inst);
  if (it != m_inst_to_id.end()) {
    return it->second;
  }
  const uint32_t id = static_cast<uint32_t>(m_id_to_inst.size());
  m_id_to_inst.push_back(inst);
  m_inst_to_id.try_emplace(inst, id);
  m_inst_succ.emplace_back();
  m_inst_jumps.emplace_back();
  return id;
}

template <typename Problem>
uint32_t
IDESolver<Problem>::lookup_inst_id(const llvm::Instruction *inst) const {
  if (!inst) {
    return kInvalidId;
  }
  auto it = m_inst_to_id.find(inst);
  return it != m_inst_to_id.end() ? it->second : kInvalidId;
}

template <typename Problem>
uint32_t IDESolver<Problem>::get_or_add_func_id(const llvm::Function *func) {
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
uint32_t IDESolver<Problem>::get_or_add_fact_id(const Fact &fact) {
  auto res = m_fact_to_id.try_emplace(
      fact, static_cast<uint32_t>(m_id_to_fact.size()));
  if (res.second) {
    m_id_to_fact.push_back(fact);
  }
  return *res.first;
}

template <typename Problem>
uint32_t IDESolver<Problem>::resolve_single_return_site_id(
    uint32_t call_id, const llvm::Instruction *ret_site) {
  auto &sc = m_inst_succ[call_id];
  if (sc.succ == ret_site && sc.id != kInvalidId) {
    return sc.id;
  }
  const uint32_t rid = get_or_add_inst_id(ret_site);
  m_inst_succ[call_id] = InstSuccCache{ret_site, rid};
  return rid;
}

template <typename Problem> void IDESolver<Problem>::release_transient_storage() {
  // Materialize legacy map only if get_all_values() hasn't yet, no—keep
  // m_inst_values + m_inst_to_id + m_fact_to_id so both get_value_at and lazy
  // get_all_values keep working cheaply.
  m_inst_jumps.clear();
  m_incoming.clear();
  m_end_summaries.clear();
  m_compose_cache.clear();
  m_join_cache.clear();
  m_join_members.clear();
  m_normal_flow_cache.clear();
  m_ctr_flow_cache.clear();
  m_flow_slices.clear();
  m_flow_arena_ids.clear();
  m_flow_arena_ef_ids.clear();
  m_flow_arena_facts.clear();
  m_normal_edge_cache.clear();
  m_call_to_return_edge_cache.clear();
  m_worklist.clear();
  m_edge_functions.clear();
  m_const_ef_cache.clear();
  m_inst_succ.clear();
  m_func_meta.clear();
}

// ============================================================================
// Edge Function ID & Memoization Helpers
// ============================================================================

template <typename Problem>
uint32_t IDESolver<Problem>::make_edge_function_id(const EdgeFunction &ef) {
  const auto kind = ef.kind();
  if (kind == edge::EdgeFunctionKind::Identity) {
    return kIdentityEfId;
  }
  if (kind == edge::EdgeFunctionKind::AllTop) {
    if (m_edge_functions[kAllTopEfId]->constant() == ef.constant()) {
      return kAllTopEfId;
    }
  } else if (kind == edge::EdgeFunctionKind::AllBottom) {
    if (m_edge_functions[kAllBottomEfId]->constant() == ef.constant()) {
      return kAllBottomEfId;
    }
  } else if (kind == edge::EdgeFunctionKind::Constant && ef.constant()) {
    const Value &val = *ef.constant();
    for (const auto &entry : m_const_ef_cache) {
      if (entry.first == val) {
        return entry.second;
      }
    }
    const uint32_t id = static_cast<uint32_t>(m_edge_functions.size());
    m_edge_functions.push_back(std::make_shared<EdgeFunction>(ef));
    if (m_const_ef_cache.size() < 64) {
      m_const_ef_cache.emplace_back(val, id);
    }
    return id;
  }
  const uint32_t id = static_cast<uint32_t>(m_edge_functions.size());
  m_edge_functions.push_back(std::make_shared<EdgeFunction>(ef));
  return id;
}

template <typename Problem>
uint32_t IDESolver<Problem>::compose_cached_id(uint32_t f1_id,
                                               uint32_t f2_id) {
  using Fact = typename Problem::FactType;
  using Value = typename Problem::ValueType;
  constexpr bool uses_default_compose =
      std::is_same_v<decltype(&Problem::compose),
                     EdgeFunction (IDEProblem<Fact, Value>::*)(
                         const EdgeFunction &, const EdgeFunction &) const>;
  if constexpr (uses_default_compose) {
    if (f1_id == kIdentityEfId) {
      return f2_id;
    }
    if (f2_id == kIdentityEfId) {
      return f1_id;
    }
    const auto k1 = m_edge_functions[f1_id]->kind();
    if (k1 == edge::EdgeFunctionKind::Constant ||
        k1 == edge::EdgeFunctionKind::AllTop ||
        k1 == edge::EdgeFunctionKind::AllBottom) {
      return f1_id;
    }
  }
  if (!m_config.enable_edge_function_caching()) {
    return make_edge_function_id(
        m_problem.compose(*m_edge_functions[f1_id], *m_edge_functions[f2_id]));
  }
  const uint64_t key = pack_pair_id(f1_id, f2_id);
  if (const uint32_t *cached = m_compose_cache.find(key)) {
    return *cached;
  }
  const EdgeFunction composed =
      m_problem.compose(*m_edge_functions[f1_id], *m_edge_functions[f2_id]);
  const uint32_t result_id = make_edge_function_id(composed);
  m_compose_cache.try_emplace(key, result_id);
  return result_id;
}

template <typename Problem>
uint32_t IDESolver<Problem>::join_cached_id(uint32_t f1_id, uint32_t f2_id) {
  if (f1_id == f2_id) {
    return f1_id;
  }
  using Fact = typename Problem::FactType;
  using Value = typename Problem::ValueType;
  constexpr bool uses_default_join =
      std::is_same_v<decltype(&Problem::join_edge_functions),
                     EdgeFunction (IDEProblem<Fact, Value>::*)(
                         const EdgeFunction &, const EdgeFunction &) const>;
  if constexpr (uses_default_join) {
    if (f1_id == kAllTopEfId) {
      return f1_id;
    }
    if (f2_id == kAllTopEfId) {
      return f2_id;
    }
    if (f1_id == kAllBottomEfId) {
      return f2_id;
    }
    if (f2_id == kAllBottomEfId) {
      return f1_id;
    }
  }
  if (join_contains_id(f1_id, f2_id)) {
    return f1_id;
  }
  if (join_contains_id(f2_id, f1_id)) {
    return f2_id;
  }
  if (!m_config.enable_edge_function_caching()) {
    const EdgeFunction joined = m_problem.join_edge_functions(
        *m_edge_functions[f1_id], *m_edge_functions[f2_id]);
    if (m_problem.edge_function_equivalent(joined, *m_edge_functions[f1_id])) {
      return f1_id;
    }
    if (m_problem.edge_function_equivalent(joined, *m_edge_functions[f2_id])) {
      return f2_id;
    }
    const uint32_t result_id = make_edge_function_id(joined);
    record_join_members_id(result_id, f1_id, f2_id);
    return result_id;
  }
  const uint64_t key = pack_pair_id(f1_id, f2_id);
  if (const uint32_t *cached = m_join_cache.find(key)) {
    return *cached;
  }

  const EdgeFunction joined = m_problem.join_edge_functions(
      *m_edge_functions[f1_id], *m_edge_functions[f2_id]);
  if (m_problem.edge_function_equivalent(joined, *m_edge_functions[f1_id])) {
    m_join_cache.try_emplace(key, f1_id);
    return f1_id;
  }
  if (m_problem.edge_function_equivalent(joined, *m_edge_functions[f2_id])) {
    m_join_cache.try_emplace(key, f2_id);
    return f2_id;
  }
  const uint32_t result_id = make_edge_function_id(joined);
  record_join_members_id(result_id, f1_id, f2_id);
  m_join_cache.try_emplace(key, result_id);
  return result_id;
}

template <typename Problem>
bool IDESolver<Problem>::join_contains_id(uint32_t aggregate_id,
                                          uint32_t member_id) const {
  auto it = m_join_members.find(aggregate_id);
  if (it == m_join_members.end()) {
    return aggregate_id == member_id;
  }
  return it->second.contains(member_id);
}

template <typename Problem>
void IDESolver<Problem>::record_join_members_id(uint32_t aggregate_id,
                                                uint32_t f1_id,
                                                uint32_t f2_id) {
  auto &members = m_join_members[aggregate_id];
  auto add_members = [&](uint32_t fn_id) {
    auto it = m_join_members.find(fn_id);
    if (it == m_join_members.end()) {
      members.insert(fn_id);
      return;
    }
    it->second.for_each([&](uint32_t m) { members.insert(m); });
  };
  add_members(f1_id);
  add_members(f2_id);
  members.insert(aggregate_id);
}

// ============================================================================
// Main IDE Solver
// ============================================================================

template <typename Problem>
void IDESolver<Problem>::solve(const llvm::Module &module) {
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

  // Clear previous results and caches
  m_inst_to_id.clear();
  m_id_to_inst.clear();
  m_inst_succ.clear();
  m_func_to_id.clear();
  m_id_to_func.clear();
  m_func_meta.clear();
  m_fact_to_id.clear();
  m_id_to_fact.clear();

  m_inst_values.clear();
  m_computed_value_inst_count = 0;
  m_values.clear();
  m_values_materialized = false;

  m_inst_jumps.clear();
  m_jump_function_count = 0;
  m_incoming.clear();
  m_end_summaries.clear();
  m_edge_functions.clear();
  m_const_ef_cache.clear();
  m_compose_cache.clear();
  m_join_cache.clear();
  m_join_members.clear();
  m_normal_flow_cache.clear();
  m_ctr_flow_cache.clear();
  m_flow_slices.clear();
  m_flow_arena_ids.clear();
  m_flow_arena_ef_ids.clear();
  m_flow_arena_facts.clear();
  m_normal_edge_cache.clear();
  m_call_to_return_edge_cache.clear();
  m_worklist.clear();
  m_recorded_path_edges.clear();
  m_recorded_summary_edges.clear();

  m_statistics.reset();
  m_statistics.start_time = std::chrono::steady_clock::now();
  m_statistics.functions_analyzed = module.size();
  m_graph_context.initialize(module, session);

  auto preserve_zero = [&](FactSet &facts, const Fact &source_fact) {
    if (m_problem.auto_add_zero() && m_problem.is_zero_fact(source_fact)) {
      facts.insert(m_problem.zero_fact());
    }
  };

  // Seed canonical EdgeFunction IDs: 0=Identity, 1=AllTop, 2=AllBottom
  m_edge_functions.push_back(std::make_shared<EdgeFunction>(m_problem.identity()));
  m_edge_functions.push_back(std::make_shared<EdgeFunction>(m_problem.all_top()));
  m_edge_functions.push_back(
      std::make_shared<EdgeFunction>(m_problem.all_bottom()));

  const bool record_edges = m_config.record_edges();
  const bool emit_path_cb = record_edges || wants_path_edge_callbacks();
  const bool combined_flow_edge_cache =
      m_config.enable_flow_function_caching() &&
      m_config.enable_edge_function_caching();

  auto add_jump_function_id =
      [&](uint32_t start_inst_id, const llvm::Instruction *start_inst,
          uint32_t start_fact_id, const Fact &start_fact,
          uint32_t target_inst_id, const llvm::Instruction *target_inst,
          uint32_t target_fact_id, const Fact &target_fact, uint32_t phi_id) {
        uint32_t curr_id = target_inst_id;
        const llvm::Instruction *curr = target_inst;
        while (true) {
          auto [slot_ptr, inserted] = m_inst_jumps[curr_id].find_or_insert_slot(
              start_inst_id, start_fact_id, target_fact_id, phi_id);
          if (inserted) {
            ++m_jump_function_count;
            if (record_edges) {
              if (m_recorded_path_edges.insert(start_inst_id, start_fact_id,
                                               curr_id, target_fact_id)) {
                on_path_edge_added(
                    PathEdgeType(start_inst, start_fact, curr, target_fact));
              }
            } else if (emit_path_cb) {
              on_path_edge_added(
                  PathEdgeType(start_inst, start_fact, curr, target_fact));
            }
          } else {
            if (*slot_ptr == phi_id) {
              return;
            }
            const uint32_t joined_id = join_cached_id(*slot_ptr, phi_id);
            if (joined_id == *slot_ptr) {
              return;
            }
            *slot_ptr = joined_id;
            phi_id = joined_id;
          }

          const llvm::Instruction *next = nullptr;
          if (m_config.sparse_execution()) {
            next = m_graph_context.sparse_next(
                curr, m_problem.sparse_fact_value(target_fact),
                [&](const llvm::Instruction *inst,
                    const llvm::Instruction *succ) {
                  return m_problem.is_identity_flow(inst, succ, target_fact) &&
                         m_problem.is_identity_edge(inst, succ, target_fact);
                });
          }
          if (!next) {
            m_worklist.push_back(make_work_item(start_inst_id, start_fact_id,
                                                curr_id, target_fact_id,
                                                target_fact, phi_id));
            return;
          }
          on_normal_transition(Node(curr, target_fact), Node(next, target_fact));
          ++m_sparse_transfers;
          curr = next;
          curr_id = get_or_add_inst_id(next);
        }
      };

  auto apply_summary_to_incoming =
      [&](const IncomingEdgeCompact &incoming, const llvm::Function *callee,
          const Fact &callee_fact, const llvm::Instruction *exit_inst,
          const Fact &exit_fact, uint32_t summary_phi_id) {
        const auto *call_inst =
            llvm::cast<llvm::CallBase>(m_id_to_inst[incoming.call_id]);
        const Fact &call_fact = stored_work_fact(incoming.call_fact);
        const llvm::Instruction *start_inst =
            m_id_to_inst[incoming.start_inst_id];
        const Fact &start_fact = stored_work_fact(incoming.start_fact);

        const uint32_t call_phi_id = make_edge_function_id(
            m_problem.call_edge_function(call_inst, callee, call_fact,
                                         callee_fact));

        const uint32_t *jf_ptr = m_inst_jumps[incoming.call_id].find(
            incoming.start_inst_id, incoming.start_fact_id,
            incoming.call_fact_id);
        const uint32_t current_caller_phi_id =
            jf_ptr ? *jf_ptr : kIdentityEfId;
        const uint32_t prefix_phi_id = compose_cached_id(
            summary_phi_id,
            compose_cached_id(call_phi_id, current_caller_phi_id));

        const llvm::Instruction *single_ret_buf = nullptr;
        const auto return_sites =
            m_graph_context.get_return_sites_view(call_inst, single_ret_buf);
        for (const llvm::Instruction *ret_site : return_sites) {
          const uint32_t ret_site_id =
              resolve_single_return_site_id(incoming.call_id, ret_site);
          FactSet return_facts = m_problem.return_flow(
              call_inst, exit_inst, ret_site, callee, exit_fact, call_fact);
          preserve_zero(return_facts, exit_fact);
          for (const auto &ret_fact : return_facts) {
            const uint32_t rf_id = get_or_add_fact_id(ret_fact);
            if (record_edges &&
                m_recorded_summary_edges.insert(
                    incoming.call_id, incoming.call_fact_id, ret_site_id,
                    rf_id)) {
              on_summary_edge_added(SummaryEdge<Fact>(call_inst, ret_site,
                                                      call_fact, ret_fact));
            }
            const uint32_t ret_phi_id = make_edge_function_id(
                m_problem.return_edge_function(call_inst, callee, exit_inst,
                                               ret_site, exit_fact, ret_fact));
            const uint32_t composed_id =
                compose_cached_id(ret_phi_id, prefix_phi_id);
            on_summary_transition(Node(call_inst, call_fact),
                                  Node(ret_site, ret_fact));
            on_return_transition(Node(exit_inst, exit_fact),
                                 Node(ret_site, ret_fact));
            add_jump_function_id(incoming.start_inst_id, start_inst,
                                 incoming.start_fact_id, start_fact,
                                 ret_site_id, ret_site, rf_id, ret_fact,
                                 composed_id);
          }
        }
      };

  // Initialize initial seeds (Phasar-style: instruction -> fact -> value)
  auto ide_seeds = m_problem.initial_ide_seeds(module);
  const bool auto_zero = m_problem.auto_add_zero();

  for (const auto &pair : ide_seeds.get_seeds()) {
    const llvm::Instruction *entry = pair.first;
    const uint32_t entry_id = get_or_add_inst_id(entry);
    FactSet facts;
    for (const auto &fv : pair.second) {
      facts.insert(fv.first);
    }
    if (auto_zero) {
      bool has_zero = false;
      for (const auto &fact : facts) {
        if (m_problem.is_zero_fact(fact)) {
          has_zero = true;
          break;
        }
      }
      if (!has_zero) {
        facts.insert(m_problem.zero_fact());
      }
    }
    for (const auto &fact : facts) {
      const uint32_t fid = get_or_add_fact_id(fact);
      add_jump_function_id(entry_id, entry, fid, fact, entry_id, entry, fid,
                           fact, kIdentityEfId);
    }
  }

  // Helper to evaluate + store combined (flow, edge_fn) slice
  auto store_combined_slice =
      [&](const FactSet &facts, const llvm::Instruction *src_inst,
          const llvm::Instruction *tgt_inst, const Fact &src_fact,
          uint32_t src_fact_id, auto &&eval_edge_fn) -> uint32_t {
    if (facts.empty()) {
      return kEmptySliceId;
    }
    if (facts.size() == 1 &&
        fact_payload_traits<Fact>::exact_equal(*facts.begin(), src_fact)) {
      const uint32_t ef_id = make_edge_function_id(eval_edge_fn(src_fact));
      if (ef_id == kIdentityEfId) {
        return kIdentitySliceId;
      }
      if (m_flow_slices.size() >= kIdentitySliceId) {
        return BoundedFlowCache::kMiss;
      }
      const uint32_t offset =
          kExactFactEq ? static_cast<uint32_t>(m_flow_arena_ids.size())
                       : static_cast<uint32_t>(m_flow_arena_facts.size());
      m_flow_arena_ids.push_back(src_fact_id);
      m_flow_arena_ef_ids.push_back(ef_id);
      if constexpr (!kExactFactEq) {
        m_flow_arena_facts.push_back(*facts.begin());
      }
      const uint32_t idx = static_cast<uint32_t>(m_flow_slices.size());
      m_flow_slices.push_back(CachedEdgeSlice{offset, 1});
      return idx;
    }
    if (m_flow_slices.size() >= kIdentitySliceId) {
      return BoundedFlowCache::kMiss;
    }
    (void)src_inst;
    (void)tgt_inst;
    const uint32_t offset =
        kExactFactEq ? static_cast<uint32_t>(m_flow_arena_ids.size())
                     : static_cast<uint32_t>(m_flow_arena_facts.size());
    for (const auto &tf : facts) {
      const uint32_t tf_id =
          (tf == src_fact) ? src_fact_id : get_or_add_fact_id(tf);
      const uint32_t ef_id = make_edge_function_id(eval_edge_fn(tf));
      m_flow_arena_ids.push_back(tf_id);
      m_flow_arena_ef_ids.push_back(ef_id);
      if constexpr (!kExactFactEq) {
        m_flow_arena_facts.push_back(tf);
      }
    }
    const uint32_t idx = static_cast<uint32_t>(m_flow_slices.size());
    m_flow_slices.push_back(
        CachedEdgeSlice{offset, static_cast<uint32_t>(facts.size())});
    return idx;
  };

  auto propagate_combined_slice =
      [&](uint32_t slice_id, uint32_t start_inst_id,
          const llvm::Instruction *start_inst, uint32_t start_fact_id,
          const Fact &start_fact, const llvm::Instruction *curr,
          uint32_t next_id, const llvm::Instruction *next,
          uint32_t src_fact_id, const Fact &src_fact, uint32_t phi_id,
          auto &&on_trans) {
        if (slice_id == kEmptySliceId) {
          return;
        }
        if (slice_id == kIdentitySliceId) {
          on_trans(Node(curr, src_fact), Node(next, src_fact));
          add_jump_function_id(start_inst_id, start_inst, start_fact_id,
                               start_fact, next_id, next, src_fact_id, src_fact,
                               phi_id);
          return;
        }
        const CachedEdgeSlice slice = m_flow_slices[slice_id];
        for (uint32_t i = 0; i < slice.count; ++i) {
          const uint32_t tgt_id = m_flow_arena_ids[slice.offset + i];
          const uint32_t ef_id = m_flow_arena_ef_ids[slice.offset + i];
          const Fact &tgt_fact = kExactFactEq
                                     ? m_id_to_fact[tgt_id]
                                     : m_flow_arena_facts[slice.offset + i];
          const uint32_t new_phi_id = compose_cached_id(ef_id, phi_id);
          on_trans(Node(curr, src_fact), Node(next, tgt_fact));
          add_jump_function_id(start_inst_id, start_inst, start_fact_id,
                               start_fact, next_id, next, tgt_id, tgt_fact,
                               new_phi_id);
        }
      };

  // Phase 1: compute jump functions
  while (!m_worklist.empty()) {
    if (m_max_steps != 0 && m_steps_performed >= m_max_steps) {
      m_bound_reached = true;
      break;
    }

    WorkItem work_item = std::move(m_worklist.back());
    m_worklist.pop_back();

    const uint32_t curr_id = work_item.target_inst;
    const llvm::Instruction *curr = m_id_to_inst[curr_id];
    const uint32_t start_inst_id = work_item.start_inst;
    const llvm::Instruction *start_inst = m_id_to_inst[start_inst_id];
    const uint32_t start_fact_id = work_item.start_fact;
    const Fact start_fact = m_id_to_fact[start_fact_id];
    const uint32_t fact_id = work_item.target_fact_id;
    const Fact fact = item_target_fact(work_item);
    const uint32_t phi_id = work_item.ef_id;

    if (auto *call = llvm::dyn_cast<llvm::CallBase>(curr)) {
      auto it_callees = m_graph_context.call_to_callees().find(call);
      const llvm::Function *null_callee = nullptr;
      llvm::ArrayRef<const llvm::Function *> callees(&null_callee, 1);
      if (it_callees != m_graph_context.call_to_callees().end() &&
          !it_callees->second.empty()) {
        callees = it_callees->second;
      }
      const llvm::Instruction *single_ret_buf = nullptr;
      const auto return_sites =
          m_graph_context.get_return_sites_view(call, single_ret_buf);

      // Apply optional summary flow/edge functions (special-cased callees)
      for (const llvm::Function *callee : callees) {
        FactSet summary_facts = m_problem.summary_flow(call, callee, fact);
        preserve_zero(summary_facts, fact);
        if (summary_facts.empty()) {
          continue;
        }
        for (const llvm::Instruction *ret_site : return_sites) {
          const uint32_t ret_site_id =
              resolve_single_return_site_id(curr_id, ret_site);
          for (const auto &tgt_fact : summary_facts) {
            const uint32_t tgt_id =
                (tgt_fact == fact) ? fact_id : get_or_add_fact_id(tgt_fact);
            const uint32_t ef_id = make_edge_function_id(
                m_problem.summary_edge_function(call, callee, ret_site, fact,
                                                tgt_fact));
            const uint32_t new_phi_id = compose_cached_id(ef_id, phi_id);
            on_summary_transition(Node(call, fact), Node(ret_site, tgt_fact));
            add_jump_function_id(start_inst_id, start_inst, start_fact_id,
                                 start_fact, ret_site_id, ret_site, tgt_id,
                                 tgt_fact, new_phi_id);
          }
        }
      }

      auto emit_ctr_trans = [this](const Node &s, const Node &t) {
        on_call_to_return_transition(s, t);
      };

      // Always generate call-to-return edges
      for (const llvm::Instruction *ret_site : return_sites) {
        const uint32_t ret_site_id =
            resolve_single_return_site_id(curr_id, ret_site);
        if (combined_flow_edge_cache) {
          const uint32_t cached_id =
              m_ctr_flow_cache.lookup(curr_id, ret_site_id, fact_id);
          if (cached_id != BoundedFlowCache::kMiss) {
            propagate_combined_slice(cached_id, start_inst_id, start_inst,
                                     start_fact_id, start_fact, curr,
                                     ret_site_id, ret_site, fact_id, fact,
                                     phi_id, emit_ctr_trans);
            continue;
          }
          FactSet ctr_facts =
              m_problem.call_to_return_flow(call, ret_site, callees, fact);
          preserve_zero(ctr_facts, fact);
          const uint32_t slice_id = store_combined_slice(
              ctr_facts, curr, ret_site, fact, fact_id,
              [&](const Fact &tgt) {
                return m_problem.call_to_return_edge_function(
                    call, ret_site, callees, fact, tgt);
              });
          if (slice_id != BoundedFlowCache::kMiss) {
            m_ctr_flow_cache.insert(curr_id, ret_site_id, fact_id, slice_id);
            propagate_combined_slice(slice_id, start_inst_id, start_inst,
                                     start_fact_id, start_fact, curr,
                                     ret_site_id, ret_site, fact_id, fact,
                                     phi_id, emit_ctr_trans);
            continue;
          }
          for (const auto &tgt_fact : ctr_facts) {
            const uint32_t tgt_id =
                (tgt_fact == fact) ? fact_id : get_or_add_fact_id(tgt_fact);
            const uint32_t ef_id = make_edge_function_id(
                m_problem.call_to_return_edge_function(call, ret_site, callees,
                                                       fact, tgt_fact));
            const uint32_t new_phi_id = compose_cached_id(ef_id, phi_id);
            on_call_to_return_transition(Node(call, fact),
                                         Node(ret_site, tgt_fact));
            add_jump_function_id(start_inst_id, start_inst, start_fact_id,
                                 start_fact, ret_site_id, ret_site, tgt_id,
                                 tgt_fact, new_phi_id);
          }
          continue;
        }

        FactSet ctr_facts =
            m_problem.call_to_return_flow(call, ret_site, callees, fact);
        preserve_zero(ctr_facts, fact);
        for (const auto &tgt_fact : ctr_facts) {
          const uint32_t tgt_id =
              (tgt_fact == fact) ? fact_id : get_or_add_fact_id(tgt_fact);
          uint32_t ef_id = kIdentityEfId;
          if (m_config.enable_edge_function_caching()) {
            const EdgeKey4 ckey{curr_id, ret_site_id, fact_id, tgt_id};
            if (const uint32_t *eit = m_call_to_return_edge_cache.find(ckey)) {
              ef_id = *eit;
            } else {
              ef_id = make_edge_function_id(
                  m_problem.call_to_return_edge_function(call, ret_site, callees,
                                                         fact, tgt_fact));
              m_call_to_return_edge_cache.try_emplace(ckey, ef_id);
            }
          } else {
            ef_id = make_edge_function_id(
                m_problem.call_to_return_edge_function(call, ret_site, callees,
                                                       fact, tgt_fact));
          }
          const uint32_t new_phi_id = compose_cached_id(ef_id, phi_id);
          on_call_to_return_transition(Node(call, fact),
                                       Node(ret_site, tgt_fact));
          add_jump_function_id(start_inst_id, start_inst, start_fact_id,
                               start_fact, ret_site_id, ret_site, tgt_id,
                               tgt_fact, new_phi_id);
        }
      }

      const WorkStoredFact call_stored = to_work_stored_fact(fact_id, fact);
      const WorkStoredFact start_stored =
          to_work_stored_fact(start_fact_id, start_fact);
      for (const llvm::Function *callee : callees) {
        if (!callee) {
          continue;
        }
        const uint32_t func_id = get_or_add_func_id(callee);
        const FuncMeta fmeta = m_func_meta[func_id];
        if (!fmeta.is_defined) {
          continue;
        }
        const llvm::Instruction *callee_entry = fmeta.entry;
        const uint32_t callee_entry_id = fmeta.entry_id;
        FactSet call_facts = m_problem.call_flow(call, callee, fact);
        preserve_zero(call_facts, fact);
        for (const auto &callee_fact : call_facts) {
          const uint32_t cf_id =
              (callee_fact == fact) ? fact_id : get_or_add_fact_id(callee_fact);
          const uint64_t key = pack_pair_id(callee_entry_id, cf_id);
          auto &incoming_list = *m_incoming.try_emplace(key).first;
          incoming_list.insert(curr_id, fact_id, start_inst_id, start_fact_id,
                               call_stored, start_stored);
          on_call_transition(Node(call, fact),
                             Node(callee_entry, callee_fact));

          add_jump_function_id(callee_entry_id, callee_entry, cf_id,
                               callee_fact, callee_entry_id, callee_entry,
                               cf_id, callee_fact, kIdentityEfId);

          if (const EndSummaryList *summary_list = m_end_summaries.find(key)) {
            for (const auto &summary : summary_list->items) {
              const llvm::Instruction *exit_inst =
                  m_id_to_inst[summary.exit_inst_id];
              const Fact &exit_fact = stored_work_fact(summary.exit_fact);
              const IncomingEdgeCompact inc{curr_id,       fact_id,
                                            start_inst_id, start_fact_id,
                                            call_stored,   start_stored};
              apply_summary_to_incoming(inc, callee, callee_fact, exit_inst,
                                        exit_fact, summary.ef_id);
            }
          }
        }
      }

    } else if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(curr)) {
      const llvm::Function *func = ret->getFunction();
      if (!func) {
        continue;
      }
      const uint32_t func_id = get_or_add_func_id(func);
      const FuncMeta fmeta = m_func_meta[func_id];
      if (!fmeta.is_defined) {
        continue;
      }
      const llvm::Instruction *entry = fmeta.entry;
      const uint32_t entry_id = fmeta.entry_id;
      const uint64_t key = pack_pair_id(entry_id, start_fact_id);

      const bool is_new_summary =
          m_end_summaries.try_emplace(key).first->insert(
              curr_id, fact_id, phi_id, to_work_stored_fact(fact_id, fact));
      const IncomingList *incoming_list = m_incoming.find(key);
      if (is_new_summary && incoming_list) {
        for (const auto &incoming : incoming_list->items) {
          apply_summary_to_incoming(incoming, func, start_fact, ret, fact,
                                    phi_id);
        }
      }

      if (m_config.follow_returns_past_seeds() &&
          (!incoming_list || incoming_list->items.empty())) {
        auto callee_calls_it = m_graph_context.callee_to_calls().find(func);
        if (callee_calls_it != m_graph_context.callee_to_calls().end()) {
          Fact zero_fact = m_problem.zero_fact();
          for (const llvm::CallBase *call : callee_calls_it->second) {
            const uint32_t call_id = get_or_add_inst_id(call);
            const llvm::Instruction *single_ret_buf = nullptr;
            const auto return_sites =
                m_graph_context.get_return_sites_view(call, single_ret_buf);
            for (const llvm::Instruction *ret_site : return_sites) {
              const uint32_t ret_site_id =
                  resolve_single_return_site_id(call_id, ret_site);
              FactSet return_facts = m_problem.return_flow(
                  call, ret, ret_site, func, fact, zero_fact);
              preserve_zero(return_facts, fact);
              for (const Fact &rf : return_facts) {
                const uint32_t rf_id = get_or_add_fact_id(rf);
                const uint32_t ret_phi_id = make_edge_function_id(
                    m_problem.return_edge_function(call, func, ret, ret_site,
                                                   fact, rf));
                const uint32_t composed_id =
                    compose_cached_id(ret_phi_id, phi_id);
                on_return_transition(Node(ret, fact), Node(ret_site, rf));
                add_jump_function_id(entry_id, entry, start_fact_id, start_fact,
                                     ret_site_id, ret_site, rf_id, rf,
                                     composed_id);
              }
            }
          }
        }
      }

    } else {
      auto emit_norm_trans = [this](const Node &s, const Node &t) {
        on_normal_transition(s, t);
      };
      auto process_normal_succ = [&](const llvm::Instruction *succ,
                                     uint32_t succ_id) {
        if (combined_flow_edge_cache) {
          const uint32_t cached_id =
              m_normal_flow_cache.lookup(curr_id, succ_id, fact_id);
          if (cached_id != BoundedFlowCache::kMiss) {
            propagate_combined_slice(cached_id, start_inst_id, start_inst,
                                     start_fact_id, start_fact, curr, succ_id,
                                     succ, fact_id, fact, phi_id,
                                     emit_norm_trans);
            return;
          }
          FactSet next_facts = m_problem.normal_flow(curr, succ, fact);
          preserve_zero(next_facts, fact);
          const uint32_t slice_id = store_combined_slice(
              next_facts, curr, succ, fact, fact_id, [&](const Fact &tgt) {
                return m_problem.normal_edge_function(curr, succ, fact, tgt);
              });
          if (slice_id != BoundedFlowCache::kMiss) {
            m_normal_flow_cache.insert(curr_id, succ_id, fact_id, slice_id);
            propagate_combined_slice(slice_id, start_inst_id, start_inst,
                                     start_fact_id, start_fact, curr, succ_id,
                                     succ, fact_id, fact, phi_id,
                                     emit_norm_trans);
            return;
          }
          for (const auto &tgt_fact : next_facts) {
            const uint32_t tgt_id =
                (tgt_fact == fact) ? fact_id : get_or_add_fact_id(tgt_fact);
            const uint32_t ef_id = make_edge_function_id(
                m_problem.normal_edge_function(curr, succ, fact, tgt_fact));
            const uint32_t new_phi_id = compose_cached_id(ef_id, phi_id);
            on_normal_transition(Node(curr, fact), Node(succ, tgt_fact));
            add_jump_function_id(start_inst_id, start_inst, start_fact_id,
                                 start_fact, succ_id, succ, tgt_id, tgt_fact,
                                 new_phi_id);
          }
          return;
        }

        FactSet next_facts = m_problem.normal_flow(curr, succ, fact);
        preserve_zero(next_facts, fact);
        for (const auto &tgt_fact : next_facts) {
          const uint32_t tgt_id =
              (tgt_fact == fact) ? fact_id : get_or_add_fact_id(tgt_fact);
          uint32_t ef_id = kIdentityEfId;
          if (m_config.enable_edge_function_caching()) {
            const EdgeKey4 nkey{curr_id, succ_id, fact_id, tgt_id};
            if (const uint32_t *eit = m_normal_edge_cache.find(nkey)) {
              ef_id = *eit;
            } else {
              ef_id = make_edge_function_id(
                  m_problem.normal_edge_function(curr, succ, fact, tgt_fact));
              m_normal_edge_cache.try_emplace(nkey, ef_id);
            }
          } else {
            ef_id = make_edge_function_id(
                m_problem.normal_edge_function(curr, succ, fact, tgt_fact));
          }
          const uint32_t new_phi_id = compose_cached_id(ef_id, phi_id);
          on_normal_transition(Node(curr, fact), Node(succ, tgt_fact));
          add_jump_function_id(start_inst_id, start_inst, start_fact_id,
                               start_fact, succ_id, succ, tgt_id, tgt_fact,
                               new_phi_id);
        }
      };

      const InstSuccCache sc = m_inst_succ[curr_id];
      if (sc.id != kInvalidId) {
        process_normal_succ(sc.succ, sc.id);
      } else {
        const llvm::Instruction *single_succ_buf = nullptr;
        const auto succs =
            m_graph_context.get_successors_view(curr, single_succ_buf);
        if (succs.size() == 1) {
          const llvm::Instruction *succ = succs[0];
          const uint32_t succ_id = get_or_add_inst_id(succ);
          m_inst_succ[curr_id] = InstSuccCache{succ, succ_id};
          process_normal_succ(succ, succ_id);
        } else {
          for (const llvm::Instruction *succ : succs) {
            process_normal_succ(succ, get_or_add_inst_id(succ));
          }
        }
      }
    }

    m_steps_performed++;
  }

  if (!m_config.compute_values()) {
    if (m_config.enable_statistics()) {
      m_statistics.path_edges_total = m_recorded_path_edges.size();
      m_statistics.summary_edges_total = m_recorded_summary_edges.size();
      m_statistics.jump_functions_stored = m_jump_function_count;
      m_statistics.values_computed = 0;
      m_statistics.end_time = std::chrono::steady_clock::now();
      m_statistics.total_time_seconds =
          std::chrono::duration_cast<std::chrono::duration<double>>(
              m_statistics.end_time - m_statistics.start_time)
              .count();
    }
    return;
  }

  // Phase 2: compute values using compact jump functions
  struct ValueEdgeCompact {
    uint32_t target_inst_id = 0;
    uint32_t target_fact_id = 0;
    uint32_t ef_id = 0;
  };

  FlatHashMap<uint64_t, std::vector<ValueEdgeCompact>, U64Hash> value_edges;

  const size_t num_insts = m_id_to_inst.size();
  for (size_t target_id = 0; target_id < num_insts; ++target_id) {
    m_inst_jumps[target_id].for_each_jump(
        [&](uint32_t s_inst, uint32_t s_fact, uint32_t t_fact, uint32_t ef_id) {
          const uint64_t key = pack_pair_id(s_inst, s_fact);
          value_edges.try_emplace(key).first->push_back(ValueEdgeCompact{
              static_cast<uint32_t>(target_id), t_fact, ef_id});
        });
  }

  m_incoming.for_each([&](uint64_t callee_key, const IncomingList &inc_list) {
    const uint32_t callee_entry_id = static_cast<uint32_t>(callee_key >> 32);
    const uint32_t callee_fact_id = static_cast<uint32_t>(callee_key);
    const llvm::Instruction *callee_start = m_id_to_inst[callee_entry_id];
    const llvm::Function *callee =
        callee_start ? callee_start->getFunction() : nullptr;
    const Fact &callee_fact = m_id_to_fact[callee_fact_id];

    for (const auto &incoming : inc_list.items) {
      const auto *call_inst =
          llvm::cast<llvm::CallBase>(m_id_to_inst[incoming.call_id]);
      const Fact &call_fact = stored_work_fact(incoming.call_fact);
      const uint32_t call_phi_id = make_edge_function_id(
          m_problem.call_edge_function(call_inst, callee, call_fact,
                                       callee_fact));
      const uint32_t *jf_ptr = m_inst_jumps[incoming.call_id].find(
          incoming.start_inst_id, incoming.start_fact_id,
          incoming.call_fact_id);
      const uint32_t current_caller_phi_id = jf_ptr ? *jf_ptr : kIdentityEfId;
      const uint32_t composed_id =
          compose_cached_id(call_phi_id, current_caller_phi_id);
      const uint64_t caller_key =
          pack_pair_id(incoming.start_inst_id, incoming.start_fact_id);
      value_edges.try_emplace(caller_key)
          .first->push_back(ValueEdgeCompact{callee_entry_id, callee_fact_id,
                                             composed_id});
    }
  });

  m_inst_values.resize(num_insts);

  auto update_value = [&](uint32_t inst_id, uint32_t fact_id,
                          const Value &incoming_value) {
    auto &fact_map = m_inst_values[inst_id];
    auto res = fact_map.try_emplace(fact_id);
    if (res.second) {
      if (fact_map.size() == 1) {
        ++m_computed_value_inst_count;
      }
      *res.first = m_problem.join(m_problem.bottom_value(), incoming_value);
      return true;
    }
    Value joined = m_problem.join(*res.first, incoming_value);
    if (joined == *res.first) {
      return false;
    }
    *res.first = std::move(joined);
    return true;
  };

  std::vector<uint64_t> value_worklist;
  for (const auto &pair : ide_seeds.get_seeds()) {
    const llvm::Instruction *entry = pair.first;
    const uint32_t entry_id = get_or_add_inst_id(entry);
    if (entry_id >= m_inst_values.size()) {
      m_inst_values.resize(m_id_to_inst.size());
    }
    auto seed_values = pair.second;
    FactSet facts;
    for (const auto &fv : seed_values) {
      facts.insert(fv.first);
    }
    if (auto_zero) {
      bool has_zero = false;
      for (const auto &fact : facts) {
        if (m_problem.is_zero_fact(fact)) {
          has_zero = true;
          break;
        }
      }
      if (!has_zero) {
        const Fact zero_fact = m_problem.zero_fact();
        facts.insert(zero_fact);
        seed_values[zero_fact] = m_problem.top_value();
      }
    }
    for (const auto &fact : facts) {
      const uint32_t fid = get_or_add_fact_id(fact);
      auto it = seed_values.find(fact);
      Value seed_value =
          (it != seed_values.end()) ? it->second : m_problem.top_value();
      if (update_value(entry_id, fid, seed_value)) {
        value_worklist.push_back(pack_pair_id(entry_id, fid));
      }
    }
  }

  while (!value_worklist.empty()) {
    const uint64_t key = value_worklist.back();
    value_worklist.pop_back();
    const uint32_t start_inst_id = static_cast<uint32_t>(key >> 32);
    const uint32_t start_fact_id = static_cast<uint32_t>(key);
    if (start_inst_id >= m_inst_values.size()) {
      continue;
    }
    const Value *val_ptr = m_inst_values[start_inst_id].find(start_fact_id);
    if (!val_ptr) {
      continue;
    }
    const Value start_value = *val_ptr;

    const auto *edges_vec = value_edges.find(key);
    if (!edges_vec) {
      continue;
    }
    for (const ValueEdgeCompact &edge : *edges_vec) {
      const Value result_val = (edge.ef_id == kIdentityEfId)
                                   ? start_value
                                   : (*m_edge_functions[edge.ef_id])(start_value);
      if (update_value(edge.target_inst_id, edge.target_fact_id, result_val)) {
        value_worklist.push_back(
            pack_pair_id(edge.target_inst_id, edge.target_fact_id));
      }
    }
  }

  if (m_config.enable_statistics()) {
    m_statistics.path_edges_total = m_recorded_path_edges.size();
    m_statistics.summary_edges_total = m_recorded_summary_edges.size();
    m_statistics.jump_functions_stored = m_jump_function_count;
    m_statistics.values_computed = m_computed_value_inst_count;
    m_statistics.end_time = std::chrono::steady_clock::now();
    m_statistics.total_time_seconds =
        std::chrono::duration_cast<std::chrono::duration<double>>(
            m_statistics.end_time - m_statistics.start_time)
            .count();
  }
}

template <typename Problem>
typename IDESolver<Problem>::Value
IDESolver<Problem>::get_value_at(const llvm::Instruction *inst,
                                 const typename Problem::FactType &fact) const {
  const uint32_t inst_id = lookup_inst_id(inst);
  if (inst_id == kInvalidId || inst_id >= m_inst_values.size()) {
    return m_problem.bottom_value();
  }
  const uint32_t *fid = m_fact_to_id.find(fact);
  if (!fid) {
    return m_problem.bottom_value();
  }
  if (const Value *v = m_inst_values[inst_id].find(*fid)) {
    return *v;
  }
  return m_problem.bottom_value();
}

template <typename Problem>
typename IDESolver<Problem>::Value
IDESolver<Problem>::get_value_at_in_llvm_ssa(
    const llvm::Instruction *inst,
    const typename Problem::FactType &fact) const {
  if (inst->getType()->isVoidTy()) {
    return get_value_at(inst, fact);
  }
  if (const llvm::Instruction *next = inst->getNextNode()) {
    return get_value_at(next, fact);
  }
  if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(inst)) {
    llvm::BasicBlock *normal = invoke->getNormalDest();
    if (normal && !normal->empty()) {
      return get_value_at(&normal->front(), fact);
    }
  }
  return get_value_at(inst, fact);
}

template <typename Problem>
const std::unordered_map<const llvm::Instruction *,
                         std::unordered_map<typename Problem::FactType,
                                            typename Problem::ValueType>> &
IDESolver<Problem>::get_all_values() const {
  if (!m_values_materialized) {
    m_values.clear();
    const size_t n = m_inst_values.size();
    for (size_t inst_id = 0; inst_id < n; ++inst_id) {
      if (m_inst_values[inst_id].empty()) {
        continue;
      }
      auto &dst = m_values[m_id_to_inst[inst_id]];
      m_inst_values[inst_id].for_each([&](uint32_t fid, const Value &val) {
        dst.emplace(m_id_to_fact[fid], val);
      });
    }
    m_values_materialized = true;
  }
  return m_values;
}

template <typename Problem>
void IDESolver<Problem>::get_path_edges(
    std::vector<PathEdgeType> &out_edges) const {
  out_edges.clear();
  out_edges.reserve(m_recorded_path_edges.size());
  m_recorded_path_edges.for_each([&](const PackedEdge4 &e) {
    out_edges.emplace_back(m_id_to_inst[e.a], m_id_to_fact[e.b],
                           m_id_to_inst[e.c], m_id_to_fact[e.d]);
  });
}

template <typename Problem>
void IDESolver<Problem>::get_summary_edges(
    std::vector<SummaryEdge<Fact>> &out_edges) const {
  out_edges.clear();
  out_edges.reserve(m_recorded_summary_edges.size());
  m_recorded_summary_edges.for_each([&](const PackedEdge4 &e) {
    out_edges.emplace_back(
        llvm::cast_or_null<llvm::CallBase>(m_id_to_inst[e.a]),
        m_id_to_inst[e.c], m_id_to_fact[e.b], m_id_to_fact[e.d]);
  });
  std::sort(out_edges.begin(), out_edges.end());
}

} // namespace ifds
