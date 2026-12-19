#include "PlasmaBitVectorTestHelpers.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDomains.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "gtest/gtest.h"

using namespace lotus::plasma;
using plasma_bitvector_test::TestIR;

namespace {

TEST(PlasmaBitVectorDomains, FiniteDisjunctionPreservesWrapQuadrants) {
  TestIR ir;
  IntervalDomain base;
  BVSFD<IntervalDomain, 4> domain(base);
  auto state = domain.top();
  state.disjuncts.front().set(ir.value, Interval{126, 130, false});

  auto wrapped = domain.wrap(state, ir.value, BitVectorWrapType::signedType(8));
  ASSERT_EQ(wrapped.disjuncts.size(), 2u);
  EXPECT_EQ(IntervalDomain::queryInterval(wrapped.disjuncts[0], ir.value),
            (Interval{126, 127, false}));
  EXPECT_EQ(IntervalDomain::queryInterval(wrapped.disjuncts[1], ir.value),
            (Interval{-128, -126, false}));
}

TEST(PlasmaBitVectorDomains, WrapPreservesRelationalQuadrantsOnOctagonAndZone) {
  llvm::LLVMContext context;
  llvm::Module module("wrap-relational", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8, i8}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);

  // Octagon: y in [126, 130], x = y. Wrapping x as signed i8 MUST yield BOTH
  // quadrants (not drop q=1 to bottom!) and preserve x - y = -256 in q=1.
  {
    BVSFD<OctagonDomain, 4> dom;
    auto st = dom.top();
    OctagonDomain::refineInterval(st.disjuncts[0], y, Interval{126, 130, false});
    bitvector_detail::assignAffineUnwrapped(dom.baseDomain(), st.disjuncts[0],
                                            x, y, 1, 0);

    auto wrapped = dom.wrap(st, x, BitVectorWrapType::signedType(8));
    ASSERT_EQ(wrapped.disjuncts.size(), 2u);
    EXPECT_EQ(OctagonDomain::queryInterval(wrapped.disjuncts[0], x),
              (Interval{126, 127, false}));
    EXPECT_EQ(OctagonDomain::queryInterval(wrapped.disjuncts[1], x),
              (Interval{-128, -126, false}));
    EXPECT_EQ(OctagonDomain::queryInterval(wrapped.disjuncts[1], y),
              (Interval{128, 130, false}));

    // Signed-to-unsigned wrap: [-128, -1] wrapped as uint8 => [128, 255].
    auto negSt = dom.top();
    OctagonDomain::refineInterval(negSt.disjuncts[0], x,
                                  Interval{-128, -1, false});
    auto uWrapped = dom.wrap(negSt, x, BitVectorWrapType::unsignedType(8));
    ASSERT_EQ(uWrapped.disjuncts.size(), 1u);
    EXPECT_EQ(OctagonDomain::queryInterval(uWrapped.disjuncts[0], x),
              (Interval{128, 255, false}));
  }

  // Zone: same relational preservation test.
  {
    BVSFD<ZoneDomain, 4> dom;
    auto st = dom.top();
    ZoneDomain::refineInterval(st.disjuncts[0], y, Interval{126, 130, false});
    bitvector_detail::assignAffineUnwrapped(dom.baseDomain(), st.disjuncts[0],
                                            x, y, 1, 0);

    auto wrapped = dom.wrap(st, x, BitVectorWrapType::signedType(8));
    ASSERT_EQ(wrapped.disjuncts.size(), 2u);
    EXPECT_EQ(ZoneDomain::queryInterval(wrapped.disjuncts[0], x),
              (Interval{126, 127, false}));
    EXPECT_EQ(ZoneDomain::queryInterval(wrapped.disjuncts[1], x),
              (Interval{-128, -126, false}));
    EXPECT_EQ(ZoneDomain::queryDiffBound(wrapped.disjuncts[1], x, y), -256);
    EXPECT_EQ(ZoneDomain::queryDiffBound(wrapped.disjuncts[1], y, x), 256);
  }

  // PackedOctagon & PackedZone also preserve wrapped quadrants.
  {
    BVSFD<PackedOctagonDomain, 4> pOct;
    auto st = pOct.top();
    PackedOctagonDomain::refineInterval(st.disjuncts[0], x,
                                        Interval{126, 130, false});
    auto wrapped = pOct.wrap(st, x, BitVectorWrapType::signedType(8));
    ASSERT_EQ(wrapped.disjuncts.size(), 2u);

    BVSFD<PackedZoneDomain, 4> pZone;
    auto zst = pZone.top();
    PackedZoneDomain::refineInterval(zst.disjuncts[0], x,
                                     Interval{126, 130, false});
    auto zWrapped = pZone.wrap(zst, x, BitVectorWrapType::signedType(8));
    ASSERT_EQ(zWrapped.disjuncts.size(), 2u);
  }
}

TEST(PlasmaBitVectorDomains, BoxDistanceAndOmegaReductionAndWiden) {
  // VMCAI'17 Section 4.1 p.12 exact box-distance examples:
  //   [0, ∞] and [-7, ∞] => compatible, overlap => (0, 0)
  //   [0, 17] and [-7, ∞] => incompatible => (1, 0)
  //   [-∞, 12] and [-7, ∞] => incompatible => (1, 0)
  //   [0, 11] and [17, 21] => compatible, gap 17 - 11 = 6 => (0, 6)
  EXPECT_EQ(bitvector_detail::intervalDistance(
                Interval{0, std::nullopt, false},
                Interval{-7, std::nullopt, false}),
            (std::tuple<unsigned, uint64_t>{0u, 0u}));
  EXPECT_EQ(bitvector_detail::intervalDistance(
                Interval{0, 17, false}, Interval{-7, std::nullopt, false}),
            (std::tuple<unsigned, uint64_t>{1u, 0u}));
  EXPECT_EQ(bitvector_detail::intervalDistance(
                Interval{std::nullopt, 12, false},
                Interval{-7, std::nullopt, false}),
            (std::tuple<unsigned, uint64_t>{1u, 0u}));
  EXPECT_EQ(bitvector_detail::intervalDistance(Interval{0, 11, false},
                                               Interval{17, 21, false}),
            (std::tuple<unsigned, uint64_t>{0u, 6u}));

  // Omega-reduction drops subsumed disjuncts and recognizes {top, x=5} as top.
  TestIR ir;
  FD<IntervalDomain> fd(IntervalDomain(), 4);
  IntervalState sSmall, sBig, sTop;
  sSmall.set(ir.value, Interval{1, 3, false});
  sBig.set(ir.value, Interval{0, 10, false});
  auto reduced = fd.reduce(FD<IntervalDomain>::State{{sSmall, sBig}});
  ASSERT_EQ(reduced.disjuncts.size(), 1u);
  EXPECT_EQ(IntervalDomain::queryInterval(reduced.disjuncts[0], ir.value),
            (Interval{0, 10, false}));
  EXPECT_TRUE(fd.isTop(FD<IntervalDomain>::State{{sSmall, sTop}}));

  // Distance-matched widenWithThresholds must NOT blow up when disjuncts are
  // reordered.
  IntervalState p0, p1, n0, n1;
  p0.set(ir.value, Interval{0, 2, false});
  p1.set(ir.value, Interval{100, 102, false});
  n0.set(ir.value, Interval{100, 103, false});
  n1.set(ir.value, Interval{0, 3, false});
  auto widened = fd.widenWithThresholds(
      FD<IntervalDomain>::State{{p0, p1}},
      FD<IntervalDomain>::State{{n0, n1}}, {10, 110});
  ASSERT_EQ(widened.disjuncts.size(), 2u);
  auto ivA = IntervalDomain::queryInterval(widened.disjuncts[0], ir.value);
  auto ivB = IntervalDomain::queryInterval(widened.disjuncts[1], ir.value);
  const bool matched =
      (ivA == Interval{0, 10, false} && ivB == Interval{100, 110, false}) ||
      (ivA == Interval{100, 110, false} && ivB == Interval{0, 10, false});
  EXPECT_TRUE(matched);
}

TEST(PlasmaBitVectorDomains, ReinterpreterMatchesVMCAI17Fig3Example4AndCasts) {
  llvm::LLVMContext context;
  llvm::Module module("vmcai17-ex4", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                       {i8, i8, i32}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);
  auto *wide = fn->getArg(2);

  BitVectorReinterpreter<OctagonDomain, 2> interp;
  const llvm::Value *xPost =
      interp.registerVariable(x, BitVectorWrapType::signedType(8));
  const llvm::Value *yPost =
      interp.registerVariable(y, BitVectorWrapType::signedType(8));
  const llvm::Value *widePost =
      interp.registerVariable(wide, BitVectorWrapType::signedType(32));

  // L4 -> L5: x = x + 1; y = y + 1; jump L5 (lazy: NO wrap!).
  elang::Block bL4;
  bL4.label = "L4";
  bL4.stmts = {
      elang::Stmt::makeAssign(
          x, elang::Expr::makeAdd(elang::Expr::makeVar(x),
                                  elang::Expr::makeConst(1))),
      elang::Stmt::makeAssign(
          y, elang::Expr::makeAdd(elang::Expr::makeVar(y),
                                  elang::Expr::makeConst(1))),
  };
  bL4.next = elang::Next::makeJump("L5");
  auto tL4L5 = interp.reinterpretBlock(bL4, "L5");
  ASSERT_EQ(tL4L5.disjuncts.size(), 1u);

  // L5 -> L6 (no branch): y = y + 1; jump L6.
  elang::Block bL5NoBr;
  bL5NoBr.label = "L5";
  bL5NoBr.stmts = {
      elang::Stmt::makeAssign(
          y, elang::Expr::makeAdd(elang::Expr::makeVar(y),
                                  elang::Expr::makeConst(1))),
  };
  bL5NoBr.next = elang::Next::makeJump("L6");
  auto tL5L6 = interp.reinterpretBlock(bL5NoBr, "L6");

  // Lazy composition tL5L6 ∘ tL4L5 gives exact {x' = x + 1, y' = y + 2} in 1
  // disjunct without unnecessary WRAP calls!
  auto compLazy = interp.composeLazy(tL5L6, tL4L5);
  ASSERT_EQ(compLazy.disjuncts.size(), 1u);
  {
    // Test with x = 10, y = 20 => x' = 11, y' = 22.
    auto probe = compLazy.disjuncts[0];
    OctagonDomain::refineInterval(probe, x, Interval::point(10));
    OctagonDomain::refineInterval(probe, y, Interval::point(20));
    EXPECT_EQ(OctagonDomain::queryInterval(probe, xPost), Interval::point(11));
    EXPECT_EQ(OctagonDomain::queryInterval(probe, yPost), Interval::point(22));
  }

  // L5 -> L7 / L5 -> L8 (VMCAI'17 Fig. 3):
  //   y = y + 1; if (y <=_s8 0) jump L7; else jump L8.
  elang::Block bL5;
  bL5.label = "L5";
  bL5.stmts = {
      elang::Stmt::makeAssign(
          y, elang::Expr::makeAdd(elang::Expr::makeVar(y),
                                  elang::Expr::makeConst(1))),
  };
  bL5.next = elang::Next::makeCondBranch(
      y, elang::CompareOp::Le, BitVectorWrapType::signedType(8),
      elang::Expr::makeConst(0), "L7", elang::Next::makeJump("L8"));

  auto tL5L7 = interp.reinterpretBlock(bL5, "L7");
  // Must produce EXACTLY 2 disjuncts as in VMCAI'17 Fig. 3:
  //   (1) -128 <= y <= -1 /\ y' = y + 1 /\ y' <= 0
  //   (2) y = 127 /\ y' = -128
  ASSERT_EQ(tL5L7.disjuncts.size(), 2u);
  bool sawNoOverflow = false, sawOverflow = false;
  for (const auto &d : tL5L7.disjuncts) {
    auto yIv = OctagonDomain::queryInterval(d, y);
    auto ypIv = OctagonDomain::queryInterval(d, yPost);
    if (yIv == Interval{-128, -1, false} && ypIv == Interval{-127, 0, false})
      sawNoOverflow = true;
    if (yIv == Interval::point(127) && ypIv == Interval::point(-128))
      sawOverflow = true;
  }
  EXPECT_TRUE(sawNoOverflow);
  EXPECT_TRUE(sawOverflow);

  // L5 -> L8: single disjunct 0 <= y <= 126 /\ y' = y + 1 /\ y' > 0.
  auto tL5L8 = interp.reinterpretBlock(bL5, "L8");
  ASSERT_EQ(tL5L8.disjuncts.size(), 1u);
  EXPECT_EQ(OctagonDomain::queryInterval(tL5L8.disjuncts[0], y),
            (Interval{0, 126, false}));
  EXPECT_EQ(OctagonDomain::queryInterval(tL5L8.disjuncts[0], yPost),
            (Interval{1, 127, false}));

  // Rule 7 upcast: x = 127; x = x + 1; wide:int32 = x:int8 => wide' = -128!
  elang::Block bCast;
  bCast.label = "C";
  bCast.stmts = {
      elang::Stmt::makeAssign(x, elang::Expr::makeConst(127)),
      elang::Stmt::makeAssign(
          x, elang::Expr::makeAdd(elang::Expr::makeVar(x),
                                  elang::Expr::makeConst(1))),
      elang::Stmt::makeCast(wide, BitVectorWrapType::signedType(32), x,
                            BitVectorWrapType::signedType(8)),
  };
  bCast.next = elang::Next::makeJump("END");
  auto tCast = interp.reinterpretBlock(bCast, "END");
  ASSERT_EQ(tCast.disjuncts.size(), 1u);
  EXPECT_EQ(OctagonDomain::queryInterval(tCast.disjuncts[0], widePost),
            Interval::point(-128));
}

TEST(PlasmaBitVectorDomains, BVSFDPostSplitsOverflowQuadrantsOnLLVMIR) {
  // Real LLVM IR for `y1 = add i8 %y, 1; if (y1 <=_s 0) goto L7 else goto L8`.
  llvm::LLVMContext context;
  llvm::Module module("bvsfd-llvm-ir", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
  auto *l7 = llvm::BasicBlock::Create(context, "L7", fn);
  auto *l8 = llvm::BasicBlock::Create(context, "L8", fn);
  llvm::IRBuilder<> builder(entry);
  auto *y = fn->getArg(0);
  auto *y1 = builder.CreateAdd(y, llvm::ConstantInt::get(i8, 1), "y1");
  auto *cmp = builder.CreateICmpSLE(y1, llvm::ConstantInt::get(i8, 0), "cmp");
  builder.CreateCondBr(cmp, l7, l8);
  builder.SetInsertPoint(l7);
  builder.CreateRetVoid();
  builder.SetInsertPoint(l8);
  builder.CreateRetVoid();

  BVSFD<OctagonDomain, 2> dom;
  auto toL7 = dom.post(Transition::makeEdge(1, entry, l7), dom.top());
  ASSERT_EQ(toL7.disjuncts.size(), 2u);
  bool sawNormal = false, sawWrapped = false;
  for (const auto &d : toL7.disjuncts) {
    auto yIv = OctagonDomain::queryInterval(d, y);
    auto y1Iv = OctagonDomain::queryInterval(d, y1);
    if (yIv == Interval{-128, -1, false} && y1Iv == Interval{-127, 0, false})
      sawNormal = true;
    if (yIv == Interval::point(127) && y1Iv == Interval::point(-128))
      sawWrapped = true;
  }
  EXPECT_TRUE(sawNormal);
  EXPECT_TRUE(sawWrapped);

  // Also test unsigned comparison on a signed i8 argument: `if (y <=_u 10)`
  // must refine signed `y` to [0, 10] (excluding negative values [-128, -1]).
  auto *uFn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                     "g", module);
  auto *uEntry = llvm::BasicBlock::Create(context, "entry", uFn);
  auto *uThen = llvm::BasicBlock::Create(context, "then", uFn);
  auto *uElse = llvm::BasicBlock::Create(context, "else", uFn);
  builder.SetInsertPoint(uEntry);
  auto *uy = uFn->getArg(0);
  auto *ucmp =
      builder.CreateICmpULE(uy, llvm::ConstantInt::get(i8, 10), "ucmp");
  builder.CreateCondBr(ucmp, uThen, uElse);
  builder.SetInsertPoint(uThen);
  builder.CreateRetVoid();
  builder.SetInsertPoint(uElse);
  builder.CreateRetVoid();

  auto uRes = dom.post(Transition::makeEdge(2, uEntry, uThen), dom.top());
  ASSERT_FALSE(dom.isBottom(uRes));
  const Interval uyIv = BVSFD<OctagonDomain, 2>::queryInterval(uRes, uy);
  EXPECT_EQ(uyIv, (Interval{0, 10, false}));
}

TEST(PlasmaBitVectorDomains, PropertyCheckerBVISignednessAndBVSFDArrayBounds) {
  // 1) BVI signedness soundness in PropertyChecker:
  //    sub nsw i8 -56, 100 overflows signed i8 (-156 < -128) => MUST NOT be Safe!
  //    add nsw i8 -1, 1 = 0 does NOT overflow signed i8 => MUST be Safe!
  {
    llvm::LLVMContext context;
    llvm::Module module("bvi-prop-check", context);
    auto *i8 = llvm::Type::getInt8Ty(context);
    auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {},
                                         false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "check_signed", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
    llvm::IRBuilder<> builder(bb);
    // Construct non-folded BinaryOperator instructions explicitly so IRBuilder
    // does not constant-fold them away before PropertyChecker sees them.
    auto *a = llvm::BinaryOperator::CreateAdd(
        llvm::ConstantInt::getSigned(i8, -50),
        llvm::ConstantInt::getSigned(i8, -6), "a", bb);
    auto *badSub = llvm::BinaryOperator::CreateNSWSub(
        a, llvm::ConstantInt::getSigned(i8, 100), "badSub", bb);
    auto *b = llvm::BinaryOperator::CreateAdd(
        llvm::ConstantInt::getSigned(i8, 0),
        llvm::ConstantInt::getSigned(i8, -1), "b", bb);
    auto *goodAdd = llvm::BinaryOperator::CreateNSWAdd(
        b, llvm::ConstantInt::getSigned(i8, 1), "goodAdd", bb);
    builder.CreateRetVoid();

    PlasmaPropertyOptions opts;
    opts.abstractDomain = "BVI";
    auto report = analyzeFunctionProperties(
        module, *fn, {PropertyKind::SignedIntOverflow}, opts);
    bool checkedBad = false, checkedGood = false;
    for (const auto &r : report.findings) {
      if (r.instruction == badSub) {
        checkedBad = true;
        EXPECT_NE(r.verdict, PropertyVerdict::Safe);
      }
      if (r.instruction == goodAdd) {
        checkedGood = true;
        EXPECT_EQ(r.verdict, PropertyVerdict::Safe);
      }
    }
    EXPECT_TRUE(checkedBad);
    EXPECT_TRUE(checkedGood);
  }

  // 2) BVSFD2Octagon preserves pointer / array-bounds safety queries in
  //    PropertyChecker (VMCAI'17 Section 5.3) and proves `!= 0` div-by-zero.
  {
    llvm::LLVMContext context;
    llvm::Module module("bvsfd-bounds", context);
    auto *i32 = llvm::Type::getInt32Ty(context);
    auto *arrTy = llvm::ArrayType::get(i32, 4);
    auto *fnTy = llvm::FunctionType::get(i32, {i32}, false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "safe_bounds", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
    auto *divBB = llvm::BasicBlock::Create(context, "divbb", fn);
    auto *exitBB = llvm::BasicBlock::Create(context, "exit", fn);
    llvm::IRBuilder<> builder(bb);
    auto *arr = builder.CreateAlloca(arrTy, nullptr, "arr");
    auto *elemPtr = builder.CreateInBoundsGEP(
        arrTy, arr, {builder.getInt32(0), builder.getInt32(2)}, "elem");
    builder.CreateStore(builder.getInt32(7), elemPtr);
    auto *ld = builder.CreateLoad(i32, elemPtr, "ld");
    auto *nz = builder.CreateICmpNE(fn->getArg(0), builder.getInt32(0), "nz");
    builder.CreateCondBr(nz, divBB, exitBB);
    builder.SetInsertPoint(divBB);
    auto *q = builder.CreateSDiv(ld, fn->getArg(0), "q");
    builder.CreateRet(q);
    builder.SetInsertPoint(exitBB);
    builder.CreateRet(builder.getInt32(0));

    PlasmaPropertyOptions opts;
    opts.abstractDomain = "BVSFD2Octagon";
    auto report = analyzeFunctionProperties(
        module, *fn,
        {PropertyKind::BufferOverflow, PropertyKind::DivisionByZero}, opts);
    ASSERT_FALSE(report.findings.empty());
    bool sawBounds = false, sawDiv = false;
    for (const auto &r : report.findings) {
      if (r.kind == PropertyKind::BufferOverflow)
        sawBounds = true;
      if (r.kind == PropertyKind::DivisionByZero)
        sawDiv = true;
      EXPECT_EQ(r.verdict, PropertyVerdict::Safe);
    }
    EXPECT_TRUE(sawBounds);
    EXPECT_TRUE(sawDiv);
  }
}

TEST(PlasmaBitVectorDomains, VMCAI17Example4FixpointSummaryProvesXLeqY) {
  // Full fixed-point computation of VMCAI'17 Example 4 / Table 1 using
  // BitVectorReinterpreter<OctagonDomain, 2> with lazy abstract transformers:
  //   L0: assume(x <= y); goto L2
  //   L2: while (*) {
  //         L3: if (*) L4: x = x+1; y = y+1;
  //         L5: y = y+1;
  //         L6: if (y <= 0) L7: x = 0; y = 0;
  //       }
  //   END
  llvm::LLVMContext context;
  llvm::Module module("vmcai17-ex4-fixpoint", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8, i8}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);

  BitVectorReinterpreter<OctagonDomain, 2> interp;
  const llvm::Value *xPost =
      interp.registerVariable(x, BitVectorWrapType::signedType(8));
  const llvm::Value *yPost =
      interp.registerVariable(y, BitVectorWrapType::signedType(8));
  const auto &fd = interp.disjunctiveDomain();

  // Edge transformers from VMCAI'17 Fig. 3:
  // L0 -> L2: B_{x,y} /\ x'=x /\ y'=y /\ x'<=y'
  auto tL0L2 = interp.boundAllPreState(interp.identity());
  {
    LinearExpression le;
    le.terms[xPost] = 1;
    le.terms[yPost] = -1;
    OctagonDomain::addConstraints(
        tL0L2.disjuncts[0],
        {LinearConstraint{std::move(le), LinearRelation::LessEqual}});
  }

  // L4 -> L5: x'=x+1 /\ y'=y+1 (lazy!)
  elang::Block bL4;
  bL4.label = "L4";
  bL4.stmts = {
      elang::Stmt::makeAssign(
          x, elang::Expr::makeAdd(elang::Expr::makeVar(x),
                                  elang::Expr::makeConst(1))),
      elang::Stmt::makeAssign(
          y, elang::Expr::makeAdd(elang::Expr::makeVar(y),
                                  elang::Expr::makeConst(1))),
  };
  bL4.next = elang::Next::makeJump("L5");
  auto tL4L5 = interp.reinterpretBlock(bL4, "L5");

  // L5 -> L7 and L5 -> L8: y = y + 1; if (y <= 0) jump L7 else jump L8
  elang::Block bL5;
  bL5.label = "L5";
  bL5.stmts = {
      elang::Stmt::makeAssign(
          y, elang::Expr::makeAdd(elang::Expr::makeVar(y),
                                  elang::Expr::makeConst(1))),
  };
  bL5.next = elang::Next::makeCondBranch(
      y, elang::CompareOp::Le, BitVectorWrapType::signedType(8),
      elang::Expr::makeConst(0), "L7", elang::Next::makeJump("L8"));
  auto tL5L7 = interp.reinterpretBlock(bL5, "L7");
  auto tL5L8 = interp.reinterpretBlock(bL5, "L8");

  // L7 -> L8: x' = 0 /\ y' = 0
  elang::Block bL7;
  bL7.label = "L7";
  bL7.stmts = {
      elang::Stmt::makeAssign(x, elang::Expr::makeConst(0)),
      elang::Stmt::makeAssign(y, elang::Expr::makeConst(0)),
  };
  bL7.next = elang::Next::makeJump("L8");
  auto tL7L8 = interp.reinterpretBlock(bL7, "L8");

  // Iterative fixed point at loop head L2 (widening after delay = 2).
  auto sumL2 = tL0L2;
  bool converged = false;
  for (unsigned iter = 0; iter < 12; ++iter) {
    // L5 receives either identity (L3->L5) or L4->L5 applied to L2.
    auto sumL5 = fd.join(sumL2, interp.composeLazy(tL4L5, sumL2));
    // L7 receives L5->L7 applied to L5.
    auto sumL7 = interp.composeLazy(tL5L7, sumL5);
    // L8 receives L5->L8 applied to L5 joined with L7->L8 applied to L7.
    auto sumL8 = fd.join(interp.composeLazy(tL5L8, sumL5),
                         interp.composeLazy(tL7L8, sumL7));
    auto nextL2 = fd.join(tL0L2, sumL8);
    auto updated = iter >= 2 ? fd.widen(sumL2, nextL2) : fd.join(sumL2, nextL2);
    if (fd.leq(updated, sumL2)) {
      converged = true;
      break;
    }
    sumL2 = std::move(updated);
  }
  ASSERT_TRUE(converged);
  ASSERT_FALSE(fd.isBottom(sumL2));

  // Verify the converged function summary at END (= L2) establishes `x' <= y'`
  // in EVERY disjunct (i.e. adding `x' > y'` yields bottom in every disjunct).
  LinearExpression violate;
  violate.terms[yPost] = 1;
  violate.terms[xPost] = -1;
  violate.constant = 1; // y' - x' + 1 <= 0  <=>  x' > y'
  for (const auto &d : sumL2.disjuncts) {
    auto probe = d;
    OctagonDomain::addConstraints(
        probe, {LinearConstraint{violate, LinearRelation::LessEqual}});
    EXPECT_TRUE(interp.baseDomain().isBottom(probe));
  }
}

TEST(PlasmaBitVectorDomains, VMCAI17Example1SoundnessAndExample3Precision) {
  llvm::LLVMContext context;
  llvm::Module module("vmcai17-avg", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8, i8}, false);

  // Example 1 (buggy average): 0 <= low <= high <= 127; mid = (low + high) / 2.
  // Sound BVSFD2Octagon MUST preserve the overflow quadrant where mid < 0!
  {
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "buggy_avg", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
    llvm::IRBuilder<> builder(bb);
    auto *low = fn->getArg(0);
    auto *high = fn->getArg(1);
    auto *sum = builder.CreateAdd(low, high, "sum");
    auto *mid = builder.CreateSDiv(sum, llvm::ConstantInt::getSigned(i8, 2),
                                   "mid");
    builder.CreateRetVoid();

    BVSFD<OctagonDomain, 2> dom;
    auto st = dom.top();
    OctagonDomain::refineInterval(st.disjuncts[0], low, Interval{0, 127, false});
    OctagonDomain::refineInterval(st.disjuncts[0], high, Interval{0, 127, false});
    LinearExpression le;
    le.terms[low] = 1;
    le.terms[high] = -1;
    OctagonDomain::addConstraints(
        st.disjuncts[0], {LinearConstraint{le, LinearRelation::LessEqual}});

    auto after = dom.post(Transition::makeEdge(1, bb, nullptr), st);
    ASSERT_FALSE(dom.isBottom(after));
    const Interval midIv = BVSFD<OctagonDomain, 2>::queryInterval(after, mid);
    // Soundness: overflow produces negative mid (e.g., (100+100) wraps to -56,
    // mid = -28), so mid's lower bound MUST be negative!
    EXPECT_TRUE(!midIv.lo || *midIv.lo < 0);
  }

  // Example 3 (safe average with k=2): low = min(x,y), high = max(x,y),
  // mid = low + (high - low) / 2 for 0 <= x, y <= 127.
  // BVSFD2Octagon retains BOTH disjuncts (x <= mid <= y) and (y <= mid <= x)!
  {
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "safe_avg", module);
    auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
    auto *bTrue = llvm::BasicBlock::Create(context, "le", fn);
    auto *bFalse = llvm::BasicBlock::Create(context, "gt", fn);
    auto *merge = llvm::BasicBlock::Create(context, "merge", fn);
    llvm::IRBuilder<> builder(entry);
    auto *x = fn->getArg(0);
    auto *y = fn->getArg(1);
    auto *cmp = builder.CreateICmpSLE(x, y, "cmp");
    builder.CreateCondBr(cmp, bTrue, bFalse);

    builder.SetInsertPoint(bTrue);
    builder.CreateBr(merge);
    builder.SetInsertPoint(bFalse);
    builder.CreateBr(merge);

    builder.SetInsertPoint(merge);
    auto *low = builder.CreatePHI(i8, 2, "low");
    low->addIncoming(x, bTrue);
    low->addIncoming(y, bFalse);
    auto *high = builder.CreatePHI(i8, 2, "high");
    high->addIncoming(y, bTrue);
    high->addIncoming(x, bFalse);
    auto *diff = builder.CreateSub(high, low, "diff");
    auto *half =
        builder.CreateSDiv(diff, llvm::ConstantInt::getSigned(i8, 2), "half");
    auto *mid = builder.CreateAdd(low, half, "mid");
    builder.CreateRetVoid();

    BVSFD<OctagonDomain, 2> dom;
    auto init = dom.top();
    OctagonDomain::refineInterval(init.disjuncts[0], x, Interval{0, 127, false});
    OctagonDomain::refineInterval(init.disjuncts[0], y, Interval{0, 127, false});

    auto stTrue = dom.post(Transition::makeEdge(1, entry, bTrue), init);
    auto stFalse = dom.post(Transition::makeEdge(2, entry, bFalse), init);
    auto atMerge =
        dom.join(dom.post(Transition::makeEdge(3, bTrue, merge), stTrue),
                 dom.post(Transition::makeEdge(4, bFalse, merge), stFalse));
    auto after = dom.post(Transition::makeEdge(5, merge, nullptr), atMerge);

    ASSERT_EQ(after.disjuncts.size(), 2u);
    // In every disjunct, 0 <= mid <= 127 (no signed 8-bit overflow!) and
    // low <= mid holds (matching each order between x and y).
    const Interval safeMidIv = BVSFD<OctagonDomain, 2>::queryInterval(after, mid);
    ASSERT_TRUE(safeMidIv.lo && safeMidIv.hi);
    EXPECT_GE(*safeMidIv.lo, 0);
    EXPECT_LE(*safeMidIv.hi, 127);
    for (const auto &d : after.disjuncts) {
      LinearExpression checkLowLeMid;
      checkLowLeMid.terms[mid] = 1;
      checkLowLeMid.terms[low] = -1;
      checkLowLeMid.constant = 1; // mid < low
      auto probe = d;
      OctagonDomain::addConstraints(
          probe, {LinearConstraint{checkLowLeMid, LinearRelation::LessEqual}});
      EXPECT_TRUE(dom.baseDomain().isBottom(probe));
    }
  }
}

TEST(PlasmaBitVectorDomains, WrapUnboundedFallbackUint64AndLLVMReinterpreter) {
  llvm::LLVMContext context;
  llvm::Module module("wrap-edge-cases", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8, i64}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
  auto *tBB = llvm::BasicBlock::Create(context, "t", fn);
  auto *fBB = llvm::BasicBlock::Create(context, "f", fn);
  llvm::IRBuilder<> builder(bb);
  auto *x8 = fn->getArg(0);
  auto *x64 = fn->getArg(1);
  auto *inc = builder.CreateAdd(x8, llvm::ConstantInt::get(i8, 1), "inc");
  auto *cmp = builder.CreateICmpSLE(inc, llvm::ConstantInt::get(i8, 0), "cmp");
  builder.CreateCondBr(cmp, tBB, fBB);
  builder.SetInsertPoint(tBB);
  builder.CreateRetVoid();
  builder.SetInsertPoint(fBB);
  builder.CreateRetVoid();

  // 1) Unbounded fallback: x8 in [1000, +inf) wrapped to signed i8 MUST NOT
  //    drop to bottom; must forget x8 and yield [-128, 127].
  BVSFD<OctagonDomain, 4> dom;
  auto stUnb = dom.top();
  OctagonDomain::refineInterval(stUnb.disjuncts[0], x8,
                                Interval{1000, std::nullopt, false});
  auto wrappedUnb = dom.wrap(stUnb, x8, BitVectorWrapType::signedType(8));
  ASSERT_EQ(wrappedUnb.disjuncts.size(), 1u);
  EXPECT_EQ(OctagonDomain::queryInterval(wrappedUnb.disjuncts[0], x8),
            (Interval{-128, 127, false}));

  // 2) uint64 wrap of negative interval [-5, -1] MUST remain sound (non-bottom,
  //    lo >= 0) even though +2^64 exceeds int64_t.
  auto st64 = dom.top();
  OctagonDomain::refineInterval(st64.disjuncts[0], x64,
                                Interval{-5, -1, false});
  auto wrapped64 = dom.wrap(st64, x64, BitVectorWrapType::unsignedType(64));
  ASSERT_FALSE(dom.isBottom(wrapped64));
  const auto iv64 = OctagonDomain::queryInterval(wrapped64.disjuncts[0], x64);
  EXPECT_TRUE(iv64.lo && *iv64.lo >= 0);

  // 3) BitVectorReinterpreter::reinterpretLLVMTransition synthesizes the
  //    exact 2-disjunct relational transformer directly from an LLVM edge!
  BitVectorReinterpreter<OctagonDomain, 2> interp;
  interp.registerVariable(x8, BitVectorWrapType::signedType(8));
  const llvm::Value *incPost =
      interp.registerVariable(inc, BitVectorWrapType::signedType(8));
  auto tx = interp.reinterpretLLVMTransition(Transition::makeEdge(1, bb, tBB));
  ASSERT_EQ(tx.disjuncts.size(), 2u);
  bool sawWrapPoint = false;
  for (const auto &d : tx.disjuncts) {
    if (OctagonDomain::queryInterval(d, x8) == Interval::point(127) &&
        OctagonDomain::queryInterval(d, incPost) == Interval::point(-128))
      sawWrapPoint = true;
  }
  EXPECT_TRUE(sawWrapPoint);
}

TEST(PlasmaBitVectorDomains,
     BVSFDUnboundedLazyComparisonAndInterproceduralSoundness) {
  llvm::LLVMContext context;
  llvm::Module module("bvsfd-soundness-pass2", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i1 = llvm::Type::getInt1Ty(context);

  // 1) Unbounded lazy intermediate comparison:
  //    %sum = add i8 %a, 1; %c = icmp sgt i8 %sum, %a
  //    For %a = 127, %sum wraps to -128 < 127, so %c MUST NOT be constant 1!
  {
    auto *fnTy = llvm::FunctionType::get(i1, {i8}, false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "unbounded_inc_cmp", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
    llvm::IRBuilder<> builder(bb);
    auto *a = fn->getArg(0);
    auto *sum = builder.CreateAdd(a, llvm::ConstantInt::get(i8, 1), "sum");
    auto *cmp = builder.CreateICmpSGT(sum, a, "cmp");
    builder.CreateRet(cmp);

    BVSFD<OctagonDomain, 2> dom;
    auto after = dom.post(Transition::makeEdge(1, bb, nullptr), dom.top());
    ASSERT_FALSE(dom.isBottom(after));
    EXPECT_EQ(after.disjuncts.size(), 2u);
    const Interval cmpIv = BVSFD<OctagonDomain, 2>::queryInterval(after, cmp);
    EXPECT_EQ(cmpIv, (Interval{0, 1, false}));
  }

  // 2) Interprocedural postCall & postReturn wrap lazy unwrapped values:
  //    caller computes %sum = add i8 %a, 1 (with %a = 127 => lazy 128) and
  //    passes %sum to callee(i8 %arg) which computes %ret = add i8 %arg, -1
  //    (= -129 => wrapped +127) and returns %ret.
  {
    auto *calleeTy = llvm::FunctionType::get(i8, {i8}, false);
    auto *callee = llvm::Function::Create(
        calleeTy, llvm::GlobalValue::ExternalLinkage, "callee", module);
    auto *calleeBB = llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> cb(calleeBB);
    auto *formal = callee->getArg(0);
    auto *dec = cb.CreateAdd(formal, llvm::ConstantInt::getSigned(i8, -1),
                             "dec");
    cb.CreateRet(dec);

    auto *callerTy = llvm::FunctionType::get(i8, {i8}, false);
    auto *caller = llvm::Function::Create(
        callerTy, llvm::GlobalValue::ExternalLinkage, "caller", module);
    auto *callerBB = llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> b(callerBB);
    auto *a = caller->getArg(0);
    auto *sum = b.CreateAdd(a, llvm::ConstantInt::getSigned(i8, 1), "sum");
    auto *call = b.CreateCall(callee, {sum}, "res");
    b.CreateRet(call);

    using Dom = BVSFD<OctagonDomain, 2>;
    Dom dom;
    auto init = dom.top();
    OctagonDomain::refineInterval(init.disjuncts[0], a, Interval::point(127));
    // Execute up to the call (stopping before `call`).
    auto preCall = dom.post(
        Transition::makeEdge(1, callerBB, nullptr, 0, 1, nullptr, call), init);
    ASSERT_FALSE(dom.isBottom(preCall));
    // Lazy unwrapped value is still 128 before the call.
    EXPECT_EQ(Dom::queryUnwrappedInterval(preCall, sum), Interval::point(128));

    // postCall MUST wrap actual `sum` (128 -> -128) before binding `formal`.
    auto callTx =
        Transition::makeEnterCall(2, callerBB, calleeBB, 0, 1, callee, call);
    auto calleeEntry = dom.postCall(callTx, preCall);
    ASSERT_FALSE(dom.isBottom(calleeEntry));
    EXPECT_EQ(Dom::queryInterval(calleeEntry, formal), Interval::point(-128));

    // Callee computes `dec = -128 + (-1) = -129` lazily before `ret`
    // (stopping before the ReturnInst), and wraps to +127 on the function-exit
    // ReturnInst edge (`targetOrdinal == 0`) populating the return slot.
    auto *retInst = calleeBB->getTerminator();
    auto beforeRet = dom.post(
        Transition::makeEdge(3, calleeBB, nullptr, 0, 1, nullptr, retInst),
        calleeEntry);
    ASSERT_FALSE(dom.isBottom(beforeRet));
    EXPECT_EQ(Dom::queryUnwrappedInterval(beforeRet, dec),
              Interval::point(-129));

    auto calleeSummary =
        dom.post(Transition::makeEdge(3, calleeBB, nullptr), calleeEntry);
    ASSERT_FALSE(dom.isBottom(calleeSummary));
    EXPECT_EQ(Dom::queryInterval(calleeSummary, dec), Interval::point(127));

    // postReturn observes the wrapped return value (+127) for `call`.
    auto retTx = Transition::makeReturnSummary(4, callerBB, callerBB, 0, 1,
                                               callee, call);
    auto afterCall = dom.postReturn(retTx, preCall, calleeSummary);
    ASSERT_FALSE(dom.isBottom(afterCall));
    EXPECT_EQ(Dom::queryInterval(afterCall, call), Interval::point(127));
  }

  // 3) K=1 BVS deferred quadrant filtering, undef/poison soundness,
  //    multi-return return-slot summary, and backwardPost safety.
  {
    BVS<OctagonDomain> bvs;
    BVSFD<OctagonDomain, 2> bvsfd;
    EXPECT_FALSE(bvs.supportsBackwardPost());
    EXPECT_FALSE(bvsfd.supportsBackwardPost());

    // BVS (K=1) filters wrapped quadrants BEFORE collapsing to K=1:
    // a in [120, 127], sum = a + 1 in [121, 128]; assuming sum < 0 MUST yield
    // exact sum == -128 (NOT [-128, -1]!).
    auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                         {i8}, false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "bvs_k1_filter", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
    llvm::IRBuilder<> b(bb);
    auto *a = fn->getArg(0);
    auto *sum = b.CreateAdd(a, llvm::ConstantInt::getSigned(i8, 1), "sum");
    auto *cmp = b.CreateICmpSLT(sum, llvm::ConstantInt::getSigned(i8, 0), "c");
    auto *uSub =
        llvm::BinaryOperator::CreateSub(llvm::UndefValue::get(i8),
                                        llvm::UndefValue::get(i8), "usub", bb);
    b.CreateRetVoid();

    auto st = bvs.top();
    OctagonDomain::refineInterval(st, a, Interval{120, 127, false});
    // Compute sum lazily (stop before cmp so cmp doesn't prematurely collapse).
    st = bvs.post(Transition::makeEdge(1, bb, nullptr, 0, 1, nullptr,
                                       llvm::cast<llvm::Instruction>(cmp)),
                  st);
    auto filtered = bvs.assumeCondition(st, cmp, true);
    ASSERT_FALSE(bvs.isBottom(filtered));
    EXPECT_EQ(BVS<OctagonDomain>::queryInterval(filtered, sum),
              Interval::point(-128));

    // sub i8 undef, undef MUST stay unconstrained (NOT constant 0!).
    using Dom = BVSFD<OctagonDomain, 2>;
    auto afterUndef =
        bvsfd.post(Transition::makeEdge(2, bb, nullptr), bvsfd.top());
    ASSERT_FALSE(bvsfd.isBottom(afterUndef));
    EXPECT_FALSE(Dom::queryInterval(afterUndef, uSub).isPoint());

    // Multi-return function summary via return slot (&F->getEntryBlock()):
    auto *mrTy = llvm::FunctionType::get(i8, {i1, i8}, false);
    auto *mrFn = llvm::Function::Create(mrTy, llvm::GlobalValue::ExternalLinkage,
                                        "multi_ret", module);
    auto *mEntry = llvm::BasicBlock::Create(context, "entry", mrFn);
    auto *mRet1 = llvm::BasicBlock::Create(context, "r1", mrFn);
    auto *mRet2 = llvm::BasicBlock::Create(context, "r2", mrFn);
    llvm::IRBuilder<> mb(mEntry);
    mb.CreateCondBr(mrFn->getArg(0), mRet1, mRet2);
    mb.SetInsertPoint(mRet1);
    auto *v1 = mb.CreateAdd(mrFn->getArg(1),
                            llvm::ConstantInt::getSigned(i8, 1), "v1");
    mb.CreateRet(v1);
    mb.SetInsertPoint(mRet2);
    auto *v2 = mb.CreateAdd(mrFn->getArg(1),
                            llvm::ConstantInt::getSigned(i8, 2), "v2");
    mb.CreateRet(v2);

    auto mInit = bvsfd.top();
    OctagonDomain::refineInterval(mInit.disjuncts[0], mrFn->getArg(1),
                                  Interval::point(127));
    auto s1 = bvsfd.post(Transition::makeEdge(10, mRet1, nullptr), mInit);
    auto s2 = bvsfd.post(Transition::makeEdge(11, mRet2, nullptr), mInit);
    auto joinedSummary = bvsfd.join(s1, s2);
    // Return slot (&mEntry) must hold {-128, -127} (interval [-128, -127]).
    auto *caller2 = llvm::Function::Create(
        llvm::FunctionType::get(i8, {i1, i8}, false),
        llvm::GlobalValue::ExternalLinkage, "multi_ret_caller", module);
    auto *c2BB = llvm::BasicBlock::Create(context, "entry", caller2);
    llvm::IRBuilder<> c2b(c2BB);
    auto *c2Call =
        c2b.CreateCall(mrFn, {caller2->getArg(0), caller2->getArg(1)}, "mr");
    c2b.CreateRet(c2Call);
    auto retTx2 = Transition::makeReturnSummary(12, c2BB, c2BB, 0, 1, mrFn,
                                                c2Call);
    auto merged = bvsfd.postReturn(retTx2, bvsfd.top(), joinedSummary);
    ASSERT_FALSE(bvsfd.isBottom(merged));
    EXPECT_EQ(Dom::queryInterval(merged, c2Call), (Interval{-128, -127, false}));
  }
}

} // namespace
