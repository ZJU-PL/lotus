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
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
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

  struct ProcedureContextKey final {
    f_t Function{};
    Context Ctx;

    bool operator<(const ProcedureContextKey &Other) const {
      if (Function != Other.Function) {
        return std::less<f_t>{}(Function, Other.Function);
      }
      return Ctx < Other.Ctx;
    }
  };

  struct CallLink final {
    ProcedureContextKey Caller;
    n_t CallSite{};

    bool operator<(const CallLink &Other) const {
      if (Caller < Other.Caller)
        return true;
      if (Other.Caller < Caller)
        return false;
      return std::less<n_t>{}(CallSite, Other.CallSite);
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
    ActiveCalls.clear();
    SolvedContexts.clear();
    SharedPlans.clear();
    SummaryCache.clear();
    std::deque<ProcedureContextKey> Worklist;
    std::set<ProcedureContextKey> InQueue;

    auto Enqueue = [&](ProcedureContextKey Key) {
      if (InQueue.insert(Key).second) {
        Worklist.push_back(std::move(Key));
      }
    };

    Context EmptyCtx;
    for (const auto &Seed : SeedFacts) {
      Result.IN(Seed.first, EmptyCtx) = Seed.second;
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
          if (!ICF->getExitPointsOf(Entry).empty())
            Enqueue({Entry, EmptyCtx});
        } else {
          auto Starts = ICF->getStartPointsOf(Entry);
          if (!Starts.empty() && Starts.front() != n_t{})
            Enqueue({Entry, EmptyCtx});
        }
      }
    }

    const bool DeltaSchedule = useForwardCallsiteDelta();
    while (!Worklist.empty()) {
      auto Key = Worklist.front();
      Worklist.pop_front();
      InQueue.erase(Key);

      const bool FirstSolve = SolvedContexts.insert(Key).second;
      bool OutChanged = false;
      bool CallerRelevantOutChanged = false;
      std::set<n_t> DirtyCallSites;
      auto *DirtyCallSitesPtr = DeltaSchedule ? &DirtyCallSites : nullptr;
      auto *OutChangedPtr = DeltaSchedule ? &OutChanged : nullptr;
      auto *CallerRelevantOutChangedPtr =
          DeltaSchedule ? &CallerRelevantOutChanged : nullptr;
      const bool Changed = solveProcedureForContext(
          Key, *ICF, FirstSolve, DirtyCallSitesPtr, OutChangedPtr,
          CallerRelevantOutChangedPtr);
      if (LastStatus == SolveStatus::InvalidProblem ||
          LastStatus == SolveStatus::NonConvergentStar) {
        HaveResult = LastStatus != SolveStatus::InvalidProblem;
        Result.setSolveStatus(LastStatus);
        Result.setContextSolveDiagnostics(Diagnostics);
        publishProcedureDiagnostics();
        return LastStatus;
      }
      auto IsQueued = [&](const ProcedureContextKey &Candidate) {
        return InQueue.count(Candidate) != 0;
      };
      if (Changed || FirstSolve)
        scheduleAdjacentProcedures(Key, *ICF, Enqueue, DirtyCallSitesPtr,
                                   FirstSolve, OutChanged,
                                   CallerRelevantOutChanged, IsQueued);
    }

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

  // Backward call boundaries depend on return-site OUT, which can change
  // independently of the callsite OUT tracked by incremental scheduling.
  bool useForwardCallsiteDelta() const {
    return ProcedureOptions.InterCallsiteDeltaSchedule &&
           Problem.direction() == dataflow::controlflow::FlowDirection::Forward;
  }

  bool useForwardExitDeltaWake() const {
    return ProcedureOptions.InterExitDeltaWake && useForwardCallsiteDelta();
  }

  bool useForwardCallEdgeCache() const {
    return ProcedureOptions.InterCallEdgeCache && useForwardCallsiteDelta();
  }

  class ProcedureProblemAdapter final
      : public IntraEliminationProblem<AnalysisTypesT> {
  public:
    ProcedureProblemAdapter(ProblemTy &Problem, f_t Function,
                            const Context &Ctx, const result_t &Result,
                            const i_t &ICF, const fact_t &EntryFact)
        : Problem(Problem), Function(Function), Ctx(Ctx), Result(Result),
          ICF(ICF), EntryFact(EntryFact) {}

    std::vector<n_t> nodes() const override {
      if (Function == f_t{}) {
        return {};
      }
      return ICF.getAllInstructionsOf(Function);
    }

    n_t entry() const override {
      if (Function == f_t{}) {
        return n_t{};
      }
      if (Problem.direction() ==
          ::dataflow::controlflow::FlowDirection::Backward) {
        auto Exits = ICF.getExitPointsOf(Function);
        return Exits.empty() ? n_t{} : Exits.front();
      }
      auto Starts = ICF.getStartPointsOf(Function);
      return Starts.empty() ? n_t{} : Starts.front();
    }

    std::vector<n_t> succs(n_t Node) const override {
      return ICF.getSuccsOf(Node, Problem.direction());
    }

    transfer_t edgeTransfer(n_t Src, n_t Dst) const override {
      return Problem.edgeTransfer(Src, Dst);
    }

    fact_t applyTransfer(const transfer_t &T, const fact_t &In) const override {
      InterSummaryTransferEvaluator<AnalysisTypesT, K> Evaluator(Problem, ICF,
                                                                 Result, Ctx);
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
  };

  void loadSeedFacts() { SeedFacts = Problem.initialSeeds(); }

  bool solveProcedureForContext(const ProcedureContextKey &Key, const i_t &ICF,
                                bool FirstSolve,
                                std::set<n_t> *DirtyCallSites = nullptr,
                                bool *AnyOutChanged = nullptr,
                                bool *AnyCallerRelevantOutChanged = nullptr) {
    if (DirtyCallSites != nullptr)
      DirtyCallSites->clear();
    if (AnyOutChanged != nullptr)
      *AnyOutChanged = false;
    if (AnyCallerRelevantOutChanged != nullptr)
      *AnyCallerRelevantOutChanged = false;
    auto Function = Key.Function;
    if (Function == f_t{} || ICF.getStartPointsOf(Function).empty()) {
      return false;
    }

    const bool DeltaSchedule = useForwardCallsiteDelta();
    if (DeltaSchedule)
      ++Diagnostics.procedure_boundary_checks;
    auto EntryFact = boundaryFactForContext(Function, Key.Ctx, ICF);
    LastBoundaries[Key] = EntryFact;
    const bool ExitDeltaWake = useForwardExitDeltaWake();
    std::vector<n_t> ExitPoints;
    if (ExitDeltaWake)
      ExitPoints = ICF.getExitPointsOf(Function);
    ProcedureProblemAdapter Adapter(Problem, Function, Key.Ctx, Result, ICF,
                                    EntryFact);
    auto Cached = SummaryCache.find(Key);
    if (Cached == SummaryCache.end()) {
      auto Shared = ShareProcedurePlans ? SharedPlans.find(Function)
                                        : SharedPlans.end();
      if (Shared != SharedPlans.end()) {
        Cached =
            SummaryCache.emplace(Key, CachedProcedure{{}, {}, Shared->second})
                .first;
        ++Diagnostics.context_prefix.SharedPlanHits;
        ++Cached->second.Diagnostics.context_prefix.SharedPlanHits;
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
        Cached = SummaryCache
                     .emplace(Key, CachedProcedure{{Builder.getResults(),
                                                    Adapter.nodes(),
                                                    Adapter.entry(), {}},
                                                   D})
                     .first;
        auto &Procedure = Cached->second.Owned;
        if (PrefixMode != ContextPrefixEvaluation::Generic) {
          auto &Prefix = Cached->second.Diagnostics.context_prefix;
          const auto PrepareStart = std::chrono::steady_clock::now();
          std::vector<typename PrefixPlan::Ref> Roots;
          Roots.reserve(Procedure.Nodes.size());
          for (auto Node : Procedure.Nodes)
            Roots.push_back(Procedure.Expressions.ExprTo(Node));
          Procedure.Prefix = PrefixPlan::prepare(Roots);
          Prefix.PrepareNS = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - PrepareStart)
                                 .count();
          if (Procedure.Prefix) {
            Prefix.Plans = 1;
            Prefix.DelegatedOperations = Procedure.Prefix->delegatedOperations();
          }
          Diagnostics.context_prefix.append(Prefix);
        }
        if (ShareProcedurePlans) {
          auto Plan = std::make_shared<const ProcedurePlan>(std::move(Procedure));
          SharedPlans.emplace(Function, Plan);
          Cached->second.Shared = std::move(Plan);
        }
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
    const auto &Procedure = Cached->second.plan();
    const auto *PublicationPlan =
        ShareProcedurePlans && ProcedureOptions.PublishNonNullPrefixQuerySlots &&
                Procedure.Prefix
            ? &*Procedure.Prefix
            : nullptr;
    std::optional<decltype(Procedure.Expressions)> ProcRes;
    if (!PublicationPlan)
      ProcRes.emplace(Procedure.Expressions);
    std::vector<std::optional<fact_t>> QuerySlots;
    const auto InterpStart = std::chrono::steady_clock::now();
    const auto &Nodes = Procedure.Nodes;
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
        std::size_t Next = 0;
        Plan->evaluate(EntryFact, Eval, Join,
                       [&](const auto &Fact) { ProcRes->IN(Nodes[Next++]) = Fact; },
                       Slots);
      }
      if (Reuse) {
        Slots.clear();
        Slots.swap(PrefixWorkspace);
      }
    } else {
      for (auto Node : Nodes)
        ProcRes->IN(Node) = Interpreter.eval(ProcRes->ExprTo(Node), EntryFact);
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
    auto &PerPair = Cached->second.Diagnostics;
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
    auto &Calls = ActiveCalls[Key];
    Calls.clear();
    const auto &Expressions = PublicationPlan ? Procedure.Expressions : *ProcRes;
    std::size_t NextQuery = 0;
    for (auto Inst : Nodes) {
      auto Expr = Expressions.ExprTo(Inst);
      if (ICF.isCallSite(Inst) && Expr &&
          !PathExprFactory<transfer_t>::isZero(Expr))
        Calls.insert(Inst);
      // Nodes were also used to prepare the plan's Roots, in this order.
      const auto *In = PublicationPlan
                           ? std::addressof(PublicationPlan->queryValue(NextQuery++, QuerySlots))
                           : ProcRes->tryIN(Inst);
      if (In == nullptr) {
        continue;
      }
      auto &InSlot = Result.IN(Inst, Key.Ctx);
      const bool InputChanged = !Problem.equal(InSlot, *In);
      if (InputChanged) {
        InSlot = *In;
        Changed = true;
      }

      if (DeltaSchedule && !FirstSolve && !InputChanged)
        continue;

      auto OutTransfer =
          Problem.direction() == dataflow::controlflow::FlowDirection::Backward
              ? Problem.edgeTransfer(n_t{}, Inst)
              : Problem.edgeTransfer(Inst, n_t{});
      auto Out = Problem.applyTransfer(OutTransfer, *In);
      auto &OutSlot = Result.OUT(Inst, Key.Ctx);
      if (!Problem.equal(OutSlot, Out)) {
        OutSlot = std::move(Out);
        Changed = true;
        EpochOutChanged = true;
        if (!ExitDeltaWake ||
            std::find(ExitPoints.begin(), ExitPoints.end(), Inst) !=
                ExitPoints.end()) {
          EpochCallerRelevantOutChanged = true;
        }
        if (DirtyCallSites != nullptr && Calls.count(Inst) != 0 &&
            DirtyCallSites->insert(Inst).second) {
          ++Diagnostics.procedure_schedule_dirty_callsites;
        }
      }
    }

    if (DeltaSchedule && EpochOutChanged)
      ++Diagnostics.procedure_out_changed_epochs;
    if (DeltaSchedule && EpochCallerRelevantOutChanged)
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

    auto Starts = ICF.getStartPointsOf(Function);
    auto Exits = ICF.getExitPointsOf(Function);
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
          for (auto RetSite : ICF.getReturnSitesOfCallAt(Link.CallSite)) {
            if (RetSite == n_t{})
              continue;
            auto *RetFacts = Result.tryOUT(RetSite, Link.Caller.Ctx);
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

    const bool UseEdgeCache = useForwardCallEdgeCache();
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
            ++Diagnostics.procedure_call_edge_cache_reuses;
            continue;
          }
        }
        auto *CallerFacts = Result.tryOUT(Link.CallSite, Link.Caller.Ctx);
        if (CallerFacts == nullptr)
          continue;
        if (UseEdgeCache)
          ++Diagnostics.procedure_call_edge_cache_evaluations;
        InterSummaryTransferEvaluator<AnalysisTypesT, K> Evaluator(
            Problem, ICF, Result, Link.Caller.Ctx);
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
    if (!useForwardCallEdgeCache())
      return CallEdgeRefresh::Unavailable;

    auto *CallerFacts = Result.tryOUT(Link.CallSite, Link.Caller.Ctx);
    if (CallerFacts == nullptr) {
      CallEdgeFacts[CalleeKey].erase(Link);
      return CallEdgeRefresh::Unavailable;
    }

    InterSummaryTransferEvaluator<AnalysisTypesT, K> Evaluator(
        Problem, ICF, Result, Link.Caller.Ctx);
    auto Fact = Evaluator.applyCallEntry(Link.CallSite, Callee, *CallerFacts);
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
                                  const std::set<n_t> *DirtyCallSites,
                                  bool FirstSolve, bool AnyOutChanged,
                                  bool CallerRelevantOutChanged,
                                  IsQueuedT &&IsQueued) {
    const bool DeltaSchedule = useForwardCallsiteDelta();
    const bool UseEdgeCache = useForwardCallEdgeCache();
    auto CallsIt = ActiveCalls.find(Key);
    if (CallsIt != ActiveCalls.end()) {
      for (auto Inst : CallsIt->second) {
        if (DeltaSchedule && !FirstSolve &&
            (DirtyCallSites == nullptr || DirtyCallSites->count(Inst) == 0)) {
          ++Diagnostics.procedure_schedule_callsite_skips;
          continue;
        }
        if (DeltaSchedule)
          ++Diagnostics.procedure_schedule_callsite_checks;
        Context CalleeCtx = Key.Ctx;
        CalleeCtx.push_back(Inst);
        for (auto Callee : ICF.getCalleesOfCallAt(Inst)) {
          if (Callee == f_t{} || ICF.getStartPointsOf(Callee).empty() ||
              ICF.getExitPointsOf(Callee).empty())
            continue;
          ProcedureContextKey CalleeKey{Callee, CalleeCtx};
          CallLink Link{Key, Inst};
          IncomingCalls[CalleeKey].insert(Link);
          const bool AlreadyQueued = IsQueued(CalleeKey);
          auto LastIt = LastBoundaries.find(CalleeKey);
          if (DeltaSchedule &&
              (AlreadyQueued || LastIt == LastBoundaries.end())) {
            if (UseEdgeCache) {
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
          if (DeltaSchedule)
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
          useForwardExitDeltaWake() ? CallerRelevantOutChanged : AnyOutChanged;
      for (const auto &Link : LinksIt->second) {
        if (DeltaSchedule && !FirstSolve && !WakeForOut) {
          ++Diagnostics.procedure_schedule_caller_skips;
          continue;
        }
        if (DeltaSchedule)
          ++Diagnostics.procedure_schedule_caller_checks;
        Enqueue(Link.Caller);
      }
    }
  }

  ProblemTy &Problem;
  using PrefixPlan = detail::PartialPrefixPlan<transfer_t>;
  struct ProcedurePlan {
    DataFlowResultT<n_t, fact_t, transfer_t> Expressions;
    std::vector<n_t> Nodes;
    n_t Boundary{};
    std::optional<PrefixPlan> Prefix;
  };
  struct CachedProcedure {
    ProcedurePlan Owned;
    SolveDiagnostics Diagnostics;
    std::shared_ptr<const ProcedurePlan> Shared = {};

    const ProcedurePlan &plan() const { return Shared ? *Shared : Owned; }
  };
  void publishProcedureDiagnostics() {
    std::vector<ProcedureContextDiagnostics<K, n_t>> Records;
    for (const auto &Pair : SummaryCache) {
      const auto &Plan = Pair.second.plan();
      Records.push_back({Plan.Boundary, Pair.first.Ctx, Plan.Nodes,
                         Pair.second.Diagnostics});
    }
    Result.setProcedureContextDiagnostics(std::move(Records));
  }
  std::map<ProcedureContextKey, CachedProcedure> SummaryCache;
  // Only the finalized plan is shared. Diagnostics and facts are per context.
  std::map<f_t, std::shared_ptr<const ProcedurePlan>> SharedPlans;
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
  std::map<ProcedureContextKey, std::set<CallLink>> IncomingCalls;
  std::map<ProcedureContextKey, std::map<CallLink, fact_t>> CallEdgeFacts;
  std::map<ProcedureContextKey, std::set<CallLink>> DeferredCallEdgeFacts;
  std::map<ProcedureContextKey, fact_t> LastBoundaries;
  std::map<ProcedureContextKey, std::set<n_t>> ActiveCalls;
  std::set<ProcedureContextKey> SolvedContexts;

  static EliminationOptions defaultProcedureOptions() {
    EliminationOptions Options;
    Options.Method = EliminationMethod::ADTSimple;
    return Options;
  }
};

} // namespace elimination

