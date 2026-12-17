#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "gtest/gtest.h"

#include <llvm/IR/Module.h>

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {

static PropertyCheckReport check(Module &m, StringRef name,
                                 bool interprocedural = false) {
  auto *f = getFunctionChecked(m, name.str());
  PlasmaPropertyOptions options;
  options.abstractDomain = "Interval";
  if (interprocedural)
    return analyzeInterproceduralProperties(
        m, {f}, {PropertyKind::BufferOverflow}, options);
  return analyzeFunctionProperties(m, *f, {PropertyKind::BufferOverflow},
                                   options);
}

TEST(PlasmaReferenceBounds, ScaledIndexUsesDominatingGuardOnCorrectEdge) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"IR(
    declare noalias i8* @malloc(i64)
    define i32 @guarded(i32 %count, i32 %index) {
      %n = zext i32 %count to i64
      %i = zext i32 %index to i64
      %size = shl i64 %n, 2
      %raw = call i8* @malloc(i64 %size)
      %p = bitcast i8* %raw to i32*
      %past = icmp uge i32 %index, %count
      br i1 %past, label %bad, label %ok
    ok:
      %q = getelementptr i32, i32* %p, i64 %i
      %in = load i32, i32* %q
      ret i32 %in
    bad:
      %r = getelementptr i32, i32* %p, i64 %i
      %out = load i32, i32* %r
      ret i32 %out
    }
  )IR",
                              "ScaledGhosts");
  auto rep = check(*m, "guarded");
  ASSERT_EQ(rep.findings.size(), 2u);
  for (const auto &finding : rep.findings) {
    if (finding.instruction->getName() == "in") {
      EXPECT_EQ(finding.verdict, PropertyVerdict::Safe);
    } else {
      EXPECT_NE(finding.verdict, PropertyVerdict::Safe);
    }
  }
}

TEST(PlasmaReferenceBounds, DynamicAccessLengthAndPairedPointerSelections) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"IR(
    declare void @llvm.memset.p0i8.i64(i8*, i8, i64, i1 immarg)
    define void @merged(i1 %which, i32 %count) {
      %n = zext i32 %count to i64
      %large = add i64 %n, 8
      %p = alloca i8, i64 %n
      %q = alloca i8, i64 %large
      %target = select i1 %which, i8* %p, i8* %q
      %len = select i1 %which, i64 %n, i64 %large
      %wrong = select i1 %which, i64 %large, i64 %n
      call void @llvm.memset.p0i8.i64(i8* %target, i8 0, i64 %len, i1 false)
      call void @llvm.memset.p0i8.i64(i8* %target, i8 0, i64 %wrong, i1 false)
      ret void
    }
  )IR",
                              "SelectedSize");
  auto rep = check(*m, "merged");
  ASSERT_EQ(rep.findings.size(), 2u);
  EXPECT_EQ(rep.findings[0].verdict, PropertyVerdict::Safe);
  EXPECT_NE(rep.findings[1].verdict, PropertyVerdict::Safe);
}

TEST(PlasmaReferenceBounds, DoNotLinearizeWrappingAllocationArithmetic) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"IR(
    define i8 @wrap(i32 %n) {
      %wrapped = add i32 %n, 1
      %size = zext i32 %wrapped to i64
      %index = zext i32 %n to i64
      %p = alloca i8, i64 %size
      %end = getelementptr i8, i8* %p, i64 %index
      %v = load i8, i8* %end
      ret i8 %v
    }
  )IR",
                              "WrappingSize");
  EXPECT_EQ(check(*m, "wrap").totals.potentialViolations(), 1u);
}

TEST(PlasmaReferenceBounds, AllocationAttributeAndNarrowPointerIndex) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"IR(
    target datalayout = "e-p:64:64:64:32"
    declare noalias i8* @pool(i64, i64) allocsize(0,1)
    define i8 @sized(i16 %count, i16 %idx) {
      %n = zext i16 %count to i64
      %i = zext i16 %idx to i64
      %p = call i8* @pool(i64 %n, i64 2)
      %ok = icmp ult i16 %idx, %count
      br i1 %ok, label %read, label %exit
    read:
      %j = shl i64 %i, 1
      %q = getelementptr i8, i8* %p, i64 %j
      %v = load i8, i8* %q
      ret i8 %v
    exit:
      ret i8 0
    }
    define i8 @truncated() {
      %p = alloca i8, i64 8
      %q = getelementptr i8, i8* %p, i64 4294967295
      %v = load i8, i8* %q
      ret i8 %v
    }
  )IR",
                              "IndexWidth");
  EXPECT_EQ(check(*m, "sized").totals.safe, 1u);
  EXPECT_EQ(check(*m, "truncated").totals.potentialViolations(), 1u);
}

TEST(PlasmaReferenceBounds, PhiAndAllActualsRetainTheirMatchingLengths) {
  LLVMContext ctx;
  auto m = parseModuleChecked(ctx, R"IR(
    declare void @llvm.memset.p0i8.i64(i8*, i8, i64, i1 immarg)
    define internal void @fill(i8* %dst, i64 %len) {
      call void @llvm.memset.p0i8.i64(i8* %dst, i8 0, i64 %len, i1 false)
      ret void
    }
    define internal void @overfill(i8* %dst, i64 %len) {
      call void @llvm.memset.p0i8.i64(i8* %dst, i8 0, i64 %len, i1 false)
      ret void
    }
    define i32 @main(i1 %which, i32 %count) {
    entry:
      %n = zext i32 %count to i64
      %m = add i64 %n, 1
      %p = alloca i8, i64 %n
      %q = alloca i8, i64 %m
      br i1 %which, label %left, label %join
    left:
      br label %join
    join:
      %dst = phi i8* [ %p, %entry ], [ %q, %left ]
      %len = phi i64 [ %n, %entry ], [ %m, %left ]
      call void @fill(i8* %dst, i64 %len)
      call void @fill(i8* %p, i64 %n)
      call void @overfill(i8* %dst, i64 %len)
      call void @overfill(i8* %p, i64 %m)
      ret i32 0
    }
  )IR",
                              "FormalGhosts");
  auto rep = check(*m, "main", true);
  ASSERT_EQ(rep.findings.size(), 2u);
  for (const auto &finding : rep.findings) {
    if (finding.function->getName() == "fill")
      EXPECT_EQ(finding.verdict, PropertyVerdict::Safe);
    else
      EXPECT_NE(finding.verdict, PropertyVerdict::Safe);
  }
  EXPECT_EQ(check(*m, "fill", true).totals.potentialViolations(), 1u);
}

} // namespace
