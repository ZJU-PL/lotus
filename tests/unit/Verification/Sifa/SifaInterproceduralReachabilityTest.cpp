#include "Verification/Sifa/CallGraph.h"
#include "Verification/Sifa/Domain/Core/ReachabilityDomain.h"
#include "Verification/Sifa/Domain/Numeric/IntervalDomain.h"
#include "Verification/Sifa/Domain/Numeric/OctagonDomain.h"
#include "Verification/Sifa/Domain/Symbolic/EqDomain.h"
#include "Verification/Sifa/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Sifa/Fluid/NeverFluid.h"
#include "Verification/Sifa/Interpreter/IcfgInterpreter.h"
#include "Verification/Sifa/Sifa.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Storage/MapBasedStorage.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"

#include "TestUtils/LLVMHelpers.h"
#include <llvm/AsmParser/Parser.h>
#include <llvm/Support/SourceMgr.h>

#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::unittest;

namespace {

template <typename FunctionT>
static auto getBlockByName(FunctionT &F, const char *name) {
  return findBlock(F, name);
}

static const PHINode *getPhiByName(const BasicBlock &BB, const char *name) {
  return findPhi(BB, name);
}

static void expectOctagonPoint(const lotus::sifa::OctagonState &state,
                               const llvm::Value *value, int64_t point) {
  auto it = state.varToIndex().find(value);
  ASSERT_NE(it, state.varToIndex().end());
  const lotus::sifa::OctagonMatrix closed = state.matrix().strongClosure();
  auto lowerConstraint = closed.get(2 * it->second, 2 * it->second + 1);
  auto upperConstraint = closed.get(2 * it->second + 1, 2 * it->second);
  ASSERT_TRUE(lowerConstraint.has_value());
  ASSERT_TRUE(upperConstraint.has_value());
  EXPECT_EQ(-(*lowerConstraint) / 2, point);
  EXPECT_EQ((*upperConstraint) / 2, point);
}

class CountingPassthroughCallSummarizer final
    : public lotus::sifa::ICallSummarizer<bool> {
public:
  explicit CountingPassthroughCallSummarizer(int &calls) : calls_(calls) {}

  bool summarize(const std::string &, const bool &inputAfterCall) override {
    ++calls_;
    return inputAfterCall;
  }

private:
  int &calls_;
};

TEST(SifaInterproceduralReachability, ReachesLoiInsideDirectCallee) {
  const char *ir = R"IR(
    declare void @__VERIFIER_error()

    define void @g() {
    entry:
      call void @__VERIFIER_error()
      ret void
    }

    define void @main() {
    entry:
      call void @g()
      ret void
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SifaInterproceduralReachability");

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(gFn, nullptr);

  llvm::BasicBlock *entry = getBlockByName(*gFn, "entry");
  ASSERT_NE(entry, nullptr);

  EXPECT_TRUE(lotus::sifa::isReachableInterprocedural(*M, mainFn, *gFn, *entry));
}

TEST(SifaInterproceduralReachability, ReachesCalleeFromBranchingCallBlock) {
  const char *ir = R"IR(
    declare void @__VERIFIER_error()
    declare i1 @nd()

    define void @g() {
    entry:
      call void @__VERIFIER_error()
      ret void
    }

    define void @main() {
    entry:
      call void @g()
      %c = call i1 @nd()
      br i1 %c, label %left, label %right

    left:
      ret void

    right:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(gFn, nullptr);

  llvm::BasicBlock *entry = getBlockByName(*gFn, "entry");
  ASSERT_NE(entry, nullptr);

  EXPECT_TRUE(lotus::sifa::isReachableInterprocedural(*M, mainFn, *gFn, *entry));
}

TEST(SifaInterproceduralReachability,
     ReachesLoiThroughIntermediateProcedureWithoutDirectLoi) {
  const char *ir = R"IR(
    declare void @__VERIFIER_error()

    define void @g() {
    entry:
      call void @__VERIFIER_error()
      ret void
    }

    define void @f() {
    entry:
      call void @g()
      ret void
    }

    define void @main() {
    entry:
      call void @f()
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(gFn, nullptr);

  llvm::BasicBlock *entry = getBlockByName(*gFn, "entry");
  ASSERT_NE(entry, nullptr);

  EXPECT_TRUE(lotus::sifa::isReachableInterprocedural(*M, mainFn, *gFn, *entry));
}

TEST(SifaInterproceduralReachability, DetectsUnreachableNoReturnBlocksAsErrorLocations) {
  const char *ir = R"IR(
    declare void @panic() noreturn

    define void @main() {
    entry:
      call void @panic()
      unreachable
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  auto lois = lotus::sifa::CallGraph::gatherErrorLocations(*M);
  ASSERT_EQ(lois.size(), 1u);
  ASSERT_NE(lois.front().first, nullptr);
  ASSERT_NE(lois.front().second, nullptr);
  EXPECT_EQ(lois.front().first->getName(), "main");
  EXPECT_EQ(lois.front().second->getName(), "entry");
}

TEST(SifaInterproceduralReachability, SupportsMultipleInitialProcedures) {
  const char *ir = R"IR(
    declare void @__VERIFIER_error()

    define void @g() {
    entry:
      call void @__VERIFIER_error()
      ret void
    }

    define void @entry1() {
    entry:
      ret void
    }

    define void @entry2() {
    entry:
      call void @g()
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *entry1 = M->getFunction("entry1");
  llvm::Function *entry2 = M->getFunction("entry2");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(entry1, nullptr);
  ASSERT_NE(entry2, nullptr);
  ASSERT_NE(gFn, nullptr);

  llvm::BasicBlock *gEntry = getBlockByName(*gFn, "entry");
  ASSERT_NE(gEntry, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ReachabilityDomain<lotus::sifa::Transition> domain;
  lotus::sifa::NeverFluid<bool> fluid;
  std::vector<lotus::sifa::CallGraph::LOI> lois = {{gFn, gEntry}};
  std::vector<const llvm::Function *> entries = {entry1, entry2};
  lotus::sifa::IcfgInterpreter<bool> icfg(*M, entries, lois, stats, domain,
                                          fluid, true);
  lotus::sifa::MapBasedStorage<const llvm::BasicBlock *, bool> storage;

  icfg.interpret(storage);

  auto it = storage.getMap().find(gEntry);
  ASSERT_NE(it, storage.getMap().end());
  EXPECT_TRUE(it->second);
}

TEST(SifaInterproceduralReachability,
     MergesDirectAndTransitiveCalleeInputsBeforeSingleLoiWrite) {
  const char *ir = R"IR(
    declare void @__VERIFIER_error()

    define void @g() {
    entry:
      call void @__VERIFIER_error()
      ret void
    }

    define void @f() {
    entry:
      call void @g()
      ret void
    }

    define void @main() {
    entry:
      call void @g()
      call void @f()
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(gFn, nullptr);

  llvm::BasicBlock *gEntry = getBlockByName(*gFn, "entry");
  ASSERT_NE(gEntry, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ReachabilityDomain<lotus::sifa::Transition> domain;
  lotus::sifa::NeverFluid<bool> fluid;
  std::vector<lotus::sifa::CallGraph::LOI> lois = {{gFn, gEntry}};
  std::vector<const llvm::Function *> entries = {mainFn};
  lotus::sifa::IcfgInterpreter<bool> icfg(*M, entries, lois, stats, domain,
                                          fluid, true);
  lotus::sifa::MapBasedStorage<const llvm::BasicBlock *, bool> storage;

  EXPECT_NO_THROW(icfg.interpret(storage));

  auto it = storage.getMap().find(gEntry);
  ASSERT_NE(it, storage.getMap().end());
  EXPECT_TRUE(it->second);
}

TEST(SifaInterproceduralReachability,
     PublicGenericApiSupportsInterproceduralIntervalQueries) {
  const char *ir = R"IR(
    define void @g() {
    entry:
      ret void
    }

    define void @main() {
    entry:
      call void @g()
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(gFn, nullptr);

  llvm::BasicBlock *gEntry = getBlockByName(*gFn, "entry");
  ASSERT_NE(gEntry, nullptr);

  lotus::sifa::IntervalDomain domain(nullptr, nullptr);
  lotus::sifa::IntervalState result =
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
          *M, mainFn, *gFn, *gEntry, lotus::sifa::IntervalState{}, domain);

  EXPECT_FALSE(result.isBottom());
}

TEST(SifaInterproceduralReachability,
     NativeDomainsPropagateCallArgumentsAndReturnsInterprocedurally) {
  const char *ir = R"IR(
    define i32 @callee(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @main() {
    entry:
      %res = call i32 @callee(i32 41)
      br label %target

    target:
      %phi = phi i32 [ %res, %entry ]
      ret i32 %phi
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  ASSERT_NE(mainFn, nullptr);
  llvm::BasicBlock *target = getBlockByName(*mainFn, "target");
  ASSERT_NE(target, nullptr);
  const llvm::PHINode *phi = getPhiByName(*target, "phi");
  ASSERT_NE(phi, nullptr);

  lotus::sifa::IntervalDomain intervalDomain(nullptr, nullptr);
  lotus::sifa::IntervalState intervalResult =
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
          *M, mainFn, *mainFn, *target, lotus::sifa::IntervalState{},
          intervalDomain);
  auto interval = intervalResult.get(phi);
  ASSERT_TRUE(interval.has_value());
  EXPECT_EQ(*interval, lotus::sifa::Interval::point(41));

  lotus::sifa::ExplicitValueDomain explicitDomain(nullptr, nullptr);
  lotus::sifa::ExplicitValueState explicitResult =
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::ExplicitValueState>(
          *M, mainFn, *mainFn, *target, lotus::sifa::ExplicitValueState{},
          explicitDomain);
  auto explicitValue = explicitResult.get(phi);
  ASSERT_TRUE(explicitValue.has_value());
  ASSERT_TRUE(explicitValue->value.has_value());
  EXPECT_EQ(*explicitValue->value, 41);

  lotus::sifa::EqDomain eqDomain(nullptr, nullptr);
  lotus::sifa::EqState eqResult =
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::EqState>(
          *M, mainFn, *mainFn, *target, lotus::sifa::EqState{}, eqDomain);
  EXPECT_EQ(eqResult.find(phi),
            eqResult.find(llvm::ConstantInt::get(phi->getType(), 41, true)));

  lotus::sifa::OctagonDomain octagonDomain(nullptr, nullptr);
  lotus::sifa::OctagonState octagonResult =
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::OctagonState>(
          *M, mainFn, *mainFn, *target, lotus::sifa::OctagonState{},
          octagonDomain);
  expectOctagonPoint(octagonResult, phi, 41);
}

TEST(SifaInterproceduralReachability,
     InsertsBottomForRequestedButUnreachableLocations) {
  const char *ir = R"IR(
    define void @g() {
    entry:
      ret void
    }

    define void @main() {
    entry:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(gFn, nullptr);

  llvm::BasicBlock *gEntry = getBlockByName(*gFn, "entry");
  ASSERT_NE(gEntry, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ReachabilityDomain<lotus::sifa::Transition> domain;
  lotus::sifa::NeverFluid<bool> fluid;
  std::vector<lotus::sifa::CallGraph::LOI> lois = {{gFn, gEntry}};
  lotus::sifa::IcfgInterpreter<bool> icfg(*M, mainFn, lois, stats, domain,
                                          fluid, true);
  lotus::sifa::MapBasedStorage<const llvm::BasicBlock *, bool> storage;

  icfg.interpret(storage);

  auto it = storage.getMap().find(gEntry);
  ASSERT_NE(it, storage.getMap().end());
  EXPECT_FALSE(it->second);
}

TEST(SifaInterproceduralReachability,
     AllowsCustomCallSummarizerPolicyInIcfgInterpreter) {
  const char *ir = R"IR(
    define void @g() {
    entry:
      ret void
    }

    define void @main() {
    entry:
      call void @g()
      br label %target

    target:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *gFn = M->getFunction("g");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(gFn, nullptr);
  llvm::BasicBlock *target = getBlockByName(*mainFn, "target");
  llvm::BasicBlock *gEntry = getBlockByName(*gFn, "entry");
  ASSERT_NE(target, nullptr);
  ASSERT_NE(gEntry, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ReachabilityDomain<lotus::sifa::Transition> domain;
  lotus::sifa::NeverFluid<bool> fluid;
  std::vector<lotus::sifa::CallGraph::LOI> lois = {{mainFn, target},
                                                   {gFn, gEntry}};
  lotus::sifa::IcfgInterpreter<bool> icfg(*M, mainFn, lois, stats, domain,
                                          fluid, true);
  int callSummaryApplications = 0;
  icfg.setCallSummarizerFactory(
      [&callSummaryApplications](
          lotus::sifa::DagInterpreter<lotus::sifa::Transition, bool> &) {
        return std::unique_ptr<lotus::sifa::ICallSummarizer<bool>>(
            new CountingPassthroughCallSummarizer(callSummaryApplications));
      });
  lotus::sifa::MapBasedStorage<const llvm::BasicBlock *, bool> storage;

  icfg.interpret(storage);

  auto it = storage.getMap().find(target);
  ASSERT_NE(it, storage.getMap().end());
  EXPECT_TRUE(it->second);
  EXPECT_GE(callSummaryApplications, 1);
}

TEST(SifaInterproceduralReachability,
     AnalyzeInterproceduralToReturnAndDomainPostReturnSoundness) {
  const char *ir = R"IR(
    @g = global i32 5

    define i32 @leaf(i32 %x) {
    entry:
      %t = add i32 %x, 1
      ret i32 %t
    }

    define i32 @mid(i32 %a) {
    entry:
      %r = call i32 @leaf(i32 %a)
      %u = add i32 %r, 2
      ret i32 %u
    }

    define i32 @main() {
    entry:
      %m = call i32 @mid(i32 10)
      ret i32 %m
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "InterprocReturnAndSoundness");
  llvm::Function *mainFn = getFunctionChecked(*M, "main");
  llvm::Function *midFn = getFunctionChecked(*M, "mid");
  llvm::GlobalVariable *gVar = M->getGlobalVariable("g");
  ASSERT_NE(gVar, nullptr);

  // Nested call summary propagation through mid -> leaf -> main return.
  lotus::sifa::IntervalDomain ivDom(nullptr, nullptr);
  auto ivOut = lotus::sifa::analyzeInterproceduralToReturn<
      lotus::sifa::IntervalState>(*M, mainFn, *mainFn,
                                  lotus::sifa::IntervalState(false), ivDom);
  EXPECT_FALSE(ivOut.isBottom());
  const llvm::Instruction *callInMain = &*mainFn->getEntryBlock().begin();
  EXPECT_EQ(ivOut.get(callInMain), lotus::sifa::Interval::point(13));

  lotus::sifa::OctagonDomain octDom(nullptr, nullptr);
  auto octOut = lotus::sifa::analyzeInterproceduralToReturn<
      lotus::sifa::OctagonState>(*M, mainFn, *mainFn,
                                 lotus::sifa::OctagonState(false), octDom);
  EXPECT_FALSE(octOut.isBottom());
  expectOctagonPoint(octOut, callInMain, 13);

  lotus::sifa::ExplicitValueDomain expDom(nullptr, nullptr);
  auto expOut = lotus::sifa::analyzeInterproceduralToReturn<
      lotus::sifa::ExplicitValueState>(
      *M, mainFn, *mainFn, lotus::sifa::ExplicitValueState(false), expDom);
  EXPECT_FALSE(expOut.isBottom());
  EXPECT_EQ(expOut.get(callInMain)->value, std::optional<int64_t>(13));

  // Unreachable callee target returns bottom.
  auto unreachableMid = lotus::sifa::analyzeInterproceduralToReturn<
      lotus::sifa::IntervalState>(*M, midFn, *mainFn,
                                  lotus::sifa::IntervalState(false), ivDom);
  EXPECT_TRUE(unreachableMid.isBottom());

  // postReturn overwrites stale caller memory when callee clears memory to top.
  const llvm::Value *midArg = midFn->getArg(0);
  const llvm::Instruction *midCall = &*midFn->getEntryBlock().begin();
  lotus::sifa::Transition retTrans =
      lotus::sifa::Transition::makeReturnSummary(
          0, nullptr, nullptr, 0, 0, midFn,
          llvm::cast<llvm::CallBase>(callInMain));

  lotus::sifa::IntervalState ivCaller(false);
  ivCaller.setMemory(gVar, lotus::sifa::Interval::point(5));
  lotus::sifa::IntervalState ivCalleeSummary(false); // gVar overwritten to top -> omitted
  auto ivPostRet = ivDom.postReturn(retTrans, ivCaller, ivCalleeSummary);
  EXPECT_FALSE(ivPostRet.getMemory(gVar).has_value());

  lotus::sifa::ExplicitValueState expCaller(false);
  expCaller.setMemory(gVar, lotus::sifa::ExplicitValue::constant(5));
  lotus::sifa::ExplicitValueState expCalleeSummary(false);
  auto expPostRet = expDom.postReturn(retTrans, expCaller, expCalleeSummary);
  EXPECT_TRUE(expPostRet.getMemory(gVar)->isTop());

  // ExplicitValueDomain join soundness: key only in lhs or only in rhs becomes top.
  lotus::sifa::ExplicitValueState sOnlyA(false), sOnlyB(false);
  sOnlyA.set(callInMain, lotus::sifa::ExplicitValue::constant(7));
  sOnlyB.set(midCall, lotus::sifa::ExplicitValue::constant(9));
  auto expJoined = expDom.join(sOnlyA, sOnlyB);
  EXPECT_TRUE(expJoined.get(callInMain)->isTop());
  EXPECT_TRUE(expJoined.get(midCall)->isTop());

  // EqDomain::postReturn isolates callee-local roots and clears stale memory.
  lotus::sifa::EqDomain eqDom(nullptr, nullptr);
  lotus::sifa::EqState eqCaller(false);
  eqCaller.setMemory(gVar, llvm::ConstantInt::get(
                               llvm::Type::getInt32Ty(ctx), 5, true));
  lotus::sifa::EqState eqCallee(false);
  llvm::Value *c42 = llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), 42, true);
  // Make callee-local %r the union-find root of {%r, %u, @g, 42}
  eqCallee.unite(midArg, c42);
  eqCallee.unite(gVar, midArg);
  auto eqPostRet = eqDom.postReturn(retTrans, eqCaller, eqCallee);
  EXPECT_EQ(eqPostRet.getMemory(gVar), nullptr);
  EXPECT_EQ(eqPostRet.keys().count(midArg), 0u);
  EXPECT_EQ(eqPostRet.find(gVar), eqPostRet.find(c42));
}

TEST(SifaInterproceduralReachability,
     SupportsDirectAndMutualRecursionSoundlyWithoutCrash) {
  const char *ir = R"IR(
    declare void @__VERIFIER_error()

    define i32 @ping(i32 %n) {
    entry:
      %c = icmp sgt i32 %n, 0
      br i1 %c, label %rec, label %base
    rec:
      %n1 = sub i32 %n, 1
      %r = call i32 @pong(i32 %n1)
      ret i32 %r
    base:
      call void @__VERIFIER_error()
      ret i32 7
    }

    define i32 @pong(i32 %m) {
    entry:
      %c = icmp sgt i32 %m, 0
      br i1 %c, label %rec, label %done
    rec:
      %m1 = sub i32 %m, 1
      %r = call i32 @ping(i32 %m1)
      ret i32 %r
    done:
      ret i32 0
    }

    define i32 @main(i32 %k) {
    entry:
      %ans = call i32 @ping(i32 4)
      ret i32 %ans
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "InterprocRecursion");
  llvm::Function *mainFn = getFunctionChecked(*M, "main");
  llvm::Function *pingFn = getFunctionChecked(*M, "ping");
  llvm::Function *pongFn = getFunctionChecked(*M, "pong");
  llvm::BasicBlock *pingBase = getBlockByName(*pingFn, "base");
  ASSERT_NE(pingBase, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::CallGraph cg(*M, mainFn, {{pingFn, pingBase}});
  EXPECT_TRUE(cg.hasRecursion());
  EXPECT_GE(cg.relevantProceduresTopsorted().size(), 2u);

  // Reachable base block inside mutually recursive cycle (ping -> pong -> ping).
  EXPECT_TRUE(lotus::sifa::isReachableInterprocedural(*M, mainFn, *pingFn, *pingBase));

  lotus::sifa::IntervalDomain ivDom(nullptr, nullptr);
  auto ivAtBase = lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
      *M, mainFn, *pingFn, *pingBase, lotus::sifa::IntervalState(false), ivDom);
  EXPECT_FALSE(ivAtBase.isBottom());

  // Recursive return summary terminates soundly via top() fallback.
  auto ivRet = lotus::sifa::analyzeInterproceduralToReturn<lotus::sifa::IntervalState>(
      *M, mainFn, *mainFn, lotus::sifa::IntervalState(false), ivDom);
  EXPECT_FALSE(ivRet.isBottom());
  (void)pongFn;
}

TEST(SifaInterproceduralReachability,
     SplitConditionalBlockAtCallSitePreservesBranchReachability) {
  const char *ir = R"IR(
    define void @helper() {
    entry:
      ret void
    }

    define i32 @caller(i32 %x, i1 %cond) {
    entry:
      %a = add i32 %x, 1
      call void @helper()
      br i1 %cond, label %thenBB, label %elseBB
    thenBB:
      ret i32 %a
    elseBB:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SplitCondCall");
  llvm::Function *callerFn = getFunctionChecked(*M, "caller");
  llvm::BasicBlock *thenBB = getBlockByName(*callerFn, "thenBB");
  llvm::BasicBlock *elseBB = getBlockByName(*callerFn, "elseBB");
  ASSERT_NE(thenBB, nullptr);
  ASSERT_NE(elseBB, nullptr);

  lotus::sifa::IntervalDomain ivDom(nullptr, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                   *M, callerFn, *callerFn, *thenBB,
                   lotus::sifa::IntervalState(false), ivDom)
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                   *M, callerFn, *callerFn, *elseBB,
                   lotus::sifa::IntervalState(false), ivDom)
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralToReturn<
                   lotus::sifa::IntervalState>(
                   *M, callerFn, *callerFn, lotus::sifa::IntervalState(false),
                   ivDom)
                   .isBottom());

  lotus::sifa::OctagonDomain octDom(nullptr, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::OctagonState>(
                   *M, callerFn, *callerFn, *thenBB,
                   lotus::sifa::OctagonState(false), octDom)
                   .isBottom());

  lotus::sifa::EqDomain eqDom(nullptr, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::EqState>(
                   *M, callerFn, *callerFn, *thenBB,
                   lotus::sifa::EqState(false), eqDom)
                   .isBottom());

  lotus::sifa::ExplicitValueDomain expDom(nullptr, nullptr);
  EXPECT_FALSE(
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::ExplicitValueState>(
          *M, callerFn, *callerFn, *thenBB,
          lotus::sifa::ExplicitValueState(false), expDom)
          .isBottom());
}

TEST(SifaInterproceduralReachability,
     BooleanReturnAndCastsPreserveReachabilityAcrossDomains) {
  const char *ir = R"IR(
    define i1 @always_true() {
    entry:
      ret i1 true
    }

    define i1 @either_bool(i32 %x) {
    entry:
      %c = icmp eq i32 %x, 0
      br i1 %c, label %t, label %f
    t:
      br label %join
    f:
      br label %join
    join:
      %res = phi i1 [ true, %t ], [ false, %f ]
      ret i1 %res
    }

    define i32 @caller(i32 %x) {
    entry:
      %ok = call i1 @always_true()
      br i1 %ok, label %after_true, label %dead_false

    after_true:
      %z = zext i1 %ok to i32
      %s = sext i1 %ok to i32
      %z_ok = icmp eq i32 %z, 1
      br i1 %z_ok, label %check_sext, label %dead_zext

    check_sext:
      %s_ok = icmp eq i32 %s, -1
      br i1 %s_ok, label %check_either, label %dead_sext

    check_either:
      %eb = call i1 @either_bool(i32 %x)
      br i1 %eb, label %either_true, label %either_false

    either_true:
      ret i32 %z

    either_false:
      ret i32 %s

    dead_false:
      ret i32 -10

    dead_zext:
      ret i32 -20

    dead_sext:
      ret i32 -30
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "InterprocBoolReturnAndCasts");
  llvm::Function *callerFn = getFunctionChecked(*M, "caller");
  const llvm::BasicBlock *afterTrue = getBlockByName(*callerFn, "after_true");
  const llvm::BasicBlock *checkSext = getBlockByName(*callerFn, "check_sext");
  const llvm::BasicBlock *eitherTrue = getBlockByName(*callerFn, "either_true");
  const llvm::BasicBlock *eitherFalse =
      getBlockByName(*callerFn, "either_false");
  const llvm::BasicBlock *deadFalse = getBlockByName(*callerFn, "dead_false");
  const llvm::BasicBlock *deadZext = getBlockByName(*callerFn, "dead_zext");
  const llvm::BasicBlock *deadSext = getBlockByName(*callerFn, "dead_sext");
  ASSERT_NE(afterTrue, nullptr);
  ASSERT_NE(checkSext, nullptr);
  ASSERT_NE(eitherTrue, nullptr);
  ASSERT_NE(eitherFalse, nullptr);
  ASSERT_NE(deadFalse, nullptr);
  ASSERT_NE(deadZext, nullptr);
  ASSERT_NE(deadSext, nullptr);

  lotus::sifa::IntervalDomain ivDom(nullptr, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                   *M, callerFn, *callerFn, *afterTrue,
                   lotus::sifa::IntervalState(false), ivDom)
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                  *M, callerFn, *callerFn, *deadFalse,
                  lotus::sifa::IntervalState(false), ivDom)
                  .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                   *M, callerFn, *callerFn, *checkSext,
                   lotus::sifa::IntervalState(false), ivDom)
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                  *M, callerFn, *callerFn, *deadZext,
                  lotus::sifa::IntervalState(false), ivDom)
                  .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                   *M, callerFn, *callerFn, *eitherTrue,
                   lotus::sifa::IntervalState(false), ivDom)
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                   *M, callerFn, *callerFn, *eitherFalse,
                   lotus::sifa::IntervalState(false), ivDom)
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
                  *M, callerFn, *callerFn, *deadSext,
                  lotus::sifa::IntervalState(false), ivDom)
                  .isBottom());

  lotus::sifa::OctagonDomain octDom(nullptr, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::OctagonState>(
                   *M, callerFn, *callerFn, *eitherTrue,
                   lotus::sifa::OctagonState(false), octDom)
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::OctagonState>(
                   *M, callerFn, *callerFn, *eitherFalse,
                   lotus::sifa::OctagonState(false), octDom)
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::OctagonState>(
                  *M, callerFn, *callerFn, *deadSext,
                  lotus::sifa::OctagonState(false), octDom)
                  .isBottom());

  lotus::sifa::EqDomain eqDom(nullptr, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::EqState>(
                   *M, callerFn, *callerFn, *eitherTrue,
                   lotus::sifa::EqState(false), eqDom)
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeInterproceduralTo<lotus::sifa::EqState>(
                   *M, callerFn, *callerFn, *eitherFalse,
                   lotus::sifa::EqState(false), eqDom)
                   .isBottom());

  lotus::sifa::ExplicitValueDomain expDom(nullptr, nullptr);
  EXPECT_FALSE(
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::ExplicitValueState>(
          *M, callerFn, *callerFn, *eitherTrue,
          lotus::sifa::ExplicitValueState(false), expDom)
          .isBottom());
  EXPECT_FALSE(
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::ExplicitValueState>(
          *M, callerFn, *callerFn, *eitherFalse,
          lotus::sifa::ExplicitValueState(false), expDom)
          .isBottom());
  EXPECT_TRUE(
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::ExplicitValueState>(
          *M, callerFn, *callerFn, *deadSext,
          lotus::sifa::ExplicitValueState(false), expDom)
          .isBottom());
}

TEST(SifaInterproceduralReachability,
     WtoEngineMatchesRegexAndScalesOnLargeCyclicSwitch) {
  // Build a 48-case cyclic switch state machine that would stress RegexDAGs.
  std::string ir = R"IR(
    declare i32 @nd()
    declare void @__VERIFIER_assert(i32)

    define i32 @helper(i32 %x) {
    entry:
      %r = add nsw i32 %x, 1
      ret i32 %r
    }

    define i32 @main() {
    entry:
      br label %loop

    loop:
      %st = phi i32 [ 0, %entry ], [ %next, %latch ]
      %acc = phi i32 [ 0, %entry ], [ %acc_next, %latch ]
      %go = icmp slt i32 %acc, 10
      br i1 %go, label %dispatch, label %exit

    dispatch:
      switch i32 %st, label %sw_def [
  )IR";
  for (int i = 0; i < 48; ++i) {
    ir += "        i32 " + std::to_string(i) + ", label %case_" +
          std::to_string(i) + "\n";
  }
  ir += "      ]\n";
  for (int i = 0; i < 48; ++i) {
    const int nxt = (i + 7) % 48;
    ir += "    case_" + std::to_string(i) + ":\n";
    ir += "      %h_" + std::to_string(i) + " = call i32 @helper(i32 %acc)\n";
    ir += "      br label %latch\n";
    (void)nxt;
  }
  ir += R"IR(
    sw_def:
      %h_def = call i32 @helper(i32 %acc)
      br label %latch

    latch:
      %acc_next = phi i32 [ %h_def, %sw_def ]
  )IR";
  for (int i = 0; i < 48; ++i) {
    ir += "        , [ %h_" + std::to_string(i) + ", %case_" +
          std::to_string(i) + " ]\n";
  }
  ir += R"IR(
      %raw = call i32 @nd()
      %next = srem i32 %raw, 48
      br label %loop

    exit:
      ret i32 %acc
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "WtoLargeSwitch");
  llvm::Function *mainFn = getFunctionChecked(*M, "main");
  llvm::BasicBlock *exitBB = getBlockByName(*mainFn, "exit");
  ASSERT_NE(exitBB, nullptr);
  const llvm::PHINode *accPhi = getPhiByName(*getBlockByName(*mainFn, "loop"), "acc");
  ASSERT_NE(accPhi, nullptr);

  lotus::sifa::IntervalDomain ivDom(nullptr, nullptr);
  lotus::sifa::SifaOptions wtoOpt;
  wtoOpt.engine = lotus::sifa::SifaEngineKind::Wto;

  auto wtoAtExit = lotus::sifa::analyzeTo<lotus::sifa::IntervalState>(
      *mainFn, *exitBB, lotus::sifa::IntervalState(false), ivDom, wtoOpt);
  EXPECT_FALSE(wtoAtExit.isBottom());
  auto accIv = lotus::sifa::IntervalDomain::queryInterval(wtoAtExit, accPhi);
  ASSERT_TRUE(accIv.lo.has_value());
  EXPECT_GE(*accIv.lo, 10);

  auto wtoInterExit =
      lotus::sifa::analyzeInterproceduralTo<lotus::sifa::IntervalState>(
          *M, mainFn, *mainFn, *exitBB, lotus::sifa::IntervalState(false), ivDom,
          wtoOpt);
  EXPECT_FALSE(wtoInterExit.isBottom());
  auto accInterIv =
      lotus::sifa::IntervalDomain::queryInterval(wtoInterExit, accPhi);
  ASSERT_TRUE(accInterIv.lo.has_value());
  EXPECT_GE(*accInterIv.lo, 10);
}

TEST(SifaInterproceduralReachability,
     RecursiveFixpointPreservesNonTrivialBoundsAcrossBothEngines) {
  const char *ir = R"IR(
    define i32 @pos_rec(i32 %n) {
    entry:
      %c = icmp sgt i32 %n, 0
      br i1 %c, label %rec, label %base

    rec:
      %n1 = sub nsw i32 %n, 1
      %r = call i32 @pos_rec(i32 %n1)
      %r1 = add nsw i32 %r, 1
      ret i32 %r1

    base:
      ret i32 1
    }

    define i32 @mut_a(i32 %n) {
    entry:
      %c = icmp sgt i32 %n, 0
      br i1 %c, label %rec, label %base

    rec:
      %n1 = sub nsw i32 %n, 1
      %r = call i32 @mut_b(i32 %n1)
      %r1 = add nsw i32 %r, 2
      ret i32 %r1

    base:
      ret i32 1
    }

    define i32 @mut_b(i32 %m) {
    entry:
      %c = icmp sgt i32 %m, 0
      br i1 %c, label %rec, label %base

    rec:
      %m1 = sub nsw i32 %m, 1
      %r = call i32 @mut_a(i32 %m1)
      ret i32 %r

    base:
      ret i32 3
    }

    define i32 @main() {
    entry:
      %a = call i32 @pos_rec(i32 5)
      %b = call i32 @mut_a(i32 4)
      ret i32 %b
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "RecBounds");
  llvm::Function *mainFn = getFunctionChecked(*M, "main");
  auto itInst = mainFn->getEntryBlock().begin();
  const llvm::Instruction *callPos = &*itInst++;
  const llvm::Instruction *callMut = &*itInst;

  lotus::sifa::IntervalDomain ivDom(nullptr, nullptr);
  for (lotus::sifa::SifaEngineKind eng :
       {lotus::sifa::SifaEngineKind::Regex, lotus::sifa::SifaEngineKind::Wto}) {
    lotus::sifa::SifaOptions opts;
    opts.engine = eng;
    opts.analyzeRecursiveFunctions = true;
    auto out = lotus::sifa::analyzeInterproceduralToReturn<
        lotus::sifa::IntervalState>(
        *M, mainFn, *mainFn, lotus::sifa::IntervalState(false), ivDom, opts);
    EXPECT_FALSE(out.isBottom());
    auto posIv = lotus::sifa::IntervalDomain::queryInterval(out, callPos);
    EXPECT_TRUE(posIv.lo.has_value()) << static_cast<int>(eng);
    if (posIv.lo)
      EXPECT_GE(*posIv.lo, 1);

    auto mutIv = lotus::sifa::IntervalDomain::queryInterval(out, callMut);
    EXPECT_TRUE(mutIv.lo.has_value()) << static_cast<int>(eng);
    if (mutIv.lo)
      EXPECT_GE(*mutIv.lo, 1);
  }
}

TEST(SifaInterproceduralReachability,
     CallStringDepthPreservesMultiHopCallingContext) {
  const char *ir = R"IR(
    define i32 @leaf_id(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @relay(i32 %y) {
    entry:
      %z = call i32 @leaf_id(i32 %y)
      ret i32 %z
    }

    define i32 @main(i32 %u) {
    entry:
      %a = call i32 @relay(i32 10)
      %b = call i32 @relay(i32 20)
      %sum = add nsw i32 %a, %b
      ret i32 %sum
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "CallStringDepth");
  llvm::Function *mainFn = getFunctionChecked(*M, "main");
  const llvm::Instruction *sumInst = nullptr;
  for (const llvm::Instruction &I : mainFn->getEntryBlock()) {
    if (I.getOpcode() == llvm::Instruction::Add)
      sumInst = &I;
  }
  ASSERT_NE(sumInst, nullptr);

  lotus::sifa::IntervalDomain ivDom(nullptr, nullptr);
  for (lotus::sifa::SifaEngineKind eng :
       {lotus::sifa::SifaEngineKind::Regex, lotus::sifa::SifaEngineKind::Wto}) {
    lotus::sifa::SifaOptions opts;
    opts.engine = eng;
    opts.callStringDepth = 2;
    opts.maxCallCacheEntries = 8;
    auto out = lotus::sifa::analyzeInterproceduralToReturn<
        lotus::sifa::IntervalState>(
        *M, mainFn, *mainFn, lotus::sifa::IntervalState(false), ivDom, opts);
    EXPECT_EQ(lotus::sifa::IntervalDomain::queryInterval(out, sumInst),
              lotus::sifa::Interval::point(30));

    // Tiny cache budget (1 entry) still stays sound (top summary >= [30, 30]).
    opts.maxCallCacheEntries = 1;
    auto bounded = lotus::sifa::analyzeInterproceduralToReturn<
        lotus::sifa::IntervalState>(
        *M, mainFn, *mainFn, lotus::sifa::IntervalState(false), ivDom, opts);
    EXPECT_FALSE(bounded.isBottom());
    EXPECT_TRUE(lotus::sifa::IntervalDomain::intervalLeq(
        lotus::sifa::Interval::point(30),
        lotus::sifa::IntervalDomain::queryInterval(bounded, sumInst)));
  }
}

} // namespace
