#include "EliminationTestSupport.h"
#include "Dataflow/APA/Tooling/APADiagnostics.h"
#include "Dataflow/APA/Tooling/APADriver.h"

#include <stdexcept>
#include <string>

#include "llvm/Support/raw_ostream.h"

TEST_F(APATest, InterDeltaOptionsAreOffByDefaultAndDriverControlled) {
  elimination::tooling::APADriverOptions DriverOptions;
  const auto Defaults = elimination::tooling::buildElimOpts(DriverOptions);
  EXPECT_FALSE(Defaults.InterCallsiteDeltaSchedule);
  EXPECT_FALSE(Defaults.InterExitDeltaWake);
  EXPECT_FALSE(Defaults.InterCallEdgeCache);

  DriverOptions.InterCallsiteDeltaSchedule = true;
  DriverOptions.InterExitDeltaWake = true;
  DriverOptions.InterCallEdgeCache = true;
  const auto Enabled = elimination::tooling::buildElimOpts(DriverOptions);
  EXPECT_TRUE(Enabled.InterCallsiteDeltaSchedule);
  EXPECT_TRUE(Enabled.InterExitDeltaWake);
  EXPECT_TRUE(Enabled.InterCallEdgeCache);
}

TEST_F(APATest, InterExitDeltaWakeRequiresCallsiteDeltaSchedule) {
  elimination::tooling::APADriverOptions DriverOptions;
  DriverOptions.InterExitDeltaWake = true;
  EXPECT_THROW(elimination::tooling::validateDriverOptions(DriverOptions),
               std::invalid_argument);

  DriverOptions.InterCallsiteDeltaSchedule = true;
  EXPECT_NO_THROW(
      elimination::tooling::validateDriverOptions(DriverOptions));
}

TEST_F(APATest, InterCallEdgeCacheRequiresCallsiteDeltaSchedule) {
  elimination::tooling::APADriverOptions DriverOptions;
  DriverOptions.InterCallEdgeCache = true;
  EXPECT_THROW(elimination::tooling::validateDriverOptions(DriverOptions),
               std::invalid_argument);

  DriverOptions.InterCallsiteDeltaSchedule = true;
  EXPECT_NO_THROW(
      elimination::tooling::validateDriverOptions(DriverOptions));
}

TEST_F(APATest, InterCallsiteDeltaSchedulePreservesContextFacts) {
  const char *Source = R"(
    define i32 @helper(i32 %value, i1 %again) {
    entry:
      br label %loop
    loop:
      %index = phi i32 [ 0, %entry ], [ %next, %loop ]
      %next = add i32 %index, 1
      br i1 %again, label %loop, label %exit
    exit:
      %result = add i32 %value, 1
      ret i32 %result
    }
    define i32 @main(i1 %condition) {
    entry:
      br i1 %condition, label %left, label %right
    left:
      %left.result = call i32 @helper(i32 1, i1 true)
      br label %exit
    right:
      %right.result = call i32 @helper(i32 2, i1 false)
      br label %exit
    exit:
      %result = phi i32 [ %left.result, %left ], [ %right.result, %right ]
      ret i32 %result
    }
  )";
  auto M = lotus::unittest::parseModule(Context, Source,
                                        "APACallsiteDeltaSchedule");
  ASSERT_NE(M, nullptr);
  auto *Entry = M->getFunction("main");
  ASSERT_NE(Entry, nullptr);

  elimination::EliminationOptions BaseOptions;
  BaseOptions.Ordering = elimination::OrderingPolicy::Hybrid;
  auto DeltaOptions = BaseOptions;
  DeltaOptions.InterCallsiteDeltaSchedule = true;
  auto ExitDeltaOptions = DeltaOptions;
  ExitDeltaOptions.InterExitDeltaWake = true;
  auto EdgeCacheOptions = ExitDeltaOptions;
  EdgeCacheOptions.InterCallEdgeCache = true;

  const auto Base = elimination::runInterElimConstantPropagation(
      Entry, nullptr, nullptr, nullptr, nullptr, nullptr, BaseOptions);
  const auto Delta = elimination::runInterElimConstantPropagation(
      Entry, nullptr, nullptr, nullptr, nullptr, nullptr, DeltaOptions);
  const auto ExitDelta = elimination::runInterElimConstantPropagation(
      Entry, nullptr, nullptr, nullptr, nullptr, nullptr, ExitDeltaOptions);
  const auto EdgeCache = elimination::runInterElimConstantPropagation(
      Entry, nullptr, nullptr, nullptr, nullptr, nullptr, EdgeCacheOptions);
  ASSERT_EQ(Base.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_EQ(Delta.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_EQ(ExitDelta.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_EQ(EdgeCache.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_TRUE(Delta.hasContextSolveDiagnostics());
  const auto &Diagnostics = Delta.contextSolveDiagnostics();
  EXPECT_GT(Diagnostics.procedure_boundary_checks, 0u);
  EXPECT_GT(Diagnostics.procedure_schedule_callsite_checks, 0u);
  EXPECT_GT(Diagnostics.procedure_schedule_callsite_skips, 0u);
  ASSERT_TRUE(ExitDelta.hasContextSolveDiagnostics());
  EXPECT_GT(ExitDelta.contextSolveDiagnostics().procedure_schedule_caller_checks,
            0u);
  ASSERT_TRUE(EdgeCache.hasContextSolveDiagnostics());
  const auto &EdgeDiagnostics = EdgeCache.contextSolveDiagnostics();
  EXPECT_GT(EdgeDiagnostics.procedure_call_edge_cache_evaluations, 0u);

  std::string Metadata;
  llvm::raw_string_ostream MetadataStream(Metadata);
  bool HadSolveError = false;
  elimination::tooling::printSolveMetadata(MetadataStream, EdgeCache,
                                           HadSolveError);
  MetadataStream.flush();
  EXPECT_FALSE(HadSolveError);
  EXPECT_NE(Metadata.find("  [context-scheduling] boundary_checks="),
            std::string::npos);
  EXPECT_NE(Metadata.find("callsite_checks="), std::string::npos);
  EXPECT_NE(Metadata.find("caller_checks="), std::string::npos);
  EXPECT_NE(Metadata.find("[context-edge-cache]"), std::string::npos);
  EXPECT_NE(Metadata.find("unchanged_boundary_skips="), std::string::npos);

  elimination::ConstantPropagationDomain Domain;
  for (auto &Function : *M) {
    for (auto &Block : Function) {
      for (auto &Instruction : Block) {
        const auto BaseKeys = Base.contextsForInstruction(&Instruction);
        const auto DeltaKeys = Delta.contextsForInstruction(&Instruction);
        const auto ExitDeltaKeys =
            ExitDelta.contextsForInstruction(&Instruction);
        const auto EdgeCacheKeys =
            EdgeCache.contextsForInstruction(&Instruction);
        ASSERT_EQ(BaseKeys.size(), DeltaKeys.size())
            << Instruction.getOpcodeName();
        ASSERT_EQ(BaseKeys.size(), ExitDeltaKeys.size())
            << Instruction.getOpcodeName();
        ASSERT_EQ(BaseKeys.size(), EdgeCacheKeys.size())
            << Instruction.getOpcodeName();
        for (const auto &Key : BaseKeys) {
          const auto *BaseFact = Base.tryIN(Key);
          const auto *DeltaFact = Delta.tryIN(Key);
          ASSERT_NE(BaseFact, nullptr);
          ASSERT_NE(DeltaFact, nullptr);
          EXPECT_TRUE(Domain.equal(*BaseFact, *DeltaFact))
              << "IN " << Instruction.getOpcodeName();
          const auto *BaseOut = Base.tryOUT(Key);
          const auto *DeltaOut = Delta.tryOUT(Key);
          ASSERT_NE(BaseOut, nullptr);
          ASSERT_NE(DeltaOut, nullptr);
          EXPECT_TRUE(Domain.equal(*BaseOut, *DeltaOut))
              << "OUT " << Instruction.getOpcodeName();
          const auto *ExitDeltaIn = ExitDelta.tryIN(Key);
          const auto *ExitDeltaOut = ExitDelta.tryOUT(Key);
          const auto *EdgeCacheIn = EdgeCache.tryIN(Key);
          const auto *EdgeCacheOut = EdgeCache.tryOUT(Key);
          ASSERT_NE(ExitDeltaIn, nullptr);
          ASSERT_NE(ExitDeltaOut, nullptr);
          ASSERT_NE(EdgeCacheIn, nullptr);
          ASSERT_NE(EdgeCacheOut, nullptr);
          EXPECT_TRUE(Domain.equal(*BaseFact, *ExitDeltaIn))
              << "IN " << Instruction.getOpcodeName();
          EXPECT_TRUE(Domain.equal(*BaseOut, *ExitDeltaOut))
              << "OUT " << Instruction.getOpcodeName();
          EXPECT_TRUE(Domain.equal(*BaseFact, *EdgeCacheIn))
              << "edge-cache IN " << Instruction.getOpcodeName();
          EXPECT_TRUE(Domain.equal(*BaseOut, *EdgeCacheOut))
              << "edge-cache OUT " << Instruction.getOpcodeName();
        }
      }
    }
  }
}

TEST_F(APATest, ContextSummariesAreBuiltOnceAfterCalleeFactsChange) {
  const char *Source = R"(
    define i32 @helper() {
    entry:
      ret i32 42
    }
    define i32 @main() {
    entry:
      %r = call i32 @helper()
      ret i32 %r
    }
  )";
  auto M = lotus::unittest::parseModule(Context, Source, "APAContextCache");
  ASSERT_NE(M, nullptr);
  auto *Entry = M->getFunction("main");
  elimination::EliminationOptions Options;
  Options.Ordering = elimination::OrderingPolicy::Hybrid;
  Options.Order.RecordTrace = true;
  const auto R = elimination::runInterElimConstantPropagation(
      Entry, nullptr, nullptr, nullptr, nullptr, nullptr, Options);
  ASSERT_EQ(R.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_TRUE(R.hasContextSolveDiagnostics());
  const auto &D = R.contextSolveDiagnostics();
  EXPECT_EQ(D.procedure_summary_builds, D.procedure_context_count);
  EXPECT_EQ(D.procedure_summary_builds, 2u);
  EXPECT_GT(D.procedure_summary_reuses, 0u);
  EXPECT_EQ(R.procedureContextDiagnostics().size(), 2u);
  for (const auto &Pair : R.procedureContextDiagnostics()) {
    EXPECT_EQ(Pair.Diagnostics.procedure_summary_builds, 1u);
    EXPECT_EQ(Pair.Diagnostics.ordering.trace.size(), Pair.Nodes.size());
  }
  auto *Return = findFirst<llvm::ReturnInst>(Entry);
  ASSERT_NE(Return, nullptr);
  bool Checked = false;
  for (const auto &Key : R.contextsForInstruction(Return)) {
    const auto *Fact = R.tryIN(Key);
    ASSERT_NE(Fact, nullptr);
    auto Value = Fact->find(Return->getReturnValue());
    ASSERT_NE(Value, Fact->end());
    const auto *Constant = Value->second.asConstantInteger();
    ASSERT_NE(Constant, nullptr);
    EXPECT_EQ(Constant->getSExtValue(), 42);
    Checked = true;
  }
  EXPECT_TRUE(Checked);
}

TEST_F(APATest, OnlinePoliciesPreserveInterproceduralLoopFactsAndDiagnostics) {
  const char *Source = R"(
    define void @helper(i1 %again) {
    entry:
      br label %loop
    loop:
      br i1 %again, label %loop, label %exit
    exit:
      ret void
    }
    define i32 @main(i1 %again) {
    entry:
      call void @helper(i1 %again)
      ret i32 0
    }
  )";
  auto M = lotus::unittest::parseModule(Context, Source, "APAOnlineOrder");
  ASSERT_TRUE(M != nullptr);
  auto *Entry = M->getFunction("main");
  const auto Baseline = elimination::runInterSummaryElimReachability(Entry);
  for (auto Policy : {elimination::OrderingPolicy::Structural,
                      elimination::OrderingPolicy::ExpressionAware,
                      elimination::OrderingPolicy::StarRisk,
                      elimination::OrderingPolicy::Hybrid}) {
    elimination::PathSummaryEquationOptions Opts;
    Opts.Ordering = Policy;
    Opts.Order.RecordTrace = true;
    const auto R =
        elimination::runInterSummaryElimReachability(Entry, nullptr, Opts);
    ASSERT_EQ(R.solveStatus(), elimination::SolveStatus::Ok);
    for (const auto &Point : Baseline.getINMap()) {
      ASSERT_NE(R.tryIN(Point.first), nullptr);
      EXPECT_EQ(*R.tryIN(Point.first), Point.second);
    }
    ASSERT_TRUE(R.hasSummarySolveDiagnostics());
    EXPECT_GT(R.summarySolveDiagnostics().ordering.selected_nodes, 0u);
    EXPECT_GT(R.summarySolveDiagnostics().semantic_star_time_ns, 0u);
    EXPECT_GT(R.summarySolveDiagnostics().star_iterations_total, 0u);
  }
}

TEST_F(APATest, LLVMReachabilitySkipsUnreachableBlock) {
  const char *Source = R"(
    define i32 @test(i1 %cond) {
    entry:
      br i1 %cond, label %then, label %else
    then:
      %live = add i32 1, 2
      br label %exit
    else:
      br label %exit
    dead:
      %deadv = add i32 40, 2
      br label %exit
    exit:
      %phi = phi i32 [ %live, %then ], [ 0, %else ]
      ret i32 %phi
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *F = Module->getFunction("test");
  ASSERT_NE(F, nullptr);

  auto Result = elimination::runIntraElimReachability(F);
  ASSERT_TRUE(Result.hasSolveMetadata());
  EXPECT_EQ(Result.solveStatus(), elimination::SolveStatus::Ok);

  auto *Live = findInstructionByName(F, "live");
  auto *Dead = findInstructionByName(F, "deadv");
  auto *Ret = findFirst<llvm::ReturnInst>(F);
  ASSERT_NE(Live, nullptr);
  ASSERT_NE(Dead, nullptr);
  ASSERT_NE(Ret, nullptr);

  ASSERT_NE(Result.tryIN(Live), nullptr);
  EXPECT_TRUE(*Result.tryIN(Live));
  ASSERT_NE(Result.tryIN(Ret), nullptr);
  EXPECT_TRUE(*Result.tryIN(Ret));
  EXPECT_EQ(Result.tryIN(Dead), nullptr);
}
TEST_F(APATest, LLVMConstantPropagationTracksFoldedValuesAtReturn) {
  const char *Source = R"(
    define i32 @test() {
    entry:
      %sum = add i32 1, 2
      %scaled = mul i32 %sum, 4
      ret i32 %scaled
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);

  auto *F = Module->getFunction("test");
  ASSERT_NE(F, nullptr);

  auto Result = elimination::runIntraElimConstantPropagation(F);
  ASSERT_TRUE(Result.hasSolveMetadata());
  EXPECT_EQ(Result.solveStatus(), elimination::SolveStatus::Ok);

  auto *Scaled = findInstructionByName(F, "scaled");
  auto *Ret = findFirst<llvm::ReturnInst>(F);
  ASSERT_NE(Scaled, nullptr);
  ASSERT_NE(Ret, nullptr);

  auto *Facts = Result.tryIN(Ret);
  ASSERT_NE(Facts, nullptr);

  auto ScaledIt = Facts->find(Scaled);
  ASSERT_NE(ScaledIt, Facts->end());
}

TEST_F(APATest, ADTDiamondPreservesAllBranches) {
  const char *Source = R"(
    define i32 @diamond(i32 %x, i1 %flag) {
    entry:
      %a = add i32 %x, 1
      br i1 %flag, label %left, label %right
    left:
      %b = add i32 %a, 2
      br label %join
    right:
      %c = add i32 %a, 4
      br label %join
    join:
      %r = phi i32 [ %b, %left ], [ %c, %right ]
      ret i32 %r
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *F = Module->getFunction("diamond");
  ASSERT_NE(F, nullptr);

  elimination::EliminationOptions StateOpts;
  StateOpts.Method = elimination::EliminationMethod::StateElimination;
  const auto StateReach = elimination::runIntraElimReachability(F, StateOpts);

  for (auto Method : {elimination::EliminationMethod::ADTSimple,
                      elimination::EliminationMethod::ADTDelayed}) {
    elimination::EliminationOptions Opts;
    Opts.Method = Method;
    const auto Reach = elimination::runIntraElimReachability(F, Opts);
    EXPECT_TRUE(Reach.solveDiagnostics().used_adt);
    for (auto &BB : *F) {
      for (auto &I : BB) {
        ASSERT_NE(StateReach.tryIN(&I), nullptr);
        ASSERT_NE(Reach.tryIN(&I), nullptr);
        EXPECT_EQ(*Reach.tryIN(&I), *StateReach.tryIN(&I));
        EXPECT_TRUE(*Reach.tryIN(&I));
      }
    }
  }
}
