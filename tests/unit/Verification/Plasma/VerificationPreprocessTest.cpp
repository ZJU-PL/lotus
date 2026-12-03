#include "Verification/Transform/VerificationPreprocess.h"
#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "Alias/UnificationBased/seadsa/Graph.hh"
#include "Verification/Plasma/PropertyChecker.h"
#include "Verification/Transform/DevirtFunctions.h"

#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include "gtest/gtest.h"

#include <memory>
#include <string>

using namespace llvm;

namespace {

std::unique_ptr<Module> parseIR(LLVMContext &ctx, const char *ir) {
  SMDiagnostic err;
  std::unique_ptr<Module> M = parseAssemblyString(ir, err, ctx);
  if (!M) {
    err.print("VerificationPreprocessTest", errs());
  }
  return M;
}

TEST(VerificationPreprocessTest,
     StripOptNoneMem2RegLowerCtorsAndConstantExprs) {
  LLVMContext ctx;
  const char *ir = R"IR(
    @g = internal global i32 0, align 4
    @arr = internal constant [2 x i32] [i32 7, i32 11], align 4
    @llvm.global_ctors = appending global [1 x { i32, void ()*, i8* }] [
      { i32, void ()*, i8* } { i32 65535, void ()* @ctor_init, i8* null }
    ]

    declare void @__VERIFIER_assert(i32)

    define internal void @ctor_init() #0 {
    entry:
      store i32 41, i32* @g, align 4
      ret void
    }

    define i32 @main() #0 {
    entry:
      %slot = alloca i32, align 4
      %v = load i32, i32* getelementptr inbounds ([2 x i32], [2 x i32]* @arr, i64 0, i64 1), align 4
      %gv = load i32, i32* @g, align 4
      %sum = add i32 %v, %gv
      store i32 %sum, i32* %slot, align 4
      %loaded = load i32, i32* %slot, align 4
      %ok = icmp eq i32 %loaded, 52
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 0
    }

    attributes #0 = { noinline optnone uwtable }
  )IR";

  auto M = parseIR(ctx, ir);
  ASSERT_NE(M, nullptr);

  lotus::verification::transform::VerificationPreprocessOptions opts;
  opts.enable = true;
  EXPECT_TRUE(
      lotus::verification::transform::preprocessVerificationModule(*M, opts));
  std::string verifyErr;
  raw_string_ostream vos(verifyErr);
  EXPECT_FALSE(verifyModule(*M, &vos)) << verifyErr;

  EXPECT_EQ(M->getNamedGlobal("llvm.global_ctors"), nullptr);
  Function *mainFn = M->getFunction("main");
  ASSERT_NE(mainFn, nullptr);
  EXPECT_FALSE(mainFn->hasFnAttribute(Attribute::OptimizeNone));

  bool hasAlloca = false;
  bool hasCE = false;
  for (Instruction &I : instructions(*mainFn)) {
    if (isa<AllocaInst>(&I))
      hasAlloca = true;
    for (Value *op : I.operands()) {
      if (isa<ConstantExpr>(op))
        hasCE = true;
    }
  }
  EXPECT_FALSE(hasAlloca);
  EXPECT_FALSE(hasCE);

  lotus::plasma::PlasmaPropertyOptions propOpts;
  propOpts.abstractDomain = "Interval";
  propOpts.interprocedural = true;
  auto report = lotus::plasma::analyzeFunctionProperties(
      *M, *mainFn, {symabs_ai::PropertyKind::Assertion}, propOpts);
  EXPECT_EQ(report.totals.safe, 1u);
  EXPECT_EQ(report.totals.potentialViolations(), 0u);
}

TEST(VerificationPreprocessTest, LowerWithOverflowIntrinsicsCleanly) {
  LLVMContext ctx;
  const char *ir = R"IR(
    declare { i32, i1 } @llvm.sadd.with.overflow.i32(i32, i32)
    declare { i32, i1 } @llvm.uadd.with.overflow.i32(i32, i32)
    declare { i32, i1 } @llvm.ssub.with.overflow.i32(i32, i32)
    declare { i32, i1 } @llvm.usub.with.overflow.i32(i32, i32)
    declare { i32, i1 } @llvm.smul.with.overflow.i32(i32, i32)
    declare { i32, i1 } @llvm.umul.with.overflow.i32(i32, i32)
    declare void @__VERIFIER_assert(i32)

    define i32 @check_ovf(i32 %a, i32 %b) {
    entry:
      %sa = call { i32, i1 } @llvm.sadd.with.overflow.i32(i32 5, i32 7)
      %sa_v = extractvalue { i32, i1 } %sa, 0
      %sa_o = extractvalue { i32, i1 } %sa, 1
      %ua = call { i32, i1 } @llvm.uadd.with.overflow.i32(i32 %a, i32 %b)
      %ua_o = extractvalue { i32, i1 } %ua, 1
      %ss = call { i32, i1 } @llvm.ssub.with.overflow.i32(i32 %a, i32 %b)
      %ss_o = extractvalue { i32, i1 } %ss, 1
      %us = call { i32, i1 } @llvm.usub.with.overflow.i32(i32 %a, i32 %b)
      %us_o = extractvalue { i32, i1 } %us, 1
      %sm = call { i32, i1 } @llvm.smul.with.overflow.i32(i32 3, i32 4)
      %sm_v = extractvalue { i32, i1 } %sm, 0
      %sm_o = extractvalue { i32, i1 } %sm, 1
      %um = call { i32, i1 } @llvm.umul.with.overflow.i32(i32 %a, i32 %b)
      %um_o = extractvalue { i32, i1 } %um, 1
      %sum_ok = icmp eq i32 %sa_v, %sm_v
      %no_sa_ovf = xor i1 %sa_o, true
      %no_sm_ovf = xor i1 %sm_o, true
      %all = and i1 %sum_ok, %no_sa_ovf
      %all2 = and i1 %all, %no_sm_ovf
      %z = zext i1 %all2 to i32
      call void @__VERIFIER_assert(i32 %z)
      %any = or i1 %ua_o, %ss_o
      %any2 = or i1 %any, %us_o
      %any3 = or i1 %any2, %um_o
      %r = select i1 %any3, i32 1, i32 %sa_v
      ret i32 %r
    }
  )IR";

  auto M = parseIR(ctx, ir);
  ASSERT_NE(M, nullptr);

  lotus::verification::transform::VerificationPreprocessOptions opts;
  opts.enable = true;
  EXPECT_TRUE(
      lotus::verification::transform::preprocessVerificationModule(*M, opts));
  std::string verifyErr;
  raw_string_ostream vos(verifyErr);
  EXPECT_FALSE(verifyModule(*M, &vos)) << verifyErr;

  Function *F = M->getFunction("check_ovf");
  ASSERT_NE(F, nullptr);
  for (Instruction &I : instructions(*F)) {
    EXPECT_FALSE(isa<ExtractValueInst>(&I));
  }

  lotus::plasma::PlasmaPropertyOptions propOpts;
  propOpts.abstractDomain = "Interval";
  auto report = lotus::plasma::analyzeFunctionProperties(
      *M, *F,
      {symabs_ai::PropertyKind::Assertion,
       symabs_ai::PropertyKind::DivisionByZero},
      propOpts);
  EXPECT_EQ(report.byProperty[symabs_ai::PropertyKind::Assertion].safe, 1u);
  EXPECT_EQ(report.byProperty[symabs_ai::PropertyKind::DivisionByZero].warning +
                report.byProperty[symabs_ai::PropertyKind::DivisionByZero].error,
            0u);
}

TEST(VerificationPreprocessTest, DevirtualizesClosedIndirectCallsSafely) {
  LLVMContext ctx;
  const char *ir = R"IR(
    declare void @__VERIFIER_assert(i32)

    define internal i32 @inc1(i32 %x) {
      %r = add nsw i32 %x, 1
      ret i32 %r
    }

    define internal i32 @inc2(i32 %x) {
      %r = add nsw i32 %x, 2
      ret i32 %r
    }

    define i32 @dispatch(i1 %flag) {
    entry:
      %fp = select i1 %flag, i32 (i32)* @inc1, i32 (i32)* @inc2
      %res = call i32 %fp(i32 10)
      %ok1 = icmp sge i32 %res, 11
      %ok2 = icmp sle i32 %res, 12
      %ok = and i1 %ok1, %ok2
      %z = zext i1 %ok to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %res
    }
  )IR";

  auto M = parseIR(ctx, ir);
  ASSERT_NE(M, nullptr);

  lotus::verification::transform::VerificationPreprocessOptions opts;
  opts.enable = true;
  opts.devirtualize = true;
  EXPECT_TRUE(
      lotus::verification::transform::preprocessVerificationModule(*M, opts));
  std::string verifyErr;
  raw_string_ostream vos(verifyErr);
  EXPECT_FALSE(verifyModule(*M, &vos)) << verifyErr;

  Function *F = M->getFunction("dispatch");
  ASSERT_NE(F, nullptr);
  for (Instruction &I : instructions(*F)) {
    if (auto *CB = dyn_cast<CallBase>(&I)) {
      EXPECT_NE(CB->getCalledFunction(), nullptr)
          << "Unexpected indirect call remaining after closed SeaDsa devirt";
    }
  }

  lotus::plasma::PlasmaPropertyOptions propOpts;
  propOpts.abstractDomain = "Interval";
  propOpts.interprocedural = true;
  auto report = lotus::plasma::analyzeFunctionProperties(
      *M, *F, {symabs_ai::PropertyKind::Assertion}, propOpts);
  std::string fnIr;
  raw_string_ostream fnOs(fnIr);
  F->print(fnOs);
  std::string repStr;
  raw_string_ostream repOs(repStr);
  report.print(repOs, true);

  EXPECT_EQ(report.totals.safe, 1u) << fnIr << "\n" << repStr;
  EXPECT_EQ(report.totals.potentialViolations(), 0u) << fnIr << "\n" << repStr;
}

TEST(VerificationPreprocessTest, NullableIndirectCallKeepsNullCheckAfterDevirt) {
  LLVMContext ctx;
  const char *ir = R"IR(
    define internal i32 @inc1(i32 %x) {
      %r = add nsw i32 %x, 1
      ret i32 %r
    }

    define i32 @dispatch_nullable(i1 %flag) {
    entry:
      %fp = select i1 %flag, i32 (i32)* @inc1, i32 (i32)* null
      %res = call i32 %fp(i32 10)
      ret i32 %res
    }
  )IR";

  auto M = parseIR(ctx, ir);
  ASSERT_NE(M, nullptr);

  lotus::verification::transform::VerificationPreprocessOptions opts;
  opts.enable = true;
  opts.devirtualize = true;
  EXPECT_TRUE(
      lotus::verification::transform::preprocessVerificationModule(*M, opts));
  std::string verifyErr;
  raw_string_ostream vos(verifyErr);
  EXPECT_FALSE(verifyModule(*M, &vos)) << verifyErr;

  Function *F = M->getFunction("dispatch_nullable");
  ASSERT_NE(F, nullptr);
  bool sawDirectInc1 = false;
  bool sawNullGuardCall = false;
  for (Instruction &I : instructions(*F)) {
    if (auto *CB = dyn_cast<CallBase>(&I)) {
      if (CB->getCalledFunction() == M->getFunction("inc1"))
        sawDirectInc1 = true;
      else
        sawNullGuardCall = true;
    }
  }
  EXPECT_TRUE(sawDirectInc1);
  EXPECT_TRUE(sawNullGuardCall);

  lotus::plasma::PlasmaPropertyOptions propOpts;
  propOpts.abstractDomain = "Interval";
  propOpts.interprocedural = true;
  auto report = lotus::plasma::analyzeFunctionProperties(
      *M, *F, {symabs_ai::PropertyKind::NullDereference}, propOpts);
  EXPECT_GT(report.totals.potentialViolations(), 0u);
}

TEST(VerificationPreprocessTest,
     ExportsReusableSeaDsaAndPropagatesCellsAcrossDevirtualizedPointerCalls) {
  LLVMContext ctx;
  const char *ir = R"IR(
    @buf_a = internal global [4 x i32] zeroinitializer, align 4

    declare void @__VERIFIER_assert(i32)

    define internal i32* @pick_a() {
      %p = getelementptr inbounds [4 x i32], [4 x i32]* @buf_a, i64 0, i64 0
      ret i32* %p
    }

    define internal i32* @pick_b() {
      %p = getelementptr inbounds [4 x i32], [4 x i32]* @buf_a, i64 0, i64 1
      ret i32* %p
    }

    define i32 @helper_check(i32 %x) {
      %nz = icmp ne i32 %x, 0
      %z = zext i1 %nz to i32
      call void @__VERIFIER_assert(i32 %z)
      ret i32 %x
    }

    define i32 @main(i1 %flag) {
    entry:
      %fp = select i1 %flag, i32* ()* @pick_a, i32* ()* @pick_b
      %base = call i32* %fp()
      %elem = getelementptr inbounds i32, i32* %base, i64 1
      store i32 42, i32* %elem, align 4
      %v = load i32, i32* %elem, align 4
      %r = call i32 @helper_check(i32 %v)
      ret i32 %r
    }
  )IR";

  auto M = parseIR(ctx, ir);
  ASSERT_NE(M, nullptr);

  lotus::verification::transform::VerificationPreprocessOptions opts;
  opts.enable = true;
  opts.devirtualize = true;
  opts.aliasAnalysis = "seadsa-ci";
  std::shared_ptr<lotus::AliasAnalysisWrapper> reusableAA;
  EXPECT_TRUE(lotus::verification::transform::preprocessVerificationModule(
      *M, opts, nullptr, &reusableAA));
  std::string verifyErr;
  raw_string_ostream vos(verifyErr);
  EXPECT_FALSE(verifyModule(*M, &vos)) << verifyErr;

  ASSERT_NE(reusableAA, nullptr);
  EXPECT_TRUE(reusableAA->isInitialized());

  Function *mainFn = M->getFunction("main");
  ASSERT_NE(mainFn, nullptr);
  seadsa::GlobalAnalysis *ga = reusableAA->getSeaDsaGlobalAnalysis();
  ASSERT_NE(ga, nullptr);
  ASSERT_TRUE(ga->hasGraph(*mainFn));
  seadsa::Graph &G = ga->getGraph(*mainFn);

  unsigned directPickCalls = 0;
  for (Instruction &I : instructions(*mainFn)) {
    if (auto *CB = dyn_cast<CallBase>(&I)) {
      Function *callee = CB->getCalledFunction();
      if (callee && (callee->getName() == "pick_a" ||
                     callee->getName() == "pick_b")) {
        ++directPickCalls;
        EXPECT_TRUE(G.hasCell(*CB));
      }
    }
    if (auto *PN = dyn_cast<PHINode>(&I)) {
      if (PN->getType()->isPointerTy()) {
        EXPECT_TRUE(G.hasCell(*PN));
        std::vector<const Value *> pts;
        EXPECT_TRUE(reusableAA->getPointsToSet(PN, pts));
        EXPECT_FALSE(pts.empty());
      }
    }
  }
  EXPECT_EQ(directPickCalls, 2u);

  lotus::plasma::PlasmaPropertyOptions propOpts;
  propOpts.abstractDomain = "Interval";
  propOpts.interprocedural = true;
  propOpts.aliasAnalysis = "seadsa-ci";
  propOpts.precomputedAliasAnalysis = reusableAA;
  auto report = lotus::plasma::analyzeInterproceduralProperties(
      *M, mainFn,
      {symabs_ai::PropertyKind::NullDereference,
       symabs_ai::PropertyKind::BufferOverflow,
       symabs_ai::PropertyKind::Assertion},
      propOpts);

  std::string printed;
  raw_string_ostream pos(printed);
  report.print(pos, /*includeSafeAndUnreachable=*/true);
  EXPECT_NE(printed.find("helper_check::"), std::string::npos);
  EXPECT_NE(printed.find("main::"), std::string::npos);
  EXPECT_EQ(report.byProperty[symabs_ai::PropertyKind::BufferOverflow]
                .potentialViolations(),
            0u)
      << printed;
}

} // namespace
