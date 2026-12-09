#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Domains/IndexedSet.h"
#include "Dataflow/APA/Solver/Inter/ContextSolver.h"
#include "EliminationTestSupport.h"

#include <set>
#include <utility>

namespace {

struct KLimitedReachabilityTypes {
  using n_t = llvm::Instruction *;
  using fact_t = bool;
  using transfer_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = elimination::ReachabilityDomain;
};

class KLimitedReachabilityProblem final
    : public elimination::LLVMInterEliminationProblem<
          KLimitedReachabilityTypes> {
public:
  KLimitedReachabilityProblem(llvm::Function *Entry,
                              const dataflow::controlflow::InterCFG *ICF)
      : LLVMInterEliminationProblem(std::vector<llvm::Function *>{Entry}, ICF) {
  }

  bool normalFlow(llvm::Instruction *, const bool &In) override { return In; }
  bool callFlow(llvm::Instruction *, llvm::Function *,
                const bool &In) override {
    return In;
  }
  bool returnFlow(llvm::Instruction *, llvm::Function *, llvm::Instruction *,
                  llvm::Instruction *, const bool &In) override {
    return In;
  }
  bool callToRetFlow(llvm::Instruction *, llvm::Instruction *,
                     const std::vector<llvm::Function *> &,
                     const bool &In) override {
    return In;
  }

  std::unordered_map<llvm::Instruction *, bool> initialSeeds() override {
    auto *Entry = getEntryPoints().front();
    return {{&Entry->getEntryBlock().front(), true}};
  }
};

template <unsigned K> auto runKLimitedReachability(llvm::Function *Entry) {
  dataflow::controlflow::LLVMInterCFG ICF(Entry->getParent());
  KLimitedReachabilityProblem Problem(Entry, &ICF);
  elimination::InterEliminationSolver<KLimitedReachabilityTypes, K> Solver(
      Problem);
  EXPECT_EQ(Solver.solve(), elimination::SolveStatus::Ok);
  EXPECT_NE(Solver.getResults(), nullptr);
  return *Solver.getResults();
}

llvm::CallInst *firstCall(llvm::Function *F) {
  for (auto &BB : *F)
    for (auto &I : BB)
      if (auto *Call = llvm::dyn_cast<llvm::CallInst>(&I))
        return Call;
  return nullptr;
}

// root -> weighted -> {stable leaf, value-producing leaf}
// weighted loops after the two calls. Once value-producing exits, the stable
// call's OUT changes, but callFlow projects that change away.
struct IncrementalSkipICF final {
  bool isCallSite(int Inst) const {
    return Inst == 2 || Inst == 12 || Inst == 13;
  }

  std::vector<int> getAllInstructionsOf(int Function) const {
    switch (Function) {
    case 100:
      return {1, 2, 3};
    case 200:
      return {11, 12, 13, 14, 15};
    case 300:
      return {21, 22};
    case 400:
      return {31, 32};
    default:
      return {};
    }
  }

  std::vector<int> getSuccsOf(int Inst,
                              dataflow::controlflow::FlowDirection) const {
    switch (Inst) {
    case 1:
      return {2};
    case 2:
      return {3};
    case 11:
      return {12};
    case 12:
      return {13};
    case 13:
      return {14};
    case 14:
      return {12, 15};
    case 21:
      return {22};
    case 31:
      return {32};
    default:
      return {};
    }
  }

  int getFunctionOf(int Inst) const {
    if (Inst >= 1 && Inst <= 3)
      return 100;
    if (Inst >= 11 && Inst <= 15)
      return 200;
    if (Inst >= 21 && Inst <= 22)
      return 300;
    if (Inst >= 31 && Inst <= 32)
      return 400;
    return 0;
  }

  std::vector<int> getStartPointsOf(int Function) const {
    switch (Function) {
    case 100:
      return {1};
    case 200:
      return {11};
    case 300:
      return {21};
    case 400:
      return {31};
    default:
      return {};
    }
  }

  std::vector<int> getExitPointsOf(int Function) const {
    switch (Function) {
    case 100:
      return {3};
    case 200:
      return {15};
    case 300:
      return {22};
    case 400:
      return {32};
    default:
      return {};
    }
  }

  std::vector<int> getReturnSitesOfCallAt(int CallSite) const {
    switch (CallSite) {
    case 2:
      return {3};
    case 12:
      return {13};
    case 13:
      return {14};
    default:
      return {};
    }
  }

  std::vector<int> getCalleesOfCallAt(int CallSite) const {
    switch (CallSite) {
    case 2:
      return {200};
    case 12:
      return {300};
    case 13:
      return {400};
    default:
      return {};
    }
  }
};

struct IncrementalSkipTypes final {
  using n_t = int;
  using fact_t = std::set<int>;
  using transfer_t = int;
  using f_t = int;
  using i_t = IncrementalSkipICF;
  using abstract_domain_t = elimination::UnionDomain<fact_t>;
};

class IncrementalSkipProblem final
    : public elimination::InterEliminationProblem<IncrementalSkipTypes> {
public:
  explicit IncrementalSkipProblem(const IncrementalSkipICF &ICF)
      : InterEliminationProblem({100}, &ICF), ICF(ICF) {}

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    fact_t Out = In;
    if (Inst == 32)
      Out.insert(9);
    return Out;
  }

  fact_t callFlow(n_t CallSite, f_t, const fact_t &In) override {
    if (CallSite == 12)
      return In.count(1) != 0 ? fact_t{1} : fact_t{};
    return In;
  }

  fact_t returnFlow(n_t, f_t Callee, n_t, n_t, const fact_t &In) override {
    fact_t Out = In;
    if (Callee == 400)
      Out.insert(9);
    return Out;
  }

  fact_t callToRetFlow(n_t, n_t, const std::vector<f_t> &,
                       const fact_t &In) override {
    return In;
  }

  std::vector<f_t> getCalleesOfCallAt(n_t CallSite) const override {
    return ICF.getCalleesOfCallAt(CallSite);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override { return {{1, {1}}}; }

private:
  const IncrementalSkipICF &ICF;
};

// The root calls one callee from two callsites. The first edge grows from {}
// to {7}, while the second edge already contributes {7, 8} to the shared
// callee boundary. The changed edge is therefore covered by the prior join.
struct CoveredEdgeICF final {
  bool isCallSite(int Inst) const {
    return Inst == 2 || Inst == 3 || Inst == 4;
  }

  std::vector<int> getAllInstructionsOf(int Function) const {
    switch (Function) {
    case 100:
      return {1, 2, 3, 4, 5};
    case 200:
      return {11, 12};
    case 300:
      return {21, 22};
    default:
      return {};
    }
  }

  std::vector<int> getSuccsOf(int Inst,
                              dataflow::controlflow::FlowDirection) const {
    switch (Inst) {
    case 1:
      return {2};
    case 2:
      return {3};
    case 3:
      return {4};
    case 4:
      return {5};
    case 5:
      return {2};
    case 11:
      return {12};
    case 21:
      return {22};
    default:
      return {};
    }
  }

  int getFunctionOf(int Inst) const {
    if (Inst >= 1 && Inst <= 5)
      return 100;
    if (Inst >= 11 && Inst <= 12)
      return 200;
    if (Inst >= 21 && Inst <= 22)
      return 300;
    return 0;
  }

  std::vector<int> getStartPointsOf(int Function) const {
    switch (Function) {
    case 100:
      return {1};
    case 200:
      return {11};
    case 300:
      return {21};
    default:
      return {};
    }
  }

  std::vector<int> getExitPointsOf(int Function) const {
    switch (Function) {
    case 100:
      return {5};
    case 200:
      return {12};
    case 300:
      return {22};
    default:
      return {};
    }
  }

  std::vector<int> getReturnSitesOfCallAt(int CallSite) const {
    switch (CallSite) {
    case 2:
      return {3};
    case 3:
      return {4};
    case 4:
      return {5};
    default:
      return {};
    }
  }

  std::vector<int> getCalleesOfCallAt(int CallSite) const {
    switch (CallSite) {
    case 2:
    case 3:
      return {200};
    case 4:
      return {300};
    default:
      return {};
    }
  }
};

struct CoveredEdgeTypes final {
  using n_t = int;
  using fact_t = std::set<int>;
  using transfer_t = int;
  using f_t = int;
  using i_t = CoveredEdgeICF;
  using abstract_domain_t = elimination::UnionDomain<fact_t>;
};

class CoveredEdgeProblem final
    : public elimination::InterEliminationProblem<CoveredEdgeTypes> {
public:
  explicit CoveredEdgeProblem(const CoveredEdgeICF &ICF,
                              bool CoveredValue = true)
      : InterEliminationProblem({100}, &ICF), ICF(ICF),
        CoveredValue(CoveredValue) {}

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    fact_t Out = In;
    if (Inst == 22)
      Out.insert(9);
    return Out;
  }

  fact_t callFlow(n_t CallSite, f_t, const fact_t &In) override {
    if (CallSite == 2)
      return In.count(9) != 0 ? fact_t{CoveredValue ? 7 : 9} : fact_t{};
    if (CallSite == 3)
      return {7, 8};
    return In;
  }

  fact_t returnFlow(n_t, f_t Callee, n_t, n_t, const fact_t &In) override {
    fact_t Out = In;
    if (Callee == 300)
      Out.insert(9);
    return Out;
  }

  fact_t callToRetFlow(n_t, n_t, const std::vector<f_t> &,
                       const fact_t &In) override {
    return In;
  }

  std::vector<f_t> getCalleesOfCallAt(n_t CallSite) const override {
    return ICF.getCalleesOfCallAt(CallSite);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override { return {{1, {1}}}; }

private:
  const CoveredEdgeICF &ICF;
  const bool CoveredValue;
};

struct UnionReplacementTypes final {
  using n_t = int;
  using fact_t = elimination::IndexedSet<int>;
  using transfer_t = int;
  using f_t = int;
  using i_t = CoveredEdgeICF;
  using abstract_domain_t = elimination::IndexedUnionDomain<int>;
};

class UnionReplacementProblem final
    : public elimination::InterEliminationProblem<UnionReplacementTypes> {
public:
  explicit UnionReplacementProblem(const CoveredEdgeICF &ICF)
      : InterEliminationProblem({100}, &ICF, makeDomain()), ICF(ICF) {}

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    fact_t Out = In;
    if (Inst == 22)
      Out.insert(9);
    return Out;
  }

  fact_t callFlow(n_t CallSite, f_t, const fact_t &In) override {
    if (CallSite == 2)
      return In.count(9) != 0 ? makeFact({8}) : makeFact({7});
    if (CallSite == 3)
      return makeFact({8});
    return In;
  }

  fact_t returnFlow(n_t, f_t Callee, n_t, n_t,
                    const fact_t &In) override {
    fact_t Out = In;
    if (Callee == 300)
      Out.insert(9);
    return Out;
  }

  fact_t callToRetFlow(n_t, n_t, const std::vector<f_t> &,
                       const fact_t &In) override {
    return In;
  }

  std::vector<f_t> getCalleesOfCallAt(n_t CallSite) const override {
    return ICF.getCalleesOfCallAt(CallSite);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    return {{1, makeFact({7})}};
  }

private:
  static abstract_domain_t makeDomain() {
    auto Universe = fact_t::makeUniverse(std::vector<int>{7, 8, 9});
    return abstract_domain_t(std::move(Universe));
  }

  fact_t makeFact(std::initializer_list<int> Values) const {
    fact_t Fact = this->getAbstractDomain().bottom();
    Fact.insert(Values.begin(), Values.end());
    return Fact;
  }

  const CoveredEdgeICF &ICF;
};

// Forward order in Root: call Leaf, return site, call Root, return site, exit.
// A zero-length call string merges the recursive call with the seeded context.
struct BackwardScheduleICF final {
  static constexpr int Root = 100;
  static constexpr int Leaf = 200;
  static constexpr int LeafCall = 1;
  static constexpr int RootCall = 3;
  static constexpr int RootExit = 5;
  static constexpr int LeafExit = 12;

  bool isCallSite(int Inst) const { return Inst == LeafCall || Inst == RootCall; }

  std::vector<int> getAllInstructionsOf(int Function) const {
    return Function == Root ? std::vector<int>{1, 2, 3, 4, 5}
                            : std::vector<int>{11, 12};
  }

  std::vector<int>
  getSuccsOf(int Inst, dataflow::controlflow::FlowDirection) const {
    if ((Inst > LeafCall && Inst <= RootExit) || Inst == LeafExit)
      return {Inst - 1};
    return {};
  }

  int getFunctionOf(int Inst) const { return Inst <= RootExit ? Root : Leaf; }

  std::vector<int> getStartPointsOf(int Function) const {
    return {Function == Root ? LeafCall : 11};
  }

  std::vector<int> getExitPointsOf(int Function) const {
    return {Function == Root ? RootExit : LeafExit};
  }

  std::vector<int> getReturnSitesOfCallAt(int Inst) const {
    return isCallSite(Inst) ? std::vector<int>{Inst + 1} : std::vector<int>{};
  }

  std::vector<int> getCalleesOfCallAt(int Inst) const {
    if (Inst == LeafCall)
      return {Leaf};
    if (Inst == RootCall)
      return {Root};
    return {};
  }
};

struct BackwardScheduleTypes {
  using n_t = int;
  using f_t = int;
  using transfer_t = int;
  using fact_t = std::set<int>;
  using i_t = BackwardScheduleICF;
  using abstract_domain_t = elimination::UnionDomain<fact_t>;
};

class BackwardScheduleProblem final
    : public elimination::InterEliminationProblem<BackwardScheduleTypes> {
public:
  explicit BackwardScheduleProblem(const BackwardScheduleICF &ICF)
      : InterEliminationProblem({BackwardScheduleICF::Root}, &ICF) {}

  dataflow::controlflow::FlowDirection direction() const override {
    return dataflow::controlflow::FlowDirection::Backward;
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    return Inst == BackwardScheduleICF::LeafCall ? fact_t{} : In;
  }

  fact_t callFlow(n_t, f_t, const fact_t &In) override { return In; }

  fact_t returnFlow(n_t, f_t Callee, n_t, n_t, const fact_t &In) override {
    auto Out = In;
    if (Callee == BackwardScheduleICF::Root)
      Out.insert(2);
    return Out;
  }

  fact_t callToRetFlow(n_t, n_t, const std::vector<f_t> &,
                       const fact_t &In) override {
    return In;
  }

  std::vector<f_t> getCalleesOfCallAt(n_t Inst) const override {
    return getICFG()->getCalleesOfCallAt(Inst);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    return {{BackwardScheduleICF::RootExit, {1}}};
  }
};

template <typename FactMap>
void expectSameFacts(const FactMap &Expected, const FactMap &Actual) {
  ASSERT_EQ(Actual.size(), Expected.size());
  for (const auto &Entry : Expected) {
    const auto It = Actual.find(Entry.first);
    ASSERT_NE(It, Actual.end()) << "instruction " << Entry.first.Inst;
    EXPECT_EQ(It->second, Entry.second) << "instruction " << Entry.first.Inst;
  }
}

void expectInactiveScheduling(const elimination::SolveDiagnostics &D) {
  EXPECT_EQ(D.procedure_boundary_checks, 0u);
  EXPECT_EQ(D.procedure_out_changed_epochs, 0u);
  EXPECT_EQ(D.procedure_schedule_dirty_callsites, 0u);
  EXPECT_EQ(D.procedure_schedule_callsite_checks, 0u);
  EXPECT_EQ(D.procedure_schedule_callsite_skips, 0u);
  EXPECT_EQ(D.procedure_schedule_caller_checks, 0u);
  EXPECT_EQ(D.procedure_schedule_caller_skips, 0u);
  EXPECT_EQ(D.procedure_caller_relevant_out_changed_epochs, 0u);
  EXPECT_EQ(D.procedure_call_edge_cache_evaluations, 0u);
  EXPECT_EQ(D.procedure_call_edge_cache_reuses, 0u);
  EXPECT_EQ(D.procedure_call_edge_cache_unchanged_skips, 0u);
  EXPECT_EQ(D.procedure_call_edge_cache_unready_deferrals, 0u);
}

} // namespace

TEST(InterIncrementalSchedule, BackwardUsesConservativeScheduling) {
  const BackwardScheduleICF ICF;
  using Solver = elimination::InterEliminationSolver<BackwardScheduleTypes, 0>;
  auto Options = elimination::defaultContextOptions();
  BackwardScheduleProblem ReferenceProblem(ICF);
  Solver Reference(ReferenceProblem, Options);
  ASSERT_EQ(Reference.solve(), elimination::SolveStatus::Ok);
  ASSERT_NE(Reference.getResults(), nullptr);
  const auto &Expected = *Reference.getResults();
  const auto *LeafEntryFact = Expected.tryIN(BackwardScheduleICF::LeafExit, {});
  ASSERT_NE(LeafEntryFact, nullptr);
  EXPECT_EQ(*LeafEntryFact, (std::set<int>{1, 2}));
  expectInactiveScheduling(Reference.getDiagnostics());

  Options.InterCallsiteDeltaSchedule = true;
  for (const auto &[ExitDelta, EdgeCache] :
       {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}}) {
    SCOPED_TRACE(::testing::Message()
                 << "exit delta=" << ExitDelta << ", edge cache=" << EdgeCache);
    Options.InterExitDeltaWake = ExitDelta;
    Options.InterCallEdgeCache = EdgeCache;
    BackwardScheduleProblem Problem(ICF);
    Solver Run(Problem, Options);
    ASSERT_EQ(Run.solve(), elimination::SolveStatus::Ok);
    ASSERT_NE(Run.getResults(), nullptr);
    expectSameFacts(Expected.getINMap(), Run.getResults()->getINMap());
    expectSameFacts(Expected.getOUTMap(), Run.getResults()->getOUTMap());
    expectInactiveScheduling(Run.getDiagnostics());
  }
}

TEST(InterIncrementalSchedule, DirectAPISuboptionsRequireCallsiteDelta) {
  const IncrementalSkipICF ICF;
  using Solver = elimination::InterEliminationSolver<IncrementalSkipTypes, 2>;
  const auto Defaults = elimination::defaultContextOptions();
  IncrementalSkipProblem ReferenceProblem(ICF);
  Solver Reference(ReferenceProblem, Defaults);
  ASSERT_EQ(Reference.solve(), elimination::SolveStatus::Ok);
  ASSERT_NE(Reference.getResults(), nullptr);
  const auto &Expected = *Reference.getResults();

  for (const bool EdgeCache : {false, true}) {
    SCOPED_TRACE(EdgeCache ? "edge cache alone" : "exit delta alone");
    auto Options = Defaults;
    Options.InterCallEdgeCache = EdgeCache;
    Options.InterExitDeltaWake = !EdgeCache;
    IncrementalSkipProblem Problem(ICF);
    Solver Run(Problem, Options);
    ASSERT_EQ(Run.solve(), elimination::SolveStatus::Ok);
    ASSERT_NE(Run.getResults(), nullptr);
    expectSameFacts(Expected.getINMap(), Run.getResults()->getINMap());
    expectSameFacts(Expected.getOUTMap(), Run.getResults()->getOUTMap());
    expectInactiveScheduling(Run.getDiagnostics());
  }
}

TEST(InterIncrementalSchedule, UnchangedEdgeSkipsBoundaryReduction) {
  IncrementalSkipICF ICF;
  IncrementalSkipProblem Problem(ICF);
  elimination::EliminationOptions Options;
  Options.Method = elimination::EliminationMethod::ADTSimple;
  Options.InterCallsiteDeltaSchedule = true;
  Options.InterExitDeltaWake = true;
  Options.InterCallEdgeCache = true;

  elimination::InterEliminationSolver<IncrementalSkipTypes, 2> Solver(Problem,
                                                                      Options);
  ASSERT_EQ(Solver.solve(), elimination::SolveStatus::Ok);
  const auto &Diagnostics = Solver.getDiagnostics();
  EXPECT_GT(Diagnostics.procedure_call_edge_cache_evaluations, 0u);
  EXPECT_GT(Diagnostics.procedure_call_edge_cache_reuses, 0u);
  EXPECT_GT(Diagnostics.procedure_call_edge_cache_unchanged_skips, 0u);

  IncrementalSkipICF ReferenceICF;
  IncrementalSkipProblem ReferenceProblem(ReferenceICF);
  Options.InterCallEdgeCache = false;
  elimination::InterEliminationSolver<IncrementalSkipTypes, 2> Reference(
      ReferenceProblem, Options);
  ASSERT_EQ(Reference.solve(), elimination::SolveStatus::Ok);
  const auto &ReferenceDiagnostics = Reference.getDiagnostics();
  EXPECT_EQ(Diagnostics.procedure_context_count,
            ReferenceDiagnostics.procedure_context_count);

  const auto *CachedResult = Solver.getResults();
  const auto *ReferenceResult = Reference.getResults();
  ASSERT_NE(CachedResult, nullptr);
  ASSERT_NE(ReferenceResult, nullptr);
  ASSERT_EQ(CachedResult->getINMap().size(),
            ReferenceResult->getINMap().size());
  ASSERT_EQ(CachedResult->getOUTMap().size(),
            ReferenceResult->getOUTMap().size());
  for (const auto &Entry : ReferenceResult->getINMap()) {
    const auto Cached = CachedResult->getINMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getINMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
  for (const auto &Entry : ReferenceResult->getOUTMap()) {
    const auto Cached = CachedResult->getOUTMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getOUTMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
}

TEST(InterIncrementalSchedule, ChangedEdgeCoveredByBoundaryRecomputesReduction) {
  CoveredEdgeICF ICF;
  CoveredEdgeProblem Problem(ICF);
  elimination::EliminationOptions Options;
  Options.Method = elimination::EliminationMethod::ADTSimple;
  Options.InterCallsiteDeltaSchedule = true;
  Options.InterExitDeltaWake = true;
  Options.InterCallEdgeCache = true;

  elimination::InterEliminationSolver<CoveredEdgeTypes, 0> Solver(Problem,
                                                                  Options);
  ASSERT_EQ(Solver.solve(), elimination::SolveStatus::Ok);
  const auto &Diagnostics = Solver.getDiagnostics();
  EXPECT_GT(Diagnostics.procedure_call_edge_cache_evaluations, 0u);
  EXPECT_GT(Diagnostics.procedure_boundary_checks, 0u);

  CoveredEdgeICF ReferenceICF;
  CoveredEdgeProblem ReferenceProblem(ReferenceICF);
  Options.InterCallEdgeCache = false;
  elimination::InterEliminationSolver<CoveredEdgeTypes, 0> Reference(
      ReferenceProblem, Options);
  ASSERT_EQ(Reference.solve(), elimination::SolveStatus::Ok);
  const auto &ReferenceDiagnostics = Reference.getDiagnostics();
  EXPECT_EQ(Diagnostics.procedure_context_count,
            ReferenceDiagnostics.procedure_context_count);

  const auto *CachedResult = Solver.getResults();
  const auto *ReferenceResult = Reference.getResults();
  ASSERT_NE(CachedResult, nullptr);
  ASSERT_NE(ReferenceResult, nullptr);
  ASSERT_EQ(CachedResult->getINMap().size(),
            ReferenceResult->getINMap().size());
  ASSERT_EQ(CachedResult->getOUTMap().size(),
            ReferenceResult->getOUTMap().size());
  for (const auto &Entry : ReferenceResult->getINMap()) {
    const auto Cached = CachedResult->getINMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getINMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
  for (const auto &Entry : ReferenceResult->getOUTMap()) {
    const auto Cached = CachedResult->getOUTMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getOUTMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
}

TEST(InterIncrementalSchedule,
     ReplacedUnionEdgeCoveredByBoundaryRecomputesReduction) {
  CoveredEdgeICF ICF;
  UnionReplacementProblem Problem(ICF);
  elimination::EliminationOptions Options;
  Options.Method = elimination::EliminationMethod::ADTSimple;
  Options.InterCallsiteDeltaSchedule = true;
  Options.InterExitDeltaWake = true;
  Options.InterCallEdgeCache = true;

  elimination::InterEliminationSolver<UnionReplacementTypes, 0> Solver(
      Problem, Options);
  ASSERT_EQ(Solver.solve(), elimination::SolveStatus::Ok);

  CoveredEdgeICF ReferenceICF;
  UnionReplacementProblem ReferenceProblem(ReferenceICF);
  Options.InterCallEdgeCache = false;
  elimination::InterEliminationSolver<UnionReplacementTypes, 0> Reference(
      ReferenceProblem, Options);
  ASSERT_EQ(Reference.solve(), elimination::SolveStatus::Ok);

  const auto *CachedResult = Solver.getResults();
  const auto *ReferenceResult = Reference.getResults();
  ASSERT_NE(CachedResult, nullptr);
  ASSERT_NE(ReferenceResult, nullptr);
  ASSERT_EQ(CachedResult->getINMap().size(),
            ReferenceResult->getINMap().size());
  ASSERT_EQ(CachedResult->getOUTMap().size(),
            ReferenceResult->getOUTMap().size());
  for (const auto &Entry : ReferenceResult->getINMap()) {
    const auto Cached = CachedResult->getINMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getINMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
  for (const auto &Entry : ReferenceResult->getOUTMap()) {
    const auto Cached = CachedResult->getOUTMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getOUTMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
}

TEST(InterIncrementalSchedule, EnqueuedEdgeDefersBoundaryReduction) {
  CoveredEdgeICF ICF;
  CoveredEdgeProblem Problem(ICF, false);
  elimination::EliminationOptions Options;
  Options.Method = elimination::EliminationMethod::ADTSimple;
  Options.InterCallsiteDeltaSchedule = true;
  Options.InterExitDeltaWake = true;
  Options.InterCallEdgeCache = true;

  elimination::InterEliminationSolver<CoveredEdgeTypes, 0> Solver(Problem,
                                                                  Options);
  ASSERT_EQ(Solver.solve(), elimination::SolveStatus::Ok);
  const auto &Diagnostics = Solver.getDiagnostics();
  EXPECT_GT(Diagnostics.procedure_call_edge_cache_evaluations, 0u);
  EXPECT_GT(Diagnostics.procedure_call_edge_cache_unready_deferrals, 0u);

  CoveredEdgeICF ReferenceICF;
  CoveredEdgeProblem ReferenceProblem(ReferenceICF, false);
  Options.InterCallEdgeCache = false;
  elimination::InterEliminationSolver<CoveredEdgeTypes, 0> Reference(
      ReferenceProblem, Options);
  ASSERT_EQ(Reference.solve(), elimination::SolveStatus::Ok);
  const auto &ReferenceDiagnostics = Reference.getDiagnostics();
  EXPECT_EQ(Diagnostics.procedure_context_count,
            ReferenceDiagnostics.procedure_context_count);
  EXPECT_EQ(Diagnostics.procedure_summary_reuses,
            ReferenceDiagnostics.procedure_summary_reuses);

  const auto *CachedResult = Solver.getResults();
  const auto *ReferenceResult = Reference.getResults();
  ASSERT_NE(CachedResult, nullptr);
  ASSERT_NE(ReferenceResult, nullptr);
  ASSERT_EQ(CachedResult->getINMap().size(),
            ReferenceResult->getINMap().size());
  ASSERT_EQ(CachedResult->getOUTMap().size(),
            ReferenceResult->getOUTMap().size());
  for (const auto &Entry : ReferenceResult->getINMap()) {
    const auto Cached = CachedResult->getINMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getINMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
  for (const auto &Entry : ReferenceResult->getOUTMap()) {
    const auto Cached = CachedResult->getOUTMap().find(Entry.first);
    ASSERT_NE(Cached, CachedResult->getOUTMap().end());
    EXPECT_EQ(Cached->second, Entry.second);
  }
}

TEST_F(APATest, InterproceduralReachabilityDirectCallAndDeadFunction) {
  const char *Source = R"(
    define i32 @id(i32 %x) {
    entry:
      %sum = add i32 %x, 0
      ret i32 %sum
    }

    define i32 @dead() {
    entry:
      %unused = add i32 7, 8
      ret i32 %unused
    }

    define i32 @main() {
    entry:
      %call = call i32 @id(i32 3)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *Id = Module->getFunction("id");
  auto *Dead = Module->getFunction("dead");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Id, nullptr);
  ASSERT_NE(Dead, nullptr);

  auto Result = elimination::runInterElimReachability(Main);
  ASSERT_TRUE(Result.hasSolveMetadata());
  EXPECT_EQ(Result.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *CalleeEntry = &*Id->getEntryBlock().begin();
  auto *CalleeRet = findFirst<llvm::ReturnInst>(Id);
  auto *DeadInst = findInstructionByName(Dead, "unused");
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(CalleeEntry, nullptr);
  ASSERT_NE(CalleeRet, nullptr);
  ASSERT_NE(DeadInst, nullptr);

  EXPECT_NE(Result.tryIN(Call, {}), nullptr);
  EXPECT_NE(Result.tryIN(MainRet, {}), nullptr);
  EXPECT_NE(Result.tryIN(CalleeEntry, {Call}), nullptr);
  EXPECT_NE(Result.tryIN(CalleeRet, {Call}), nullptr);
  EXPECT_EQ(Result.tryIN(DeadInst, {}), nullptr);
}

TEST_F(APATest, KLimitedCallStringsDoNotCreateTruncatedCallerContexts) {
  const char *Source = R"(
    define void @f3() {
    entry:
      ret void
    }
    define void @f2() {
    entry:
      call void @f3()
      ret void
    }
    define void @f1() {
    entry:
      call void @f2()
      ret void
    }
    define void @main() {
    entry:
      call void @f1()
      ret void
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *F1 = Module->getFunction("f1");
  auto *F2 = Module->getFunction("f2");
  auto *F3 = Module->getFunction("f3");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(F1, nullptr);
  ASSERT_NE(F2, nullptr);
  ASSERT_NE(F3, nullptr);

  auto *Call0 = firstCall(Main);
  auto *Call1 = firstCall(F1);
  auto *Call2 = firstCall(F2);
  ASSERT_NE(Call0, nullptr);
  ASSERT_NE(Call1, nullptr);
  ASSERT_NE(Call2, nullptr);

  auto Result = runKLimitedReachability<2>(Main);
  auto *F2Entry = &F2->getEntryBlock().front();
  auto *F3Entry = &F3->getEntryBlock().front();
  ASSERT_NE(Result.tryIN(F2Entry, {Call0, Call1}), nullptr);
  EXPECT_TRUE(*Result.tryIN(F2Entry, {Call0, Call1}));
  ASSERT_NE(Result.tryIN(F3Entry, {Call1, Call2}), nullptr);
  EXPECT_TRUE(*Result.tryIN(F3Entry, {Call1, Call2}));

  // Returning from [Call1, Call2] must wake the actual f2 caller context
  // [Call0, Call1], rather than fabricating the shortened context [Call1].
  EXPECT_EQ(Result.tryIN(F2Entry, {Call1}), nullptr);
}

TEST_F(APATest, ZeroLengthCallStringsMergeCallersIntoEmptyContext) {
  const char *Source = R"(
    define void @callee() {
    entry:
      ret void
    }
    define void @main() {
    entry:
      call void @callee()
      ret void
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Callee = Module->getFunction("callee");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Callee, nullptr);

  auto Result = runKLimitedReachability<0>(Main);
  auto *CalleeEntry = &Callee->getEntryBlock().front();
  ASSERT_NE(Result.tryIN(CalleeEntry, {}), nullptr);
  EXPECT_TRUE(*Result.tryIN(CalleeEntry, {}));
  EXPECT_EQ(Result.contextsForInstruction(CalleeEntry).size(), 1u);
}

TEST_F(APATest, RecursiveCallStringsStabilizeAtKLimit) {
  const char *Source = R"(
    define void @rec() {
    entry:
      call void @rec()
      ret void
    }
    define void @main() {
    entry:
      call void @rec()
      ret void
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Rec = Module->getFunction("rec");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Rec, nullptr);
  auto *MainCall = firstCall(Main);
  auto *RecCall = firstCall(Rec);
  ASSERT_NE(MainCall, nullptr);
  ASSERT_NE(RecCall, nullptr);

  auto Result = runKLimitedReachability<2>(Main);
  auto *RecEntry = &Rec->getEntryBlock().front();
  EXPECT_NE(Result.tryIN(RecEntry, {MainCall}), nullptr);
  EXPECT_NE(Result.tryIN(RecEntry, {MainCall, RecCall}), nullptr);
  EXPECT_NE(Result.tryIN(RecEntry, {RecCall, RecCall}), nullptr);
  EXPECT_EQ(Result.tryIN(RecEntry, {RecCall}), nullptr);
  EXPECT_EQ(Result.contextsForInstruction(RecEntry).size(), 3u);
}

TEST_F(APATest, ForwardSummaryReachabilityMatchesDirectCallWorklist) {
  const char *Source = R"(
    define i32 @id(i32 %x) {
    entry:
      %sum = add i32 %x, 0
      ret i32 %sum
    }

    define i32 @dead() {
    entry:
      %unused = add i32 7, 8
      ret i32 %unused
    }

    define i32 @main() {
    entry:
      %call = call i32 @id(i32 3)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *Id = Module->getFunction("id");
  auto *Dead = Module->getFunction("dead");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Id, nullptr);
  ASSERT_NE(Dead, nullptr);

  auto Worklist = elimination::runInterElimReachability(Main);
  auto Summary = elimination::runInterSummaryElimReachability(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_TRUE(Summary.hasSummarySolveDiagnostics());
  EXPECT_GT(Summary.summarySolveDiagnostics().equation_node_count, 0u);
  EXPECT_GT(Summary.summarySolveDiagnostics().equation_edge_count, 0u);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *CalleeEntry = &*Id->getEntryBlock().begin();
  auto *CalleeRet = findFirst<llvm::ReturnInst>(Id);
  auto *DeadInst = findInstructionByName(Dead, "unused");
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(CalleeEntry, nullptr);
  ASSERT_NE(CalleeRet, nullptr);
  ASSERT_NE(DeadInst, nullptr);

  EXPECT_EQ(Worklist.tryIN(Call, {}) != nullptr,
            Summary.tryIN(Call, {}) != nullptr);
  EXPECT_EQ(Worklist.tryIN(MainRet, {}) != nullptr,
            Summary.tryIN(MainRet, {}) != nullptr);
  EXPECT_EQ(Worklist.tryIN(CalleeEntry, {Call}) != nullptr,
            Summary.tryIN(CalleeEntry, {Call}) != nullptr);
  EXPECT_EQ(Worklist.tryIN(CalleeRet, {Call}) != nullptr,
            Summary.tryIN(CalleeRet, {Call}) != nullptr);
  EXPECT_EQ(Summary.tryIN(DeadInst, {}), nullptr);
}
TEST_F(APATest, ForwardSummaryReachabilityHandlesRecursiveCallSCC) {
  const char *Source = R"(
    define i32 @rec(i32 %x) {
    entry:
      %iszero = icmp eq i32 %x, 0
      br i1 %iszero, label %base, label %step
    step:
      %next = sub i32 %x, 1
      %again = call i32 @rec(i32 %next)
      ret i32 %again
    base:
      ret i32 %x
    }

    define i32 @main() {
    entry:
      %call = call i32 @rec(i32 2)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *Rec = Module->getFunction("rec");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Rec, nullptr);

  auto Summary = elimination::runInterSummaryElimReachability(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_TRUE(Summary.hasSummarySolveDiagnostics());
  EXPECT_GT(Summary.summarySolveDiagnostics().cyclic_scc_count, 0u);

  auto *MainCall = findFirst<llvm::CallInst>(Main);
  auto *RecCall = findFirst<llvm::CallInst>(Rec);
  auto *RecEntry = &*Rec->getEntryBlock().begin();
  ASSERT_NE(MainCall, nullptr);
  ASSERT_NE(RecCall, nullptr);
  ASSERT_NE(RecEntry, nullptr);

  EXPECT_NE(Summary.tryIN(RecEntry, {MainCall}), nullptr);
  EXPECT_NE(Summary.tryIN(RecEntry, {MainCall, RecCall}), nullptr);
}
TEST_F(APATest, InterproceduralConstantPropagationReturnThroughIdentity) {
  const char *Source = R"(
    define i32 @id(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @dead() {
    entry:
      %unused = add i32 9, 9
      ret i32 %unused
    }

    define i32 @main() {
    entry:
      %seed = add i32 1, 2
      %call = call i32 @id(i32 %seed)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *Id = Module->getFunction("id");
  auto *Dead = Module->getFunction("dead");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Id, nullptr);
  ASSERT_NE(Dead, nullptr);

  auto Result = elimination::runInterElimConstantPropagation(Main);
  ASSERT_TRUE(Result.hasSolveMetadata());
  EXPECT_EQ(Result.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *DeadInst = findInstructionByName(Dead, "unused");
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(DeadInst, nullptr);
  auto *CallerFacts = Result.tryIN(MainRet, {});
  ASSERT_NE(CallerFacts, nullptr);
  auto It = CallerFacts->find(Call);
  ASSERT_NE(It, CallerFacts->end());
  if (It->second.isConstant()) {
    auto *CI = llvm::dyn_cast<llvm::ConstantInt>(It->second.getConstant());
    ASSERT_NE(CI, nullptr);
    EXPECT_EQ(CI->getSExtValue(), 3);
  }

  auto *CalleeFacts = Result.tryIN(&*Id->getEntryBlock().begin(), {Call});
  ASSERT_NE(CalleeFacts, nullptr);
  auto FormalIt = CalleeFacts->find(&*Id->arg_begin());
  ASSERT_NE(FormalIt, CalleeFacts->end());
  if (FormalIt->second.isConstant()) {
    auto *FormalCI =
        llvm::dyn_cast<llvm::ConstantInt>(FormalIt->second.getConstant());
    ASSERT_NE(FormalCI, nullptr);
    EXPECT_EQ(FormalCI->getSExtValue(), 3);
  }

  EXPECT_FALSE(It->second.isUnknown());
  EXPECT_FALSE(FormalIt->second.isUnknown());

  EXPECT_EQ(Result.tryIN(DeadInst, {}), nullptr);
}
TEST_F(APATest, ForwardSummaryConstantPropagationMatchesScalarReturnWorklist) {
  const char *Source = R"(
    define i32 @id(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @main() {
    entry:
      %seed = add i32 1, 2
      %call = call i32 @id(i32 %seed)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *Id = Module->getFunction("id");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Id, nullptr);

  auto Worklist = elimination::runInterElimConstantPropagation(Main);
  auto Summary = elimination::runInterSummaryElimConstantPropagation(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *CalleeEntry = &*Id->getEntryBlock().begin();
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(CalleeEntry, nullptr);

  auto *WorklistRetFacts = Worklist.tryIN(MainRet, {});
  auto *SummaryRetFacts = Summary.tryIN(MainRet, {});
  ASSERT_NE(WorklistRetFacts, nullptr);
  ASSERT_NE(SummaryRetFacts, nullptr);
  auto WorklistCallIt = WorklistRetFacts->find(Call);
  auto SummaryCallIt = SummaryRetFacts->find(Call);
  ASSERT_NE(WorklistCallIt, WorklistRetFacts->end());
  ASSERT_NE(SummaryCallIt, SummaryRetFacts->end());
  EXPECT_EQ(WorklistCallIt->second.isConstant(),
            SummaryCallIt->second.isConstant());
  if (SummaryCallIt->second.isConstant()) {
    auto *CI =
        llvm::dyn_cast<llvm::ConstantInt>(SummaryCallIt->second.getConstant());
    ASSERT_NE(CI, nullptr);
    EXPECT_EQ(CI->getSExtValue(), 3);
  }

  auto *WorklistCalleeFacts = Worklist.tryIN(CalleeEntry, {Call});
  auto *SummaryCalleeFacts = Summary.tryIN(CalleeEntry, {Call});
  ASSERT_NE(WorklistCalleeFacts, nullptr);
  ASSERT_NE(SummaryCalleeFacts, nullptr);
  EXPECT_EQ(WorklistCalleeFacts->count(&*Id->arg_begin()),
            SummaryCalleeFacts->count(&*Id->arg_begin()));
}
TEST_F(APATest, ForwardSummaryConstantPropagationMatchesNestedCallWorklist) {
  const char *Source = R"(
    define i32 @id(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @wrap(i32 %y) {
    entry:
      %inner = call i32 @id(i32 %y)
      ret i32 %inner
    }

    define i32 @main() {
    entry:
      %seed = add i32 4, 5
      %call = call i32 @wrap(i32 %seed)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  ASSERT_NE(Main, nullptr);

  auto Worklist = elimination::runInterElimConstantPropagation(Main);
  auto Summary = elimination::runInterSummaryElimConstantPropagation(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);

  auto *MainCall = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  ASSERT_NE(MainCall, nullptr);
  ASSERT_NE(MainRet, nullptr);

  auto *WorklistFacts = Worklist.tryIN(MainRet, {});
  auto *SummaryFacts = Summary.tryIN(MainRet, {});
  ASSERT_NE(WorklistFacts, nullptr);
  ASSERT_NE(SummaryFacts, nullptr);

  auto WorklistIt = WorklistFacts->find(MainCall);
  auto SummaryIt = SummaryFacts->find(MainCall);
  ASSERT_NE(WorklistIt, WorklistFacts->end());
  ASSERT_NE(SummaryIt, SummaryFacts->end());
  EXPECT_EQ(WorklistIt->second.isConstant(), SummaryIt->second.isConstant());
  if (SummaryIt->second.isConstant()) {
    auto *CI =
        llvm::dyn_cast<llvm::ConstantInt>(SummaryIt->second.getConstant());
    ASSERT_NE(CI, nullptr);
    EXPECT_EQ(CI->getSExtValue(), 9);
  }
}
TEST_F(APATest, InterproceduralConstantPropagationThroughPointerArgument) {
  const char *Source = R"(
    define void @set42(i32* %p) {
    entry:
      store i32 42, i32* %p
      ret void
    }

    define i32 @main() {
    entry:
      %slot = alloca i32
      store i32 7, i32* %slot
      call void @set42(i32* %slot)
      %loaded = load i32, i32* %slot
      ret i32 %loaded
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  ASSERT_NE(Main, nullptr);

  auto Result = elimination::runInterElimConstantPropagation(Main);
  ASSERT_TRUE(Result.hasSolveMetadata());
  EXPECT_EQ(Result.solveStatus(), elimination::SolveStatus::Ok);

  auto *Slot = findInstructionByName(Main, "slot");
  auto *Load = findInstructionByName(Main, "loaded");
  auto *Ret = findFirst<llvm::ReturnInst>(Main);
  ASSERT_NE(Slot, nullptr);
  ASSERT_NE(Load, nullptr);
  ASSERT_NE(Ret, nullptr);

  auto *Facts = Result.tryIN(Ret, {});
  ASSERT_NE(Facts, nullptr);
  auto SlotIt = Facts->find(Slot);
  ASSERT_NE(SlotIt, Facts->end());
  EXPECT_FALSE(SlotIt->second.isUnknown());

  auto LoadIt = Facts->find(Load);
  ASSERT_NE(LoadIt, Facts->end());
  EXPECT_FALSE(LoadIt->second.isUnknown());
}
TEST_F(APATest,
       ForwardSummaryConstantPropagationMatchesPointerArgumentWorklist) {
  const char *Source = R"(
    define void @set42(i32* %p) {
    entry:
      store i32 42, i32* %p
      ret void
    }

    define i32 @main() {
    entry:
      %slot = alloca i32
      store i32 7, i32* %slot
      call void @set42(i32* %slot)
      %loaded = load i32, i32* %slot
      ret i32 %loaded
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  ASSERT_NE(Main, nullptr);

  auto Worklist = elimination::runInterElimConstantPropagation(Main);
  auto Summary = elimination::runInterSummaryElimConstantPropagation(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);

  auto *Slot = findInstructionByName(Main, "slot");
  auto *Load = findInstructionByName(Main, "loaded");
  auto *Ret = findFirst<llvm::ReturnInst>(Main);
  ASSERT_NE(Slot, nullptr);
  ASSERT_NE(Load, nullptr);
  ASSERT_NE(Ret, nullptr);

  auto *WorklistFacts = Worklist.tryIN(Ret, {});
  auto *SummaryFacts = Summary.tryIN(Ret, {});
  ASSERT_NE(WorklistFacts, nullptr);
  ASSERT_NE(SummaryFacts, nullptr);
  EXPECT_EQ(WorklistFacts->count(Slot), SummaryFacts->count(Slot));
  EXPECT_EQ(WorklistFacts->count(Load), SummaryFacts->count(Load));
  if (auto It = SummaryFacts->find(Load); It != SummaryFacts->end()) {
    EXPECT_FALSE(It->second.isUnknown());
  }
}
TEST_F(APATest, InterproceduralReachingDefinitionsAcrossCall) {
  const char *Source = R"(
    define i32 @id(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @main() {
    entry:
      %seed = add i32 1, 2
      %call = call i32 @id(i32 %seed)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *Id = Module->getFunction("id");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Id, nullptr);

  auto Result = elimination::runInterElimReachingDefinitions(Main);
  ASSERT_TRUE(Result.hasSolveMetadata());
  EXPECT_EQ(Result.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *CalleeEntry = &*Id->getEntryBlock().begin();
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(CalleeEntry, nullptr);

  auto *CalleeFacts = Result.tryIN(CalleeEntry, {Call});
  ASSERT_NE(CalleeFacts, nullptr);
  EXPECT_NE(CalleeFacts->find(&*Id->arg_begin()), CalleeFacts->end());

  auto *RetFacts = Result.tryIN(MainRet, {});
  ASSERT_NE(RetFacts, nullptr);
  EXPECT_NE(RetFacts->find(Call), RetFacts->end());
}
TEST_F(APATest, ForwardSummaryReachingDefinitionsMatchesWorklist) {
  const char *Source = R"(
    define i32 @id(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @main() {
    entry:
      %seed = add i32 1, 2
      %call = call i32 @id(i32 %seed)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *Id = Module->getFunction("id");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Id, nullptr);

  auto Worklist = elimination::runInterElimReachingDefinitions(Main);
  auto Summary = elimination::runInterSummaryElimReachingDefinitions(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *CalleeEntry = &*Id->getEntryBlock().begin();
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(CalleeEntry, nullptr);

  auto *WorklistCalleeFacts = Worklist.tryIN(CalleeEntry, {Call});
  auto *SummaryCalleeFacts = Summary.tryIN(CalleeEntry, {Call});
  ASSERT_NE(WorklistCalleeFacts, nullptr);
  ASSERT_NE(SummaryCalleeFacts, nullptr);
  EXPECT_EQ(WorklistCalleeFacts->count(&*Id->arg_begin()),
            SummaryCalleeFacts->count(&*Id->arg_begin()));

  auto *WorklistRetFacts = Worklist.tryIN(MainRet, {});
  auto *SummaryRetFacts = Summary.tryIN(MainRet, {});
  ASSERT_NE(WorklistRetFacts, nullptr);
  ASSERT_NE(SummaryRetFacts, nullptr);
  EXPECT_EQ(WorklistRetFacts->count(Call), SummaryRetFacts->count(Call));
}
TEST_F(APATest, InterproceduralUninitializedVariablesAcrossCall) {
  const char *Source = R"(
    define i32 @loadit(i32* %p) {
    entry:
      %v = load i32, i32* %p
      ret i32 %v
    }

    define i32 @main() {
    entry:
      %slot = alloca i32
      %call = call i32 @loadit(i32* %slot)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *LoadIt = Module->getFunction("loadit");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(LoadIt, nullptr);

  auto Result = elimination::runInterElimUninitializedVariables(Main);
  ASSERT_TRUE(Result.hasSolveMetadata());
  EXPECT_EQ(Result.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *CalleeEntry = &*LoadIt->getEntryBlock().begin();
  auto *Load = findInstructionByName(LoadIt, "v");
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(CalleeEntry, nullptr);
  ASSERT_NE(Load, nullptr);

  auto *CalleeFacts = Result.tryIN(CalleeEntry, {Call});
  ASSERT_NE(CalleeFacts, nullptr);
  EXPECT_NE(CalleeFacts->find(&*LoadIt->arg_begin()), CalleeFacts->end());

  auto *LoadFacts = Result.tryOUT(Load, {Call});
  ASSERT_NE(LoadFacts, nullptr);
  EXPECT_NE(LoadFacts->find(Load), LoadFacts->end());
}

TEST_F(APATest, BottomValuedCallerStillDiscoversCalleeContext) {
  const char *Source = R"(
    define void @maker() {
    entry:
      %local = alloca i32
      ret void
    }
    define void @main() {
    entry:
      call void @maker()
      ret void
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Maker = Module->getFunction("maker");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Maker, nullptr);
  auto *Call = firstCall(Main);
  auto *Alloca = findFirst<llvm::AllocaInst>(Maker);
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(Alloca, nullptr);

  auto Result = elimination::runInterElimUninitializedVariables(Main);
  auto *Facts = Result.tryOUT(Alloca, {Call});
  ASSERT_NE(Facts, nullptr);
  EXPECT_NE(Facts->find(Alloca), Facts->end());
}

TEST_F(APATest, ForwardSummaryUninitializedVariablesMatchesWorklist) {
  const char *Source = R"(
    define i32 @loadit(i32* %p) {
    entry:
      %v = load i32, i32* %p
      ret i32 %v
    }

    define i32 @main() {
    entry:
      %slot = alloca i32
      %call = call i32 @loadit(i32* %slot)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  auto *LoadIt = Module->getFunction("loadit");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(LoadIt, nullptr);

  auto Worklist = elimination::runInterElimUninitializedVariables(Main);
  auto Summary = elimination::runInterSummaryElimUninitializedVariables(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *CalleeEntry = &*LoadIt->getEntryBlock().begin();
  auto *Load = findInstructionByName(LoadIt, "v");
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(CalleeEntry, nullptr);
  ASSERT_NE(Load, nullptr);

  auto *WorklistCalleeFacts = Worklist.tryIN(CalleeEntry, {Call});
  auto *SummaryCalleeFacts = Summary.tryIN(CalleeEntry, {Call});
  ASSERT_NE(WorklistCalleeFacts, nullptr);
  ASSERT_NE(SummaryCalleeFacts, nullptr);
  EXPECT_EQ(WorklistCalleeFacts->count(&*LoadIt->arg_begin()),
            SummaryCalleeFacts->count(&*LoadIt->arg_begin()));

  auto *WorklistLoadFacts = Worklist.tryOUT(Load, {Call});
  auto *SummaryLoadFacts = Summary.tryOUT(Load, {Call});
  ASSERT_NE(WorklistLoadFacts, nullptr);
  ASSERT_NE(SummaryLoadFacts, nullptr);
  EXPECT_EQ(WorklistLoadFacts->count(Load), SummaryLoadFacts->count(Load));
}
TEST_F(APATest, ForwardSummaryLocksetMatchesWorklist) {
  const char *Source = R"(
    declare void @pthread_mutex_lock(i8*)

    define void @main() {
    entry:
      %slot = alloca i8
      call void @pthread_mutex_lock(i8* %slot)
      ret void
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  ASSERT_NE(Main, nullptr);

  auto Worklist = elimination::runInterElimLockset(Main);
  auto Summary = elimination::runInterSummaryElimLockset(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);

  auto *Call = findFirst<llvm::CallInst>(Main);
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *Slot = findInstructionByName(Main, "slot");
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(Slot, nullptr);

  auto *WorklistRetFacts = Worklist.tryIN(MainRet, {});
  auto *SummaryRetFacts = Summary.tryIN(MainRet, {});
  ASSERT_NE(WorklistRetFacts, nullptr);
  ASSERT_NE(SummaryRetFacts, nullptr);
  EXPECT_EQ(WorklistRetFacts->count(Slot), SummaryRetFacts->count(Slot));
}
TEST_F(APATest, ForwardSummaryLocksetWrapperPropagatesCalleeReturn) {
  const char *Source = R"(
    declare void @pthread_mutex_lock(i8*)

    define void @take(i8* %m) {
    entry:
      call void @pthread_mutex_lock(i8* %m)
      ret void
    }

    define void @main() {
    entry:
      %slot = alloca i8
      call void @take(i8* %slot)
      ret void
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *Main = Module->getFunction("main");
  ASSERT_NE(Main, nullptr);

  auto Summary = elimination::runInterSummaryElimLockset(Main);
  ASSERT_TRUE(Summary.hasSolveMetadata());
  EXPECT_EQ(Summary.solveStatus(), elimination::SolveStatus::Ok);

  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *Slot = findInstructionByName(Main, "slot");
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(Slot, nullptr);

  auto *SummaryRetFacts = Summary.tryIN(MainRet, {});
  ASSERT_NE(SummaryRetFacts, nullptr);
  EXPECT_NE(SummaryRetFacts->find(Slot), SummaryRetFacts->end());
}
