#include "Dataflow/VASCO/VASCO.h"
#include "TestUtils/LLVMHelpers.h"

#include <gtest/gtest.h>

#include <llvm/IR/Argument.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

namespace {

class VASCOAdditionalLLVMClientTest : public ::testing::Test {
protected:
  llvm::LLVMContext Context;

  std::unique_ptr<llvm::Module> parse(const char *IR) {
    return lotus::unittest::parseModuleChecked(Context, IR, "VASCOExtraTest");
  }
};

TEST_F(VASCOAdditionalLLVMClientTest, LiveVariablesAnalysisPropagatesUsedReturn) {
  auto Module = parse(R"(
    define i32 @id(i32 %a) {
    entry:
      ret i32 %a
    }

    define i32 @use(i32 %x) {
    entry:
      %live = call i32 @id(i32 %x)
      ret i32 %live
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(Module.get(),
                                                          {Module->getFunction("use")});
  vasco::llvmir::LiveVariablesAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Id = Module->getFunction("id");
  ASSERT_NE(Id, nullptr);

  const auto &Contexts = Analysis.getContexts(Id);
  ASSERT_EQ(Contexts.size(), 1U);

  auto *Arg = &*Id->arg_begin();
  EXPECT_NE(Contexts.front()->getExitValue().count(vasco::llvmir::ValueKey::returnValue()),
            0U);
  EXPECT_NE(Contexts.front()->getEntryValue().count(
                vasco::llvmir::ValueKey::forValue(Arg)),
            0U);
}

TEST_F(VASCOAdditionalLLVMClientTest, LiveVariablesAnalysisDropsUnusedReturn) {
  auto Module = parse(R"(
    define i32 @id(i32 %a) {
    entry:
      ret i32 %a
    }

    define i32 @discard(i32 %y) {
    entry:
      %dead = call i32 @id(i32 %y)
      ret i32 0
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(
      Module.get(), {Module->getFunction("discard")});
  vasco::llvmir::LiveVariablesAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Id = Module->getFunction("id");
  ASSERT_NE(Id, nullptr);

  const auto &Contexts = Analysis.getContexts(Id);
  ASSERT_EQ(Contexts.size(), 1U);

  auto *Arg = &*Id->arg_begin();
  EXPECT_EQ(Contexts.front()->getExitValue().count(vasco::llvmir::ValueKey::returnValue()),
            0U);
  EXPECT_EQ(Contexts.front()->getEntryValue().count(
                vasco::llvmir::ValueKey::forValue(Arg)),
            0U);
}

TEST_F(VASCOAdditionalLLVMClientTest,
       LiveVariablesAnalysisKeepsIndirectCallOperandsLive) {
  auto Module = parse(R"(
    define i32 @main(i32 (i32)* %fp, i32 %x) {
    entry:
      %r = call i32 %fp(i32 %x)
      ret i32 0
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(Module.get(),
                                                          {Module->getFunction("main")});
  vasco::llvmir::LiveVariablesAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Main = Module->getFunction("main");
  auto *Call = lotus::unittest::findInstructionByName(Main, "r");
  ASSERT_NE(Call, nullptr);

  auto *ArgIt = Main->arg_begin();
  auto *FpArg = &*ArgIt++;
  auto *XArg = &*ArgIt++;

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  const auto &Before = Solution.getValueBefore(Call);
  const auto &After = Solution.getValueAfter(Call);

  EXPECT_NE(Before.count(vasco::llvmir::ValueKey::forValue(FpArg)), 0U);
  EXPECT_NE(Before.count(vasco::llvmir::ValueKey::forValue(XArg)), 0U);
  EXPECT_EQ(After.count(vasco::llvmir::ValueKey::forValue(Call)), 0U);
}

TEST_F(VASCOAdditionalLLVMClientTest,
       NullnessAnalysisTracksInterproceduralPointerReturn) {
  auto Module = parse(R"(
    define i8* @id(i8* %p) {
    entry:
      ret i8* %p
    }

    define i8* @main() {
    entry:
      %obj = alloca i8
      %ret = call i8* @id(i8* %obj)
      ret i8* %ret
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(Module.get());
  vasco::llvmir::NullnessAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Main = Module->getFunction("main");
  auto *RetCall = lotus::unittest::findInstructionByName(Main, "ret");
  ASSERT_NE(RetCall, nullptr);

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  EXPECT_EQ(
      Solution.getValueAfter(RetCall).at(vasco::llvmir::ValueKey::forValue(RetCall)),
      vasco::llvmir::Nullness::NonNull);
}

TEST_F(VASCOAdditionalLLVMClientTest, NullnessAnalysisMergesNullAndNonNullFlows) {
  auto Module = parse(R"(
    define i8* @choose(i1 %cond, i8* %p) {
    entry:
      br i1 %cond, label %nullret, label %ptrret
    nullret:
      br label %merge
    ptrret:
      br label %merge
    merge:
      %r = phi i8* [ null, %nullret ], [ %p, %ptrret ]
      ret i8* %r
    }

    define i8* @main(i1 %cond) {
    entry:
      %obj = alloca i8
      %ret = call i8* @choose(i1 %cond, i8* %obj)
      ret i8* %ret
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(Module.get());
  vasco::llvmir::NullnessAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Main = Module->getFunction("main");
  auto *RetCall = lotus::unittest::findInstructionByName(Main, "ret");
  ASSERT_NE(RetCall, nullptr);

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  EXPECT_EQ(
      Solution.getValueAfter(RetCall).at(vasco::llvmir::ValueKey::forValue(RetCall)),
      vasco::llvmir::Nullness::MaybeNull);
}

TEST_F(VASCOAdditionalLLVMClientTest,
       NullnessAnalysisTreatsUnknownPointerCallsConservatively) {
  auto Module = parse(R"(
    define i8* @main(i8* ()* %fp) {
    entry:
      %r = call i8* %fp()
      ret i8* %r
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(Module.get(),
                                                          {Module->getFunction("main")});
  vasco::llvmir::NullnessAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Main = Module->getFunction("main");
  auto *Call = lotus::unittest::findInstructionByName(Main, "r");
  ASSERT_NE(Call, nullptr);

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  EXPECT_EQ(
      Solution.getValueAfter(Call).at(vasco::llvmir::ValueKey::forValue(Call)),
      vasco::llvmir::Nullness::MaybeNull);
}

TEST_F(VASCOAdditionalLLVMClientTest,
       FullConstantPropagationEvaluatesNonDistributiveArithmeticAcrossContexts) {
  auto Module = parse(R"(
    define i32 @combine(i32 %a, i32 %b) {
    entry:
      %sum = add i32 %a, %b
      %doubled = shl i32 %sum, 1
      %cmp = icmp sgt i32 %doubled, 20
      %sel = select i1 %cmp, i32 %doubled, i32 %sum
      ret i32 %sel
    }

    define i32 @main() {
    entry:
      %small = call i32 @combine(i32 3, i32 4)
      %big = call i32 @combine(i32 10, i32 5)
      %total = add i32 %small, %big
      ret i32 %total
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(Module.get());
  vasco::llvmir::FullConstantPropagationAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Combine = Module->getFunction("combine");
  auto *Main = Module->getFunction("main");
  ASSERT_NE(Combine, nullptr);
  ASSERT_NE(Main, nullptr);
  EXPECT_EQ(Analysis.getContexts(Combine).size(), 2U);

  auto *Small = lotus::unittest::findInstructionByName(Main, "small");
  auto *Big = lotus::unittest::findInstructionByName(Main, "big");
  auto *Total = lotus::unittest::findInstructionByName(Main, "total");
  ASSERT_NE(Small, nullptr);
  ASSERT_NE(Big, nullptr);
  ASSERT_NE(Total, nullptr);

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  const auto &SmallVal =
      Solution.getValueAfter(Small).at(vasco::llvmir::ValueKey::forValue(Small));
  const auto &BigVal =
      Solution.getValueAfter(Big).at(vasco::llvmir::ValueKey::forValue(Big));
  const auto &TotalVal =
      Solution.getValueAfter(Total).at(vasco::llvmir::ValueKey::forValue(Total));

  ASSERT_TRUE(SmallVal.isIntegerConstant());
  EXPECT_EQ(SmallVal.getSExtValue(), 7);
  ASSERT_TRUE(BigVal.isIntegerConstant());
  EXPECT_EQ(BigVal.getSExtValue(), 30);
  ASSERT_TRUE(TotalVal.isIntegerConstant());
  EXPECT_EQ(TotalVal.getSExtValue(), 37);
}

TEST_F(VASCOAdditionalLLVMClientTest,
       FullConstantPropagationHandlesCastsAbsorbingOpsAndDivByZero) {
  auto Module = parse(R"(
    define i32 @main(i32 %unknown) {
    entry:
      %zeroed = mul i32 %unknown, 0
      %z = zext i8 -1 to i32
      %s = sext i8 -1 to i32
      %bad = sdiv i32 10, %zeroed
      ret i32 %z
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(
      Module.get(), {Module->getFunction("main")});
  vasco::llvmir::FullConstantPropagationAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Main = Module->getFunction("main");
  auto *Zeroed = lotus::unittest::findInstructionByName(Main, "zeroed");
  auto *Z = lotus::unittest::findInstructionByName(Main, "z");
  auto *S = lotus::unittest::findInstructionByName(Main, "s");
  auto *Bad = lotus::unittest::findInstructionByName(Main, "bad");
  ASSERT_NE(Zeroed, nullptr);
  ASSERT_NE(Z, nullptr);
  ASSERT_NE(S, nullptr);
  ASSERT_NE(Bad, nullptr);

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  const auto &ZeroedVal = Solution.getValueAfter(Zeroed).at(
      vasco::llvmir::ValueKey::forValue(Zeroed));
  const auto &ZVal =
      Solution.getValueAfter(Z).at(vasco::llvmir::ValueKey::forValue(Z));
  const auto &SVal =
      Solution.getValueAfter(S).at(vasco::llvmir::ValueKey::forValue(S));
  const auto &BadVal =
      Solution.getValueAfter(Bad).at(vasco::llvmir::ValueKey::forValue(Bad));

  ASSERT_TRUE(ZeroedVal.isIntegerConstant());
  EXPECT_EQ(ZeroedVal.getSExtValue(), 0);
  ASSERT_TRUE(ZVal.isIntegerConstant());
  EXPECT_EQ(ZVal.getZExtValue(), 255U);
  ASSERT_TRUE(SVal.isIntegerConstant());
  EXPECT_EQ(SVal.getSExtValue(), -1);
  EXPECT_TRUE(BadVal.isBottom());
}

TEST_F(VASCOAdditionalLLVMClientTest,
       KnownBitsAnalysisTracksAlignmentCarryAndBitDisagreement) {
  auto Module = parse(R"(
    define i32 @align4_add(i32 %a, i32 %b) {
    entry:
      %sum = add i32 %a, %b
      ret i32 %sum
    }

    define i1 @main(i32 %x, i32 %y) {
    entry:
      %ax = and i32 %x, -4
      %ay = and i32 %y, -4
      %aligned = call i32 @align4_add(i32 %ax, i32 %ay)
      %odd = or i32 %aligned, 1
      %is_zero = icmp eq i32 %odd, 0
      ret i1 %is_zero
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(
      Module.get(), {Module->getFunction("main")});
  vasco::llvmir::KnownBitsAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Main = Module->getFunction("main");
  auto *Aligned = lotus::unittest::findInstructionByName(Main, "aligned");
  auto *Odd = lotus::unittest::findInstructionByName(Main, "odd");
  auto *IsZero = lotus::unittest::findInstructionByName(Main, "is_zero");
  ASSERT_NE(Aligned, nullptr);
  ASSERT_NE(Odd, nullptr);
  ASSERT_NE(IsZero, nullptr);

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  const auto &AlignedBits = Solution.getValueAfter(Aligned).at(
      vasco::llvmir::ValueKey::forValue(Aligned));
  const auto &OddBits =
      Solution.getValueAfter(Odd).at(vasco::llvmir::ValueKey::forValue(Odd));
  const auto &IsZeroBits = Solution.getValueAfter(IsZero).at(
      vasco::llvmir::ValueKey::forValue(IsZero));

  EXPECT_GE(AlignedBits.countMinTrailingZeros(), 2U);
  EXPECT_TRUE(OddBits.isNonZero());
  EXPECT_TRUE(OddBits.One[0]);
  EXPECT_TRUE(OddBits.Zero[1]);
  ASSERT_TRUE(IsZeroBits.isConstant());
  EXPECT_TRUE(IsZeroBits.isZero());
}

TEST_F(VASCOAdditionalLLVMClientTest,
       KnownBitsAnalysisMeetsBranchBitMasksAndZExt) {
  auto Module = parse(R"(
    define i32 @main(i1 %cond) {
    entry:
      br i1 %cond, label %lhs, label %rhs
    lhs:
      br label %merge
    rhs:
      br label %merge
    merge:
      %p = phi i8 [ 10, %lhs ], [ 14, %rhs ]
      %w = zext i8 %p to i32
      ret i32 %w
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(
      Module.get(), {Module->getFunction("main")});
  vasco::llvmir::KnownBitsAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Main = Module->getFunction("main");
  auto *W = lotus::unittest::findInstructionByName(Main, "w");
  ASSERT_NE(W, nullptr);

  const auto Solution = Analysis.getMeetOverValidPathsSolution();
  const auto &WBits =
      Solution.getValueAfter(W).at(vasco::llvmir::ValueKey::forValue(W));

  // 10 = 0b00001010, 14 = 0b00001110 -> bit 0 known 0, bits 1 & 3 known 1,
  // bit 2 unknown, bits 4..31 known 0.
  EXPECT_TRUE(WBits.Zero[0]);
  EXPECT_TRUE(WBits.One[1]);
  EXPECT_FALSE(WBits.Zero[2]);
  EXPECT_FALSE(WBits.One[2]);
  EXPECT_TRUE(WBits.One[3]);
  EXPECT_GE(WBits.countMinLeadingZeros(), 28U);
}

TEST_F(VASCOAdditionalLLVMClientTest,
       MustDereferenceAnalysisIntersectsBranchesAndUnionsAcrossCalls) {
  auto Module = parse(R"(
    define i8 @deref_first(i8* %p, i8* %q, i1 %cond) {
    entry:
      br i1 %cond, label %then, label %else
    then:
      %a = load i8, i8* %p
      %b = load i8, i8* %q
      br label %done
    else:
      %c = load i8, i8* %p
      br label %done
    done:
      %r = phi i8 [ %a, %then ], [ %c, %else ]
      ret i8 %r
    }

    define i8 @main(i8* %x, i8* %y, i8* %z, i1 %cond) {
    entry:
      %v1 = call i8 @deref_first(i8* %x, i8* %z, i1 %cond)
      %v2 = load i8, i8* %y
      %sum = add i8 %v1, %v2
      ret i8 %sum
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(
      Module.get(), {Module->getFunction("main")});
  vasco::llvmir::MustDereferenceAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *DerefFirst = Module->getFunction("deref_first");
  auto *Main = Module->getFunction("main");
  ASSERT_NE(DerefFirst, nullptr);
  ASSERT_NE(Main, nullptr);

  auto *DArgIt = DerefFirst->arg_begin();
  auto *PArg = &*DArgIt++;
  auto *QArg = &*DArgIt++;
  EXPECT_TRUE(Analysis.isArgumentMustDereferenced(PArg));
  EXPECT_FALSE(Analysis.isArgumentMustDereferenced(QArg));

  auto *MArgIt = Main->arg_begin();
  auto *XArg = &*MArgIt++;
  auto *YArg = &*MArgIt++;
  auto *ZArg = &*MArgIt++;
  EXPECT_TRUE(Analysis.isArgumentMustDereferenced(XArg));
  EXPECT_TRUE(Analysis.isArgumentMustDereferenced(YArg));
  EXPECT_FALSE(Analysis.isArgumentMustDereferenced(ZArg));
}

TEST_F(VASCOAdditionalLLVMClientTest,
       MustDereferenceAnalysisSeparatesReturnValueContextsAndRecursion) {
  auto Module = parse(R"(
    define i8* @id(i8* %p) {
    entry:
      ret i8* %p
    }

    define void @rec(i8* %r, i1 %cond) {
    entry:
      br i1 %cond, label %again, label %base
    again:
      call void @rec(i8* %r, i1 false)
      ret void
    base:
      %v = load i8, i8* %r
      ret void
    }

    define void @guarded(i8* %g, i1 %isnull) {
    entry:
      br i1 %isnull, label %bail, label %use
    bail:
      unreachable
    use:
      %v = load i8, i8* %g
      ret void
    }

    define i8 @main(i8* %used, i8* %unused, i8* %recp, i8* %guardedp, i1 %c) {
    entry:
      %p1 = call i8* @id(i8* %used)
      %v = load i8, i8* %p1
      %p2 = call i8* @id(i8* %unused)
      call void @rec(i8* %recp, i1 %c)
      call void @guarded(i8* %guardedp, i1 %c)
      ret i8 %v
    }
  )");

  vasco::llvmir::DefaultLLVMProgramRepresentation Program(
      Module.get(), {Module->getFunction("main")});
  vasco::llvmir::MustDereferenceAnalysis Analysis(Program);
  Analysis.doAnalysis();

  auto *Id = Module->getFunction("id");
  auto *Rec = Module->getFunction("rec");
  auto *Guarded = Module->getFunction("guarded");
  auto *Main = Module->getFunction("main");
  ASSERT_NE(Id, nullptr);
  ASSERT_NE(Rec, nullptr);
  ASSERT_NE(Guarded, nullptr);
  ASSERT_NE(Main, nullptr);

  // @id is analysed in 2 distinct value contexts: {returnValue} and {}.
  EXPECT_EQ(Analysis.getContexts(Id).size(), 2U);
  EXPECT_TRUE(Analysis.isArgumentMustDereferenced(&*Rec->arg_begin()));
  EXPECT_FALSE(Analysis.isArgumentMustDereferenced(&*Guarded->arg_begin()));

  auto *MArgIt = Main->arg_begin();
  auto *UsedArg = &*MArgIt++;
  auto *UnusedArg = &*MArgIt++;
  auto *RecPArg = &*MArgIt++;
  auto *GuardedPArg = &*MArgIt++;
  EXPECT_TRUE(Analysis.isArgumentMustDereferenced(UsedArg));
  EXPECT_FALSE(Analysis.isArgumentMustDereferenced(UnusedArg));
  EXPECT_TRUE(Analysis.isArgumentMustDereferenced(RecPArg));
  EXPECT_FALSE(Analysis.isArgumentMustDereferenced(GuardedPArg));
}

} // namespace
