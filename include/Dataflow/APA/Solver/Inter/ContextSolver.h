#pragma once

#include "Dataflow/APA/Core/InterProblem.h"
#include "Dataflow/APA/Core/InterResult.h"
#include "Dataflow/APA/Core/Problem.h"
#include "Dataflow/APA/Solver/Inter/Interpreter.h"
#include "Dataflow/APA/Solver/Inter/PartialPrefixPlan.h"
#include "Dataflow/APA/Solver/Intra/IntraSolver.h"
#include "Dataflow/Mono/Core/CallStringContext.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace elimination {

namespace detail {
class InterNonNullProblem;
}

template <typename AnalysisTypesT, unsigned K>
class InterEliminationSolver final {
public:
  using ProblemTy = InterEliminationProblem<AnalysisTypesT>;
  using fact_t = typename AnalysisTypesT::fact_t;
  using n_t = typename AnalysisTypesT::n_t;
  using f_t = typename AnalysisTypesT::f_t;
  using transfer_t = typename AnalysisTypesT::transfer_t;
  using i_t = typename AnalysisTypesT::i_t;
  using result_t = InterDataFlowResultT<K, fact_t, transfer_t, n_t>;
  using Context = mono::CallStringCTX<n_t, K>;
  using expr_ref_t =
      typename DataFlowResultT<n_t, fact_t, transfer_t>::expr_ref_t;

  struct ProcedureContextKey final {
    f_t Function{};
    Context Ctx;

    bool operator==(const ProcedureContextKey &Other) const {
      return Function == Other.Function && Ctx == Other.Ctx;
    }

    bool operator<(const ProcedureContextKey &Other) const {
      if (Function != Other.Function) {
        return std::less<f_t>{}(Function, Other.Function);
      }
      return Ctx < Other.Ctx;
    }
  };

  struct ProcedureContextKeyHash final {
    std::size_t operator()(const ProcedureContextKey &Key) const noexcept {
      std::size_t H = std::hash<f_t>{}(Key.Function);
      H ^= (H >> 30);
      H *= 0xbf58476d1ce4e5b9ULL;
      const std::size_t CH = std::hash<Context>{}(Key.Ctx);
      return H ^ (CH + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2));
    }
  };

  struct CallLink final {
    ProcedureContextKey Caller;
    n_t CallSite{};
    std::size_t CallNodeIdx = 0;

    bool operator==(const CallLink &Other) const {
      return Caller == Other.Caller && CallSite == Other.CallSite;
    }

    bool operator<(const CallLink &Other) const {
      if (Caller < Other.Caller)
        return true;
      if (Other.Caller < Caller)
        return false;
      return std::less<n_t>{}(CallSite, Other.CallSite);
    }
  };

  struct CallLinkHash final {
    std::size_t operator()(const CallLink &Link) const noexcept {
      std::size_t H = ProcedureContextKeyHash{}(Link.Caller);
      const std::size_t NH = std::hash<n_t>{}(Link.CallSite);
      return H ^ (NH + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2));
    }
  };

  explicit InterEliminationSolver(
      ProblemTy &Problem,
      EliminationOptions ProcedureOptions = defaultProcedureOptions())
      : InterEliminationSolver(Problem, ProcedureOptions,
                               ContextPrefixEvaluation::Generic) {}

  SolveStatus solve() {
    Diagnostics = {};
    LastStatus = SolveStatus::Ok;
    loadSeedFacts();
    const auto *ICF = Problem.getICFG();
    if (ICF == nullptr) {
      HaveResult = false;
      return LastStatus = SolveStatus::InvalidProblem;
    }

    Result = result_t{};
    Result.setMissingFactFallback(Problem.bottom());
    HaveResult = true;

    IncomingCalls.clear();
    CallEdgeFacts.clear();
    DeferredCallEdgeFacts.clear();
    LastBoundaries.clear();
    SolvedContexts.clear();
    SharedPlans.clear();
    InternalSharedPlans.clear();
    SummaryCache.clear();
    FuncMetaCache.clear();
    CallMetaCache.clear();
    EvalInWorkspace.clear();
    DirtyCallMask.clear();
    ActiveICF = ICF;
    EvaluatorLookup = makeFastLookup();

    std::deque<ProcedureContextKey> Worklist;
    std::unordered_set<ProcedureContextKey, ProcedureContextKeyHash> InQueue;

    auto Enqueue = [&](ProcedureContextKey Key) {
      if (InQueue.insert(Key).second) {
        Worklist.push_back(std::move(Key));
      }
    };

    Context EmptyCtx;
    for (const auto &Seed : SeedFacts) {
      auto Function = ICF->getFunctionOf(Seed.first);
      if (Function != f_t{})
        Enqueue({Function, EmptyCtx});
    }

    if (SeedFacts.empty()) {
      for (auto Entry : Problem.getEntryPoints()) {
        if (Entry == f_t{}) {
          continue;
        }
        if (Problem.direction() ==
            ::dataflow::controlflow::FlowDirection::Backward) {
          if (!getFunctionMeta(Entry).Exits.empty())
            Enqueue({Entry, EmptyCtx});
        } else {
          const auto &Starts = getFunctionMeta(Entry).Starts;
          if (!Starts.empty() && Starts.front() != n_t{})
            Enqueue({Entry, EmptyCtx});
        }
      }
    }

    const bool IsForward = isForwardDirection();
    while (!Worklist.empty()) {
      auto Key = std::move(Worklist.front());
      Worklist.pop_front();
      InQueue.erase(Key);

      const bool FirstSolve = SolvedContexts.insert(Key).second;
      bool OutChanged = false;
      bool CallerRelevantOutChanged = false;
      const bool Changed = solveProcedureForContext(
          Key, *ICF, FirstSolve, IsForward ? &DirtyCallMask : nullptr,
          IsForward ? &OutChanged : nullptr,
          IsForward ? &CallerRelevantOutChanged : nullptr);
      if (LastStatus == SolveStatus::InvalidProblem ||
          LastStatus == SolveStatus::NonConvergentStar) {
        HaveResult = LastStatus != SolveStatus::InvalidProblem;
        if (HaveResult)
          populateResultsFromCache();
        Result.setSolveStatus(LastStatus);
        Result.setContextSolveDiagnostics(Diagnostics);
        publishProcedureDiagnostics();
        return LastStatus;
      }
      auto IsQueued = [&](const ProcedureContextKey &Candidate) {
        return InQueue.count(Candidate) != 0;
      };
      if (Changed || FirstSolve)
        scheduleAdjacentProcedures(Key, *ICF, Enqueue,
                                   IsForward ? &DirtyCallMask : nullptr,
                                   FirstSolve, OutChanged,
                                   CallerRelevantOutChanged, IsQueued);
    }

    populateResultsFromCache();
    Result.setSolveStatus(SolveStatus::Ok);
    Diagnostics.procedure_context_count = SummaryCache.size();
    Result.setContextSolveDiagnostics(Diagnostics);
    publishProcedureDiagnostics();
    return LastStatus = SolveStatus::Ok;
  }

  const result_t *getResults() const { return HaveResult ? &Result : nullptr; }
  SolveStatus getLastStatus() const { return LastStatus; }
  // Construction timings describe actual plan builds. Summary builds count
  // first visits to contexts, and interpretation spans all propagation epochs.
  const SolveDiagnostics &getDiagnostics() const { return Diagnostics; }

private:
  friend class detail::InterNonNullProblem;

  InterEliminationSolver(ProblemTy &Problem, EliminationOptions ProcedureOptions,
                         ContextPrefixEvaluation PrefixMode,
                         bool ShareProcedurePlans = false)
      : Problem(Problem), ProcedureOptions(ProcedureOptions),
        PrefixMode(PrefixMode), ShareProcedurePlans(ShareProcedurePlans) {}

  bool isForwardDirection() const {
    return Problem.direction() == dataflow::controlflow::FlowDirection::Forward;
  }

  // Backward call boundaries depend on return-site OUT, which can change
  // independently of the callsite OUT tracked by incremental scheduling.
  bool useForwardCallsiteDelta() const {
    return ProcedureOptions.InterCallsiteDeltaSchedule && isForwardDirection();
  }

  bool useForwardExitDeltaWake() const {
    return ProcedureOptions.InterExitDeltaWake && useForwardCallsiteDelta();
  }

  bool useForwardCallEdgeCache() const {
    return ProcedureOptions.InterCallEdgeCache && useForwardCallsiteDelta();
  }

  bool useInternalExitDeltaWake() const {
    return isForwardDirection() &&
           (!ProcedureOptions.InterCallsiteDeltaSchedule ||
            ProcedureOptions.InterExitDeltaWake);
  }

  bool useInternalCallEdgeCache() const {
    return isForwardDirection() &&
           (!ProcedureOptions.InterCallsiteDeltaSchedule ||
            ProcedureOptions.InterCallEdgeCache);
  }

  unsigned effectiveContextK() const {
    return ProcedureOptions.InterContextK.value_or(K);
  }

  class ProcedureProblemAdapter final
      : public IntraEliminationProblem<AnalysisTypesT> {
  public:
    using FastLookup =
        typename InterSummaryTransferEvaluator<AnalysisTypesT, K>::FastLookup;

    ProcedureProblemAdapter(ProblemTy &Problem, f_t Function,
                            const Context &Ctx, const result_t &Result,
                            const i_t &ICF, const fact_t &EntryFact,
                            n_t CachedEntry, const FastLookup *Lookup,
                            unsigned ContextK = K)
        : Problem(Problem), Function(Function), Ctx(Ctx), Result(Result),
          ICF(ICF), EntryFact(EntryFact), CachedEntry(CachedEntry),
          Lookup(Lookup), ContextK(ContextK) {}

    std::vector<n_t> nodes() const override {
      if (Function == f_t{}) {
        return {};
      }
      return ICF.getAllInstructionsOf(Function);
    }

    n_t entry() const override { return CachedEntry; }

    std::vector<n_t> succs(n_t Node) const override {
      return ICF.getSuccsOf(Node, Problem.direction());
    }

    transfer_t edgeTransfer(n_t Src, n_t Dst) const override {
      return Problem.edgeTransfer(Src, Dst);
    }

    fact_t applyTransfer(const transfer_t &T, const fact_t &In) const override {
      InterSummaryTransferEvaluator<AnalysisTypesT, K> Evaluator(
          Problem, ICF, Result, Ctx, Lookup, ContextK);
      return Evaluator.applyNormalEdge(T, In);
    }

    fact_t join(const fact_t &Lhs, const fact_t &Rhs) const override {
      return Problem.join(Lhs, Rhs);
    }

    bool equal(const fact_t &Lhs, const fact_t &Rhs) const override {
      return Problem.equal(Lhs, Rhs);
    }

    fact_t bottom() const override { return Problem.bottom(); }
    fact_t initialFact() const override { return EntryFact; }

  private:
    ProblemTy &Problem;
    f_t Function{};
    Context Ctx;
    const result_t &Result;
    const i_t &ICF;
    fact_t EntryFact;
    n_t CachedEntry{};
    const FastLookup *Lookup = nullptr;
    unsigned ContextK = K;
  };

  void loadSeedFacts() { SeedFacts = Problem.initialSeeds(); }

  bool solveProcedureForContext(
      const ProcedureContextKey &Key, const i_t &ICF, bool FirstSolve,
      std::vector<std::uint8_t> *DirtyCallMaskOut = nullptr,
      bool *AnyOutChanged = nullptr,
      bool *AnyCallerRelevantOutChanged = nullptr) {
    if (DirtyCallMaskOut != nullptr)
      DirtyCallMaskOut->clear();
    if (AnyOutChanged != nullptr)
      *AnyOutChanged = false;
    if (AnyCallerRelevantOutChanged != nullptr)
      *AnyCallerRelevantOutChanged = false;
    auto Function = Key.Function;
    if (Function == f_t{}) {
      return false;
    }
    const auto &Meta = getFunctionMeta(Function);
    if (Meta.Starts.empty()) {
      return false;
    }

    const bool IsForward = isForwardDirection();
    const bool ReportDelta = useForwardCallsiteDelta();
    const bool ExitDeltaWake = useInternalExitDeltaWake();
    if (ReportDelta)
      ++Diagnostics.procedure_boundary_checks;
    auto EntryFact = boundaryFactForContext(Function, Key.Ctx, ICF);
    LastBoundaries.insert_or_assign(Key, EntryFact);
    const n_t CachedEntry =
        Problem.direction() == ::dataflow::controlflow::FlowDirection::Backward
            ? (Meta.Exits.empty() ? n_t{} : Meta.Exits.front())
            : Meta.Starts.front();
    ProcedureProblemAdapter Adapter(Problem, Function, Key.Ctx, Result, ICF,
                                    EntryFact, CachedEntry, &EvaluatorLookup,
                                    effectiveContextK());
    const bool AllowInternalPlanShare =
        !ShareProcedurePlans && !usesOnlineElimination(ProcedureOptions.Ordering) &&
        !ProcedureOptions.Order.UseSparseElimination &&
        !ProcedureOptions.Order.RecordTrace &&
        !ProcedureOptions.MeasurePeakNodes &&
        !ProcedureOptions.Order.MeasureLiveNodes;

    auto Cached = SummaryCache.find(Key);
    if (Cached == SummaryCache.end()) {
      auto Shared =
          ShareProcedurePlans ? SharedPlans.find(Function) : SharedPlans.end();
      auto InternalShared = AllowInternalPlanShare
                                ? InternalSharedPlans.find(Function)
                                : InternalSharedPlans.end();
      if (Shared != SharedPlans.end()) {
        CachedProcedure EntryProc;
        EntryProc.Shared = Shared->second;
        initCachedProcedureFacts(EntryProc, Key.Ctx);
        Cached = SummaryCache.emplace(Key, std::move(EntryProc)).first;
        ++Diagnostics.context_prefix.SharedPlanHits;
        ++Cached->second.Diagnostics.context_prefix.SharedPlanHits;
      } else if (InternalShared != InternalSharedPlans.end()) {
        CachedProcedure EntryProc;
        EntryProc.Shared = InternalShared->second;
        initCachedProcedureFacts(EntryProc, Key.Ctx);
        Cached = SummaryCache.emplace(Key, std::move(EntryProc)).first;
      } else {
        auto BuildOptions = ProcedureOptions;
        BuildOptions.InterpMemo =
            true; // Build expressions for evaluation in the context worklist.
        IntraEliminationSolver<AnalysisTypesT> Builder(Adapter, BuildOptions);
        const auto Status = Builder.solve();
        const auto &D = Builder.getDiagnostics();
        Diagnostics.ordering.append(D.ordering);
        Diagnostics.gen_time_us += D.gen_time_us;
        Diagnostics.norm_time_us += D.norm_time_us;
        Diagnostics.peak_matrix_nodes =
            std::max(Diagnostics.peak_matrix_nodes, D.peak_matrix_nodes);
        if (Status == SolveStatus::InvalidProblem) {
          LastStatus = Status;
          return false;
        }
        CachedProcedure EntryProc;
        EntryProc.Owned.Expressions = Builder.getResults();
        EntryProc.Owned.Nodes = Adapter.nodes();
        EntryProc.Owned.Boundary = CachedEntry;
        finalizeProcedurePlan(EntryProc.Owned, Function, ICF);
        EntryProc.Diagnostics = D;
        if (PrefixMode != ContextPrefixEvaluation::Generic) {
          auto &Prefix = EntryProc.Diagnostics.context_prefix;
          const auto PrepareStart = std::chrono::steady_clock::now();
          std::vector<typename PrefixPlan::Ref> Roots;
          Roots.reserve(EntryProc.Owned.Nodes.size());
          for (const auto &Expr : EntryProc.Owned.NodeExprs)
            Roots.push_back(Expr);
          EntryProc.Owned.Prefix = PrefixPlan::prepare(Roots);
          Prefix.PrepareNS = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - PrepareStart)
                                 .count();
          if (EntryProc.Owned.Prefix) {
            Prefix.Plans = 1;
            Prefix.DelegatedOperations =
                EntryProc.Owned.Prefix->delegatedOperations();
          }
          Diagnostics.context_prefix.append(Prefix);
        }
        if (ShareProcedurePlans) {
          auto Plan =
              std::make_shared<const ProcedurePlan>(std::move(EntryProc.Owned));
          SharedPlans.emplace(Function, Plan);
          EntryProc.Shared = std::move(Plan);
        } else if (AllowInternalPlanShare) {
          auto Plan =
              std::make_shared<const ProcedurePlan>(std::move(EntryProc.Owned));
          InternalSharedPlans.emplace(Function, Plan);
          EntryProc.Shared = std::move(Plan);
        }
        initCachedProcedureFacts(EntryProc, Key.Ctx);
        Cached = SummaryCache.emplace(Key, std::move(EntryProc)).first;
      }
      ++Diagnostics.procedure_summary_builds;
    } else {
      ++Diagnostics.procedure_summary_reuses;
      ++Cached->second.Diagnostics.procedure_summary_reuses;
    }
    Diagnostics.procedure_context_count = SummaryCache.size();

    // External call/return facts are stable until all query facts have been
    // evaluated. A fresh input-sensitive memo is used in each epoch so
    // recursive callee updates cannot reuse stale facts from an earlier
    // propagation pass.
    auto InterpretOptions = ProcedureOptions;
    InterpretOptions.MemoizeInterpretation = true;
    bool Failed = false;
    SolveDiagnostics Epoch;
    detail::FactInterpreter<ProcedureProblemAdapter> Interpreter(
        Adapter, InterpretOptions, Epoch, Failed);
    auto &CachedProc = Cached->second;
    const auto &Procedure = CachedProc.plan();
    const auto *PublicationPlan =
        ShareProcedurePlans && ProcedureOptions.PublishNonNullPrefixQuerySlots &&
                Procedure.Prefix
            ? &*Procedure.Prefix
            : nullptr;
    std::vector<std::optional<fact_t>> QuerySlots;
    const auto InterpStart = std::chrono::steady_clock::now();
    const auto &Nodes = Procedure.Nodes;
    const std::size_t NumNodes = Nodes.size();
    if (!PublicationPlan) {
      EvalInWorkspace.clear();
      EvalInWorkspace.reserve(NumNodes);
    }
    if (const auto &Plan = Procedure.Prefix) {
      const bool Reuse = PrefixMode == ContextPrefixEvaluation::ReuseWorkspace;
      std::vector<std::optional<fact_t>> Slots;
      if (Reuse)
        Slots.swap(PrefixWorkspace);
      Epoch.context_prefix.Epochs = 1;
      Epoch.context_prefix.WorkspaceReuses =
          Reuse && Slots.capacity() >= Plan->slotCount();
      auto Eval = [&](const auto &Expr, const auto &In) {
        return Interpreter.eval(Expr, In);
      };
      auto Join = [&](const auto &L, const auto &R) { return Adapter.join(L, R); };
      if (PublicationPlan) {
        Plan->compute(EntryFact, Eval, Join, QuerySlots);
      } else {
        Plan->evaluate(
            EntryFact, Eval, Join,
            [&](const auto &Fact) { EvalInWorkspace.emplace_back(Fact); },
            Slots);
      }
      if (Reuse) {
        Slots.clear();
        Slots.swap(PrefixWorkspace);
      }
    } else {
      for (std::size_t I = 0; I < NumNodes; ++I) {
        const auto &Expr = Procedure.NodeExprs[I];
        if (Expr) {
          EvalInWorkspace.emplace_back(Interpreter.eval(Expr, EntryFact));
        } else {
          EvalInWorkspace.emplace_back(Problem.bottom());
        }
      }
    }
    Epoch.interp_time_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - InterpStart)
            .count();
    Diagnostics.interp_time_us += Epoch.interp_time_us;
    Diagnostics.star_iterations_total += Epoch.star_iterations_total;
    Diagnostics.semantic_star_time_ns += Epoch.semantic_star_time_ns;
    Diagnostics.max_star_hit |= Epoch.max_star_hit;
    Epoch.context_prefix.PublishedSlotEpochs = PublicationPlan && !Failed;
    Diagnostics.context_prefix.append(Epoch.context_prefix);
    auto &PerPair = CachedProc.Diagnostics;
    PerPair.interp_time_us += Epoch.interp_time_us;
    PerPair.star_iterations_total += Epoch.star_iterations_total;
    PerPair.semantic_star_time_ns += Epoch.semantic_star_time_ns;
    PerPair.max_star_hit |= Epoch.max_star_hit;
    PerPair.context_prefix.append(Epoch.context_prefix);
    PerPair.procedure_summary_builds = 1;
    if (Failed) {
      LastStatus = SolveStatus::NonConvergentStar;
      return false;
    }

    bool Changed = false;
    bool EpochOutChanged = false;
    bool EpochCallerRelevantOutChanged = false;
    if (DirtyCallMaskOut != nullptr) {
      DirtyCallMaskOut->assign(Procedure.ActiveCallSites.size(), 0);
    }

    const auto kInvalid = (std::numeric_limits<std::size_t>::max)();
    auto &InFacts = CachedProc.InFacts;
    auto &OutFacts = CachedProc.OutFacts;
    std::size_t NextQuery = 0;
    for (std::size_t I = 0; I < NumNodes; ++I) {
      if (!PublicationPlan && !Procedure.NodeExprs[I]) {
        continue;
      }
      const fact_t *In =
          PublicationPlan
              ? std::addressof(
                    PublicationPlan->queryValue(NextQuery++, QuerySlots))
              : &EvalInWorkspace[I].Val;
      bool InputChanged = false;
      if (!Problem.equal(InFacts[I].Val, *In)) {
        if (PublicationPlan) {
          InFacts[I].Val = *In;
        } else {
          InFacts[I].Val = std::move(EvalInWorkspace[I].Val);
        }
        Changed = true;
        InputChanged = true;
      }

      if (IsForward && !FirstSolve && !InputChanged)
        continue;

      auto Out = Problem.applyTransfer(Procedure.OutTransfers[I], InFacts[I].Val);
      if (!Problem.equal(OutFacts[I].Val, Out)) {
        OutFacts[I].Val = std::move(Out);
        Changed = true;
        EpochOutChanged = true;
        if (!ExitDeltaWake || Procedure.IsExitNode[I]) {
          EpochCallerRelevantOutChanged = true;
        }
        if (DirtyCallMaskOut != nullptr) {
          const std::size_t ActiveOrd = Procedure.ActiveCallOrdinalOfNode[I];
          if (ActiveOrd != kInvalid && !(*DirtyCallMaskOut)[ActiveOrd]) {
            (*DirtyCallMaskOut)[ActiveOrd] = 1;
            if (ReportDelta)
              ++Diagnostics.procedure_schedule_dirty_callsites;
          }
        }
      }
    }

    CachedProc.OutFactsReady = true;

    if (ReportDelta && EpochOutChanged)
      ++Diagnostics.procedure_out_changed_epochs;
    if (ReportDelta && EpochCallerRelevantOutChanged)
      ++Diagnostics.procedure_caller_relevant_out_changed_epochs;
    if (AnyOutChanged != nullptr)
      *AnyOutChanged = EpochOutChanged;
    if (AnyCallerRelevantOutChanged != nullptr)
      *AnyCallerRelevantOutChanged = EpochCallerRelevantOutChanged;
    return Changed;
  }

  fact_t boundaryFactForContext(f_t Function, const Context &Ctx,
                                const i_t &ICF) {
    if (Function == f_t{})
      return Problem.bottom();

    const auto &Meta = getFunctionMeta(Function);
    const auto &Starts = Meta.Starts;
    const auto &Exits = Meta.Exits;
    if (Starts.empty() && Exits.empty())
      return Problem.bottom();

    fact_t Boundary = Problem.bottom();
    bool HaveBoundary = false;
    auto MergeBoundary = [&](fact_t Fact) {
      if (!HaveBoundary) {
        Boundary = std::move(Fact);
        HaveBoundary = true;
      } else {
        Boundary = Problem.join(Boundary, Fact);
      }
    };

    const ProcedureContextKey CalleeKey{Function, Ctx};
    auto LinksIt = IncomingCalls.find(CalleeKey);
    auto EntryInst = Starts.empty() ? n_t{} : Starts.front();
    if (Problem.direction() ==
        ::dataflow::controlflow::FlowDirection::Backward) {
      if (Ctx.empty()) {
        for (auto Exit : Exits) {
          auto It = SeedFacts.find(Exit);
          if (Exit != n_t{} && It != SeedFacts.end())
            MergeBoundary(It->second);
        }
      }

      if (LinksIt != IncomingCalls.end()) {
        for (const auto &Link : LinksIt->second) {
          for (auto RetSite : getCallSiteMeta(Link.CallSite).ReturnSites) {
            if (RetSite == n_t{})
              continue;
            const auto *RetFacts = tryCachedOUT(Link.Caller, RetSite);
            if (RetFacts == nullptr)
              continue;
            for (auto Exit : Exits) {
              if (Exit == n_t{})
                continue;
              MergeBoundary(Problem.returnFlow(Link.CallSite, Function, Exit,
                                               RetSite, *RetFacts));
            }
          }
        }
      }
      return HaveBoundary ? Boundary : Problem.bottom();
    }

    if (Ctx.empty()) {
      auto It = SeedFacts.find(EntryInst);
      if (It != SeedFacts.end())
        MergeBoundary(It->second);
    }

    const bool UseEdgeCache = useInternalCallEdgeCache();
    const bool ReportEdgeCache = useForwardCallEdgeCache();
    auto CachedFactsIt =
        UseEdgeCache ? CallEdgeFacts.find(CalleeKey) : CallEdgeFacts.end();
    auto DeferredFactsIt =
        UseEdgeCache ? DeferredCallEdgeFacts.find(CalleeKey)
                     : DeferredCallEdgeFacts.end();
    if (LinksIt != IncomingCalls.end()) {
      for (const auto &Link : LinksIt->second) {
        const bool Deferred =
            DeferredFactsIt != DeferredCallEdgeFacts.end() &&
            DeferredFactsIt->second.count(Link) != 0;
        if (UseEdgeCache && !Deferred &&
            CachedFactsIt != CallEdgeFacts.end()) {
          auto CachedFactIt = CachedFactsIt->second.find(Link);
          if (CachedFactIt != CachedFactsIt->second.end()) {
            MergeBoundary(CachedFactIt->second);
            if (ReportEdgeCache)
              ++Diagnostics.procedure_call_edge_cache_reuses;
            continue;
          }
        }
        const auto *CallerFacts = tryCachedCallSiteOUT(Link);
        if (CallerFacts == nullptr)
          continue;
        if (ReportEdgeCache)
          ++Diagnostics.procedure_call_edge_cache_evaluations;
        InterSummaryTransferEvaluator<AnalysisTypesT, K> Evaluator(
            Problem, ICF, Result, Link.Caller.Ctx, &EvaluatorLookup,
            effectiveContextK());
        auto Fact =
            Evaluator.applyCallEntry(Link.CallSite, Function, *CallerFacts);
        if (UseEdgeCache) {
          CallEdgeFacts[CalleeKey].insert_or_assign(Link, Fact);
          if (DeferredFactsIt != DeferredCallEdgeFacts.end())
            DeferredFactsIt->second.erase(Link);
        }
        MergeBoundary(std::move(Fact));
      }
    }
    if (DeferredFactsIt != DeferredCallEdgeFacts.end() &&
        DeferredFactsIt->second.empty())
      DeferredCallEdgeFacts.erase(DeferredFactsIt);
    return HaveBoundary ? Boundary : Problem.bottom();
  }

  enum class CallEdgeRefresh {
    Unavailable,
    Unchanged,
    Changed,
  };

  CallEdgeRefresh refreshCallEdgeFact(const ProcedureContextKey &CalleeKey,
                                      f_t Callee, const CallLink &Link,
                                      const i_t &ICF) {
    if (!useInternalCallEdgeCache())
      return CallEdgeRefresh::Unavailable;

    const auto *CallerFacts = tryCachedCallSiteOUT(Link);
    if (CallerFacts == nullptr) {
      CallEdgeFacts[CalleeKey].erase(Link);
      return CallEdgeRefresh::Unavailable;
    }

    InterSummaryTransferEvaluator<AnalysisTypesT, K> Evaluator(
        Problem, ICF, Result, Link.Caller.Ctx, &EvaluatorLookup,
        effectiveContextK());
    auto Fact = Evaluator.applyCallEntry(Link.CallSite, Callee, *CallerFacts);
    if (useForwardCallEdgeCache())
      ++Diagnostics.procedure_call_edge_cache_evaluations;
    auto &Facts = CallEdgeFacts[CalleeKey];
    auto Existing = Facts.find(Link);
    if (Existing != Facts.end() && Problem.equal(Existing->second, Fact))
      return CallEdgeRefresh::Unchanged;
    Facts.insert_or_assign(Link, std::move(Fact));
    return CallEdgeRefresh::Changed;
  }

  template <typename EnqueueT, typename IsQueuedT>
  void scheduleAdjacentProcedures(const ProcedureContextKey &Key,
                                  const i_t &ICF, EnqueueT &&Enqueue,
                                  const std::vector<std::uint8_t> *DirtyCallMask,
                                  bool FirstSolve, bool AnyOutChanged,
                                  bool CallerRelevantOutChanged,
                                  IsQueuedT &&IsQueued) {
    const bool IsForward = isForwardDirection();
    const bool ReportDelta = useForwardCallsiteDelta();
    const bool UseEdgeCache = useInternalCallEdgeCache();
    const bool ReportEdgeCache = useForwardCallEdgeCache();
    auto SummaryIt = SummaryCache.find(Key);
    if (SummaryIt != SummaryCache.end()) {
      const auto &Plan = SummaryIt->second.plan();
      for (std::size_t ActiveOrd = 0; ActiveOrd < Plan.ActiveCallSites.size();
           ++ActiveOrd) {
        const auto Inst = Plan.ActiveCallSites[ActiveOrd];
        const std::size_t NodeIdx = Plan.ActiveCallSiteIndices[ActiveOrd];
        if (IsForward && !FirstSolve &&
            (DirtyCallMask == nullptr || ActiveOrd >= DirtyCallMask->size() ||
             !(*DirtyCallMask)[ActiveOrd])) {
          if (ReportDelta)
            ++Diagnostics.procedure_schedule_callsite_skips;
          continue;
        }
        if (ReportDelta)
          ++Diagnostics.procedure_schedule_callsite_checks;
        Context CalleeCtx = Key.Ctx;
        CalleeCtx.push_back_capped(Inst, effectiveContextK());
        for (auto Callee : getCallSiteMeta(Inst).Callees) {
          if (Callee == f_t{})
            continue;
          const auto &CMeta = getFunctionMeta(Callee);
          if (CMeta.Starts.empty() || CMeta.Exits.empty())
            continue;
          ProcedureContextKey CalleeKey{Callee, CalleeCtx};
          CallLink Link{Key, Inst, NodeIdx};
          IncomingCalls[CalleeKey].insert(Link);
          const bool AlreadyQueued = IsQueued(CalleeKey);
          auto LastIt = LastBoundaries.find(CalleeKey);
          if (IsForward && (AlreadyQueued || LastIt == LastBoundaries.end())) {
            if (UseEdgeCache) {
              if (ReportEdgeCache)
                ++Diagnostics.procedure_call_edge_cache_unready_deferrals;
              // Refresh the deferred edge when the callee is dequeued.
              DeferredCallEdgeFacts[CalleeKey].insert(Link);
            }
            Enqueue(CalleeKey);
            continue;
          }
          if (UseEdgeCache) {
            const auto Refresh = refreshCallEdgeFact(CalleeKey, Callee, Link, ICF);
            if (Refresh == CallEdgeRefresh::Unchanged) {
              if (ReportEdgeCache)
                ++Diagnostics.procedure_call_edge_cache_unchanged_skips;
              continue;
            }
            if (Refresh == CallEdgeRefresh::Changed) {
              // A replacement can remove the old edge's contribution. Reduce
              // the current edge facts together when the callee is dequeued.
              Enqueue(CalleeKey);
              continue;
            }
          }
          if (ReportDelta)
            ++Diagnostics.procedure_boundary_checks;
          auto Boundary = boundaryFactForContext(Callee, CalleeCtx, ICF);
          if (LastIt == LastBoundaries.end() ||
              !Problem.equal(LastIt->second, Boundary))
            Enqueue(CalleeKey);
        }
      }
    }

    auto LinksIt = IncomingCalls.find(Key);
    if (LinksIt != IncomingCalls.end()) {
      const bool WakeForOut =
          useInternalExitDeltaWake() ? CallerRelevantOutChanged : AnyOutChanged;
      for (const auto &Link : LinksIt->second) {
        if (IsForward && !FirstSolve && !WakeForOut) {
          if (ReportDelta)
            ++Diagnostics.procedure_schedule_caller_skips;
          continue;
        }
        if (ReportDelta)
          ++Diagnostics.procedure_schedule_caller_checks;
        Enqueue(Link.Caller);
      }
    }
  }

  ProblemTy &Problem;
  using PrefixPlan = detail::PartialPrefixPlan<transfer_t>;
  struct FunctionMeta {
    std::vector<n_t> Starts;
    std::vector<n_t> Exits;
  };
  struct CallSiteMeta {
    std::vector<f_t> Callees;
    std::vector<n_t> ReturnSites;
  };
  struct ProcedurePlan {
    DataFlowResultT<n_t, fact_t, transfer_t> Expressions;
    std::vector<n_t> Nodes;
    n_t Boundary{};
    std::optional<PrefixPlan> Prefix;
    std::vector<expr_ref_t> NodeExprs;
    std::vector<transfer_t> OutTransfers;
    std::vector<std::uint8_t> IsExitNode;
    std::vector<std::size_t> ActiveCallOrdinalOfNode;
    std::vector<n_t> ActiveCallSites;
    std::vector<std::size_t> ActiveCallSiteIndices;
    std::vector<std::size_t> ExitIndices;
    std::unordered_map<n_t, std::size_t> NodeIndex;
  };
  struct FactBox {
    fact_t Val{};
    FactBox() = default;
    FactBox(const fact_t &V) : Val(V) {}
    FactBox(fact_t &&V) : Val(std::move(V)) {}
  };
  struct CachedProcedure {
    ProcedurePlan Owned;
    SolveDiagnostics Diagnostics;
    std::shared_ptr<const ProcedurePlan> Shared = {};
    std::vector<FactBox> InFacts;
    std::vector<FactBox> OutFacts;
    bool OutFactsReady = false;

    const ProcedurePlan &plan() const { return Shared ? *Shared : Owned; }
  };

  const FunctionMeta &getFunctionMeta(f_t Function) const {
    auto It = FuncMetaCache.find(Function);
    if (It != FuncMetaCache.end())
      return It->second;
    FunctionMeta Meta;
    if (Function != f_t{} && ActiveICF != nullptr) {
      Meta.Starts = ActiveICF->getStartPointsOf(Function);
      Meta.Exits = ActiveICF->getExitPointsOf(Function);
    }
    return FuncMetaCache.emplace(Function, std::move(Meta)).first->second;
  }

  const CallSiteMeta &getCallSiteMeta(n_t CallSite) const {
    auto It = CallMetaCache.find(CallSite);
    if (It != CallMetaCache.end())
      return It->second;
    CallSiteMeta Meta;
    if (CallSite != n_t{} && ActiveICF != nullptr) {
      Meta.Callees = ActiveICF->getCalleesOfCallAt(CallSite);
      Meta.ReturnSites = ActiveICF->getReturnSitesOfCallAt(CallSite);
    }
    return CallMetaCache.emplace(CallSite, std::move(Meta)).first->second;
  }

  void finalizeProcedurePlan(ProcedurePlan &Plan, f_t Function,
                             const i_t &ICF) const {
    const auto &Meta = getFunctionMeta(Function);
    const std::size_t N = Plan.Nodes.size();
    const bool IsBackward =
        Problem.direction() == ::dataflow::controlflow::FlowDirection::Backward;
    const auto kInvalid = (std::numeric_limits<std::size_t>::max)();
    Plan.NodeExprs.resize(N);
    Plan.OutTransfers.reserve(N);
    Plan.IsExitNode.assign(N, 0);
    Plan.ActiveCallOrdinalOfNode.assign(N, kInvalid);
    Plan.NodeIndex.reserve(N);
    for (std::size_t I = 0; I < N; ++I) {
      const auto Inst = Plan.Nodes[I];
      Plan.NodeIndex.emplace(Inst, I);
      Plan.NodeExprs[I] = Plan.Expressions.ExprTo(Inst);
      Plan.OutTransfers.push_back(
          IsBackward ? Problem.edgeTransfer(n_t{}, Inst)
                     : Problem.edgeTransfer(Inst, n_t{}));
      if (ICF.isCallSite(Inst)) {
        (void)getCallSiteMeta(Inst);
        if (Plan.NodeExprs[I] &&
            !PathExprFactory<transfer_t>::isZero(Plan.NodeExprs[I])) {
          Plan.ActiveCallOrdinalOfNode[I] = Plan.ActiveCallSites.size();
          Plan.ActiveCallSites.push_back(Inst);
          Plan.ActiveCallSiteIndices.push_back(I);
        }
      }
    }
    for (const auto Exit : Meta.Exits) {
      auto It = Plan.NodeIndex.find(Exit);
      if (It != Plan.NodeIndex.end()) {
        Plan.ExitIndices.push_back(It->second);
        Plan.IsExitNode[It->second] = 1;
      }
    }
  }

  void initCachedProcedureFacts(CachedProcedure &Proc, const Context &Ctx) const {
    const auto &Plan = Proc.plan();
    const std::size_t N = Plan.Nodes.size();
    const FactBox BottomBox(Problem.bottom());
    Proc.InFacts.assign(N, BottomBox);
    Proc.OutFacts.assign(N, BottomBox);
    if (Ctx.empty() && !SeedFacts.empty()) {
      for (const auto &Seed : SeedFacts) {
        auto It = Plan.NodeIndex.find(Seed.first);
        if (It != Plan.NodeIndex.end())
          Proc.InFacts[It->second].Val = Seed.second;
      }
    }
  }

  const fact_t *tryCachedCallSiteOUT(const CallLink &Link) const {
    auto It = SummaryCache.find(Link.Caller);
    if (It == SummaryCache.end() || !It->second.OutFactsReady)
      return nullptr;
    if (Link.CallNodeIdx >= It->second.OutFacts.size())
      return nullptr;
    return &It->second.OutFacts[Link.CallNodeIdx].Val;
  }

  const fact_t *tryCachedOUT(const ProcedureContextKey &Key, n_t Node) const {
    auto It = SummaryCache.find(Key);
    if (It == SummaryCache.end() || !It->second.OutFactsReady)
      return nullptr;
    const auto &IndexMap = It->second.plan().NodeIndex;
    auto NodeIt = IndexMap.find(Node);
    if (NodeIt == IndexMap.end() ||
        NodeIt->second >= It->second.OutFacts.size())
      return nullptr;
    return &It->second.OutFacts[NodeIt->second].Val;
  }

  typename InterSummaryTransferEvaluator<AnalysisTypesT, K>::FastLookup
  makeFastLookup() const {
    using FastLookup =
        typename InterSummaryTransferEvaluator<AnalysisTypesT, K>::FastLookup;
    FastLookup L;
    L.Host = this;
    L.GetCallees = [](const void *Host, n_t CallSite) -> const std::vector<f_t> & {
      return static_cast<const InterEliminationSolver *>(Host)
          ->getCallSiteMeta(CallSite)
          .Callees;
    };
    L.GetReturnSites = [](const void *Host,
                          n_t CallSite) -> const std::vector<n_t> & {
      return static_cast<const InterEliminationSolver *>(Host)
          ->getCallSiteMeta(CallSite)
          .ReturnSites;
    };
    L.ForEachCalleeExit = [](const void *Host, f_t Callee,
                             const Context &CalleeCtx,
                             void (*Visitor)(void *, n_t, const fact_t &),
                             void *VisitorCtx) {
      const auto *Self = static_cast<const InterEliminationSolver *>(Host);
      const auto &Meta = Self->getFunctionMeta(Callee);
      if (Meta.Starts.empty() || Meta.Exits.empty())
        return;
      auto It = Self->SummaryCache.find(ProcedureContextKey{Callee, CalleeCtx});
      if (It == Self->SummaryCache.end() || !It->second.OutFactsReady)
        return;
      const auto &Plan = It->second.plan();
      const auto &OutFacts = It->second.OutFacts;
      for (std::size_t ExitIdx : Plan.ExitIndices)
        Visitor(VisitorCtx, Plan.Nodes[ExitIdx], OutFacts[ExitIdx].Val);
    };
    return L;
  }

  void populateResultsFromCache() {
    Context EmptyCtx;
    for (const auto &Seed : SeedFacts) {
      Result.setIN(Seed.first, EmptyCtx, Seed.second);
    }
    const bool PublicationActive =
        ShareProcedurePlans && ProcedureOptions.PublishNonNullPrefixQuerySlots;
    for (auto &Entry : SummaryCache) {
      const auto &Ctx = Entry.first.Ctx;
      const auto &Plan = Entry.second.plan();
      const auto &Nodes = Plan.Nodes;
      auto &InFacts = Entry.second.InFacts;
      auto &OutFacts = Entry.second.OutFacts;
      if (InFacts.size() != Nodes.size() || OutFacts.size() != Nodes.size())
        continue;
      const bool CheckExpr = !(PublicationActive && Plan.Prefix);
      for (std::size_t I = 0; I < Nodes.size(); ++I) {
        if (CheckExpr && !Plan.NodeExprs[I])
          continue;
        Result.setIN(Nodes[I], Ctx, std::move(InFacts[I].Val));
        Result.setOUT(Nodes[I], Ctx, std::move(OutFacts[I].Val));
      }
    }
  }

  void publishProcedureDiagnostics() {
    std::vector<ProcedureContextDiagnostics<K, n_t>> Records;
    Records.reserve(SummaryCache.size());
    for (const auto &Pair : SummaryCache) {
      const auto &Plan = Pair.second.plan();
      Records.push_back({Plan.Boundary, Pair.first.Ctx, Plan.Nodes,
                         Pair.second.Diagnostics});
    }
    Result.setProcedureContextDiagnostics(std::move(Records));
  }
  std::unordered_map<ProcedureContextKey, CachedProcedure,
                     ProcedureContextKeyHash>
      SummaryCache;
  // Only the finalized plan is shared. Diagnostics and facts are per context.
  std::unordered_map<f_t, std::shared_ptr<const ProcedurePlan>> SharedPlans;
  std::unordered_map<f_t, std::shared_ptr<const ProcedurePlan>>
      InternalSharedPlans;
  mutable std::unordered_map<f_t, FunctionMeta> FuncMetaCache;
  mutable std::unordered_map<n_t, CallSiteMeta> CallMetaCache;
  const i_t *ActiveICF = nullptr;
  typename InterSummaryTransferEvaluator<AnalysisTypesT, K>::FastLookup
      EvaluatorLookup;
  std::vector<FactBox> EvalInWorkspace;
  std::vector<std::uint8_t> DirtyCallMask;
  EliminationOptions ProcedureOptions;
  ContextPrefixEvaluation PrefixMode;
  bool ShareProcedurePlans;
  // The procedure worklist is serial. Retain just one slot array's capacity.
  std::vector<std::optional<fact_t>> PrefixWorkspace;
  result_t Result;
  bool HaveResult = false;
  SolveStatus LastStatus = SolveStatus::Ok;
  SolveDiagnostics Diagnostics;
  std::unordered_map<n_t, fact_t> SeedFacts;
  std::unordered_map<ProcedureContextKey,
                     std::unordered_set<CallLink, CallLinkHash>,
                     ProcedureContextKeyHash>
      IncomingCalls;
  std::unordered_map<
      ProcedureContextKey,
      std::unordered_map<CallLink, fact_t, CallLinkHash>,
      ProcedureContextKeyHash>
      CallEdgeFacts;
  std::unordered_map<ProcedureContextKey,
                     std::unordered_set<CallLink, CallLinkHash>,
                     ProcedureContextKeyHash>
      DeferredCallEdgeFacts;
  std::unordered_map<ProcedureContextKey, fact_t, ProcedureContextKeyHash>
      LastBoundaries;
  std::unordered_set<ProcedureContextKey, ProcedureContextKeyHash>
      SolvedContexts;

  static EliminationOptions defaultProcedureOptions() {
    EliminationOptions Options;
    Options.Method = EliminationMethod::ADTSimple;
    return Options;
  }
};

} // namespace elimination

