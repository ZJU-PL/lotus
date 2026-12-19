#include "PlasmaBitVectorTestHelpers.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDomains.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSymbolicAbstraction.h"
#include "gtest/gtest.h"

#include <z3++.h>

using namespace lotus::plasma;
using plasma_bitvector_test::TestIR;

namespace {

TEST(PlasmaBitVectorDomains, UnsignedIntervalTransferWrapsExactly) {
  TestIR ir;
  BitVectorIntervalDomain domain;
  auto state = domain.top();
  state.set(ir.value, Interval::point(255));

  // Start segment at `ir.result` (`y = add i8 x, 1`) so the preceding `load`
  // defining `x` is not re-executed and havoced.
  auto transition = Transition::makeEdge(
      1, ir.block, nullptr, 0, 1, llvm::cast<llvm::Instruction>(ir.result),
      nullptr);
  auto result = domain.post(transition, state);
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(result, ir.result),
            Interval::point(0));
}

TEST(PlasmaBitVectorDomains, IntervalStateRetainsWrappedConstantRange) {
  TestIR ir;
  BitVectorIntervalState state;
  llvm::ConstantRange wrapped(llvm::APInt(8, 250), llvm::APInt(8, 6));
  state.setRange(ir.value, wrapped);
  EXPECT_TRUE(state.getRange(ir.value).isWrappedSet());
  EXPECT_EQ(state.getRange(ir.value), wrapped);
}

TEST(PlasmaBitVectorDomains, IntervalPostPreservesWrappedRangeAndHavocsLoads) {
  llvm::LLVMContext context;
  llvm::Module module("interval-wrap-havoc", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8},
                                       false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
  llvm::IRBuilder<> builder(bb);
  auto *arg = fn->getArg(0);
  auto *plus10 =
      builder.CreateAdd(arg, llvm::ConstantInt::get(i8, 10), "plus10");
  auto *slot = builder.CreateAlloca(i8);
  auto *loaded = builder.CreateLoad(i8, slot, "loaded");
  builder.CreateRetVoid();

  BitVectorIntervalDomain domain;
  auto state = domain.top();
  // arg in wrapped [250, 2) = {250..255, 0, 1}; +10 => unwrapped [4, 12) = [4, 11].
  state.setRange(arg, llvm::ConstantRange(llvm::APInt(8, 250), llvm::APInt(8, 2)));
  // Stale bound on `loaded` from a previous loop iteration must be forgotten!
  state.set(loaded, Interval::point(42));

  auto out = domain.post(Transition::makeEdge(1, bb, bb), state);
  EXPECT_EQ(out.getRange(plus10),
            llvm::ConstantRange(llvm::APInt(8, 4), llvm::APInt(8, 12)));
  EXPECT_TRUE(out.getRange(loaded).isFullSet());
}

TEST(PlasmaBitVectorDomains, IntervalWidenTerminatesInFewSteps) {
  TestIR ir;
  BitVectorIntervalDomain domain;
  auto cur = domain.top();
  cur.setRange(ir.value, llvm::ConstantRange(llvm::APInt(8, 0), llvm::APInt(8, 1)));
  auto next = domain.top();
  next.setRange(ir.value,
                llvm::ConstantRange(llvm::APInt(8, 0), llvm::APInt(8, 2)));
  auto widened = domain.widen(cur, next);
  // Lower bound stable at 0, upper bound jumps to 255 (full [0, 255]).
  EXPECT_TRUE(widened.getRange(ir.value).isFullSet());

  // With threshold 10, jumps to [0, 10] instead of full.
  auto withThresh = domain.widenWithThresholds(cur, next, {10});
  EXPECT_EQ(withThresh.getRange(ir.value),
            llvm::ConstantRange(llvm::APInt(8, 0), llvm::APInt(8, 11)));
}

TEST(PlasmaBitVectorDomains, IntervalAssumeConditionRefinesBothOperands) {
  llvm::LLVMContext context;
  llvm::Module module("interval-assume", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8, i8},
                                       false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
  llvm::IRBuilder<> builder(bb);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);
  auto *ult = builder.CreateICmpULT(x, y, "ult");
  builder.CreateRetVoid();

  BitVectorIntervalDomain domain;
  auto state = domain.top();
  state.set(x, Interval{10, 50, false});
  state.set(y, Interval{0, 20, false});
  auto refined = domain.assumeCondition(state, ult, true);
  // x < y with x in [10, 50], y in [0, 20] => x in [10, 19], y in [11, 20].
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(refined, x),
            (Interval{10, 19, false}));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(refined, y),
            (Interval{11, 20, false}));
}

TEST(PlasmaBitVectorDomains, EqualityTransferUsesModularWidth) {
  TestIR ir;
  BitVectorEqualityDomain domain;
  auto state =
      domain.post(Transition::makeEdge(1, ir.block, ir.block), domain.top());
  ASSERT_EQ(state.equalities().size(), 1u);
  EXPECT_EQ(state.widthAt(0), 8u);
  LinearExpression relation;
  relation.terms[ir.result] = 1;
  relation.terms[ir.value] = -1;
  relation.constant = -1;
  EXPECT_TRUE(BitVectorEqualityDomain::implies(state, relation, 8));
}

TEST(PlasmaBitVectorDomains, EqualityReductionSubstitutesUnitRows) {
  TestIR ir;
  BitVectorEqualityState state;
  LinearExpression first;
  first.terms[ir.value] = 1;
  first.terms[ir.result] = -1;
  first.constant = -1;
  state.addEquality(first, 8);

  LinearExpression second;
  second.terms[ir.result] = 1;
  second.terms[ir.value] = -1;
  second.constant = -1;
  state.addEquality(second, 8);

  // The two rows imply 0 = 2 modulo 256 and must therefore reach bottom.
  EXPECT_TRUE(state.isBottom());
  EXPECT_TRUE(state.equalities().empty());
}

TEST(PlasmaBitVectorDomains, EqualityHowellPreservesAmbientWidthAndEntailment) {
  TestIR ir;
  BitVectorEqualityDomain domain;
  BitVectorEqualityState twoX;
  LinearExpression row;
  row.terms[ir.value] = 2;
  twoX.addEquality(row, 8);
  ASSERT_FALSE(twoX.isBottom());
  ASSERT_EQ(twoX.equalities().size(), 1u);
  // Ambient width 8 is preserved (Howell leading entry 2 = 2^1).
  EXPECT_EQ(twoX.widthAt(0), 8u);
  EXPECT_EQ(twoX.equalities()[0].expression.terms.at(ir.value), Integer(2));
  EXPECT_TRUE(BitVectorEqualityDomain::implies(twoX, row, 8));

  LinearExpression oneX;
  oneX.terms[ir.value] = 1;
  EXPECT_FALSE(BitVectorEqualityDomain::implies(twoX, oneX, 8));

  // {x = 0 (mod 256)} ⊑ {2x = 0 (mod 256)}.
  BitVectorEqualityState zeroX;
  zeroX.addEquality(oneX, 8);
  EXPECT_TRUE(domain.leq(zeroX, twoX));
  EXPECT_FALSE(domain.leq(twoX, zeroX));

  // 2x + 1 = 0 (mod 256) is detected as bottom.
  BitVectorEqualityState unsat;
  LinearExpression bad = row;
  bad.constant = 1;
  unsat.addEquality(bad, 8);
  EXPECT_TRUE(unsat.isBottom());
}

TEST(PlasmaBitVectorDomains, EqualityJoinComputesExactModularAffineHull) {
  TestIR ir;
  BitVectorEqualityDomain domain;

  // Branch A: {x = 0, y = 0}; Branch B: {x = 1, y = 1} => Join = {x = y}.
  BitVectorEqualityState a, b;
  a.addEquality(bitvector_detail::valueExpression(ir.value), 8);
  a.addEquality(bitvector_detail::valueExpression(ir.result), 8);
  LinearExpression bx = bitvector_detail::valueExpression(ir.value);
  bx.constant = -1;
  LinearExpression by = bitvector_detail::valueExpression(ir.result);
  by.constant = -1;
  b.addEquality(bx, 8);
  b.addEquality(by, 8);

  auto j = domain.join(a, b);
  EXPECT_TRUE(BitVectorEqualityDomain::implies(
      j, bitvector_detail::equalityForValues(ir.value, ir.result), 8));
  EXPECT_FALSE(BitVectorEqualityDomain::implies(
      j, bitvector_detail::valueExpression(ir.value), 8));
  // Commutativity when a ⊑ c: join(a, {x = y}) == join({x = y}, a) == {x = y}.
  BitVectorEqualityState xy;
  xy.addEquality(bitvector_detail::equalityForValues(ir.value, ir.result), 8);
  EXPECT_EQ(domain.join(a, xy), xy);
  EXPECT_EQ(domain.join(xy, a), xy);
}

TEST(PlasmaBitVectorDomains, EqualityExpandVarReplacesVariableCleanly) {
  llvm::LLVMContext context;
  llvm::Module module("expand-var", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8, i8, i8}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);
  auto *xCopy = fn->getArg(2);

  BitVectorEqualityDomain domain;
  BitVectorEqualityState st;
  LinearExpression eq;
  eq.terms[x] = 1;
  eq.terms[y] = 1;
  eq.constant = -5; // x + y = 5
  st.addEquality(eq, 8);

  auto expanded = domain.expandVar(st, x, xCopy);
  // Must imply xCopy + y = 5, and MUST NOT force xCopy = 0.
  LinearExpression expected;
  expected.terms[xCopy] = 1;
  expected.terms[y] = 1;
  expected.constant = -5;
  EXPECT_TRUE(BitVectorEqualityDomain::implies(expanded, expected, 8));
  EXPECT_FALSE(BitVectorEqualityDomain::implies(
      expanded, bitvector_detail::valueExpression(xCopy), 8));
}

TEST(PlasmaBitVectorDomains, MemoryLoadCreatesViewConstraint) {
  TestIR ir;
  BitVectorMemoryDomain domain;
  auto state =
      domain.post(Transition::makeEdge(1, ir.block, ir.block), domain.top());
  auto view = BitVectorMemoryDomain::query(state, ir.value);
  ASSERT_TRUE(view.has_value());
  EXPECT_EQ(view->value, ir.value);
  EXPECT_EQ(view->bitWidth, 8u);
}

TEST(PlasmaBitVectorDomains, MemoryPostUnpacksGEPAndDetectsMeetConflict) {
  llvm::LLVMContext context;
  llvm::Module module("mem-gep", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i8Ptr = llvm::PointerType::getUnqual(i8);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8Ptr},
                                       false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
  llvm::IRBuilder<> builder(bb);
  auto *base = fn->getArg(0);
  auto *p2 = builder.CreateGEP(i8, base, builder.getInt64(2), "p2");
  auto *v = builder.CreateLoad(i8, p2, "v");
  builder.CreateRetVoid();

  BitVectorMemoryDomain memDom;
  auto st = memDom.post(Transition::makeEdge(1, bb, bb), memDom.top());
  auto view = BitVectorMemoryDomain::query(st, v);
  ASSERT_TRUE(view.has_value());
  EXPECT_EQ(view->address.constant, Integer(2));
  EXPECT_TRUE(bitvector_detail::containsVariable(view->address, base));

  // Conflicting stores in meet must reach bottom (not shadow silently).
  BitVectorMemoryEqualityDomain bvme;
  auto m1 = bvme.top(), m2 = bvme.top();
  m1.first.addStore({bitvector_detail::valueExpression(base),
                     LinearExpression{Integer(1), {}}, 8});
  m2.first.addStore({bitvector_detail::valueExpression(base),
                     LinearExpression{Integer(2), {}}, 8});
  EXPECT_TRUE(bvme.isBottom(bvme.meet(m1, m2)));
}

TEST(PlasmaBitVectorDomains, MemoryReductionTR1789Example5EUF) {
  // TR-1789 Example 5: u1 = mm[x], u2 = mm[y+8], x = y + z - 2, z = 10 => u1 = u2.
  llvm::LLVMContext context;
  llvm::Module module("tr1789-ex5", context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                       {i32, i32, i32, i32, i32}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);
  auto *z = fn->getArg(2);
  auto *u1 = fn->getArg(3);
  auto *u2 = fn->getArg(4);

  BitVectorMemoryEqualityDomain bvme;
  auto st = bvme.top();
  st.first.addConstraint({u1, bitvector_detail::valueExpression(x), 32});
  LinearExpression yPlus8 = bitvector_detail::valueExpression(y);
  yPlus8.constant = 8;
  st.first.addConstraint({u2, yPlus8, 32});

  LinearExpression eq1; // x - y - z + 2 = 0
  eq1.terms[x] = 1;
  eq1.terms[y] = -1;
  eq1.terms[z] = -1;
  eq1.constant = 2;
  st.second.addEquality(eq1, 32);
  LinearExpression eq2; // z - 10 = 0
  eq2.terms[z] = 1;
  eq2.constant = -10;
  st.second.addEquality(eq2, 32);

  st = bvme.reduce(std::move(st));
  ASSERT_FALSE(bvme.isBottom(st));
  EXPECT_TRUE(BitVectorEqualityDomain::implies(
      st.second, bitvector_detail::equalityForValues(u1, u2), 32));
}

TEST(PlasmaBitVectorDomains, MemoryReductionUsesLittleEndianOverlaps) {
  TestIR ir;
  BitVectorMemoryEqualityDomain domain(BitVectorMemoryEndianness::Little);
  auto state = domain.top();

  BitVectorMemoryConstraint source;
  source.value = ir.value;
  source.address.terms[ir.result] = 1;
  source.bitWidth = 32;
  state.first.addConstraint(source);

  BitVectorMemoryConstraint target;
  target.value = ir.result;
  target.address.terms[ir.result] = 1;
  target.address.constant = 2;
  target.bitWidth = 16;
  state.first.addConstraint(target);

  LinearExpression known = bitvector_detail::valueExpression(ir.value);
  known.constant = known.constant - Integer::unsignedValue(0x1234);
  state.second.addEquality(known, 32);
  state = domain.reduce(std::move(state));

  ASSERT_FALSE(domain.isBottom(state));
  EXPECT_FALSE(state.first.byteFacts().empty());
  auto value =
      BitVectorEqualityDomain::constantValue(state.second, ir.result, 16);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 0u);
}

TEST(PlasmaBitVectorDomains, MemoryReductionHonorsBigEndian) {
  TestIR ir;
  BitVectorMemoryEqualityDomain domain(BitVectorMemoryEndianness::Big);
  auto state = domain.top();
  BitVectorMemoryConstraint source;
  source.value = ir.value;
  source.address.terms[ir.result] = 1;
  source.bitWidth = 32;
  state.first.addConstraint(source);
  BitVectorMemoryConstraint target;
  target.value = ir.result;
  target.address.terms[ir.result] = 1;
  target.address.constant = 2;
  target.bitWidth = 16;
  state.first.addConstraint(target);
  LinearExpression known = bitvector_detail::valueExpression(ir.value);
  known.constant = known.constant - Integer::unsignedValue(0x1234);
  state.second.addEquality(known, 32);
  state = domain.reduce(std::move(state));
  ASSERT_FALSE(domain.isBottom(state));
  auto value =
      BitVectorEqualityDomain::constantValue(state.second, ir.result, 16);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 0x1234u);
}

TEST(PlasmaBitVectorDomains, StoreLoadReductionUsesLatestFunctionalWrite) {
  llvm::LLVMContext context;
  llvm::Module module("store-load", context);
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "store_load", module);
  auto *block = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(block);
  auto *slot = builder.CreateAlloca(llvm::Type::getInt8Ty(context));
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 42), slot);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 99), slot);
  auto *load = builder.CreateLoad(llvm::Type::getInt8Ty(context), slot);
  builder.CreateRetVoid();

  BitVectorMemoryEqualityDomain domain;
  auto state = domain.post(Transition::makeEdge(1, block, block), domain.top());
  state = domain.reduce(std::move(state));
  auto value = BitVectorEqualityDomain::constantValue(state.second, load, 8);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 99u);
}

TEST(PlasmaBitVectorDomains, BVIReductionSoundOnTwoAdicAndHandlesSubtraction) {
  llvm::LLVMContext context;
  llvm::Module module("bvi-sound", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8, i8}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);

  BitVectorInequalityDomain bvi;

  // 1) Soundness: 2*x = 0 (mod 256) allows x = 0 and x = 128.
  // Reduction MUST NOT narrow x to [0, 0].
  auto st2x = bvi.top();
  LinearExpression twoX;
  twoX.terms[x] = 2;
  st2x.first.addEquality(twoX, 8);
  st2x = bvi.reduce(std::move(st2x));
  ASSERT_FALSE(bvi.isBottom(st2x));
  EXPECT_TRUE(st2x.second.getRange(x).contains(llvm::APInt(8, 128)));
  EXPECT_TRUE(st2x.second.getRange(x).contains(llvm::APInt(8, 0)));

  // 2) Subtraction / negative coefficient: y = x + 1, y in [5, 10] => x in [4, 9].
  auto stSub = bvi.top();
  LinearExpression eq;
  eq.terms[y] = 1;
  eq.terms[x] = -1;
  eq.constant = -1;
  stSub.first.addEquality(eq, 8);
  stSub.second.set(y, Interval{5, 10, false});
  stSub = bvi.reduce(std::move(stSub));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(stSub.second, x),
            (Interval{4, 9, false}));

  // 3) Negative variable coefficient: x + y = 10, y in [2, 4] => x in [6, 8].
  auto stNeg = bvi.top();
  LinearExpression sum10;
  sum10.terms[x] = 1;
  sum10.terms[y] = 1;
  sum10.constant = -10;
  stNeg.first.addEquality(sum10, 8);
  stNeg.second.set(y, Interval{2, 4, false});
  stNeg = bvi.reduce(std::move(stNeg));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(stNeg.second, x),
            (Interval{6, 8, false}));
}

TEST(PlasmaBitVectorDomains, BVIReductionMatchesTR1789Example7AndSignednessViews) {
  // TR-1789 Example 7: 4-bit x, y; view constraints s1 = 2x + 2y, s2 = x + y;
  // I = {s1 in [4, 9], s2 in [3, 5]}. Alg. 2 projects E onto {s1, s2} =>
  // {s1 = 2*s2}, evaluates [[2*s2]](I) = [6, 10], and order-independent
  // congruence tightening (`s1 == 0 (mod 2)`) sharpens [6, 9] to [6, 8].
  llvm::LLVMContext context;
  llvm::Module module("tr1789-ex7", context);
  auto *i4 = llvm::IntegerType::get(context, 4);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i4, i4}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);

  BitVectorInequalityDomain bvi;
  LinearExpression expr1;
  expr1.terms[x] = 2;
  expr1.terms[y] = 2;
  LinearExpression expr2;
  expr2.terms[x] = 1;
  expr2.terms[y] = 1;
  const llvm::Value *s1 = bvi.addAffineView("s1", i4, expr1);
  const llvm::Value *s2 = bvi.addAffineView("s2", i4, expr2);
  bvi.setRestrictRightToViewVars(true);

  // TR-1789 Principle 2: C_s ↓_{x, y} = ⊤.
  EXPECT_TRUE(bvi.isAcceptableViewConstraint({x, y}));
  EXPECT_TRUE(bvi.isTop(bvi.top()));

  auto st = bvi.top();
  st.second.set(s1, Interval{4, 9, false});
  st.second.set(s2, Interval{3, 5, false});
  st = bvi.reduce(std::move(st));
  ASSERT_FALSE(bvi.isBottom(st));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(st.second, s1),
            (Interval{6, 8, false}));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(st.second, s2),
            (Interval{3, 5, false}));

  // Verify pointer-order invariance by registering s2 before s1.
  BitVectorInequalityDomain bviSwapped;
  const llvm::Value *s2b = bviSwapped.addAffineView("s2b", i4, expr2);
  const llvm::Value *s1b = bviSwapped.addAffineView("s1b", i4, expr1);
  bviSwapped.setRestrictRightToViewVars(true);
  auto stSwapped = bviSwapped.top();
  stSwapped.second.set(s1b, Interval{4, 9, false});
  stSwapped.second.set(s2b, Interval{3, 5, false});
  stSwapped = bviSwapped.reduce(std::move(stSwapped));
  ASSERT_FALSE(bviSwapped.isBottom(stSwapped));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(stSwapped.second, s1b),
            (Interval{6, 8, false}));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(stSwapped.second, s2b),
            (Interval{3, 5, false}));

  // TR-1789 Section 7 signedness view heuristic: s1 = r, s2 = r + 2^(w-1).
  BitVectorInequalityDomain bviSigned;
  auto [vu, vs] = bviSigned.addSignednessViews(x);
  EXPECT_TRUE(bviSigned.isAcceptableViewConstraint({x}));
  auto stS = bviSigned.top();
  // x in signed [-3, -1] == unsigned [13, 15] => vs = x + 8 in [5, 7] (<= 8).
  stS.second.set(vu, Interval{13, 15, false});
  stS = bviSigned.reduce(std::move(stS));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(stS.second, vs),
            (Interval{5, 7, false}));
}

TEST(PlasmaBitVectorDomains, SymbolicAbstractionMatchesTR1789Examples6And7AndFig2) {
  llvm::LLVMContext context;
  llvm::Module module("tr1789-symabs", context);
  auto *i4 = llvm::IntegerType::get(context, 4);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                       {i4, i4, i4, i4, i32, i32, i32, i32, i32,
                                        i32},
                                       false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);
  auto *s1 = fn->getArg(2);
  auto *s2 = fn->getArg(3);

  // 1) TR-1789 Example 7 exact semantic reduction via Z3:
  //    s1 = 2x + 2y, s2 = x + y, s1 in [4, 9], s2 in [3, 5]
  //    ==> BEST POSSIBLE reduction: s1 in [6, 8], s2 in [3, 4]!
  {
    z3::context zctx;
    BitVectorSymbolicContext sctx(zctx, 32);
    BitVectorInequalityDomain::State st;
    LinearExpression e1;
    e1.terms[s1] = 1;
    e1.terms[x] = -2;
    e1.terms[y] = -2;
    LinearExpression e2;
    e2.terms[s2] = 1;
    e2.terms[x] = -1;
    e2.terms[y] = -1;
    st.first.addEquality(e1, 4);
    st.first.addEquality(e2, 4);
    st.second.set(s1, Interval{4, 9, false});
    st.second.set(s2, Interval{3, 5, false});

    auto best = BitVectorSymbolicAbstraction::semanticReduceBVI(
        sctx, st, {x, y, s1, s2}, 4, {s1, s2});
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(best.second, s1),
              (Interval{6, 8, false}));
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(best.second, s2),
              (Interval{3, 4, false}));
  }

  // 2) TR-1789 Example 6 exact semantic reduction via Z3 (little-endian):
  //    u1 = mm[r], u2 = mm[r+2], u3 = mm[r+4], u1 = 0, u3 = 0 ==> u2 = 0!
  {
    auto *r = fn->getArg(4);
    auto *u1 = fn->getArg(5);
    auto *u2 = fn->getArg(6);
    auto *u3 = fn->getArg(7);
    z3::context zctx;
    BitVectorSymbolicContext sctx(zctx, 32);
    BitVectorMemoryEqualityDomain::State st;
    LinearExpression r0 = bitvector_detail::valueExpression(r);
    LinearExpression r2 = r0;
    r2.constant = 2;
    LinearExpression r4 = r0;
    r4.constant = 4;
    st.first.addConstraint({u1, r0, 32});
    st.first.addConstraint({u2, r2, 32});
    st.first.addConstraint({u3, r4, 32});
    st.second.addEquality(bitvector_detail::valueExpression(u1), 32);
    st.second.addEquality(bitvector_detail::valueExpression(u3), 32);

    auto best = BitVectorSymbolicAbstraction::semanticReduceBVME(
        sctx, st, {r, u1, u2, u3}, 32, BitVectorMemoryEndianness::Little);
    auto u2Val = BitVectorEqualityDomain::constantValue(best.second, u2, 32);
    ASSERT_TRUE(u2Val.has_value());
    EXPECT_EQ(*u2Val, 0u);
  }

  // 3) TR-1789 Fig. 2 synthesis in BVMI:
  //    mov ecx, [ebp-4]; add ecx, eax; cmp ecx, 10; ja L (not taken); xor ecx, ecx
  //    View constraints: u = mm[ebp-4], s = u + eax.
  //    Synthesized BVMI invariant: u = mm[ebp-4] /\ s = u + eax /\ ecx = 0 /\ s in [0, 10].
  {
    auto *eax = fn->getArg(4);
    auto *ecx = fn->getArg(5);
    auto *ebp = fn->getArg(6);
    auto *u = fn->getArg(7);
    auto *s = fn->getArg(8);
    z3::context zctx;
    BitVectorSymbolicContext sctx(zctx, 32);
    z3::expr zEax = sctx.exprFor(eax, 32);
    z3::expr zEcx = sctx.exprFor(ecx, 32);
    z3::expr zEbp = sctx.exprFor(ebp, 32);
    z3::expr ecxMid = sctx.readMemory(sctx.memoryArray(),
                                      zEbp - zctx.bv_val(4, 32), 32,
                                      BitVectorMemoryEndianness::Little) +
                      zEax;
    z3::expr phi =
        z3::ule(ecxMid, zctx.bv_val(10, 32)) && (zEcx == zctx.bv_val(0, 32));

    LinearExpression ebpMinus4 = bitvector_detail::valueExpression(ebp);
    ebpMinus4.constant = -4;
    std::vector<BitVectorMemoryConstraint> memViews = {{u, ebpMinus4, 32}};
    BitVectorEqualityState affineViews;
    LinearExpression sEq; // s - u - eax = 0
    sEq.terms[s] = 1;
    sEq.terms[u] = -1;
    sEq.terms[eax] = -1;
    affineViews.addEquality(sEq, 32);

    auto bvmiState = BitVectorSymbolicAbstraction::alphaHatBVMI(
        sctx, phi, {eax, ecx, ebp, u, s}, 32, {s}, memViews, affineViews,
        BitVectorMemoryEndianness::Little);
    ASSERT_FALSE(bvmiState.first.first.isBottom());
    ASSERT_FALSE(bvmiState.first.second.isBottom());
    ASSERT_FALSE(bvmiState.second.isBottom());
    EXPECT_TRUE(BitVectorMemoryDomain::query(bvmiState.first.first, u).has_value());
    EXPECT_TRUE(BitVectorEqualityDomain::implies(bvmiState.first.second, sEq, 32));
    auto ecxVal =
        BitVectorEqualityDomain::constantValue(bvmiState.first.second, ecx, 32);
    ASSERT_TRUE(ecxVal.has_value());
    EXPECT_EQ(*ecxVal, 0u);
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(bvmiState.second, s),
              (Interval{0, 10, false}));
  }

  // 4) TR-1789 Section 6: Transition-relation transformer synthesis in BVI
  //    over pre/post vocabulary {x, x', s}: phi := (x <=_u 5 /\ x' = x + 1)
  //    with view s = x' - x => synthesizes {x' - x = 1, s = 1, x in [0, 5], x' in [1, 6]}.
  {
    auto *xPre = fn->getArg(0);
    auto *xPost = fn->getArg(1);
    auto *sView = fn->getArg(2);
    z3::context zctx;
    BitVectorSymbolicContext sctx(zctx, 32);
    z3::expr zx = sctx.exprFor(xPre, 4);
    z3::expr zxp = sctx.exprFor(xPost, 4);
    z3::expr phi = z3::ule(zx, zctx.bv_val(5, 4)) &&
                   (zxp == zx + zctx.bv_val(1, 4));
    BitVectorEqualityState viewC;
    LinearExpression sEq; // s - x' + x = 0
    sEq.terms[sView] = 1;
    sEq.terms[xPost] = -1;
    sEq.terms[xPre] = 1;
    viewC.addEquality(sEq, 4);

    auto tx = BitVectorSymbolicAbstraction::alphaHatBVI(
        sctx, phi, {xPre, xPost, sView}, 4, {xPre, xPost, sView}, viewC);
    EXPECT_TRUE(BitVectorEqualityDomain::implies(tx.first, sEq, 4));
    auto sConst = BitVectorEqualityDomain::constantValue(tx.first, sView, 4);
    ASSERT_TRUE(sConst.has_value());
    EXPECT_EQ(*sConst, 1u);
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(tx.second, xPre),
              (Interval{0, 5, false}));
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(tx.second, xPost),
              (Interval{1, 6, false}));
  }
}

TEST(PlasmaBitVectorDomains, ExhaustiveFourBitAddAndSubTransfer) {
  llvm::LLVMContext context;
  llvm::Module module("exhaustive-four-bit", context);
  auto *i4 = llvm::IntegerType::get(context, 4);
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "f", module);
  auto *block = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(block);
  auto *slotX = builder.CreateAlloca(i4);
  auto *slotY = builder.CreateAlloca(i4);
  auto *x = builder.CreateLoad(i4, slotX, "x");
  auto *y = builder.CreateLoad(i4, slotY, "y");
  auto *sum = builder.CreateAdd(x, y, "sum");
  auto *difference = builder.CreateSub(x, y, "difference");
  builder.CreateRetVoid();
  const auto transition = Transition::makeEdge(1, block, block);
  BitVectorIntervalDomain domain;
  for (unsigned lhs = 0; lhs < 16; ++lhs) {
    for (unsigned rhs = 0; rhs < 16; ++rhs) {
      auto state = domain.top();
      state.set(x, Interval::point(lhs));
      state.set(y, Interval::point(rhs));
      // Use direct instruction range transfer (loads in `block` are freshly
      // havoced by `post` for loop soundness; test add/sub segment starting at
      // `sum`).
      auto seg = Transition::makeEdge(1, block, nullptr, 0, 1,
                                      llvm::cast<llvm::Instruction>(sum),
                                      nullptr);
      auto out = domain.post(seg, state);
      EXPECT_EQ(BitVectorIntervalDomain::queryInterval(out, sum),
                Interval::point((lhs + rhs) & 15));
      EXPECT_EQ(BitVectorIntervalDomain::queryInterval(out, difference),
                Interval::point((lhs - rhs) & 15));
    }
  }
}

TEST(PlasmaBitVectorDomains, ViewProductConstraintMeetEnforcesIntegrity) {
  using Product =
      ViewProductDomain<BitVectorEqualityDomain, BitVectorIntervalDomain>;
  Product product(BitVectorEqualityDomain(), BitVectorIntervalDomain(), {}, {},
                  [](BitVectorEqualityState &, BitVectorIntervalState &state) {
                    return !state.isBottom();
                  });
  EXPECT_FALSE(product.isBottom(product.top()));
  Product contradictory(
      BitVectorEqualityDomain(), BitVectorIntervalDomain(), {}, {},
      [](BitVectorEqualityState &, BitVectorIntervalState &state) {
        state.setBottom(true);
        return false;
      });
  EXPECT_TRUE(contradictory.isBottom(contradictory.top()));
}

TEST(PlasmaBitVectorDomains, ViewProductIntegrityAndReturnReduce) {
  using Product =
      ViewProductDomain<BitVectorEqualityDomain, BitVectorIntervalDomain>;
  Product product(BitVectorEqualityDomain(), BitVectorIntervalDomain(), {},
                  [](const auto &, const auto &) { return false; });
  EXPECT_TRUE(product.isBottom(product.top()));
}

TEST(PlasmaBitVectorDomains, CrossWidthHowellEntailmentContradictionAndProjection) {
  llvm::LLVMContext context;
  llvm::Module module("cross-width-howell", context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                       {i32, i32, i32}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);
  auto *z = fn->getArg(2);
  BitVectorEqualityDomain eqDom;

  // 1) 2^24 * x = 0 (mod 2^32) MUST entail x = 0 (mod 2^8) and constantValue=0.
  BitVectorEqualityState s1;
  LinearExpression shifted;
  shifted.terms[x] = Integer::unsignedValue(uint64_t{1} << 24);
  s1.addEquality(shifted, 32);
  EXPECT_TRUE(BitVectorEqualityDomain::implies(
      s1, bitvector_detail::valueExpression(x), 8));
  auto c8 = BitVectorEqualityDomain::constantValue(s1, x, 8);
  ASSERT_TRUE(c8.has_value());
  EXPECT_EQ(*c8, 0u);
  EXPECT_FALSE(BitVectorEqualityDomain::constantValue(s1, x, 32).has_value());

  // 2) Cross-width contradiction: x = 0 (mod 2^8) /\ x = 1 (mod 2^32) ==> bot.
  BitVectorEqualityState contra;
  contra.addEquality(bitvector_detail::valueExpression(x), 8);
  LinearExpression xEq1 = bitvector_detail::valueExpression(x);
  xEq1.constant = -1;
  contra.addEquality(xEq1, 32);
  EXPECT_TRUE(eqDom.isBottom(contra));

  // 3) Cross-width projection: x = y (mod 2^32) /\ y = z (mod 2^8); forget(y)
  //    MUST preserve x = z (mod 2^8).
  BitVectorEqualityState proj;
  proj.addEquality(bitvector_detail::equalityForValues(x, y), 32);
  proj.addEquality(bitvector_detail::equalityForValues(y, z), 8);
  proj.forget(y);
  EXPECT_FALSE(eqDom.isBottom(proj));
  EXPECT_TRUE(BitVectorEqualityDomain::implies(
      proj, bitvector_detail::equalityForValues(x, z), 8));

  // 4) Cross-width join: join({x = 0 mod 2^32}, {x = 0 mod 2^8}) entails
  //    x = 0 (mod 2^8) and NOT x = 0 (mod 2^32).
  BitVectorEqualityState a32, b8;
  a32.addEquality(bitvector_detail::valueExpression(x), 32);
  b8.addEquality(bitvector_detail::valueExpression(x), 8);
  auto j = eqDom.join(a32, b8);
  EXPECT_TRUE(BitVectorEqualityDomain::implies(
      j, bitvector_detail::valueExpression(x), 8));
  EXPECT_FALSE(BitVectorEqualityDomain::implies(
      j, bitvector_detail::valueExpression(x), 32));
}

TEST(PlasmaBitVectorDomains,
     BVIReverseSingletonCongruenceModularOverlapAndSymbolicStorePreservation) {
  llvm::LLVMContext context;
  llvm::Module module("bvi-pass2", context);
  auto *i4 = llvm::IntegerType::get(context, 4);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *pTy = llvm::PointerType::get(i32, 0);
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                       {i4, i4, pTy, i32, i32}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "f", module);
  auto *x4 = fn->getArg(0);
  auto *y4 = fn->getArg(1);
  auto *ptr = fn->getArg(2);
  auto *u1 = fn->getArg(3);
  auto *u2 = fn->getArg(4);

  // 1) Reverse I -> E singleton propagation: y4 = x4 + 1 in E, x4 in [5, 5] in I
  //    => E learns x4 = 5 and y4 = 6, I learns y4 = [6, 6].
  BitVectorInequalityDomain bvi;
  auto st = bvi.top();
  LinearExpression yEqXPlus1;
  yEqXPlus1.terms[y4] = 1;
  yEqXPlus1.terms[x4] = -1;
  yEqXPlus1.constant = -1;
  st.first.addEquality(yEqXPlus1, 4);
  st.second.set(x4, Interval::point(5));
  st = bvi.reduce(std::move(st));
  ASSERT_FALSE(bvi.isBottom(st));
  EXPECT_EQ(BitVectorEqualityDomain::constantValue(st.first, x4, 4),
            std::optional<uint64_t>(5u));
  EXPECT_EQ(BitVectorEqualityDomain::constantValue(st.first, y4, 4),
            std::optional<uint64_t>(6u));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(st.second, y4),
            Interval::point(6));

  // 2) Single-variable zero-divisor congruence in BVI:
  //    2*x4 = 0 (mod 16) <=> x4 in {0, 8}.
  //    With x4 in [1, 7] => bottom; with x4 in [1, 9] => tightened to [8, 8].
  auto stEmpty = bvi.top();
  LinearExpression twoX;
  twoX.terms[x4] = 2;
  stEmpty.first.addEquality(twoX, 4);
  stEmpty.second.set(x4, Interval{1, 7, false});
  stEmpty = bvi.reduce(std::move(stEmpty));
  EXPECT_TRUE(bvi.isBottom(stEmpty));

  auto stTight = bvi.top();
  stTight.first.addEquality(twoX, 4);
  stTight.second.set(x4, Interval{1, 9, false});
  stTight = bvi.reduce(std::move(stTight));
  ASSERT_FALSE(bvi.isBottom(stTight));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(stTight.second, x4),
            Interval::point(8));

  // 3) Modular mayOverlap at 32-bit address width: offset 0 and offset 2^32
  //    wrap to the same 32-bit address and MUST report overlap.
  LinearExpression a0 = bitvector_detail::valueExpression(ptr);
  LinearExpression aWrap = a0;
  aWrap.constant = Integer::unsignedValue(uint64_t{1} << 32);
  EXPECT_TRUE(bitvector_detail::mayOverlap(a0, 32, aWrap, 32, 32));
  LinearExpression a4 = a0;
  a4.constant = 4;
  EXPECT_FALSE(bitvector_detail::mayOverlap(a0, 32, a4, 32, 32));

  // 4) Big-Endian partial low-byte prefix reconstruction in BVME:
  //    32-bit word at ptr has LSB at ptr+3; knowing mm[ptr+3] = 0xAB implies
  //    u1 == 0xAB (mod 2^8).
  BitVectorMemoryEqualityDomain bvmeBE(BitVectorMemoryEndianness::Big);
  auto stBE = bvmeBE.top();
  stBE.first.addConstraint({u1, a0, 32});
  stBE.first.addByteFact({a0, 3, 0xAB});
  stBE = bvmeBE.reduce(std::move(stBE));
  ASSERT_FALSE(bvmeBE.isBottom(stBE));
  EXPECT_EQ(BitVectorEqualityDomain::constantValue(stBE.second, u1, 8),
            std::optional<uint64_t>(0xABu));

  // 5) BVMI enforces inner BVME view constraints (`addMemoryView`) during reduce.
  BitVectorMemoryInequalityDomain bvmi;
  const llvm::Value *mv = bvmi.addMemoryView("mv", i32, a0);
  ASSERT_NE(mv, nullptr);
  auto stBVMI = bvmi.top();
  stBVMI.first.first.addStore({a0, LinearExpression{42}, 32});
  stBVMI = bvmi.reduce(std::move(stBVMI));
  ASSERT_FALSE(bvmi.isBottom(stBVMI));
  EXPECT_EQ(BitVectorEqualityDomain::constantValue(stBVMI.first.second, mv, 32),
            std::optional<uint64_t>(42u));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(stBVMI.second, mv),
            Interval::point(42));

  // 6) semanticReduceBVME preserves entailed stores and byte facts.
  z3::context zctx;
  BitVectorSymbolicContext sctx(zctx, 32);
  BitVectorMemoryEqualityDomain bvmeLE;
  auto stStore = bvmeLE.top();
  stStore.first.addStore({a0, LinearExpression{0x11223344}, 32});
  stStore.first.addConstraint({u2, a0, 32});
  stStore = bvmeLE.reduce(std::move(stStore));
  auto semRed = BitVectorSymbolicAbstraction::semanticReduceBVME(
      sctx, stStore, {ptr, u2}, 32, BitVectorMemoryEndianness::Little);
  ASSERT_FALSE(bvmeLE.isBottom(semRed));
  EXPECT_FALSE(semRed.first.stores().empty());
  EXPECT_EQ(BitVectorEqualityDomain::constantValue(semRed.second, u2, 32),
            std::optional<uint64_t>(0x11223344u));

  // 7) UndefValue / PoisonValue soundness in E and I:
  //    sub undef, undef / xor undef, undef MUST NOT become 0 in E, and
  //    icmp ne undef, undef MUST NOT become bottom in I.
  {
    auto *uBB = llvm::BasicBlock::Create(context, "undef_entry", fn);
    auto *uSub = llvm::BinaryOperator::CreateSub(
        llvm::UndefValue::get(i32), llvm::UndefValue::get(i32), "usub", uBB);
    auto *uXor = llvm::BinaryOperator::CreateXor(
        llvm::UndefValue::get(i32), llvm::UndefValue::get(i32), "uxor", uBB);
    auto *uCmp = new llvm::ICmpInst(*uBB, llvm::CmpInst::ICMP_NE,
                                    llvm::UndefValue::get(i32),
                                    llvm::UndefValue::get(i32), "ucmp");
    llvm::ReturnInst::Create(context, uBB);

    BitVectorEqualityDomain eqDom;
    auto eqAfter =
        eqDom.post(Transition::makeEdge(1, uBB, nullptr), eqDom.top());
    EXPECT_FALSE(BitVectorEqualityDomain::constantValue(eqAfter, uSub, 32)
                     .has_value());
    EXPECT_FALSE(BitVectorEqualityDomain::constantValue(eqAfter, uXor, 32)
                     .has_value());

    BitVectorIntervalDomain ivDom;
    auto ivAfter = ivDom.assumeCondition(ivDom.top(), uCmp, true);
    EXPECT_FALSE(ivDom.isBottom(ivAfter));
  }
}

} // namespace
