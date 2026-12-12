/*
 * IFDS Solver (Sequential)
 *
 * This header provides the sequential IFDS tabulation solver.
 */

#pragma once

#include "Dataflow/ControlFlow/InterCFG.h"
#include "Dataflow/IFDS/Core/FlatHashContainers.h"
#include "Dataflow/IFDS/Core/IFDSFramework.h"
#include "Dataflow/IFDS/Core/IFDSIDESolverConfig.h"
#include "Dataflow/IFDS/Core/SolverGraphContext.h"
#include "Dataflow/IFDS/Core/SolverRunState.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace ifds {

template <typename T, typename U> struct PairHash {
  size_t operator()(const std::pair<T, U> &p) const {
    // Use FNV-1a-style mixing to avoid the collision problems of XOR-shifting
    // aligned pointer hashes by 1 bit.
    size_t h = 14695981039346656037ULL;
    h ^= std::hash<T>{}(p.first);
    h *= 1099511628211ULL;
    h ^= std::hash<U>{}(p.second);
    h *= 1099511628211ULL;
    return h;
  }
};

template <typename A, typename B, typename C> struct TripleHash {
  size_t operator()(const std::tuple<A, B, C> &t) const {
    size_t h = 14695981039346656037ULL;
    h ^= std::hash<A>{}(std::get<0>(t));
    h *= 1099511628211ULL;
    h ^= std::hash<B>{}(std::get<1>(t));
    h *= 1099511628211ULL;
    h ^= std::hash<C>{}(std::get<2>(t));
    h *= 1099511628211ULL;
    return h;
  }
};

template <typename A, typename B, typename C> struct TripleEq {
  bool operator()(const std::tuple<A, B, C> &lhs,
                  const std::tuple<A, B, C> &rhs) const {
    return std::get<0>(lhs) == std::get<0>(rhs) &&
           std::get<1>(lhs) == std::get<1>(rhs) &&
           std::get<2>(lhs) == std::get<2>(rhs);
  }
};

// ============================================================================
// IFDS Solver (Sequential)
// ============================================================================

template <typename Problem> class IFDSSolver {
public:
  using Fact = typename Problem::FactType;
  using FactSet = typename Problem::FactSet;
  using Node = typename ExplodedSupergraph<Fact>::Node;
  using NodeHash = typename ExplodedSupergraph<Fact>::NodeHash;

  IFDSSolver(Problem &problem);
  ~IFDSSolver();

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

  // Solver configuration (return sites, unbalanced returns, etc.)
  void set_solver_config(IFDSIDESolverConfig config) {
    m_config = std::move(config);
  }
  IFDSIDESolverConfig &get_solver_config() { return m_config; }
  const IFDSIDESolverConfig &get_solver_config() const { return m_config; }

  // Bounded solver: optional step limit (0 = unbounded). When the bound is
  // reached, the solver stops and returns a partial result; no exception is
  // thrown.
  void set_max_steps(size_t max_steps) { m_max_steps = max_steps; }
  size_t get_max_steps() const { return m_max_steps; }
  size_t get_steps_performed() const { return m_steps_performed; }
  bool bound_reached() const { return m_bound_reached; }

  // Query interface for analysis results
  FactSet get_facts_at_entry(const llvm::Instruction *inst) const;
  FactSet get_facts_at_exit(const llvm::Instruction *inst) const;

  /// Returns facts at the given instruction in LLVM SSA style: for non-void
  /// instructions (e.g. load), returns facts at the successor instruction(s)
  /// where the defined value is valid; for void (e.g. terminator), returns
  /// facts at exit of this instruction.
  FactSet get_facts_at_in_llvm_ssa(const llvm::Instruction *inst) const;

  // Get all path edges (for debugging/analysis)
  void get_path_edges(std::vector<PathEdge<Fact>> &out_edges) const;

  // Get all summary edges (for debugging/analysis)
  void get_summary_edges(std::vector<SummaryEdge<Fact>> &out_edges) const;

  // Check if a fact reaches a specific instruction
  bool fact_reaches(const Fact &fact, const llvm::Instruction *inst) const;

  // Legacy compatibility methods for existing tools
  std::unordered_map<Node, FactSet, NodeHash> get_all_results() const;
  FactSet get_facts_at(const Node &node) const;

private:
  using PathEdgeType = PathEdge<Fact>;
  using SummaryEdgeType = SummaryEdge<Fact>;
  static constexpr bool kExactFactEq = fact_has_exact_equality<Fact>::value;
  static constexpr uint32_t kInvalidId = std::numeric_limits<uint32_t>::max();
  using WorkTargetFact = std::conditional_t<kExactFactEq, uint32_t, Fact>;

  struct WorkItemExact {
    uint32_t start_inst;
    uint32_t start_fact;
    uint32_t target_inst;
    uint32_t target_fact_id;
  };

  struct WorkItemFull {
    uint32_t start_inst;
    uint32_t start_fact;
    uint32_t target_inst;
    uint32_t target_fact_id;
    Fact target_fact;
  };

  using WorkItem = std::conditional_t<kExactFactEq, WorkItemExact, WorkItemFull>;

  struct InstPathState {
    uint32_t primary_start_inst = kInvalidId;
    FlatU64Set primary_pairs; // (start_fact_id << 32) | target_fact_id
    std::unique_ptr<FlatPackedEdge3Set> extra_edges;

    bool insert(uint32_t start_inst_id, uint32_t start_fact_id,
                uint32_t target_fact_id) {
      if (primary_start_inst == start_inst_id) {
        return primary_pairs.insert(
            (static_cast<uint64_t>(start_fact_id) << 32) | target_fact_id);
      }
      if (primary_start_inst == kInvalidId) {
        primary_start_inst = start_inst_id;
        return primary_pairs.insert(
            (static_cast<uint64_t>(start_fact_id) << 32) | target_fact_id);
      }
      if (!extra_edges) {
        extra_edges = std::make_unique<FlatPackedEdge3Set>();
      }
      return extra_edges->insert(start_inst_id, start_fact_id, target_fact_id);
    }

    template <typename Fn> void for_each_edge(Fn &&fn) const {
      if (primary_start_inst != kInvalidId) {
        primary_pairs.for_each([&](uint64_t packed) {
          fn(primary_start_inst, static_cast<uint32_t>(packed >> 32),
             static_cast<uint32_t>(packed));
        });
      }
      if (extra_edges) {
        extra_edges->for_each(
            [&](const PackedEdge3 &e) { fn(e.a, e.b, e.c); });
      }
    }
  };

  struct FlowKey3 {
    uint32_t inst_id = 0;
    uint32_t next_id = 0;
    uint32_t fact_id = 0;

    bool operator==(const FlowKey3 &other) const noexcept {
      return inst_id == other.inst_id && next_id == other.next_id &&
             fact_id == other.fact_id;
    }
  };

  struct FlowKey3Hash {
    size_t operator()(const FlowKey3 &k) const noexcept {
      const uint64_t ab = (static_cast<uint64_t>(k.inst_id) << 32) | k.next_id;
      return static_cast<size_t>(
          detail::mix_u64(ab) ^
          (detail::mix_u64(k.fact_id) * 0x9e3779b97f4a7c15ULL));
    }
  };

  struct CachedFlowSlice {
    static constexpr uint32_t kIdentity = std::numeric_limits<uint32_t>::max();
    uint32_t offset = 0;
    uint32_t count = 0;
  };
  static constexpr uint32_t kEmptySliceId = BoundedFlowCache::kValueMask;
  static constexpr uint32_t kIdentitySliceId = BoundedFlowCache::kValueMask - 1;

  struct InstSuccCache {
    const llvm::Instruction *succ = nullptr;
    uint32_t id = kInvalidId;
  };

  struct FuncMeta {
    const llvm::Instruction *entry = nullptr;
    uint32_t entry_id = kInvalidId;
    bool is_defined = false;
  };

  struct ExitSummaryItem {
    uint32_t exit_inst_id = 0;
    uint32_t exit_fact_id = 0;
    WorkTargetFact exit_fact{};
  };

  struct ExitSummaryList {
    llvm::SmallVector<ExitSummaryItem, 4> items;
    std::unique_ptr<llvm::DenseSet<uint64_t>> seen;

    void insert(uint32_t exit_inst_id, uint32_t exit_fact_id,
                const WorkTargetFact &exit_fact) {
      const uint64_t packed =
          (static_cast<uint64_t>(exit_inst_id) << 32) | exit_fact_id;
      if (seen) {
        if (seen->insert(packed).second)
          items.push_back(
              ExitSummaryItem{exit_inst_id, exit_fact_id, exit_fact});
        return;
      }
      for (const auto &existing : items) {
        if (existing.exit_inst_id == exit_inst_id &&
            existing.exit_fact_id == exit_fact_id)
          return;
      }
      if (items.size() < 8) {
        items.push_back(
            ExitSummaryItem{exit_inst_id, exit_fact_id, exit_fact});
        return;
      }
      seen = std::make_unique<llvm::DenseSet<uint64_t>>();
      for (const auto &existing : items) {
        seen->insert((static_cast<uint64_t>(existing.exit_inst_id) << 32) |
                     existing.exit_fact_id);
      }
      if (seen->insert(packed).second)
        items.push_back(
            ExitSummaryItem{exit_inst_id, exit_fact_id, exit_fact});
    }
  };

  struct CallEdgeItem {
    uint32_t call_id = 0;
    uint32_t call_fact_id = 0;
    uint32_t src_inst_id = 0;
    uint32_t src_fact_id = 0;
    WorkTargetFact call_fact{};
  };

  struct CallEdgeList {
    llvm::SmallVector<CallEdgeItem, 4> items;
    std::unique_ptr<FlatPackedEdge4Set> seen;

    void insert(uint32_t call_id, uint32_t call_fact_id, uint32_t src_inst_id,
                uint32_t src_fact_id, const WorkTargetFact &call_fact) {
      if (seen) {
        if (seen->insert(call_id, call_fact_id, src_inst_id, src_fact_id))
          items.push_back(CallEdgeItem{call_id, call_fact_id, src_inst_id,
                                       src_fact_id, call_fact});
        return;
      }
      for (const auto &existing : items) {
        if (existing.call_id == call_id &&
            existing.call_fact_id == call_fact_id &&
            existing.src_inst_id == src_inst_id &&
            existing.src_fact_id == src_fact_id)
          return;
      }
      if (items.size() < 8) {
        items.push_back(CallEdgeItem{call_id, call_fact_id, src_inst_id,
                                     src_fact_id, call_fact});
        return;
      }
      seen = std::make_unique<FlatPackedEdge4Set>();
      for (const auto &existing : items)
        seen->insert(existing.call_id, existing.call_fact_id,
                     existing.src_inst_id, existing.src_fact_id);
      if (seen->insert(call_id, call_fact_id, src_inst_id, src_fact_id))
        items.push_back(CallEdgeItem{call_id, call_fact_id, src_inst_id,
                                     src_fact_id, call_fact});
    }
  };

  struct U64Hash {
    size_t operator()(uint64_t v) const noexcept {
      return static_cast<size_t>(detail::mix_u64(v));
    }
  };

  Problem &m_problem;
  IFDSIDESolverConfig m_config;
  std::unique_ptr<lotus::AliasAnalysisWrapper> m_owned_alias_analysis;
  bool m_injected_alias_analysis = false;

  // Bounded solver state (0 = unbounded)
  size_t m_max_steps = 0;
  size_t m_steps_performed = 0;
  size_t m_sparse_transfers = 0;
  bool m_bound_reached = false;

  // Dense interners for instructions, functions, and facts
  llvm::DenseMap<const llvm::Instruction *, uint32_t> m_inst_to_id;
  std::vector<const llvm::Instruction *> m_id_to_inst;
  std::vector<InstSuccCache> m_inst_succ;
  llvm::DenseMap<const llvm::Function *, uint32_t> m_func_to_id;
  std::vector<const llvm::Function *> m_id_to_func;
  std::vector<FuncMeta> m_func_meta;
  FlatHashMap<Fact, uint32_t> m_fact_to_id;
  std::vector<Fact> m_id_to_fact;

  // Sharded per-instruction path edges + compact sequential edge & fact state
  std::vector<InstPathState> m_inst_paths;
  size_t m_path_edge_count = 0;
  FlatPackedEdge4Set m_summary_edges;
  std::vector<WorkItem> m_worklist;
  // m_entry_fact_ids and override maps are populated only when !kExactFactEq.
  std::vector<FlatU32Set> m_entry_fact_ids;
  std::vector<FlatU32Set> m_exit_fact_ids;
  FlatHashMap<uint64_t, Fact, U64Hash> m_entry_fact_overrides;
  FlatHashMap<uint64_t, Fact, U64Hash> m_exit_fact_overrides;

  // Summaries and incoming caller contexts keyed by (func_id << 32) | fact_id
  FlatHashMap<uint64_t, ExitSummaryList, U64Hash> m_summaries;
  FlatHashMap<uint64_t, CallEdgeList, U64Hash> m_call_edge_info;

  // Flow function caches pointing into flat arenas (bounded 4-way cache lines)
  BoundedFlowCache m_normal_flow_cache{1ULL << 17};
  BoundedFlowCache m_call_to_return_flow_cache{1ULL << 14};
  std::vector<CachedFlowSlice> m_flow_slices;
  std::vector<uint32_t> m_flow_arena_ids;
  std::vector<Fact> m_flow_arena_facts;

  SolverGraphContext<Fact, Problem> m_graph_context;

  // Interning helpers
  uint32_t get_or_add_inst_id(const llvm::Instruction *inst);
  uint32_t lookup_inst_id(const llvm::Instruction *inst) const;
  uint32_t get_or_add_func_id(const llvm::Function *func);
  uint32_t get_or_add_fact_id(const Fact &fact);
  static uint64_t pack_pair_id(uint32_t hi, uint32_t lo) noexcept {
    return (static_cast<uint64_t>(hi) << 32) | lo;
  }
  const Fact &item_target_fact(const WorkItem &item) const {
    if constexpr (kExactFactEq) {
      return m_id_to_fact[item.target_fact_id];
    } else {
      return item.target_fact;
    }
  }
  uint32_t item_target_fact_id(const WorkItem &item) const noexcept {
    return item.target_fact_id;
  }
  void record_exit_fact(uint32_t inst_id, uint32_t fact_id, const Fact &fact) {
    if constexpr (kExactFactEq) {
      (void)fact;
      m_exit_fact_ids[inst_id].insert(fact_id);
    } else {
      if (m_exit_fact_ids[inst_id].insert(fact_id) &&
          !fact_payload_traits<Fact>::exact_equal(fact,
                                                  m_id_to_fact[fact_id])) {
        m_exit_fact_overrides.try_emplace(pack_pair_id(inst_id, fact_id),
                                          fact);
      }
    }
  }
  const Fact &stored_work_fact(const WorkTargetFact &wf) const {
    if constexpr (kExactFactEq) {
      return m_id_to_fact[wf];
    } else {
      return wf;
    }
  }
  WorkTargetFact to_work_fact(uint32_t fid, const Fact &fact) const {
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
                          const Fact &target_fact) const {
    if constexpr (kExactFactEq) {
      (void)target_fact;
      return WorkItemExact{start_inst, start_fact, target_inst, target_fact_id};
    } else {
      return WorkItemFull{start_inst, start_fact, target_inst, target_fact_id,
                          target_fact};
    }
  }
  uint32_t store_flow_slice_id(const FactSet &facts, uint32_t input_fact_id,
                                 const Fact &input_fact);
  template <typename OnTransition>
  void propagate_flow_slice_id(uint32_t slice_id, uint32_t start_inst_id,
                               uint32_t start_fact_id, uint32_t curr_id,
                               const llvm::Instruction *curr, uint32_t next_id,
                               const llvm::Instruction *next,
                               uint32_t src_fact_id, const Fact &src_fact,
                               OnTransition &&on_transition);
  uint32_t resolve_single_return_site_id(uint32_t call_id,
                                         const llvm::Instruction *ret_site);
  template <typename OnTransition>
  void propagate_flow_set(const FactSet &facts, uint32_t start_inst_id,
                          uint32_t start_fact_id, uint32_t curr_id,
                          const llvm::Instruction *curr, uint32_t next_id,
                          const llvm::Instruction *next, uint32_t src_fact_id,
                          const Fact &src_fact, OnTransition &&on_transition);
  FactSet extract_id_set(const FlatU32Set &ids) const;
  FactSet extract_id_set_with_overrides(
      uint32_t inst_id, const FlatU32Set &ids,
      const FlatHashMap<uint64_t, Fact, U64Hash> &overrides) const;

  // Core IFDS Tabulation Algorithm Methods
  bool propagate_path_edge(const PathEdgeType &edge);
  bool propagate_path_edge_ids(uint32_t start_inst_id, uint32_t start_fact_id,
                               uint32_t target_inst_id,
                               const llvm::Instruction *target_inst,
                               uint32_t target_fact_id, const Fact &target_fact);
  void process_normal_edge(const WorkItem &current_item,
                           const llvm::Instruction *curr,
                           const llvm::Instruction *next, uint32_t next_id);
  void process_call_edge(const WorkItem &current_item,
                         const llvm::CallBase *call,
                         const llvm::Function *callee);
  void process_return_edge(const WorkItem &current_item,
                           const llvm::ReturnInst *ret);
  void process_call_to_return_edge(const WorkItem &current_item,
                                   const llvm::CallBase *call);

  // Helper methods: return sites = all CFG successors of the call (e.g. normal
  // + unwind for invoke)
  std::vector<const llvm::Instruction *>
  get_return_sites(const llvm::CallBase *call) const;
  std::vector<const llvm::Instruction *>
  get_successors(const llvm::Instruction *inst) const;

  // Initialization methods
  void initialize_call_graph(const llvm::Module &module);
  void build_cfg_successors(const llvm::Module &module);
  void initialize_worklist(const llvm::Module &module);
  void run_tabulation();

  const llvm::Function *get_main_function(const llvm::Module &module);

protected:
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
};

} // namespace ifds

#include "Dataflow/IFDS/Solver/IFDSSolver.tpp"
