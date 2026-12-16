#pragma once

#include "Alias/Infrastructure/AliasAnalysisWrapper/AAConfig.h"
#include "Analysis/CFG/SparseControlFlow.h"
#include "Analysis/CallGraph/CallGraph.h"
#include "Annotation/Taint/TaintConfigParser.h"
#include "Dataflow/ControlFlow/InterCFG.h"
#include "Dataflow/IFDS/Core/SharedAnalysisServices.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/IR/InstrTypes.h>

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace lotus {
class AliasAnalysisWrapper;
class DIBasedTypeHierarchy;
class LLVMVFTableProvider;
} // namespace lotus

namespace ifds {

// Keep wrapper construction, destruction and queries out of the solver
// templates. Both session-backed and standalone solvers use this interface.
namespace detail {
struct AliasDeleter {
  void operator()(lotus::AliasAnalysisWrapper *aa) const noexcept;
};
using OwnedAliasAnalysis =
    std::unique_ptr<lotus::AliasAnalysisWrapper, AliasDeleter>;
OwnedAliasAnalysis make_alias_analysis(const llvm::Module &module,
                                       const lotus::AAConfig &config);
bool alias_initialized(const lotus::AliasAnalysisWrapper *aa);
bool may_alias(lotus::AliasAnalysisWrapper &aa, const llvm::Value *a,
               const llvm::Value *b);
} // namespace detail

struct CalleeTargets {
  std::vector<const llvm::Function *> functions;
  // Incomplete target sets also carry an unknown callee to bypass flows.
  bool complete = false;
};
using CalleeProvider = std::function<CalleeTargets(const llvm::CallBase &)>;

/// Reusable graph snapshot. The module and context must outlive it.
class AnalysisGraph {
public:
  using Instructions = std::vector<const llvm::Instruction *>;
  using Callees = std::vector<const llvm::Function *>;
  using Calls = std::vector<const llvm::CallBase *>;
  AnalysisGraph(llvm::Module &module,
                std::shared_ptr<dataflow::controlflow::InterCFG> icfg = {},
                CalleeProvider provider = {},
                lotus::SparseLLVMControlFlow::AliasCheckFn may_alias = {});
  llvm::Module &module() const { return m_module; }
  const Instructions &successors(const llvm::Instruction *inst) const;
  const Instructions &return_sites(const llvm::CallBase *call) const;
  llvm::ArrayRef<const llvm::Instruction *>
  successors_view(const llvm::Instruction *inst,
                  const llvm::Instruction *&single_buf) const {
    if (!m_has_injected_icfg && inst && !inst->isTerminator()) {
      single_buf = inst->getNextNode();
      return single_buf
                 ? llvm::ArrayRef<const llvm::Instruction *>(&single_buf, 1)
                 : llvm::ArrayRef<const llvm::Instruction *>();
    }
    auto it = m_successors.find(inst);
    return it == m_successors.end()
               ? llvm::ArrayRef<const llvm::Instruction *>()
               : llvm::ArrayRef<const llvm::Instruction *>(it->second);
  }
  llvm::ArrayRef<const llvm::Instruction *>
  return_sites_view(const llvm::CallBase *call,
                    const llvm::Instruction *&single_buf) const {
    if (!m_has_injected_icfg && call && !call->isTerminator()) {
      single_buf = call->getNextNode();
      return single_buf
                 ? llvm::ArrayRef<const llvm::Instruction *>(&single_buf, 1)
                 : llvm::ArrayRef<const llvm::Instruction *>();
    }
    auto it = m_return_sites.find(call);
    return it == m_return_sites.end()
               ? llvm::ArrayRef<const llvm::Instruction *>()
               : llvm::ArrayRef<const llvm::Instruction *>(it->second);
  }
  const std::unordered_map<const llvm::CallBase *, Callees> &callees() const {
    return m_callees;
  }
  const std::unordered_map<const llvm::Function *, Calls> &callers() const {
    return m_callers;
  }
  const lotus::SparseLLVMBasedICFG &sparse_cfg() const { return m_sparse; }

private:
  llvm::Module &m_module;
  std::shared_ptr<dataflow::controlflow::InterCFG> m_icfg;
  lotus::SparseLLVMBasedICFG m_sparse;
  bool m_has_injected_icfg = false;
  llvm::DenseMap<const llvm::Instruction *, Instructions> m_successors;
  llvm::DenseMap<const llvm::CallBase *, Instructions> m_return_sites;
  mutable llvm::DenseMap<const llvm::Instruction *, Instructions> m_linear_cache;
  std::unordered_map<const llvm::CallBase *, Callees> m_callees;
  std::unordered_map<const llvm::Function *, Calls> m_callers;
};

/// Lazy services for one module. Not thread-safe. Invalidate after IR mutation
/// and solve again. Retained snapshots keep their services alive, but results
/// from before mutation must not be queried. Module/context must outlive users.
class AnalysisSession {
public:
  struct Options {
    lotus::AAConfig alias_config = lotus::AAConfig::SparrowAA_NoCtx();
    lotus::CallGraphAnalysisType call_graph = lotus::CallGraphAnalysisType::OTF;
    std::vector<std::string> entry_points = {"main"};
    // Explicit preprocessing: these options can rewrite the module. Construct
    // the session before creating other analyses or retaining IR pointers.
    bool model_global_initializers = false;
    bool model_external_callbacks = false;
  };
  explicit AnalysisSession(llvm::Module &module);
  AnalysisSession(llvm::Module &module, Options options,
                  const TaintConfig *taint = nullptr);
  ~AnalysisSession();
  AnalysisSession(const AnalysisSession &) = delete;
  AnalysisSession &operator=(const AnalysisSession &) = delete;
  llvm::Module &module() const { return m_module; }
  const Options &options() const { return m_options; }
  std::shared_ptr<lotus::AliasAnalysisWrapper> alias_analysis();
  std::shared_ptr<const lotus::DIBasedTypeHierarchy> type_hierarchy();
  std::shared_ptr<const AnalysisGraph> graph();
  std::shared_ptr<const TaintConfig> taint_config() const { return m_taint; }
  std::shared_ptr<const FunctionIndex> function_index();
  std::shared_ptr<const CallGraphSCCs> call_graph_sccs();
  std::shared_ptr<const UsedGlobals> used_globals();
  /// Exact reachability of known call edges only. A false result cannot exclude
  /// paths through unresolved calls. This shares the SCC decomposition.
  std::shared_ptr<const lotus::graph::IntervalReachabilityIndex>
  call_graph_reachability();
  void invalidate();

private:
  llvm::Module &m_module;
  const Options m_options;
  const std::shared_ptr<const TaintConfig> m_taint;
  std::shared_ptr<lotus::AliasAnalysisWrapper> m_alias;
  std::shared_ptr<lotus::DIBasedTypeHierarchy> m_hierarchy;
  std::shared_ptr<lotus::LLVMVFTableProvider> m_vtables;
  std::shared_ptr<const AnalysisGraph> m_graph;
  std::shared_ptr<const FunctionIndex> m_functions;
  std::shared_ptr<const CallGraphSCCs> m_sccs;
  std::shared_ptr<const UsedGlobals> m_globals;
  std::shared_ptr<const lotus::graph::IntervalReachabilityIndex> m_reachability;
};
} // namespace ifds
