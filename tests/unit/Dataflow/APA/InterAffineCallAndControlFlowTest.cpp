#include "InterAffineEqualitiesTestSupport.h"

TEST(InterAffineEqualities, OnlineOrderingOptionsReachModuleProcedureSolver) {
  llvm::LLVMContext Context;
  auto M = parseModule(Context, R"(
    define i32 @helper(i32 %x) {
    entry:
      %y = add i32 %x, 2
      ret i32 %y
    }
    define i32 @main(i32 %a) {
    entry:
      %b = add i32 %a, 1
      %r = call i32 @helper(i32 %b)
      ret i32 %r
    }
  )");
  ASSERT_NE(M, nullptr);
  const auto Reference = elimination::runInterElimAffineEqualities(*M);
  for (auto Policy : {elimination::OrderingPolicy::Structural,
                      elimination::OrderingPolicy::ExpressionAware,
                      elimination::OrderingPolicy::StarRisk, elimination::OrderingPolicy::Hybrid}) {
    elimination::InterAffineEqualitiesOptions Opts;
    Opts.ordering = Policy;
    Opts.order.RecordTrace = true;
    const auto R = elimination::runInterElimAffineEqualities(*M, Opts);
    ASSERT_EQ(R.status, elimination::SolveStatus::Ok);
    ASSERT_EQ(R.summaries.size(), Reference.summaries.size());
    for (const auto &Summary : Reference.summaries) {
      ASSERT_TRUE(R.summaries.count(Summary.first));
      EXPECT_TRUE(elimination::AffineRelationDomain::equal(R.summaries.at(Summary.first),
                                                          Summary.second));
    }
    EXPECT_GT(R.diagnostics.ordering.selected_nodes, 0u);
    EXPECT_FALSE(R.diagnostics.ordering.trace.empty());
  }
}

TEST(InterAffineEqualities, TransferSymbolicRelationsAcrossCall) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define void @sink(i32 %x, i32 %y) {
    entry:
      ret void
    }

    define void @caller(i32 %a) {
    entry:
      %b = add i32 %a, 4
      call void @sink(i32 %a, i32 %b)
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto *Sink = module->getFunction("sink");
  auto *Caller = module->getFunction("caller");
  ASSERT_NE(Sink, nullptr);
  ASSERT_NE(Caller, nullptr);
  auto *X = &*Sink->arg_begin();
  auto *YIt = Sink->arg_begin();
  ++YIt;
  auto *Y = &*YIt;
  auto *A = &*Caller->arg_begin();

  auto result = elimination::runInterElimAffineEqualities(*module);
  auto relations =
      relationsForBlock(result.blockRelations, &Sink->getEntryBlock());
  ASSERT_EQ(relations.size(), 1u);
  EXPECT_FALSE(relations.front()->bottom);
  auto states = materializedAffineStatesForBlock(result.blockRelations,
                                                 &Sink->getEntryBlock());
  ASSERT_EQ(states.size(), 1u);
  auto XIt = states.front().values.find(X);
  auto YValueIt = states.front().values.find(Y);
  ASSERT_NE(XIt, states.front().values.end());
  ASSERT_NE(YValueIt, states.front().values.end());

  EXPECT_FALSE(XIt->second.top);
  EXPECT_EQ(XIt->second.constant, 0);
  ASSERT_EQ(XIt->second.terms.size(), 1u);
  auto XCoeffIt = XIt->second.terms.find(A);
  ASSERT_NE(XCoeffIt, XIt->second.terms.end());
  EXPECT_EQ(XCoeffIt->second, 1);

  EXPECT_FALSE(YValueIt->second.top);
  EXPECT_EQ(YValueIt->second.constant, 4);
  EXPECT_EQ(YValueIt->second.terms.size(), 1u);
  auto YCoeffIt = YValueIt->second.terms.find(A);
  ASSERT_NE(YCoeffIt, YValueIt->second.terms.end());
  EXPECT_EQ(YCoeffIt->second, 1);
}
TEST(InterAffineEqualities, PreservesCallerLocalEffectAcrossResolvedCall) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define void @sink(i32 %x) {
    entry:
      %tmp = add i32 %x, 9
      ret void
    }

    define void @caller(i32 %a) {
    entry:
      %l = add i32 %a, 2
      call void @sink(i32 %a)
      %after = add i32 %l, 1
      br label %next

    next:
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto *Caller = module->getFunction("caller");
  ASSERT_NE(Caller, nullptr);
  auto *A = &*Caller->arg_begin();
  auto *After = findInstructionByName(*Caller, "after");
  ASSERT_NE(After, nullptr);
  auto NextIt = std::next(Caller->begin());
  ASSERT_NE(NextIt, Caller->end());
  auto *Next = &*NextIt;

  auto result = elimination::runInterElimAffineEqualities(*module);
  auto states = materializedAffineStatesForBlock(result.blockRelations, Next);
  ASSERT_EQ(states.size(), 1u);

  auto AfterIt = states.front().values.find(After);
  ASSERT_NE(AfterIt, states.front().values.end());
  EXPECT_FALSE(AfterIt->second.top);
  EXPECT_EQ(AfterIt->second.constant, 3);
  ASSERT_EQ(AfterIt->second.terms.size(), 1u);
  EXPECT_EQ(AfterIt->second.terms.at(A), 1);
}
TEST(InterAffineEqualities, ExposesEqualityBasisRows) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define void @sink(i32 %x, i32 %y) {
    entry:
      ret void
    }

    define void @caller(i32 %a) {
    entry:
      %b = add i32 %a, 4
      call void @sink(i32 %a, i32 %b)
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto *Sink = module->getFunction("sink");
  auto *Caller = module->getFunction("caller");
  ASSERT_NE(Sink, nullptr);
  ASSERT_NE(Caller, nullptr);
  auto *X = &*Sink->arg_begin();
  auto *YIt = Sink->arg_begin();
  ++YIt;
  auto *Y = &*YIt;
  auto *A = &*Caller->arg_begin();

  auto result = elimination::runInterElimAffineEqualities(*module);
  auto states = materializedAffineStatesForBlock(result.blockRelations,
                                                 &Sink->getEntryBlock());
  ASSERT_EQ(states.size(), 1u);

  bool foundXEqA = false;
  bool foundYEqAPlus4 = false;
  for (const auto &equality : states.front().equalities) {
    foundXEqA = foundXEqA ||
                equalityMatchesUpToNegation(equality, 0, {{X, 1}, {A, -1}});
    foundYEqAPlus4 = foundYEqAPlus4 || equalityMatchesUpToNegation(
                                           equality, 4, {{Y, 1}, {A, -1}});
  }
  EXPECT_TRUE(foundXEqA);
  EXPECT_TRUE(foundYEqAPlus4);
}
TEST(InterAffineEqualities, DefaultSwitchRemainsUnrefinedByDisequality) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define void @main(i32 %x) {
    entry:
      switch i32 %x, label %default [ i32 0, label %case0 ]

    case0:
      br label %join

    default:
      br label %join

    join:
      %y = phi i32 [ 0, %case0 ], [ %x, %default ]
      br label %next

    next:
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto *Main = module->getFunction("main");
  ASSERT_NE(Main, nullptr);
  auto DefaultIt = std::next(Main->begin(), 2);
  ASSERT_NE(DefaultIt, Main->end());
  auto *Default = &*DefaultIt;

  auto result = elimination::runInterElimAffineEqualities(*module);
  auto states =
      materializedAffineStatesForBlock(result.blockRelations, Default);
  ASSERT_EQ(states.size(), 1u);

  auto *X = &*Main->arg_begin();
  auto It = states.front().values.find(X);
  ASSERT_NE(It, states.front().values.end());
  EXPECT_FALSE(It->second.top);
  EXPECT_EQ(It->second.constant, 0);
  ASSERT_EQ(It->second.terms.size(), 1u);
  auto XIt = It->second.terms.find(X);
  ASSERT_NE(XIt, It->second.terms.end());
  EXPECT_EQ(XIt->second, 1);
}
TEST(InterAffineEqualities, CastAndSelectUseKnownConditionValue) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define void @main() {
    entry:
      %cond = trunc i32 1 to i1
      %x = select i1 %cond, i32 4, i32 7
      %v = zext i1 %cond to i32
      br label %next

    next:
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto *Main = module->getFunction("main");
  ASSERT_NE(Main, nullptr);
  auto *X = findInstructionByName(*Main, "x");
  auto *V = findInstructionByName(*Main, "v");
  ASSERT_NE(X, nullptr);
  ASSERT_NE(V, nullptr);
  auto NextIt = std::next(Main->begin());
  ASSERT_NE(NextIt, Main->end());
  auto *Next = &*NextIt;

  auto result = elimination::runInterElimAffineEqualities(*module);
  auto states = materializedAffineStatesForBlock(result.blockRelations, Next);
  ASSERT_EQ(states.size(), 1u);

  auto XIt = states.front().values.find(X);
  ASSERT_NE(XIt, states.front().values.end());
  EXPECT_FALSE(XIt->second.top);
  EXPECT_TRUE(XIt->second.terms.empty());
  EXPECT_EQ(XIt->second.constant, 4);

  auto VIt = states.front().values.find(V);
  ASSERT_NE(VIt, states.front().values.end());
  EXPECT_FALSE(VIt->second.top);
  EXPECT_TRUE(VIt->second.terms.empty());
  EXPECT_EQ(VIt->second.constant, 1);
}
TEST(InterAffineEqualities, PhiKeepsBranchConditionAtMerge) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define void @main(i1 %cond) {
    entry:
      br i1 %cond, label %left, label %right

    left:
      br label %merge

    right:
      br label %merge

    merge:
      %x = phi i32 [ 1, %left ], [ 2, %right ]
      br label %exit

    exit:
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto *Main = module->getFunction("main");
  ASSERT_NE(Main, nullptr);
  auto *Cond = &*Main->arg_begin();
  auto MergeIt = std::next(Main->begin(), 3);
  ASSERT_NE(MergeIt, Main->end());
  auto *Merge = &*MergeIt;
  auto *X = findInstructionByName(*Main, "x");
  ASSERT_NE(X, nullptr);

  auto result = elimination::runInterElimAffineEqualities(*module);
  auto states = materializedAffineStatesForBlock(result.blockRelations, Merge);
  ASSERT_EQ(states.size(), 1u);

  auto XIt = states.front().values.find(X);
  ASSERT_NE(XIt, states.front().values.end());
  EXPECT_FALSE(XIt->second.top);
  EXPECT_EQ(XIt->second.constant, 2);
  ASSERT_EQ(XIt->second.terms.size(), 1u);
  auto CondIt = XIt->second.terms.find(Cond);
  ASSERT_NE(CondIt, XIt->second.terms.end());
  EXPECT_EQ(CondIt->second, -1);
}
TEST(InterAffineEqualities, SwitchOnAffineConstantRoutesToTakenCase) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define void @main() {
    entry:
      %y = add i32 7, 1
      switch i32 %y, label %default [ i32 8, label %case8 ]

    case8:
      br label %exit

    default:
      br label %exit

    exit:
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto *Main = module->getFunction("main");
  ASSERT_NE(Main, nullptr);
  auto CaseIt = std::next(Main->begin());
  ASSERT_NE(CaseIt, Main->end());
  auto *Case8 = &*CaseIt;
  auto DefaultIt = std::next(Main->begin(), 2);
  ASSERT_NE(DefaultIt, Main->end());
  auto *Default = &*DefaultIt;

  auto result = elimination::runInterElimAffineEqualities(*module);
  auto caseRelations = relationsForBlock(result.blockRelations, Case8);
  ASSERT_EQ(caseRelations.size(), 1u);
  EXPECT_FALSE(caseRelations.front()->bottom);

  auto defaultRelations = relationsForBlock(result.blockRelations, Default);
  ASSERT_EQ(defaultRelations.size(), 1u);
  EXPECT_TRUE(defaultRelations.front()->bottom);
}

TEST(InterAffineEqualities, ObservableVocabularyHonorsTrackingBudget) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define i32 @main(i32 %a, i32 %b, i32 %c) {
    entry:
      %x = add i32 %a, %b
      %y = add i32 %x, %c
      %z = mul i32 %y, 2
      ret i32 %z
    }
  )");
  ASSERT_NE(module, nullptr);

  elimination::InterAffineEqualitiesOptions options(
      elimination::InterAffineVocabularyMode::ObservableSlice, false, 2);
  auto result = elimination::runInterElimAffineEqualities(*module, options);
  EXPECT_EQ(result.status, elimination::SolveStatus::Ok);
  EXPECT_EQ(result.trackedValues, 2u);
}

TEST(InterAffineEqualities, EanAndMethodOptionsPreserveRelations) {
  llvm::LLVMContext ctx;
  auto module = parseModule(ctx, R"(
    define i32 @callee(i32 %x, i1 %flag) {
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

    define i32 @main(i32 %n, i1 %flag) {
    entry:
      %v = call i32 @callee(i32 %n, i1 %flag)
      ret i32 %v
    }
  )");
  ASSERT_NE(module, nullptr);

  const auto baseline = elimination::runInterElimAffineEqualities(*module);
  ASSERT_EQ(baseline.status, elimination::SolveStatus::Ok);
  ASSERT_FALSE(baseline.summaries.empty());
  ASSERT_FALSE(baseline.blockRelations.empty());

  auto checkMatchesBaseline = [&](const char *tag,
                                  const elimination::InterAffineEqualitiesResult &got) {
    SCOPED_TRACE(tag);
    auto scope = got.scopedVocabulary();
    ASSERT_EQ(got.summaries.size(), baseline.summaries.size());
    for (const auto &entry : baseline.summaries) {
      ASSERT_TRUE(got.summaries.count(entry.first));
      EXPECT_TRUE(elimination::AffineRelationDomain::equal(
          got.summaries.at(entry.first), entry.second));
    }
    ASSERT_EQ(got.blockRelations.size(), baseline.blockRelations.size());
    for (const auto &entry : baseline.blockRelations) {
      ASSERT_TRUE(got.blockRelations.count(entry.first));
      EXPECT_TRUE(elimination::AffineRelationDomain::equal(
          got.blockRelations.at(entry.first), entry.second));
    }
  };

  elimination::InterAffineEqualitiesOptions stateOnly;
  stateOnly.method = elimination::EliminationMethod::StateElimination;
  const auto stateRes = elimination::runInterElimAffineEqualities(*module, stateOnly);
  EXPECT_EQ(stateRes.status, elimination::SolveStatus::Ok);
  checkMatchesBaseline("stateOnly", stateRes);

  elimination::InterAffineEqualitiesOptions eanSafe;
  eanSafe.enableEAN = true;
  eanSafe.eanLaws = elimination::ean::LawProfile::safeMinimal();
  const auto safeRes = elimination::runInterElimAffineEqualities(*module, eanSafe);
  EXPECT_EQ(safeRes.status, elimination::SolveStatus::Ok);
  EXPECT_FALSE(safeRes.diagnostics.ean_laws_restricted);
  EXPECT_GT(safeRes.diagnostics.procedure_context_count, 0u);
  checkMatchesBaseline("eanSafe", safeRes);

  elimination::InterAffineEqualitiesOptions eanKleene;
  eanKleene.enableEAN = true;
  eanKleene.eanLaws = elimination::ean::LawProfile::kleeneAlgebra();
  eanKleene.method = elimination::EliminationMethod::StateElimination;
  const auto kleeneRes =
      elimination::runInterElimAffineEqualities(*module, eanKleene);
  EXPECT_EQ(kleeneRes.status, elimination::SolveStatus::Ok);
  EXPECT_TRUE(kleeneRes.diagnostics.ean_laws_restricted);
  checkMatchesBaseline("eanKleene", kleeneRes);
}
