#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Core/ProductDomain.h"
#include "Verification/Plasma/Domain/Core/ReducedProductDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {
GaugeValue exactGauge(uintptr_t counter, int64_t coefficient, int64_t constant) {
  auto value = GaugeValue::point(constant);
  value.lb.coeffs[counter] = coefficient;
  value.ub.coeffs[counter] = coefficient;
  return value;
}

TEST(PlasmaProductReductionParity, DiscoversScalarsMaterializedThroughOrigins) {
  LLVMContext context;
  std::string ir = "define void @f(";
  for (unsigned i = 0; i <= 24; ++i) {
    if (i)
      ir += ", ";
    ir += "i16 %v" + std::to_string(i);
  }
  ir += ") { ret void }";
  auto module = parseModuleChecked(context, ir, "ProductOriginDiscovery");
  auto *function = module->getFunction("f");
  WrappedIntervalDomain numeric;
  CongruenceDomain modular;
  using Product = ReducedNumericCongruenceDomain<WrappedIntervalDomain>;
  Product product(numeric, modular);
  auto state = product.top();
  for (unsigned i = 1; i <= 24; ++i)
    state.first.setOrigin(function->getArg(i), {function->getArg(i - 1), 1});
  state.first.set(function->getArg(24), WrappedInterval::makeRange(0, 100, 16));
  state.second.set(function->getArg(24), Congruence::constant(24));
  ASSERT_FALSE(state.first.get(function->getArg(0)).has_value());
  auto reduced = product.reduceWithStatus(state);
  EXPECT_EQ(reduced.status, Product::ReductionStatus::FixedPoint);
  for (unsigned i = 0; i <= 24; ++i) {
    EXPECT_EQ(numeric.queryInterval(reduced.state.first, function->getArg(i)),
              Interval::point(i));
    EXPECT_EQ(modular.queryCongruence(reduced.state.second, function->getArg(i)),
              Congruence::constant(i));
  }
}

TEST(PlasmaProductReductionParity, RevisitsIndirectOctagonClosureChanges) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y) { ret void }", "ProductClosure");
  auto *function = module->getFunction("f");
  auto *x = function->getArg(0), *y = function->getArg(1);
  OctagonDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<OctagonDomain> product(numeric, modular);
  auto state = product.top();
  LinearExpression relation;
  relation.terms[x] = 1;
  relation.terms[y] = -1;
  relation.constant = -1;
  numeric.addConstraints(state.first, {{relation, LinearRelation::Equal}});
  numeric.refineInterval(state.first, y, {0, 10, false});
  state.second.set(x, Congruence::constant(4));
  auto reduced = product.reduceWithStatus(state);
  EXPECT_EQ(reduced.status, decltype(product)::ReductionStatus::FixedPoint);
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, y),
            Congruence::constant(3));
  state.second.set(y, Congruence::create(2, 0));
  reduced = product.reduceWithStatus(state);
  EXPECT_EQ(reduced.status, decltype(product)::ReductionStatus::Bottom);
  EXPECT_TRUE(product.isBottom(reduced.state));
}

TEST(PlasmaProductReductionParity, DiscoversMatrixOnlyOctagonMemory) {
  OctagonDomain numeric;
  CongruenceDomain modular;
  using Product = ReducedNumericCongruenceDomain<OctagonDomain>;
  Product product(numeric, modular);
  const RegionKey cell{41, 0, 4, false};
  OctagonMatrix matrix(1);
  matrix.set(0, 1, -10);
  matrix.set(1, 0, 10);
  matrix.strongClosureInPlace();
  auto state = product.top();
  state.first = OctagonState({}, {{cell, 0}}, matrix, false, true);
  ASSERT_TRUE(state.first.regionMemory().empty());
  const auto untouched = product.reduceWithStatus(state, 0);
  EXPECT_EQ(untouched.status, Product::ReductionStatus::BudgetExhausted);
  EXPECT_EQ(untouched.state, state);
  const auto reduced = product.reduceWithStatus(state);
  EXPECT_EQ(reduced.status, Product::ReductionStatus::FixedPoint);
  EXPECT_EQ(reduced.state.second.regionMemory().lookup(cell),
            Congruence::constant(5));
  EXPECT_EQ(numeric.queryRegionMemory(reduced.state.first, cell),
            Interval::point(5));
  EXPECT_EQ(product.reduceWithStatus(reduced.state).state, reduced.state);
}

TEST(PlasmaProductReductionParity, OctagonMemoryRevisitsScalarsAndDependentCells) {
  LLVMContext context;
  auto module = parseModuleChecked(context,
      "define void @f(i32 %x) { ret void }", "ProductRelationalMemory");
  const auto *x = module->getFunction("f")->getArg(0);
  OctagonDomain numeric;
  CongruenceDomain modular;
  using Product = ReducedNumericCongruenceDomain<OctagonDomain>;
  Product product(numeric, modular);
  const RegionKey dependent{43, 0, 4, false}, constrained{45, 0, 4, false};
  OctagonMatrix matrix(3);
  matrix.set(0, 1, 0);  // 0 <= x <= 10.
  matrix.set(1, 0, 20);
  matrix.set(0, 2, 0);  // x == dependent == constrained.
  matrix.set(2, 0, 0);
  matrix.set(0, 4, 0);
  matrix.set(4, 0, 0);
  matrix.strongClosureInPlace();
  auto state = product.top();
  state.first = OctagonState({{x, 0}}, {{dependent, 1}, {constrained, 2}},
                             matrix, false, true);
  state.second.regionMemory().strongUpdate(constrained, Congruence::constant(5));
  ASSERT_TRUE(state.first.regionMemory().empty());
  const auto reduced = product.reduceWithStatus(state);
  ASSERT_EQ(reduced.status, Product::ReductionStatus::FixedPoint);
  EXPECT_EQ(numeric.queryInterval(reduced.state.first, x), Interval::point(5));
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, x),
            Congruence::constant(5));
  EXPECT_EQ(reduced.state.second.regionMemory().lookup(dependent),
            Congruence::constant(5));
  EXPECT_EQ(numeric.queryRegionMemory(reduced.state.first, dependent),
            Interval::point(5));
  // The dependent cell is visited before the higher-ID constrained cell, so
  // discovering this contradiction requires revisiting indirect DBM changes.
  state.second.regionMemory().strongUpdate(dependent, Congruence::create(2, 0));
  const auto contradiction = product.reduceWithStatus(state);
  EXPECT_EQ(contradiction.status, Product::ReductionStatus::Bottom);
  EXPECT_TRUE(product.isBottom(contradiction.state));
}

TEST(PlasmaProductReductionParity, OctagonSummaryFactsPropagateIntoTheMatrix) {
  LLVMContext context;
  auto module = parseModuleChecked(context,
      "define void @f(i32 %x) { ret void }", "ProductSummaryMatrix");
  const auto *x = module->getFunction("f")->getArg(0);
  const RegionKey cell{47, 0, 4, false};
  OctagonMatrix matrix(2);
  matrix.set(0, 2, 0);
  matrix.set(2, 0, 0);
  matrix.strongClosureInPlace();
  OctagonDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<OctagonDomain> product(numeric, modular);
  auto state = product.top();
  state.first = OctagonState({{x, 0}}, {{cell, 1}}, matrix, false, true);
  state.first.regionMemory().setSmashed(47, Interval::point(7), 4);
  EXPECT_TRUE(numeric.queryInterval(state.first, x).isTop());
  const auto reduced = product.reduceWithStatus(state);
  EXPECT_EQ(reduced.status, decltype(product)::ReductionStatus::FixedPoint);
  EXPECT_EQ(numeric.queryInterval(reduced.state.first, x), Interval::point(7));
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, x),
            Congruence::constant(7));
}

TEST(PlasmaProductReductionParity, TypedSummariesDoNotConstrainUnalignedCells) {
  IntervalDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<IntervalDomain> product(numeric, modular);
  auto state = product.top();
  const RegionKey unaligned{49, 1, 4, false}, unknown{49, -1, 4, true};
  const Interval input{0, 100, false};
  auto meet = [](const Interval &a, const Interval &b) { return a.intersect(b); };
  state.first.regionMemory().refineCellWithFn(unaligned, input, meet);
  state.first.regionMemory().refineCellWithFn(unknown, input, meet);
  state.second.regionMemory().setSmashed(49, Congruence::constant(7), 4);
  const auto reduced = product.reduceWithStatus(state);
  EXPECT_EQ(reduced.status, decltype(product)::ReductionStatus::FixedPoint);
  EXPECT_EQ(reduced.state.first.regionMemory().lookup(unaligned), input);
  EXPECT_EQ(reduced.state.first.regionMemory().lookup(unknown), input);
  EXPECT_TRUE(reduced.state.second.regionMemory().lookup(unaligned).isTop());
  EXPECT_TRUE(reduced.state.second.regionMemory().lookup(unknown).isTop());
  EXPECT_EQ(reduced.state.first.regionMemory().lookupSmashed(49, 4),
            Interval::point(7));
}

TEST(PlasmaProductReductionParity, SeparatesWidthsAndPreservesOverlappingCells) {
  IntervalDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<IntervalDomain> product(numeric, modular);
  auto state = product.top();
  const RegionKey word{51, 0, 4, false}, wide{51, 0, 8, false};
  state.first.regionMemory().setSmashedConstraint(51, {0, 8, false}, 4);
  // A feasible eight-byte value has two odd four-byte words, e.g. (1, 3).
  const Interval wideRange{0x100000000LL, 0x100000014LL, false};
  const Interval reducedWide{0x100000003LL, 0x100000013LL, false};
  state.first.regionMemory().setSmashedConstraint(51, wideRange, 8);
  state.first.regionMemory().refineCellWithFn(
      word, {2, 4, false}, [](const Interval &a, const Interval &b) {
        return a.intersect(b);
      });
  state.first.regionMemory().refineCellWithFn(
      wide, wideRange, [](const Interval &a, const Interval &b) {
        return a.intersect(b);
      });
  state.second.regionMemory().setSmashedConstraint(51, Congruence::create(2, 1), 4);
  state.second.regionMemory().setSmashedConstraint(51, Congruence::create(4, 3), 8);
  auto reduced = product.reduceWithStatus(state);
  ASSERT_FALSE(product.isBottom(reduced.state));
  EXPECT_EQ(reduced.status, decltype(product)::ReductionStatus::FixedPoint);
  const auto &memory = reduced.state.first.regionMemory();
  EXPECT_EQ(memory.lookupSmashed(51, 4), (Interval{1, 7, false}));
  EXPECT_EQ(memory.lookupSmashed(51, 8), reducedWide);
  EXPECT_EQ(memory.lookup(word), Interval::point(3));
  EXPECT_EQ(memory.lookup(wide), reducedWide);
  EXPECT_EQ(memory.entries().size(), 2u);
  EXPECT_EQ(memory.smashedEntries().size(), 2u);
  // The exact word does not constrain all the other words in the object.
  EXPECT_EQ(reduced.state.second.regionMemory().lookupSmashed(51, 4),
            Congruence::create(2, 1));
  EXPECT_EQ(reduced.state.second.regionMemory().lookup(word),
            Congruence::constant(3));
}

TEST(PlasmaProductReductionParity, SummaryAndCellContradictionsBecomeBottom) {
  IntervalDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<IntervalDomain> product(numeric, modular);
  auto state = product.top();
  state.first.regionMemory().setSmashedConstraint(53, Interval::point(0), 0);
  state.second.regionMemory().setSmashedConstraint(53, Congruence::create(2, 1), 4);
  auto reduced = product.reduceWithStatus(state);
  EXPECT_EQ(reduced.status, decltype(product)::ReductionStatus::Bottom);
  EXPECT_TRUE(product.isBottom(reduced.state));

  state = product.top();
  state.first.regionMemory().setSmashedConstraint(53, {0, 2, false}, 4);
  state.second.regionMemory().strongUpdate({53, 8, 4, false},
                                          Congruence::constant(7));
  EXPECT_TRUE(product.isBottom(product.reduceWithStatus(state).state));
}

TEST(PlasmaProductReductionParity, GaugeMemoryRefinesSharedCountersSymbolically) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x) { ret void }", "ProductGaugeMemory");
  auto *x = module->getFunction("f")->getArg(0);
  GaugeDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<GaugeDomain> product(numeric, modular);
  auto state = product.top();
  const RegionKey constrained{57, 0, 4, false}, dependent{59, 0, 4, false};
  state.first.setCounterBound(61, {0, 20, false});
  state.first.set(x, exactGauge(61, 3, 2));
  state.first.regionMemory().strongUpdate(constrained, exactGauge(61, 2, 1));
  state.first.regionMemory().strongUpdate(dependent, exactGauge(61, 4, 0));
  state.second.regionMemory().strongUpdate(constrained, Congruence::constant(9));
  auto reduced = product.reduceWithStatus(state);
  ASSERT_FALSE(product.isBottom(reduced.state));
  EXPECT_EQ(reduced.status, decltype(product)::ReductionStatus::FixedPoint);
  EXPECT_EQ(reduced.state.first.getCounterBound(61), Interval::point(4));
  EXPECT_EQ(reduced.state.first.regionMemory().lookup(constrained),
            exactGauge(61, 2, 1));
  EXPECT_EQ(reduced.state.first.regionMemory().lookup(dependent),
            exactGauge(61, 4, 0));
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, x),
            Congruence::constant(14));
  EXPECT_EQ(reduced.state.second.regionMemory().lookup(dependent),
            Congruence::constant(16));
  EXPECT_TRUE(reduced.state.first.values().count(x));
  EXPECT_EQ(reduced.state.first.values().size(), 1u);
}

TEST(PlasmaProductReductionParity, AffineEqualitiesProvideGcdAndSingletonFacts) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i64 %x, i64 %enclosure) { ret void }",
      "ProductAffineCongruences");
  auto *x = module->getFunction("f")->getArg(0);
  auto *enclosure = module->getFunction("f")->getArg(1);
  GaugeDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<GaugeDomain> product(numeric, modular);
  auto state = product.top();
  auto affine = exactGauge(67, 6, 1);
  affine.lb.coeffs[71] = affine.ub.coeffs[71] = 10;
  state.first.set(x, affine);
  state.first.regionMemory().setSmashedConstraint(73, affine, 8);
  auto range = exactGauge(67, 2, 1);
  range.ub.constant = 3;
  state.first.set(enclosure, range);
  EXPECT_EQ(product.queryCongruence(state, x), Congruence::create(2, 1));
  auto reduced = product.reduceWithStatus(state);
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, x),
            Congruence::create(2, 1));
  EXPECT_EQ(reduced.state.second.regionMemory().lookupSmashed(73, 8),
            Congruence::create(2, 1));
  EXPECT_TRUE(modular.queryCongruence(reduced.state.second, enclosure).isTop());

  state.first.setCounterBound(71, Interval::point(2));
  reduced = product.reduceWithStatus(state);
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, x),
            Congruence::create(6, 3));
  EXPECT_EQ(reduced.state.second.regionMemory().lookupSmashed(73, 8),
            Congruence::create(6, 3));
  state.second.set(x, Congruence::create(2, 0));
  EXPECT_TRUE(product.isBottom(product.reduceWithStatus(state).state));
}

TEST(PlasmaProductReductionParity, GaugeSummaryConstraintsReachExactCells) {
  GaugeDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<GaugeDomain> product(numeric, modular);
  auto state = product.top();
  const RegionKey key{79, 0, 4, false};
  state.first.setCounterBound(83, {0, 20, false});
  const auto affine = exactGauge(83, 2, 1);
  state.first.regionMemory().strongUpdate(key, affine);
  state.second.regionMemory().setSmashedConstraint(79, Congruence::constant(9), 4);
  auto reduced = product.reduceWithStatus(state);
  ASSERT_FALSE(product.isBottom(reduced.state));
  EXPECT_EQ(reduced.state.first.getCounterBound(83), Interval::point(4));
  EXPECT_EQ(reduced.state.first.regionMemory().lookup(key), affine);
  EXPECT_EQ(reduced.state.first.regionMemory().lookupSmashed(79, 4),
            GaugeValue::point(9));
  EXPECT_EQ(reduced.state.second.regionMemory().lookup(key),
            Congruence::constant(9));
}

TEST(PlasmaProductReductionParity, JoinNarrowAndPostApplyReduction) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i32 %x) {
      %sum = add nsw i32 %x, 1
      ret void
    })IR", "ProductTransfers");
  auto *function = module->getFunction("f");
  auto *x = function->getArg(0);
  IntervalDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<IntervalDomain> product(numeric, modular);
  auto state = product.top();
  state.first.set(x, {0, 10, false});
  state.second.set(x, Congruence::create(2, 1));
  auto joined = product.join(state, state);
  EXPECT_EQ(numeric.queryInterval(joined.first, x), (Interval{1, 9, false}));
  joined = product.join(product.bottom(), state);
  EXPECT_EQ(numeric.queryInterval(joined.first, x), (Interval{1, 9, false}));
  auto narrowed = product.narrow(product.top(), state);
  EXPECT_EQ(numeric.queryInterval(narrowed.first, x), (Interval{1, 9, false}));
  state.first.set(x, {0, 1, false});
  Transition edge;
  edge.source = &function->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto post = product.post(edge, state);
  EXPECT_EQ(numeric.queryInterval(post.first, &edge.source->front()),
            Interval::point(2));
  EXPECT_EQ(modular.queryCongruence(post.second, &edge.source->front()),
            Congruence::constant(2));
}

TEST(PlasmaProductReductionParity, RawWideningsRemainUnreduced) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x) { ret void }", "ProductWidening");
  auto *x = module->getFunction("f")->getArg(0);
  IntervalDomain numeric;
  CongruenceDomain modular;
  ReducedNumericCongruenceDomain<IntervalDomain> product(numeric, modular);
  auto previous = product.top(), next = product.top();
  previous.first.set(x, {0, 2, false});
  next.first.set(x, {0, 4, false});
  previous.second.set(x, Congruence::create(2, 1));
  next.second.set(x, Congruence::create(2, 1));
  auto widened = product.widen(previous, next);
  EXPECT_EQ(numeric.queryInterval(widened.first, x),
            (Interval{0, std::nullopt, false}));
  auto threshold = product.widenWithThresholds(previous, next, {0, 10});
  EXPECT_EQ(numeric.queryInterval(threshold.first, x), (Interval{0, 10, false}));
  auto reduced = product.reduceWithStatus(widened);
  EXPECT_EQ(numeric.queryInterval(reduced.state.first, x),
            (Interval{1, std::nullopt, false}));
}

TEST(PlasmaProductReductionParity, BudgetExhaustionIsExplicitAndResumable) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x) { ret void }", "ProductBudget");
  auto *x = module->getFunction("f")->getArg(0);
  IntervalDomain numeric;
  CongruenceDomain modular;
  using Product = ReducedNumericCongruenceDomain<IntervalDomain>;
  Product product(numeric, modular);
  auto state = product.top();
  state.first.set(x, {0, 10, false});
  state.second.set(x, Congruence::constant(4));
  auto untouched = product.reduceWithStatus(state, 0);
  EXPECT_EQ(untouched.status, Product::ReductionStatus::BudgetExhausted);
  EXPECT_EQ(untouched.steps, 0u);
  EXPECT_EQ(untouched.state, state);
  auto partial = product.reduceWithStatus(state, 1);
  EXPECT_EQ(partial.status, Product::ReductionStatus::BudgetExhausted);
  EXPECT_EQ(partial.steps, 1u);
  auto completed = product.reduceWithStatus(partial.state);
  EXPECT_EQ(completed.status, Product::ReductionStatus::FixedPoint);
  EXPECT_EQ(completed.state, product.reduceWithStatus(state).state);
  EXPECT_EQ(product.reduceWithStatus(product.bottom(), 0).status,
            Product::ReductionStatus::Bottom);
}

TEST(PlasmaProductReductionParity, OctagonEqualityAndDifferencePropagateCongruences) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y, i32 %z) { ret void }",
      "ProductOctagonRelations");
  auto *function = module->getFunction("f");
  auto *x = function->getArg(0), *y = function->getArg(1), *z = function->getArg(2);
  OctagonDomain numeric;
  CongruenceDomain modular;
  using Product = ReducedNumericCongruenceDomain<OctagonDomain>;
  Product product(numeric, modular);

  // 1) Equality x - y == 4 with y == 1 (mod 8) => x == 5 (mod 8), and
  //    sum equality y + z == 10 => z == 1 (mod 8) without either being constant.
  auto state = product.top();
  LinearExpression diffEq;
  diffEq.terms[x] = 1;
  diffEq.terms[y] = -1;
  diffEq.constant = -4;
  LinearExpression sumEq;
  sumEq.terms[y] = 1;
  sumEq.terms[z] = 1;
  sumEq.constant = -10;
  numeric.addConstraints(
      state.first,
      {{diffEq, LinearRelation::Equal}, {sumEq, LinearRelation::Equal}});
  numeric.refineInterval(state.first, y, {0, 100, false});
  state.second.set(y, Congruence::create(8, 1));
  auto reduced = product.reduceWithStatus(state);
  ASSERT_EQ(reduced.status, Product::ReductionStatus::FixedPoint);
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, x),
            Congruence::create(8, 5));
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, z),
            Congruence::create(8, 1));

  // 2) Congruence -> Octagon difference refinement:
  //    0 <= x - y <= 5, x == 0 (mod 4), y == 2 (mod 4) => x - y == 2.
  auto diffState = product.top();
  OctagonMatrix m(2);
  m.set(2, 0, 5); // x - y <= 5
  m.set(0, 2, 0); // y - x <= 0 => x - y >= 0
  m.strongClosureInPlace();
  diffState.first = OctagonState({{x, 0}, {y, 1}}, m, false, true);
  diffState.second.set(x, Congruence::create(4, 0));
  diffState.second.set(y, Congruence::create(4, 2));
  auto diffReduced = product.reduceWithStatus(diffState);
  ASSERT_EQ(diffReduced.status, Product::ReductionStatus::FixedPoint);
  const auto &closed = diffReduced.state.first.closedMatrix();
  const std::size_t ix = diffReduced.state.first.varToIndex().at(x);
  const std::size_t iy = diffReduced.state.first.varToIndex().at(y);
  EXPECT_EQ(closed.get(2 * iy, 2 * ix), 2);
  EXPECT_EQ(closed.get(2 * ix, 2 * iy), -2);

  // 3) Difference contradiction detected via congruences:
  //    0 <= x - y <= 1 with x - y == 2 (mod 4) => Bottom.
  OctagonMatrix mBot(2);
  mBot.set(2, 0, 1);
  mBot.set(0, 2, 0);
  mBot.strongClosureInPlace();
  diffState.first = OctagonState({{x, 0}, {y, 1}}, mBot, false, true);
  auto botReduced = product.reduceWithStatus(diffState);
  EXPECT_EQ(botReduced.status, Product::ReductionStatus::Bottom);
  EXPECT_TRUE(product.isBottom(botReduced.state));
}

TEST(PlasmaProductReductionParity, GaugeCounterCongruencePropagatesAcrossDependents) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y) { ret void }",
      "ProductGaugeCounterCong");
  auto *function = module->getFunction("f");
  auto *x = function->getArg(0), *y = function->getArg(1);
  GaugeDomain numeric;
  CongruenceDomain modular;
  using Product = ReducedNumericCongruenceDomain<GaugeDomain>;
  Product product(numeric, modular);

  auto state = product.top();
  state.first.setCounterBound(97, {1, 10, false});
  state.first.set(x, exactGauge(97, 1, 0));
  state.first.set(y, exactGauge(97, 2, 1));
  state.second.set(x, Congruence::create(4, 0));
  auto reduced = product.reduceWithStatus(state);
  ASSERT_EQ(reduced.status, Product::ReductionStatus::FixedPoint);
  EXPECT_EQ(reduced.state.first.getCounterBound(97), (Interval{4, 8, false}));
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, y),
            Congruence::create(8, 1));
  EXPECT_EQ(numeric.queryInterval(reduced.state.first, y),
            (Interval{9, 17, false}));
}

TEST(PlasmaProductReductionParity, DependencySchedulingAvoidsUnrelatedRevisits) {
  LLVMContext context;
  std::string ir = "define void @f(";
  for (unsigned i = 0; i < 32; ++i) {
    if (i)
      ir += ", ";
    ir += "i32 %v" + std::to_string(i);
  }
  ir += ") { ret void }";
  auto module = parseModuleChecked(context, ir, "ProductDependencySchedule");
  auto *function = module->getFunction("f");
  OctagonDomain numeric;
  CongruenceDomain modular;
  using Product = ReducedNumericCongruenceDomain<OctagonDomain>;
  Product product(numeric, modular);

  auto state = product.top();
  // Pair (v0, v1) is coupled by v0 == v1; v2..v31 are independent unary vars.
  OctagonMatrix m(32);
  m.set(0, 2, 0);
  m.set(2, 0, 0);
  for (std::size_t i = 0; i < 32; ++i) {
    m.set(2 * i, 2 * i + 1, 0);
    m.set(2 * i + 1, 2 * i, 200);
  }
  m.strongClosureInPlace();
  std::unordered_map<const llvm::Value *, std::size_t> vmap;
  for (unsigned i = 0; i < 32; ++i)
    vmap[function->getArg(i)] = i;
  state.first = OctagonState(std::move(vmap), std::move(m), false, true);
  state.second.set(function->getArg(0), Congruence::constant(12));
  auto reduced = product.reduceWithStatus(state);
  ASSERT_EQ(reduced.status, Product::ReductionStatus::FixedPoint);
  EXPECT_EQ(modular.queryCongruence(reduced.state.second, function->getArg(1)),
            Congruence::constant(12));
  // With component-scoped scheduling, refining (v0, v1) should NOT re-enqueue
  // all 30 unrelated variables.
  EXPECT_LT(reduced.steps, 48u);
}

TEST(PlasmaProductReductionParity, IncrementalDeltaReductionMatchesFullReduce) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context,
      "define i32 @f(i32 %a, i32 %b, i32 %c) {\n"
      "entry:\n"
      "  %d = add i32 %a, 3\n"
      "  %cond = icmp slt i32 %d, 100\n"
      "  br i1 %cond, label %then, label %else\n"
      "then:\n"
      "  %t = xor i32 %d, 1\n"
      "  br label %merge\n"
      "else:\n"
      "  %e = add i32 %b, 5\n"
      "  br label %merge\n"
      "merge:\n"
      "  %m = phi i32 [ %t, %then ], [ %e, %else ]\n"
      "  ret i32 %m\n"
      "}\n",
      "DeltaReductionParity");
  auto *F = module->getFunction("f");
  auto *entry = &F->getEntryBlock();
  auto *thenBB = entry->getTerminator()->getSuccessor(0);
  auto *elseBB = entry->getTerminator()->getSuccessor(1);
  auto *mergeBB = thenBB->getTerminator()->getSuccessor(0);
  auto *a = F->getArg(0);
  auto *b = F->getArg(1);
  auto *c = F->getArg(2);
  auto *cond = cast<Instruction>(entry->getTerminator())->getOperand(0);

  auto checkProductParity = [&](auto &prod) {
    using Prod = std::decay_t<decltype(prod)>;
    using St = typename Prod::State;

    St s0 = prod.top();
    prod.firstDomain().refineInterval(s0.first, a, {0, 20, false});
    prod.firstDomain().refineInterval(s0.first, b, {10, 30, false});
    prod.firstDomain().refineInterval(s0.first, c, {-5, 5, false});
    prod.reduce(s0);

    auto assertReducedEq = [&](const St &actual, const St &unreduced) {
      St expected = unreduced;
      prod.reduce(expected);
      EXPECT_TRUE(prod.leq(actual, expected) && prod.leq(expected, actual));
      for (const Value *v : {cast<Value>(a), cast<Value>(b), cast<Value>(c)}) {
        EXPECT_EQ(Prod::queryInterval(actual, v),
                  Prod::queryInterval(expected, v));
      }
    };

    const Transition tThen = Transition::makeEdge(1, entry, thenBB);
    const Transition tElse = Transition::makeEdge(2, entry, elseBB);
    const Transition tMergeT = Transition::makeEdge(3, thenBB, mergeBB);
    const Transition tMergeE = Transition::makeEdge(4, elseBB, mergeBB);

    St postThen = prod.post(tThen, s0);
    St postThenRaw{prod.firstDomain().post(tThen, s0.first),
                   prod.secondDomain().post(tThen, s0.second)};
    assertReducedEq(postThen, postThenRaw);

    St postElse = prod.post(tElse, s0);
    St postElseRaw{prod.firstDomain().post(tElse, s0.first),
                   prod.secondDomain().post(tElse, s0.second)};
    assertReducedEq(postElse, postElseRaw);

    St assumed = prod.assumeCondition(s0, cond, true);
    St assumedRaw{prod.firstDomain().assumeCondition(s0.first, cond, true),
                  prod.secondDomain().assumeCondition(s0.second, cond, true)};
    assertReducedEq(assumed, assumedRaw);

    St m1 = prod.post(tMergeT, postThen);
    St m2 = prod.post(tMergeE, postElse);
    St joined = prod.join(m1, m2);
    St joinedRaw{prod.firstDomain().join(m1.first, m2.first),
                 prod.secondDomain().join(m1.second, m2.second)};
    assertReducedEq(joined, joinedRaw);
    EXPECT_EQ(prod.join(prod.bottom(), m1), m1);
    EXPECT_EQ(prod.join(m1, prod.bottom()), m1);
  };

  OctagonSplitWrappedDomain osw;
  PackedOctagonSplitWrappedDomain posw;
  PackedOctagonSplitWrappedKnownBitsDomain poswkb;
  OctagonSplitWrappedKnownBitsDomain oswkb;
  checkProductParity(osw);
  checkProductParity(posw);
  checkProductParity(poswkb);
  checkProductParity(oswkb);
}
} // namespace
