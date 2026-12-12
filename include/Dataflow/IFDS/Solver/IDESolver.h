/*
 * IDE Solver
 *
 * This header provides the IDE (Interprocedural Distributive Environment)
 * solver for the IFDS framework with:
 * - Dense instruction, function, fact, and edge-function IDs
 * - Per-instruction L1-local flat jump-function tables
 * - Bounded 4-way combined flow/edge caches and memoized composition/join
 */

#pragma once

#include "Dataflow/IFDS/Core/FlatHashContainers.h"
#include "Dataflow/IFDS/Core/IFDSFramework.h"
#include "Dataflow/IFDS/Core/IFDSIDESolverConfig.h"
#include "Dataflow/IFDS/Core/IFDSIDESolverStatistics.h"
#include "Dataflow/IFDS/Core/SolverGraphContext.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>

namespace ifds {

// ============================================================================
// IDE Solver
// ============================================================================

template <typename Problem> class IDESolver {
public:
  using Fact = typename Problem::FactType;
  using FactSet = typename Problem::FactSet;
  using Value = typename Problem::ValueType;
  using EdgeFunction = typename Problem::EdgeFunction;
  using EdgeFunctionPtr = std::shared_ptr<EdgeFunction>;
  using Node = typename ExplodedSupergraph<Fact>::Node;
  using PathEdgeType = PathEdge<Fact>;
  using PathEdgeHashType = PathEdgeHash<Fact>;

  IDESolver(Problem &problem);
  ~IDESolver();

  void solve(const llvm::Module &module);

  void set_analysis_session(std::shared_ptr<AnalysisSession> session) {
    m_problem.set_analysis_session(std::move(session));
  }
  void set_icfg(std::shared_ptr<dataflow::controlflow::InterCFG> icfg) {
    m_graph_context.set_icfg(std::move(icfg));
  }
  void set_callee_provider(CalleeProvider provider) {
    m_graph_context.set_callee_provider(std::move(provider));
  }
  size_t get_sparse_transfers() const { return m_sparse_transfers; }

  // Solver configuration (unbalanced returns, etc.)
  void set_solver_config(IFDSIDESolverConfig config) {
    m_config = std::move(config);
  }
  IFDSIDESolverConfig &get_solver_config() { return m_config; }
  const IFDSIDESolverConfig &get_solver_config() const { return m_config; }

  // Bounded solver: optional step limit (0 = unbounded). When the bound is
  // reached, the solver stops and returns a partial result.
  void set_max_steps(size_t max_steps) { m_max_steps = max_steps; }
  size_t get_max_steps() const { return m_max_steps; }
  size_t get_steps_performed() const { return m_steps_performed; }
  bool bound_reached() const { return m_bound_reached; }

  // Query interface
  Value get_value_at(const llvm::Instruction *inst, const Fact &fact) const;
  /// Returns value at the given instruction in LLVM SSA style: for non-void
  /// instructions, returns value at the successor where the def is valid.
  Value get_value_at_in_llvm_ssa(const llvm::Instruction *inst,
                                 const Fact &fact) const;
  const std::unordered_map<const llvm::Instruction *,
                           std::unordered_map<Fact, Value>> &
  get_all_values() const;
  void get_path_edges(std::vector<PathEdgeType> &out_edges) const;
  void get_summary_edges(std::vector<SummaryEdge<Fact>> &out_edges) const;
  const IFDSIDESolverStatistics &get_statistics() const { return m_statistics; }

  /// Release tabulation-only state after a completed solve while retaining
  /// computed IDE values and explicitly recorded edge exports.  This is a
  /// useful memory reclamation point for long-running clients; a subsequent
  /// solve() rebuilds all of the released state automatically.
  void release_transient_storage();

protected:
  /// Whether the solver wants notifications for path edges even when the
  /// regular (debugging) path-edge table is disabled.  Alternative solver
  /// backends can use this hook to maintain a compact representation without
  /// forcing the pointer-rich table to stay alive.
  virtual bool wants_path_edge_callbacks() const {
    return m_config.record_edges();
  }
  virtual void on_path_edge_added(const PathEdgeType &edge) { (void)edge; }
  virtual void on_summary_edge_added(const SummaryEdge<Fact> &edge) {
    (void)edge;
  }
  virtual void on_normal_transition(const Node &source, const Node &target) {
    (void)source;
    (void)target;
  }
  virtual void on_call_transition(const Node &source, const Node &target) {
    (void)source;
    (void)target;
  }
  virtual void on_return_transition(const Node &source, const Node &target) {
    (void)source;
    (void)target;
  }
  virtual void on_call_to_return_transition(const Node &source,
                                            const Node &target) {
    (void)source;
    (void)target;
  }
  virtual void on_summary_transition(const Node &source, const Node &target) {
    (void)source;
    (void)target;
  }

private:
  static constexpr bool kExactFactEq = fact_has_exact_equality<Fact>::value;
  static constexpr uint32_t kInvalidId = std::numeric_limits<uint32_t>::max();
  static constexpr uint32_t kIdentityEfId = 0;
  static constexpr uint32_t kAllTopEfId = 1;
  static constexpr uint32_t kAllBottomEfId = 2;
  static constexpr uint32_t kEmptySliceId = BoundedFlowCache::kValueMask;
  static constexpr uint32_t kIdentitySliceId = BoundedFlowCache::kValueMask - 1;

  using WorkStoredFact = std::conditional_t<kExactFactEq, uint32_t, Fact>;

  struct WorkItemExact {
    uint32_t start_inst;
    uint32_t start_fact;
    uint32_t target_inst;
    uint32_t target_fact_id;
    uint32_t ef_id;
  };

  struct WorkItemFull {
    uint32_t start_inst;
    uint32_t start_fact;
    uint32_t target_inst;
    uint32_t target_fact_id;
    uint32_t ef_id;
    Fact target_fact;
  };

  using WorkItem = std::conditional_t<kExactFactEq, WorkItemExact, WorkItemFull>;

  struct InstSuccCache {
    const llvm::Instruction *succ = nullptr;
    uint32_t id = kInvalidId;
  };

  struct FuncMeta {
    const llvm::Instruction *entry = nullptr;
    uint32_t entry_id = kInvalidId;
    bool is_defined = false;
  };

  struct CachedEdgeSlice {
    uint32_t offset = 0;
    uint32_t count = 0;
  };

  struct InstJumpState {
    uint32_t primary_start_inst = kInvalidId;
    FlatU64ToU32Map primary_jumps; // (start_fact_id << 32) | target_fact_id
    std::unique_ptr<FlatPackedEdge3ToU32Map> extra_jumps;

    std::pair<uint32_t *, bool> find_or_insert_slot(uint32_t start_inst_id,
                                                    uint32_t start_fact_id,
                                                    uint32_t target_fact_id,
                                                    uint32_t ef_id) {
      if (primary_start_inst == start_inst_id) {
        return primary_jumps.find_or_insert(
            (static_cast<uint64_t>(start_fact_id) << 32) | target_fact_id,
            ef_id);
      }
      if (primary_start_inst == kInvalidId) {
        primary_start_inst = start_inst_id;
        return primary_jumps.find_or_insert(
            (static_cast<uint64_t>(start_fact_id) << 32) | target_fact_id,
            ef_id);
      }
      if (!extra_jumps) {
        extra_jumps = std::make_unique<FlatPackedEdge3ToU32Map>();
      }
      return extra_jumps->find_or_insert(start_inst_id, start_fact_id,
                                         target_fact_id, ef_id);
    }

    const uint32_t *find(uint32_t start_inst_id, uint32_t start_fact_id,
                         uint32_t target_fact_id) const noexcept {
      if (primary_start_inst == start_inst_id) {
        return primary_jumps.find(
            (static_cast<uint64_t>(start_fact_id) << 32) | target_fact_id);
      }
      if (!extra_jumps) {
        return nullptr;
      }
      return extra_jumps->find(start_inst_id, start_fact_id, target_fact_id);
    }

    template <typename Fn> void for_each_jump(Fn &&fn) const {
      if (primary_start_inst != kInvalidId) {
        primary_jumps.for_each([&](uint64_t packed, uint32_t ef_id) {
          fn(primary_start_inst, static_cast<uint32_t>(packed >> 32),
             static_cast<uint32_t>(packed), ef_id);
        });
      }
      if (extra_jumps) {
        extra_jumps->for_each(
            [&](uint32_t s_inst, uint32_t s_fact, uint32_t t_fact,
                uint32_t ef_id) { fn(s_inst, s_fact, t_fact, ef_id); });
      }
    }
  };

  struct IncomingEdgeCompact {
    uint32_t call_id = 0;
    uint32_t call_fact_id = 0;
    uint32_t start_inst_id = 0;
    uint32_t start_fact_id = 0;
    WorkStoredFact call_fact{};
    WorkStoredFact start_fact{};
  };

  struct IncomingList {
    llvm::SmallVector<IncomingEdgeCompact, 4> items;
    std::unique_ptr<FlatPackedEdge4Set> seen;

    void insert(uint32_t call_id, uint32_t call_fact_id, uint32_t start_inst_id,
                uint32_t start_fact_id, const WorkStoredFact &call_fact,
                const WorkStoredFact &start_fact) {
      if (seen) {
        if (seen->insert(call_id, call_fact_id, start_inst_id, start_fact_id)) {
          items.push_back(IncomingEdgeCompact{call_id, call_fact_id,
                                              start_inst_id, start_fact_id,
                                              call_fact, start_fact});
        }
        return;
      }
      for (const auto &existing : items) {
        if (existing.call_id == call_id &&
            existing.call_fact_id == call_fact_id &&
            existing.start_inst_id == start_inst_id &&
            existing.start_fact_id == start_fact_id) {
          return;
        }
      }
      if (items.size() < 8) {
        items.push_back(IncomingEdgeCompact{call_id, call_fact_id,
                                            start_inst_id, start_fact_id,
                                            call_fact, start_fact});
        return;
      }
      seen = std::make_unique<FlatPackedEdge4Set>();
      for (const auto &existing : items) {
        seen->insert(existing.call_id, existing.call_fact_id,
                     existing.start_inst_id, existing.start_fact_id);
      }
      if (seen->insert(call_id, call_fact_id, start_inst_id, start_fact_id)) {
        items.push_back(IncomingEdgeCompact{call_id, call_fact_id,
                                            start_inst_id, start_fact_id,
                                            call_fact, start_fact});
      }
    }
  };

  struct EndSummaryCompact {
    uint32_t exit_inst_id = 0;
    uint32_t exit_fact_id = 0;
    uint32_t ef_id = 0;
    WorkStoredFact exit_fact{};
  };

  struct EndSummaryList {
    llvm::SmallVector<EndSummaryCompact, 4> items;
    std::unique_ptr<FlatPackedEdge3Set> seen;

    bool insert(uint32_t exit_inst_id, uint32_t exit_fact_id, uint32_t ef_id,
                const WorkStoredFact &exit_fact) {
      if (seen) {
        if (seen->insert(exit_inst_id, exit_fact_id, ef_id)) {
          items.push_back(EndSummaryCompact{exit_inst_id, exit_fact_id, ef_id,
                                            exit_fact});
          return true;
        }
        return false;
      }
      for (const auto &existing : items) {
        if (existing.exit_inst_id == exit_inst_id &&
            existing.exit_fact_id == exit_fact_id &&
            existing.ef_id == ef_id) {
          return false;
        }
      }
      if (items.size() < 8) {
        items.push_back(
            EndSummaryCompact{exit_inst_id, exit_fact_id, ef_id, exit_fact});
        return true;
      }
      seen = std::make_unique<FlatPackedEdge3Set>();
      for (const auto &existing : items) {
        seen->insert(existing.exit_inst_id, existing.exit_fact_id,
                     existing.ef_id);
      }
      if (seen->insert(exit_inst_id, exit_fact_id, ef_id)) {
        items.push_back(
            EndSummaryCompact{exit_inst_id, exit_fact_id, ef_id, exit_fact});
        return true;
      }
      return false;
    }
  };

  struct EdgeKey4 {
    uint32_t a = 0;
    uint32_t b = 0;
    uint32_t c = 0;
    uint32_t d = 0;

    bool operator==(const EdgeKey4 &other) const noexcept {
      return a == other.a && b == other.b && c == other.c && d == other.d;
    }
  };

  struct EdgeKey4Hash {
    size_t operator()(const EdgeKey4 &k) const noexcept {
      const uint64_t ab = (static_cast<uint64_t>(k.a) << 32) | k.b;
      const uint64_t cd = (static_cast<uint64_t>(k.c) << 32) | k.d;
      return static_cast<size_t>(
          detail::mix_u64(ab) ^
          (detail::mix_u64(cd) * 0x9e3779b97f4a7c15ULL));
    }
  };

  struct U64Hash {
    size_t operator()(uint64_t v) const noexcept {
      return static_cast<size_t>(detail::mix_u64(v));
    }
  };

  static uint64_t pack_pair_id(uint32_t hi, uint32_t lo) noexcept {
    return (static_cast<uint64_t>(hi) << 32) | lo;
  }

  uint32_t get_or_add_inst_id(const llvm::Instruction *inst);
  uint32_t lookup_inst_id(const llvm::Instruction *inst) const;
  uint32_t get_or_add_func_id(const llvm::Function *func);
  uint32_t get_or_add_fact_id(const Fact &fact);
  uint32_t resolve_single_return_site_id(uint32_t call_id,
                                         const llvm::Instruction *ret_site);

  const Fact &item_target_fact(const WorkItem &item) const {
    if constexpr (kExactFactEq) {
      return m_id_to_fact[item.target_fact_id];
    } else {
      return item.target_fact;
    }
  }
  const Fact &stored_work_fact(const WorkStoredFact &wf) const {
    if constexpr (kExactFactEq) {
      return m_id_to_fact[wf];
    } else {
      return wf;
    }
  }
  WorkStoredFact to_work_stored_fact(uint32_t fid, const Fact &fact) const {
    if constexpr (kExactFactEq) {
      (void)fact;
      return fid;
    } else {
      (void)fid;
      return fact;
    }
  }
  WorkItem make_work_item(uint32_t start_inst, uint32_t start_fact,
                          uint32_t target_inst, uint32_t target_fact_id,
                          const Fact &target_fact, uint32_t ef_id) const {
    if constexpr (kExactFactEq) {
      (void)target_fact;
      return WorkItemExact{start_inst, start_fact, target_inst, target_fact_id,
                           ef_id};
    } else {
      return WorkItemFull{start_inst,     start_fact, target_inst,
                          target_fact_id, ef_id,      target_fact};
    }
  }

  // EdgeFunction ID helpers (IDs avoid shared_ptr atomic refcount churn)
  uint32_t make_edge_function_id(const EdgeFunction &ef);
  uint32_t compose_cached_id(uint32_t f1_id, uint32_t f2_id);
  uint32_t join_cached_id(uint32_t f1_id, uint32_t f2_id);
  bool join_contains_id(uint32_t aggregate_id, uint32_t member_id) const;
  void record_join_members_id(uint32_t aggregate_id, uint32_t f1_id,
                              uint32_t f2_id);

  Problem &m_problem;
  IFDSIDESolverConfig m_config;
  IFDSIDESolverStatistics m_statistics;
  SolverGraphContext<Fact, Problem> m_graph_context;
  std::unique_ptr<lotus::AliasAnalysisWrapper> m_owned_alias_analysis;
  bool m_injected_alias_analysis = false;

  // Bounded solver state (0 = unbounded)
  size_t m_max_steps = 0;
  size_t m_steps_performed = 0;
  size_t m_sparse_transfers = 0;
  bool m_bound_reached = false;

  // Dense interners
  llvm::DenseMap<const llvm::Instruction *, uint32_t> m_inst_to_id;
  std::vector<const llvm::Instruction *> m_id_to_inst;
  std::vector<InstSuccCache> m_inst_succ;
  llvm::DenseMap<const llvm::Function *, uint32_t> m_func_to_id;
  std::vector<const llvm::Function *> m_id_to_func;
  std::vector<FuncMeta> m_func_meta;
  FlatHashMap<Fact, uint32_t> m_fact_to_id;
  std::vector<Fact> m_id_to_fact;

  // Compact computed values per instruction ID + lazy legacy view
  std::vector<FlatHashMap<uint32_t, Value>> m_inst_values;
  size_t m_computed_value_inst_count = 0;
  mutable std::unordered_map<const llvm::Instruction *,
                             std::unordered_map<Fact, Value>>
      m_values;
  mutable bool m_values_materialized = false;

  // Sharded per-instruction jump functions + summary/incoming tables
  std::vector<InstJumpState> m_inst_jumps;
  size_t m_jump_function_count = 0;
  FlatHashMap<uint64_t, IncomingList, U64Hash> m_incoming;
  FlatHashMap<uint64_t, EndSummaryList, U64Hash> m_end_summaries;

  // Edge function table & compose/join memoization keyed by IDs
  std::vector<EdgeFunctionPtr> m_edge_functions;
  std::vector<std::pair<Value, uint32_t>> m_const_ef_cache;
  FlatHashMap<uint64_t, uint32_t, U64Hash> m_compose_cache;
  FlatHashMap<uint64_t, uint32_t, U64Hash> m_join_cache;
  llvm::DenseMap<uint32_t, FlatU32Set> m_join_members;

  // Combined flow+edge caches (default path) + fallback edge caches
  BoundedFlowCache m_normal_flow_cache{1ULL << 17};
  BoundedFlowCache m_ctr_flow_cache{1ULL << 14};
  std::vector<CachedEdgeSlice> m_flow_slices;
  std::vector<uint32_t> m_flow_arena_ids;
  std::vector<uint32_t> m_flow_arena_ef_ids;
  std::vector<Fact> m_flow_arena_facts;
  FlatHashMap<EdgeKey4, uint32_t, EdgeKey4Hash> m_normal_edge_cache;
  FlatHashMap<EdgeKey4, uint32_t, EdgeKey4Hash> m_call_to_return_edge_cache;

  // Worklist & explicitly recorded exports (only when record_edges() is true)
  std::vector<WorkItem> m_worklist;
  FlatPackedEdge4Set m_recorded_path_edges;
  FlatPackedEdge4Set m_recorded_summary_edges;
};

} // namespace ifds

#include "Dataflow/IFDS/Solver/IDESolver.tpp"
