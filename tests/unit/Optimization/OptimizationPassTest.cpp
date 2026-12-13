#include "Optimization/PartialEvaluation/LLPE.h"
#include "Optimization/PassOrdering/ModuleOptimizer.h"
#include "Optimization/Prefetch/Prefetch.h"
#include "Optimization/Prefetch/PrefetchHints.h"
#include "Optimization/Scalar/AggressiveInliner.h"
#include "Optimization/Scalar/DeadStoreElimination.h"
#include "Optimization/Scalar/GVN.h"
#include "Optimization/Scalar/LICM.h"
#include "TestUtils/LLVMHelpers.h"

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemoryDependenceAnalysis.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/InitializePasses.h"
#include "llvm/PassRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"

#include <gtest/gtest.h>
#include <set>
#include <string>
#include <vector>

using namespace llvm;
using namespace lotus::unittest;

namespace {

void ensurePassesInitialized() {
  static bool Initialized = false;
  if (!Initialized) {
    PassRegistry &Registry = *PassRegistry::getPassRegistry();
    initializeCore(Registry);
    initializeAnalysis(Registry);
    initializeScalarOpts(Registry);
    initializeTransformUtils(Registry);
    initializeTarget(Registry);
    Initialized = true;
  }
}

struct NewPMManagers {
  PassBuilder PB;
  LoopAnalysisManager LAM;
  FunctionAnalysisManager FAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;

  NewPMManagers() {
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  }
};

} // namespace

TEST(OptimizationPassTest, ModuleOptimizerEmptyModuleFastPath) {
  LLVMContext Ctx;
  Module Empty("empty_mod", Ctx);
  PreservedAnalyses PA =
      llvm_utils::optimiseModule(&Empty, OptimizationLevel::O2);
  EXPECT_TRUE(PA.areAllPreserved());
  EXPECT_FALSE(verifyModule(Empty, &errs()));
}

TEST(OptimizationPassTest, AggressiveInlinerInlinesHelpersAndSkipsDecls) {
  LLVMContext Ctx;
  auto M = parseAssemblyChecked(Ctx, R"(
    declare i32 @ext_decl(i32)

    define internal i32 @helper(i32 %x) {
    entry:
      %r = add i32 %x, 7
      ret i32 %r
    }

    define i32 @rec(i32 %n) {
    entry:
      %c = icmp sle i32 %n, 0
      br i1 %c, label %done, label %step
    step:
      %n1 = sub i32 %n, 1
      %v = call i32 @rec(i32 %n1)
      ret i32 %v
    done:
      ret i32 0
    }

    define i32 @caller(i32 %a) {
    entry:
      %e = call i32 @ext_decl(i32 %a)
      %h = call i32 @helper(i32 %e)
      ret i32 %h
    }
  )",
                                "aggressive-inliner-test.ll");

  std::unique_ptr<ModulePass> Pass(createAggressiveInlinerPass());
  ASSERT_NE(Pass, nullptr);
  bool Changed = Pass->runOnModule(*M);
  EXPECT_TRUE(Changed);
  EXPECT_FALSE(verifyModule(*M, &errs()));

  Function *Caller = M->getFunction("caller");
  ASSERT_NE(Caller, nullptr);
  bool SawExtDecl = false;
  bool SawHelperCall = false;
  for (Instruction &I : instructions(Caller)) {
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (Function *Callee = CI->getCalledFunction()) {
        if (Callee->getName() == "ext_decl")
          SawExtDecl = true;
        if (Callee->getName() == "helper")
          SawHelperCall = true;
      }
    }
  }
  EXPECT_TRUE(SawExtDecl);
  EXPECT_FALSE(SawHelperCall);
}

TEST(OptimizationPassTest, SWPrefetchingPassInsertsPrefetchesAndVerifies) {
  ensurePassesInitialized();
  auto SavedMode = PrefetchDistanceProviderMode.getValue();
  std::vector<std::string> SavedDist(LBR_dist.begin(), LBR_dist.end());
  PrefetchDistanceProviderMode = PrefetchDistanceProvider::LBR;
  LBR_dist.clear();
  LBR_dist.push_back("32");

  LLVMContext Ctx;
  auto M = parseAssemblyChecked(Ctx, R"(
    define i64 @indirect_loop(i64* %a, i64* %idx, i64 %n) {
    entry:
      br label %loop
    loop:
      %iv = phi i64 [ 0, %entry ], [ %next, %loop ]
      %sum = phi i64 [ 0, %entry ], [ %sum2, %loop ]
      %p1 = getelementptr inbounds i64, i64* %idx, i64 %iv
      %l1 = load i64, i64* %p1, align 8
      %p2 = getelementptr inbounds i64, i64* %a, i64 %l1
      %l2 = load i64, i64* %p2, align 8
      %p3 = getelementptr inbounds i64, i64* %a, i64 %l1
      %l3 = load i64, i64* %p3, align 8
      %sum1 = add i64 %sum, %l2
      %sum2 = add i64 %sum1, %l3
      %next = add i64 %iv, 1
      %cond = icmp slt i64 %next, %n
      br i1 %cond, label %loop, label %exit
    exit:
      ret i64 %sum2
    }
  )",
                                "prefetch-test.ll");

  legacy::PassManager PM;
  PM.add(new SWPrefetchingLLVMPass());
  PM.run(*M);

  PrefetchDistanceProviderMode = SavedMode;
  LBR_dist.clear();
  for (const std::string &D : SavedDist)
    LBR_dist.push_back(D);

  EXPECT_FALSE(verifyModule(*M, &errs()));

  Function *F = M->getFunction("indirect_loop");
  ASSERT_NE(F, nullptr);
  unsigned PrefetchCount = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *II = dyn_cast<IntrinsicInst>(&I))
      if (II->getIntrinsicID() == Intrinsic::prefetch)
        ++PrefetchCount;
  }
  EXPECT_GE(PrefetchCount, 1u);
}

TEST(OptimizationPassTest, ScalarDSEPassSameBaseAndDistinctAllocaOverwrites) {
  LLVMContext Ctx;
  auto M = parseAssemblyChecked(Ctx, R"(
    define i32 @dse_test(i1 %cond) {
    entry:
      %buf = alloca [4 x i32], align 8
      %other = alloca i32, align 4
      %p0 = getelementptr inbounds [4 x i32], [4 x i32]* %buf, i32 0, i32 0
      %p1 = getelementptr inbounds [4 x i32], [4 x i32]* %buf, i32 0, i32 1
      %p2 = getelementptr inbounds [4 x i32], [4 x i32]* %buf, i32 0, i32 2
      %p0_64 = bitcast i32* %p0 to i64*
      store i32 1, i32* %p0, align 4
      store i32 2, i32* %p1, align 4
      store i32 3, i32* %p2, align 4
      store i32 77, i32* %other, align 4
      br i1 %cond, label %left, label %right
    left:
      store i32 10, i32* %p0, align 4
      br label %join
    right:
      store i32 20, i32* %p0, align 4
      br label %join
    join:
      store i64 999, i64* %p0_64, align 8
      %v0 = load i32, i32* %p0, align 4
      %v2 = load i32, i32* %p2, align 4
      %vo = load i32, i32* %other, align 4
      %s1 = add i32 %v0, %v2
      %s2 = add i32 %s1, %vo
      ret i32 %s2
    }
  )",
                                "scalar-dse-test.ll");

  NewPMManagers PM;
  Function *F = M->getFunction("dse_test");
  ASSERT_NE(F, nullptr);
  DSEPass Pass;
  Pass.run(*F, PM.FAM);

  EXPECT_FALSE(verifyFunction(*F, &errs()));

  unsigned RemainingStores = 0;
  bool KeptP2Store = false;
  bool KeptOtherStore = false;
  bool KeptI64Store = false;
  for (Instruction &I : instructions(F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      ++RemainingStores;
      if (auto *CI = dyn_cast<ConstantInt>(SI->getValueOperand())) {
        if (CI->getZExtValue() == 3)
          KeptP2Store = true;
        if (CI->getZExtValue() == 77)
          KeptOtherStore = true;
        if (CI->getZExtValue() == 999)
          KeptI64Store = true;
      }
    }
  }
  // All i32 stores to p0 and p1 are completely overwritten by store i64 999,
  // while p2 (offset 8) and %other (distinct alloca) must survive.
  EXPECT_EQ(RemainingStores, 3u);
  EXPECT_TRUE(KeptP2Store);
  EXPECT_TRUE(KeptOtherStore);
  EXPECT_TRUE(KeptI64Store);
}

TEST(OptimizationPassTest, ScalarGVNPassRedundancyAndDeadBlockElimination) {
  LLVMContext Ctx;
  auto M = parseAssemblyChecked(Ctx, R"(
    define i32 @gvn_test(i32 %x, i32 %y) {
    entry:
      %a = add i32 %x, %y
      %always = icmp eq i32 %x, %x
      br i1 %always, label %live, label %dead
    live:
      %b = add i32 %x, %y
      br label %merge
    dead:
      %c = mul i32 %x, %y
      br label %merge
    merge:
      %p = phi i32 [ %b, %live ], [ %c, %dead ]
      %res = add i32 %a, %p
      ret i32 %res
    }
  )",
                                "scalar-gvn-test.ll");

  NewPMManagers PM;
  Function *F = M->getFunction("gvn_test");
  ASSERT_NE(F, nullptr);
  GVNPass Pass;
  Pass.run(*F, PM.FAM);

  EXPECT_FALSE(verifyFunction(*F, &errs()));
  // Redundant %b = add %x, %y should be eliminated and %p folded to %a.
  unsigned AddCount = 0;
  for (Instruction &I : instructions(F))
    if (I.getOpcode() == Instruction::Add)
      ++AddCount;
  EXPECT_EQ(AddCount, 2u);
}

TEST(OptimizationPassTest, ScalarLICMPassHoistsSinksAndUpdatesPopulatedSCEV) {
  LLVMContext Ctx;
  auto M = parseAssemblyChecked(Ctx, R"(
    define i32 @licm_test(i32 %n, i32 %k) {
    entry:
      br label %pre
    pre:
      br label %hdr
    hdr:
      %iv = phi i32 [ 0, %pre ], [ %next, %hdr ]
      %sum = phi i32 [ 0, %pre ], [ %sum2, %hdr ]
      %inv1 = mul i32 %k, 3
      %inv2 = add i32 %inv1, %n
      %sum2 = add i32 %sum, %inv2
      %sinkable = xor i32 %sum2, 42
      %next = add i32 %iv, 1
      %cond = icmp slt i32 %next, %n
      br i1 %cond, label %hdr, label %exit
    exit:
      %out = phi i32 [ %sinkable, %hdr ]
      ret i32 %out
    }
  )",
                                "scalar-licm-test.ll");

  NewPMManagers PM;
  Function *F = M->getFunction("licm_test");
  ASSERT_NE(F, nullptr);

  // Populate ScalarEvolution caches BEFORE running LICM to directly test our
  // batched hasValueHandle()-guided SCEV invalidation.
  auto &SE = PM.FAM.getResult<ScalarEvolutionAnalysis>(*F);
  auto &LI = PM.FAM.getResult<LoopAnalysis>(*F);
  Loop *L = LI.getLoopFor(&*std::next(F->begin(), 2));
  ASSERT_NE(L, nullptr);
  Instruction *Inv1 = nullptr;
  Instruction *Inv2 = nullptr;
  for (Instruction &I : instructions(F)) {
    if (I.getName() == "inv1")
      Inv1 = &I;
    else if (I.getName() == "inv2")
      Inv2 = &I;
    if (SE.isSCEVable(I.getType()))
      (void)SE.getSCEV(&I);
  }
  ASSERT_NE(Inv1, nullptr);
  ASSERT_NE(Inv2, nullptr);
  EXPECT_TRUE(Inv1->hasValueHandle());
  EXPECT_TRUE(Inv2->hasValueHandle());

  FunctionPassManager FPM;
  FPM.addPass(createFunctionToLoopPassAdaptor(LICMPass(), /*UseMemorySSA=*/true));
  FPM.run(*F, PM.FAM);

  EXPECT_FALSE(verifyFunction(*F, &errs()));

  BasicBlock *Pre = L->getLoopPreheader();
  ASSERT_NE(Pre, nullptr);
  EXPECT_EQ(Inv1->getParent(), Pre);
  EXPECT_EQ(Inv2->getParent(), Pre);

  // Verify SCEV remains valid and reflects the hoisted loop-invariant status.
  const SCEV *SInv2 = SE.getSCEV(Inv2);
  EXPECT_TRUE(SE.isLoopInvariant(SInv2, L));

  // Verify %sinkable was sunk out of the loop header.
  bool FoundXorInExit = false;
  for (Instruction &I : *L->getExitBlock())
    if (I.getOpcode() == Instruction::Xor)
      FoundXorInExit = true;
  EXPECT_TRUE(FoundXorInExit);
}

TEST(OptimizationPassTest, LLPEShadowValueDenseMapHashingAndEquality) {
  LLVMContext Ctx;
  auto *I32 = Type::getInt32Ty(Ctx);
  DenseMap<ShadowValue, int> Map;

  std::vector<ShadowValue> Keys = {
      ShadowValue::getPtrIdx(0, 0),
      ShadowValue::getPtrIdx(0, 1),
      ShadowValue::getPtrIdx(0, 2),
      ShadowValue::getPtrIdx(1, 0),
      ShadowValue::getPtrIdx(2, 1),
      ShadowValue::getFdIdx(0),
      ShadowValue::getFdIdx(1),
      ShadowValue::getInt(I32, 0),
      ShadowValue::getInt(I32, 42),
      ShadowValue::getInt(I32, 99),
  };

  std::set<unsigned> DistinctHashes;
  for (size_t i = 0; i < Keys.size(); ++i) {
    Map[Keys[i]] = static_cast<int>(i + 100);
    DistinctHashes.insert(DenseMapInfo<ShadowValue>::getHashValue(Keys[i]));
  }
  EXPECT_EQ(Map.size(), Keys.size());
  // Ensure distinct keys do not collapse to a single hash bucket.
  EXPECT_GE(DistinctHashes.size(), Keys.size() - 1);
  for (size_t i = 0; i < Keys.size(); ++i)
    EXPECT_EQ(Map[Keys[i]], static_cast<int>(i + 100));
}

TEST(OptimizationPassTest, LLPEAnalysisCommitAndPersistPrinter) {
  ensurePassesInitialized();
  LLVMContext Ctx;
  auto M = parseAssemblyChecked(Ctx, R"(
    target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"

    @const_tbl = internal constant [4 x i8] c"\05\0A\0F\14"
    @const_fp = internal constant double 2.500000e+00

    declare i8* @malloc(i64)
    declare void @use_ptr(i32*)

    define i32 @main(i32 %argc, i8** %argv) {
    entry:
      %dead_alloca = alloca i32, align 4
      store i32 123, i32* %dead_alloca, align 4
      %live_alloca = alloca i32, align 4
      store i32 7, i32* %live_alloca, align 4
      %fp = load double, double* @const_fp, align 8
      %fpi = fptosi double %fp to i32
      br label %loop

    loop:
      %i = phi i32 [ 0, %entry ], [ %next, %latch ]
      %acc = phi i32 [ %fpi, %entry ], [ %acc2, %latch ]
      %rt = icmp sgt i32 %argc, 1
      br i1 %rt, label %then, label %else

    then:
      %idx = and i32 %i, 3
      %tp = getelementptr inbounds [4 x i8], [4 x i8]* @const_tbl, i32 0, i32 %idx
      %tb = load i8, i8* %tp, align 1
      %tz = zext i8 %tb to i32
      store i32 %tz, i32* %live_alloca, align 4
      br label %latch

    else:
      store i32 3, i32* %live_alloca, align 4
      br label %latch

    latch:
      %lv = load i32, i32* %live_alloca, align 4
      %acc2 = add i32 %acc, %lv
      %next = add i32 %i, 1
      %done = icmp slt i32 %next, 6
      br i1 %done, label %loop, label %exit

    exit:
      %res = phi i32 [ %acc2, %latch ]
      call void @use_ptr(i32* %live_alloca)
      ret i32 %res
    }
  )",
                                "llpe-test.ll");

  // 1. Verify PersistPrinter output matches llvm::raw_string_ostream byte-for-byte.
  {
    PersistPrinter *PP = getPersistPrinter(M.get());
    ASSERT_NE(PP, nullptr);
    Function *Main = M->getFunction("main");
    ASSERT_NE(Main, nullptr);
    DenseMap<const Value *, std::string> Full, Brief;
    getInstructionsText(PP, Main, Full, Brief);
    for (Instruction &I : instructions(Main)) {
      std::string Expected;
      raw_string_ostream OS(Expected);
      OS << I;
      OS.flush();
      EXPECT_EQ(Full[&I], Expected);
      EXPECT_FALSE(Brief[&I].empty());
    }
    DenseMap<const GlobalVariable *, std::string> GVFull, GVBrief;
    getGVText(PP, M.get(), GVFull, GVBrief);
    for (GlobalVariable &GV : M->globals()) {
      std::string Expected;
      raw_string_ostream OS(Expected);
      OS << GV;
      OS.flush();
      EXPECT_EQ(GVFull[&GV], Expected);
      EXPECT_FALSE(GVBrief[&GV].empty());
    }
    delete PP;
  }

  // 2. Run LLPE Analysis + Commit (exercises DIE-eliminated stack allocas,
  // ConstantDataArray + ConstantFP reads, CoW stores, and PostCommit).
  legacy::PassManager PM;
  PM.add(new LLPEAnalysisPass());
  const PassInfo *PI =
      PassRegistry::getPassRegistry()->getPassInfo(StringRef("llpe"));
  ASSERT_NE(PI, nullptr);
  PM.add(PI->createPass());
  PM.run(*M);

  EXPECT_FALSE(verifyModule(*M, &errs()));
}
