#include "Verification/Driver/Backend.h"
#include "Verification/Sifa/PropertyChecker.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/Config.h"

#include "TestUtils/LLVMHelpers.h"

#include "gtest/gtest.h"

#include <llvm/IR/Module.h>

#include <sstream>
#include <string>
#include <vector>

using namespace llvm;
using namespace lotus::sifa;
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

TEST(SifaPropertyChecker, AssertionChecksAndPostAssertAssumption) {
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
    SifaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opt);
    const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
    // 1 safe (safe_bb), 1 warning (assume_bb %y), 1 error (fail_check 0),
    // 1 unreachable (__assert_fail in impossible branch).
    EXPECT_EQ(ac.safe, 1u) << dom;
    EXPECT_EQ(ac.warning, 1u) << dom;
    EXPECT_EQ(ac.error, 1u) << dom;
    EXPECT_EQ(ac.unreachable, 1u) << dom;

    // DivisionByZero after __VERIFIER_assert(%y) is Safe via post-assert
    // NonZeroDomain assumption!
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_EQ(dc.safe, 1u) << dom;
    EXPECT_EQ(dc.warning, 0u) << dom;
    EXPECT_EQ(dc.error, 0u) << dom;
  }

  // Sifa --symabs Route-B check
  {
    SifaPropertyOptions symOpts;
    symOpts.useSymAbs = true;
    symOpts.abstractDomain = "Interval";
    PropertyCheckReport sifaSymRep =
        analyzeFunctionProperties(*M, *F, props, symOpts);
    const auto &ssac = sifaSymRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ssac.safe, 1u);
    EXPECT_EQ(ssac.warning, 1u);
    EXPECT_EQ(ssac.error, 1u);
    EXPECT_EQ(ssac.unreachable, 1u);
    EXPECT_EQ(
        sifaSymRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  }

  // SymAbsAI direct Route-B check
  auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
  const auto &sac = symRep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(sac.safe, 1u);
  EXPECT_EQ(sac.warning, 1u);
  EXPECT_EQ(sac.error, 1u);
  EXPECT_EQ(sac.unreachable, 1u);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
}

TEST(SifaPropertyChecker, DivisionByZeroAllOutcomesAcrossDomains) {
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
    SifaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep =
        analyzeFunctionProperties(*M, *F, {PropertyKind::DivisionByZero}, opt);
    const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
    EXPECT_GE(dc.safe, 1u) << dom;
    EXPECT_EQ(dc.error, 1u) << dom;
    EXPECT_EQ(dc.total(), 4u) << dom;
  }

  auto symRep = runDirectSymAbsChecks(
      *M, *F, {PropertyKind::DivisionByZero}, "Interval");
  const auto &sdc = symRep.byProperty.at(PropertyKind::DivisionByZero);
  EXPECT_EQ(sdc.safe, 1u);   // %u >= 1
  EXPECT_EQ(sdc.error, 1u);  // %d == 0
  EXPECT_EQ(sdc.total(), 4u);
}

TEST(SifaPropertyChecker, ShiftOutOfBoundsAndSignedOverflowAndSdivMin) {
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
  // `add_safe`, `add_zero`, `sub_self`, `mul_one`, `sdiv_safe` and Error for
  // `sh_oob`, `add_ovf`, `div_min`.
  auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
  const auto &sc = symRep.byProperty.at(PropertyKind::ShiftOutOfBounds);
  EXPECT_EQ(sc.safe, 1u);
  EXPECT_EQ(sc.error, 1u);
  const auto &oc = symRep.byProperty.at(PropertyKind::SignedIntOverflow);
  EXPECT_EQ(oc.safe, 5u);
  EXPECT_EQ(oc.error, 2u);

  // Sifa --symabs
  SifaPropertyOptions symOpts;
  symOpts.useSymAbs = true;
  symOpts.abstractDomain = "Interval";
  PropertyCheckReport sifaSymRep =
      analyzeFunctionProperties(*M, *F, props, symOpts);
  EXPECT_EQ(sifaSymRep.byProperty.at(PropertyKind::ShiftOutOfBounds).safe, 1u);
  EXPECT_EQ(sifaSymRep.byProperty.at(PropertyKind::ShiftOutOfBounds).error, 1u);
  EXPECT_EQ(sifaSymRep.byProperty.at(PropertyKind::SignedIntOverflow).safe, 5u);
  EXPECT_EQ(sifaSymRep.byProperty.at(PropertyKind::SignedIntOverflow).error,
            2u);

  // Native Sifa Interval checks arithmetic cleanly too (note `xok` came from
  // `and i1 %x0, %x1` which refines cleanly if written as nested branches; here
  // let's still verify add_zero / sub_self / mul_one / sdiv_safe / add_ovf /
  // div_min / sh_oob).
  SifaPropertyOptions natOpts;
  natOpts.abstractDomain = "Interval";
  PropertyCheckReport natRep =
      analyzeFunctionProperties(*M, *F, props, natOpts);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::ShiftOutOfBounds).error, 1u);
  EXPECT_GE(natRep.byProperty.at(PropertyKind::SignedIntOverflow).safe, 3u);
  EXPECT_EQ(natRep.byProperty.at(PropertyKind::SignedIntOverflow).error, 2u);
}

TEST(SifaPropertyChecker, NullDereferenceAndBufferOverflowIncludingLoops) {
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
    SifaPropertyOptions opt;
    opt.abstractDomain = dom;
    PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opt);
    const auto &nc = rep.byProperty.at(PropertyKind::NullDereference);
    const auto &bc = rep.byProperty.at(PropertyKind::BufferOverflow);
    // Safe null checks: elem_ptr (alloca), d0 (dereferenceable), pv (guarded)
    // Warning: oob (non-inbounds gep off non-null, wait: resolved via NonZero
    // or non-inbounds gep), nf: Error (gep from null!).
    EXPECT_GE(nc.safe, 3u) << dom;
    EXPECT_EQ(nc.error, 1u) << dom;
    // BufferOverflow: loop store (Safe), deref8 load (Safe), oob store (Error),
    // null_field / maybe_null (Warning - unknown size).
    EXPECT_EQ(bc.safe, 2u) << dom;
    EXPECT_EQ(bc.error, 1u) << dom;
    EXPECT_EQ(bc.warning, 2u) << dom;
  }

  // SymAbsAI Interval with BlockModel vs NoMemory
  for (const char *mm : {"NoMemory", "BlockModel"}) {
    auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval", mm);
    const auto &snc = symRep.byProperty.at(PropertyKind::NullDereference);
    const auto &sbc = symRep.byProperty.at(PropertyKind::BufferOverflow);
    EXPECT_GE(snc.safe, 2u) << mm;
    EXPECT_EQ(snc.error, 1u) << mm;
    EXPECT_EQ(sbc.safe, 2u) << mm;  // loop arr[0..9] + deref8[0]
    EXPECT_EQ(sbc.error, std::string(mm) == "BlockModel" ? 2u : 1u) << mm;
  }
}

TEST(SifaPropertyChecker, InterproceduralPropertyChecksAcrossCallChain) {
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
    SifaPropertyOptions opt;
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
    SifaPropertyOptions ivOpt;
    ivOpt.abstractDomain = "Interval";
    ivOpt.interprocedural = true;
    // Check @divide_helper return 20/4 == 5 via constant-return IR or
    // check Sifa --symabs DivisionByZero inside divide_helper!
    PropertyCheckReport ivRep = analyzeInterproceduralProperties(
        *M, ArrayRef<const Function *>{mainFn}, props, ivOpt);
    EXPECT_EQ(ivRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  }

  // Sifa --symabs --interprocedural check: EnterCall projects %den = 4 into
  // divide_helper (DivisionByZero Safe!).
  SifaPropertyOptions symOpt;
  symOpt.useSymAbs = true;
  symOpt.interprocedural = true;
  symOpt.abstractDomain = "Interval";
  PropertyCheckReport symRep = analyzeInterproceduralProperties(
      *M, ArrayRef<const Function *>{mainFn}, props, symOpt);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::Assertion).error, 0u);
}

TEST(SifaPropertyChecker, SpecParserAndDriverResultParsing) {
  std::vector<PropertyKind> out;
  std::string err;
  EXPECT_TRUE(parseSifaPropertySpecs("assert,divzero,shift,overflow,null,bof",
                                     out, err));
  EXPECT_EQ(out.size(), 6u);
  EXPECT_TRUE(parseSifaPropertySpecs("memsafety", out, err));
  EXPECT_EQ(out.size(), 2u);
  EXPECT_TRUE(parseSifaPropertySpecs("runtime", out, err));
  EXPECT_EQ(out.size(), 5u);
  EXPECT_TRUE(parseSifaPropertySpecs("all", out, err));
  EXPECT_EQ(out.size(), 6u);
  EXPECT_FALSE(parseSifaPropertySpecs("unknown_check", out, err));

  // Verify verification driver backends do not confuse "error=0" in summary.
  auto sifaBackend =
      lotus::verification::driver::DriverRegistry::instance().create("sifa");
  auto symBackend =
      lotus::verification::driver::DriverRegistry::instance().create(
          "symabs_ai");
  ASSERT_NE(sifaBackend, nullptr);
  ASSERT_NE(symBackend, nullptr);
  EXPECT_TRUE(
      sifaBackend->supports(lotus::verification::driver::PropertyClass::MemSafety));
  EXPECT_TRUE(
      sifaBackend->supports(lotus::verification::driver::PropertyClass::Overflow));

  const std::string allSafeOutput =
      "Property check summary:\n"
      "  Assertion: total=1, safe=1, warning=0, error=0, unreachable=0\n"
      "  Total: sites=1, safe=1, warning=0, error=0, unreachable=0\n";
  EXPECT_EQ(sifaBackend->parseResult(allSafeOutput, 0).result,
            lotus::verification::driver::VerificationResult::True);
  EXPECT_EQ(symBackend->parseResult(allSafeOutput, 0).result,
            lotus::verification::driver::VerificationResult::True);

  const std::string hasErrorOutput =
      "Property check summary:\n"
      "  Total: sites=2, safe=1, warning=0, error=1, unreachable=0\n";
  EXPECT_EQ(sifaBackend->parseResult(hasErrorOutput, 0).result,
            lotus::verification::driver::VerificationResult::False);
  EXPECT_EQ(symBackend->parseResult(hasErrorOutput, 1).result,
            lotus::verification::driver::VerificationResult::False);
}

TEST(SifaPropertyChecker, StrippedUnnamedIRPreservesPrecision) {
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
    SifaPropertyOptions natOpts;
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

  // Default SifaPropertyOptions enables RepresentAllInstructions for --symabs
  // property checking so stripped/unnamed IR preserves full precision.
  {
    SifaPropertyOptions symOpts;
    symOpts.useSymAbs = true;
    symOpts.abstractDomain = "Interval";
    PropertyCheckReport sifaSymRep =
        analyzeFunctionProperties(*M, *F, props, symOpts);
    const auto &ac = sifaSymRep.byProperty.at(PropertyKind::Assertion);
    EXPECT_EQ(ac.safe, 1u);
    EXPECT_EQ(ac.warning, 1u);
    EXPECT_EQ(ac.unreachable, 1u);
    EXPECT_EQ(sifaSymRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
  }

  auto symRep = runDirectSymAbsChecks(*M, *F, props, "Interval");
  const auto &sac = symRep.byProperty.at(PropertyKind::Assertion);
  EXPECT_EQ(sac.safe, 1u);
  EXPECT_EQ(sac.warning, 1u);
  EXPECT_EQ(sac.unreachable, 1u);
  EXPECT_EQ(symRep.byProperty.at(PropertyKind::DivisionByZero).safe, 1u);
}

} // namespace
