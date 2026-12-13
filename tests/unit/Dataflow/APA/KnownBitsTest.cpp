#include "Dataflow/APA/Analyses/Inter/KnownBits.h"
#include "Dataflow/APA/Analyses/Intra/KnownBits.h"
#include "Dataflow/APA/Passes/EliminationPasses.h"
#include "EliminationTestSupport.h"

#include "llvm/IR/LegacyPassManager.h"

using namespace elimination_test;

namespace {

const elimination::KnownBitsValue *
lookupKnownBits(const elimination::KnownBitsState *State,
                const llvm::Value *V) {
  if (State == nullptr || !State->isReachable())
    return nullptr;
  return State->lookup(V);
}

} // namespace

TEST_F(APATest, IntraKnownBitsTracksBitwiseArithmeticCastsAndIntrinsics) {
  const char *Source = R"(
    declare i32 @llvm.cttz.i32(i32, i1)

    define i32 @test(i32 %x, i8 %small) {
    entry:
      %even = shl i32 %x, 2
      %aligned = or i32 %even, 1
      %masked = and i32 %aligned, 15
      %z = zext i8 %small to i32
      %sum = add i32 %even, 8
      %tz = call i32 @llvm.cttz.i32(i32 %even, i1 false)
      %cmp = icmp eq i32 %masked, 16
      %sel = select i1 %cmp, i32 %sum, i32 %masked
      ret i32 %sel
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APAKnownBits");
  ASSERT_NE(Module, nullptr);
  auto *F = Module->getFunction("test");
  ASSERT_NE(F, nullptr);

  auto *Even = findInstructionByName(F, "even");
  auto *Aligned = findInstructionByName(F, "aligned");
  auto *Masked = findInstructionByName(F, "masked");
  auto *Zext = findInstructionByName(F, "z");
  auto *Sum = findInstructionByName(F, "sum");
  auto *Tz = findInstructionByName(F, "tz");
  auto *Cmp = findInstructionByName(F, "cmp");
  auto *Ret = findFirst<llvm::ReturnInst>(F);
  ASSERT_NE(Even, nullptr);
  ASSERT_NE(Aligned, nullptr);
  ASSERT_NE(Masked, nullptr);
  ASSERT_NE(Zext, nullptr);
  ASSERT_NE(Sum, nullptr);
  ASSERT_NE(Tz, nullptr);
  ASSERT_NE(Cmp, nullptr);
  ASSERT_NE(Ret, nullptr);

  auto Check = [&](const elimination::KnownBitsResult &Res) {
    EXPECT_EQ(Res.solveStatus(), elimination::SolveStatus::Ok);
    const auto *Fact = Res.tryIN(Ret);
    ASSERT_NE(Fact, nullptr);
    ASSERT_TRUE(Fact->isReachable());

    // even = x << 2 -> low 2 bits are 0
    const auto *EvenKB = lookupKnownBits(Fact, Even);
    ASSERT_NE(EvenKB, nullptr);
    EXPECT_EQ(EvenKB->zeroMask() & llvm::APInt(32, 3), llvm::APInt(32, 3));

    // aligned = even | 1 -> bit 0 is 1, bit 1 is 0
    const auto *AlignedKB = lookupKnownBits(Fact, Aligned);
    ASSERT_NE(AlignedKB, nullptr);
    EXPECT_TRUE((AlignedKB->oneMask() & llvm::APInt(32, 1)).isOne());
    EXPECT_EQ(AlignedKB->zeroMask() & llvm::APInt(32, 2), llvm::APInt(32, 2));

    // masked = aligned & 15 -> high 28 bits are 0, bit 1 is 0, bit 0 is 1
    const auto *MaskedKB = lookupKnownBits(Fact, Masked);
    ASSERT_NE(MaskedKB, nullptr);
    EXPECT_EQ(MaskedKB->zeroMask(), llvm::APInt(32, ~13u));
    EXPECT_EQ(MaskedKB->oneMask(), llvm::APInt(32, 1u));

    // zext i8 to i32 -> high 24 bits are 0
    const auto *ZextKB = lookupKnownBits(Fact, Zext);
    ASSERT_NE(ZextKB, nullptr);
    EXPECT_EQ(ZextKB->countMinLeadingZeros(), 24u);

    // sum = (x << 2) + 8 -> low 2 bits remain 0
    const auto *SumKB = lookupKnownBits(Fact, Sum);
    ASSERT_NE(SumKB, nullptr);
    EXPECT_EQ(SumKB->countMinTrailingZeros(), 2u);

    // cttz(x << 2) >= 2 and <= 32, so bit 0/etc? 2..32 share bit5..31 = 0
    const auto *TzKB = lookupKnownBits(Fact, Tz);
    ASSERT_NE(TzKB, nullptr);
    EXPECT_EQ(TzKB->countMinLeadingZeros(), 26u);

    // masked <= 15 so (masked == 16) is definitely false (0), select picks masked
    const auto *CmpKB = lookupKnownBits(Fact, Cmp);
    ASSERT_NE(CmpKB, nullptr);
    EXPECT_TRUE(CmpKB->isConstant());
    EXPECT_EQ(CmpKB->getConstant(), llvm::APInt(1, 0));

    const auto *RetKB = lookupKnownBits(Fact, Ret->getReturnValue());
    ASSERT_NE(RetKB, nullptr);
    EXPECT_EQ(*RetKB, *MaskedKB);
  };

  for (auto Method : {elimination::EliminationMethod::StateElimination,
                      elimination::EliminationMethod::ADTSimple,
                      elimination::EliminationMethod::ADTDelayed}) {
    elimination::EliminationOptions Opts;
    Opts.Method = Method;
    Check(elimination::runIntraElimKnownBits(F, Opts));
  }

  elimination::EliminationOptions EanOpts;
  EanOpts.EnableEAN = true;
  Check(elimination::runIntraElimKnownBits(F, EanOpts));
}

TEST_F(APATest, IntraKnownBitsRefinesBranchesPrunesDeadCodeAndConvergesLoops) {
  const char *Source = R"(
    define i32 @branch_and_loop(i32 %x, i1 %flag) {
    entry:
      %tag = and i32 %x, 3
      %is_two = icmp eq i32 %tag, 2
      br i1 %is_two, label %then, label %else

    then:
      %low = and i32 %x, 1
      %dead_cmp = icmp eq i32 %low, 1
      br i1 %dead_cmp, label %impossible, label %ok

    impossible:
      %dead_val = add i32 40, 2
      br label %after_dead

    ok:
      %live_val = add i32 %low, 4
      br label %after_dead

    after_dead:
      %phi = phi i32 [ %dead_val, %impossible ], [ %live_val, %ok ]
      br label %loop

    loop:
      %iv = phi i32 [ 0, %after_dead ], [ %next, %loop ]
      %next = add i32 %iv, 4
      br i1 %flag, label %loop, label %exit

    else:
      ret i32 0

    exit:
      %retv = add i32 %iv, 0
      ret i32 %retv
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APAKBBranch");
  ASSERT_NE(Module, nullptr);
  auto *F = Module->getFunction("branch_and_loop");
  ASSERT_NE(F, nullptr);

  auto *OkVal = findInstructionByName(F, "live_val");
  auto *DeadVal = findInstructionByName(F, "dead_val");
  auto *AfterPhi = findInstructionByName(F, "phi");
  auto *LoopIv = findInstructionByName(F, "iv");
  auto *ExitRet = findInstructionByName(F, "retv");
  ASSERT_NE(OkVal, nullptr);
  ASSERT_NE(DeadVal, nullptr);
  ASSERT_NE(AfterPhi, nullptr);
  ASSERT_NE(LoopIv, nullptr);
  ASSERT_NE(ExitRet, nullptr);

  const auto Res = elimination::runIntraElimKnownBits(F);
  ASSERT_EQ(Res.solveStatus(), elimination::SolveStatus::Ok);

  // Impossible block must remain unreachable (Bottom).
  const auto *ImpossibleIn = Res.tryIN(DeadVal);
  ASSERT_NE(ImpossibleIn, nullptr);
  EXPECT_FALSE(ImpossibleIn->isReachable());

  // Inside %then, (x & 3) == 2 narrows %x's low 2 bits to 10 (bit0=0, bit1=1),
  // so %low == 0 and %live_val == 4.
  const auto *AtLoopIn = Res.tryIN(LoopIv);
  ASSERT_NE(AtLoopIn, nullptr);
  ASSERT_TRUE(AtLoopIn->isReachable());
  const auto *PhiKB = lookupKnownBits(AtLoopIn, AfterPhi);
  ASSERT_NE(PhiKB, nullptr);
  EXPECT_TRUE(PhiKB->isConstant());
  EXPECT_EQ(PhiKB->getConstant(), llvm::APInt(32, 4));

  // Loop induction %iv starts at 0 and adds 4 each step -> low 2 bits always 0.
  const auto *ExitFact = Res.tryIN(ExitRet);
  ASSERT_NE(ExitFact, nullptr);
  ASSERT_TRUE(ExitFact->isReachable());
  const auto *IvKB = lookupKnownBits(ExitFact, LoopIv);
  ASSERT_NE(IvKB, nullptr);
  EXPECT_EQ(IvKB->countMinTrailingZeros(), 2u);
}

TEST_F(APATest, IntraKnownBitsMemoryAndGEPSoundness) {
  const char *Source = R"(
    define i32 @mem_test(i32 %i) {
    entry:
      %scalar = alloca i32
      store i32 8, i32* %scalar
      %sval = load i32, i32* %scalar

      %arr = alloca [2 x i32]
      %p0 = getelementptr [2 x i32], [2 x i32]* %arr, i64 0, i64 0
      %p1 = getelementptr [2 x i32], [2 x i32]* %arr, i64 0, i64 1
      store i32 4, i32* %p0
      store i32 1, i32* %p1
      %aval = load i32, i32* %p0
      %sum = add i32 %sval, %aval
      ret i32 %sum
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APAKBMem");
  ASSERT_NE(Module, nullptr);
  auto *F = Module->getFunction("mem_test");
  ASSERT_NE(F, nullptr);

  auto *SVal = findInstructionByName(F, "sval");
  auto *AVal = findInstructionByName(F, "aval");
  auto *Ret = findFirst<llvm::ReturnInst>(F);
  ASSERT_NE(SVal, nullptr);
  ASSERT_NE(AVal, nullptr);
  ASSERT_NE(Ret, nullptr);

  const auto Res = elimination::runIntraElimKnownBits(F);
  ASSERT_EQ(Res.solveStatus(), elimination::SolveStatus::Ok);
  const auto *Fact = Res.tryIN(Ret);
  ASSERT_NE(Fact, nullptr);

  const auto *SValKB = lookupKnownBits(Fact, SVal);
  ASSERT_NE(SValKB, nullptr);
  EXPECT_TRUE(SValKB->isConstant());
  EXPECT_EQ(SValKB->getConstant(), llvm::APInt(32, 8));

  // Non-zero-offset array GEPs must not unsoundly strong-update %p0 to 1.
  const auto *AValKB = lookupKnownBits(Fact, AVal);
  ASSERT_NE(AValKB, nullptr);
  EXPECT_TRUE(AValKB->isUnknown());
}

TEST_F(APATest, InterproceduralKnownBitsPropagatesArgsGlobalsAndPointerMem) {
  const char *Source = R"(
    @g = internal global i32 4

    define i32 @align4(i32 %v, i32* %out) {
    entry:
      %aligned = and i32 %v, -4
      store i32 %aligned, i32* %out
      store i32 8, i32* @g
      %ret = or i32 %aligned, 1
      ret i32 %ret
    }

    define i32 @main(i32 %arg) {
    entry:
      %slot = alloca i32
      %call = call i32 @align4(i32 %arg, i32* %slot)
      %from_slot = load i32, i32* %slot
      %from_g = load i32, i32* @g
      %res = add i32 %call, %from_slot
      %final = add i32 %res, %from_g
      ret i32 %final
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APAKBInter");
  ASSERT_NE(Module, nullptr);
  auto *Main = Module->getFunction("main");
  auto *Callee = Module->getFunction("align4");
  auto *Call = findInstructionByName(Main, "call");
  auto *FromSlot = findInstructionByName(Main, "from_slot");
  auto *FromG = findInstructionByName(Main, "from_g");
  auto *Final = findInstructionByName(Main, "final");
  auto *Ret = findFirst<llvm::ReturnInst>(Main);
  ASSERT_NE(Main, nullptr);
  ASSERT_NE(Callee, nullptr);
  ASSERT_NE(Call, nullptr);
  ASSERT_NE(FromSlot, nullptr);
  ASSERT_NE(FromG, nullptr);
  ASSERT_NE(Final, nullptr);
  ASSERT_NE(Ret, nullptr);

  auto Check = [&](const elimination::InterKnownBitsResult &Res) {
    EXPECT_EQ(Res.solveStatus(), elimination::SolveStatus::Ok);
    const auto *RetFact = Res.tryIN(Ret, {});
    ASSERT_NE(RetFact, nullptr);
    ASSERT_TRUE(RetFact->isReachable());

    // call returns (v & -4) | 1 -> bit 1 = 0, bit 0 = 1
    const auto *CallKB = lookupKnownBits(RetFact, Call);
    ASSERT_NE(CallKB, nullptr);
    EXPECT_EQ(CallKB->zeroMask() & llvm::APInt(32, 2), llvm::APInt(32, 2));
    EXPECT_EQ(CallKB->oneMask() & llvm::APInt(32, 1), llvm::APInt(32, 1));

    // out parameter wrote aligned value to %slot -> low 2 bits are 0
    const auto *SlotKB = lookupKnownBits(RetFact, FromSlot);
    ASSERT_NE(SlotKB, nullptr);
    EXPECT_EQ(SlotKB->countMinTrailingZeros(), 2u);

    // global @g updated to constant 8 inside callee
    const auto *GKB = lookupKnownBits(RetFact, FromG);
    ASSERT_NE(GKB, nullptr);
    EXPECT_TRUE(GKB->isConstant());
    EXPECT_EQ(GKB->getConstant(), llvm::APInt(32, 8));

    // final = call(...1? -> ...01) + from_slot(...00) + 8(...00) -> bit 1 = 0, bit 0 = 1
    const auto *FinalKB = lookupKnownBits(RetFact, Final);
    ASSERT_NE(FinalKB, nullptr);
    EXPECT_EQ(FinalKB->zeroMask() & llvm::APInt(32, 2), llvm::APInt(32, 2));
    EXPECT_EQ(FinalKB->oneMask() & llvm::APInt(32, 1), llvm::APInt(32, 1));
  };

  Check(elimination::runInterElimKnownBits(Main));
  Check(elimination::runInterSummaryElimKnownBits(Main));
}

TEST_F(APATest, KnownBitsFunctionPassRegistersAndRuns) {
  const char *Source = R"(
    define i32 @pass_fn(i32 %x) {
    entry:
      %y = and i32 %x, -8
      ret i32 %y
    }
  )";

  auto Module = lotus::unittest::parseModule(Context, Source, "APAKBPass");
  ASSERT_NE(Module, nullptr);

  llvm::legacy::PassManager PM;
  auto *Pass = new elimination::ElimKnownBitsPass();
  PM.add(Pass);
  PM.run(*Module);

  auto *F = Module->getFunction("pass_fn");
  auto *Ret = findFirst<llvm::ReturnInst>(F);
  const auto *Fact = Pass->getResult().tryIN(Ret);
  ASSERT_NE(Fact, nullptr);
  const auto *YKB = lookupKnownBits(Fact, Ret->getReturnValue());
  ASSERT_NE(YKB, nullptr);
  EXPECT_EQ(YKB->countMinTrailingZeros(), 3u);
}
