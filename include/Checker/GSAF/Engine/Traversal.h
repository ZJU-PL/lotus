#pragma once

#include "Checker/GSAF/Engine/FunctionAnalysisContext.h"

#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace lotus::gsaf {

class SummaryInliner;

/// Orchestrates intra- and inter-procedural GVFG value-flow traversal, goal
/// tracking, forward two-pass subsumption, and trace feasibility verification.
class Traversal {
private:
  FunctionAnalysisContext &Ctx;
  SummaryInliner &Inliner;

  /// Active path-cycle guards tracked separately for forward and backward search.
  using SearchKey = std::tuple<const GuardedValueFlowNode *,
                               const GuardedValueFlowNode *,
                               const GuardedValueFlowSite *>;
  std::set<SearchKey> ActiveForwardSearch;
  std::set<SearchKey> ActiveBackwardSearch;

  struct BlockCheckEntry {
    SMTSolver::SMTResultType Result = SMTSolver::SMTRT_Uncheck;
    bool HasPrereqAsts = false;
    std::vector<Z3_ast> PrereqAsts;
  };

  struct AstVecHash {
    size_t operator()(const std::vector<Z3_ast> &Asts) const {
      size_t H = Asts.size();
      for (Z3_ast Ast : Asts) {
        size_t V = std::hash<Z3_ast>{}(Ast);
        H ^= V + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2);
      }
      return H;
    }
  };

  /// Caches and incremental QF_BV solver for tryReport().
  std::unordered_map<Z3_ast, SMTExpr> TryReportPinnedExprs;
  std::unordered_map<std::vector<Z3_ast>, bool, AstVecHash> TryReportSatCache;
  std::unique_ptr<z3::solver> ReportSolver;
  std::vector<Z3_ast> ReportSolverStack;
  std::vector<size_t> ReportSolverScopeMarks;

  /// Per-source reported-goal tracking (synchronous mode only).
  using DirectSinkGoalKey =
      std::pair<const GuardedValueFlowNode *, const GuardedValueFlowSite *>;
  using CallSinkGoalKey =
      std::tuple<const GuardedValueFlowNode *, const GuardedValueFlowCallSite *,
                 InputSummary *>;
  bool ActiveSrcGoalTracking = false;
  bool SrcCanReachReturn = false;
  std::set<DirectSinkGoalKey> ExpectedDirectSinks;
  std::set<CallSinkGoalKey> ExpectedCallSinks;
  std::set<DirectSinkGoalKey> ReportedDirectSinks;
  std::set<CallSinkGoalKey> ReportedCallSinks;

  void initSrcGoalTracking(const GuardedValueFlowNode *SrcNode,
                           const GuardedValueFlowSite *SrcSite,
                           bool IncludeBackwardSearch);
  void clearSrcGoalTracking();
  void markDirectSinkReported(const GuardedValueFlowNode *Node,
                              const GuardedValueFlowSite *Site);

  /// Two-pass forward-search subsumption for search() -> inlineCalleeOutSummary(Case=1).
  using ForwardDeferredKey = std::tuple<bool, Z3_ast, std::string>;
  struct ForwardVisitState {
    unsigned InlineDepth = 0;
    std::vector<Z3_ast> ExtraBaseAsts;
    std::vector<ForwardDeferredKey> ExtraDeferred;
    bool Expanded = false;
  };
  bool ForwardSearchSubsumptionActive = false;
  size_t ForwardRootBaseCount = 0;
  size_t ForwardRootNonSymCount = 0;
  size_t ForwardRootSymbCount = 0;
  std::unordered_map<const GuardedValueFlowNode *,
                     std::vector<ForwardVisitState>>
      ForwardBottomUpVisited;
  std::unordered_map<const GuardedValueFlowCallOutputNode *,
                     std::vector<ForwardVisitState>>
      ForwardCSOPlanned;

  ForwardVisitState captureForwardState(unsigned InlineDepth) const;
  bool forwardStateSubsumes(const ForwardVisitState &Earlier,
                            const ForwardVisitState &Current,
                            bool StrictOnly) const;
  bool forwardStateEquals(const ForwardVisitState &A,
                          const ForwardVisitState &B) const;

  Z3_ast pinTryReportExpr(const SMTExpr &Expr);
  void buildRelevantNodes();

  int checkUseSite(
      const GuardedValueFlowNode *Node, const GuardedValueFlowSite *UseSite,
      std::unordered_map<const llvm::BasicBlock *, BlockCheckEntry> &,
      bool UpdateCache,
      const std::vector<Z3_ast> **VerifiedPrereqAsts = nullptr,
      bool *OutBlockUnreachable = nullptr);

  void processUseSite(Vulnerability::ValueSitePairType Src,
                      const GuardedValueFlowNode *Node,
                      const GuardedValueFlowSite *UseSite,
                      Vulnerability::SiteType USTy, unsigned InlineDepth,
                      const std::vector<Z3_ast> *VerifiedPrereqAsts = nullptr);

public:
  Traversal(FunctionAnalysisContext &Context,
            SummaryInliner &SummaryInlinerRef);
  ~Traversal();

  Traversal(const Traversal &) = delete;
  Traversal &operator=(const Traversal &) = delete;

  /// Execute top-level analysis traversal and finalize function summaries.
  void run();

  /// Run two-pass forward search from a taint source or wrapper callsite.
  void runForwardSearch(const GuardedValueFlowNode *StartNode,
                        Vulnerability::ValueSitePairType Src,
                        unsigned InlineDepth);

  /// Downward/forward search from Node.
  void search(const GuardedValueFlowNode *CurrentNode,
              const GuardedValueFlowNode *PreviousNode,
              Vulnerability::ValueSitePairType Src, unsigned InlineDepth,
              bool AllowCSOInline = true);

  /// Upward/backward value-flow search from CurrentNode.
  void bottomUpDepthFirstSearch(const GuardedValueFlowNode *CurrentNode,
                                const GuardedValueFlowNode *PreviousNode,
                                Vulnerability::ValueSitePairType Src,
                                unsigned InlineDepth);

  bool allGoalsReportedForCurrentSrc() const;
  bool isSrcGoalTrackingActive() const { return ActiveSrcGoalTracking; }
  bool hasReportedCallSink(const GuardedValueFlowNode *Node,
                           const GuardedValueFlowCallSite *CS,
                           InputSummary *Smry) const;
  void markCallSinkReported(const GuardedValueFlowNode *Node,
                            const GuardedValueFlowCallSite *CS,
                            InputSummary *Smry);

  bool canReport(Vulnerability::ValueSitePairType Src) const;
  bool tryReport(std::shared_ptr<VulnerabilityTrace> Trace);
};

} // namespace lotus::gsaf
