//===-- SifaDagInterpreterTest.cpp - Full Sifa DAG interpreter pipeline ----===//
//
// Exercises ProcedureResources -> DagInterpreter -> FixpointLoopSummarizer
// with ReachabilityDomain (same pipeline as isReachable()).
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Caches/TopsortCache.h"
#include "Verification/Sifa/Domain/Core/ReachabilityDomain.h"
#include "Verification/Sifa/Domain/Primitives/OctagonMatrix.h"
#include "Verification/Sifa/Fluid/AlwaysFluid.h"
#include "Verification/Sifa/Fluid/NeverFluid.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Interpreter/IEnterCallRegistrar.h"
#include "Verification/Sifa/Procedure/ProcedureGraphBuilder.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/RegexDag/RegexDagCompressor.h"
#include "Verification/Sifa/RegexDag/RegexDagUtils.h"
#include "Verification/Sifa/RegexDag/RegexToDag.h"
#include "Verification/Sifa/Sifa.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Storage/MapBasedStorage.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/Summarizers/ReUseSupersetCallSummarizer.h"

#include "TestUtils/LLVMHelpers.h"
#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/Constants.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#include "gtest/gtest.h"

#include <limits>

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

class CountingEdgeDomain final
    : public lotus::sifa::AbstractDomain<lotus::sifa::Transition, int> {
public:
  int top() const override { return 0; }
  int bottom() const override { return -1; }
  bool isBottom(const int &s) const override { return s < 0; }
  bool leq(const int &a, const int &b) const override {
    if (isBottom(a)) return true;
    if (isBottom(b)) return false;
    return a <= b;
  }
  int join(const int &a, const int &b) const override {
    if (isBottom(a)) return b;
    if (isBottom(b)) return a;
    return std::max(a, b);
  }
  int widen(const int &previous, const int &next) const override {
    return join(previous, next);
  }
  int meet(const int &a, const int &b) const override {
    if (isBottom(a) || isBottom(b)) return bottom();
    return std::min(a, b);
  }
  int post(const lotus::sifa::Transition &t, const int &in) const override {
    if (isBottom(in)) return in;
    return t.kind == lotus::sifa::TransitionKind::Edge ? in + 1 : in;
  }
};

class AlteringSubsetDomain final
    : public lotus::sifa::AbstractDomain<lotus::sifa::Transition, int> {
public:
  int top() const override { return 0; }
  int bottom() const override { return -1; }
  bool isBottom(const int &s) const override { return s < 0; }
  bool leq(const int &a, const int &b) const override {
    if (isBottom(a)) return true;
    if (isBottom(b)) return false;
    return a <= b;
  }
  bool equal(const int &a, const int &b) const override { return a == b; }
  int join(const int &a, const int &b) const override { return std::max(a, b); }
  int widen(const int &previous, const int &next) const override {
    return join(previous, next);
  }
  int meet(const int &a, const int &b) const override { return std::min(a, b); }
  int post(const lotus::sifa::Transition &, const int &in) const override {
    return in;
  }
  SubsetEqResult subsetEq(const int &subset, const int &superset) const override {
    return SubsetEqResult(subset, superset + 1, true, true);
  }
};

class NoMeetSubsetDomain final
    : public lotus::sifa::AbstractDomain<lotus::sifa::Transition, int> {
public:
  int top() const override { return 0; }
  int bottom() const override { return -1; }
  bool isBottom(const int &s) const override { return s < 0; }
  bool leq(const int &a, const int &b) const override {
    if (isBottom(a)) return true;
    if (isBottom(b)) return false;
    return a <= b;
  }
  bool equal(const int &a, const int &b) const override { return a == b; }
  int join(const int &a, const int &b) const override { return std::max(a, b); }
  int widen(const int &previous, const int &next) const override {
    return join(previous, next);
  }
  int post(const lotus::sifa::Transition &, const int &in) const override {
    return in;
  }
};

class AlphaDomain final
    : public lotus::sifa::AbstractDomain<lotus::sifa::Transition, int> {
public:
  int top() const override { return 0; }
  int bottom() const override { return -1; }
  bool isBottom(const int &s) const override { return s < 0; }
  int alpha(const int &) const override { return 100; }
  bool leq(const int &a, const int &b) const override { return a <= b; }
  int join(const int &a, const int &b) const override { return std::max(a, b); }
  int widen(const int &previous, const int &next) const override {
    return std::max(previous, next);
  }
  int post(const lotus::sifa::Transition &t, const int &in) const override {
    if (t.kind == lotus::sifa::TransitionKind::Edge) {
      return in + 1;
    }
    return in;
  }
};

class RecordingEnterCallRegistrar final
    : public lotus::sifa::IEnterCallRegistrar<int> {
public:
  void registerEnterCall(const std::string &calleeName,
                         const int &calleeInput) override {
    calls.emplace_back(calleeName, calleeInput);
  }

  std::vector<std::pair<std::string, int>> calls;
};

class CountingCallSummarizer final : public lotus::sifa::ICallSummarizer<int> {
public:
  int summarize(const std::string &, const int &) override { return ++calls; }

  int calls = 0;
};

TEST(SifaDagInterpreter, FullPipelineReachableAndUnreachable) {
  const char *ir = R"IR(
    define i32 @f(i32 %n) {
    entry:
      br label %loop

    loop:
      %i = phi i32 [ 0, %entry ], [ %inc, %body ]
      %cmp = icmp slt i32 %i, %n
      br i1 %cmp, label %body, label %exit

    body:
      %inc = add i32 %i, 1
      br label %loop

    exit:
      ret i32 0

    unreach:
      ret i32 1
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  const llvm::Function *F = M->getFunction("f");
  ASSERT_NE(F, nullptr);

  const llvm::BasicBlock *body = getBlockByName(*F, "body");
  const llvm::BasicBlock *exit = getBlockByName(*F, "exit");
  const llvm::BasicBlock *unreach = getBlockByName(*F, "unreach");
  ASSERT_NE(body, nullptr);
  ASSERT_NE(exit, nullptr);
  ASSERT_NE(unreach, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ReachabilityDomain<lotus::sifa::Transition> domain;
  lotus::sifa::NeverFluid<bool> fluid;

  lotus::sifa::DagInterpreter<lotus::sifa::Transition, bool> ipr(stats, domain, fluid);
  lotus::sifa::FixpointLoopSummarizer<lotus::sifa::Transition, bool> loopSum(stats, domain, fluid, ipr);
  ipr.setLoopSummarizer(loopSum);

  lotus::sifa::ProcedureResources res(
      stats, *F,
      {const_cast<llvm::BasicBlock *>(body)});

  bool bodyReachable =
      ipr.interpretForSingleMarker(res.getRegexDag(), res.getDagOverlayPathToLois(), /*initialInput=*/true);
  EXPECT_TRUE(bodyReachable);

  lotus::sifa::ProcedureResources resExit(stats, *F,
                                          {const_cast<llvm::BasicBlock *>(exit)});
  bool exitReachable =
      ipr.interpretForSingleMarker(resExit.getRegexDag(), resExit.getDagOverlayPathToLois(), true);
  EXPECT_TRUE(exitReachable);

  lotus::sifa::ProcedureResources resUnreach(stats, *F,
                                            {const_cast<llvm::BasicBlock *>(unreach)});
  bool unreachReachable =
      ipr.interpretForSingleMarker(resUnreach.getRegexDag(), resUnreach.getDagOverlayPathToLois(), true);
  EXPECT_FALSE(unreachReachable);
}

TEST(SifaDagInterpreter, RawProcedureGraphDoesNotAddCallSummaryEdges) {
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

  const llvm::Function *F = M->getFunction("main");
  ASSERT_NE(F, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ProcedureGraphBuilder builder(stats, *F);
  lotus::sifa::ProcedureGraph graph = builder.graphOfProcedure({}, false);

  for (const auto &edge : graph.graph().getEdges()) {
    ASSERT_NE(edge, nullptr);
    EXPECT_EQ(edge->getLabel().kind, lotus::sifa::TransitionKind::Edge);
  }
}

TEST(SifaDagInterpreter, ReturnOverlayIgnoresNoReturnUnreachableExits) {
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

  const llvm::Function *F = M->getFunction("main");
  ASSERT_NE(F, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ReachabilityDomain<lotus::sifa::Transition> domain;
  lotus::sifa::NeverFluid<bool> fluid;

  lotus::sifa::DagInterpreter<lotus::sifa::Transition, bool> ipr(stats, domain, fluid);
  lotus::sifa::FixpointLoopSummarizer<lotus::sifa::Transition, bool> loopSum(
      stats, domain, fluid, ipr);
  ipr.setLoopSummarizer(loopSum);

  lotus::sifa::ProcedureResources res(stats, *F, std::vector<llvm::BasicBlock *>{});
  bool reachesReturn = ipr.interpretForSingleMarker(
      res.getRegexDag(), res.getDagOverlayPathToReturn(), true);

  EXPECT_FALSE(reachesReturn);
}

TEST(SifaDagInterpreter, SingleSinkLocationReportsSyntheticExitAsNull) {
  const char *ir = R"IR(
    define void @main() {
    entry:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  const llvm::Function *F = M->getFunction("main");
  ASSERT_NE(F, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ProcedureResources res(stats, *F, std::vector<llvm::BasicBlock *>{});

  EXPECT_EQ(lotus::sifa::singleSinkLocation(
                res.getRegexDag(), res.getDagOverlayPathToReturn()),
            nullptr);
}

TEST(SifaDagInterpreter, TopsortCacheRefreshesAfterDagReuseAtSameAddress) {
  using Transition = lotus::sifa::Transition;
  using Regex = lotus::pathexpressions::Regex<Transition>;

  lotus::sifa::TopsortCache<Transition> cache;
  lotus::sifa::RegexToDag<Transition> toDag;
  auto a = Regex::literal(Transition::makeMarker(1, nullptr));
  auto b = Regex::literal(Transition::makeMarker(2, nullptr));

  toDag.add(a);
  lotus::sifa::RegexDag<Transition> dag = toDag.getDagAndReset();
  auto firstOrder = cache.topsort(dag);
  EXPECT_EQ(firstOrder.size(), 3u);

  toDag.add(Regex::concat(a, b));
  dag = toDag.getDagAndReset();
  auto secondOrder = cache.topsort(dag);
  EXPECT_EQ(secondOrder.size(), 4u);
}

TEST(SifaDagInterpreter, ProcedureResourcesIgnoreIrrelevantEnterCalls) {
  const char *ir = R"IR(
    define void @g() {
    entry:
      ret void
    }

    define void @h() {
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
  llvm::Function *hFn = M->getFunction("h");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(hFn, nullptr);

  lotus::sifa::SifaStats stats;
  EXPECT_NO_THROW((void)lotus::sifa::ProcedureResources(
      stats, *mainFn, std::vector<llvm::BasicBlock *>{}, {hFn}));
}

TEST(SifaDagInterpreter, NativeDomainsApplyDestinationPhisAtBlockEntry) {
  const char *ir = R"IR(
    define i32 @f() {
    entry:
      br label %left

    left:
      br label %merge

    dead:
      br label %merge

    merge:
      %x = phi i32 [ 7, %left ], [ 42, %dead ]
      ret i32 %x
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *F = M->getFunction("f");
  ASSERT_NE(F, nullptr);

  const llvm::BasicBlock *merge = getBlockByName(*F, "merge");
  const llvm::BasicBlock *left = getBlockByName(*F, "left");
  ASSERT_NE(merge, nullptr);
  ASSERT_NE(left, nullptr);

  const llvm::PHINode *phi = getPhiByName(*merge, "x");
  ASSERT_NE(phi, nullptr);

  lotus::sifa::IntervalState intervalState =
      lotus::sifa::analyzeToWithIntervalDomain(*F, *merge, lotus::sifa::IntervalState{});
  auto interval = intervalState.get(phi);
  ASSERT_TRUE(interval.has_value());
  EXPECT_EQ(*interval, lotus::sifa::Interval::point(7));

  lotus::sifa::EqState eqState =
      lotus::sifa::analyzeToWithEqDomain(*F, *merge, lotus::sifa::EqState{});
  EXPECT_EQ(eqState.find(phi),
            eqState.find(phi->getIncomingValueForBlock(left)));

  lotus::sifa::ExplicitValueState explicitState =
      lotus::sifa::analyzeToWithExplicitValueDomain(
          *F, *merge, lotus::sifa::ExplicitValueState{});
  auto explicitValue = explicitState.get(phi);
  ASSERT_TRUE(explicitValue.has_value());
  ASSERT_TRUE(explicitValue->value.has_value());
  EXPECT_EQ(*explicitValue->value, 7);

  lotus::sifa::OctagonState octagonState =
      lotus::sifa::analyzeToWithOctagonDomain(*F, *merge, lotus::sifa::OctagonState{});
  EXPECT_EQ(octagonState.varToIndex().count(phi), 1u);
}

TEST(SifaDagInterpreter, NativeDomainsRefineTakenBranchGuards) {
  const char *ir = R"IR(
    define i32 @f() {
    entry:
      %cond = icmp eq i32 0, 0
      br i1 %cond, label %then, label %else

    then:
      br label %merge

    else:
      br label %merge

    merge:
      %x = phi i32 [ 7, %then ], [ 42, %else ]
      ret i32 %x
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *F = M->getFunction("f");
  ASSERT_NE(F, nullptr);

  const llvm::BasicBlock *merge = getBlockByName(*F, "merge");
  const llvm::BasicBlock *thenBB = getBlockByName(*F, "then");
  ASSERT_NE(merge, nullptr);
  ASSERT_NE(thenBB, nullptr);

  const llvm::PHINode *phi = getPhiByName(*merge, "x");
  ASSERT_NE(phi, nullptr);

  lotus::sifa::IntervalState intervalState =
      lotus::sifa::analyzeToWithIntervalDomain(*F, *merge,
                                               lotus::sifa::IntervalState{});
  auto interval = intervalState.get(phi);
  ASSERT_TRUE(interval.has_value());
  EXPECT_EQ(*interval, lotus::sifa::Interval::point(7));

  lotus::sifa::EqState eqState =
      lotus::sifa::analyzeToWithEqDomain(*F, *merge, lotus::sifa::EqState{});
  EXPECT_EQ(eqState.find(phi),
            eqState.find(phi->getIncomingValueForBlock(thenBB)));

  lotus::sifa::ExplicitValueState explicitState =
      lotus::sifa::analyzeToWithExplicitValueDomain(
          *F, *merge, lotus::sifa::ExplicitValueState{});
  auto explicitValue = explicitState.get(phi);
  ASSERT_TRUE(explicitValue.has_value());
  ASSERT_TRUE(explicitValue->value.has_value());
  EXPECT_EQ(*explicitValue->value, 7);

  lotus::sifa::OctagonState octagonState =
      lotus::sifa::analyzeToWithOctagonDomain(*F, *merge,
                                              lotus::sifa::OctagonState{});
  expectOctagonPoint(octagonState, phi, 7);
}

TEST(SifaDagInterpreter, EnterCallReceivesPrefixStateBeforeCallSite) {
  const char *ir = R"IR(
    define void @g() {
    entry:
      ret void
    }

    define void @main() {
    entry:
      %x = add i32 1, 2
      call void @g()
      %y = add i32 %x, 1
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

  lotus::sifa::SifaStats stats;
  CountingEdgeDomain domain;
  lotus::sifa::NeverFluid<int> fluid;
  lotus::sifa::DagInterpreter<lotus::sifa::Transition, int> ipr(stats, domain,
                                                                fluid);
  lotus::sifa::FixpointLoopSummarizer<lotus::sifa::Transition, int> loopSum(
      stats, domain, fluid, ipr);
  ipr.setLoopSummarizer(loopSum);

  lotus::sifa::ProcedureResources res(stats, *mainFn, {}, {gFn});
  lotus::sifa::MapBasedStorage<const llvm::BasicBlock *, int> storage;
  RecordingEnterCallRegistrar registrar;

  ipr.interpretWithCalls(res.getRegexDag(),
                         res.getDagOverlayPathToLoisAndEnterCalls(), 0,
                         storage, registrar);

  ASSERT_EQ(registrar.calls.size(), 1u);
  EXPECT_EQ(registrar.calls.front().first, "g");
  EXPECT_EQ(registrar.calls.front().second, 1);
}

TEST(SifaDagInterpreter, ReUseSupersetRequiresUnchangedSupersetInput) {
  AlteringSubsetDomain domain;
  CountingCallSummarizer inner;
  lotus::sifa::ReUseSupersetCallSummarizer<lotus::sifa::Transition, int>
      summarizer(domain, inner);

  EXPECT_EQ(summarizer.summarize("callee", 1), 1);
  EXPECT_EQ(inner.calls, 1);
  EXPECT_EQ(summarizer.summarize("callee", 1), 2);
  EXPECT_EQ(inner.calls, 2);
}

TEST(SifaDagInterpreter, ReUseSupersetFallsBackWhenDomainDoesNotSupportMeet) {
  NoMeetSubsetDomain domain;
  CountingCallSummarizer inner;
  lotus::sifa::ReUseSupersetCallSummarizer<lotus::sifa::Transition, int>
      summarizer(domain, inner);

  EXPECT_EQ(summarizer.summarize("callee", 2), 1);
  EXPECT_EQ(summarizer.summarize("callee", 3), 2);
  EXPECT_EQ(inner.calls, 2);

  EXPECT_EQ(summarizer.summarize("callee", 1), 3);
  EXPECT_EQ(inner.calls, 3);

  EXPECT_EQ(summarizer.summarize("callee", 2), 1);
  EXPECT_EQ(inner.calls, 3);
}

TEST(SifaDagInterpreter, ProcedureGraphBuilderEnterCallOverloadHonorsRestrictFlag) {
  const char *ir = R"IR(
    define void @callee() {
    entry:
      ret void
    }

    define void @main() {
    entry:
      call void @callee()
      ret void

    dead:
      unreachable
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *mainFn = M->getFunction("main");
  llvm::Function *calleeFn = M->getFunction("callee");
  ASSERT_NE(mainFn, nullptr);
  ASSERT_NE(calleeFn, nullptr);

  const llvm::BasicBlock *dead = getBlockByName(*mainFn, "dead");
  ASSERT_NE(dead, nullptr);

  lotus::sifa::SifaStats stats;
  lotus::sifa::ProcedureGraphBuilder builder(stats, *mainFn);

  lotus::sifa::ProcedureGraph full =
      builder.graphOfProcedure({}, {calleeFn}, /*restrictToReachable=*/false);
  EXPECT_NE(full.getBlockEntryNode(*dead), nullptr);

  lotus::sifa::ProcedureGraph restricted =
      builder.graphOfProcedure({}, {calleeFn}, /*restrictToReachable=*/true);
  EXPECT_EQ(restricted.getBlockEntryNode(*dead), nullptr);
}

TEST(SifaDagInterpreter, TransitionEqualityIncludesCfgIdentity) {
  const char *ir = R"IR(
    define void @f() {
    entry:
      br label %exit

    exit:
      ret void
    }

    define void @g() {
    entry:
      br label %exit

    exit:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  llvm::Function *f = M->getFunction("f");
  llvm::Function *g = M->getFunction("g");
  ASSERT_NE(f, nullptr);
  ASSERT_NE(g, nullptr);

  auto *fEntry = &f->getEntryBlock();
  auto *gEntry = &g->getEntryBlock();
  auto *fExit = getBlockByName(*f, "exit");
  auto *gExit = getBlockByName(*g, "exit");
  ASSERT_NE(fExit, nullptr);
  ASSERT_NE(gExit, nullptr);

  const lotus::sifa::Transition a =
      lotus::sifa::Transition::makeEdge(0, fEntry, fExit);
  const lotus::sifa::Transition b =
      lotus::sifa::Transition::makeEdge(0, gEntry, gExit);

  EXPECT_FALSE(a == b);
}

TEST(SifaDagInterpreter, AnalyzeToCanUseCustomFluidPolicy) {
  const char *ir = R"IR(
    define void @main() {
    entry:
      br label %target

    target:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  const llvm::Function *F = M->getFunction("main");
  ASSERT_NE(F, nullptr);
  const llvm::BasicBlock *target = getBlockByName(*F, "target");
  ASSERT_NE(target, nullptr);

  AlphaDomain domain;
  lotus::sifa::AlwaysFluid<int> fluid;

  EXPECT_EQ(lotus::sifa::analyzeTo<int>(*F, *target, 1, domain), 2);
  EXPECT_EQ(lotus::sifa::analyzeTo<int>(*F, *target, 1, domain, fluid), 100);
}

TEST(SifaDagInterpreter, AnalyzeToReturnPreservesBottomInitialState) {
  const char *ir = R"IR(
    define i32 @main() {
    entry:
      ret i32 0
    }
  )IR";

  llvm::LLVMContext ctx;
  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::Module> M = llvm::parseAssemblyString(ir, err, ctx);
  ASSERT_NE(M, nullptr);

  const llvm::Function *F = M->getFunction("main");
  ASSERT_NE(F, nullptr);

  lotus::sifa::IntervalState intervalBottom(true);
  lotus::sifa::IntervalState intervalResult =
      lotus::sifa::analyzeToReturnWithIntervalDomain(*F, intervalBottom);
  EXPECT_TRUE(intervalResult.isBottom());

  lotus::sifa::OctagonState octagonBottom(true);
  lotus::sifa::OctagonState octagonResult =
      lotus::sifa::analyzeToReturnWithOctagonDomain(*F, octagonBottom);
  EXPECT_TRUE(octagonResult.isBottom());
}

TEST(SifaDagInterpreter, RegexDagCompressorEliminatesGhostsAndHandlesDiamonds) {
  using Transition = lotus::sifa::Transition;
  using Regex = lotus::pathexpressions::Regex<Transition>;

  lotus::sifa::RegexToDag<Transition> toDag;
  auto a = Regex::literal(Transition::makeMarker(1, nullptr));
  auto b = Regex::literal(Transition::makeMarker(2, nullptr));
  auto c = Regex::literal(Transition::makeMarker(3, nullptr));
  auto eps = Regex::epsilon();

  auto r1 = Regex::concat(Regex::union_(a, eps), Regex::union_(b, c));
  auto r2 = Regex::concat(Regex::union_(a, eps), b);
  toDag.add(r1);
  toDag.add(r2);

  lotus::sifa::RegexDag<Transition> dag = toDag.getDagAndReset();
  lotus::sifa::RegexDagCompressor<Transition> compressor;
  compressor.compress(dag);

  lotus::sifa::TopsortCache<Transition> topsortCache;
  std::vector<lotus::sifa::RegexDagNode<Transition> *> order;
  EXPECT_NO_THROW(order = topsortCache.topsort(dag));
  ASSERT_FALSE(order.empty());
  for (auto *n : order) {
    ASSERT_NE(n, nullptr);
  }
}

TEST(SifaDagInterpreter, RegexDagCompressorHandlesWideDuplicateFanout) {
  using Transition = lotus::sifa::Transition;
  using Regex = lotus::pathexpressions::Regex<Transition>;

  lotus::sifa::RegexToDag<Transition> toDag;
  auto common = Regex::literal(Transition::makeMarker(1, nullptr));
  auto tail = Regex::literal(Transition::makeMarker(2, nullptr));
  for (int i = 0; i < 200; ++i) {
    toDag.add(Regex::concat(common, tail));
  }
  lotus::sifa::RegexDag<Transition> dag = toDag.getDagAndReset();
  lotus::sifa::RegexDagCompressor<Transition> compressor;
  compressor.compress(dag);

  lotus::sifa::TopsortCache<Transition> topsortCache;
  auto order = topsortCache.topsort(dag);
  EXPECT_FALSE(order.empty());
  EXPECT_LT(order.size(), 10u);
}

TEST(SifaDagInterpreter, ProcedureResourcesUnreachableLoiWithMultipleExits) {
  const char *ir = R"IR(
    define void @f(i1 %cond) {
    entry:
      br i1 %cond, label %left, label %right
    left:
      ret void
    right:
      ret void
    dead:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "UnreachableLoi");
  const llvm::Function *F = getFunctionChecked(*M, "f");
  const llvm::BasicBlock *dead = getBlockByName(*F, "dead");
  ASSERT_NE(dead, nullptr);

  EXPECT_FALSE(lotus::sifa::isReachable(*F, *dead));
  auto iv = lotus::sifa::analyzeToWithIntervalDomain(
      *F, *dead, lotus::sifa::IntervalState{});
  EXPECT_TRUE(iv.isBottom());
  auto oct = lotus::sifa::analyzeToWithOctagonDomain(
      *F, *dead, lotus::sifa::OctagonState{});
  EXPECT_TRUE(oct.isBottom());
}

TEST(SifaDagInterpreter, IntervalDomainLatticeAndTransferEdgeCases) {
  const char *ir = R"IR(
    define i32 @f(i32 %x, i64 %a) {
    entry:
      %t = trunc i32 -1 to i1
      %d = sdiv i64 -9223372036854775808, -1
      %r = srem i64 -9223372036854775808, -1
      %s = ashr i32 -16, 2
      br label %loop

    loop:
      %pa = phi i32 [ 10, %entry ], [ %pb, %loop ]
      %pb = phi i32 [ 20, %entry ], [ %pa, %loop ]
      %cmp = icmp eq i32 %x, 0
      br i1 %cmp, label %loop, label %exit

    exit:
      ret i32 %pa
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "IntervalEdgeCases");
  llvm::Function *F = getFunctionChecked(*M, "f");
  const llvm::BasicBlock *entry = getBlockByName(*F, "entry");
  const llvm::BasicBlock *loop = getBlockByName(*F, "loop");
  const llvm::BasicBlock *exitBB = getBlockByName(*F, "exit");
  ASSERT_NE(entry, nullptr);
  ASSERT_NE(loop, nullptr);
  ASSERT_NE(exitBB, nullptr);

  const llvm::Value *xArg = F->getArg(0);
  const llvm::Value *yArg = F->getArg(1);

  lotus::sifa::IntervalDomain dom;
  lotus::sifa::IntervalState s1(false);
  s1.set(xArg, lotus::sifa::Interval{0, 10, false});
  EXPECT_TRUE(dom.leq(s1, dom.top()));
  EXPECT_FALSE(dom.leq(dom.top(), s1));

  lotus::sifa::IntervalState sNegInf(false);
  sNegInf.set(xArg, lotus::sifa::Interval{std::nullopt, 5, false});
  lotus::sifa::IntervalState sNegInfWide(false);
  sNegInfWide.set(xArg, lotus::sifa::Interval{std::nullopt, 10, false});
  EXPECT_TRUE(dom.leq(sNegInf, sNegInfWide));
  EXPECT_FALSE(dom.leq(sNegInf, s1));

  lotus::sifa::IntervalState sOtherKey(false);
  sOtherKey.set(yArg, lotus::sifa::Interval{1, 2, false});
  lotus::sifa::IntervalState joined = dom.join(s1, sOtherKey);
  EXPECT_FALSE(joined.get(xArg).has_value());
  EXPECT_FALSE(joined.get(yArg).has_value());

  auto widened = sNegInf.get(xArg)->widen(*sNegInfWide.get(xArg));
  EXPECT_FALSE(widened.hasLower());
  EXPECT_FALSE(widened.hasUpper());

  auto out = lotus::sifa::analyzeToWithIntervalDomain(
      *F, *exitBB, lotus::sifa::IntervalState(false));
  EXPECT_FALSE(out.isBottom());
  const llvm::Instruction *truncInst = &*entry->begin();
  auto tVal = out.get(truncInst);
  ASSERT_TRUE(tVal.has_value());
  EXPECT_FALSE(tVal->isBottom());

  // Single-step parallel PHI swap on loop -> loop.
  lotus::sifa::IntervalState phiIn(false);
  const llvm::PHINode *pa = getPhiByName(*loop, "pa");
  const llvm::PHINode *pb = getPhiByName(*loop, "pb");
  ASSERT_NE(pa, nullptr);
  ASSERT_NE(pb, nullptr);
  phiIn.set(pa, lotus::sifa::Interval::point(10));
  phiIn.set(pb, lotus::sifa::Interval::point(20));
  lotus::sifa::Transition loopEdge = lotus::sifa::Transition::makeEdge(
      0, const_cast<llvm::BasicBlock *>(loop),
      const_cast<llvm::BasicBlock *>(loop));
  lotus::sifa::IntervalState swapped = dom.post(loopEdge, phiIn);
  EXPECT_EQ(swapped.get(pa), lotus::sifa::Interval::point(20));
  EXPECT_EQ(swapped.get(pb), lotus::sifa::Interval::point(10));
}

TEST(SifaDagInterpreter, OctagonDomainNegativeEqualityAndLoopConvergence) {
  const char *ir = R"IR(
    define i32 @neg_eq() {
    entry:
      %x = add i32 0, -5
      %c = icmp eq i32 %x, -5
      br i1 %c, label %then, label %else
    then:
      ret i32 %x
    else:
      ret i32 0
    }

    define i8 @loop_i8() {
    entry:
      br label %loop
    loop:
      %i = phi i8 [ 0, %entry ], [ %inc, %body ]
      %cmp = icmp ne i8 %i, 120
      br i1 %cmp, label %body, label %exit
    body:
      %inc = add i8 %i, 1
      br label %loop
    exit:
      ret i8 %i
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "OctagonSoundness");
  llvm::Function *negFn = getFunctionChecked(*M, "neg_eq");
  const llvm::BasicBlock *entry = getBlockByName(*negFn, "entry");
  const llvm::BasicBlock *thenBB = getBlockByName(*negFn, "then");
  const llvm::BasicBlock *elseBB = getBlockByName(*negFn, "else");
  ASSERT_NE(entry, nullptr);
  ASSERT_NE(thenBB, nullptr);
  ASSERT_NE(elseBB, nullptr);
  const llvm::Value *xInst = &*entry->begin();

  auto thenState = lotus::sifa::analyzeToWithOctagonDomain(
      *negFn, *thenBB, lotus::sifa::OctagonState(false));
  EXPECT_FALSE(thenState.isBottom());
  EXPECT_FALSE(thenState.hasNegativeSelfLoop());
  expectOctagonPoint(thenState, xInst, -5);

  auto elseState = lotus::sifa::analyzeToWithOctagonDomain(
      *negFn, *elseBB, lotus::sifa::OctagonState(false));
  EXPECT_TRUE(elseState.isBottom() || elseState.hasNegativeSelfLoop());

  llvm::Function *loopFn = getFunctionChecked(*M, "loop_i8");
  const llvm::BasicBlock *loopExit = getBlockByName(*loopFn, "exit");
  ASSERT_NE(loopExit, nullptr);
  auto exitState = lotus::sifa::analyzeToWithOctagonDomain(
      *loopFn, *loopExit, lotus::sifa::OctagonState(false));
  EXPECT_FALSE(exitState.isBottom());
  EXPECT_FALSE(exitState.hasNegativeSelfLoop());
}

TEST(SifaDagInterpreter, EqDomainJoinPartitionAndExplicitValueLeq) {
  const char *ir = R"IR(
    define void @f(i1 %cond, i32 %a, i32 %b, i32 %c) {
    entry:
      %cmp1 = icmp eq i32 %a, %b
      br i1 %cmp1, label %guard, label %exit
    guard:
      br i1 %cond, label %left, label %right
    left:
      %cmp2 = icmp eq i32 %b, %c
      br i1 %cmp2, label %leftOk, label %exit
    leftOk:
      br label %merge
    right:
      br label %merge
    merge:
      ret void
    exit:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "EqAndExplicit");
  llvm::Function *F = getFunctionChecked(*M, "f");
  const llvm::BasicBlock *merge = getBlockByName(*F, "merge");
  ASSERT_NE(merge, nullptr);
  const llvm::Value *a = F->getArg(1);
  const llvm::Value *b = F->getArg(2);
  const llvm::Value *c = F->getArg(3);

  auto eqOut = lotus::sifa::analyzeToWithEqDomain(
      *F, *merge, lotus::sifa::EqState(false));
  EXPECT_FALSE(eqOut.isBottom());
  EXPECT_EQ(eqOut.find(a), eqOut.find(b));
  EXPECT_NE(eqOut.find(a), eqOut.find(c));

  // Representation-independent equality and ordering.
  lotus::sifa::EqState u1, u2;
  u1.unite(a, b);
  u2.unite(b, a);
  lotus::sifa::EqDomain eqDom;
  EXPECT_TRUE(eqDom.leq(u1, u2));
  EXPECT_TRUE(eqDom.leq(u2, u1));
  EXPECT_TRUE(u1 == u2);

  lotus::sifa::ExplicitValueDomain expDom;
  lotus::sifa::ExplicitValueState topState(false);
  lotus::sifa::ExplicitValueState constState(false);
  constState.set(a, lotus::sifa::ExplicitValue::constant(7));
  EXPECT_FALSE(expDom.leq(topState, constState));
  EXPECT_TRUE(expDom.leq(constState, topState));
}

TEST(SifaDagInterpreter, HandlesDeepIrreducibleMultiEntrySccAndDenseClique) {
  const char *ir = R"IR(
    define void @irreducible_nested(i32 %sel) {
    entry:
      switch i32 %sel, label %h1 [
        i32 0, label %h1
        i32 1, label %h2
      ]
    h1:
      %c1 = icmp eq i32 %sel, 0
      br i1 %c1, label %a, label %b
    h2:
      switch i32 %sel, label %exit [
        i32 1, label %a
        i32 2, label %b
        i32 3, label %h1
      ]
    a:
      %ca = icmp sgt i32 %sel, 1
      br i1 %ca, label %b, label %h1
    b:
      switch i32 %sel, label %h1 [
        i32 0, label %a
        i32 1, label %h2
        i32 2, label %exit
      ]
    exit:
      ret void
    }

    define void @dense_clique(i32 %sel) {
    entry:
      switch i32 %sel, label %k0 [
        i32 1, label %k1
        i32 2, label %k2
        i32 3, label %k3
        i32 4, label %k4
        i32 5, label %k5
      ]
    k0:
      switch i32 %sel, label %exit [ i32 0, label %k1 i32 1, label %k2 i32 2, label %k3 i32 3, label %k4 i32 4, label %k5 ]
    k1:
      switch i32 %sel, label %exit [ i32 0, label %k0 i32 1, label %k2 i32 2, label %k3 i32 3, label %k4 i32 4, label %k5 ]
    k2:
      switch i32 %sel, label %exit [ i32 0, label %k0 i32 1, label %k1 i32 2, label %k3 i32 3, label %k4 i32 4, label %k5 ]
    k3:
      switch i32 %sel, label %exit [ i32 0, label %k0 i32 1, label %k1 i32 2, label %k2 i32 3, label %k4 i32 4, label %k5 ]
    k4:
      switch i32 %sel, label %exit [ i32 0, label %k0 i32 1, label %k1 i32 2, label %k2 i32 3, label %k3 i32 4, label %k5 ]
    k5:
      switch i32 %sel, label %exit [ i32 0, label %k0 i32 1, label %k1 i32 2, label %k2 i32 3, label %k3 i32 4, label %k4 ]
    exit:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "IrreducibleAndClique");

  for (const char *fnName : {"irreducible_nested", "dense_clique"}) {
    const llvm::Function *F = getFunctionChecked(*M, fnName);
    const llvm::BasicBlock *exitBB = getBlockByName(*F, "exit");
    ASSERT_NE(exitBB, nullptr);

    lotus::sifa::SifaStats stats;
    lotus::sifa::ProcedureResources res(
        stats, *F, {const_cast<llvm::BasicBlock *>(exitBB)});
    lotus::sifa::TopsortCache<lotus::sifa::Transition> topsortCache;
    auto order = topsortCache.topsort(res.getRegexDag());
    EXPECT_FALSE(order.empty());

    EXPECT_TRUE(lotus::sifa::isReachable(*F, *exitBB));
    auto ivOut = lotus::sifa::analyzeToWithIntervalDomain(
        *F, *exitBB, lotus::sifa::IntervalState(false));
    EXPECT_FALSE(ivOut.isBottom());
  }
}

TEST(SifaDagInterpreter, OctagonCompactionInPlaceClosureAndFusedJoinWiden) {
  const char *ir = R"IR(
    define void @f(i32 %x, i32 %y, i32 %z, i32 %u, i32* %reg) {
    entry:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "OctagonOps");
  llvm::Function *F = getFunctionChecked(*M, "f");
  const llvm::Value *x = F->getArg(0);
  const llvm::Value *y = F->getArg(1);
  const llvm::Value *z = F->getArg(2);
  const llvm::Value *u = F->getArg(3);
  const llvm::Value *reg = F->getArg(4);

  // Grow matrix with appendVarInPlace() past initial geometric stride, encode
  // x - y <= 3 (entry (2y, 2x) = 3) and y - z <= 4 (entry (2z, 2y) = 4),
  // leave u unconstrained, and verify strongClosureInPlace / compactUnconstrainedVars.
  lotus::sifa::OctagonMatrix mat(0);
  for (int i = 0; i < 4; ++i)
    mat.appendVarInPlace();
  EXPECT_EQ(mat.numVars(), 4u);
  EXPECT_GT(mat.stride(), mat.dim());
  mat.set(2 * 1, 2 * 0, 3); // +x - (+y) <= 3
  mat.set(2 * 2, 2 * 1, 4); // +y - (+z) <= 4

  lotus::sifa::OctagonMatrix outOfPlace = mat.strongClosure();
  EXPECT_EQ(outOfPlace.stride(), outOfPlace.dim());
  lotus::sifa::OctagonMatrix inPlace = mat;
  inPlace.strongClosureInPlace();
  EXPECT_EQ(inPlace.get(2 * 2, 2 * 0), std::optional<int64_t>(7));
  EXPECT_EQ(outOfPlace.get(2 * 2, 2 * 0), std::optional<int64_t>(7));
  inPlace.shrinkToFit();
  EXPECT_EQ(inPlace.stride(), inPlace.dim());

  std::unordered_map<const llvm::Value *, std::size_t> vmap = {
      {x, 0}, {y, 1}, {z, 2}, {u, 3}};
  lotus::sifa::OctagonState s(vmap, mat, false, false);
  s.setMemory(reg, lotus::sifa::Interval::point(12));
  EXPECT_EQ(s.memory().size(), 1u);
  s.setMemory(reg, lotus::sifa::Interval::top());
  EXPECT_TRUE(s.memory().empty());

  s.compactUnconstrainedVars();
  EXPECT_EQ(s.varToIndex().count(u), 0u);
  EXPECT_EQ(s.varToIndex().count(x), 1u);
  EXPECT_EQ(s.varToIndex().count(y), 1u);
  EXPECT_EQ(s.varToIndex().count(z), 1u);
  EXPECT_EQ(s.closedMatrix().get(2 * s.varToIndex().at(z),
                                 2 * s.varToIndex().at(x)),
            std::optional<int64_t>(7));

  // Verify fusedJoin and fusedWiden drop unconstrained shared variables and
  // preserve matching relational bounds.
  lotus::sifa::OctagonMatrix m1(2), m2(2);
  m1.set(2 * 0 + 1, 2 * 0, 6);  // 2*var0 <= 6 => var0 <= 3
  m2.set(2 * 0 + 1, 2 * 0, 10); // 2*var0 <= 10 => var0 <= 5
  std::vector<std::pair<std::size_t, std::size_t>> sharedPairs = {{0, 0}, {1, 1}};
  std::vector<std::size_t> keptJoin;
  lotus::sifa::OctagonMatrix fj =
      lotus::sifa::OctagonMatrix::fusedJoin(m1.strongClosure(), m2.strongClosure(),
                                            sharedPairs, keptJoin);
  ASSERT_EQ(keptJoin.size(), 1u);
  EXPECT_EQ(keptJoin[0], 0u);
  EXPECT_EQ(fj.get(2 * 0 + 1, 2 * 0), std::optional<int64_t>(10));

  std::vector<std::size_t> keptWiden;
  lotus::sifa::OctagonMatrix fw =
      lotus::sifa::OctagonMatrix::fusedWiden(m1, m2.strongClosure(), sharedPairs,
                                             keptWiden);
  // m2(10) > m1(6) => widened to +inf, so var0 becomes unconstrained and compacted.
  EXPECT_TRUE(keptWiden.empty());
  EXPECT_EQ(fw.numVars(), 0u);

  lotus::sifa::OctagonMatrix m2Tight(2);
  m2Tight.set(2 * 0 + 1, 2 * 0, 4); // 4 <= 6 => bound survives widen
  fw = lotus::sifa::OctagonMatrix::fusedWiden(m1, m2Tight.strongClosure(),
                                              sharedPairs, keptWiden);
  ASSERT_EQ(keptWiden.size(), 1u);
  EXPECT_EQ(fw.get(2 * 0 + 1, 2 * 0), std::optional<int64_t>(6));
}

TEST(SifaDagInterpreter, IntervalStatePrintUnnamedValuesAndTopCanonicalization) {
  const char *ir = R"IR(
    define i32 @f(i32 %x) {
    entry:
      %alloca = alloca i32
      %0 = add i32 %x, 1
      ret i32 %0
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "IntervalPrintTop");
  llvm::Function *F = getFunctionChecked(*M, "f");
  const llvm::BasicBlock &entry = F->getEntryBlock();
  auto it = entry.begin();
  const llvm::Instruction *allocaInst = &*it++;
  const llvm::Instruction *unnamedAdd = &*it;
  EXPECT_FALSE(unnamedAdd->hasName());

  lotus::sifa::IntervalState s(false);
  s.set(unnamedAdd, lotus::sifa::Interval::point(5));
  s.setMemory(allocaInst, lotus::sifa::Interval{1, 3, false});

  std::string dumped;
  llvm::raw_string_ostream os(dumped);
  s.print(os);
  os.flush();
  EXPECT_EQ(dumped.find("<badref>"), std::string::npos);
  EXPECT_NE(dumped.find("%0"), std::string::npos);
  EXPECT_NE(dumped.find("mem("), std::string::npos);
  EXPECT_NE(dumped.find("[5, 5]"), std::string::npos);

  // Top canonicalization: setting or joining/widening to top omits entries.
  const llvm::Value *xArg = F->getArg(0);
  lotus::sifa::IntervalState sBounded(false);
  sBounded.set(xArg, lotus::sifa::Interval{2, 8, false});
  sBounded.setMemory(allocaInst, lotus::sifa::Interval{1, 3, false});
  lotus::sifa::IntervalDomain dom;
  EXPECT_EQ(dom.join(sBounded, dom.top()), dom.top());
  EXPECT_EQ(dom.widen(dom.top(), sBounded), dom.top());

  sBounded.set(xArg, lotus::sifa::Interval::top());
  sBounded.setMemory(allocaInst, lotus::sifa::Interval::top());
  EXPECT_TRUE(sBounded.intervals().empty());
  EXPECT_TRUE(sBounded.memory().empty());
  EXPECT_EQ(sBounded, dom.top());
}

TEST(SifaDagInterpreter, EqStateIsolatePreservesClassesUpdatesMemoryAndErasesSingleton) {
  const char *ir = R"IR(
    define void @f(i32 %a, i32 %b, i32 %c, i32 %unseen, i32* %reg1, i32* %reg2) {
    entry:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "EqIsolate");
  llvm::Function *F = getFunctionChecked(*M, "f");
  const llvm::Value *a = F->getArg(0);
  const llvm::Value *b = F->getArg(1);
  const llvm::Value *c = F->getArg(2);
  const llvm::Value *unseen = F->getArg(3);
  const llvm::Value *reg1 = F->getArg(4);
  const llvm::Value *reg2 = F->getArg(5);

  lotus::sifa::EqState s(false);
  s.unite(a, b);
  s.unite(b, c);
  s.setMemory(reg1, a);
  s.setMemory(reg2, unseen);

  // Fast-path isolate on unseen key clears memory pointing to it without
  // materializing it in parent_.
  s.isolate(unseen);
  EXPECT_EQ(s.getMemory(reg2), nullptr);
  EXPECT_EQ(s.keys().count(unseen), 0u);

  // Isolate the current root of {a, b, c}; remaining two stay unified, root is
  // erased as a singleton, and reg1 updates to the surviving representative.
  const llvm::Value *root = s.find(a);
  std::vector<const llvm::Value *> others;
  for (const llvm::Value *v : {a, b, c}) {
    if (v != root)
      others.push_back(v);
  }
  ASSERT_EQ(others.size(), 2u);

  s.isolate(root);
  EXPECT_EQ(s.keys().count(root), 0u);
  EXPECT_EQ(s.find(others[0]), s.find(others[1]));
  EXPECT_NE(s.find(root), s.find(others[0]));
  EXPECT_EQ(s.getMemory(reg1), s.find(others[0]));

  // Isolate remaining class representative: memory mapped to the now-unlinked
  // element is updated/cleared appropriately as class dissolves.
  const llvm::Value *remRoot = s.find(others[0]);
  const llvm::Value *lastElem = (remRoot == others[0]) ? others[1] : others[0];
  s.isolate(remRoot);
  EXPECT_EQ(s.keys().count(remRoot), 0u);
  EXPECT_EQ(s.getMemory(reg1), lastElem);
  s.isolate(lastElem);
  EXPECT_EQ(s.keys().count(lastElem), 0u);
  EXPECT_EQ(s.getMemory(reg1), nullptr);
}

TEST(SifaDagInterpreter, SwitchMultiCaseAndCaseDefaultRefinementIsSoundAcrossDomains) {
  const char *ir = R"IR(
    define i32 @multi_case(i32 %sel) {
    entry:
      switch i32 %sel, label %def [
        i32 1, label %target
        i32 5, label %target
      ]
    target:
      %isFive = icmp eq i32 %sel, 5
      br i1 %isFive, label %onlyFive, label %other
    onlyFive:
      ret i32 %sel
    other:
      ret i32 %sel
    def:
      ret i32 0
    }

    define void @same_branch_target(i1 %c) {
    entry:
      br i1 %c, label %join, label %join
    join:
      br i1 %c, label %thenBB, label %elseBB
    thenBB:
      ret void
    elseBB:
      ret void
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SwitchMultiCaseSoundness");

  llvm::Function *mc = getFunctionChecked(*M, "multi_case");
  const llvm::BasicBlock *onlyFive = getBlockByName(*mc, "onlyFive");
  const llvm::BasicBlock *other = getBlockByName(*mc, "other");
  ASSERT_NE(onlyFive, nullptr);
  ASSERT_NE(other, nullptr);
  const llvm::Value *selArg = mc->getArg(0);

  // Interval: multi-case hull [1, 5] preserves reachability of both %sel==5 and %sel!=5.
  auto ivFive = lotus::sifa::analyzeToWithIntervalDomain(
      *mc, *onlyFive, lotus::sifa::IntervalState(false));
  EXPECT_FALSE(ivFive.isBottom());
  EXPECT_EQ(ivFive.get(selArg), lotus::sifa::Interval::point(5));
  auto ivOther = lotus::sifa::analyzeToWithIntervalDomain(
      *mc, *other, lotus::sifa::IntervalState(false));
  EXPECT_FALSE(ivOther.isBottom());

  // Octagon: multi-case hull [1, 5] allows %onlyFive without falsely ruling it out.
  auto octFive = lotus::sifa::analyzeToWithOctagonDomain(
      *mc, *onlyFive, lotus::sifa::OctagonState(false));
  EXPECT_FALSE(octFive.isBottom());
  expectOctagonPoint(octFive, selArg, 5);

  // Eq & ExplicitValue: must not collapse %sel to 1 when 5 also targets %target.
  auto eqFive = lotus::sifa::analyzeToWithEqDomain(
      *mc, *onlyFive, lotus::sifa::EqState(false));
  EXPECT_FALSE(eqFive.isBottom());
  auto expFive = lotus::sifa::analyzeToWithExplicitValueDomain(
      *mc, *onlyFive, lotus::sifa::ExplicitValueState(false));
  EXPECT_FALSE(expFive.isBottom());

  // Conditional branch where both true and false edges target %join must not
  // pin %c to true, leaving %elseBB reachable across all domains.
  llvm::Function *sb = getFunctionChecked(*M, "same_branch_target");
  const llvm::BasicBlock *elseBB = getBlockByName(*sb, "elseBB");
  ASSERT_NE(elseBB, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeToWithIntervalDomain(
                   *sb, *elseBB, lotus::sifa::IntervalState(false))
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithOctagonDomain(
                   *sb, *elseBB, lotus::sifa::OctagonState(false))
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithEqDomain(
                   *sb, *elseBB, lotus::sifa::EqState(false))
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithExplicitValueDomain(
                   *sb, *elseBB, lotus::sifa::ExplicitValueState(false))
                   .isBottom());
}

TEST(SifaDagInterpreter, BitwiseAndXorSignedTruncationAndI1SignedCmpSoundness) {
  const char *ir = R"IR(
    define i32 @bitwise_and_range(i32 %a, i32 %b) {
    entry:
      %ca = icmp sge i32 %a, 0
      %ca2 = icmp sle i32 %a, 8
      %cb = icmp sge i32 %b, 0
      %cb2 = icmp sle i32 %b, 7
      %c1 = and i1 %ca, %ca2
      %c2 = and i1 %cb, %cb2
      br i1 %ca, label %s1, label %dead
    s1:
      br i1 %ca2, label %s2, label %dead
    s2:
      br i1 %cb, label %s3, label %dead
    s3:
      br i1 %cb2, label %s4, label %dead
    s4:
      %m = and i32 %a, %b
      %isSeven = icmp eq i32 %m, 7
      br i1 %isSeven, label %ok, label %dead
    ok:
      ret i32 %m
    dead:
      ret i32 0
    }

    define i32 @xor_negative_and_trunc_signed(i32 %x) {
    entry:
      %notx = xor i32 %x, -1
      %isNeg = icmp slt i32 %notx, 0
      br i1 %isNeg, label %check_trunc, label %dead
    check_trunc:
      %t = trunc i32 255 to i8
      %isMinusOne = icmp eq i8 %t, -1
      br i1 %isMinusOne, label %check_select, label %dead
    check_select:
      %sel = select i1 true, i32 42, i32 99
      %cmpSel = icmp eq i32 %sel, 42
      br i1 %cmpSel, label %ok, label %dead
    ok:
      ret i32 %sel
    dead:
      ret i32 0
    }

    define i32 @i1_signed_cmp() {
    entry:
      %slt = icmp slt i1 true, false
      br i1 %slt, label %ok, label %dead
    ok:
      ret i32 1
    dead:
      ret i32 0
    }
  )IR";

  llvm::LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "BitwiseAndI1SignedCmp");

  llvm::Function *andFn = getFunctionChecked(*M, "bitwise_and_range");
  const llvm::BasicBlock *andOk = getBlockByName(*andFn, "ok");
  ASSERT_NE(andOk, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeToWithIntervalDomain(
                   *andFn, *andOk, lotus::sifa::IntervalState(false))
                   .isBottom());

  llvm::Function *xorFn = getFunctionChecked(*M, "xor_negative_and_trunc_signed");
  const llvm::BasicBlock *xorOk = getBlockByName(*xorFn, "ok");
  const llvm::BasicBlock *xorDead = getBlockByName(*xorFn, "dead");
  ASSERT_NE(xorOk, nullptr);
  ASSERT_NE(xorDead, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeToWithIntervalDomain(
                   *xorFn, *xorOk, lotus::sifa::IntervalState(false))
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithOctagonDomain(
                   *xorFn, *xorOk, lotus::sifa::OctagonState(false))
                   .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithExplicitValueDomain(
                   *xorFn, *xorOk, lotus::sifa::ExplicitValueState(false))
                   .isBottom());

  llvm::Function *signedI1Fn = getFunctionChecked(*M, "i1_signed_cmp");
  const llvm::BasicBlock *sOk = getBlockByName(*signedI1Fn, "ok");
  const llvm::BasicBlock *sDead = getBlockByName(*signedI1Fn, "dead");
  ASSERT_NE(sOk, nullptr);
  ASSERT_NE(sDead, nullptr);
  EXPECT_FALSE(lotus::sifa::analyzeToWithIntervalDomain(
                   *signedI1Fn, *sOk, lotus::sifa::IntervalState(false))
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeToWithIntervalDomain(
                  *signedI1Fn, *sDead, lotus::sifa::IntervalState(false))
                  .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithOctagonDomain(
                   *signedI1Fn, *sOk, lotus::sifa::OctagonState(false))
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeToWithOctagonDomain(
                  *signedI1Fn, *sDead, lotus::sifa::OctagonState(false))
                  .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithExplicitValueDomain(
                   *signedI1Fn, *sOk, lotus::sifa::ExplicitValueState(false))
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeToWithExplicitValueDomain(
                  *signedI1Fn, *sDead, lotus::sifa::ExplicitValueState(false))
                  .isBottom());
  EXPECT_FALSE(lotus::sifa::analyzeToWithEqDomain(
                   *signedI1Fn, *sOk, lotus::sifa::EqState(false))
                   .isBottom());
  EXPECT_TRUE(lotus::sifa::analyzeToWithEqDomain(
                  *signedI1Fn, *sDead, lotus::sifa::EqState(false))
                  .isBottom());
}

TEST(SifaDagInterpreter, OctagonMatrixConnectedComponentPackingClosure) {
  lotus::sifa::OctagonMatrix m(5);
  // Cluster {0, 1}: v1 - v0 <= 3, v0 <= 10 (-2v0? no, +2v0 = -10..10), -v1 <= 4.
  m.setMin(2 * 0, 2 * 1, 3);     // v1 - v0 <= 3
  m.setMin(2 * 0 + 1, 2 * 0, 20); // +v0 <= 10 (2*v0 <= 20)
  m.setMin(2 * 1, 2 * 1 + 1, 8);  // -v1 <= 4 (-2*v1 <= 8)
  // Unary cluster {2}: v2 in [1, 5] => 2*v2 <= 10, -2*v2 <= -2
  m.setMin(2 * 2 + 1, 2 * 2, 10);
  m.setMin(2 * 2, 2 * 2 + 1, -2);
  // Cluster {3, 4}: v4 - v3 <= 2 and v3 - v4 <= -1 (inconsistent: -1 + 2 = 1 OK; check closure)
  m.setMin(2 * 3, 2 * 4, 2);
  m.setMin(2 * 4, 2 * 3, -1);

  const auto comps = m.connectedComponents();
  ASSERT_EQ(comps.size(), 3u);
  EXPECT_EQ(comps[0], (std::vector<std::size_t>{0, 1}));
  EXPECT_EQ(comps[1], (std::vector<std::size_t>{2}));
  EXPECT_EQ(comps[2], (std::vector<std::size_t>{3, 4}));

  EXPECT_TRUE(m.hasBinaryConstraintOnVar(0));
  EXPECT_FALSE(m.hasBinaryConstraintOnVar(2));
  EXPECT_TRUE(m.hasBinaryConstraintOnVar(3));

  const auto closed = m.strongClosure();
  EXPECT_FALSE(closed.hasNegativeSelfLoop());
  EXPECT_EQ(closed.get(2 * 2 + 1, 2 * 2), std::optional<int64_t>(10));
  EXPECT_EQ(closed.get(2 * 2, 2 * 2 + 1), std::optional<int64_t>(-2));
  // Transitive self/binary checks within {0,1} and {3,4}: v4 - v3 <= 2 and v3 - v4 <= -1 => v3 - v3 >= 0, v4 - v4 >= 0
  EXPECT_EQ(closed.get(2 * 3, 2 * 4), std::optional<int64_t>(2));
  EXPECT_EQ(closed.get(2 * 4, 2 * 3), std::optional<int64_t>(-1));
  // Strong closure combines unary bounds across graph components.
  EXPECT_EQ(closed.get(2 * 0, 2 * 2), std::optional<int64_t>(12));
}

} // namespace
