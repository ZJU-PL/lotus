#include "TestUtils/LLVMHelpers.h"
#include "Transform/CastElimPass.h"
#include "Transform/ElimPhi.h"
#include "Transform/ExpandAssume.h"
#include "Transform/LowerConstantExpr.h"
#include "Transform/LowerGlobalConstantArraySelect.h"
#include "Transform/LowerSelect.h"
#include "Transform/MergeGEP.h"
#include "Transform/MergeReturn.h"
#include "Transform/NameBlock.h"
#include "Transform/RemoveDeadBlock.h"
#include "Transform/SimplifyExtractValue.h"
#include "Transform/SimplifyInsertValue.h"
#include "Transform/SimplifyLatch.h"
#include "Transform/UnrollVectors.h"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <gtest/gtest.h>

#include <chrono>

using namespace llvm;
using namespace lotus::unittest;

namespace {

struct NewPMFixture {
  LoopAnalysisManager LAM;
  FunctionAnalysisManager FAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;

  NewPMFixture() {
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  }
};

static unsigned countOpcode(const Function &F, unsigned Opcode) {
  unsigned Count = 0;
  for (const Instruction &I : instructions(F)) {
    if (I.getOpcode() == Opcode)
      ++Count;
  }
  return Count;
}

} // namespace

TEST(CoreTransformPassesTest, MergeGEPDeepChainLinear) {
  LLVMContext Ctx;
  Module M("merge-gep-stress", Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *I64 = Type::getInt64Ty(Ctx);
  ArrayType *ArrTy = ArrayType::get(I32, 1024);

  auto *FTy = FunctionType::get(I32, {PointerType::getUnqual(ArrTy)}, false);
  Function *F = Function::Create(FTy, Function::ExternalLinkage, "f", M);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> B(Entry);

  Value *Zero64 = ConstantInt::get(I64, 0);
  Value *One64 = ConstantInt::get(I64, 1);
  Value *Cur = B.CreateGEP(ArrTy, F->getArg(0), {Zero64, Zero64}, "g0");
  constexpr unsigned Depth = 400;
  for (unsigned i = 0; i < Depth; ++i)
    Cur = B.CreateGEP(I32, Cur, One64, "g");
  Value *Ld = B.CreateLoad(I32, Cur, "ld");
  B.CreateRet(Ld);
  ASSERT_FALSE(verifyModule(M, &errs()));

  NewPMFixture Fix;
  MergeArrayGEP Pass;
  auto T0 = std::chrono::steady_clock::now();
  PreservedAnalyses PA = Pass.run(M, Fix.MAM);
  auto ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - T0)
                       .count();

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_LT(ElapsedMs, 1000);
  EXPECT_FALSE(verifyModule(M, &errs()));
  // The final load's GEP should have folded all 400 sequential GEPs directly
  // onto the base function argument %arg0.
  auto *FinalGEP = dyn_cast<GetElementPtrInst>(cast<LoadInst>(Ld)->getPointerOperand());
  ASSERT_NE(FinalGEP, nullptr);
  EXPECT_EQ(FinalGEP->getPointerOperand(), F->getArg(0));
}

TEST(CoreTransformPassesTest, SimplifyExtractValueDeepInsertChainAndConstants) {
  LLVMContext Ctx;
  Module M("simplify-ev-stress", Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  StructType *PairTy = StructType::create(Ctx, {I32, I32}, "pair");

  auto *FTy = FunctionType::get(I32, {I32, I32}, false);
  Function *F = Function::Create(FTy, Function::ExternalLinkage, "f", M);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> B(Entry);

  Value *Agg = UndefValue::get(PairTy);
  Agg = B.CreateInsertValue(Agg, F->getArg(0), {0});
  for (unsigned i = 0; i < 200; ++i)
    Agg = B.CreateInsertValue(Agg, F->getArg(1), {1});
  Value *V0 = B.CreateExtractValue(Agg, {0}, "ev0");

  Constant *CS = ConstantStruct::get(
      PairTy, {ConstantInt::get(I32, 42), ConstantInt::get(I32, 7)});
  Value *V1 = B.CreateExtractValue(CS, {0}, "ev_const");
  B.CreateRet(B.CreateAdd(V0, V1));
  ASSERT_FALSE(verifyModule(M, &errs()));

  NewPMFixture Fix;
  SimplifyEV Pass;
  PreservedAnalyses PA = Pass.run(M, Fix.MAM);

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_FALSE(verifyModule(M, &errs()));
  EXPECT_EQ(countOpcode(*F, Instruction::ExtractValue), 0u);
}

TEST(CoreTransformPassesTest, SimplifyInsertValueLowersToStores) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
%pair = type { i32, i32 }

define void @f(%pair* %dst, i32 %a, i32 %b) {
entry:
  %v1 = insertvalue %pair undef, i32 %a, 0
  %v2 = insertvalue %pair %v1, i32 %b, 1
  store %pair %v2, %pair* %dst
  ret void
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  NewPMFixture Fix;
  SimplifyIV Pass;
  PreservedAnalyses PA = Pass.run(*M, Fix.MAM);

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  Function *F = M->getFunction("f");
  EXPECT_EQ(countOpcode(*F, Instruction::Store), 2u);
  EXPECT_EQ(countOpcode(*F, Instruction::GetElementPtr), 2u);
  // Original aggregate store is replaced by scalar i32 element stores.
  for (Instruction &I : instructions(*F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_TRUE(SI->getValueOperand()->getType()->isIntegerTy(32));
  }
}

TEST(CoreTransformPassesTest, UnrollVectorsScalarFastPathAndVectorUnroll) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
define i32 @scalar_only(i32 %x, i32 %y) {
entry:
  %s = add i32 %x, %y
  ret i32 %s
}

define i32 @vec_fn(<2 x i32>* %p) {
entry:
  %v = load <2 x i32>, <2 x i32>* %p
  %e0 = extractelement <2 x i32> %v, i32 0
  %e1 = extractelement <2 x i32> %v, i32 1
  %sum = add i32 %e0, %e1
  ret i32 %sum
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  NewPMFixture Fix;
  UnrollVectorsPass Pass;
  PreservedAnalyses ScalarPA =
      Pass.run(*M->getFunction("scalar_only"), Fix.FAM);
  EXPECT_TRUE(ScalarPA.areAllPreserved());

  PreservedAnalyses VecPA = Pass.run(*M->getFunction("vec_fn"), Fix.FAM);
  EXPECT_FALSE(VecPA.areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  // Scalar loads should have been created for the 2 vector lanes.
  EXPECT_GE(countOpcode(*M->getFunction("vec_fn"), Instruction::Load), 2u);
}

TEST(CoreTransformPassesTest, ElimPhiManyPhisLinear) {
  LLVMContext Ctx;
  Module M("elim-phi-stress", Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  auto *FTy = FunctionType::get(I32, {Type::getInt1Ty(Ctx), I32, I32}, false);
  Function *F = Function::Create(FTy, Function::ExternalLinkage, "f", M);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  BasicBlock *Left = BasicBlock::Create(Ctx, "left", F);
  BasicBlock *Right = BasicBlock::Create(Ctx, "right", F);
  BasicBlock *Merge = BasicBlock::Create(Ctx, "merge", F);

  IRBuilder<>(Entry).CreateCondBr(F->getArg(0), Left, Right);
  IRBuilder<>(Left).CreateBr(Merge);
  IRBuilder<>(Right).CreateBr(Merge);

  IRBuilder<> BM(Merge);
  Value *Acc = ConstantInt::get(I32, 0);
  constexpr unsigned NumPhis = 200;
  SmallVector<PHINode *, 200> Phis;
  for (unsigned i = 0; i < NumPhis; ++i) {
    PHINode *PN = BM.CreatePHI(I32, 2, "p");
    PN->addIncoming(F->getArg(1), Left);
    PN->addIncoming(F->getArg(2), Right);
    Phis.push_back(PN);
  }
  for (PHINode *PN : Phis)
    Acc = BM.CreateAdd(Acc, PN);
  BM.CreateRet(Acc);
  ASSERT_FALSE(verifyModule(M, &errs()));

  legacy::FunctionPassManager FPM(&M);
  FPM.add(createEliminatePHIPass());
  FPM.doInitialization();
  auto T0 = std::chrono::steady_clock::now();
  bool Changed = FPM.run(*F);
  auto ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - T0)
                       .count();
  FPM.doFinalization();

  EXPECT_TRUE(Changed);
  EXPECT_LT(ElapsedMs, 1000);
  EXPECT_FALSE(verifyModule(M, &errs()));
  EXPECT_EQ(countOpcode(*F, Instruction::PHI), 0u);
}

TEST(CoreTransformPassesTest, LowerSelectReverseLinear) {
  LLVMContext Ctx;
  Module M("lower-select-stress", Ctx);
  Type *I1 = Type::getInt1Ty(Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  auto *FTy = FunctionType::get(I32, {I1, I32, I32}, false);
  Function *F = Function::Create(FTy, Function::ExternalLinkage, "f", M);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> B(Entry);

  Value *Cur = F->getArg(1);
  constexpr unsigned NumSelects = 150;
  for (unsigned i = 0; i < NumSelects; ++i)
    Cur = B.CreateSelect(F->getArg(0), Cur, F->getArg(2));
  B.CreateRet(Cur);
  ASSERT_FALSE(verifyModule(M, &errs()));

  NewPMFixture Fix;
  LowerSelectPass Pass;
  auto T0 = std::chrono::steady_clock::now();
  PreservedAnalyses PA = Pass.run(M, Fix.MAM);
  auto ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - T0)
                       .count();

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_LT(ElapsedMs, 1000);
  EXPECT_FALSE(verifyModule(M, &errs()));
  EXPECT_EQ(countOpcode(*F, Instruction::Select), 0u);
}

TEST(CoreTransformPassesTest, LowerConstantExprDuplicatePhiAndRegular) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
@g = global [4 x i32] zeroinitializer

define i32* @f(i1 %c) {
entry:
  br i1 %c, label %then, label %else
then:
  br label %merge
else:
  br label %merge
merge:
  %p1 = phi i32* [ getelementptr inbounds ([4 x i32], [4 x i32]* @g, i64 0, i64 1), %then ],
                 [ getelementptr inbounds ([4 x i32], [4 x i32]* @g, i64 0, i64 2), %else ]
  %p2 = phi i32* [ getelementptr inbounds ([4 x i32], [4 x i32]* @g, i64 0, i64 1), %then ],
                 [ getelementptr inbounds ([4 x i32], [4 x i32]* @g, i64 0, i64 2), %else ]
  %cmp = icmp eq i32* %p1, %p2
  %sel = select i1 %cmp, i32* %p1, i32* getelementptr inbounds ([4 x i32], [4 x i32]* @g, i64 0, i64 3)
  ret i32* %sel
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  NewPMFixture Fix;
  LowerConstantExprPass Pass;
  PreservedAnalyses PA = Pass.run(*M, Fix.MAM);

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  Function *F = M->getFunction("f");
  for (Instruction &I : instructions(*F)) {
    for (Use &U : I.operands())
      EXPECT_FALSE(isa<ConstantExpr>(U.get()));
  }
}

TEST(CoreTransformPassesTest, LowerGlobalConstantArraySelectWorksAndSkipsEmpty) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
@tbl = internal constant [4 x i32] [i32 10, i32 20, i32 30, i32 40]

define i32 @lookup(i64 %idx) {
entry:
  %gep = getelementptr inbounds [4 x i32], [4 x i32]* @tbl, i64 0, i64 %idx
  %val = load i32, i32* %gep
  ret i32 %val
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  NewPMFixture Fix;
  LowerGlobalConstantArraySelect Pass;
  PreservedAnalyses PA = Pass.run(*M, Fix.MAM);

  EXPECT_FALSE(PA.areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  Function *F = M->getFunction("lookup");
  EXPECT_EQ(countOpcode(*F, Instruction::Load), 0u);
  EXPECT_EQ(countOpcode(*F, Instruction::Call), 1u);

  // Running again with no remaining GEP+load patterns should be a no-op.
  LowerGlobalConstantArraySelect Pass2;
  EXPECT_TRUE(Pass2.run(*M, Fix.MAM).areAllPreserved());
}

TEST(CoreTransformPassesTest, RemoveDeadBlockMergeReturnNameBlockSimplifyLatch) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
define i32 @f(i1 %c, i32 %n) {
entry:
  br i1 %c, label %loop, label %early_ret
early_ret:
  ret i32 0
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %next = add i32 %i, 1
  %cond = icmp slt i32 %next, %n
  br i1 %cond, label %loop, label %exit
exit:
  ret i32 %next
dead1:
  br label %dead2
dead2:
  ret i32 99
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  NewPMFixture Fix;
  EXPECT_FALSE(RemoveDeadBlockPass().run(*M, Fix.MAM).areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  Function *F = M->getFunction("f");
  EXPECT_EQ(F->size(), 4u);

  EXPECT_FALSE(MergeReturnPass().run(*M, Fix.MAM).areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  EXPECT_EQ(countOpcode(*F, Instruction::Ret), 1u);

  Fix.FAM.clear(*F, F->getName());
  EXPECT_FALSE(SimplifyLatchPass().run(*M, Fix.MAM).areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));

  // Name unnamed blocks created by SimplifyLatchPass.
  NameBlockPass().run(*M, Fix.MAM);
  for (BasicBlock &BB : *F)
    EXPECT_TRUE(BB.hasName());
}

TEST(CoreTransformPassesTest, ExpandAssumeAndCastElim) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
declare void @llvm.assume(i1)

define i8 @f(i8 %x, i1 %c1, i1 %c2) {
entry:
  call void @llvm.assume(i1 %c1)
  call void @llvm.assume(i1 %c2)
  %ext = zext i8 %x to i32
  %tr = trunc i32 %ext to i8
  ret i8 %tr
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  NewPMFixture Fix;
  Function *F = M->getFunction("f");
  EXPECT_FALSE(CastElimPass().run(*F, Fix.FAM).areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  // The return instruction should now return %x directly.
  auto *Ret = cast<ReturnInst>(F->back().getTerminator());
  EXPECT_EQ(Ret->getReturnValue(), F->getArg(0));

  lotus::ExpandAssume ExpPass;
  EXPECT_FALSE(ExpPass.run(*F, Fix.FAM).areAllPreserved());
  EXPECT_FALSE(verifyModule(*M, &errs()));
  EXPECT_EQ(countOpcode(*F, Instruction::Call), 0u);
  EXPECT_GE(F->size(), 4u);
}
