#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Engine/InterproceduralAnalyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/Config.h"

#include "TestUtils/LLVMHelpers.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace llvm;
using namespace lotus::unittest;
using namespace symabs_ai;

namespace {

static configparser::Config makeInterConfig(const char *domainSpec = "Interval",
                                            const char *fragStrat = "Edges",
                                            bool assumeNoUndef = false) {
  configparser::Config cfg;
  cfg.set("AbstractDomain", "Variant", StringRef(domainSpec));
  cfg.set("Analyzer", "Variant", StringRef("UnilateralAnalyzer"));
  cfg.set("FragmentDecomposition", "Strategy", StringRef(fragStrat));
  cfg.set("FunctionContext", "RepresentAllInstructions", true);
  cfg.set("FunctionContext", "AssumeNoUndef", assumeNoUndef);
  cfg.set("ModuleContext", "Recursive", false);
  cfg.set("MemoryModel", "Variant", StringRef("RegionModel"));
  cfg.set("AliasAnalysis", "Variant", StringRef("seadsa-ci"));
  cfg.set("Analyzer", "SolverTimeoutMs", 2000);
  return cfg;
}

static PropertyCheckReport runInterCheck(Module &M, Function *entry,
                                         ArrayRef<PropertyKind> props,
                                         InterproceduralOptions ipOpts,
                                         const char *domainSpec = "Interval, RegionValues",
                                         const char *fragStrat = "Edges",
                                         bool assumeNoUndef = false) {
  auto aa = createVerificationAliasAnalysis(M, "seadsa-ci");
  HeapRegionOracle oracle(M, aa.get());
  configparser::Config cfg = makeInterConfig(domainSpec, fragStrat, assumeNoUndef);
  if (entry && entry->getName() == "main")
    cfg.set("RegionModel", "SeedEntryGlobals", true);
  ModuleContext mctx(&M, cfg);
  mctx.setHeapRegionOracle(&oracle);

  Function *entriesArr[] = {entry};
  InterproceduralAnalyzer inter(mctx, entriesArr, ipOpts);
  inter.analyze();

  PropertyCheckReport report;
  report.properties.assign(props.begin(), props.end());
  const Function *cEntries[] = {entry};
  const auto mustBlocks = computeMustReachableBlocks(cEntries);
  auto hook = inter.makeCheckCallHook();

  for (Function *fn : inter.reachableFunctions()) {
    const FunctionContext *fctx = inter.functionContextFor(fn);
    if (!fctx)
      continue;
    for (BasicBlock &bb : *fn) {
      checkBlockWithSymAbsState(*fctx, &bb, inter.at(fn, &bb), props, report,
                                hook, mustBlocks.count(&bb) > 0, &oracle,
                                nullptr);
    }
  }
  return report;
}

TEST(SymAbsAIInterprocedural,
     TopDownContextSensitivityPropagatesCallerArgsAndMultiContext) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define void @checked_callee(i32* %p, i32 %n) {
    entry:
      %p_nn = icmp ne i32* %p, null
      %zp = zext i1 %p_nn to i32
      call void @__VERIFIER_assert(i32 %zp)

      %n_pos = icmp sgt i32 %n, 0
      %zn = zext i1 %n_pos to i32
      call void @__VERIFIER_assert(i32 %zn)
      ret void
    }

    define void @checked_mem_and_scalar(i32** %pp, i32 %n) {
    entry:
      %loaded = load i32*, i32** %pp
      %p_nn = icmp ne i32* %loaded, null
      %zp = zext i1 %p_nn to i32
      call void @__VERIFIER_assert(i32 %zp)

      %n_pos = icmp sgt i32 %n, 0
      %zn = zext i1 %n_pos to i32
      call void @__VERIFIER_assert(i32 %zn)
      ret void
    }

    define i32 @main() {
    entry:
      %x = alloca i32
      store i32 1, i32* %x
      call void @checked_callee(i32* %x, i32 5)
      ret i32 0
    }

    define i32 @main_mem() {
    entry:
      %x = alloca i32
      %pp = alloca i32*
      store i32* %x, i32** %pp
      call void @checked_mem_and_scalar(i32** %pp, i32 5)
      ret i32 0
    }

    define i32 @main_mixed(i1 %cond) {
    entry:
      %x = alloca i32
      br i1 %cond, label %good, label %bad
    good:
      call void @checked_callee(i32* %x, i32 5)
      ret i32 0
    bad:
      call void @checked_callee(i32* null, i32 -1)
      ret i32 1
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SymAbsAITopDown");
  Function *mainFn = getFunctionChecked(*M, "main");
  Function *memMainFn = getFunctionChecked(*M, "main_mem");
  Function *mixedFn = getFunctionChecked(*M, "main_mixed");
  Function *calleeFn = getFunctionChecked(*M, "checked_callee");

  // 1. Standalone intraprocedural on checked_callee loses caller invariants -> Warnings.
  {
    auto aa = createVerificationAliasAnalysis(*M, "seadsa-ci");
    HeapRegionOracle oracle(*M, aa.get());
    ModuleContext mctx(M.get(),
                       makeInterConfig("Interval, ValidRegion, RegionValues"));
    mctx.setHeapRegionOracle(&oracle);
    FunctionContext fctx(calleeFn, &mctx);
    auto frags = FragmentDecomposition::For(fctx);
    auto analyzer = Analyzer::New(fctx, frags, DomainConstructor(fctx.getConfig()));
    PropertyCheckReport intraRep = checkFunctionProperties(
        analyzer.get(), calleeFn, {PropertyKind::Assertion}, &oracle);
    EXPECT_EQ(intraRep.byProperty.at(PropertyKind::Assertion).safe, 0u);
    EXPECT_EQ(intraRep.byProperty.at(PropertyKind::Assertion).warning, 2u);
  }

  // 2. Top-down interprocedural proves checked_callee's assertions Safe under main!
  for (const char *strat : {"Edges", "Headers"}) {
    PropertyCheckReport rep = runInterCheck(
        *M, mainFn, {PropertyKind::Assertion}, InterproceduralOptions{},
        "Interval, ValidRegion, RegionValues", strat);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 2u) << strat;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              0u)
        << strat;
  }

  // 2b. Default Interval + RegionValues proves memory-slot pointer non-null + scalar arg.
  {
    PropertyCheckReport memRep = runInterCheck(
        *M, memMainFn, {PropertyKind::Assertion}, InterproceduralOptions{},
        "Interval, RegionValues", "Edges");
    EXPECT_EQ(memRep.byProperty.at(PropertyKind::Assertion).safe, 2u);
    EXPECT_EQ(
        memRep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 0u);
  }

  // 3. Mixed safe + unsafe calling contexts must preserve the violation.
  PropertyCheckReport mixedRep = runInterCheck(
      *M, mixedFn, {PropertyKind::Assertion}, InterproceduralOptions{},
      "Interval, ValidRegion, RegionValues");
  EXPECT_GE(mixedRep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
            2u);
}

TEST(SymAbsAIInterprocedural,
     UnboundedCacheDepthCallStringsMemoryAndRecursiveFlag) {
  std::string ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @id(i32 %x) {
    entry:
      ret i32 %x
    }

    define i32 @relay(i32 %y) {
    entry:
      %z = call i32 @id(i32 %y)
      ret i32 %z
    }

    define void @write_slot(i32* %p) {
    entry:
      store i32 42, i32* %p
      ret void
    }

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

    define i32 @pos_or_rec(i32 %n) {
    entry:
      %c = icmp sgt i32 %n, 0
      br i1 %c, label %rec, label %base
    rec:
      %n1 = sub i32 %n, 1
      %r = call i32 @pos_or_rec(i32 %n1)
      %r1 = or i32 %r, 1
      ret i32 %r1
    base:
      ret i32 1
    }

    define i32 @clamp_rec(i32 %n) {
    entry:
      %c = icmp sgt i32 %n, 0
      br i1 %c, label %rec, label %base
    rec:
      %n1 = sub i32 %n, 1
      %r = call i32 @clamp_rec(i32 %n1)
      %lt = icmp slt i32 %r, 100
      %inc = add i32 %r, 1
      %r1 = select i1 %lt, i32 %inc, i32 100
      ret i32 %r1
    base:
      ret i32 1
    }
  )IR";

  // 20-hop acyclic call chain.
  for (int i = 19; i >= 0; --i) {
    ir += "define i32 @chain_" + std::to_string(i) + "(i32 %v) {\nentry:\n";
    if (i == 19) {
      ir += "  ret i32 %v\n}\n";
    } else {
      ir += "  %r = call i32 @chain_" + std::to_string(i + 1) + "(i32 %v)\n";
      ir += "  ret i32 %r\n}\n";
    }
  }

  ir += R"IR(
    define i32 @main() {
    entry:
      %c0 = call i32 @id(i32 0)
      %c1 = call i32 @id(i32 1)
      %c2 = call i32 @id(i32 2)
      %c3 = call i32 @id(i32 3)
      %c4 = call i32 @id(i32 4)
      %c5 = call i32 @id(i32 5)
      %c6 = call i32 @id(i32 6)
      %c7 = call i32 @id(i32 7)
      %c8 = call i32 @id(i32 8)
      %c9 = call i32 @id(i32 9)
      %ok9 = icmp eq i32 %c9, 9
      %z9 = zext i1 %ok9 to i32
      call void @__VERIFIER_assert(i32 %z9)

      %deep = call i32 @chain_0(i32 77)
      %okd = icmp eq i32 %deep, 77
      %zd = zext i1 %okd to i32
      call void @__VERIFIER_assert(i32 %zd)

      %r1 = call i32 @relay(i32 10)
      %r2 = call i32 @relay(i32 20)
      %sum = add nsw i32 %r1, %r2
      %oks = icmp eq i32 %sum, 30
      %zs = zext i1 %oks to i32
      call void @__VERIFIER_assert(i32 %zs)

      %slot = alloca i32
      store i32 1, i32* %slot
      call void @write_slot(i32* %slot)
      %sv = load i32, i32* %slot
      %okm = icmp eq i32 %sv, 42
      %zm = zext i1 %okm to i32
      call void @__VERIFIER_assert(i32 %zm)
      ret i32 0
    }

    define i32 @main_rec(i32 %k) {
    entry:
      %p = call i32 @pos_rec(i32 %k)
      %pos = icmp sge i32 %p, 1
      %zp = zext i1 %pos to i32
      call void @__VERIFIER_assert(i32 %zp)

      %q = call i32 @pos_or_rec(i32 %k)
      %qpos = icmp sge i32 %q, 1
      %zq = zext i1 %qpos to i32
      call void @__VERIFIER_assert(i32 %zq)

      %r = call i32 @clamp_rec(i32 %k)
      %rge = icmp sge i32 %r, 1
      %rle = icmp sle i32 %r, 100
      %rboth = and i1 %rge, %rle
      %zr = zext i1 %rboth to i32
      call void @__VERIFIER_assert(i32 %zr)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SymAbsAIClamParity");
  Function *mainFn = getFunctionChecked(*M, "main");
  Function *recMain = getFunctionChecked(*M, "main_rec");

  // 1. 10 distinct cached calls (>8), 20-hop chain (>16), 2-hop relay, memory write.
  PropertyCheckReport rep = runInterCheck(
      *M, mainFn, {PropertyKind::Assertion}, InterproceduralOptions{});
  EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 4u);
  EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
            0u);

  // 1b. Setting explicit cache cap=1 with callstring-depth=0 falls back to TOP on %c9.
  InterproceduralOptions cappedOpts;
  cappedOpts.callStringDepth = 0;
  cappedOpts.maxCacheEntriesPerCallee = 1;
  PropertyCheckReport cappedRep = runInterCheck(
      *M, mainFn, {PropertyKind::Assertion}, cappedOpts);
  EXPECT_GE(cappedRep.byProperty.at(PropertyKind::Assertion).warning, 1u);

  // 2. Recursion conservative by default, precise with analyzeRecursiveFunctions.
  InterproceduralOptions noRec;
  noRec.analyzeRecursiveFunctions = false;
  PropertyCheckReport noRecRep = runInterCheck(
      *M, recMain, {PropertyKind::Assertion}, noRec, "Interval, RegionValues",
      "Edges", /*assumeNoUndef=*/true);
  EXPECT_EQ(noRecRep.byProperty.at(PropertyKind::Assertion).warning, 3u);

  InterproceduralOptions withRec;
  withRec.analyzeRecursiveFunctions = true;
  PropertyCheckReport recRep = runInterCheck(
      *M, recMain, {PropertyKind::Assertion}, withRec, "Interval, RegionValues",
      "Edges", /*assumeNoUndef=*/true);
  EXPECT_EQ(recRep.byProperty.at(PropertyKind::Assertion).safe, 3u);
  EXPECT_EQ(recRep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
            0u);
}

} // namespace
