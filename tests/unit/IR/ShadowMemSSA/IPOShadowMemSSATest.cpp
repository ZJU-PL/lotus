#include "IR/ShadowMemSSA/ShadowMemSSA.h"
#include "Optimization/IPO/IPDeadStoreElimination.h"
#include "Optimization/IPO/IPRedundantLoadElimination.h"
#include "Optimization/IPO/IPStoreSinking.h"
#include "Optimization/IPO/IPStoreToLoadForwarding.h"
#include "TestUtils/LLVMHelpers.h"

#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Pass.h"

#include <gtest/gtest.h>

using namespace llvm;
using namespace lotus::unittest;
using namespace previrt::analysis;
using namespace previrt::transforms;

namespace {

class DummyModulePass final : public ModulePass {
public:
  static char ID;

  DummyModulePass() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    (void)M;
    return false;
  }
};

char DummyModulePass::ID = 0;

std::unique_ptr<Module> parseTestModule(LLVMContext &Context, StringRef IR) {
  return parseAssemblyChecked(Context, IR.str(), "ipo-memoryssa-test.ll");
}

} // namespace

TEST(IPOShadowMemSSATest, ShadowMemSSACallsManagerTracksInvokeCallsites) {
  LLVMContext Context;
  auto Module = parseTestModule(Context, R"(
    declare i32 @__gxx_personality_v0(...)
    declare void @callee(i8*)
    declare i32 @shadow.mem.arg.mod(i32, i32, i32, i8*)

    @glob = global i8 0

    define void @caller(i8* %p) personality i32 (...)* @__gxx_personality_v0 {
    entry:
      %m0 = call i32 @shadow.mem.arg.mod(i32 7, i32 11, i32 0, i8* @glob)
      invoke void @callee(i8* %p) to label %cont unwind label %lpad

    cont:
      ret void

    lpad:
      landingpad { i8*, i32 } cleanup
      ret void
    }
  )");

  DummyModulePass Pass;
  ShadowMemSSACallsManager Manager(*Module, Pass, false);
  Function *Caller = Module->getFunction("caller");
  ASSERT_NE(Caller, nullptr);

  CallBase *Invoke = nullptr;
  for (Instruction &Inst : instructions(Caller)) {
    if (auto *CB = dyn_cast<CallBase>(&Inst)) {
      if (CB->getCalledFunction() &&
          CB->getCalledFunction()->getName() == "callee") {
        Invoke = CB;
        break;
      }
    }
  }

  ASSERT_NE(Invoke, nullptr);
  const ShadowMemSSACallSite *CallSite = Manager.getCallSite(Invoke);
  ASSERT_NE(CallSite, nullptr);
  ASSERT_EQ(CallSite->numParams(), 1u);
  EXPECT_TRUE(CallSite->isMod(0));
}

TEST(IPOShadowMemSSATest, StoreToLoadForwardingFollowsFunOutBackToInFormal) {
  LLVMContext Context;
  auto Module = parseTestModule(Context, R"(
    declare i32 @shadow.mem.store(i32, i32, i8*)
    declare void @shadow.mem.load(i32, i32, i8*)
    declare i32 @shadow.mem.arg.mod(i32, i32, i32, i8*)
    declare i32 @shadow.mem.arg.init(i32, i8*)
    declare void @shadow.mem.in(i32, i32, i32, i8*)
    declare void @shadow.mem.out(i32, i32, i32, i8*)

    @glob = global i32 0

    define void @callee() {
    entry:
      %init = call i32 @shadow.mem.arg.init(i32 0, i8* bitcast (i32* @glob to i8*))
      %mem1 = call i32 @shadow.mem.store(i32 0, i32 %init, i8* bitcast (i32* @glob to i8*))
      store i32 42, i32* @glob, align 4
      br label %exit

    exit:
      call void @shadow.mem.in(i32 0, i32 %init, i32 0, i8* bitcast (i32* @glob to i8*))
      call void @shadow.mem.out(i32 0, i32 %mem1, i32 0, i8* bitcast (i32* @glob to i8*))
      ret void
    }

    define i32 @caller() {
    entry:
      %mem.after = call i32 @shadow.mem.arg.mod(i32 0, i32 5, i32 0, i8* bitcast (i32* @glob to i8*))
      call void @callee()
      call void @shadow.mem.load(i32 0, i32 %mem.after, i8* bitcast (i32* @glob to i8*))
      %load = load i32, i32* @glob, align 4
      ret i32 %load
    }
  )");

  auto *Forward = createIPStoreToLoadForwardingPass();
  ASSERT_NE(Forward, nullptr);
  bool Changed = Forward->runOnModule(*Module);
  delete Forward;

  EXPECT_TRUE(Changed);
  Function *Caller = Module->getFunction("caller");
  ASSERT_NE(Caller, nullptr);
  auto *Ret = dyn_cast<ReturnInst>(Caller->getEntryBlock().getTerminator());
  ASSERT_NE(Ret, nullptr);
  auto *ReturnedConst = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(ReturnedConst, nullptr);
  EXPECT_EQ(ReturnedConst->getSExtValue(), 42);
}

TEST(IPOShadowMemSSATest, StoreSinkingDoesNotTreatBenignPointerOperandUseAsHazard) {
  LLVMContext Context;
  auto Module = parseTestModule(Context, R"(
    declare i32 @shadow.mem.store(i32, i32, i8*)
    declare void @shadow.mem.load(i32, i32, i8*)

    @glob = global i32 0

    define void @test() {
    entry:
      %m1 = call i32 @shadow.mem.store(i32 0, i32 1, i8* bitcast (i32* @glob to i8*))
      store i32 7, i32* @glob, align 4
      %cmp = icmp eq i32* @glob, null
      call void @shadow.mem.load(i32 0, i32 %m1, i8* bitcast (i32* @glob to i8*))
      %v = load i32, i32* @glob, align 4
      %cmp.i32 = zext i1 %cmp to i32
      %use = add i32 %v, %cmp.i32
      call void asm sideeffect "", "r"(i32 %use)
      ret void
    }
  )");

  Function *Test = Module->getFunction("test");
  ASSERT_NE(Test, nullptr);
  StoreInst *StoreBefore = nullptr;
  ICmpInst *Cmp = nullptr;
  LoadInst *Load = nullptr;
  for (Instruction &Inst : instructions(Test)) {
    if (!StoreBefore) {
      StoreBefore = dyn_cast<StoreInst>(&Inst);
    }
    if (!Cmp) {
      Cmp = dyn_cast<ICmpInst>(&Inst);
    }
    if (auto *LI = dyn_cast<LoadInst>(&Inst)) {
      Load = LI;
      break;
    }
  }
  ASSERT_NE(StoreBefore, nullptr);
  ASSERT_NE(Cmp, nullptr);
  ASSERT_NE(Load, nullptr);
  EXPECT_TRUE(StoreBefore->comesBefore(Cmp));
  EXPECT_TRUE(StoreBefore->comesBefore(Load));

  auto *Sink = createIPStoreSinkingPass();
  ASSERT_NE(Sink, nullptr);
  bool Changed = Sink->runOnModule(*Module);
  delete Sink;

  EXPECT_TRUE(Changed);

  StoreInst *StoreAfter = nullptr;
  ICmpInst *CmpAfter = nullptr;
  LoadInst *LoadAfter = nullptr;
  for (Instruction &Inst : instructions(Test)) {
    if (!CmpAfter) {
      CmpAfter = dyn_cast<ICmpInst>(&Inst);
    }
    if (auto *LI = dyn_cast<LoadInst>(&Inst)) {
      LoadAfter = LI;
      break;
    }
    if (auto *SI = dyn_cast<StoreInst>(&Inst)) {
      StoreAfter = SI;
    }
  }

  ASSERT_NE(StoreAfter, nullptr);
  ASSERT_NE(CmpAfter, nullptr);
  ASSERT_NE(LoadAfter, nullptr);
  EXPECT_TRUE(CmpAfter->comesBefore(StoreAfter));
  EXPECT_TRUE(StoreAfter->comesBefore(LoadAfter));
}

TEST(IPOShadowMemSSATest, DeadStoreEliminationTerminatesOnDeadCyclesAndKeepsLive) {
  LLVMContext Context;
  auto Module = parseTestModule(Context, R"(
    declare i32 @shadow.mem.store(i32, i32, i8*)
    declare void @shadow.mem.load(i32, i32, i8*)

    @dead_glob = global i32 0
    @live_glob = global i32 0

    define i32 @main(i1 %cond) {
    entry:
      %m_dead = call i32 @shadow.mem.store(i32 1, i32 0, i8* bitcast (i32* @dead_glob to i8*))
      store i32 11, i32* @dead_glob, align 4
      %m_live = call i32 @shadow.mem.store(i32 2, i32 0, i8* bitcast (i32* @live_glob to i8*))
      store i32 22, i32* @live_glob, align 4
      br label %loop

    loop:
      %dead_phi = phi i32 [ %m_dead, %entry ], [ %dead_phi, %loop ]
      br i1 %cond, label %loop, label %exit

    exit:
      call void @shadow.mem.load(i32 2, i32 %m_live, i8* bitcast (i32* @live_glob to i8*))
      %v = load i32, i32* @live_glob, align 4
      ret i32 %v
    }
  )");

  auto *DSE = createIPDeadStoreEliminationPass();
  ASSERT_NE(DSE, nullptr);
  bool Changed = DSE->runOnModule(*Module);
  delete DSE;

  EXPECT_TRUE(Changed);
  EXPECT_FALSE(verifyModule(*Module, &errs()));

  Function *Main = Module->getFunction("main");
  ASSERT_NE(Main, nullptr);
  unsigned DeadStores = 0;
  unsigned LiveStores = 0;
  for (Instruction &I : instructions(Main)) {
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      if (SI->getPointerOperand() == Module->getNamedGlobal("dead_glob"))
        ++DeadStores;
      else if (SI->getPointerOperand() == Module->getNamedGlobal("live_glob"))
        ++LiveStores;
    }
  }
  EXPECT_EQ(DeadStores, 0u);
  EXPECT_EQ(LiveStores, 1u);
}

TEST(IPOShadowMemSSATest, RedundantLoadEliminationDeduplicatesAndRespectsAtomic) {
  LLVMContext Context;
  auto Module = parseTestModule(Context, R"(
    declare void @shadow.mem.load(i32, i32, i8*)

    @g = global i32 0

    define i32 @dedup_plain() {
    entry:
      call void @shadow.mem.load(i32 1, i32 5, i8* bitcast (i32* @g to i8*))
      %a = load i32, i32* @g, align 4
      call void @shadow.mem.load(i32 1, i32 5, i8* bitcast (i32* @g to i8*))
      %b = load i32, i32* @g, align 4
      %sum = add i32 %a, %b
      ret i32 %sum
    }

    define i32 @respect_ordered_atomic() {
    entry:
      call void @shadow.mem.load(i32 1, i32 5, i8* bitcast (i32* @g to i8*))
      %a = load i32, i32* @g, align 4
      %atom = load atomic i32, i32* @g seq_cst, align 4
      call void @shadow.mem.load(i32 1, i32 5, i8* bitcast (i32* @g to i8*))
      %b = load i32, i32* @g, align 4
      %s1 = add i32 %a, %atom
      %s2 = add i32 %s1, %b
      ret i32 %s2
    }
  )");

  auto *RLE = createIPRedundantLoadEliminationPass();
  ASSERT_NE(RLE, nullptr);
  bool Changed = RLE->runOnModule(*Module);
  delete RLE;

  EXPECT_TRUE(Changed);
  EXPECT_FALSE(verifyModule(*Module, &errs()));

  auto countLoads = [](Function *F) {
    unsigned Count = 0;
    for (Instruction &I : instructions(F))
      if (isa<LoadInst>(&I))
        ++Count;
    return Count;
  };
  EXPECT_EQ(countLoads(Module->getFunction("dedup_plain")), 1u);
  EXPECT_EQ(countLoads(Module->getFunction("respect_ordered_atomic")), 3u);
}

TEST(IPOShadowMemSSATest, StoreSinkingCascadesUnblockedStoresAndStopsAtBarrier) {
  LLVMContext Context;
  auto Module = parseTestModule(Context, R"(
    declare i32 @shadow.mem.store(i32, i32, i8*)
    declare void @shadow.mem.load(i32, i32, i8*)

    @g1 = global i32 0
    @g2 = global i32 0

    define i32 @cascade(i32 %x) {
    entry:
      %s1 = call i32 @shadow.mem.store(i32 1, i32 0, i8* bitcast (i32* @g1 to i8*))
      store i32 10, i32* @g1, align 4
      %alu1 = add i32 %x, 1
      %s2 = call i32 @shadow.mem.store(i32 1, i32 %s1, i8* bitcast (i32* @g1 to i8*))
      store i32 20, i32* @g1, align 4
      %alu2 = add i32 %alu1, 2
      call void @shadow.mem.load(i32 1, i32 %s2, i8* bitcast (i32* @g1 to i8*))
      %v1 = load i32, i32* @g1, align 4
      %res = add i32 %alu2, %v1
      ret i32 %res
    }

    define i32 @blocked_by_load(i32 %x) {
    entry:
      %s = call i32 @shadow.mem.store(i32 2, i32 0, i8* bitcast (i32* @g2 to i8*))
      store i32 30, i32* @g2, align 4
      %barrier = load i32, i32* @g1, align 4
      call void @shadow.mem.load(i32 2, i32 %s, i8* bitcast (i32* @g2 to i8*))
      %v2 = load i32, i32* @g2, align 4
      %r = add i32 %barrier, %v2
      ret i32 %r
    }
  )");

  auto *Sink = createIPStoreSinkingPass();
  ASSERT_NE(Sink, nullptr);
  bool Changed = Sink->runOnModule(*Module);
  delete Sink;

  EXPECT_TRUE(Changed);
  EXPECT_FALSE(verifyModule(*Module, &errs()));

  Function *Cascade = Module->getFunction("cascade");
  ASSERT_NE(Cascade, nullptr);
  Instruction *Alu2 = nullptr;
  StoreInst *St10 = nullptr;
  StoreInst *St20 = nullptr;
  for (Instruction &I : instructions(Cascade)) {
    if (I.getName() == "alu2")
      Alu2 = &I;
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      if (auto *CI = dyn_cast<ConstantInt>(SI->getValueOperand())) {
        if (CI->getZExtValue() == 10)
          St10 = SI;
        else if (CI->getZExtValue() == 20)
          St20 = SI;
      }
    }
  }
  ASSERT_NE(Alu2, nullptr);
  ASSERT_NE(St10, nullptr);
  ASSERT_NE(St20, nullptr);
  // Chained stores should both sink past %alu2 while preserving relative order.
  EXPECT_TRUE(Alu2->comesBefore(St10));
  EXPECT_TRUE(St10->comesBefore(St20));

  // Store in blocked_by_load must NOT sink past the intervening %barrier load.
  Function *Blocked = Module->getFunction("blocked_by_load");
  ASSERT_NE(Blocked, nullptr);
  StoreInst *St30 = nullptr;
  Instruction *Barrier = nullptr;
  for (Instruction &I : instructions(Blocked)) {
    if (auto *SI = dyn_cast<StoreInst>(&I))
      St30 = SI;
    if (I.getName() == "barrier")
      Barrier = &I;
  }
  ASSERT_NE(St30, nullptr);
  ASSERT_NE(Barrier, nullptr);
  EXPECT_TRUE(St30->comesBefore(Barrier));
}

TEST(IPOShadowMemSSATest, StoreToLoadForwardingMultipleLoadsFromSameStore) {
  LLVMContext Context;
  auto Module = parseTestModule(Context, R"(
    declare i32 @shadow.mem.store(i32, i32, i8*)
    declare void @shadow.mem.load(i32, i32, i8*)

    @glob = global i32 0

    define i32 @multi_load() {
    entry:
      %m1 = call i32 @shadow.mem.store(i32 0, i32 0, i8* bitcast (i32* @glob to i8*))
      store i32 99, i32* @glob, align 4
      call void @shadow.mem.load(i32 0, i32 %m1, i8* bitcast (i32* @glob to i8*))
      %a = load i32, i32* @glob, align 4
      call void @shadow.mem.load(i32 0, i32 %m1, i8* bitcast (i32* @glob to i8*))
      %b = load i32, i32* @glob, align 4
      %sum = add i32 %a, %b
      ret i32 %sum
    }
  )");

  auto *Forward = createIPStoreToLoadForwardingPass();
  ASSERT_NE(Forward, nullptr);
  bool Changed = Forward->runOnModule(*Module);
  delete Forward;

  EXPECT_TRUE(Changed);
  EXPECT_FALSE(verifyModule(*Module, &errs()));

  Function *F = Module->getFunction("multi_load");
  ASSERT_NE(F, nullptr);
  for (Instruction &I : instructions(F)) {
    if (auto *Add = dyn_cast<BinaryOperator>(&I)) {
      auto *Op0 = dyn_cast<ConstantInt>(Add->getOperand(0));
      auto *Op1 = dyn_cast<ConstantInt>(Add->getOperand(1));
      ASSERT_NE(Op0, nullptr);
      ASSERT_NE(Op1, nullptr);
      EXPECT_EQ(Op0->getSExtValue(), 99);
      EXPECT_EQ(Op1->getSExtValue(), 99);
    }
  }
}
