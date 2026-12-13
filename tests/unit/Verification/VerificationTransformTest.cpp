#include "TestUtils/LLVMHelpers.h"
#include "Verification/Transform/BreakCritLoops.h"
#include "Verification/Transform/DeleteUndefined.h"
#include "Verification/Transform/ExplicitConsdes.h"
#include "Verification/Transform/PrepareOverflows.h"
#include "Verification/Transform/RemoveConstantExprs.h"
#include "Verification/Transform/RemoveInfiniteLoops.h"
#include "Verification/Transform/ReplaceLifetimeMarkers.h"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Verifier.h>
#include <gtest/gtest.h>

#include <chrono>

using namespace llvm;
using namespace lotus::unittest;
using namespace lotus::verification::transform;

namespace {

static unsigned countCallsToName(const Function &F, StringRef Name) {
  unsigned Count = 0;
  for (const Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (Function *CF = CI->getCalledFunction()) {
        if (CF->getName() == Name)
          ++Count;
      }
    }
  }
  return Count;
}

} // namespace

TEST(VerificationTransformTest, RemoveInfiniteLoopsLongChainLinear) {
  LLVMContext Ctx;
  Module M("remove-inf-loops-stress", Ctx);
  auto *FTy = FunctionType::get(Type::getVoidTy(Ctx), {Type::getInt1Ty(Ctx)},
                                false);
  Function *F = Function::Create(FTy, Function::ExternalLinkage, "f", M);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  BasicBlock *RetBB = BasicBlock::Create(Ctx, "ret_bb", F);
  IRBuilder<>(RetBB).CreateRetVoid();

  // Build a 400-block chain leading into a 50-block empty infinite cycle.
  constexpr unsigned ChainLen = 400;
  constexpr unsigned CycleLen = 50;
  SmallVector<BasicBlock *, 460> Chain;
  Chain.reserve(ChainLen + CycleLen);
  for (unsigned i = 0; i < ChainLen + CycleLen; ++i)
    Chain.push_back(BasicBlock::Create(Ctx, "b", F));

  IRBuilder<>(Entry).CreateCondBr(F->getArg(0), Chain[0], RetBB);
  for (unsigned i = 0; i + 1 < ChainLen + CycleLen; ++i)
    IRBuilder<>(Chain[i]).CreateBr(Chain[i + 1]);
  IRBuilder<>(Chain.back()).CreateBr(Chain[ChainLen]);
  ASSERT_FALSE(verifyModule(M, &errs()));

  FunctionAnalysisManager FAM;
  RemoveInfiniteLoopsPass Pass;
  auto T0 = std::chrono::steady_clock::now();
  PreservedAnalyses PA = Pass.run(*F, FAM);
  auto ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - T0)
                       .count();

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_LT(ElapsedMs, 1000);
  EXPECT_FALSE(verifyModule(M, &errs()));
  EXPECT_GE(countCallsToName(*F, "__VERIFIER_assume"), 1u);
}

TEST(VerificationTransformTest, PrepareOverflowsSingleBlockReverseSplitLinear) {
  LLVMContext Ctx;
  Module M("prepare-overflows-stress", Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  auto *FTy = FunctionType::get(I32, {I32, I32}, false);
  Function *F = Function::Create(FTy, Function::ExternalLinkage, "f", M);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> B(Entry);

  Value *Cur = F->getArg(0);
  Value *Y = F->getArg(1);
  constexpr unsigned NumOps = 200;
  for (unsigned i = 0; i < NumOps; ++i) {
    if (i % 3 == 0)
      Cur = B.CreateAdd(Cur, Y);
    else if (i % 3 == 1)
      Cur = B.CreateSub(Cur, Y);
    else
      Cur = B.CreateMul(Cur, Y);
  }
  B.CreateRet(Cur);
  ASSERT_FALSE(verifyModule(M, &errs()));

  FunctionAnalysisManager FAM;
  PrepareOverflowsPass Pass;
  auto T0 = std::chrono::steady_clock::now();
  PreservedAnalyses PA = Pass.run(*F, FAM);
  auto ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - T0)
                       .count();

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_LT(ElapsedMs, 1000);
  EXPECT_FALSE(verifyModule(M, &errs()));
  EXPECT_EQ(countCallsToName(*F, "__VERIFIER_error"), NumOps);
}

TEST(VerificationTransformTest, DeleteUndefinedVoidAndNonVoidCalls) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
declare void @ext_void(i32)
declare i32 @ext_i32(i32)

define i32 @main(i32 %x) {
entry:
  call void @ext_void(i32 %x)
  %a = call i32 @ext_i32(i32 %x)
  %b = call i32 @ext_i32(i32 %a)
  %sum = add i32 %a, %b
  ret i32 %sum
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  legacy::PassManager PM;
  PM.add(new DeleteUndefinedPass());
  EXPECT_TRUE(PM.run(*M));
  EXPECT_FALSE(verifyModule(*M, &errs()));

  Function *Main = M->getFunction("main");
  EXPECT_EQ(countCallsToName(*Main, "ext_void"), 0u);
  // Non-void undefined function is given an internal body calling nondet.
  Function *ExtI32 = M->getFunction("ext_i32");
  ASSERT_NE(ExtI32, nullptr);
  EXPECT_FALSE(ExtI32->isDeclaration());
  EXPECT_EQ(countCallsToName(*ExtI32, "verifier.nondet.undef.i32"), 1u);
}

TEST(VerificationTransformTest, RemoveConstantExprsLowersAllOperandsInOnePass) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
@g = global [4 x i32] zeroinitializer

define i1 @f() {
entry:
  %c = icmp eq i32* getelementptr inbounds ([4 x i32], [4 x i32]* @g, i64 0, i64 1),
                    getelementptr inbounds ([4 x i32], [4 x i32]* @g, i64 0, i64 2)
  ret i1 %c
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  legacy::PassManager PM;
  PM.add(new RemoveConstantExprsPass());
  EXPECT_TRUE(PM.run(*M));
  EXPECT_FALSE(verifyModule(*M, &errs()));

  Function *F = M->getFunction("f");
  for (Instruction &I : instructions(*F)) {
    for (Use &U : I.operands())
      EXPECT_FALSE(isa<ConstantExpr>(U.get()));
  }
}

TEST(VerificationTransformTest, BreakCritLoopsSplitsHeaderWithBackedgeLatch) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
define i32 @f(i32 %n) {
entry:
  br label %header
header:
  %i = phi i32 [ 0, %entry ], [ %next, %latch ]
  %cond = icmp slt i32 %i, %n
  br i1 %cond, label %latch, label %exit
latch:
  %next = add i32 %i, 1
  br label %header
exit:
  ret i32 %i
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  Function *F = M->getFunction("f");
  const size_t OrigBlocks = F->size();
  FunctionAnalysisManager FAM;
  BreakCritLoopsPass Pass;
  PreservedAnalyses PA = Pass.run(*F, FAM);

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  EXPECT_GT(F->size(), OrigBlocks);
}

TEST(VerificationTransformTest, ExplicitConsdesInsertsCtorsAndDtors) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
declare void @exit(i32)

define void @my_ctor() {
entry:
  ret void
}

define void @my_dtor() {
entry:
  ret void
}

@llvm.global_ctors = appending global [1 x { i32, void ()*, i8* }] [
  { i32, void ()*, i8* } { i32 65535, void ()* @my_ctor, i8* null }
]
@llvm.global_dtors = appending global [1 x { i32, void ()*, i8* }] [
  { i32, void ()*, i8* } { i32 65535, void ()* @my_dtor, i8* null }
]

define i32 @main(i1 %early) {
entry:
  br i1 %early, label %do_exit, label %normal
do_exit:
  call void @exit(i32 1)
  unreachable
normal:
  ret i32 0
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  legacy::PassManager PM;
  PM.add(new ExplicitConsdesPass());
  EXPECT_TRUE(PM.run(*M));
  EXPECT_FALSE(verifyModule(*M, &errs()));

  Function *Main = M->getFunction("main");
  EXPECT_EQ(countCallsToName(*Main, "my_ctor"), 1u);
  // Destructor called once before exit() and once before ret.
  EXPECT_EQ(countCallsToName(*Main, "my_dtor"), 2u);
}

TEST(VerificationTransformTest, ReplaceLifetimeMarkersFastPathAndReplacement) {
  LLVMContext Ctx;
  auto MNoLt = parseAssembly(Ctx, R"IR(
define i32 @f(i32 %x) {
entry:
  ret i32 %x
}
)IR");
  ASSERT_TRUE(MNoLt);
  {
    legacy::PassManager PM;
    PM.add(new ReplaceLifetimeMarkersPass());
    EXPECT_FALSE(PM.run(*MNoLt));
  }

  auto MWithLt = parseAssembly(Ctx, R"IR(
declare void @llvm.lifetime.start.p0i8(i64 immarg, i8* nocapture)
declare void @llvm.lifetime.end.p0i8(i64 immarg, i8* nocapture)

define void @g() {
entry:
  %a = alloca i8
  call void @llvm.lifetime.start.p0i8(i64 1, i8* %a)
  call void @llvm.lifetime.end.p0i8(i64 1, i8* %a)
  ret void
}
)IR");
  ASSERT_TRUE(MWithLt);
  ASSERT_FALSE(verifyModule(*MWithLt, &errs()));
  {
    legacy::PassManager PM;
    PM.add(new ReplaceLifetimeMarkersPass());
    EXPECT_TRUE(PM.run(*MWithLt));
    EXPECT_FALSE(verifyModule(*MWithLt, &errs()));
  }

  Function *G = MWithLt->getFunction("g");
  EXPECT_EQ(countCallsToName(*G, "__VERIFIER_scope_enter"), 1u);
  EXPECT_EQ(countCallsToName(*G, "__VERIFIER_scope_leave"), 1u);
}
