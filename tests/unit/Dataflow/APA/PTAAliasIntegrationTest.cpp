#include "EliminationTestSupport.h"

#include "Dataflow/APA/Analyses/Inter/AffineEqualities.h"
#include "Dataflow/APA/Analyses/Inter/KnownBits.h"
#include "Dataflow/APA/Analyses/Intra/AvailableExpressions.h"
#include "Dataflow/APA/Analyses/Intra/KnownBits.h"
#include "Dataflow/APA/Analyses/Intra/ReachingDefinitions.h"
#include "Dataflow/APA/Analyses/Intra/Sign.h"
#include "Dataflow/APA/Analyses/Intra/UninitializedVariables.h"
#include "Dataflow/APA/Tooling/APADriver.h"

#include "llvm/Support/raw_ostream.h"

#include <stdexcept>
#include <string>

using namespace elimination_test;

namespace {

const llvm::Value *lookupValueFact(const elimination::ConstantPropagationMap *M,
                                   const llvm::Value *V) {
  if (M == nullptr || V == nullptr)
    return nullptr;
  auto It = M->find(V);
  if (It == M->end() || !It->second.isConstant())
    return nullptr;
  return It->second.getConstant();
}

} // namespace

TEST_F(APATest, DyckAAResolvesIndirectCallsAcrossNonMemoryAndMemoryClients) {
  const char *Source = R"(
    define i32 @chosen_target(i32 %x) {
    entry:
      %res = add i32 %x, 1
      ret i32 %res
    }

    define i32 @same_sig_unused(i32 %x) {
    entry:
      %dead = add i32 %x, 99
      ret i32 %dead
    }

    define i32 @main(i32 %seed) {
    entry:
      %fp_slot = alloca i32 (i32)*
      store i32 (i32)* @chosen_target, i32 (i32)** %fp_slot
      %fp = load i32 (i32)*, i32 (i32)** %fp_slot
      %call = call i32 %fp(i32 %seed)
      ret i32 %call
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APAIndirectPTA");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Chosen = Module->getFunction("chosen_target");
  auto *Unused = Module->getFunction("same_sig_unused");
  auto *Call = findInstructionByName(Main, "call");
  auto *Ret = findFirst<llvm::ReturnInst>(Main);
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Chosen, nullptr);
  ASSERT_NE(Unused, nullptr);
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(Ret, nullptr);

  // 1. Interprocedural Reachability (ICFG-only client, no transfer alias).
  {
    auto DefaultReach = elimination::runInterElimReachability(Main);
    EXPECT_EQ(DefaultReach.solveStatus(), elimination::SolveStatus::Ok);
    const auto *ChosenIn =
        DefaultReach.tryIN(&*Chosen->getEntryBlock().begin(), {Call});
    ASSERT_NE(ChosenIn, nullptr);
    EXPECT_TRUE(*ChosenIn);
    EXPECT_EQ(DefaultReach.contextsForInstruction(&*Unused->getEntryBlock().begin())
                  .size(),
              0u);

    auto SummaryReach = elimination::runInterSummaryElimReachability(Main);
    EXPECT_EQ(SummaryReach.solveStatus(), elimination::SolveStatus::Ok);
    const auto *SumChosenIn =
        SummaryReach.tryIN(&*Chosen->getEntryBlock().begin(), {Call});
    ASSERT_NE(SumChosenIn, nullptr);
    EXPECT_TRUE(*SumChosenIn);
    EXPECT_EQ(
        SummaryReach.contextsForInstruction(&*Unused->getEntryBlock().begin())
            .size(),
        0u);

    auto DirectOnlyICF = elimination::makeInterCFG(Module.get(), nullptr);
    auto NoPtaReach =
        elimination::runInterElimReachability(Main, DirectOnlyICF.get());
    EXPECT_EQ(
        NoPtaReach.contextsForInstruction(&*Chosen->getEntryBlock().begin())
            .size(),
        0u);
  }

  // 2. Interprocedural Affine Equalities (ICFG-only client).
  {
    auto AffineRes = elimination::runInterElimAffineEqualities(*Module);
    EXPECT_EQ(AffineRes.status, elimination::SolveStatus::Ok);
    const auto *CallVal = findInstructionByName(Main, "call");
    ASSERT_NE(CallVal, nullptr);
    EXPECT_TRUE(AffineRes.vocabulary.indices.count(CallVal) != 0u);
    EXPECT_TRUE(AffineRes.vocabulary.indices.count(Chosen->getArg(0)) != 0u);
    auto UnusedSumIt = AffineRes.summaries.find(elimination::AffineFunctionKey{Unused});
    EXPECT_EQ(UnusedSumIt, AffineRes.summaries.end());
  }
}

TEST_F(APATest, DyckAAResolvesIndirectCallsForNonNullLocksetAndValueClients) {
  const char *Source = R"(
    declare void @pthread_mutex_lock(i8*)

    define i8* @ret_arg_and_lock(i8* %p, i32* %out) {
    entry:
      call void @pthread_mutex_lock(i8* %p)
      store i32 8, i32* %out
      ret i8* %p
    }

    define i8* @never_called_sig(i8* %p, i32* %out) {
    entry:
      store i32 -1, i32* %out
      ret i8* null
    }

    define i32 @main() {
    entry:
      %lock = alloca i8
      %slot = alloca i32
      store i32 3, i32* %slot
      %fp_slot = alloca i8* (i8*, i32*)*
      store i8* (i8*, i32*)* @ret_arg_and_lock, i8* (i8*, i32*)** %fp_slot
      %fp = load i8* (i8*, i32*)*, i8* (i8*, i32*)** %fp_slot
      %retp = call i8* %fp(i8* %lock, i32* %slot)
      %val = load i32, i32* %slot
      ret i32 %val
    }
  )";

  auto Module =
      lotus::unittest::parseModule(Context, Source, "APAIndirectMultiClient");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *NeverCalled = Module->getFunction("never_called_sig");
  auto *Lock = findInstructionByName(Main, "lock");
  auto *Slot = findInstructionByName(Main, "slot");
  auto *RetP = findInstructionByName(Main, "retp");
  auto *Val = findInstructionByName(Main, "val");
  auto *Ret = findFirst<llvm::ReturnInst>(Main);
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(NeverCalled, nullptr);

  // NonNull across indirect call (and not polluted by @never_called_sig).
  {
    auto Res = elimination::runInterElimNonNull(Main);
    const auto *Fact = Res.tryIN(Ret, {});
    ASSERT_NE(Fact, nullptr);
    EXPECT_NE(Fact->count(RetP), 0u);
    EXPECT_EQ(
        Res.contextsForInstruction(&*NeverCalled->getEntryBlock().begin()).size(),
        0u);
  }

  // Lockset across indirect call.
  {
    auto Res = elimination::runInterElimLockset(Main);
    const auto *Fact = Res.tryIN(Ret, {});
    ASSERT_NE(Fact, nullptr);
    EXPECT_NE(Fact->count(Lock), 0u);
  }

  // ConstantPropagation, KnownBits, and Sign across indirect call.
  {
    auto CpRes = elimination::runInterElimConstantPropagation(Main);
    const auto *CpFact = CpRes.tryIN(Ret, {});
    ASSERT_NE(CpFact, nullptr);
    auto *ConstVal = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        lookupValueFact(CpFact, Val));
    ASSERT_NE(ConstVal, nullptr);
    EXPECT_EQ(ConstVal->getSExtValue(), 8);

    auto KbRes = elimination::runInterElimKnownBits(Main);
    const auto *KbFact = KbRes.tryIN(Ret, {});
    ASSERT_NE(KbFact, nullptr);
    auto KbIt = KbFact->find(Val);
    ASSERT_NE(KbIt, KbFact->end());
    EXPECT_TRUE(KbIt->second.isConstant());
    EXPECT_EQ(KbIt->second.getConstant(), llvm::APInt(32, 8));

    auto SignRes = elimination::runInterElimSign(Main);
    const auto *SignFact = SignRes.tryIN(Ret, {});
    ASSERT_NE(SignFact, nullptr);
    auto SignIt = SignFact->find(Val);
    ASSERT_NE(SignIt, SignFact->end());
    EXPECT_EQ(SignIt->second, elimination::SignValue::positive());
    auto SlotSignIt = SignFact->find(Slot);
    ASSERT_NE(SlotSignIt, SignFact->end());
    EXPECT_EQ(SlotSignIt->second, elimination::SignValue::positive());
  }
}

TEST_F(APATest, ConstantPropKnownBitsSignHandleAliasStoreAndExternalModRef) {
  const char *Source = R"(
    declare void @ext(i32*)

    define void @set42(i32* %p) {
    entry:
      store i32 42, i32* %p
      ret void
    }

    define i32 @store_alias(i1 %cond) {
    entry:
      %a = alloca i32
      %b = alloca i32
      store i32 8, i32* %a
      store i32 4, i32* %b
      %ptr = select i1 %cond, i32* %a, i32* %b
      store i32 5, i32* %ptr
      %la = load i32, i32* %a
      ret i32 %la
    }

    define i32 @main(i1 %cond) {
    entry:
      %a = alloca i32
      %b = alloca i32
      %safe = alloca i32
      %arg_slot = alloca i32
      store i32 8, i32* %a
      store i32 4, i32* %b
      store i32 12, i32* %safe
      store i32 16, i32* %arg_slot
      %ptr = select i1 %cond, i32* %a, i32* %b
      store i32 5, i32* %ptr
      call void @ext(i32* %arg_slot)
      %set_slot = alloca i32
      store i32 -5, i32* %set_slot
      call void @set42(i32* %set_slot)
      %la = load i32, i32* %a
      %lsafe = load i32, i32* %safe
      %larg = load i32, i32* %arg_slot
      %lset = load i32, i32* %set_slot
      %s = add i32 %la, %lsafe
      ret i32 %s
    }
  )";

  auto Module =
      lotus::unittest::parseModule(Context, Source, "APAMemoryAliasPrecision");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *LA = findInstructionByName(Main, "la");
  auto *LSafe = findInstructionByName(Main, "lsafe");
  auto *LArg = findInstructionByName(Main, "larg");
  auto *LSet = findInstructionByName(Main, "lset");
  auto *Ret = findFirst<llvm::ReturnInst>(Main);
  ASSERT_NE(Main, nullptr);

  // ConstantPropagation (Inter): %a and %arg_slot clobbered, %safe=12, %set_slot=42.
  {
    auto Res = elimination::runInterElimConstantPropagation(Main);
    const auto *Fact = Res.tryIN(Ret, {});
    ASSERT_NE(Fact, nullptr);
    ASSERT_TRUE(Fact->count(LA));
    EXPECT_TRUE(Fact->find(LA)->second.isOverdefined());
    ASSERT_TRUE(Fact->count(LArg));
    EXPECT_TRUE(Fact->find(LArg)->second.isOverdefined());
    auto *SafeC = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        lookupValueFact(Fact, LSafe));
    ASSERT_NE(SafeC, nullptr);
    EXPECT_EQ(SafeC->getSExtValue(), 12);
    auto *SetC = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        lookupValueFact(Fact, LSet));
    ASSERT_NE(SetC, nullptr);
    EXPECT_EQ(SetC->getSExtValue(), 42);
  }

  // ConstantPropagation (Inter Summary / ExpandedSolver): matches ContextSolver precision.
  {
    auto Res = elimination::runInterSummaryElimConstantPropagation(Main);
    const auto *Fact = Res.tryIN(Ret, {});
    ASSERT_NE(Fact, nullptr);
    ASSERT_TRUE(Fact->count(LA));
    EXPECT_TRUE(Fact->find(LA)->second.isOverdefined());
    ASSERT_TRUE(Fact->count(LArg));
    EXPECT_TRUE(Fact->find(LArg)->second.isOverdefined());
    auto *SafeC = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        lookupValueFact(Fact, LSafe));
    ASSERT_NE(SafeC, nullptr);
    EXPECT_EQ(SafeC->getSExtValue(), 12);
    auto *SetC = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        lookupValueFact(Fact, LSet));
    ASSERT_NE(SetC, nullptr);
    EXPECT_EQ(SetC->getSExtValue(), 42);
  }

  // KnownBits (Inter): %a clobbered (non-constant), %safe=12, %arg_slot clobbered, %set_slot=42.
  {
    auto Res = elimination::runInterElimKnownBits(Main);
    const auto *Fact = Res.tryIN(Ret, {});
    ASSERT_NE(Fact, nullptr);
    ASSERT_TRUE(Fact->count(LA));
    EXPECT_FALSE(Fact->find(LA)->second.isConstant());
    ASSERT_TRUE(Fact->count(LArg));
    EXPECT_FALSE(Fact->find(LArg)->second.isConstant());
    ASSERT_TRUE(Fact->count(LSafe));
    EXPECT_TRUE(Fact->find(LSafe)->second.isConstant());
    EXPECT_EQ(Fact->find(LSafe)->second.getConstant(), llvm::APInt(32, 12));
    ASSERT_TRUE(Fact->count(LSet));
    EXPECT_TRUE(Fact->find(LSet)->second.isConstant());
    EXPECT_EQ(Fact->find(LSet)->second.getConstant(), llvm::APInt(32, 42));
  }

  // Sign (Inter): %a clobbered to top, %safe=positive, %arg_slot=top, %set_slot=positive.
  {
    auto Res = elimination::runInterElimSign(Main);
    const auto *Fact = Res.tryIN(Ret, {});
    ASSERT_NE(Fact, nullptr);
    ASSERT_TRUE(Fact->count(LA));
    EXPECT_EQ(Fact->find(LA)->second, elimination::SignValue::top());
    ASSERT_TRUE(Fact->count(LArg));
    EXPECT_EQ(Fact->find(LArg)->second, elimination::SignValue::top());
    ASSERT_TRUE(Fact->count(LSafe));
    EXPECT_EQ(Fact->find(LSafe)->second, elimination::SignValue::positive());
    ASSERT_TRUE(Fact->count(LSet));
    EXPECT_EQ(Fact->find(LSet)->second, elimination::SignValue::positive());
  }

  // Intra ConstantPropagation:
  // 1) In @main with calls, DyckAA keeps %safe=12 whereas AliasOracle::none() conservatively clobbers %safe.
  {
    auto WithDyck = elimination::runIntraElimConstantPropagation(Main);
    auto NoAlias = elimination::runIntraElimConstantPropagation(
        Main, elimination::AliasOracle::none());
    const auto *WithFact = WithDyck.tryIN(Ret);
    const auto *NoFact = NoAlias.tryIN(Ret);
    ASSERT_NE(WithFact, nullptr);
    ASSERT_NE(NoFact, nullptr);
    auto *DyckSafe = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        lookupValueFact(WithFact, LSafe));
    ASSERT_NE(DyckSafe, nullptr);
    EXPECT_EQ(DyckSafe->getSExtValue(), 12);
    ASSERT_TRUE(NoFact->count(LSafe));
    EXPECT_TRUE(NoFact->find(LSafe)->second.isOverdefined());
  }
  // 2) In call-free @store_alias, AliasOracle::none() retains stale 8 while DyckAA clobbers to overdefined.
  {
    auto *StoreAlias = Module->getFunction("store_alias");
    auto *StoreLA = findInstructionByName(StoreAlias, "la");
    auto *StoreRet = findFirst<llvm::ReturnInst>(StoreAlias);
    auto WithDyck = elimination::runIntraElimConstantPropagation(StoreAlias);
    auto NoAlias = elimination::runIntraElimConstantPropagation(
        StoreAlias, elimination::AliasOracle::none());
    const auto *WithFact = WithDyck.tryIN(StoreRet);
    const auto *NoFact = NoAlias.tryIN(StoreRet);
    ASSERT_NE(WithFact, nullptr);
    ASSERT_NE(NoFact, nullptr);
    EXPECT_TRUE(WithFact->find(StoreLA)->second.isOverdefined());
    auto *StaleC = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        lookupValueFact(NoFact, StoreLA));
    ASSERT_NE(StaleC, nullptr);
    EXPECT_EQ(StaleC->getSExtValue(), 8);
  }
}

TEST_F(APATest, AvailableExprsReachingDefsAndUninitRespectDyckAAPrecisionAndSoundness) {
  const char *Source = R"(
    @g1 = global i32 1
    @g2 = global i32 2

    define void @write_g1() {
    entry:
      store i32 9, i32* @g1
      ret void
    }

    define i32 @test_ae() {
    entry:
      %l1 = load i32, i32* @g1
      %l2 = load i32, i32* @g2
      call void @write_g1()
      %ret_anchor = add i32 %l1, %l2
      ret i32 %ret_anchor
    }

    define i32 @test_rd() {
    entry:
      %x = alloca i32
      %y = alloca i32
      store i32 1, i32* %x
      store i32 2, i32* %y
      store i32 3, i32* %x
      %anchor = load i32, i32* %y
      ret i32 %anchor
    }

    define i32 @test_uninit(i1 %cond) {
    entry:
      %u1 = alloca i32
      %u2 = alloca i32
      %p = select i1 %cond, i32* %u1, i32* %u2
      store i32 7, i32* %p
      %v1 = load i32, i32* %u1
      ret i32 %v1
    }
  )";

  auto Module =
      lotus::unittest::parseModule(Context, Source, "APAAE_RD_Uninit_PTA");
  ASSERT_NE(Module, nullptr);

  // AvailableExpressions (Inter): @write_g1 kills load @g1 while load @g2 survives!
  {
    auto *TestAE = Module->getFunction("test_ae");
    auto *L1 = findInstructionByName(TestAE, "l1");
    auto *L2 = findInstructionByName(TestAE, "l2");
    auto *Anchor = findInstructionByName(TestAE, "ret_anchor");
    const auto K1 = elimination::makeExpressionKey(L1);
    const auto K2 = elimination::makeExpressionKey(L2);

    auto Res = elimination::runInterElimAvailableExpressions(TestAE);
    const auto *Fact = Res.tryIN(Anchor, {});
    ASSERT_NE(Fact, nullptr);
    EXPECT_EQ(Fact->count(K1), 0u);
    EXPECT_NE(Fact->count(K2), 0u);
  }

  // ReachingDefinitions (Intra): non-aliasing store to %x preserves store to %y.
  {
    auto *TestRD = Module->getFunction("test_rd");
    auto *Anchor = findInstructionByName(TestRD, "anchor");
    llvm::SmallVector<llvm::StoreInst *, 4> Stores;
    for (auto &BB : *TestRD)
      for (auto &I : BB)
        if (auto *S = llvm::dyn_cast<llvm::StoreInst>(&I))
          Stores.push_back(S);
    ASSERT_EQ(Stores.size(), 3u);

    auto WithDyck = elimination::runIntraElimReachingDefinitions(TestRD);
    const auto *WithFact = WithDyck.tryIN(Anchor);
    ASSERT_NE(WithFact, nullptr);
    EXPECT_EQ(WithFact->count(Stores[0]), 0u);
    EXPECT_NE(WithFact->count(Stores[1]), 0u);
    EXPECT_NE(WithFact->count(Stores[2]), 0u);

    auto NoAlias = elimination::runIntraElimReachingDefinitions(
        TestRD, elimination::AliasOracle::none());
    const auto *NoFact = NoAlias.tryIN(Anchor);
    ASSERT_NE(NoFact, nullptr);
    EXPECT_EQ(NoFact->count(Stores[1]), 0u);
  }

  // UninitializedVariables (Intra): may-alias store through %p must NOT falsely clear %u1!
  {
    auto *TestUninit = Module->getFunction("test_uninit");
    auto *U1 = findInstructionByName(TestUninit, "u1");
    auto *V1 = findInstructionByName(TestUninit, "v1");
    auto Res = elimination::runIntraElimUninitializedVariables(TestUninit);
    const auto *Fact = Res.tryIN(V1);
    ASSERT_NE(Fact, nullptr);
    EXPECT_NE(Fact->count(U1), 0u);
  }
}

TEST_F(APATest, APADriverSupportsAAOptionValidationAndQuietStdout) {
  elimination::tooling::APADriverOptions Opts;
  EXPECT_EQ(Opts.AA, "dyck");
  EXPECT_NO_THROW(elimination::tooling::validateDriverOptions(Opts));

  Opts.AA = "none";
  EXPECT_NO_THROW(elimination::tooling::validateDriverOptions(Opts));

  Opts.AA = "unknown_aa_backend";
  EXPECT_THROW(elimination::tooling::validateDriverOptions(Opts),
               std::invalid_argument);

  const char *Source = R"(
    define i32 @callee(i32 %x) {
    entry:
      ret i32 %x
    }
    define i32 @main() {
    entry:
      %fp_slot = alloca i32 (i32)*
      store i32 (i32)* @callee, i32 (i32)** %fp_slot
      %fp = load i32 (i32)*, i32 (i32)** %fp_slot
      %r = call i32 %fp(i32 7)
      ret i32 %r
    }
  )";
  auto Module = lotus::unittest::parseModule(Context, Source, "APADriverAA");
  ASSERT_NE(Module, nullptr);

  std::string OutDyck;
  {
    llvm::raw_string_ostream OS(OutDyck);
    elimination::tooling::APADriverOptions DriverOpts;
    DriverOpts.Analysis = "inter_reachable";
    DriverOpts.Stdout = true;
    DriverOpts.ProfileOnly = true;
    DriverOpts.DumpProfile = true;
    DriverOpts.AA = "dyck";
    EXPECT_EQ(elimination::tooling::runApaDriver(*Module, OS, DriverOpts), 0);
  }
  EXPECT_NE(OutDyck.find("aa=dyck"), std::string::npos);
  EXPECT_EQ(OutDyck.find("Running DyckAA"), std::string::npos);

  std::string OutNone;
  {
    llvm::raw_string_ostream OS(OutNone);
    elimination::tooling::APADriverOptions DriverOpts;
    DriverOpts.Analysis = "inter_reachable";
    DriverOpts.Stdout = true;
    DriverOpts.ProfileOnly = true;
    DriverOpts.DumpProfile = true;
    DriverOpts.AA = "none";
    EXPECT_EQ(elimination::tooling::runApaDriver(*Module, OS, DriverOpts), 0);
  }
  EXPECT_NE(OutNone.find("aa=none"), std::string::npos);
}
