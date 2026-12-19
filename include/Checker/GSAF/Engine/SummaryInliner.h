#pragma once

#include "Checker/GSAF/Engine/FunctionAnalysisContext.h"

#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace lotus::gsaf {

class Traversal;

/// Manages interprocedural summary initialization, formal/actual binding,
/// DAG/symbolic encoding, summary inlining during traversal, and merging/trimming.
class SummaryInliner {
public:
  using OutputSummaryMap = std::map<
      std::tuple<const GuardedValueFlowNode *, const GuardedValueFlowNode *,
                 llvm::Function *>,
      std::set<OutputSummary *>>;
  using SourceOutputSummaryVec = std::vector<
      std::pair<const GuardedValueFlowCallOutputNode *, OutputSummary *>>;
  using SourceWrapperSummaryMap =
      std::map<const GuardedValueFlowCallSite *,
               std::map<const GuardedValueFlowNode *, std::set<InputSummary *>>>;
  using InputSummaryMap = std::map<
      std::pair<const GuardedValueFlowNode *, const GuardedValueFlowCallSite *>,
      std::set<InputSummary *>>;

  using InSummaryCheckKey =
      std::pair<llvm::Function *, std::vector<const GuardedValueFlowNode *>>;
  using InSummaryCheckCache =
      std::map<InSummaryCheckKey, SMTSolver::SMTResultType>;

private:
  FunctionAnalysisContext &Ctx;

  /// (actual-arg, callsite-output, callee) -> callee output summary.
  OutputSummaryMap OutputSmryMap;

  /// Callee output summaries that do not start from an argument and can serve
  /// as vulnerability sources.
  SourceOutputSummaryVec SourceOutSmryVec;

  /// Taint source wrappers: (callsite, actual-arg) -> summaries.
  SourceWrapperSummaryMap SourceWrapperSmryMap;

  /// (actual-arg, callsite) -> callee input summary.
  InputSummaryMap InputSmryMap;

  /// Counter generating unique symbols for DAG path encoding.
  unsigned DagEncodeCounter = 0;

  /// Cache for deferred summary translation and renaming in Ctx.Fctry.
  struct RenamedSummaryKey {
    Z3_ast SummaryAst;
    std::string Suffix;

    bool operator==(const RenamedSummaryKey &Other) const {
      return SummaryAst == Other.SummaryAst && Suffix == Other.Suffix;
    }
  };
  struct RenamedSummaryKeyHash {
    size_t operator()(const RenamedSummaryKey &Key) const {
      size_t H1 = std::hash<Z3_ast>{}(Key.SummaryAst);
      size_t H2 = std::hash<std::string>{}(Key.Suffix);
      return H1 ^ (H2 + 0x9e3779b97f4a7c15ULL + (H1 << 6) + (H1 >> 2));
    }
  };
  std::unordered_map<RenamedSummaryKey, SMTExpr, RenamedSummaryKeyHash>
      RenamedSummaryCache;

  void initOutputSummary(const GuardedValueFlowCallSite *CS,
                         llvm::Function *Callee,
                         const GuardedValueFlowCallOutputNode *CallSiteOutput);
  void initInputSummary(const GuardedValueFlowCallSite *CS,
                        llvm::Function *Callee,
                        const GuardedValueFlowNode *Actual,
                        std::size_t ActualIndex, bool NotPseudo);
  void initSourceWrapperSummary(const GuardedValueFlowCallSite *CS,
                                llvm::Function *Callee,
                                const GuardedValueFlowNode *Actual,
                                std::size_t ActualIndex, bool NotPseudo);

  /// Add constraints: "formal == actual". Returns true iff all added
  /// constraints were definitional equalities for fresh formal symbols with
  /// no new data dependencies.
  bool matchFormalActual(SummaryBase *Smry, const GuardedValueFlowCallSite *CS,
                         const std::string &RenameSuffix);

public:
  explicit SummaryInliner(FunctionAnalysisContext &Context);
  ~SummaryInliner();

  SummaryInliner(const SummaryInliner &) = delete;
  SummaryInliner &operator=(const SummaryInliner &) = delete;

  /// Initialize cached callee input, output, and wrapper summaries.
  void initSummary();

  /// Merge equivalent summaries disjunctively and enforce MaxSummary bounds.
  void finalizeSummary();

  const OutputSummaryMap &outputSummaries() const { return OutputSmryMap; }
  const SourceOutputSummaryVec &sourceOutSummaries() const {
    return SourceOutSmryVec;
  }
  const SourceWrapperSummaryMap &sourceWrapperSummaries() const {
    return SourceWrapperSmryMap;
  }
  const InputSummaryMap &inputSummaries() const { return InputSmryMap; }

  /// Return true if CS has relevant summaries for Node.
  bool hasSummary(const GuardedValueFlowCallSite *CS,
                  const GuardedValueFlowNode *Node,
                  bool IsCommonArgSrc = false) const;

  /// Inline return symbolic summary for a callsite output node or current source.
  bool
  inlineReturnSymbolicSummary(const GuardedValueFlowCallOutputNode *Symbol);
  bool inlineReturnSymbolicSummary(Vulnerability::ValueSitePairType Src);

  /// Build symbolic summaries for return nodes of Ctx.F.
  void buildReturnSymbolicSummary();

  /// Encode cyclic or multi-path (>64 paths) argument subgraphs as an SMT DAG.
  /// Returns true if handled via DAG encoding (or proved no targets exist).
  bool summarizeArgumentDAG(const GuardedValueFlowNode *ArgNode);

  /// Inline a callee input summary at CS.
  void inlineCalleeInSummary(
      Traversal &Runner, const GuardedValueFlowCallSite *CS, InputSummary *Smry,
      Vulnerability::ValueSitePairType Src,
      const GuardedValueFlowNode *ActualNode, unsigned InlineDepth,
      int Case = 0, InSummaryCheckCache *CheckCache = nullptr,
      const std::vector<Z3_ast> *VerifiedPrereqAsts = nullptr);

  /// Inline a callee output summary at CS.
  void inlineCalleeOutSummary(
      Traversal &Runner, const GuardedValueFlowCallSite *CS,
      OutputSummary *Smry, const GuardedValueFlowCallOutputNode *CallSiteOutput,
      Vulnerability::ValueSitePairType Src, unsigned InlineDepth, int Case = 0);

  InputSummary *createInputSummary(
      const SMTExprVec &Constraints, std::shared_ptr<VulnerabilityTrace> Trace,
      const std::unordered_set<const GuardedValueFlowNode *> *Inputs,
      unsigned InlineDepth);

  OutputSummary *createOutputSummary(
      const SMTExprVec &Constraints, std::shared_ptr<VulnerabilityTrace> Trace,
      const std::unordered_set<const GuardedValueFlowNode *> *Inputs,
      unsigned InlineDepth);

  void addCachedConstraintsToSummary(SummaryBase *S);

  SMTExpr getTranslatedRenamedSummary(const SummaryCacheItem &Item);
};

} // namespace lotus::gsaf
