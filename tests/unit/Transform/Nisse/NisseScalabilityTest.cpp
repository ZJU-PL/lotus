#include "TestUtils/LLVMHelpers.h"
#include "Transform/Nisse/Nisse.h"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <gtest/gtest.h>

#include <chrono>

using namespace llvm;
using namespace lotus::unittest;

namespace {

struct NisseFixture {
  LoopAnalysisManager LAM;
  FunctionAnalysisManager FAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;

  NisseFixture() {
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    FAM.registerPass([] { return nisse::NisseAnalysis(); });
    FAM.registerPass([] { return nisse::KSAnalysis(); });
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  }
};

} // namespace

TEST(NisseScalabilityTest, PrueHandlesDeepSharedAddDagInLinearTime) {
  LLVMContext Ctx;
  Module M("prue-dag-stress", Ctx);
  Type *I64 = Type::getInt64Ty(Ctx);
  auto *FTy = FunctionType::get(Type::getVoidTy(Ctx), {I64}, false);
  Function *F = Function::Create(FTy, Function::ExternalLinkage, "f", M);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> B(Entry);

  AllocaInst *Delta = B.CreateAlloca(I64, nullptr, "prue.delta.0");
  B.CreateStore(ConstantInt::get(I64, 0), Delta);
  Value *Old = B.CreateLoad(I64, Delta, "old");

  // Build a 40-level diamond Add DAG feeding the store. Previously
  // parseUpdateStore traversed all 2^40 paths exponentially.
  Value *Cur = F->getArg(0);
  for (unsigned i = 0; i < 40; ++i)
    Cur = B.CreateAdd(Cur, Cur, "dup");
  Value *Next = B.CreateAdd(Old, Cur, "next");
  StoreInst *Update = B.CreateStore(Next, Delta);
  Update->setMetadata("nisse.prue.update", MDNode::get(Ctx, {}));
  B.CreateRetVoid();
  ASSERT_FALSE(verifyModule(M, &errs()));

  NisseFixture Fix;
  nisse::PruePass Pass;
  auto T0 = std::chrono::steady_clock::now();
  Pass.run(M, Fix.MAM);
  auto ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - T0)
                       .count();

  EXPECT_LT(ElapsedMs, 1000);
  EXPECT_FALSE(verifyModule(M, &errs()));
}

TEST(NisseScalabilityTest, NisseAndKSAnalysisLoopFreeAndLoopingCFG) {
  LLVMContext Ctx;
  auto M = parseAssembly(Ctx, R"IR(
define i32 @acyclic(i1 %c, i32 %x) {
entry:
  br i1 %c, label %t, label %f
t:
  %a = add i32 %x, 1
  br label %exit
f:
  %b = sub i32 %x, 1
  br label %exit
exit:
  %r = phi i32 [ %a, %t ], [ %b, %f ]
  ret i32 %r
}

define i32 @with_loop(i32 %n) {
entry:
  br label %header
header:
  %i = phi i32 [ 0, %entry ], [ %next, %latch ]
  %cmp = icmp slt i32 %i, %n
  br i1 %cmp, label %latch, label %exit
latch:
  %next = add i32 %i, 1
  br label %header
exit:
  ret i32 %i
}
)IR");
  ASSERT_TRUE(M);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  NisseFixture Fix;
  auto &AcyclicNisse =
      Fix.FAM.getResult<nisse::NisseAnalysis>(*M->getFunction("acyclic"));
  EXPECT_FALSE(std::get<0>(AcyclicNisse).empty());
  EXPECT_FALSE(std::get<1>(AcyclicNisse).empty());

  auto &LoopNisse =
      Fix.FAM.getResult<nisse::NisseAnalysis>(*M->getFunction("with_loop"));
  EXPECT_FALSE(std::get<0>(LoopNisse).empty());
  EXPECT_FALSE(std::get<1>(LoopNisse).empty());

  auto &LoopKS =
      Fix.FAM.getResult<nisse::KSAnalysis>(*M->getFunction("with_loop"));
  EXPECT_FALSE(std::get<0>(LoopKS).empty());
  EXPECT_FALSE(std::get<1>(LoopKS).empty());

  sys::fs::remove("acyclic.graph");
  sys::fs::remove("with_loop.graph");
}
