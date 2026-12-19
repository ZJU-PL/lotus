#pragma once

#include "Checker/GSAF/API/Trace.h"
#include "Checker/GSAF/API/Vulnerability.h"
#include "Checker/GSAF/Engine/Checker.h"
#include "Checker/GSAF/Engine/Solver.h"
#include "Checker/GSAF/Engine/Summaries.h"
#include "Checker/GSAF/Support/Options.h"
#include "Utils/Platform/Timer.h"

#include <map>
#include <set>
#include <unordered_set>
#include <vector>

namespace lotus::gsaf {

/// Shared per-function state for GSAF traversal and summary inlining.
/// Owns SMT solver state, deferred summary caches, manual push/pop stacks,
/// trace builder, and source/relevance sets. Member destruction tears down
/// the solver and expression caches before releasing the pooled SMTFactory.
class FunctionAnalysisContext {
public:
  /// Pooled SMTFactory acquired lazily when SMT solving is actually needed.
  GSAFChecker::PooledSMTFactory OwnedFactory;
  SMTFactory *Fctry = nullptr;

  GSAFChecker *Parent = nullptr;
  llvm::Function *F = nullptr;

  /// Buggy traces to report in this function.
  TraceList<std::pair<int, std::shared_ptr<VulnerabilityTrace>>> &BugTraces;

  /// Interprocedural summary container for this function.
  GSAFSummary *Smry = nullptr;

  /// Dominator and post-dominator trees for F.
  const llvm::DominatorTree *DT = nullptr;
  const llvm::PostDominatorTree *PDT = nullptr;

  /// Guarded value-flow graph for F.
  const GuardedValueFlowGraph *Graph = nullptr;

  /// Data-dependency solver and incremental feasibility checker.
  GuardedValueFlowSolver *Solver = nullptr;

  /// Control-dependency constraints pushed/popped during path search.
  PushPopVector<SMTExpr> CtrlConds;

  /// Deferred interprocedural summary constraints checked lazily in tryReport().
  PushPopVector<SummaryCacheItem> NonSymDepsCache;
  PushPopVector<SummaryCacheItem> SymbDepsCache;

  /// Trace builder collecting GVFG nodes/sites along the active path.
  VulnerabilityTraceBuilder TraceBuilder;

  /// Scoped caches tracking inlined callsite outputs, renamed callsites,
  /// and statically unreachable basic blocks.
  PushPopCache<const GuardedValueFlowCallOutputNode *> CallSiteOutputCache;
  PushPopCache<const GuardedValueFlowCallSite *> UsedRenamingCallSites;
  PushPopCache<const llvm::BasicBlock *> UnsatBlocks;

  /// Taint sources indexed by guarded value-flow site.
  std::map<const GuardedValueFlowSite *, std::set<const GuardedValueFlowNode *>>
      Sources;

  /// Timeouts guarding total function analysis and SMT solving.
  Timer *TimeChecker = nullptr;
  Timer *SMTTimeChecker = nullptr;

  /// Active vulnerability policy being analyzed.
  std::shared_ptr<Vulnerability> Vuln;

  /// Exact backward reachability sets of nodes that can reach a potentially
  /// relevant use site along valueFlowParents() and OutputSummary edges.
  bool RelevantNodesBuilt = false;
  bool CommonArgCanInlineInputSmry = false;
  std::unordered_set<const GuardedValueFlowNode *> CanReachCommonArgSite;
  std::unordered_set<const GuardedValueFlowNode *> CanReachAnyRelevantSite;

  FunctionAnalysisContext(GSAFChecker *P, llvm::Function *Func);
  ~FunctionAnalysisContext();

  FunctionAnalysisContext(const FunctionAnalysisContext &) = delete;
  FunctionAnalysisContext &operator=(const FunctionAnalysisContext &) = delete;

  bool isTaintStyle() const {
    return Vuln && Vuln->getCategoryType() == Vulnerability::VCT_Taint;
  }

  std::shared_ptr<TaintStyleVulnerability> asTaintStyle() const {
    return isTaintStyle()
               ? std::static_pointer_cast<TaintStyleVulnerability>(Vuln)
               : nullptr;
  }

  /// Lazily acquire a pooled SMTFactory and construct the configured Solver.
  void ensureSolver();

  /// Push/pop/reset the scoped summary caches and block reachability state.
  /// TraceBuilder and Solver maintain independent push/pop stacks.
  void pushState();
  void popState();
  void resetState();
};

/// Canonicalize non-trivial assertions in Vec into sorted unique Z3_ast handles.
std::vector<Z3_ast> canonicalExprAsts(const SMTExprVec &Vec);

} // namespace lotus::gsaf
