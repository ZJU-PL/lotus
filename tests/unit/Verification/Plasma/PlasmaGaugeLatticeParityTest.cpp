#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {
GaugeValue gauge(uintptr_t counter, int64_t coefficient, int64_t constant) {
  auto value = GaugeValue::point(constant);
  value.lb.coeffs[counter] = coefficient;
  value.ub.coeffs[counter] = coefficient;
  return value;
}

TEST(PlasmaGaugeLatticeParity, NarrowDoesNotIdentifyShiftedCounterSections) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x) { ret void }", "GaugeShiftedNarrow");
  auto *x = module->getFunction("f")->getArg(0);
  GaugeDomain domain;
  auto previous = domain.top(), next = domain.top();
  previous.setCounterBound(7, Interval::point(0));
  previous.set(x, gauge(7, 1, 0));
  next.setCounterBound(7, Interval::point(1));
  next.set(x, gauge(7, 1, -1));
  auto result = domain.narrow(previous, next);
  ASSERT_FALSE(result.isBottom());
  EXPECT_EQ(domain.queryInterval(result, x), Interval::point(0));
  EXPECT_EQ(result.get(x), previous.get(x));
  EXPECT_EQ(result.getCounterBound(7), Interval::point(0));
  EXPECT_TRUE(domain.leq(result, previous));
}

TEST(PlasmaGaugeLatticeParity, EqualFormsStillQuantifyCountersIndependently) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x) { ret void }", "GaugeDecompositions");
  auto *x = module->getFunction("f")->getArg(0);
  GaugeDomain domain;
  auto previous = domain.top(), next = domain.top();
  auto value = gauge(11, 1, 0);
  value.lb.coeffs[13] = value.ub.coeffs[13] = 1;
  previous.set(x, value);
  next.set(x, value);
  previous.setCounterBound(11, Interval::point(0));
  previous.setCounterBound(13, Interval::point(1));
  next.setCounterBound(11, Interval::point(1));
  next.setCounterBound(13, Interval::point(0));
  auto result = domain.narrow(previous, next);
  ASSERT_FALSE(result.isBottom());
  EXPECT_EQ(domain.queryInterval(result, x), Interval::point(1));
  EXPECT_EQ(result.get(x), value);
  EXPECT_TRUE(domain.leq(result, previous));
}

TEST(PlasmaGaugeLatticeParity, NarrowRefinesThePreservedAffineSection) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y, i32 %z) { ret void }",
      "GaugeSectionRefinement");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *z = f->getArg(2);
  GaugeDomain domain;
  auto previous = domain.top(), next = domain.top();
  previous.setCounterBound(17, {0, 10, false});
  previous.set(x, gauge(17, 2, 1));
  previous.set(y, gauge(17, 3, 0));
  next.setCounterBound(19, {2, 4, false});
  next.set(x, gauge(19, 2, 1));
  next.set(y, GaugeValue(Interval{0, 12, false}));
  next.set(z, GaugeValue::point(8));
  auto result = domain.narrow(previous, next);
  ASSERT_FALSE(result.isBottom());
  EXPECT_EQ(result.getCounterBound(17), (Interval{2, 4, false}));
  EXPECT_EQ(result.get(x), previous.get(x));
  EXPECT_EQ(result.get(y), previous.get(y));
  EXPECT_EQ(domain.queryInterval(result, z), Interval::point(8));
  EXPECT_FALSE(result.counterBounds().count(19));
  EXPECT_TRUE(domain.leq(result, previous));
  // All previous concrete points satisfying next's projections survive.
  for (int64_t counter = 2; counter <= 4; ++counter) {
    auto counters = result.counterBounds();
    counters[17] = Interval::point(counter);
    EXPECT_EQ(result.get(x).toInterval(counters), Interval::point(2 * counter + 1));
    EXPECT_EQ(result.get(y).toInterval(counters), Interval::point(3 * counter));
  }
}

TEST(PlasmaGaugeLatticeParity, NarrowProjectsSymbolicCellsAndAllSummaryWidths) {
  GaugeDomain domain;
  auto previous = domain.top(), next = domain.top();
  const RegionKey cell{23, 0, 4, false}, newCell{29, 0, 4, false};
  previous.setCounterBound(31, Interval::point(0));
  next.setCounterBound(31, Interval::point(1));
  previous.regionMemory().setSmashedConstraint(23, gauge(31, 1, 0), 4);
  next.regionMemory().setSmashedConstraint(23, gauge(31, 1, -1), 4);
  previous.regionMemory().setSmashedConstraint(23, GaugeValue::point(0), 8);
  next.regionMemory().setSmashedConstraint(23, GaugeValue::point(0), 8);
  previous.regionMemory().refineCellWithFn(
      cell, gauge(31, 1, 0), [](const GaugeValue &, const GaugeValue &value) {
        return value;
      });
  next.regionMemory().refineCellWithFn(
      cell, gauge(31, 1, -1), [](const GaugeValue &, const GaugeValue &value) {
        return value;
      });
  next.regionMemory().strongUpdate(newCell, GaugeValue::point(3));
  auto result = domain.narrow(previous, next);
  ASSERT_FALSE(result.isBottom());
  EXPECT_EQ(result.regionMemory().lookup(cell), gauge(31, 1, 0));
  EXPECT_EQ(result.regionMemory().lookupSmashed(23, 4), gauge(31, 1, 0));
  EXPECT_EQ(result.regionMemory().lookupSmashed(23, 8), GaugeValue::point(0));
  EXPECT_EQ(result.regionMemory().lookup(newCell), GaugeValue::point(3));
  EXPECT_EQ(result.regionMemory().smashedEntries().size(), 2u);
  EXPECT_TRUE(domain.leq(result, previous));
}

TEST(PlasmaGaugeLatticeParity, NarrowPropagatesMemoryBoundsIntoScalarCounters) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x) { ret void }", "GaugeMemoryNarrow");
  auto *x = module->getFunction("f")->getArg(0);
  GaugeDomain domain;
  auto previous = domain.top(), next = domain.top();
  const RegionKey cell{37, 0, 4, false};
  previous.setCounterBound(41, {0, 10, false});
  previous.set(x, gauge(41, 1, 0));
  previous.regionMemory().strongUpdate(cell, gauge(41, 2, 1));
  next.regionMemory().strongUpdate(cell, GaugeValue::point(9));
  auto result = domain.narrow(previous, next);
  ASSERT_FALSE(result.isBottom());
  EXPECT_EQ(domain.queryInterval(result, x), Interval::point(4));
  EXPECT_EQ(result.regionMemory().lookup(cell), gauge(41, 2, 1));
  EXPECT_TRUE(domain.leq(result, previous));
  next.set(x, GaugeValue::point(5));
  EXPECT_TRUE(domain.narrow(previous, next).isBottom());
}

TEST(PlasmaGaugeLatticeParity, NarrowConjoinsPointerAndZeroInitializationFacts) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8* %p) { ret void }", "GaugePointerNarrow");
  auto *p = module->getFunction("f")->getArg(0);
  GaugeDomain domain;
  auto previous = domain.top(), next = domain.top();
  const RegionKey cell{43, 0, 8, false};
  auto nullable = PointerAbstractValue::singleton(47);
  nullable.mayBeNull = true;
  previous.setPointer(p, nullable);
  previous.pointerRegionMemory().setSmashedConstraint(43, nullable, 8);
  next.setPointer(p, PointerAbstractValue::singleton(47));
  next.pointerRegionMemory().strongUpdate(cell, PointerAbstractValue::nullPtr());
  previous.zeroInitRegions().insert(53);
  next.zeroInitRegions().insert(59);
  auto result = domain.narrow(previous, next);
  ASSERT_FALSE(result.isBottom());
  EXPECT_TRUE(domain.queryPointer(result, p).isDefinitelyNonNull());
  EXPECT_TRUE(result.pointerRegionMemory().lookup(cell).isDefinitelyNull());
  EXPECT_EQ(result.zeroInitRegions(), (std::set<uint32_t>{53, 59}));
  EXPECT_TRUE(domain.leq(result, previous));
  next.setPointer(p, PointerAbstractValue::singleton(61));
  EXPECT_TRUE(domain.narrow(result, next).isBottom());
}

TEST(PlasmaGaugeLatticeParity, WidenFreshIdsAvoidImplicitScalarAndMemoryCounters) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y) { ret void }", "GaugeFreshCounter");
  auto *x = module->getFunction("f")->getArg(0);
  auto *y = module->getFunction("f")->getArg(1);
  const auto scalarId = reinterpret_cast<uintptr_t>(x);
  const auto exactId = scalarId + 1, summaryId = scalarId + 2;
  GaugeDomain domain;
  auto previous = domain.top(), next = domain.top();
  previous.set(x, GaugeValue::point(0));
  previous.set(y, gauge(scalarId, 1, 0));
  previous.regionMemory().strongUpdate({67, 0, 4, false}, gauge(exactId, 1, 0));
  previous.regionMemory().setSmashedConstraint(71, gauge(summaryId, 1, 0), 4);
  next = previous;
  next.set(x, GaugeValue::point(1));
  ASSERT_TRUE(previous.counterBounds().empty());
  ASSERT_TRUE(next.counterBounds().empty());
  auto result = domain.widen(previous, next);
  ASSERT_EQ(result.get(x).lb.coeffs.size(), 1u);
  const auto fresh = result.get(x).lb.coeffs.begin()->first;
  EXPECT_NE(fresh, scalarId);
  EXPECT_NE(fresh, exactId);
  EXPECT_NE(fresh, summaryId);
  // The old y=5 is independent of whether x takes its old or new value.
  for (int64_t step : {0, 1}) {
    auto counters = result.counterBounds();
    counters[scalarId] = Interval::point(5);
    counters[fresh] = Interval::point(step);
    EXPECT_EQ(result.get(x).toInterval(counters), Interval::point(step));
    EXPECT_EQ(result.get(y).toInterval(counters), Interval::point(5));
  }
}

TEST(PlasmaGaugeLatticeParity, MemoryJoinUpperBoundsUseCoefficientDomination) {
  GaugeDomain domain;
  auto a = domain.top(), b = domain.top();
  a.setCounterBound(73, {0, 5, false});
  b.setCounterBound(73, {0, 5, false});
  const RegionKey cell{79, 0, 4, false};
  a.regionMemory().strongUpdate(cell, gauge(73, 2, 1));
  b.regionMemory().strongUpdate(cell, gauge(73, 3, -2));
  a.regionMemory().setSmashedConstraint(83, gauge(73, -3, 4), 4);
  b.regionMemory().setSmashedConstraint(83, gauge(73, -1, 2), 4);
  auto joined = domain.join(a, b);
  EXPECT_TRUE(domain.leq(a, joined));
  EXPECT_TRUE(domain.leq(b, joined));
  EXPECT_FALSE(GaugeRegionOps::leq(gauge(73, 1, 0), GaugeValue::point(0)));
  EXPECT_FALSE(GaugeRegionOps::leq(GaugeValue::point(0), gauge(73, 1, 0)));
  auto enclosure = gauge(73, -1, 0);
  enclosure.ub.coeffs[73] = 1;
  EXPECT_TRUE(GaugeRegionOps::leq(GaugeValue::point(0), enclosure));
  EXPECT_TRUE(GaugeRegionOps::leq(GaugeValue::bottom(), enclosure));
  EXPECT_TRUE(GaugeRegionOps::leq(enclosure, GaugeValue::top()));
}

TEST(PlasmaGaugeLatticeParity, CounterAlignmentPreservesRelationsAcrossJoinWidenAndLeq) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y) { ret void }",
      "GaugeCounterAlignment");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1);
  GaugeDomain domain;

  // Different counter IDs representing the same loop induction progression.
  auto a = domain.top(), b = domain.top();
  a.setCounterBound(101, {0, 5, false});
  a.set(x, gauge(101, 1, 0));
  a.set(y, gauge(101, 4, 0));
  b.setCounterBound(202, {2, 8, false});
  b.set(x, gauge(202, 1, 0));
  b.set(y, gauge(202, 4, 0));

  auto joined = domain.join(a, b);
  EXPECT_EQ(joined.get(x), gauge(101, 1, 0));
  EXPECT_EQ(joined.get(y), gauge(101, 4, 0));
  EXPECT_EQ(joined.getCounterBound(101), (Interval{0, 8, false}));
  EXPECT_TRUE(domain.leq(a, joined));
  EXPECT_TRUE(domain.leq(b, joined));

  // Phase-shifted counter: c3 = c1 - 2 (x = c3 + 2, y = 4*c3 + 8, c3 in [0, 5]).
  auto shifted = domain.top();
  shifted.setCounterBound(303, {0, 5, false});
  shifted.set(x, gauge(303, 1, 2));
  shifted.set(y, gauge(303, 4, 8));
  auto joinedShifted = domain.join(a, shifted);
  EXPECT_EQ(joinedShifted.get(x), gauge(101, 1, 0));
  EXPECT_EQ(joinedShifted.get(y), gauge(101, 4, 0));
  EXPECT_EQ(joinedShifted.getCounterBound(101), (Interval{0, 7, false}));
  EXPECT_TRUE(domain.leq(shifted, joinedShifted));

  // Widen aligns c2 -> c1 and preserves exact y = 4*x instead of interval fallback.
  auto widened = domain.widen(a, b);
  EXPECT_EQ(widened.get(x), gauge(101, 1, 0));
  EXPECT_EQ(widened.get(y), gauge(101, 4, 0));
  EXPECT_EQ(widened.getCounterBound(101), (Interval{0, std::nullopt, false}));
  EXPECT_TRUE(domain.leq(a, widened));
  EXPECT_TRUE(domain.leq(b, widened));
}

TEST(PlasmaGaugeLatticeParity, NarrowPreservesAlignedRelationsFromNext) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y, i32 %w) { ret void }",
      "GaugeAlignedNarrow");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *w = f->getArg(2);
  GaugeDomain domain;
  const RegionKey cell{91, 0, 4, false};

  auto previous = domain.top(), next = domain.top();
  previous.setCounterBound(111, {0, std::nullopt, false});
  previous.set(x, gauge(111, 2, 1));

  next.setCounterBound(222, {2, 4, false});
  next.set(x, gauge(222, 2, 1));
  next.set(w, gauge(222, 5, 3));
  next.regionMemory().strongUpdate(cell, gauge(222, 4, 0));

  auto narrowed = domain.narrow(previous, next);
  ASSERT_FALSE(narrowed.isBottom());
  EXPECT_EQ(narrowed.getCounterBound(111), (Interval{2, 4, false}));
  EXPECT_EQ(narrowed.get(w), gauge(111, 5, 3));
  EXPECT_EQ(narrowed.regionMemory().lookup(cell), gauge(111, 4, 0));
  EXPECT_TRUE(domain.leq(narrowed, previous));

  // Incompatible shifts on two shared exact equalities yield bottom.
  auto cPrev = domain.top(), cNext = domain.top();
  cPrev.setCounterBound(111, {0, 10, false});
  cPrev.set(x, gauge(111, 1, 0));
  cPrev.set(y, gauge(111, 1, 0));
  cNext.setCounterBound(222, {0, 10, false});
  cNext.set(x, gauge(222, 1, 0));
  cNext.set(y, gauge(222, 1, 1));
  EXPECT_TRUE(domain.narrow(cPrev, cNext).isBottom());
}

TEST(PlasmaGaugeLatticeParity, SymbolicMemoryWideningPreservesStableRelationsAndConverges) {
  GaugeDomain domain;
  const RegionKey cellA{101, 0, 4, false};
  const RegionKey cellB{102, 0, 4, false};
  const RegionKey cellC{103, 0, 4, false};

  // 1) Uniform constant step in memory interpolates into a loop counter.
  auto p0 = domain.top(), n0 = domain.top();
  p0.regionMemory().strongUpdate(cellA, GaugeValue::point(0));
  n0.regionMemory().strongUpdate(cellA, GaugeValue::point(4));
  auto w0 = domain.widen(p0, n0);
  const auto interpCell = w0.regionMemory().lookup(cellA);
  EXPECT_FALSE(interpCell.isTop());
  ASSERT_EQ(interpCell.lb.coeffs.size(), 1u);
  EXPECT_EQ(interpCell.lb.coeffs.begin()->second, 4);
  EXPECT_EQ(interpCell.ub.coeffs.begin()->second, 4);

  // 2) Asymmetric affine growth keeps stable lower bound instead of Top.
  auto p1 = domain.top(), n1 = domain.top();
  p1.setCounterBound(55, {0, 10, false});
  n1.setCounterBound(55, {0, 10, false});
  p1.regionMemory().strongUpdate(cellB, gauge(55, 2, 1));
  auto grown = gauge(55, 2, 1);
  grown.ub.constant = 5;
  n1.regionMemory().strongUpdate(cellB, grown);
  auto w1 = domain.widen(p1, n1);
  const auto mem1 = w1.regionMemory().lookup(cellB);
  EXPECT_TRUE(mem1.lb.finite);
  EXPECT_EQ(mem1.lb.constant, 1);
  EXPECT_EQ(mem1.lb.coeffs, (std::map<uintptr_t, int64_t>{{55, 2}}));
  EXPECT_FALSE(mem1.ub.finite);
  EXPECT_TRUE(domain.leq(p1, w1));
  EXPECT_TRUE(domain.leq(n1, w1));

  // 3) Multi-counter coefficient shrinkage preserves stable terms and converges.
  auto prevVal = gauge(55, 2, 0);
  prevVal.lb.coeffs[66] = prevVal.ub.coeffs[66] = 3;
  auto nextVal = gauge(55, 2, 0);
  nextVal.lb.coeffs[66] = 1;
  nextVal.ub.coeffs[66] = 2;
  auto w2 = GaugeRegionOps::widen(prevVal, nextVal);
  EXPECT_TRUE(w2.lb.finite);
  EXPECT_EQ(w2.lb.coeffs, (std::map<uintptr_t, int64_t>{{55, 2}}));
  EXPECT_TRUE(w2.ub.finite);
  EXPECT_EQ(w2.ub.coeffs, (std::map<uintptr_t, int64_t>{{55, 2}, {66, 3}}));
  EXPECT_TRUE(GaugeRegionOps::leq(prevVal, w2));
  EXPECT_TRUE(GaugeRegionOps::leq(nextVal, w2));
  // Fixed point reached on next widening step.
  auto w3 = GaugeRegionOps::widen(w2, nextVal);
  EXPECT_EQ(w3, w2);
  (void)cellC;
}
} // namespace
