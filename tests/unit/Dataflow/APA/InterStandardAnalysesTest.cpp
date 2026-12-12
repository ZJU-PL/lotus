#include "EliminationTestSupport.h"

using namespace elimination_test;

TEST_F(APATest, InterproceduralSignMapsArgumentsAndReturnValues) {
  const char *Source = R"(
    define i32 @negate(i32 %x) {
    entry:
      %neg = sub i32 0, %x
      ret i32 %neg
    }

    define i32 @main() {
    entry:
      %call = call i32 @negate(i32 7)
      %after = add i32 %call, 1
      ret i32 %after
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Negate = Module->getFunction("negate");
  auto *Call = findInstructionByName(Main, "call");
  auto *After = findInstructionByName(Main, "after");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Negate, nullptr);
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(After, nullptr);

  auto Check = [&](const auto &Result) {
    auto *CalleeEntry = &Negate->getEntryBlock().front();
    const auto *EntryFact = Result.tryIN(CalleeEntry, {Call});
    ASSERT_NE(EntryFact, nullptr);
    auto Formal = EntryFact->find(Negate->getArg(0));
    ASSERT_NE(Formal, EntryFact->end());
    EXPECT_EQ(Formal->second, elimination::SignValue::positive());

    const auto *AfterFact = Result.tryIN(After, {});
    ASSERT_NE(AfterFact, nullptr);
    auto Returned = AfterFact->find(Call);
    ASSERT_NE(Returned, AfterFact->end());
    EXPECT_EQ(Returned->second, elimination::SignValue::negative());
  };

  Check(elimination::runInterElimSign(Main));
  Check(elimination::runInterSummaryElimSign(Main));
}

TEST_F(APATest, InterproceduralNonNullMapsArgumentsAndReturnValues) {
  const char *Source = R"(
    define i8* @identity(i8* %p) {
    entry:
      ret i8* %p
    }

    define i32 @main() {
    entry:
      %storage = alloca i8
      %call = call i8* @identity(i8* %storage)
      %value = load i8, i8* %call
      %result = zext i8 %value to i32
      ret i32 %result
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Identity = Module->getFunction("identity");
  auto *Call = findInstructionByName(Main, "call");
  auto *Load = findInstructionByName(Main, "value");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Identity, nullptr);
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(Load, nullptr);

  auto Check = [&](const auto &Result) {
    auto *CalleeEntry = &Identity->getEntryBlock().front();
    const auto *EntryFact = Result.tryIN(CalleeEntry, {Call});
    ASSERT_NE(EntryFact, nullptr);
    EXPECT_NE(EntryFact->count(Identity->getArg(0)), 0u);

    const auto *LoadFact = Result.tryIN(Load, {});
    ASSERT_NE(LoadFact, nullptr);
    EXPECT_NE(LoadFact->count(Call), 0u);
  };

  Check(elimination::runInterElimNonNull(Main));
  Check(elimination::runInterSummaryElimNonNull(Main));
}

TEST_F(APATest, InterDeltaSchedulingPreservesRecursiveNonNullFacts) {
  const char *Source = R"(
    define i8* @walk(i8* %p, i32 %depth) {
    entry:
      %done = icmp eq i32 %depth, 0
      br i1 %done, label %exit, label %recurse
    recurse:
      %next = sub i32 %depth, 1
      %nested = call i8* @walk(i8* %p, i32 %next)
      br label %exit
    exit:
      %result = phi i8* [ %p, %entry ], [ %nested, %recurse ]
      ret i8* %result
    }

    define i8* @left(i8* %p) {
    entry:
      %result = call i8* @walk(i8* %p, i32 2)
      ret i8* %result
    }

    define i8* @right(i8* %p) {
    entry:
      %result = call i8* @walk(i8* %p, i32 1)
      ret i8* %result
    }

    define i32 @main(i1 %condition) {
    entry:
      %storage = alloca i8
      br i1 %condition, label %choose.left, label %choose.right
    choose.left:
      %from.left = call i8* @left(i8* %storage)
      br label %exit
    choose.right:
      %from.right = call i8* @right(i8* %storage)
      br label %exit
    exit:
      %result = phi i8* [ %from.left, %choose.left ], [ %from.right, %choose.right ]
      ret i32 0
    }
  )";

  auto Module = lotus::unittest::parseModule(
      Context, Source, "APAInterDeltaRecursiveNonNull");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  ASSERT_NE(Main, nullptr);

  elimination::EliminationOptions BaseOptions;
  BaseOptions.Ordering = elimination::OrderingPolicy::Hybrid;
  auto DeltaOptions = BaseOptions;
  DeltaOptions.InterCallsiteDeltaSchedule = true;
  auto ExitDeltaOptions = DeltaOptions;
  ExitDeltaOptions.InterExitDeltaWake = true;
  auto EdgeCacheOptions = DeltaOptions;
  EdgeCacheOptions.InterCallEdgeCache = true;

  const auto Base = elimination::runInterElimNonNull(
      Main, nullptr, nullptr, nullptr, BaseOptions);
  const auto Delta = elimination::runInterElimNonNull(
      Main, nullptr, nullptr, nullptr, DeltaOptions);
  const auto ExitDelta = elimination::runInterElimNonNull(
      Main, nullptr, nullptr, nullptr, ExitDeltaOptions);
  const auto EdgeCache = elimination::runInterElimNonNull(
      Main, nullptr, nullptr, nullptr, EdgeCacheOptions);
  ASSERT_EQ(Base.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_EQ(Delta.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_EQ(ExitDelta.solveStatus(), elimination::SolveStatus::Ok);
  ASSERT_EQ(EdgeCache.solveStatus(), elimination::SolveStatus::Ok);

  ASSERT_TRUE(Delta.hasContextSolveDiagnostics());
  const auto &Diagnostics = Delta.contextSolveDiagnostics();
  EXPECT_GT(Diagnostics.procedure_schedule_callsite_checks, 0u);
  EXPECT_GT(Diagnostics.procedure_schedule_callsite_skips, 0u);
  EXPECT_EQ(Diagnostics.procedure_call_edge_cache_evaluations, 0u);
  EXPECT_EQ(Diagnostics.procedure_call_edge_cache_reuses, 0u);
  EXPECT_EQ(Diagnostics.procedure_call_edge_cache_unchanged_skips, 0u);
  ASSERT_TRUE(ExitDelta.hasContextSolveDiagnostics());
  const auto &ExitDiagnostics = ExitDelta.contextSolveDiagnostics();
  EXPECT_GT(ExitDiagnostics.procedure_schedule_caller_skips, 0u);
  ASSERT_TRUE(EdgeCache.hasContextSolveDiagnostics());
  const auto &EdgeDiagnostics = EdgeCache.contextSolveDiagnostics();
  EXPECT_GT(EdgeDiagnostics.procedure_call_edge_cache_evaluations, 0u);
  EXPECT_GT(EdgeDiagnostics.procedure_call_edge_cache_reuses,
            EdgeDiagnostics.procedure_call_edge_cache_evaluations);
  EXPECT_EQ(EdgeDiagnostics.procedure_call_edge_cache_unchanged_skips, 0u);

  auto CheckResult = [&](const auto &Optimized, const char *Name) {
    const auto &BaseIN = Base.getINMap();
    const auto &OptimizedIN = Optimized.getINMap();
    ASSERT_EQ(BaseIN.size(), OptimizedIN.size()) << Name << " IN map size";
    for (const auto &Entry : BaseIN) {
      const auto It = OptimizedIN.find(Entry.first);
      ASSERT_NE(It, OptimizedIN.end())
          << Name << " missing IN for "
          << Entry.first.Inst->getOpcodeName();
      EXPECT_TRUE(Entry.second == It->second)
          << Name << " IN mismatch for "
          << Entry.first.Inst->getOpcodeName();
    }

    const auto &BaseOUT = Base.getOUTMap();
    const auto &OptimizedOUT = Optimized.getOUTMap();
    ASSERT_EQ(BaseOUT.size(), OptimizedOUT.size()) << Name << " OUT map size";
    for (const auto &Entry : BaseOUT) {
      const auto It = OptimizedOUT.find(Entry.first);
      ASSERT_NE(It, OptimizedOUT.end())
          << Name << " missing OUT for "
          << Entry.first.Inst->getOpcodeName();
      EXPECT_TRUE(Entry.second == It->second)
          << Name << " OUT mismatch for "
          << Entry.first.Inst->getOpcodeName();
    }
  };
  CheckResult(Delta, "callsite-delta");
  CheckResult(ExitDelta, "exit-delta");
  CheckResult(EdgeCache, "call-edge-cache");
}

TEST_F(APATest, InterproceduralAvailableExpressionsSurvivePureCalls) {
  const char *Source = R"(
    define void @callee() {
    entry:
      ret void
    }

    define i32 @main() {
    entry:
      %first = add i32 1, 2
      call void @callee()
      %second = add i32 1, 2
      ret i32 %second
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *First = findInstructionByName(Main, "first");
  auto *Second = findInstructionByName(Main, "second");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(First, nullptr);
  ASSERT_NE(Second, nullptr);
  const auto Key = elimination::makeExpressionKey(First);

  auto Check = [&](const auto &Result) {
    const auto *Fact = Result.tryIN(Second, {});
    ASSERT_NE(Fact, nullptr);
    EXPECT_NE(Fact->count(Key), 0u);
  };

  Check(elimination::runInterElimAvailableExpressions(Main));
  Check(elimination::runInterSummaryElimAvailableExpressions(Main));
}

TEST_F(APATest, InterproceduralAvailableExpressionsKillsLoadsModifiedByCallee) {
  const char *Source = R"(
    @global = global i32 0

    define void @store() {
    entry:
      store i32 1, i32* @global
      ret void
    }

    define i32 @main() {
    entry:
      %first = load i32, i32* @global
      call void @store()
      %second = load i32, i32* @global
      ret i32 %second
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *First = findInstructionByName(Main, "first");
  auto *Second = findInstructionByName(Main, "second");
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(First, nullptr);
  ASSERT_NE(Second, nullptr);
  const auto Key = elimination::makeExpressionKey(First);

  auto Check = [&](const auto &Result) {
    const auto *Fact = Result.tryIN(Second, {});
    ASSERT_NE(Fact, nullptr);
    EXPECT_EQ(Fact->count(Key), 0u);
  };

  Check(elimination::runInterElimAvailableExpressions(Main));
  Check(elimination::runInterSummaryElimAvailableExpressions(Main));
}

TEST_F(APATest, RuntimeInterContextKControlsDepthAndPrecision) {
  const char *Source = R"(
    define i32 @leaf(i32 %x) {
    entry:
      %res = add i32 %x, 10
      ret i32 %res
    }

    define i32 @wrap(i32 %x) {
    entry:
      %r = call i32 @leaf(i32 %x)
      ret i32 %r
    }

    define i32 @mid(i32 %x) {
    entry:
      %r = call i32 @wrap(i32 %x)
      ret i32 %r
    }

    define i32 @main() {
    entry:
      %a = call i32 @mid(i32 1)
      %b = call i32 @mid(i32 2)
      %sum = add i32 %a, %b
      ret i32 %sum
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APATest");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Leaf = Module->getFunction("leaf");
  auto *MainRet = findFirst<llvm::ReturnInst>(Main);
  auto *Sum = findInstructionByName(Main, "sum");
  auto *LeafRes = findInstructionByName(Leaf, "res");
  auto *LeafRet = findFirst<llvm::ReturnInst>(Leaf);
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Leaf, nullptr);
  ASSERT_NE(MainRet, nullptr);
  ASSERT_NE(Sum, nullptr);
  ASSERT_NE(LeafRes, nullptr);
  ASSERT_NE(LeafRet, nullptr);

  auto checkSum = [&](const auto &Res, std::size_t ExpectedLeafCtxs,
                    std::optional<int64_t> ExpectedConst) {
    EXPECT_EQ(Res.contextsForInstruction(LeafRet).size(), ExpectedLeafCtxs);
    const auto *Fact = Res.tryIN(MainRet, {});
    ASSERT_NE(Fact, nullptr);
    auto It = Fact->find(Sum);
    ASSERT_NE(It, Fact->end());
    if (ExpectedConst.has_value()) {
      ASSERT_TRUE(It->second.isConstant());
      ASSERT_NE(It->second.asConstantInteger(), nullptr);
      EXPECT_EQ(It->second.asConstantInteger()->getSExtValue(),
                *ExpectedConst);
    } else {
      EXPECT_TRUE(It->second.isOverdefined());
    }
  };

  auto OptsK2 = elimination::defaultContextOptions();
  OptsK2.InterContextK = 2u;
  checkSum(elimination::runInterElimConstantPropagation(
               Main, nullptr, nullptr, nullptr, nullptr, nullptr, OptsK2),
           1u, std::nullopt);

  auto OptsK3 = elimination::defaultContextOptions();
  OptsK3.InterContextK = 3u;
  checkSum(elimination::runInterElimConstantPropagation(
               Main, nullptr, nullptr, nullptr, nullptr, nullptr, OptsK3),
           2u, 23);

  auto OptsK4 = elimination::defaultContextOptions();
  OptsK4.InterContextK = 4u;
  checkSum(elimination::runInterElimConstantPropagation(
               Main, nullptr, nullptr, nullptr, nullptr, nullptr, OptsK4),
           2u, 23);

  auto OptsK0 = elimination::defaultContextOptions();
  OptsK0.InterContextK = 0u;
  checkSum(elimination::runInterElimConstantPropagation(
               Main, nullptr, nullptr, nullptr, nullptr, nullptr, OptsK0),
           1u, std::nullopt);

  elimination::PathSummaryEquationOptions SumOptsK3;
  SumOptsK3.InterContextK = 3u;
  checkSum(elimination::runInterSummaryElimConstantPropagation(
               Main, nullptr, nullptr, nullptr, nullptr, nullptr, SumOptsK3),
           2u, 23);
}
