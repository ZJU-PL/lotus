#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Memory/SingletonScalars.h"
#include "Verification/Plasma/PropertyChecker.h"

#include "TestUtils/LLVMHelpers.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {

TEST(PlasmaSingletonScalars, MutableBooleanInitializerIsOne) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    @enabled = internal global i1 true
    declare void @__VERIFIER_assert(i1)
    define i32 @main() {
      %flag = load i1, i1* @enabled
      %one = icmp eq i1 %flag, true
      call void @__VERIFIER_assert(i1 %one)
      store i1 false, i1* @enabled
      %cleared = load i1, i1* @enabled
      %zero = icmp eq i1 %cleared, false
      call void @__VERIFIER_assert(i1 %zero)
      ret i32 0
    }
  )", "BooleanInit");
  for (const char *domain : {"Interval", "Zone", "PackedOctagon",
                             "ExplicitValue", "Congruence"}) {
    SCOPED_TRACE(domain);
    PlasmaPropertyOptions opt;
    opt.abstractDomain = domain;
    auto report = analyzeInterproceduralProperties(
        *module, {module->getFunction("main")}, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(report.totals.safe, 2u);
  }
}

TEST(PlasmaSingletonScalars, GuardRefinesAnAliasedGlobalAndBoolean) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    @g = internal global i32 0
    @b = internal global i1 false
    declare void @__VERIFIER_assert(i1)
    define i32 @main(i32 %x, i1 %condition) {
    entry:
      store i32 %x, i32* @g
      store i1 %condition, i1* @b
      %first = load i32, i32* @g
      %guard = icmp eq i32 %first, 7
      br i1 %guard, label %yes, label %exit
    yes:
      %alias = getelementptr i32, i32* @g, i64 0
      %again = load i32, i32* %alias
      %good = icmp eq i32 %again, 7
      call void @__VERIFIER_assert(i1 %good)
      br i1 %condition, label %flag, label %exit
    flag:
      %bit = load i1, i1* @b
      call void @__VERIFIER_assert(i1 %bit)
      br label %exit
    exit:
      ret i32 0
    }
  )", "GuardedScalar");
  auto *main = module->getFunction("main");
  for (const char *aaName : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(aaName);
    auto aa = symabs_ai::createVerificationAliasAnalysis(*module, aaName);
    ASSERT_TRUE(aa);
    HeapRegionOracle oracle(*module, aa.get());
    const auto *view = oracle.singletonScalars();
    ASSERT_NE(view, nullptr);
    auto source = [&](StringRef name) {
      return view->forwardedValue(*cast<LoadInst>(findInst(main, name)));
    };
    EXPECT_EQ(source("first"), main->getArg(0));
    EXPECT_EQ(source("again"), findInst(main, "first"));
    EXPECT_EQ(source("bit"), main->getArg(1));
    PlasmaPropertyOptions opt;
    opt.precomputedAliasAnalysis = aa;
    opt.aliasAnalysis = aaName;
    opt.abstractDomain = "Interval";
    auto report = analyzeInterproceduralProperties(
        *module, {main}, {PropertyKind::Assertion}, opt);
    EXPECT_EQ(report.totals.safe, 2u);
  }
}

TEST(PlasmaSingletonScalars, PhiMatchingAndWriteBarriers) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    @g = internal global i32 0
    declare void @barrier()
    define i32 @main(i1 %c, i32 %a, i32 %b) {
    entry:
      store i32 %a, i32* @g
      br i1 %c, label %left, label %right
    left:
      br label %join
    right:
      store i32 %b, i32* @g
      br label %join
    join:
      %wrong = phi i32 [ %b, %left ], [ %a, %right ]
      %matched = phi i32 [ %a, %left ], [ %b, %right ]
      %joined = load i32, i32* @g
      store volatile i32 1, i32* @g
      %after_volatile = load i32, i32* @g
      store i32 %a, i32* @g
      br i1 %c, label %call, label %check
    call:
      call void @barrier()
      br label %check
    check:
      %after_call = load i32, i32* @g
      %v = atomicrmw add i32* @g, i32 1 monotonic
      %after_atomic = load i32, i32* @g
      ret i32 %after_atomic
    }
  )", "ScalarNames");
  auto *main = module->getFunction("main");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*module, "seadsa-ci");
  ASSERT_TRUE(aa);
  HeapRegionOracle oracle(*module, aa.get());
  const auto *view = oracle.singletonScalars();
  ASSERT_NE(view, nullptr);
  auto source = [&](StringRef name) {
    return view->forwardedValue(*cast<LoadInst>(findInst(main, name)));
  };
  EXPECT_EQ(source("joined"), findInst(main, "matched"));
  EXPECT_EQ(source("after_volatile"), nullptr);
  EXPECT_EQ(source("after_call"), nullptr);
  EXPECT_EQ(source("after_atomic"), nullptr);
}

TEST(PlasmaSingletonScalars, AWriteOnOneLatchKillsOnlyItsScalar) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"(
    @x = internal global i32 0
    @y = internal global i32 0
    define i32 @main(i32 %a, i1 %choose, i1 %repeat) {
    entry:
      store i32 %a, i32* @x
      store i32 %a, i32* @y
      br label %loop
    loop:
      %stable = load i32, i32* @x
      %changing = load i32, i32* @y
      br i1 %choose, label %write, label %other
    write:
      store i32 0, i32* @y
      br label %loop
    other:
      br i1 %repeat, label %loop, label %exit
    exit:
      ret i32 %changing
    }
  )", "ScalarLoops");
  auto *main = module->getFunction("main");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*module, "seadsa-ci");
  ASSERT_TRUE(aa);
  HeapRegionOracle oracle(*module, aa.get());
  const auto *view = oracle.singletonScalars();
  ASSERT_NE(view, nullptr);
  auto source = [&](StringRef name) {
    return view->forwardedValue(*cast<LoadInst>(findInst(main, name)));
  };
  EXPECT_EQ(source("stable"), main->getArg(0));
  EXPECT_EQ(source("changing"), nullptr);
}

} // namespace
