#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Driver/Backend.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/PrettyPrinter.h"

#include "TestUtils/LLVMHelpers.h"

#include "gtest/gtest.h"

#include <llvm/IR/Module.h>

#include <sstream>
#include <string>
#include <vector>

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {

static symabs_ai::PropertyCheckReport
runDirectSymAbsChecks(Module &M, Function &F,
                      ArrayRef<PropertyKind> properties,
                      const char *domainVariant = "Interval",
                      const char *memModel = "NoMemory") {
  symabs_ai::configparser::Config cfg;
  cfg.set("FunctionContext", "RepresentAllInstructions", true);
  cfg.set("AbstractDomain", "Variant", StringRef(domainVariant));
  cfg.set("MemoryModel", "Variant", StringRef(memModel));
  cfg.set("Analyzer", "WideningDelay", 16);
  symabs_ai::ModuleContext mctx(&M, cfg);
  symabs_ai::FunctionContext fctx(&F, &mctx);
  auto frags = symabs_ai::FragmentDecomposition::For(fctx);
  symabs_ai::DomainConstructor dom(fctx.getConfig());
  auto analyzer = symabs_ai::Analyzer::New(fctx, frags, dom);
  return symabs_ai::checkFunctionProperties(analyzer.get(), &F, properties);
}

static symabs_ai::PropertyCheckReport runDirectSymAbsRegionChecks(
    Module &M, Function &F, ArrayRef<PropertyKind> properties,
    const char *domainVariant = "Interval, RegionValues",
    const char *aaVariant = "seadsa", bool seedEntryGlobals = false) {
  symabs_ai::configparser::Config cfg;
  cfg.set("FunctionContext", "RepresentAllInstructions", true);
  cfg.set("AbstractDomain", "Variant", StringRef(domainVariant));
  cfg.set("MemoryModel", "Variant", StringRef("RegionModel"));
  cfg.set("AliasAnalysis", "Variant", StringRef(aaVariant));
  cfg.set("RegionModel", "SeedEntryGlobals", seedEntryGlobals);
  cfg.set("Analyzer", "WideningDelay", 16);
  cfg.set("Analyzer", "SolverTimeoutMs", 2000);
  auto aa = symabs_ai::createVerificationAliasAnalysis(M, aaVariant);
  symabs_ai::HeapRegionOracle oracle(M, aa.get());
  symabs_ai::ModuleContext mctx(&M, cfg);
  mctx.setHeapRegionOracle(&oracle);
  symabs_ai::FunctionContext fctx(&F, &mctx);
  auto frags = symabs_ai::FragmentDecomposition::For(fctx);
  symabs_ai::DomainConstructor dom(fctx.getConfig());
  auto analyzer = symabs_ai::Analyzer::New(fctx, frags, dom);
  return symabs_ai::checkFunctionProperties(analyzer.get(), &F, properties,
                                            &oracle);
}

TEST(PlasmaPropertyChecker, AssertionChecksAndPostAssertAssumption) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare void @__assert_fail(i8*, i8*, i32, i8*) noreturn

    define i32 @test_asserts(i32 %x, i32 %y) {
    entry:
      %pos = icmp sgt i32 %x, 0
      br i1 %pos, label %safe_bb, label %check_unsat

    safe_bb:
      %z = zext i1 %pos to i32
      call void @__VERIFIER_assert(i32 %z)
      br label %assume_bb

    assume_bb:
      call void @__VERIFIER_assert(i32 %y)
      %div = sdiv i32 100, %y
      br label %fail_check

    fail_check:
      call void @__VERIFIER_assert(i32 0)
      ret i32 %div

    check_unsat:
      %gt5 = icmp sgt i32 %x, 5
      br i1 %gt5, label %impossible, label %ok_exit

    impossible:
      call void @__assert_fail(i8* null, i8* null, i32 1, i8* null)
      unreachable

    ok_exit:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "PropertyAssert");
  Function *F = getFunctionChecked(*M, "test_asserts");

  const PropertyKind props[] = {PropertyKind::Assertion,
                                PropertyKind::DivisionByZero};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    // 1 safe (safe_bb), 2 warnings (assume_bb %y and conditional fail_check 0),
    // 0 errors (fail_check is conditional, not must-reachable),
    // 1 unreachable (__assert_fail in impossible branch).
    EXPECT_EQ(ac.safe, 1u) << dom;
    EXPECT_EQ(ac.warning, 2u) << dom;
    EXPECT_EQ(ac.error, 0u) << dom;
    EXPECT_EQ(ac.unreachable, 1u) << dom;

    // DivisionByZero after __VERIFIER_assert(%y) is Safe via post-assert
    // NonZeroDomain assumption!
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.safe, 1u) << dom;
    EXPECT_EQ(dc.warning, 0u) << dom;
    EXPECT_EQ(dc.error, 0u) << dom;
  }

  // Plasma --symabs check
  {
    PlasmaPropertyOptions symOpts;
    symOpts.useSymAbs = true;
    symOpts.abstractDomain = "Interval";
    PropertyCheckReport plasmaSymRep =
        analyzeFunctionProperties(*M, *F, props, symOpts);
    const auto &ssac = plasmaSymRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ssac.safe, 1u);
    EXPECT_EQ(ssac.warning, 2u);
    EXPECT_EQ(ssac.error, 0u);
    EXPECT_EQ(ssac.unreachable, 1u);
    EXPECT_EQ(
        plasmaSymRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  }

  // SymAbsAI direct check
  auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
  const auto &sac = symRep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(sac.safe, 1u);
  EXPECT_EQ(sac.warning, 2u);
  EXPECT_EQ(sac.error, 0u);
  EXPECT_EQ(sac.unreachable, 1u);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
}

TEST(PlasmaPropertyChecker, UnconditionalEntryAndStraightLineCalleeReportErrors) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare void @__assert_fail(i8*, i8*, i32, i8*) noreturn

    define void @always_fails_leaf() {
    entry:
      call void @__assert_fail(i8* null, i8* null, i32 1, i8* null)
      unreachable
    }

    define void @straight_line_helper() {
    entry:
      br label %next
    next:
      call void @always_fails_leaf()
      ret void
    }

    define void @cond_fails(i32 %c) {
    entry:
      %tobool = icmp ne i32 %c, 0
      br i1 %tobool, label %bad, label %ok
    bad:
      call void @__VERIFIER_assert(i32 0)
      ret void
    ok:
      ret void
    }

    define i32 @entry_errors(i32 %c) {
    entry:
      %z = sdiv i32 10, 0
      %s = shl i32 1, 32
      %o = add nsw i32 2147483647, 1
      %nv = load i32, i32* null
      %arr = alloca [2 x i32]
      %oob = getelementptr [2 x i32], [2 x i32]* %arr, i64 0, i64 2
      store i32 1, i32* %oob
      call void @straight_line_helper()
      ret i32 %nv
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "UnconditionalErrors");
  Function *entryFn = getFunctionChecked(*M, "entry_errors");
  Function *condFn = getFunctionChecked(*M, "cond_fails");
  const PropertyKind allProps[] = {
      PropertyKind::Assertion,       PropertyKind::DivisionByZero,
      PropertyKind::ShiftOutOfBounds, PropertyKind::SignedIntOverflow,
      PropertyKind::NullDereference,  PropertyKind::BufferOverflow};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    opt.interprocedural = true;
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{entryFn}, allProps, opt);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::DivisionByZero).error, 1u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::ShiftOutOfBounds).error, 1u)
        << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::SignedIntOverflow).error, 1u)
        << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::NullDereference).error, 1u)
        << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::BufferOverflow).error, 1u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).error, 1u) << dom;

    PropertyCheckReport condRep = analyzeFunctionProperties(
        *M, *condFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(condRep.byProperty.at(PropertyKind::Assertion).error, 0u) << dom;
    EXPECT_EQ(condRep.byProperty.at(PropertyKind::Assertion).warning, 1u)
        << dom;
  }

  PlasmaPropertyOptions symOpts;
  symOpts.useSymAbs = true;
  symOpts.interprocedural = true;
  symOpts.abstractDomain = "Interval";
  PropertyCheckReport plasmaSymRep = analyzeInterproceduralProperties(
      *M, ArrayRef<const Function *>{entryFn}, allProps, symOpts);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::DivisionByZero).error, 1u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::ShiftOutOfBounds).error, 1u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::SignedIntOverflow).error,
            1u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::NullDereference).error, 1u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::Assertion).error, 1u);

  auto condSymRep =
      runDirectSymAbsChecks(*M, *condFn, {PropertyKind::Assertion}, "Interval");
  EXPECT_EQ(condSymRep.byProperty.at(PropertyKind::Assertion).error, 0u);
  EXPECT_EQ(condSymRep.byProperty.at(PropertyKind::Assertion).warning, 1u);

  auto directRep = runDirectSymAbsChecks(*M, *entryFn, allProps, "Interval");
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::DivisionByZero).error, 1u);
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::ShiftOutOfBounds).error, 1u);
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::SignedIntOverflow).error, 1u);
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::NullDereference).error, 1u);
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u);
}

TEST(PlasmaPropertyChecker, DivisionByZeroAllOutcomesAcrossDomains) {
  const char *ir = R"IR(
    define i32 @div_cases(i32 %d, i32 %u) {
    entry:
      %nz = icmp ne i32 %d, 0
      br i1 %nz, label %safe_ne, label %zero_branch

    safe_ne:
      %q1 = sdiv i32 42, %d
      %pos = icmp sge i32 %u, 1
      br i1 %pos, label %safe_ge, label %unknown_branch

    safe_ge:
      %q2 = sdiv i32 %q1, %u
      ret i32 %q2

    unknown_branch:
      %q3 = urem i32 99, %u
      ret i32 %q3

    zero_branch:
      %bad = sdiv i32 10, %d
      ret i32 %bad
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "DivZero");
  Function *F = getFunctionChecked(*M, "div_cases");

  for (const char *dom : {"Interval", "Octagon", "Eq", "ExplicitValue"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::DivisionByZero}, opt);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_GE(dc.safe, 1u) << dom;
    EXPECT_GE(dc.warning, 1u) << dom;
    EXPECT_EQ(dc.error, 0u) << dom;
    EXPECT_EQ(dc.total(), 4u) << dom;
  }

  auto symRep = runDirectSymAbsChecks(
      *M, *F, {PropertyKind::DivisionByZero}, "Interval");
  const auto &sdc = symRep.byProperty.at(PropertyKind::DivisionByZero);
  EXPECT_EQ(sdc.safe, 1u);    // %u >= 1
  EXPECT_EQ(sdc.warning, 3u); // zero_branch is conditional -> Warning
  EXPECT_EQ(sdc.error, 0u);
  EXPECT_EQ(sdc.total(), 4u);
}

TEST(PlasmaPropertyChecker, ShiftOutOfBoundsAndSignedOverflowAndSdivMin) {
  const char *ir = R"IR(
    define i32 @arith_cases(i32 %x, i32 %y, i32 %s) {
    entry:
      %x0 = icmp sge i32 %x, 0
      %x1 = icmp sle i32 %x, 100
      %xok = and i1 %x0, %x1
      %s0 = icmp sge i32 %s, 0
      %s1 = icmp slt i32 %s, 32
      %sok = and i1 %s0, %s1
      %both = and i1 %xok, %sok
      br i1 %both, label %safe_bb, label %bad_bb

    safe_bb:
      %sh_safe = shl i32 %x, %s
      %add_safe = add nsw i32 %x, 50
      %add_zero = add nsw i32 %y, 0
      %sub_self = sub nsw i32 %y, %y
      %mul_one = mul nsw i32 %y, 1
      %wrap_ok = add i32 2147483647, 1
      %sdiv_safe = sdiv i32 %x, 2
      ret i32 %wrap_ok

    bad_bb:
      %sh_oob = shl i32 1, 32
      %add_ovf = add nsw i32 2147483647, 1
      %div_min = sdiv i32 -2147483648, -1
      ret i32 %div_min
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "ShiftAndOverflow");
  Function *F = getFunctionChecked(*M, "arith_cases");

  const PropertyKind props[] = {PropertyKind::ShiftOutOfBounds,
                                PropertyKind::SignedIntOverflow};

  // SymAbsAI with --abstract-domain=Interval proves Safe for `sh_safe`,
  // `add_safe`, `add_zero`, `sub_self`, `mul_one`, `sdiv_safe`, while
  // conditional `bad_bb` sites report Warning rather than false Error.
  auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
  const auto &sc = symRep.byProperty.at(PropertyKind::ShiftOutOfBounds);
  EXPECT_EQ(sc.safe, 1u);
  EXPECT_EQ(sc.warning, 1u);
  EXPECT_EQ(sc.error, 0u);
  const auto &oc = symRep.byProperty.at(PropertyKind::SignedIntOverflow);
  EXPECT_EQ(oc.safe, 5u);
  EXPECT_EQ(oc.warning, 2u);
  EXPECT_EQ(oc.error, 0u);

  // Plasma --symabs
  PlasmaPropertyOptions symOpts;
  symOpts.useSymAbs = true;
  symOpts.abstractDomain = "Interval";
  PropertyCheckReport plasmaSymRep =
      analyzeFunctionProperties(*M, *F, props, symOpts);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::ShiftOutOfBounds).safe, 1u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::ShiftOutOfBounds).warning,
            1u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::ShiftOutOfBounds).error, 0u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::SignedIntOverflow).safe, 5u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::SignedIntOverflow).warning,
            2u);
  EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::SignedIntOverflow).error,
            0u);

  // Native Plasma Interval now also refines nested i1 `and` guards, proving
  // sh_safe and all safe arithmetic sites cleanly!
  PlasmaPropertyOptions natOpts;
  natOpts.abstractDomain = "Interval";
  PropertyCheckReport natRep =
      analyzeFunctionProperties(*M, *F, props, natOpts);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::ShiftOutOfBounds).safe, 1u);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::ShiftOutOfBounds).warning, 1u);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::ShiftOutOfBounds).error, 0u);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::SignedIntOverflow).safe, 5u);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::SignedIntOverflow).warning, 2u);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::SignedIntOverflow).error, 0u);
}

TEST(PlasmaPropertyChecker, LeftShiftWrapContractsAreIndependent) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    define i8 @shifts(i8 %x, i8 %count) {
    entry:
      %plain = shl i8 64, 1
      %negative = shl nsw i8 -64, 1
      %identity = shl nuw nsw i8 %x, 0
      %unknown = shl nuw nsw i8 %x, %count
      %sign = shl nuw nsw i8 64, 1
      %high = shl nuw nsw i8 -1, 1
      ret i8 %unknown
    }
  )IR", "ShiftWrap");
  auto *F = getFunctionChecked(*M, "shifts");
  const auto signedKind = PropertyKind::SignedIntOverflow;
  const auto unsignedKind = PropertyKind::UnsignedIntOverflow;
  const PropertyKind props[] = {signedKind, unsignedKind};
  auto check = [&](const PropertyCheckReport &report) {
    // No ShiftOutOfBounds check requested: these sites must be discovered
    // solely from the wrap flags. The unflagged shift is not an overflow site.
    ASSERT_EQ(report.findings.size(), 9u);
    for (const auto &finding : report.findings) {
      const auto name = finding.instruction->getName();
      SCOPED_TRACE(name.str());
      EXPECT_NE(name, "plain");
      auto expected = PropertyVerdict::Safe;
      if (name == "unknown")
        expected = PropertyVerdict::Warning;
      if ((name == "sign" && finding.kind == signedKind) ||
          (name == "high" && finding.kind == unsignedKind))
        expected = PropertyVerdict::Error;
      EXPECT_EQ(finding.verdict, expected);
    }
    EXPECT_EQ(report.byProperty.at(signedKind).error, 1u);
    EXPECT_EQ(report.byProperty.at(unsignedKind).error, 1u);
  };
  PlasmaPropertyOptions opts;
  opts.abstractDomain = "Interval";
  check(analyzeFunctionProperties(*M, *F, props, opts));
  opts.useSymAbs = true;
  check(analyzeFunctionProperties(*M, *F, props, opts));
  check(runDirectSymAbsChecks(*M, *F, props));
}

TEST(PlasmaPropertyChecker, ShiftCountAndUnreachableWrapSites) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    declare void @__VERIFIER_assert(i32)
    define void @shifts(i64 %x) {
    entry:
      %boundary = shl nsw i64 -1, 63
      %bad_count = shl nuw nsw i64 1, 64
      call void @__VERIFIER_assert(i32 0)
      %dead = shl nuw nsw i64 %x, 63
      ret void
    }
  )IR", "ShiftCount");
  auto *F = getFunctionChecked(*M, "shifts");
  const PropertyKind props[] = {PropertyKind::Assertion,
                                PropertyKind::ShiftOutOfBounds,
                                PropertyKind::SignedIntOverflow,
                                PropertyKind::UnsignedIntOverflow};
  auto check = [](const PropertyCheckReport &report) {
    const auto &counts = report.byProperty.at(PropertyKind::ShiftOutOfBounds);
    EXPECT_EQ(counts.error, 1u);
    EXPECT_EQ(counts.unreachable, 1u);
    for (auto kind : {PropertyKind::SignedIntOverflow,
                      PropertyKind::UnsignedIntOverflow}) {
      const auto &wrap = report.byProperty.at(kind);
      EXPECT_EQ(wrap.unreachable, 1u);
      EXPECT_EQ(wrap.potentialViolations(), 0u);
    }
  };
  PlasmaPropertyOptions opts;
  opts.abstractDomain = "Interval";
  check(analyzeFunctionProperties(*M, *F, props, opts));
  check(runDirectSymAbsChecks(*M, *F, props));
}

TEST(PlasmaPropertyChecker, NullDereferenceAndBufferOverflowIncludingLoops) {
  const char *ir = R"IR(
    %struct.S = type { i32, i32 }

    define i32 @mem_loop_and_null(i32* %maybe_null, i32* dereferenceable(8) %deref8) {
    entry:
      %arr = alloca [10 x i32]
      br label %loop

    loop:
      %i = phi i32 [ 0, %entry ], [ %inc, %body ]
      %cond = icmp slt i32 %i, 10
      br i1 %cond, label %body, label %after_loop

    body:
      %idx64 = sext i32 %i to i64
      %elem_ptr = getelementptr inbounds [10 x i32], [10 x i32]* %arr, i64 0, i64 %idx64
      store i32 %i, i32* %elem_ptr
      %inc = add nsw i32 %i, 1
      br label %loop

    after_loop:
      %oob = getelementptr [10 x i32], [10 x i32]* %arr, i64 0, i64 10
      store i32 7, i32* %oob
      %null_field = getelementptr %struct.S, %struct.S* null, i32 0, i32 1
      %nf = load i32, i32* %null_field
      %d0 = load i32, i32* %deref8
      %nonnull_chk = icmp ne i32* %maybe_null, null
      br i1 %nonnull_chk, label %safe_p, label %warn_or_done

    safe_p:
      %pv = load i32, i32* %maybe_null
      ret i32 %pv

    warn_or_done:
      ret i32 %d0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "MemLoopAndNull");
  Function *F = getFunctionChecked(*M, "mem_loop_and_null");

  const PropertyKind props[] = {PropertyKind::NullDereference,
                                PropertyKind::BufferOverflow};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opt);
    const auto &nc = rep.byProperty.at(PropertyKind::NullDereference);
    const auto &bc = rep.byProperty.at(PropertyKind::BufferOverflow);
    // Safe null checks: elem_ptr (alloca), d0 (dereferenceable), pv (guarded)
    // Warning: oob (non-inbounds gep) + nf in after_loop -> Warning (after
    // conditional loop exit).
    EXPECT_GE(nc.safe, 3u) << dom;
    EXPECT_EQ(nc.warning, 2u) << dom;
    EXPECT_EQ(nc.error, 0u) << dom;
    // BufferOverflow: loop store (Safe), deref8 load (Safe), oob store /
    // null_field / maybe_null (Warning — after conditional loop exit / unknown).
    EXPECT_EQ(bc.safe, 2u) << dom;
    EXPECT_EQ(bc.warning, 3u) << dom;
    EXPECT_EQ(bc.error, 0u) << dom;
  }

  // SymAbsAI Interval with BlockModel vs NoMemory
  for (const char *mm : {"NoMemory", "BlockModel"}) {
    auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval", mm);
    const auto &snc = symRep.byProperty.at(PropertyKind::NullDereference);
    const auto &sbc = symRep.byProperty.at(PropertyKind::BufferOverflow);
    EXPECT_GE(snc.safe, 2u) << mm;
    EXPECT_GE(snc.warning, 1u) << mm;
    EXPECT_EQ(snc.error, 0u) << mm;
    EXPECT_EQ(sbc.safe, 2u) << mm; // loop arr[0..9] + deref8[0]
    EXPECT_EQ(sbc.warning, 3u) << mm;
    EXPECT_EQ(sbc.error, 0u) << mm;
  }
}

TEST(PlasmaPropertyChecker, InterproceduralPropertyChecksAcrossCallChain) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @divide_helper(i32 %num, i32 %den) {
    entry:
      %q = sdiv i32 %num, %den
      ret i32 %q
    }

    define i32 @inc_helper(i32 %x) {
    entry:
      %r = add nsw i32 %x, 1
      ret i32 %r
    }

    define void @dead_helper() {
    entry:
      %bad = sdiv i32 1, 0
      ret void
    }

    define i32 @main() {
    entry:
      %ok = call i32 @divide_helper(i32 20, i32 4)
      %inc = call i32 @inc_helper(i32 4)
      %is5 = icmp eq i32 %inc, 5
      %z = zext i1 %is5 to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %ok
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "InterprocProps");
  Function *mainFn = getFunctionChecked(*M, "main");
  Function *deadFn = getFunctionChecked(*M, "dead_helper");

  const PropertyKind props[] = {PropertyKind::Assertion,
                                PropertyKind::DivisionByZero};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    opt.interprocedural = true;
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, props, opt);
    // dead_helper is not reachable from main, so it should not pollute results;
    // divide_helper is called with %den = 4 -> DivisionByZero Safe!
    // inc_helper(4) returns 5 in both Interval & Octagon -> Assertion Safe!
    EXPECT_EQ(rep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::DivisionByZero).error, 0u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).error, 0u) << dom;

    // Filtering explicitly for dead_helper under entry main marks it Unreachable.
    PropertyCheckReport deadRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, props, opt, deadFn);
    EXPECT_EQ(deadRep.byProperty.at(PropertyKind::DivisionByZero).unreachable,
              1u)
        << dom;
  }

  // Context-sensitive Interval summary even tracks non-affine SDiv return!
  {
    PlasmaPropertyOptions ivOpt;
    ivOpt.abstractDomain = "Interval";
    ivOpt.interprocedural = true;
    // Check @divide_helper return 20/4 == 5 via constant-return IR or
    // check Plasma --symabs DivisionByZero inside divide_helper!
    PropertyCheckReport ivRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, props, ivOpt);
    EXPECT_EQ(ivRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  }

  // Plasma --symabs --interprocedural check: EnterCall projects %den = 4 into
  // divide_helper (DivisionByZero Safe!).
  PlasmaPropertyOptions symOpt;
  symOpt.useSymAbs = true;
  symOpt.interprocedural = true;
  symOpt.abstractDomain = "Interval";
  PropertyCheckReport symRep = analyzeInterproceduralProperties(
      *M, ArrayRef<const Function *>{mainFn}, props, symOpt);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::Assertion).error, 0u);
}

TEST(PlasmaPropertyChecker, SpecParserAndDriverResultParsing) {
  std::vector<PropertyKind> out;
  std::string err;
  EXPECT_TRUE(parsePlasmaPropertySpecs("assert,divzero,shift,overflow,null,bof",
                                     out, err));
  EXPECT_EQ(out.size(), 6u);
  EXPECT_TRUE(parsePlasmaPropertySpecs("memsafety", out, err));
  EXPECT_EQ(out.size(), 2u);
  EXPECT_TRUE(parsePlasmaPropertySpecs("runtime", out, err));
  EXPECT_EQ(out.size(), 5u);
  EXPECT_TRUE(parsePlasmaPropertySpecs("all", out, err));
  EXPECT_EQ(out.size(), 6u);
  EXPECT_TRUE(parsePlasmaPropertySpecs(
      "uaf,double-free,uninitialized-read,alignment,ptrcompare,uoverflow", out,
      err));
  EXPECT_EQ(out.size(), 6u);
  EXPECT_TRUE(parsePlasmaPropertySpecs("memory-all", out, err));
  EXPECT_EQ(out.size(), 7u);
  EXPECT_FALSE(parsePlasmaPropertySpecs("unknown_check", out, err));

  // Verify verification driver backends do not confuse "error=0" in summary.
  auto plasmaBackend =
      lotus::verification::driver::DriverRegistry::instance().create("plasma");
  auto symBackend =
      lotus::verification::driver::DriverRegistry::instance().create(
          "symabs_ai");
  ASSERT_NE(plasmaBackend, nullptr);
  ASSERT_NE(symBackend, nullptr);
  EXPECT_TRUE(
      plasmaBackend->supports(lotus::verification::driver::PropertyClass::MemSafety));
  EXPECT_TRUE(
      plasmaBackend->supports(lotus::verification::driver::PropertyClass::Overflow));

  const std::string allSafeOutput =
      "Property check summary:\n"
      "  Assertion: total=1, safe=1, warning=0, error=0, unreachable=0\n"
      "  Total: sites=1, safe=1, warning=0, error=0, unreachable=0\n";
  EXPECT_EQ(plasmaBackend->parseResult(allSafeOutput, 0).result,
            lotus::verification::driver::VerificationResult::True);
  EXPECT_EQ(symBackend->parseResult(allSafeOutput, 0).result,
            lotus::verification::driver::VerificationResult::True);

  const std::string hasErrorOutput =
      "Property check summary:\n"
      "  Total: sites=2, safe=1, warning=0, error=1, unreachable=0\n";
  EXPECT_EQ(plasmaBackend->parseResult(hasErrorOutput, 0).result,
            lotus::verification::driver::VerificationResult::False);
  EXPECT_EQ(symBackend->parseResult(hasErrorOutput, 1).result,
            lotus::verification::driver::VerificationResult::False);
}

TEST(PlasmaPropertyChecker, StrippedUnnamedIRPreservesPrecision) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare void @__assert_fail(i8*, i8*, i32, i8*) noreturn

    define i32 @unnamed_fn(i32 %0, i32 %1) {
      %3 = icmp sgt i32 %0, 0
      br i1 %3, label %4, label %7

    4:
      %5 = zext i1 %3 to i32
      call void @__VERIFIER_assert(i32 %5)
      call void @__VERIFIER_assert(i32 %1)
      %6 = sdiv i32 100, %1
      ret i32 %6

    7:
      %8 = icmp sgt i32 %0, 5
      br i1 %8, label %9, label %10

    9:
      call void @__assert_fail(i8* null, i8* null, i32 1, i8* null)
      unreachable

    10:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "StrippedUnnamed");
  Function *F = getFunctionChecked(*M, "unnamed_fn");
  const PropertyKind props[] = {PropertyKind::Assertion,
                                PropertyKind::DivisionByZero};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions natOpts;
    natOpts.abstractDomain = dom;
    PropertyCheckReport natRep =
        analyzeFunctionProperties(*M, *F, props, natOpts);
    const auto &ac = natRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u) << dom;
    EXPECT_EQ(ac.warning, 1u) << dom;
    EXPECT_EQ(ac.unreachable, 1u) << dom;
    EXPECT_EQ(natRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u)
        << dom;
  }

  // Default PlasmaPropertyOptions enables RepresentAllInstructions for --symabs
  // property checking so stripped/unnamed IR preserves full precision.
  {
    PlasmaPropertyOptions symOpts;
    symOpts.useSymAbs = true;
    symOpts.abstractDomain = "Interval";
    PropertyCheckReport plasmaSymRep =
        analyzeFunctionProperties(*M, *F, props, symOpts);
    const auto &ac = plasmaSymRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u);
    EXPECT_EQ(ac.warning, 1u);
    EXPECT_EQ(ac.unreachable, 1u);
    EXPECT_EQ(plasmaSymRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  }

  auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
  const auto &sac = symRep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(sac.safe, 1u);
  EXPECT_EQ(sac.warning, 1u);
  EXPECT_EQ(sac.unreachable, 1u);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
}

TEST(PlasmaPropertyChecker, UnsignedWraparoundLoopIsNotUnreachableOrSafe) {
  // Regression test for CBMC acceleration/overflow_unsafe1:
  // unsigned x = 10; while (x >= 10) x += 2; assert((x % 2) != 0);
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @main() {
    entry:
      br label %loop

    loop:
      %x = phi i32 [ 10, %entry ], [ %next, %body ]
      %cond = icmp uge i32 %x, 10
      br i1 %cond, label %body, label %exit

    body:
      %next = add i32 %x, 2
      br label %loop

    exit:
      %rem = urem i32 %x, 2
      call void @__VERIFIER_assert(i32 %rem)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "UnsignedWraparound");
  Function *F = getFunctionChecked(*M, "main");
  const PropertyKind props[] = {PropertyKind::Assertion};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.unreachable, 0u) << dom;
    EXPECT_EQ(ac.safe, 0u) << dom;
    EXPECT_GE(ac.potentialViolations(), 1u) << dom;
  }

  PlasmaPropertyOptions symOpts;
  symOpts.useSymAbs = true;
  symOpts.abstractDomain = "Interval";
  PropertyCheckReport plasmaSymRep =
      analyzeFunctionProperties(*M, *F, props, symOpts);
  const auto &ssac = plasmaSymRep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(ssac.unreachable, 0u);
  EXPECT_EQ(ssac.safe, 0u);
  EXPECT_GE(ssac.potentialViolations(), 1u);

  auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
  const auto &sac = symRep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(sac.unreachable, 0u);
  EXPECT_EQ(sac.safe, 0u);
  EXPECT_GE(sac.potentialViolations(), 1u);
}

TEST(PlasmaPropertyChecker, ContextSensitivityUnaryNegationAndSwitchDefaultPruning) {
  // Regression tests for CBMC goto-analyzer/context_sensitivity_02 and cbmc/switch2
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @neg_helper(i32 %a, i32 %b) {
    entry:
      %c = icmp sgt i32 %a, 0
      br i1 %c, label %pos, label %neg
    pos:
      %r1 = add nsw i32 1, %b
      ret i32 %r1
    neg:
      %r2 = sub nsw i32 1, %b
      ret i32 %r2
    }

    define i32 @context_neg_entry() {
    entry:
      %x = call i32 @neg_helper(i32 1, i32 5)
      %ok1 = icmp eq i32 %x, 6
      %z1 = zext i1 %ok1 to i32
      call void @__VERIFIER_assert(i32 %z1)
      %y = call i32 @neg_helper(i32 -1, i32 5)
      %ok2 = icmp eq i32 %y, -4
      %z2 = zext i1 %ok2 to i32
      call void @__VERIFIER_assert(i32 %z2)
      ret i32 0
    }

    define i32 @switch_pruning(i32 %v) {
    entry:
      %ge4 = icmp sge i32 %v, 4
      br i1 %ge4, label %chk2, label %done
    chk2:
      %le5 = icmp sle i32 %v, 5
      br i1 %le5, label %sw_bb, label %done
    sw_bb:
      switch i32 %v, label %def_bb [
        i32 4, label %c4
        i32 5, label %c5
      ]
    c4:
      %p4 = icmp eq i32 %v, 4
      %z4 = zext i1 %p4 to i32
      call void @__VERIFIER_assert(i32 %z4)
      ret i32 0
    c5:
      %p5 = icmp eq i32 %v, 5
      %z5 = zext i1 %p5 to i32
      call void @__VERIFIER_assert(i32 %z5)
      ret i32 0
    def_bb:
      call void @__VERIFIER_assert(i32 0)
      ret i32 1
    done:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "NegAndSwitch");
  Function *negEntry = getFunctionChecked(*M, "context_neg_entry");
  Function *swFn = getFunctionChecked(*M, "switch_pruning");
  const PropertyKind props[] = {PropertyKind::Assertion};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions ipOpt;
    ipOpt.abstractDomain = dom;
    ipOpt.interprocedural = true;
    PropertyCheckReport negRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{negEntry}, props, ipOpt);
    const auto &ac = negRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 2u) << dom;
    EXPECT_EQ(ac.potentialViolations(), 0u) << dom;

    PlasmaPropertyOptions swOpt;
    swOpt.abstractDomain = dom;
    PropertyCheckReport swRep =
        analyzeFunctionProperties(*M, *swFn, props, swOpt);
    const auto &swAc = swRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(swAc.safe, 2u) << dom;
    EXPECT_EQ(swAc.unreachable, 1u) << dom;
    EXPECT_EQ(swAc.potentialViolations(), 0u) << dom;
  }

  PlasmaPropertyOptions symOpt;
  symOpt.useSymAbs = true;
  symOpt.abstractDomain = "Interval";
  PropertyCheckReport plasmaSymSw =
      analyzeFunctionProperties(*M, *swFn, props, symOpt);
  EXPECT_EQ(plasmaSymSw.byProperty.at(PropertyKind::Assertion).safe, 2u);
  EXPECT_EQ(plasmaSymSw.byProperty.at(PropertyKind::Assertion).unreachable, 1u);
  EXPECT_EQ(
      plasmaSymSw.byProperty.at(PropertyKind::Assertion).potentialViolations(),
      0u);

  auto directSymSw = runDirectSymAbsChecks(*M, *swFn, props, "Interval");
  EXPECT_EQ(directSymSw.byProperty.at(PropertyKind::Assertion).safe, 2u);
  EXPECT_EQ(directSymSw.byProperty.at(PropertyKind::Assertion).unreachable, 1u);
  EXPECT_EQ(
      directSymSw.byProperty.at(PropertyKind::Assertion).potentialViolations(),
      0u);
}

TEST(PlasmaPropertyChecker, IndirectCallbacksNegativeGepAndLoopCallSplit) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define void @failing_callback(i32 %x) {
    entry:
      call void @__VERIFIER_assert(i32 0)
      ret void
    }

    define i32 @call_via_fp(i32 %arg, void (i32)** %slot) {
    entry:
      store void (i32)* @failing_callback, void (i32)** %slot
      %fn = load void (i32)*, void (i32)** %slot
      call void %fn(i32 %arg)
      ret i32 0
    }

    define i32 @neg_gep_and_loop_split() {
    entry:
      %arr = alloca [4 x i32]
      %p1 = getelementptr inbounds [4 x i32], [4 x i32]* %arr, i64 0, i32 1
      %p0 = getelementptr inbounds i32, i32* %p1, i32 -1
      store i32 42, i32* %p0
      br label %loop

    loop:
      %i = phi i32 [ 0, %entry ], [ %next, %body ]
      %keep = phi i32 [ 7, %entry ], [ %keep, %body ]
      %cond = icmp slt i32 %i, 3
      br i1 %cond, label %body, label %exit

    body:
      %v = call i32 @id_helper(i32 %keep)
      %ok = icmp eq i32 %v, 7
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      %next = add nsw i32 %i, 1
      br label %loop

    exit:
      %chk = icmp eq i32 %keep, 7
      %cz = zext i1 %chk to i32
      call void @__VERIFIER_assert(i32 %cz)
      ret i32 0
    }

    define i32 @id_helper(i32 %k) {
    entry:
      ret i32 %k
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "IndirectNegGepAndSplit");
  Function *fpEntry = getFunctionChecked(*M, "call_via_fp");
  Function *loopFn = getFunctionChecked(*M, "neg_gep_and_loop_split");

  // 1. Indirect callback reachable from call_via_fp must be checked and caught.
  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    opt.interprocedural = true;
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{fpEntry}, {PropertyKind::Assertion},
        opt);
    EXPECT_GE(
        rep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 1u)
        << dom;
  }
  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.interprocedural = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{fpEntry}, {PropertyKind::Assertion},
        symOpt);
    EXPECT_GE(
        rep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 1u);
  }

  // 2. Negative i32 GEP index (`-1`) after `+1` must be BufferOverflow Safe,
  // and split loop call (`id_helper`) must preserve loop-invariant `%keep == 7`.
  const PropertyKind memAndAssert[] = {PropertyKind::BufferOverflow,
                                       PropertyKind::Assertion};
  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    opt.interprocedural = true;
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{loopFn}, memAndAssert, opt);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::BufferOverflow).safe, 1u) << dom;
    EXPECT_EQ(
        rep.byProperty.at(PropertyKind::BufferOverflow).potentialViolations(),
        0u)
        << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 2u) << dom;
  }
  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.interprocedural = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{loopFn}, memAndAssert, symOpt);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::BufferOverflow).safe, 1u);
    EXPECT_EQ(
        rep.byProperty.at(PropertyKind::BufferOverflow).potentialViolations(),
        0u);
    // Both %v == 7 (via context-sensitive ReturnSummary) and %keep == 7 are
    // Safe!
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 2u);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              0u);
  }
  auto directSym = runDirectSymAbsChecks(*M, *loopFn, memAndAssert, "Interval");
  EXPECT_EQ(directSym.byProperty.at(PropertyKind::BufferOverflow).safe, 1u);
  EXPECT_EQ(
      directSym.byProperty.at(PropertyKind::BufferOverflow).potentialViolations(),
      0u);
}

TEST(PlasmaPropertyChecker, AbortHaltsExecutionWithoutReportingAssertionError) {
  // Regression test for CBMC cbmc-library/abort:
  // abort(); __VERIFIER_assert(0); -> abort terminates execution (noreturn) so
  // subsequent checks in the block are Unreachable and abort itself is not an
  // assertion failure.
  const char *ir = R"IR(
    declare void @abort() noreturn
    declare void @__VERIFIER_assert(i32)

    define i32 @main() {
    entry:
      call void @abort()
      call void @__VERIFIER_assert(i32 0)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "AbortHalts");
  Function *mainFn = getFunctionChecked(*M, "main");
  const PropertyKind props[] = {PropertyKind::Assertion};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *mainFn, props, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.unreachable, 1u) << dom;
    EXPECT_EQ(ac.potentialViolations(), 0u) << dom;
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *mainFn, props, symOpt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.unreachable, 1u);
    EXPECT_EQ(ac.potentialViolations(), 0u);
  }

  auto directRep = runDirectSymAbsChecks(*M, *mainFn, props, "Interval");
  const auto &dac = directRep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(dac.unreachable, 1u);
  EXPECT_EQ(dac.potentialViolations(), 0u);
}

TEST(PlasmaPropertyChecker, LibcMemoryStringAndFreeChecks) {
  const char *ir = R"IR(
    @.ok = private unnamed_addr constant [3 x i8] c"ok\00"
    @.big = private unnamed_addr constant [8 x i8] c"toolong\00"

    declare i8* @strcpy(i8*, i8*)
    declare i8* @memcpy(i8*, i8*, i64)
    declare i64 @strlen(i8*)
    declare noalias i8* @malloc(i64)
    declare void @free(i8*)

    define i32 @test_libc_safe() {
    entry:
      %buf = alloca [4 x i8]
      %p = getelementptr inbounds [4 x i8], [4 x i8]* %buf, i64 0, i64 0
      %src = getelementptr inbounds [3 x i8], [3 x i8]* @.ok, i64 0, i64 0
      %c = call i8* @strcpy(i8* %p, i8* %src)
      %l = call i64 @strlen(i8* %src)
      call void @free(i8* null)
      ret i32 0
    }

    define i32 @test_free_stack() {
    entry:
      %x = alloca i32
      %p = bitcast i32* %x to i8*
      call void @free(i8* %p)
      ret i32 0
    }

    define i32 @test_libc_unsafe(i8* %unknown_str, i1 %cond) {
    entry:
      %buf = alloca [4 x i8]
      %p = getelementptr inbounds [4 x i8], [4 x i8]* %buf, i64 0, i64 0
      %bad = getelementptr inbounds [8 x i8], [8 x i8]* @.big, i64 0, i64 0
      %c1 = call i8* @strcpy(i8* %p, i8* %bad)
      %c2 = call i8* @strcpy(i8* %p, i8* %unknown_str)
      %l = call i64 @strlen(i8* %unknown_str)
      %h = call i8* @malloc(i64 8)
      %fp = select i1 %cond, i8* %p, i8* %h
      call void @free(i8* %p)
      call void @free(i8* %fp)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "LibcMemAndFree");
  Function *safeFn = getFunctionChecked(*M, "test_libc_safe");
  Function *freeStackFn = getFunctionChecked(*M, "test_free_stack");
  Function *unsafeFn = getFunctionChecked(*M, "test_libc_unsafe");
  const PropertyKind props[] = {PropertyKind::NullDereference,
                                PropertyKind::BufferOverflow};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport safeRep =
        analyzeFunctionProperties(*M, *safeFn, props, opt);
    EXPECT_EQ(safeRep.byProperty.at(PropertyKind::NullDereference)
                  .potentialViolations(),
              0u)
        << dom;
    EXPECT_EQ(safeRep.byProperty.at(PropertyKind::BufferOverflow)
                  .potentialViolations(),
              0u)
        << dom;
    EXPECT_GE(safeRep.byProperty.at(PropertyKind::BufferOverflow).safe, 4u)
        << dom;

    PropertyCheckReport freeRep =
        analyzeFunctionProperties(*M, *freeStackFn, props, opt);
    EXPECT_EQ(freeRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u)
        << dom;

    PropertyCheckReport unsafeRep =
        analyzeFunctionProperties(*M, *unsafeFn, props, opt);
    EXPECT_GE(unsafeRep.byProperty.at(PropertyKind::BufferOverflow)
                  .potentialViolations(),
              5u)
        << dom;
    EXPECT_GE(unsafeRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u)
        << dom;
    EXPECT_GE(unsafeRep.byProperty.at(PropertyKind::NullDereference)
                  .potentialViolations(),
              2u)
        << dom;
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport safeRep =
        analyzeFunctionProperties(*M, *safeFn, props, symOpt);
    EXPECT_EQ(safeRep.byProperty.at(PropertyKind::NullDereference)
                  .potentialViolations(),
              0u);
    EXPECT_EQ(safeRep.byProperty.at(PropertyKind::BufferOverflow)
                  .potentialViolations(),
              0u);

    PropertyCheckReport freeRep =
        analyzeFunctionProperties(*M, *freeStackFn, props, symOpt);
    EXPECT_EQ(freeRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u);

    PropertyCheckReport unsafeRep =
        analyzeFunctionProperties(*M, *unsafeFn, props, symOpt);
    EXPECT_GE(unsafeRep.byProperty.at(PropertyKind::BufferOverflow)
                  .potentialViolations(),
              5u);
    EXPECT_GE(unsafeRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u);
  }

  auto directSafe = runDirectSymAbsChecks(*M, *safeFn, props, "Interval");
  EXPECT_EQ(directSafe.byProperty.at(PropertyKind::NullDereference)
                .potentialViolations(),
            0u);
  EXPECT_EQ(directSafe.byProperty.at(PropertyKind::BufferOverflow)
                .potentialViolations(),
            0u);

  auto directFree = runDirectSymAbsChecks(*M, *freeStackFn, props, "Interval");
  EXPECT_EQ(directFree.byProperty.at(PropertyKind::BufferOverflow).error, 1u);

  auto directUnsafe = runDirectSymAbsChecks(*M, *unsafeFn, props, "Interval");
  EXPECT_GE(directUnsafe.byProperty.at(PropertyKind::BufferOverflow)
                .potentialViolations(),
            5u);
  EXPECT_GE(directUnsafe.byProperty.at(PropertyKind::BufferOverflow).error, 1u);
}

TEST(PlasmaPropertyChecker, DynamicMallocAndCallocBounds) {
  const char *ir = R"IR(
    declare noalias i8* @malloc(i64)
    declare noalias i8* @calloc(i64, i64)

    define i32 @heap_bounds(i32 %n, i32 %i) {
    entry:
      %n_lo = icmp sge i32 %n, 4
      %n_hi = icmp sle i32 %n, 100
      %i_lo = icmp sge i32 %i, 0
      %i_hi = icmp slt i32 %i, 4
      %ok1 = and i1 %n_lo, %n_hi
      %ok2 = and i1 %i_lo, %i_hi
      %ok = and i1 %ok1, %ok2
      br i1 %ok, label %safe_bb, label %oob_bb

    safe_bb:
      %n64 = sext i32 %n to i64
      %bytes = mul nsw i64 %n64, 4
      %raw = call i8* @malloc(i64 %bytes)
      %arr = bitcast i8* %raw to i32*
      %i64 = sext i32 %i to i64
      %ep = getelementptr inbounds i32, i32* %arr, i64 %i64
      store i32 7, i32* %ep
      %craw = call i8* @calloc(i64 4, i64 4)
      %carr = bitcast i8* %craw to i32*
      %cp = getelementptr inbounds i32, i32* %carr, i64 3
      %v = load i32, i32* %cp
      ret i32 %v

    oob_bb:
      %raw2 = call i8* @malloc(i64 16)
      %arr2 = bitcast i8* %raw2 to i32*
      %badp = getelementptr i32, i32* %arr2, i64 4
      store i32 9, i32* %badp
      ret i32 0
    }

    define i32 @heap_bounds_rel(i32 %n, i32 %i) {
    entry:
      %n_pos = icmp sgt i32 %n, 0
      %n_small = icmp sle i32 %n, 100
      %i_lo = icmp sge i32 %i, 0
      %i_hi = icmp slt i32 %i, %n
      %ok1 = and i1 %n_pos, %n_small
      %ok2 = and i1 %i_lo, %i_hi
      %ok = and i1 %ok1, %ok2
      br i1 %ok, label %safe_bb, label %done
    safe_bb:
      %n64 = sext i32 %n to i64
      %bytes = mul nsw i64 %n64, 4
      %raw = call i8* @malloc(i64 %bytes)
      %arr = bitcast i8* %raw to i32*
      %i64 = sext i32 %i to i64
      %ep = getelementptr inbounds i32, i32* %arr, i64 %i64
      store i32 7, i32* %ep
      ret i32 0
    done:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "HeapBounds");
  Function *F = getFunctionChecked(*M, "heap_bounds");
  Function *relF = getFunctionChecked(*M, "heap_bounds_rel");
  const PropertyKind props[] = {PropertyKind::NullDereference,
                                PropertyKind::BufferOverflow};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions natOpt;
    natOpt.abstractDomain = dom;
    PropertyCheckReport natRep =
        analyzeFunctionProperties(*M, *F, props, natOpt);
    const auto &bc = natRep.byProperty.at(PropertyKind::BufferOverflow);
    EXPECT_EQ(bc.safe, 2u) << dom;
    EXPECT_EQ(bc.warning, 1u) << dom;
    EXPECT_EQ(bc.error, 0u) << dom;
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport symRep =
        analyzeFunctionProperties(*M, *F, props, symOpt);
    const auto &bc = symRep.byProperty.at(PropertyKind::BufferOverflow);
    EXPECT_EQ(bc.safe, 2u);
    EXPECT_EQ(bc.warning, 1u);
    EXPECT_EQ(bc.error, 0u);
  }
  {
    auto directRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
    const auto &bc = directRep.byProperty.at(PropertyKind::BufferOverflow);
    EXPECT_EQ(bc.safe, 2u);
    EXPECT_EQ(bc.warning, 1u);
    EXPECT_EQ(bc.error, 0u);
  }
  // Relational domain (Interval, NumRels.Signed) proves symbolic i < n => safe!
  {
    auto relRep = runDirectSymAbsChecks(*M, *relF, props,
                                        "Interval, NumRels.Signed");
    const auto &bc = relRep.byProperty.at(PropertyKind::BufferOverflow);
    EXPECT_EQ(bc.safe, 1u);
    EXPECT_EQ(bc.potentialViolations(), 0u);
  }
}

TEST(PlasmaPropertyChecker, ContextSensitiveSymAbsCallsAndHybridFallback) {
  // Exercises P1.3 (single-block callAssumptionHook + multi-return callee
  // summary) AND P2 (Native Octagon pre-filter leaves bitwise check as Warning
  // so SymAbs + context-sensitive summarizer finishes it with 0 Warnings).
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @neg_or_mask(i32 %x) {
    entry:
      %c = icmp sgt i32 %x, 0
      br i1 %c, label %pos, label %neg
    pos:
      %p = sub nsw i32 0, %x
      ret i32 %p
    neg:
      %m = add nsw i32 %x, 10
      ret i32 %m
    }

    define i32 @negate_only(i32 %x) {
    entry:
      %r = sub nsw i32 0, %x
      ret i32 %r
    }

    define i32 @main(i32 %u) {
    entry:
      %a = call i32 @negate_only(i32 23)
      %ok1 = icmp eq i32 %a, -23
      %z1 = zext i1 %ok1 to i32
      call void @__VERIFIER_assert(i32 %z1)

      %b = call i32 @neg_or_mask(i32 -3)
      %ok2 = icmp eq i32 %b, 7
      %z2 = zext i1 %ok2 to i32
      call void @__VERIFIER_assert(i32 %z2)

      %z_xor = xor i32 %u, %u
      %is_zero = icmp eq i32 %z_xor, 0
      %z3 = zext i1 %is_zero to i32
      call void @__VERIFIER_assert(i32 %z3)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SymAbsContextAndHybrid");
  Function *mainFn = getFunctionChecked(*M, "main");
  PlasmaPropertyOptions symOpt;
  symOpt.useSymAbs = true;
  symOpt.interprocedural = true;
  symOpt.abstractDomain = "Interval";

  PropertyCheckReport rep = analyzeInterproceduralProperties(
      *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::Assertion}, symOpt);
  const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(ac.safe, 3u);
  EXPECT_EQ(ac.potentialViolations(), 0u);
}

TEST(PlasmaPropertyChecker, DisjointStructFieldsAndUnpromotedStackLocals) {
  const char *ir = R"IR(
    %struct.Pair = type { i32, i32 }
    declare void @__VERIFIER_assert(i32)

    define i32 @test_struct_and_stack(i32 %u) {
    entry:
      %s = alloca %struct.Pair
      %x = alloca i32
      store i32 7, i32* %x
      %fa = getelementptr inbounds %struct.Pair, %struct.Pair* %s, i32 0, i32 0
      %fb = getelementptr inbounds %struct.Pair, %struct.Pair* %s, i32 0, i32 1
      store i32 10, i32* %fa
      store i32 %u, i32* %fb
      %va = load i32, i32* %fa
      %vx = load i32, i32* %x
      %eq1 = icmp eq i32 %va, 10
      %eq2 = icmp eq i32 %vx, 7
      %ok = and i1 %eq1, %eq2
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "DisjointStructAndStack");
  Function *F = getFunctionChecked(*M, "test_struct_and_stack");

  for (const char *dom : {"Interval", "Octagon", "Eq", "ExplicitValue"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    opt.aliasAnalysis = "seadsa";
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::Assertion}, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u) << dom;
    EXPECT_EQ(ac.potentialViolations(), 0u) << dom;
  }

  {
    PlasmaPropertyOptions offOpt;
    offOpt.abstractDomain = "Interval";
    offOpt.aliasAnalysis = "off";
    PropertyCheckReport offRep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::Assertion}, offOpt);
    EXPECT_EQ(offRep.byProperty.at(PropertyKind::Assertion).warning, 1u);
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport symRep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::Assertion}, symOpt);
    const auto &ac = symRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u);
    EXPECT_EQ(ac.potentialViolations(), 0u);
  }

  auto directRep =
      runDirectSymAbsRegionChecks(*M, *F, {PropertyKind::Assertion});
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::Assertion).safe, 1u);
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
            0u);
}

TEST(PlasmaPropertyChecker, RelationalOctagonThroughStackAllocasAndPointers) {
  const char *ir = R"IR(
    define i32 @rel_stack(i32 %a, i32 %b) {
    entry:
      %xp = alloca i32
      %yp = alloca i32
      %a_lo = icmp sge i32 %a, -1000
      %a_hi = icmp sle i32 %a, 1000
      %b_lo = icmp sge i32 %b, -1000
      %b_hi = icmp sle i32 %b, 1000
      %ok1 = and i1 %a_lo, %a_hi
      %ok2 = and i1 %b_lo, %b_hi
      %ok3 = and i1 %ok1, %ok2
      br i1 %ok3, label %in_range, label %done

    in_range:
      store i32 %a, i32* %xp
      store i32 %b, i32* %yp
      %xv0 = load i32, i32* %xp
      %yv0 = load i32, i32* %yp
      %lt = icmp slt i32 %xv0, %yv0
      br i1 %lt, label %then, label %done

    then:
      %xv1 = load i32, i32* %xp
      %yv1 = load i32, i32* %yp
      %diff = sub nsw i32 %yv1, %xv1
      %q = sdiv i32 100, %diff
      ret i32 %q

    done:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "RelOctagonStack");
  Function *F = getFunctionChecked(*M, "rel_stack");

  PlasmaPropertyOptions octOpt;
  octOpt.abstractDomain = "Octagon";
  octOpt.aliasAnalysis = "seadsa";
  PropertyCheckReport octRep =
      analyzeFunctionProperties(*M, *F, {PropertyKind::DivisionByZero}, octOpt);
  EXPECT_EQ(octRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  EXPECT_EQ(octRep.byProperty.at(PropertyKind::DivisionByZero).potentialViolations(),
            0u);

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Octagon";
    PropertyCheckReport symRep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::DivisionByZero}, symOpt);
    EXPECT_EQ(symRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
    EXPECT_EQ(
        symRep.byProperty.at(PropertyKind::DivisionByZero).potentialViolations(),
        0u);
  }

  // Non-relational RegionValues remains sound (0 false errors) across reloads.
  auto directRep = runDirectSymAbsRegionChecks(
      *M, *F, {PropertyKind::DivisionByZero}, "Interval, Zones, RegionValues");
  EXPECT_EQ(directRep.byProperty.at(PropertyKind::DivisionByZero).error, 0u);
}

TEST(PlasmaPropertyChecker, ConstantAndEntryGlobalsWithMutatingCalleeSoundness) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    @c_val = internal constant i32 9
    @g_init = internal global i32 7
    @g_mut = internal global i32 0

    define i32 @read_const() {
    entry:
      %v = load i32, i32* @c_val
      %ok = icmp eq i32 %v, 9
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %v
    }

    define i32 @read_mutable_global() {
    entry:
      %v = load i32, i32* @g_init
      %ok = icmp eq i32 %v, 7
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %v
    }

    define void @set_mut() {
    entry:
      store i32 5, i32* @g_mut
      ret void
    }

    define i32 @main() {
    entry:
      %rc = call i32 @read_const()
      %rm = call i32 @read_mutable_global()
      call void @set_mut()
      %gm = load i32, i32* @g_mut
      %okm = icmp eq i32 %gm, 5
      %zm = zext i1 %okm to i32
      call void @__VERIFIER_assert(i32 %zm)
      %ok_zero = icmp eq i32 %gm, 0
      %zz = zext i1 %ok_zero to i32
      call void @__VERIFIER_assert(i32 %zz)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "GlobalsAndCalleeMod");
  Function *readConstFn = getFunctionChecked(*M, "read_const");
  Function *readMutFn = getFunctionChecked(*M, "read_mutable_global");
  Function *mainFn = getFunctionChecked(*M, "main");

  // 1. Constant global is Safe even outside main.
  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport cRep = analyzeFunctionProperties(
        *M, *readConstFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(cRep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;

    // 2. Mutable global analyzed standalone (not main) must NOT assume entry init 7.
    PropertyCheckReport mRep = analyzeFunctionProperties(
        *M, *readMutFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(mRep.byProperty.at(PropertyKind::Assertion).safe, 0u) << dom;
    EXPECT_EQ(mRep.byProperty.at(PropertyKind::Assertion).warning, 1u) << dom;
  }

  // 3. Interprocedural from main: @c_val == 9, @g_init == 7, and @g_mut == 5
  // (after set_mut()) are all Safe (3), while (@g_mut == 0) is NOT Safe!
  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    opt.interprocedural = true;
    PropertyCheckReport ipRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::Assertion}, opt);
    const auto &ac = ipRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 3u) << dom;
    EXPECT_EQ(ac.potentialViolations(), 1u) << dom;
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.interprocedural = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport ipSym = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::Assertion},
        symOpt);
    const auto &ac = ipSym.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 3u);
    EXPECT_EQ(ac.potentialViolations(), 1u);
  }
}

TEST(PlasmaPropertyChecker, WrapperAllocatorZeroInitAndHeapBounds) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare noalias i8* @malloc(i64)
    declare noalias i8* @calloc(i64, i64)
    declare void @free(i8*)
    declare void @abort() noreturn

    define i8* @xcalloc(i64 %n, i64 %s) {
    entry:
      %p = call i8* @calloc(i64 %n, i64 %s)
      %is_null = icmp eq i8* %p, null
      br i1 %is_null, label %oom, label %ok
    oom:
      call void @abort()
      unreachable
    ok:
      ret i8* %p
    }

    define i8* @xmalloc(i64 %n) {
    entry:
      %p = call i8* @malloc(i64 %n)
      %is_null = icmp eq i8* %p, null
      br i1 %is_null, label %oom, label %ok
    oom:
      call void @abort()
      unreachable
    ok:
      ret i8* %p
    }

    define i8* @my_malloc_nullable(i64 %n) {
    entry:
      %p = call i8* @malloc(i64 %n)
      ret i8* %p
    }

    define i32 @test_wrappers() {
    entry:
      %cp = call i8* @xcalloc(i64 4, i64 4)
      %ci = bitcast i8* %cp to i32*
      %v0 = load i32, i32* %ci
      %is0 = icmp eq i32 %v0, 0
      %z0 = zext i1 %is0 to i32
      call void @__VERIFIER_assert(i32 %z0)

      %mp = call i8* @xmalloc(i64 8)
      %mi = bitcast i8* %mp to i32*
      %m1 = getelementptr inbounds i32, i32* %mi, i64 1
      store i32 42, i32* %m1
      call void @free(i8* %mp)
      ret i32 0
    }

    define i32 @test_nullable_malloc() {
    entry:
      %p = call i8* @my_malloc_nullable(i64 8)
      %ip = bitcast i8* %p to i32*
      %p1 = getelementptr inbounds i32, i32* %ip, i64 1
      store i32 1, i32* %p1
      %p2 = getelementptr i32, i32* %ip, i64 2
      store i32 99, i32* %p2
      ret i32 0
    }

    define i32 @test_free_via_cast() {
    entry:
      %s = alloca [2 x i32]
      %p = bitcast [2 x i32]* %s to i8*
      %q = getelementptr i8, i8* %p, i64 0
      call void @free(i8* %q)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "WrapperAllocs");
  Function *wrapFn = getFunctionChecked(*M, "test_wrappers");
  Function *nullWrapFn = getFunctionChecked(*M, "test_nullable_malloc");
  Function *freeFn = getFunctionChecked(*M, "test_free_via_cast");
  const PropertyKind props[] = {PropertyKind::Assertion,
                                PropertyKind::NullDereference,
                                PropertyKind::BufferOverflow};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *wrapFn, props, opt);
    // %v0 == 0 proven via xcalloc zero-init!
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              0u)
        << dom;
    // Both ci[0] and m1 derefs non-null via OOM-abort xcalloc/xmalloc wrapper allocs!
    EXPECT_EQ(rep.byProperty.at(PropertyKind::NullDereference).safe, 2u)
        << dom;
    // ci[0] (Safe), m1 (Safe), free(mp) (Warning - not Error!).
    EXPECT_EQ(rep.byProperty.at(PropertyKind::BufferOverflow).safe, 2u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::BufferOverflow).error, 0u)
        << dom;

    // Unchecked malloc wrapper MAY return null -> NullDereference Warning (sound!),
    // while in-bounds access is Safe and out-of-bounds access is Error!
    PropertyCheckReport nRep = analyzeFunctionProperties(
        *M, *nullWrapFn,
        {PropertyKind::NullDereference, PropertyKind::BufferOverflow}, opt);
    EXPECT_EQ(nRep.byProperty.at(PropertyKind::NullDereference).safe, 0u)
        << dom;
    EXPECT_EQ(nRep.byProperty.at(PropertyKind::NullDereference).warning, 2u)
        << dom;
    EXPECT_EQ(nRep.byProperty.at(PropertyKind::BufferOverflow).safe, 1u)
        << dom;
    EXPECT_EQ(nRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u)
        << dom;

    PropertyCheckReport fRep =
        analyzeFunctionProperties(*M, *freeFn, {PropertyKind::BufferOverflow}, opt);
    EXPECT_EQ(fRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u)
        << dom;
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport symRep =
        analyzeFunctionProperties(*M, *wrapFn, props, symOpt);
    EXPECT_EQ(symRep.byProperty.at(PropertyKind::NullDereference).safe, 2u);
    EXPECT_EQ(symRep.byProperty.at(PropertyKind::BufferOverflow).safe, 2u);
    EXPECT_EQ(symRep.byProperty.at(PropertyKind::BufferOverflow).error, 0u);

    PropertyCheckReport nSymRep = analyzeFunctionProperties(
        *M, *nullWrapFn,
        {PropertyKind::NullDereference, PropertyKind::BufferOverflow}, symOpt);
    EXPECT_EQ(nSymRep.byProperty.at(PropertyKind::NullDereference).safe, 0u);
    EXPECT_EQ(nSymRep.byProperty.at(PropertyKind::BufferOverflow).safe, 1u);
    EXPECT_EQ(nSymRep.byProperty.at(PropertyKind::BufferOverflow).error, 1u);
  }
}

TEST(PlasmaPropertyChecker, ArrayLoopWeakUpdateAndEscapedExternalSoundness) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare void @ext_unknown(i32*)
    declare i32* @OpaqueIntToPtr(i64)
    @g_ext = internal global i32 3

    define i32 @loop_array_weak(i32 %x) {
    entry:
      %a = alloca [4 x i32]
      %p0 = getelementptr inbounds [4 x i32], [4 x i32]* %a, i64 0, i64 0
      store i32 1, i32* %p0
      br label %loop

    loop:
      %i = phi i32 [ 0, %entry ], [ %inc, %body ]
      %c = icmp slt i32 %i, 4
      br i1 %c, label %body, label %exit

    body:
      %idx = sext i32 %i to i64
      %pi = getelementptr inbounds [4 x i32], [4 x i32]* %a, i64 0, i64 %idx
      store i32 2, i32* %pi
      %inc = add nsw i32 %i, 1
      br label %loop

    exit:
      %v0 = load i32, i32* %p0
      %bad_eq1 = icmp eq i32 %v0, 1
      %z = zext i1 %bad_eq1 to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %v0
    }

    define void @overwrite_escaped(i32* %p) {
    entry:
      %raw = bitcast i32* %p to i8*
      %ip = bitcast i8* %raw to i32*
      store i32 99, i32* %ip
      ret void
    }

    define i32 @test_escape_soundness() {
    entry:
      %loc = alloca i32
      %esc_ext = alloca i32
      %esc_def = alloca i32
      store i32 11, i32* %loc
      store i32 22, i32* %esc_ext
      store i32 42, i32* %esc_def
      store i32 3, i32* @g_ext

      call void @ext_unknown(i32* %esc_ext)
      call void @overwrite_escaped(i32* %esc_def)

      ; Strictly-local alloca %loc MUST survive both calls.
      %vloc = load i32, i32* %loc
      %ok_loc = icmp eq i32 %vloc, 11
      %zloc = zext i1 %ok_loc to i32
      call void @__VERIFIER_assert(i32 %zloc)

      ; Escaped local passed to ext_unknown MUST NOT stay 22.
      %vesc = load i32, i32* %esc_ext
      %bad_esc = icmp eq i32 %vesc, 22
      %zesc = zext i1 %bad_esc to i32
      call void @__VERIFIER_assert(i32 %zesc)

      ; Mutable global MAY be modified by ext_unknown -> MUST NOT stay 3.
      %vg = load i32, i32* @g_ext
      %bad_g = icmp eq i32 %vg, 3
      %zg = zext i1 %bad_g to i32
      call void @__VERIFIER_assert(i32 %zg)

      ; Escaped local overwritten by defined callee MUST NOT stay 42!
      %vdef = load i32, i32* %esc_def
      %bad_def = icmp eq i32 %vdef, 42
      %zdef = zext i1 %bad_def to i32
      call void @__VERIFIER_assert(i32 %zdef)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SoundnessTests");
  Function *loopFn = getFunctionChecked(*M, "loop_array_weak");
  Function *escFn = getFunctionChecked(*M, "test_escape_soundness");

  for (const char *dom : {"Interval", "Octagon", "Eq", "ExplicitValue"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport lRep =
        analyzeFunctionProperties(*M, *loopFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(lRep.byProperty.at(PropertyKind::Assertion).safe, 0u) << dom;
    EXPECT_GE(lRep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              1u)
        << dom;

    PropertyCheckReport eRep =
        analyzeFunctionProperties(*M, *escFn, {PropertyKind::Assertion}, opt);
    const auto &ac = eRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u) << dom;
    EXPECT_EQ(ac.potentialViolations(), 3u) << dom;
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport lSym =
        analyzeFunctionProperties(*M, *loopFn, {PropertyKind::Assertion}, symOpt);
    EXPECT_EQ(lSym.byProperty.at(PropertyKind::Assertion).safe, 0u);
    EXPECT_GE(lSym.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              1u);

    PropertyCheckReport eSym =
        analyzeFunctionProperties(*M, *escFn, {PropertyKind::Assertion}, symOpt);
    const auto &ac = eSym.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u);
    EXPECT_EQ(ac.potentialViolations(), 3u);
  }

  auto directEsc =
      runDirectSymAbsRegionChecks(*M, *escFn, {PropertyKind::Assertion});
  EXPECT_EQ(directEsc.byProperty.at(PropertyKind::Assertion).safe, 1u);
  EXPECT_EQ(directEsc.byProperty.at(PropertyKind::Assertion).potentialViolations(),
            3u);
}

TEST(PlasmaPropertyChecker, IndirectCallTargetPruningViaSeaDsa) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    @unused_bad_slot = internal global i32 ()* @bad_cb

    define i32 @good_cb() {
    entry:
      call void @__VERIFIER_assert(i32 1)
      ret i32 42
    }

    define i32 @bad_cb() {
    entry:
      call void @__VERIFIER_assert(i32 0)
      ret i32 0
    }

    define i32 @main() {
    entry:
      %fp_slot = alloca i32 ()*
      store i32 ()* @good_cb, i32 ()** %fp_slot
      %fp = load i32 ()*, i32 ()** %fp_slot
      %v = call i32 %fp()
      ret i32 %v
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "IndirectPrune");
  Function *mainFn = getFunctionChecked(*M, "main");

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    opt.interprocedural = true;
    opt.aliasAnalysis = "seadsa";
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              0u)
        << dom;

    // Without oracle indirect call pruning, @bad_cb is address-taken so
    // soundness requires checking it -> reports a violation.
    opt.aliasAnalysis = "off";
    PropertyCheckReport offRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(
        offRep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 1u)
        << dom;
  }

  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.interprocedural = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport symRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::Assertion},
        symOpt);
    EXPECT_EQ(
        symRep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 0u);
  }
}

TEST(PlasmaPropertyChecker, NullableMallocAndPtrToIntAndNegativeGepRegressions) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare noalias i8* @malloc(i64)
    declare noalias nonnull i8* @xmalloc_nonnull(i64)

    @arr = global [3 x i32] [i32 10, i32 20, i32 30]

    define i32 @test_nullable_malloc() {
    entry:
      %p = call i8* @malloc(i64 5)
      %ok = icmp ne i8* %p, null
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)

      %q = call i8* @xmalloc_nonnull(i64 8)
      %okq = icmp ne i8* %q, null
      %zq = zext i1 %okq to i32
      call void @__VERIFIER_assert(i32 %zq)
      ret i32 0
    }

    define i32 @test_ptr_int_casts() {
    entry:
      %dead = inttoptr i64 3735928559 to i32*
      %c1 = icmp ne i32* %dead, null
      %z1 = zext i1 %c1 to i32
      call void @__VERIFIER_assert(i32 %z1)

      %nil = inttoptr i64 0 to i32*
      %c2 = icmp eq i32* %nil, null
      %z2 = zext i1 %c2 to i32
      call void @__VERIFIER_assert(i32 %z2)

      %p20 = inttoptr i64 20 to i8*
      %p10 = inttoptr i64 10 to i8*
      %i20 = ptrtoint i8* %p20 to i64
      %i10 = ptrtoint i8* %p10 to i64
      %diff = sub i64 %i20, %i10
      %c3 = icmp eq i64 %diff, 10
      %z3 = zext i1 %c3 to i32
      call void @__VERIFIER_assert(i32 %z3)

      %base = getelementptr [3 x i32], [3 x i32]* @arr, i64 0, i64 0
      %adv = getelementptr i32, i32* %base, i64 2
      %ib = ptrtoint i32* %base to i64
      %ia = ptrtoint i32* %adv to i64
      %adiff = sub i64 %ia, %ib
      %c4 = icmp eq i64 %adiff, 8
      %z4 = zext i1 %c4 to i32
      call void @__VERIFIER_assert(i32 %z4)
      ret i32 0
    }

    define i32 @main() {
    entry:
      %base = getelementptr [3 x i32], [3 x i32]* @arr, i64 0, i64 0
      %neg = getelementptr i32, i32* %base, i64 -1
      %elem = getelementptr i32, i32* %neg, i64 2
      %val = load i32, i32* %elem
      %ok = icmp eq i32 %val, 20
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "Regressions1");
  Function *mallocFn = getFunctionChecked(*M, "test_nullable_malloc");
  Function *castFn = getFunctionChecked(*M, "test_ptr_int_casts");
  Function *mainFn = getFunctionChecked(*M, "main");

  // 1. Nullable malloc must NOT be falsely proven non-null; nonnull attr succeeds.
  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport mRep = analyzeFunctionProperties(
        *M, *mallocFn, {PropertyKind::Assertion}, symOpt);
    const auto &ac = mRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u);
    EXPECT_EQ(ac.warning, 1u);
    EXPECT_EQ(ac.error, 0u);

    auto directM = runDirectSymAbsRegionChecks(
        *M, *mallocFn, {PropertyKind::Assertion},
        "Interval, Zones, MemRegions, RegionValues", "seadsa", false);
    const auto &dac = directM.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(dac.safe, 1u);
    EXPECT_EQ(dac.warning, 1u);
    EXPECT_EQ(dac.error, 0u);
  }

  // 2. ptrtoint/inttoptr semantics under BlockModel/RegionModel.
  {
    auto directCasts = runDirectSymAbsRegionChecks(
        *M, *castFn, {PropertyKind::Assertion},
        "Interval, Zones, MemRegions, RegionValues", "seadsa", false);
    const auto &cac = directCasts.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(cac.safe, 4u);
    EXPECT_EQ(cac.potentialViolations(), 0u);
  }

  // 3. Left-shifted SeaDsa node from negative GEP must subtract site offset.
  {
    auto directNeg = runDirectSymAbsRegionChecks(
        *M, *mainFn, {PropertyKind::Assertion, PropertyKind::BufferOverflow},
        "Interval, Zones, RegionValues", "seadsa", /*seedEntryGlobals=*/true);
    EXPECT_EQ(directNeg.byProperty.at(PropertyKind::Assertion).safe, 1u);
    EXPECT_EQ(
        directNeg.byProperty.at(PropertyKind::Assertion).potentialViolations(),
        0u);
    EXPECT_EQ(directNeg.byProperty.at(PropertyKind::BufferOverflow).safe, 1u);

    auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa");
    symabs_ai::HeapRegionOracle oracle(*M, aa.get());
    const Instruction *negInst = nullptr;
    for (const Instruction &I : mainFn->getEntryBlock()) {
      if (I.getName() == "neg") {
        negInst = &I;
        break;
      }
    }
    ASSERT_NE(negInst, nullptr);
    auto negFacts = oracle.getPointerObjectFacts(*mainFn, negInst);
    EXPECT_FALSE(negFacts.knownValidObject);
  }
}

TEST(PlasmaPropertyChecker, IndirectCallbackModRefVolatileAndMalformedCallRobustness) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare i32 @asprintf(i8**, i8*, ...)

    @cb_global = global i32 0
    @vol_global = global i32 0
    @.fmt = private constant [4 x i8] c"%d\0A\00"

    define void @set_global(i32 %v) {
    entry:
      store i32 %v, i32* @cb_global
      ret void
    }

    define void @call_cb(void (i32)* %cb) {
    entry:
      call void %cb(i32 2)
      ret void
    }

    define i32 @test_cb_modref() {
    entry:
      call void @call_cb(void (i32)* @set_global)
      %g = load i32, i32* @cb_global
      %ok = icmp eq i32 %g, 2
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 0
    }

    define i32 @test_volatile() {
    entry:
      %v0 = load volatile i32, i32* @vol_global
      %z0 = icmp eq i32 %v0, 0
      br i1 %z0, label %then, label %done
    then:
      %v1 = load volatile i32, i32* @vol_global
      %z1 = icmp eq i32 %v1, 0
      %z = zext i1 %z1 to i32
      call void @__VERIFIER_assert(i32 %z)
      br label %done
    done:
      ret i32 0
    }

    define i32 @test_asprintf_and_undef_call() {
    entry:
      %buf = alloca i8*
      store i8* null, i8** %buf
      %fmtp = getelementptr inbounds [4 x i8], [4 x i8]* @.fmt, i64 0, i64 0
      %n = call i32 (i8**, i8*, ...) @asprintf(i8** %buf, i8* %fmtp, i32 42)
      %fp = bitcast void (...)* undef to void ()*
      call void %fp()
      ret i32 %n
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "ModRefVolatileCrash");
  Function *cbFn = getFunctionChecked(*M, "test_cb_modref");
  Function *volFn = getFunctionChecked(*M, "test_volatile");
  Function *robFn = getFunctionChecked(*M, "test_asprintf_and_undef_call");

  // 1. Callee indirect callback must NOT falsely assume @cb_global stays 0.
  {
    auto directCb = runDirectSymAbsRegionChecks(
        *M, *cbFn, {PropertyKind::Assertion}, "Interval, Zones, RegionValues",
        "seadsa", /*seedEntryGlobals=*/false);
    EXPECT_EQ(directCb.byProperty.at(PropertyKind::Assertion).error, 0u);

    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport sCb = analyzeFunctionProperties(
        *M, *cbFn, {PropertyKind::Assertion}, symOpt);
    EXPECT_EQ(sCb.byProperty.at(PropertyKind::Assertion).error, 0u);
  }

  // 2. Volatile load must NOT be proven Safe by any Plasma native domain or symabs.
  for (const char *dom : {"Interval", "Octagon", "Eq", "ExplicitValue"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport vRep = analyzeFunctionProperties(
        *M, *volFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(vRep.byProperty.at(PropertyKind::Assertion).safe, 0u) << dom;
    EXPECT_GE(
        vRep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 1u)
        << dom;
  }
  {
    PlasmaPropertyOptions symOpt;
    symOpt.useSymAbs = true;
    symOpt.abstractDomain = "Interval";
    PropertyCheckReport sVol = analyzeFunctionProperties(
        *M, *volFn, {PropertyKind::Assertion}, symOpt);
    EXPECT_EQ(sVol.byProperty.at(PropertyKind::Assertion).safe, 0u);
    EXPECT_GE(sVol.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              1u);
  }

  // 3. asprintf (non-pointer-returning allocator spec) + undef indirect call
  // must run SeaDsa and HeapRegionOracle queries without crashing.
  {
    auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa");
    symabs_ai::HeapRegionOracle oracle(*M, aa.get());
    for (const Instruction &I : robFn->getEntryBlock()) {
      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        auto eff = oracle.resolveModRef(*CB);
        EXPECT_FALSE(eff.returnsFreshAllocation);
        (void)oracle.getPointerObjectFacts(*robFn, CB);
      }
    }
  }
}

TEST(PlasmaPropertyChecker, PointerLoopsAndSymbolicMallocBounds) {
  const char *ir = R"IR(
    declare noalias nonnull i8* @xmalloc(i64)

    define i32 @static_ptr_loop() {
    entry:
      %arr = alloca [10 x i8]
      %start = getelementptr inbounds [10 x i8], [10 x i8]* %arr, i64 0, i64 0
      %end = getelementptr inbounds [10 x i8], [10 x i8]* %arr, i64 0, i64 10
      br label %loop

    loop:
      %p = phi i8* [ %start, %entry ], [ %next, %body ]
      %cond = icmp ult i8* %p, %end
      br i1 %cond, label %body, label %exit

    body:
      store i8 1, i8* %p
      %next = getelementptr inbounds i8, i8* %p, i64 1
      br label %loop

    exit:
      ret i32 0
    }

    define i32 @symbolic_malloc_ptr_loop(i64 %n) {
    entry:
      %pos = icmp sge i64 %n, 1
      %bounded = icmp sle i64 %n, 1000
      %ok = and i1 %pos, %bounded
      br i1 %ok, label %alloc_bb, label %done

    alloc_bb:
      %buf = call i8* @xmalloc(i64 %n)
      %end = getelementptr inbounds i8, i8* %buf, i64 %n
      br label %loop

    loop:
      %p = phi i8* [ %buf, %alloc_bb ], [ %next, %body ]
      %cmp = icmp ult i8* %p, %end
      br i1 %cmp, label %body, label %done

    body:
      store i8 7, i8* %p
      %next = getelementptr inbounds i8, i8* %p, i64 1
      br label %loop

    done:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "PointerLoops");
  Function *staticFn = getFunctionChecked(*M, "static_ptr_loop");
  Function *dynFn = getFunctionChecked(*M, "symbolic_malloc_ptr_loop");
  const PropertyKind props[] = {PropertyKind::NullDereference,
                                PropertyKind::BufferOverflow};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport sRep = analyzeFunctionProperties(*M, *staticFn, props, opt);
    EXPECT_EQ(sRep.byProperty.at(PropertyKind::NullDereference).safe, 1u) << dom;
    EXPECT_EQ(sRep.byProperty.at(PropertyKind::BufferOverflow).safe, 1u) << dom;
    EXPECT_EQ(
        sRep.byProperty.at(PropertyKind::BufferOverflow).potentialViolations(),
        0u)
        << dom;
  }

  PlasmaPropertyOptions octOpt;
  octOpt.abstractDomain = "Octagon";
  PropertyCheckReport dRep = analyzeFunctionProperties(*M, *dynFn, props, octOpt);
  EXPECT_EQ(dRep.byProperty.at(PropertyKind::NullDereference).safe, 1u);
  EXPECT_EQ(dRep.byProperty.at(PropertyKind::BufferOverflow).safe, 1u);
  EXPECT_EQ(
      dRep.byProperty.at(PropertyKind::BufferOverflow).potentialViolations(), 0u);
}

TEST(PlasmaPropertyChecker, ArraySmashingMemsetAndConstantGlobalArrayRange) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare void @llvm.memset.p0i8.i64(i8* nocapture writeonly, i8, i64, i1)

    @const_tbl = internal constant [4 x i32] [i32 10, i32 20, i32 30, i32 40]

    define i32 @test_memset_and_const_array(i64 %idx) {
    entry:
      %zbuf = alloca [4 x i32]
      %zraw = bitcast [4 x i32]* %zbuf to i8*
      call void @llvm.memset.p0i8.i64(i8* %zraw, i8 0, i64 16, i1 false)
      %zp = getelementptr inbounds [4 x i32], [4 x i32]* %zbuf, i64 0, i64 %idx
      %zv = load i32, i32* %zp
      %zok = icmp eq i32 %zv, 0
      %zz = zext i1 %zok to i32
      call void @__VERIFIER_assert(i32 %zz)

      %bbuf = alloca [16 x i8]
      %braw = bitcast [16 x i8]* %bbuf to i8*
      call void @llvm.memset.p0i8.i64(i8* %braw, i8 5, i64 16, i1 false)
      %bp = getelementptr inbounds [16 x i8], [16 x i8]* %bbuf, i64 0, i64 %idx
      %bv = load i8, i8* %bp
      %bok = icmp eq i8 %bv, 5
      %bz = zext i1 %bok to i32
      call void @__VERIFIER_assert(i32 %bz)

      ; Wide i32 read from byte-filled memset(5) MUST stay Warning (soundness)
      %braw32 = bitcast [16 x i8]* %bbuf to i32*
      %bad32 = load i32, i32* %braw32
      %wchk = icmp eq i32 %bad32, 5
      %wz = zext i1 %wchk to i32
      call void @__VERIFIER_assert(i32 %wz)

      %tp = getelementptr inbounds [4 x i32], [4 x i32]* @const_tbl, i64 0, i64 %idx
      %tv = load i32, i32* %tp
      %tlo = icmp sge i32 %tv, 10
      %thi = icmp sle i32 %tv, 40
      %tok = and i1 %tlo, %thi
      %tz = zext i1 %tok to i32
      call void @__VERIFIER_assert(i32 %tz)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SmashingAndConstArr");
  Function *F = getFunctionChecked(*M, "test_memset_and_const_array");
  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::Assertion}, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 3u) << dom;
    EXPECT_EQ(ac.warning, 1u) << dom;
    EXPECT_EQ(ac.error, 0u) << dom;
  }
}

TEST(PlasmaPropertyChecker, LoopMallocRecencyAndPointerSlotRoundtrip) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare noalias nonnull i8* @xmalloc(i64)

    define i32 @loop_recency_test() {
    entry:
      br label %loop

    loop:
      %i = phi i32 [ 0, %entry ], [ %next, %cont ]
      %prev = phi i32* [ null, %entry ], [ %ip, %cont ]
      %c = icmp slt i32 %i, 3
      br i1 %c, label %body, label %exit

    body:
      %raw = call i8* @xmalloc(i64 4)
      %ip = bitcast i8* %raw to i32*
      store i32 42, i32* %ip
      %has_prev = icmp ne i32* %prev, null
      br i1 %has_prev, label %chk_prev, label %cont

    chk_prev:
      store i32 7, i32* %prev
      %pv = load i32, i32* %prev
      %bad = icmp eq i32 %pv, 42
      %bz = zext i1 %bad to i32
      call void @__VERIFIER_assert(i32 %bz)
      br label %cont

    cont:
      %v = load i32, i32* %ip
      %ok = icmp eq i32 %v, 42
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      %next = add nsw i32 %i, 1
      br label %loop

    exit:
      ret i32 0
    }

    define i32 @ptr_slot_roundtrip() {
    entry:
      %x = alloca i32
      %slot = alloca i32*
      store i32* %x, i32** %slot
      %loaded = load i32*, i32** %slot
      store i32 77, i32* %loaded
      %xv = load i32, i32* %x
      %ok = icmp eq i32 %xv, 77
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "RecencyAndSlot");
  Function *recFn = getFunctionChecked(*M, "loop_recency_test");
  Function *slotFn = getFunctionChecked(*M, "ptr_slot_roundtrip");

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rRep =
        analyzeFunctionProperties(*M, *recFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(rRep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(rRep.byProperty.at(PropertyKind::Assertion).warning, 1u) << dom;
    EXPECT_EQ(rRep.byProperty.at(PropertyKind::Assertion).error, 0u) << dom;

    PropertyCheckReport sRep = analyzeFunctionProperties(
        *M, *slotFn,
        {PropertyKind::Assertion, PropertyKind::NullDereference,
         PropertyKind::BufferOverflow},
        opt);
    EXPECT_EQ(sRep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(sRep.byProperty.at(PropertyKind::NullDereference).safe, 4u)
        << dom;
    EXPECT_EQ(sRep.byProperty.at(PropertyKind::BufferOverflow).safe, 4u) << dom;
  }
}

TEST(PlasmaPropertyChecker, LoopWideningDelayThresholdsAndNarrowing) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @count_up_threshold() {
    entry:
      br label %loop

    loop:
      %i = phi i32 [ 0, %entry ], [ %next, %body ]
      %c = icmp slt i32 %i, 10
      br i1 %c, label %body, label %exit

    body:
      %next = add nsw i32 %i, 1
      br label %loop

    exit:
      %ok = icmp eq i32 %i, 10
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %i
    }

    define i32 @count_down_zero() {
    entry:
      br label %loop

    loop:
      %i = phi i32 [ 5, %entry ], [ %dec, %body ]
      %c = icmp sgt i32 %i, 0
      br i1 %c, label %body, label %exit

    body:
      %dec = add nsw i32 %i, -1
      br label %loop

    exit:
      %ok = icmp eq i32 %i, 0
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %i
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "LoopThresholdsNarrowing");
  Function *upFn = getFunctionChecked(*M, "count_up_threshold");
  Function *dnFn = getFunctionChecked(*M, "count_down_zero");

  for (const char *dom :
       {"Interval", "Octagon", "Wrapped", "IntervalCongruence"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport upRep =
        analyzeFunctionProperties(*M, *upFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(upRep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(
        upRep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 0u)
        << dom;

    PropertyCheckReport dnRep =
        analyzeFunctionProperties(*M, *dnFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(dnRep.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(
        dnRep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 0u)
        << dom;
  }

  // Disabling thresholds + narrowing + delay loses exact i == 10 post-loop.
  PlasmaPropertyOptions coarse;
  coarse.abstractDomain = "Interval";
  coarse.loopWidenDelay = 0;
  coarse.enableNarrowing = false;
  coarse.useLoopThresholds = false;
  PropertyCheckReport coarseRep =
      analyzeFunctionProperties(*M, *upFn, {PropertyKind::Assertion}, coarse);
  EXPECT_EQ(coarseRep.byProperty.at(PropertyKind::Assertion).safe, 0u);
}

TEST(PlasmaPropertyChecker, WrappedIntervalUnsignedRangeCheckAndWraparound) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @clang_range_check(i32 %x) {
    entry:
      %shifted = sub i32 %x, 10
      %in_range = icmp ult i32 %shifted, 10
      br i1 %in_range, label %ok_bb, label %done

    ok_bb:
      %ge10 = icmp sge i32 %x, 10
      %le19 = icmp sle i32 %x, 19
      %both = and i1 %ge10, %le19
      %z = zext i1 %both to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %x

    done:
      ret i32 0
    }

    define i8 @wrap_8bit() {
    entry:
      %w = add i8 -6, 10
      %ok = icmp eq i8 %w, 4
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i8 %w
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "WrappedRangeTest");
  Function *rngFn = getFunctionChecked(*M, "clang_range_check");
  Function *wrapFn = getFunctionChecked(*M, "wrap_8bit");

  for (const char *dom : {"Wrapped", "WrappedCongruence"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport r1 =
        analyzeFunctionProperties(*M, *rngFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(r1.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(r1.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              0u)
        << dom;

    PropertyCheckReport r2 =
        analyzeFunctionProperties(*M, *wrapFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(r2.byProperty.at(PropertyKind::Assertion).safe, 1u) << dom;
    EXPECT_EQ(r2.byProperty.at(PropertyKind::Assertion).potentialViolations(),
              0u)
        << dom;
  }
}

TEST(PlasmaPropertyChecker, CongruenceImpossibleBranchAndReducedProduct) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @even_odd_and_stride(i32 %k) {
    entry:
      %even = mul i32 %k, 4
      %rem = urem i32 %even, 4
      %ok_rem = icmp eq i32 %rem, 0
      %zr = zext i1 %ok_rem to i32
      call void @__VERIFIER_assert(i32 %zr)

      %is_five = icmp eq i32 %even, 5
      br i1 %is_five, label %dead, label %join

    dead:
      call void @__VERIFIER_assert(i32 0)
      br label %join

    join:
      %lo = icmp sge i32 %even, 1
      %hi = icmp sle i32 %even, 1
      %eq1 = and i1 %lo, %hi
      br i1 %eq1, label %red_dead, label %exit

    red_dead:
      call void @__VERIFIER_assert(i32 0)
      br label %exit

    exit:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "CongruenceTest");
  Function *F = getFunctionChecked(*M, "even_odd_and_stride");

  // Pure Congruence proves rem == 0 Safe and %even == 5 unreachable.
  {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Congruence";
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::Assertion}, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u);
    EXPECT_GE(ac.unreachable, 1u);
  }

  // Reduced products additionally prune `%even in [1, 1]` as impossible (unreachable == 2!).
  for (const char *dom :
       {"IntervalCongruence", "WrappedCongruence", "OctagonCongruence",
        "GaugeCongruence"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::Assertion}, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u) << dom;
    EXPECT_EQ(ac.unreachable, 2u) << dom;
    EXPECT_EQ(ac.potentialViolations(), 0u) << dom;
  }
}

TEST(PlasmaPropertyChecker, GaugeStridedLoopProvesScaledBufferBounds) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define i32 @strided_write() {
    entry:
      %buf = alloca [40 x i8]
      br label %loop

    loop:
      %i = phi i64 [ 0, %entry ], [ %inext, %body ]
      %p = phi i64 [ 0, %entry ], [ %pnext, %body ]
      %cond = icmp slt i64 %i, 10
      br i1 %cond, label %body, label %exit

    body:
      %p_le = icmp sle i64 %p, 36
      %zp = zext i1 %p_le to i32
      call void @__VERIFIER_assert(i32 %zp)
      %off = add nsw i64 %p, 3
      %ptr = getelementptr inbounds [40 x i8], [40 x i8]* %buf, i64 0, i64 %off
      store i8 1, i8* %ptr
      %inext = add nsw i64 %i, 1
      %pnext = add nsw i64 %p, 4
      br label %loop

    exit:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "GaugeStridedLoop");
  Function *F = getFunctionChecked(*M, "strided_write");

  PlasmaPropertyOptions gOpt;
  gOpt.abstractDomain = "Gauge";
  PropertyCheckReport rep = analyzeFunctionProperties(
      *M, *F,
      {PropertyKind::Assertion, PropertyKind::NullDereference,
       PropertyKind::BufferOverflow},
      gOpt);
  EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 1u);
  EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).potentialViolations(),
            0u);
  EXPECT_EQ(rep.byProperty.at(PropertyKind::NullDereference).safe, 1u);
  EXPECT_EQ(rep.byProperty.at(PropertyKind::BufferOverflow).safe, 1u);
  EXPECT_EQ(
      rep.byProperty.at(PropertyKind::BufferOverflow).potentialViolations(), 0u);
}

TEST(PlasmaPropertyChecker,
     WtoEngineMatchesRegexAndPreservesRecursionAndSwitchPrecision) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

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

    define i32 @main(i32 %k) {
    entry:
      %p = call i32 @pos_rec(i32 %k)
      %pos = icmp sge i32 %p, 1
      %zp = zext i1 %pos to i32
      call void @__VERIFIER_assert(i32 %zp)

      switch i32 %k, label %sw_def [
        i32 0, label %c0
        i32 1, label %c1
      ]

    c0:
      %ok0 = icmp eq i32 %k, 0
      %z0 = zext i1 %ok0 to i32
      call void @__VERIFIER_assert(i32 %z0)
      br label %after_sw

    c1:
      %ok1 = icmp eq i32 %k, 1
      %z1 = zext i1 %ok1 to i32
      call void @__VERIFIER_assert(i32 %z1)
      br label %after_sw

    sw_def:
      %ne0 = icmp ne i32 %k, 0
      %zne = zext i1 %ne0 to i32
      call void @__VERIFIER_assert(i32 %zne)
      br label %after_sw

    after_sw:
      br label %loop

    loop:
      %i = phi i32 [ 0, %after_sw ], [ %inext, %body ]
      %cond = icmp slt i32 %i, 8
      br i1 %cond, label %body, label %exit

    body:
      %inext = add nsw i32 %i, 1
      br label %loop

    exit:
      %i8 = icmp eq i32 %i, 8
      %zi = zext i1 %i8 to i32
      call void @__VERIFIER_assert(i32 %zi)
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "WtoRegexRecSwitch");
  Function *mainFn = getFunctionChecked(*M, "main");
  for (PlasmaEngineKind eng : {PlasmaEngineKind::Regex, PlasmaEngineKind::Wto}) {
    for (const char *dom : {"Interval", "Octagon"}) {
      PlasmaPropertyOptions opt;
      opt.engine = eng;
      opt.interprocedural = true;
      opt.abstractDomain = dom;
      opt.analyzeRecursiveFunctions = true;
      PropertyCheckReport rep = analyzeInterproceduralProperties(
          *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::Assertion},
          opt);
      const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
      EXPECT_EQ(ac.safe, 5u) << dom << " eng=" << static_cast<int>(eng);
      EXPECT_EQ(ac.potentialViolations(), 0u)
          << dom << " eng=" << static_cast<int>(eng);
    }
  }
}

TEST(PlasmaPropertyChecker, ExpandedLibcPosixModelsReallocStrchrGetoptAndIoBounds) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare i8* @malloc(i64)
    declare i8* @realloc(i8*, i64)
    declare i8* @strchr(i8*, i32)
    declare i64 @fread(i8*, i64, i64, i8*)
    declare i64 @read(i32, i8*, i64)
    declare i32 @snprintf(i8*, i64, i8*, ...)
    declare i32 @getopt(i32, i8**, i8*)
    declare i32 @getopt_long(i32, i8**, i8*, i8*, i32*)

    @optind = external global i32
    @.str = private unnamed_addr constant [6 x i8] c"hello\00"
    @.optstr = private unnamed_addr constant [3 x i8] c"ab\00"

    define i32 @test_libc_models(i32 %argc, i8** %argv, i32 %fd, i8* %stream) {
    entry:
      ; 1. realloc(null, 16): no false NullDereference!
      %rn = call i8* @realloc(i8* null, i64 16)
      %rn_ok = icmp ne i8* %rn, null
      br i1 %rn_ok, label %realloc_nonnull, label %after_realloc

    realloc_nonnull:
      ; Grow realloc pointer to 32 bytes and write offset 20 safely.
      %grown = call i8* @realloc(i8* %rn, i64 32)
      %gr_ok = icmp ne i8* %grown, null
      br i1 %gr_ok, label %grown_ok, label %after_realloc

    grown_ok:
      %p20 = getelementptr inbounds i8, i8* %grown, i64 20
      store i8 9, i8* %p20
      br label %after_realloc

    after_realloc:
      ; 2. strchr non-null guard makes dereference Safe.
      %s = getelementptr inbounds [6 x i8], [6 x i8]* @.str, i64 0, i64 0
      %hit = call i8* @strchr(i8* %s, i32 101)
      %hit_ok = icmp ne i8* %hit, null
      br i1 %hit_ok, label %strchr_bb, label %after_str

    strchr_bb:
      %ch = load i8, i8* %hit
      br label %after_str

    after_str:
      ; 3. snprintf(null, 0, ...) is C-standard Safe (0 bytes) and returns >= -1.
      %fmt = getelementptr inbounds [6 x i8], [6 x i8]* @.str, i64 0, i64 0
      %sn = call i32 (i8*, i64, i8*, ...) @snprintf(i8* null, i64 0, i8* %fmt)
      %sn_nn = icmp sge i32 %sn, -1
      %z_sn = zext i1 %sn_nn to i32
      call void @__VERIFIER_assert(i32 %z_sn)

      ; 4. read(fd, buf, 16) returns [-1, 16], safe upper bound check.
      %rbuf = alloca [16 x i8]
      %rptr = getelementptr inbounds [16 x i8], [16 x i8]* %rbuf, i64 0, i64 0
      %rc = call i64 @read(i32 %fd, i8* %rptr, i64 16)
      %r_ok = icmp sle i64 %rc, 16
      %z_r = zext i1 %r_ok to i32
      call void @__VERIFIER_assert(i32 %z_r)

      ; 5. getopt sets optind >= 1 and returns [-1, 255].
      %os = getelementptr inbounds [3 x i8], [3 x i8]* @.optstr, i64 0, i64 0
      %go = call i32 @getopt(i32 %argc, i8** %argv, i8* %os)
      %go_lo = icmp sge i32 %go, -1
      %go_hi = icmp sle i32 %go, 255
      %go_rng = and i1 %go_lo, %go_hi
      %z_go = zext i1 %go_rng to i32
      call void @__VERIFIER_assert(i32 %z_go)
      %oi = load i32, i32* @optind
      %oi_pos = icmp sge i32 %oi, 1
      %z_oi = zext i1 %oi_pos to i32
      call void @__VERIFIER_assert(i32 %z_oi)

      ; 6. getopt_long MUST NOT clamp return to [-1, 255] (can return 256 / -2).
      %gl = call i32 @getopt_long(i32 %argc, i8** %argv, i8* %os, i8* null, i32* null)
      %gl_eq256 = icmp eq i32 %gl, 256
      br i1 %gl_eq256, label %gl_custom, label %done

    gl_custom:
      call void @__VERIFIER_assert(i32 0)
      br label %done

    done:
      ret i32 0
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "LibcPosixModels");
  Function *F = getFunctionChecked(*M, "test_libc_models");
  const PropertyKind props[] = {PropertyKind::Assertion,
                                PropertyKind::NullDereference,
                                PropertyKind::BufferOverflow};

  for (const char *dom : {"Interval", "Octagon"}) {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    // 4 safe assertions (sn >= 0, rc <= 16, getopt in [-1,255], optind >= 1),
    // 1 warning (gl_custom assert(0) must NOT be pruned as unreachable!).
    EXPECT_EQ(ac.safe, 4u) << dom;
    EXPECT_EQ(ac.warning, 1u) << dom;
    EXPECT_EQ(ac.unreachable, 0u) << dom;
    EXPECT_EQ(ac.error, 0u) << dom;

    const auto &nc = rep.byProperty.at(PropertyKind::NullDereference);
    // p20 store, strchr load, snprintf(null,0), read-buf all Safe (no false
    // NullDereference on realloc(null,16) or strchr).
    EXPECT_GE(nc.safe, 4u) << dom;
    EXPECT_EQ(nc.error, 0u) << dom;

    const auto &bc = rep.byProperty.at(PropertyKind::BufferOverflow);
    // p20 store into realloc(32) Safe, snprintf(null,0) Safe, read-buf(16) Safe!
    EXPECT_GE(bc.safe, 3u) << dom;
    EXPECT_EQ(bc.error, 0u) << dom;
  }
}

TEST(PlasmaPropertyChecker,
     SymAbsInterproceduralHonorsDefaultIntraUnboundedCacheDepthAndRecursive) {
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

  // 20-level acyclic call chain (> old kMaxCallDepth=16).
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
    define i32 @caller_intra_test() {
    entry:
      %v = call i32 @id(i32 7)
      %ok = icmp eq i32 %v, 7
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 0
    }

    define i32 @caller_cache_and_depth() {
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

      %deep = call i32 @chain_0(i32 42)
      %okd = icmp eq i32 %deep, 42
      %zd = zext i1 %okd to i32
      call void @__VERIFIER_assert(i32 %zd)

      %r1 = call i32 @relay(i32 10)
      %r2 = call i32 @relay(i32 20)
      %sum = add nsw i32 %r1, %r2
      %oks = icmp eq i32 %sum, 30
      %zs = zext i1 %oks to i32
      call void @__VERIFIER_assert(i32 %zs)
      ret i32 0
    }

    define i32 @caller_rec(i32 %k) {
    entry:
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

    define i32 @caller_clamp_ret(i32 %k) {
    entry:
      %res = call i32 @clamp_rec(i32 %k)
      ret i32 %res
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SymAbsClamParity");
  Function *intraFn = getFunctionChecked(*M, "caller_intra_test");
  Function *cacheDepthFn = getFunctionChecked(*M, "caller_cache_and_depth");
  Function *recCaller = getFunctionChecked(*M, "caller_rec");
  Function *clampRetCaller = getFunctionChecked(*M, "caller_clamp_ret");

  // 1. Default (interprocedural=false) SymAbs must remain strictly intraprocedural.
  {
    PlasmaPropertyOptions intraOpt;
    intraOpt.useSymAbs = true;
    intraOpt.abstractDomain = "Interval";
    PropertyCheckReport intraRep = analyzeFunctionProperties(
        *M, *intraFn, {PropertyKind::Assertion}, intraOpt);
    EXPECT_EQ(intraRep.byProperty.at(PropertyKind::Assertion).safe, 0u);
    EXPECT_EQ(intraRep.byProperty.at(PropertyKind::Assertion).warning, 1u);

    PlasmaSymAbsOptions directIntra;
    EXPECT_FALSE(directIntra.recursive);
  }

  // 2. Unbounded cache (>8 entries), unbounded depth (>16 hops), and multi-hop
  //    call-string contexts succeed under both Regex and WTO engines.
  for (PlasmaEngineKind eng : {PlasmaEngineKind::Regex, PlasmaEngineKind::Wto}) {
    PlasmaPropertyOptions ipOpt;
    ipOpt.useSymAbs = true;
    ipOpt.interprocedural = true;
    ipOpt.engine = eng;
    ipOpt.abstractDomain = "Interval";
    PropertyCheckReport rep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{cacheDepthFn}, {PropertyKind::Assertion},
        ipOpt);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 3u)
        << static_cast<int>(eng);
    EXPECT_EQ(
        rep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 0u)
        << static_cast<int>(eng);
  }

  // 2b. Explicit cache cap=1 falls back to TOP on %c9.
  {
    PlasmaPropertyOptions cappedOpt;
    cappedOpt.useSymAbs = true;
    cappedOpt.interprocedural = true;
    cappedOpt.abstractDomain = "Interval";
    cappedOpt.maxCallCacheEntries = 1;
    PropertyCheckReport cappedRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{cacheDepthFn}, {PropertyKind::Assertion},
        cappedOpt);
    EXPECT_GE(cappedRep.byProperty.at(PropertyKind::Assertion).warning, 1u);
  }

  // 3. Recursive calls are conservatively cut at top by default, and proven safe
  //    when analyzeRecursiveFunctions (--interprocedural-recursive) is enabled.
  //    (pos_or_rec and clamp_rec force SymAbsContextCallSummarizer rather than
  //    native Octagon pre-filter.)
  for (PlasmaEngineKind eng : {PlasmaEngineKind::Regex, PlasmaEngineKind::Wto}) {
    PlasmaPropertyOptions noRecOpt;
    noRecOpt.useSymAbs = true;
    noRecOpt.interprocedural = true;
    noRecOpt.engine = eng;
    noRecOpt.abstractDomain = "Interval";
    noRecOpt.analyzeRecursiveFunctions = false;
    PropertyCheckReport noRecRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{recCaller}, {PropertyKind::Assertion},
        noRecOpt);
    EXPECT_EQ(noRecRep.byProperty.at(PropertyKind::Assertion).warning, 2u)
        << static_cast<int>(eng);

    PlasmaPropertyOptions recOpt = noRecOpt;
    recOpt.analyzeRecursiveFunctions = true;
    PropertyCheckReport recRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{recCaller}, {PropertyKind::Assertion},
        recOpt);
    EXPECT_EQ(recRep.byProperty.at(PropertyKind::Assertion).safe, 2u)
        << static_cast<int>(eng);
    EXPECT_EQ(
        recRep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 0u)
        << static_cast<int>(eng);
  }

  // 4. PlasmaSymAbs standalone interprocedural helpers honor the same options
  //    including recursive narrowing ([1, 100]).
  for (PlasmaEngineKind eng : {PlasmaEngineKind::Regex, PlasmaEngineKind::Wto}) {
    PlasmaSymAbsOptions symIp;
    symIp.abstractDomain = "Interval";
    symIp.representAllInstructions = true;
    symIp.engine = eng;
    symIp.solverTimeoutMs = 2000;
    symIp.analyzeRecursiveFunctions = true;
    auto recState = lotus::plasma::analyzeSymAbsInterproceduralToReturn(
        *M, ArrayRef<const Function *>{clampRetCaller}, *clampRetCaller, symIp);
    ASSERT_NE(recState, nullptr);
    EXPECT_FALSE(recState->isBottom());
    symabs_ai::PrettyPrinter pp(/*output_html=*/false);
    recState->prettyPrint(pp);
    EXPECT_NE(pp.str().find("[1, 100]"), std::string::npos) << pp.str();
  }
}

TEST(PlasmaPropertyChecker, SparrowAAOracleModRefCallTargetsAndSafety) {
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)
    declare i8* @malloc(i64)
    declare void @free(i8*)
    declare i8* @unknown_ext()
    declare void @opaque_ext()
    declare void @llvm.memset.p0i8.i64(i8*, i8, i64, i1)

    @g1 = global i32 10
    @g2 = global i32 20

    define void @write_g1() {
    entry:
      store i32 99, i32* @g1
      ret void
    }

    define void @write_g2() {
    entry:
      store i32 77, i32* @g2
      ret void
    }

    define void @call_opaque() {
    entry:
      call void @opaque_ext()
      ret void
    }

    define i8* @id_ptr(i8* %p) {
    entry:
      ret i8* %p
    }

    define i32 @test_modref_and_indirect(i1 %cond) {
    entry:
      %slot = alloca i32
      store i32 7, i32* %slot
      store i32 20, i32* @g2
      %fp = select i1 %cond, void ()* @write_g1, void ()* @write_g1
      call void %fp()
      %sv = load i32, i32* %slot
      %gv2 = load i32, i32* @g2
      %sum = add i32 %sv, %gv2
      %ok = icmp eq i32 %sum, 27
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      call void @call_opaque()
      ret i32 0
    }

    define void @test_uaf_sparrow() {
    entry:
      %raw = call i8* @malloc(i64 4)
      call void @llvm.memset.p0i8.i64(i8* %raw, i8 0, i64 4, i1 false)
      %ip = bitcast i8* %raw to i32*
      %v0 = load i32, i32* %ip
      call void @free(i8* %raw)
      store i32 %v0, i32* %ip
      ret void
    }

    define void @test_soundness_and_cs(i1 %cond, i32* %uncalled_arg) {
    entry:
      %local = alloca i32
      %ext = call i8* @unknown_ext()
      %local8 = bitcast i32* %local to i8*
      %mixed = select i1 %cond, i8* %local8, i8* %ext
      %mixed_i32 = bitcast i8* %mixed to i32*
      %phi_arg = select i1 %cond, i32* %uncalled_arg, i32* %local

      %nslot = alloca i32*
      store i32* null, i32** %nslot
      %nloaded = load i32*, i32** %nslot

      %fp_bad = bitcast void (...)* undef to void ()*
      call void %fp_bad()

      %m1 = call i8* @malloc(i64 4)
      %m2 = call i8* @malloc(i64 4)
      %r1 = call i8* @id_ptr(i8* %m1)
      %r2 = call i8* @id_ptr(i8* %m2)
      ret void
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "SparrowOracleTest");
  Function *modrefFn = getFunctionChecked(*M, "test_modref_and_indirect");
  Function *uafFn = getFunctionChecked(*M, "test_uaf_sparrow");
  Function *soundFn = getFunctionChecked(*M, "test_soundness_and_cs");

  auto findInst = [](Function &F, StringRef name) -> const Instruction * {
    for (const BasicBlock &BB : F)
      for (const Instruction &I : BB)
        if (I.getName() == name)
          return &I;
    return nullptr;
  };

  // 1. HeapRegionOracle checks under SparrowAA (0-CFA).
  {
    auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "sparrow");
    ASSERT_NE(aa, nullptr);
    EXPECT_EQ(aa->getConfig().impl, lotus::AAConfig::Implementation::SparrowAA);
    symabs_ai::HeapRegionOracle oracle(*M, aa.get());

    const CallBase *closedIndCall = nullptr;
    const CallBase *opaqueCall = nullptr;
    for (const Instruction &I : modrefFn->getEntryBlock()) {
      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        if (CB->isIndirectCall())
          closedIndCall = CB;
        else if (CB->getCalledFunction() &&
                 CB->getCalledFunction()->getName() == "call_opaque")
          opaqueCall = CB;
      }
    }
    ASSERT_NE(closedIndCall, nullptr);
    ASSERT_NE(opaqueCall, nullptr);

    auto rct = oracle.resolveCallTargets(*closedIndCall);
    EXPECT_TRUE(rct.isClosed);
    ASSERT_EQ(rct.targets.size(), 1u);
    EXPECT_EQ(rct.targets.front()->getName(), "write_g1");

    auto effClosed = oracle.resolveModRef(*closedIndCall);
    EXPECT_FALSE(effClosed.modifiesUnknownMemory);
    EXPECT_FALSE(effClosed.modifiedRegions.empty());

    auto effOpaque = oracle.resolveModRef(*opaqueCall);
    EXPECT_TRUE(effOpaque.modifiesUnknownMemory);

    // Mixed with unknown_ext and uncalled %uncalled_arg must yield Unknown,
    // while null-loaded must yield NullOnly.
    const Instruction *mixedPtr = findInst(*soundFn, "mixed_i32");
    const Instruction *phiArgPtr = findInst(*soundFn, "phi_arg");
    const Instruction *nullPtr = findInst(*soundFn, "nloaded");
    ASSERT_NE(mixedPtr, nullptr);
    ASSERT_NE(phiArgPtr, nullptr);
    ASSERT_NE(nullPtr, nullptr);

    EXPECT_EQ(oracle.resolveAccess(*soundFn, mixedPtr, mixedPtr, 4).kind,
              symabs_ai::AccessResolutionKind::Unknown);
    EXPECT_EQ(oracle.resolveAccess(*soundFn, phiArgPtr, phiArgPtr, 4).kind,
              symabs_ai::AccessResolutionKind::Unknown);
    EXPECT_EQ(oracle.resolveAccess(*soundFn, nullPtr, nullPtr, 4).kind,
              symabs_ai::AccessResolutionKind::NullOnly);

    const CallBase *badIndCall = nullptr;
    for (const Instruction &I : soundFn->getEntryBlock()) {
      if (const auto *CB = dyn_cast<CallBase>(&I); CB && CB->isIndirectCall()) {
        badIndCall = CB;
        break;
      }
    }
    ASSERT_NE(badIndCall, nullptr);
    EXPECT_FALSE(oracle.resolveCallTargets(*badIndCall).isClosed);
  }

  // 2. End-to-end Plasma Native + Plasma --symabs prove unrelated @g2 + %slot
  //    preserved across indirect write_g1() under sparrow.
  for (bool useSymAbs : {false, true}) {
    PlasmaPropertyOptions opt;
    opt.useSymAbs = useSymAbs;
    opt.abstractDomain = "Interval";
    opt.aliasAnalysis = "sparrow";
    PropertyCheckReport rep = analyzeFunctionProperties(
        *M, *modrefFn, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(rep.byProperty.at(PropertyKind::Assertion).safe, 1u) << useSymAbs;
    EXPECT_EQ(
        rep.byProperty.at(PropertyKind::Assertion).potentialViolations(), 0u)
        << useSymAbs;
  }

  // 3. Use-after-free detection works under --alias-analysis=sparrow (with
  //    memset zero-init proving pre-free load safe and post-free store UAF).
  {
    PlasmaPropertyOptions opt;
    opt.abstractDomain = "Interval";
    opt.aliasAnalysis = "sparrow";
    PropertyCheckReport uafRep = analyzeFunctionProperties(
        *M, *uafFn,
        {PropertyKind::UseAfterFree, PropertyKind::UninitializedRead}, opt);
    EXPECT_GE(
        uafRep.byProperty.at(PropertyKind::UseAfterFree).potentialViolations(),
        1u);
    EXPECT_EQ(uafRep.byProperty.at(PropertyKind::UninitializedRead)
                  .potentialViolations(),
              0u);
  }

  // 4. sparrow-1cfa separates returns of @id_ptr(%m1) and @id_ptr(%m2).
  {
    auto aa1 = symabs_ai::createVerificationAliasAnalysis(*M, "sparrow-1cfa");
    ASSERT_NE(aa1, nullptr);
    EXPECT_EQ(aa1->getConfig().kLimit, 1u);
    symabs_ai::HeapRegionOracle oracle1(*M, aa1.get());
    const Instruction *m1 = findInst(*soundFn, "m1");
    const Instruction *m2 = findInst(*soundFn, "m2");
    const Instruction *r1 = findInst(*soundFn, "r1");
    const Instruction *r2 = findInst(*soundFn, "r2");
    ASSERT_NE(m1, nullptr);
    ASSERT_NE(m2, nullptr);
    ASSERT_NE(r1, nullptr);
    ASSERT_NE(r2, nullptr);
    auto ra1 = oracle1.resolveAccess(*soundFn, r1, r1, 1);
    auto ra2 = oracle1.resolveAccess(*soundFn, r2, r2, 1);
    ASSERT_EQ(ra1.kind, symabs_ai::AccessResolutionKind::ExactTargets);
    ASSERT_EQ(ra2.kind, symabs_ai::AccessResolutionKind::ExactTargets);
    ASSERT_EQ(ra1.targets.size(), 1u);
    ASSERT_EQ(ra2.targets.size(), 1u);
    EXPECT_NE(ra1.targets.front().regionId, ra2.targets.front().regionId);
  }
}

TEST(PlasmaPropertyChecker,
     DemandDrivenContextDiagnosisSeparatesSafeAndSuspectCallers) {
  const char *ir = R"IR(
    define i32 @div_helper(i32 %d) {
    entry:
      %q = sdiv i32 100, %d
      ret i32 %q
    }

    define i32 @leaf_nonnull_div(i32 %x, i32 %y) {
    entry:
      %d = sub i32 %x, %y
      %q = sdiv i32 100, %d
      ret i32 %q
    }

    define i32 @relay_div(i32 %x, i32 %y) {
    entry:
      %r = call i32 @leaf_nonnull_div(i32 %x, i32 %y)
      ret i32 %r
    }

    define i32 @main(i32 %u) {
    entry:
      ; Mixed contexts for div_helper: #1 is Safe (2), #2 is suspect Warning/Error (0 or %u).
      %a = call i32 @div_helper(i32 2)
      %b = call i32 @div_helper(i32 %u)
      ; Merge-induced false positive for leaf_nonnull_div via 2-hop relay_div:
      ; (1, 10) -> d=-9, (10, 1) -> d=+9; merged [1,10]-[1,10] = [-9, 9] (Warning),
      ; yet each 2-hop calling context individually proves d != 0 (Safe)!
      %c = call i32 @relay_div(i32 1, i32 10)
      %d = call i32 @relay_div(i32 10, i32 1)
      %s1 = add i32 %a, %b
      %s2 = add i32 %c, %d
      %s = add i32 %s1, %s2
      ret i32 %s
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "ContextDiagnosis");
  Function *mainFn = getFunctionChecked(*M, "main");
  Function *divHelperFn = getFunctionChecked(*M, "div_helper");
  Function *leafFn = getFunctionChecked(*M, "leaf_nonnull_div");

  for (PlasmaEngineKind eng : {PlasmaEngineKind::Wto, PlasmaEngineKind::Regex}) {
    // Default (enableContextDiagnosis = false): no contextVerdicts attached.
    PlasmaPropertyOptions offOpt;
    offOpt.interprocedural = true;
    offOpt.engine = eng;
    offOpt.abstractDomain = "Interval";
    offOpt.enableContextDiagnosis = false;
    PropertyCheckReport offRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::DivisionByZero},
        offOpt);
    EXPECT_EQ(offRep.byProperty.at(PropertyKind::DivisionByZero).warning, 2u);
    for (const auto &f : offRep.findings) {
      EXPECT_TRUE(f.contextVerdicts.empty());
    }

    // Enabled (enableContextDiagnosis = true): counts stay identical, and
    // each warning finding carries per-caller verdicts and call stacks.
    PlasmaPropertyOptions onOpt = offOpt;
    onOpt.enableContextDiagnosis = true;
    PropertyCheckReport onRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, {PropertyKind::DivisionByZero},
        onOpt);
    EXPECT_EQ(onRep.byProperty.at(PropertyKind::DivisionByZero).warning, 2u);

    const PropertyCheckFinding *divFinding = nullptr;
    const PropertyCheckFinding *leafFinding = nullptr;
    for (const auto &f : onRep.findings) {
      if (f.kind != PropertyKind::DivisionByZero)
        continue;
      if (f.function == divHelperFn)
        divFinding = &f;
      if (f.function == leafFn)
        leafFinding = &f;
    }
    ASSERT_NE(divFinding, nullptr);
    ASSERT_NE(leafFinding, nullptr);

    ASSERT_EQ(divFinding->contextVerdicts.size(), 2u);
    EXPECT_EQ(divFinding->contextVerdicts[0].verdict, PropertyVerdict::Safe);
    EXPECT_NE(divFinding->contextVerdicts[1].verdict, PropertyVerdict::Safe);
    ASSERT_EQ(divFinding->contextVerdicts[0].callStack.size(), 1u);
    ASSERT_EQ(divFinding->contextVerdicts[1].callStack.size(), 1u);
    EXPECT_NE(divFinding->contextVerdicts[0].callStack[0],
              divFinding->contextVerdicts[1].callStack[0]);

    ASSERT_EQ(leafFinding->contextVerdicts.size(), 2u);
    EXPECT_EQ(leafFinding->contextVerdicts[0].verdict, PropertyVerdict::Safe);
    EXPECT_EQ(leafFinding->contextVerdicts[1].verdict, PropertyVerdict::Safe);
    ASSERT_EQ(leafFinding->contextVerdicts[0].callStack.size(), 2u);
    ASSERT_EQ(leafFinding->contextVerdicts[1].callStack.size(), 2u);
  }
}

} // namespace
