//===-- PlasmaRegionLifetimeTest.cpp ---------------------------------------===//
#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Memory/SeaDsaRegions.h"
#include "Verification/Plasma/PropertyChecker.h"

#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {

TEST(PlasmaRegionLifetime, NullDereferenceIsNotAUseAfterFree) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    define i8 @f() {
      %v = load i8, i8* null
      ret i8 %v
    }
  )IR", "LifetimeNull");
  auto report = analyzeFunctionProperties(
      *M, *M->getFunction("f"),
      {PropertyKind::UseAfterFree, PropertyKind::NullDereference}, {});
  EXPECT_EQ(report.byProperty.at(PropertyKind::NullDereference).error, 1u);
  EXPECT_EQ(report.byProperty.at(PropertyKind::UseAfterFree).safe, 1u);
}

TEST(PlasmaRegionLifetime, FieldThroughPhiAndPointerCopyDiesWithBase) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    declare noalias nonnull i8* @malloc(i64)
    declare void @free(i8*)
    declare void @llvm.memmove.p0i8.p0i8.i64(i8*, i8*, i64, i1 immarg)
    define void @f(i1 %cond) {
    entry:
      %a = alloca i8*
      %b = alloca i8*
      %p = call i8* @malloc(i64 32)
      %left = getelementptr inbounds i8, i8* %p, i64 1
      %right = getelementptr inbounds i8, i8* %p, i64 17
      br i1 %cond, label %other, label %join
    other:
      br label %join
    join:
      %field = phi i8* [ %left, %entry ], [ %right, %other ]
      store i8* %field, i8** %a
      %src = bitcast i8** %a to i8*
      %dst = bitcast i8** %b to i8*
      call void @llvm.memmove.p0i8.p0i8.i64(i8* %dst, i8* %src, i64 8, i1 false)
      %copied = load i8*, i8** %b
      %before = load i8, i8* %copied
      call void @free(i8* %p)
      %after = load i8, i8* %copied
      ret void
    }
  )IR", "LifetimeFieldCopy");
  auto *f = getFunctionChecked(*M, "f");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa-ci");
  HeapRegionOracle oracle(*M, aa.get());
  LifetimeDomain dom(nullptr, aa.get(), &oracle);
  auto *entry = &f->getEntryBlock();
  auto *other = entry->getNextNode();
  auto *join = other->getNextNode();
  auto lhs = dom.post(Transition::makeEdge(1, entry, join), dom.top());
  auto rhs = dom.post(Transition::makeEdge(2, entry, other), dom.top());
  rhs = dom.post(Transition::makeEdge(3, other, join), rhs);
  auto state = dom.join(lhs, rhs);
  const auto *copy = &*std::next(join->begin(), 5);
  ASSERT_EQ(copy->getName(), "copied");
  const auto *release = copy->getNextNode()->getNextNode();
  auto before = dom.applyBlockTransfer(join, state, nullptr, release);
  EXPECT_TRUE(LifetimeDomain::queryPointerLifetime(before, copy, &oracle)
                  .isDefinitelyAllocated());
  auto after = dom.applyBlockTransfer(join, before, release);
  EXPECT_TRUE(LifetimeDomain::queryPointerLifetime(after, copy, &oracle)
                  .isDefinitelyDeallocated());
}

TEST(PlasmaRegionLifetime, MayFreeAndOpaqueCallNeverProveAliasesLive) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    declare noalias nonnull i8* @malloc(i64)
    declare void @free(i8*)
    declare void @unknown(i8*)
    define void @f(i1 %c) {
      %p = call i8* @malloc(i64 8)
      %q = call i8* @malloc(i64 8)
      %r = select i1 %c, i8* %p, i8* %q
      call void @free(i8* %r)
      %a = load i8, i8* %p
      %b = load i8, i8* %q
      %s = call i8* @malloc(i64 8)
      call void @unknown(i8* %s)
      %z = load i8, i8* %s
      ret void
    }
  )IR", "LifetimeMayFree");
  auto *f = getFunctionChecked(*M, "f");
  auto report = analyzeFunctionProperties(*M, *f, {PropertyKind::UseAfterFree},
                                          PlasmaPropertyOptions{});
  EXPECT_EQ(report.totals.safe, 0u);
  EXPECT_EQ(report.totals.potentialViolations(), 3u);
}

TEST(PlasmaRegionLifetime, RepeatedCallsDoNotResurrectEarlierGeneration) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    declare noalias nonnull i8* @malloc(i64)
    declare void @free(i8*)
    define internal i8* @make() {
      %p = call i8* @malloc(i64 8)
      ret i8* %p
    }
    define i32 @main() {
      %old = call i8* @make()
      call void @free(i8* %old)
      %fresh = call i8* @make()
      %ok = load i8, i8* %fresh
      %bad = load i8, i8* %old
      ret i32 0
    }
  )IR", "LifetimeRepeatedCalls");
  auto *main = getFunctionChecked(*M, "main");
  for (const char *backend : {"seadsa-ci", "seadsa"}) {
    SCOPED_TRACE(backend);
    PlasmaPropertyOptions opts;
    opts.aliasAnalysis = backend;
    auto report = analyzeInterproceduralProperties(
        *M, {main}, {PropertyKind::UseAfterFree}, opts);
    ASSERT_EQ(report.findings.size(), 2u);
    for (const auto &finding : report.findings) {
      if (finding.instruction->getName() == "ok")
        EXPECT_EQ(finding.verdict, PropertyVerdict::Safe);
      else
        EXPECT_TRUE(finding.verdict == PropertyVerdict::Error ||
                    finding.verdict == PropertyVerdict::Warning);
    }
  }
}

TEST(PlasmaRegionLifetime, CalleeCanReleaseUnmodifiedPointer) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    declare noalias nonnull i8* @malloc(i64)
    declare void @free(i8*)
    define internal void @drop(i8* %p) {
      call void @free(i8* %p)
      ret void
    }
    define i32 @main() {
      %p = call i8* @malloc(i64 8)
      %field = getelementptr inbounds i8, i8* %p, i64 1
      call void @drop(i8* %p)
      %v = load i8, i8* %field
      ret i32 0
    }
  )IR", "LifetimeCalleeFree");
  auto *main = getFunctionChecked(*M, "main");
  for (const char *backend : {"seadsa-ci", "seadsa"}) {
    PlasmaPropertyOptions opts;
    opts.aliasAnalysis = backend;
    auto report = analyzeInterproceduralProperties(
        *M, {main}, {PropertyKind::UseAfterFree}, opts);
    EXPECT_EQ(report.totals.potentialViolations(), 1u) << backend;
  }
}

TEST(PlasmaRegionLifetime, ContextSensitivePeersLoseLivenessWeakly) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    declare noalias nonnull i8* @malloc(i64)
    declare void @free(i8*)
    define internal i8* @make() {
      %p = call i8* @malloc(i64 8)
      store i8 1, i8* %p
      ret i8* %p
    }
    define i32 @main() {
      %x = call i8* @make()
      %v = load i8, i8* %x
      call void @free(i8* %x)
      ret i32 0
    }
  )IR", "LifetimeWeakPeer");
  auto *main = M->getFunction("main");
  auto *make = M->getFunction("make");
  auto aa = symabs_ai::createVerificationAliasAnalysis(*M, "seadsa");
  ASSERT_TRUE(aa);
  HeapRegionOracle oracle(*M, aa.get());
  auto *regions = oracle.seaDsaRegions();
  ASSERT_TRUE(regions);
  auto *p = findInst(make, "p");
  auto *x = findInst(main, "x");
  auto *a = regions->field(*make, *p);
  auto *b = regions->field(*main, *x);
  ASSERT_TRUE(a && b);
  auto formal = a->key.regionId;
  auto actual = b->key.regionId;
  ASSERT_NE(formal, actual);
  ASSERT_TRUE(llvm::is_contained(regions->equivalentRegions(actual), formal));
  LifetimeDomain dom(nullptr, aa.get(), &oracle);
  auto state = dom.top();
  state.setRegionLifetime(formal, LifetimeValue::allocated());
  state.setRegionLifetime(actual, LifetimeValue::allocated());
  state.setPointer(x, PointerAbstractValue::singleton(
                          actual, Interval::point(0), Interval::point(8),
                          /*nullable=*/false));
  auto *release = main->getEntryBlock().getTerminator()->getPrevNode();
  auto after = dom.applyBlockTransfer(&main->getEntryBlock(), state, release);
  EXPECT_TRUE(after.getRegionLifetime(formal).isTop());
  EXPECT_TRUE(after.getRegionLifetime(actual).mayBeDeallocated());
}

} // namespace
