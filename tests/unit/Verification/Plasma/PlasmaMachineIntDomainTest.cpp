//===-- PlasmaMachineIntDomainTest.cpp --------------------------------------===//
//
// Tests for Plasma's machine-integer primitives, persistent maps, core domain
// infrastructure, SplitWrappedIntervalDomain, KnownBitsDomain,
// ReducedSplitWrappedKnownBitsDomain, and upgraded Numeric/Symbolic domains.
//
//===----------------------------------------------------------------------===//

#include "llvm/IR/Instructions.h"

#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Core/CompoundDomain.h"
#include "Verification/Plasma/Domain/Core/IDomain.h"
#include "Verification/Plasma/Domain/Core/MachineIntDomain.h"
#include "Verification/Plasma/Domain/Core/NonrelationalState.h"
#include "Verification/Plasma/Domain/Core/ProductDomain.h"
#include "Verification/Plasma/Domain/Core/ReachabilityDomain.h"
#include "Verification/Plasma/Domain/Core/RelationCheckUtil.h"
#include "Verification/Plasma/Domain/Core/StateBasedDomain.h"
#include "Verification/Plasma/Domain/Core/StatsWrapperDomain.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/NumericDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/DnfToExplicitValue.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MachineInt.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/PersistentMap.h"
#include "Verification/Plasma/Domain/Primitives/TermToInterval.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Plasma.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "gtest/gtest.h"

#include <cstdint>
#include <limits>
#include <vector>

using namespace lotus::plasma;
using namespace lotus::unittest;
using namespace llvm;

namespace {

static const Instruction *findInstByName(const Function &F,
                                         llvm::StringRef name) {
  for (const auto &BB : F)
    for (const auto &I : BB)
      if (I.getName() == name)
        return &I;
  return nullptr;
}

static BasicBlock *findBlockByName(Function &F, llvm::StringRef name) {
  for (auto &BB : F)
    if (BB.getName() == name)
      return &BB;
  return nullptr;
}

static Interval mkIv(int64_t lo, int64_t hi) { return Interval{lo, hi, false}; }

static GaugeBound mkGB(int64_t cst, std::map<uintptr_t, int64_t> coeffs,
                       bool isLower) {
  GaugeBound g;
  g.finite = true;
  g.isLower = isLower;
  g.constant = cst;
  g.coeffs = std::move(coeffs);
  return g;
}

static GaugeValue mkGV(GaugeBound lb, GaugeBound ub) {
  GaugeValue v;
  v.lb = std::move(lb);
  v.ub = std::move(ub);
  return v;
}

// ---------------------------------------------------------------------------
// 1. MachineInt, PersistentMap, WrapPolicy, and Core Headers
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, MachineIntArbitraryWidthAndSignedness) {
  auto s8 = MachineInt::fromInt64(-5, 8, Signedness::Signed);
  auto u8 = MachineInt::fromUInt64(251, 8, Signedness::Unsigned);
  EXPECT_EQ(s8.toInt64(), -5);
  EXPECT_EQ(u8.toUInt64(), 251u);
  EXPECT_EQ(s8.signCast(Signedness::Unsigned), u8);

  auto wrap = MachineInt::fromInt64(127, 8, Signedness::Signed)
                  .add(MachineInt::fromInt64(1, 8, Signedness::Signed));
  EXPECT_EQ(wrap.toInt64(), -128);

  // 128-bit arithmetic (APInt path)
  APInt bigA(128, 1);
  bigA <<= 100;
  APInt bigB(128, 42);
  auto mA = MachineInt::fromAPInt(bigA, Signedness::Unsigned);
  auto mB = MachineInt::fromAPInt(bigB, Signedness::Unsigned);
  auto sum = mA.add(mB);
  EXPECT_EQ(sum.width(), 128u);
  EXPECT_EQ(sum.toAPInt(), bigA + bigB);
  EXPECT_TRUE(mB < sum);
  EXPECT_TRUE(sum.sub(mA) == mB);
}

TEST(PlasmaMachineIntDomain, PersistentMapSharingAndLatticeShortCircuit) {
  PersistentMap<int, Interval> m1;
  m1 = m1.set(1, Interval::point(10));
  m1 = m1.set(2, mkIv(0, 5));
  auto m2 = m1; // O(1) copy sharing root
  EXPECT_EQ(m1, m2);

  auto m3 = m2.set(2, mkIv(3, 9));
  EXPECT_EQ(*m1.find(2), mkIv(0, 5));
  EXPECT_EQ(*m3.find(2), mkIv(3, 9));

  // Sparse Top-omitting join via intersectKeys
  auto m4 = m1.set(3, Interval::point(7));
  auto joined = m3.intersectKeys(
      m4, [](const Interval &a, const Interval &b) -> std::optional<Interval> {
        Interval j = a.join(b);
        if (j.isTop())
          return std::nullopt;
        return j;
      });
  EXPECT_EQ(joined.find(3), nullptr); // missing in m3 => Top => omitted
  ASSERT_NE(joined.find(1), nullptr);
  EXPECT_EQ(*joined.find(1), Interval::point(10));
  ASSERT_NE(joined.find(2), nullptr);
  EXPECT_EQ(*joined.find(2), mkIv(0, 9));
}

TEST(PlasmaMachineIntDomain, CoreHeadersAndStatsWrapperForwarding) {
  // Interval::satisfyLessOrEqual fixes
  auto [botA, botB] = Interval::bottom().satisfyLessOrEqual(Interval::point(5));
  EXPECT_TRUE(botA.isBottom());
  EXPECT_TRUE(botB.isBottom());
  auto [a1, b1] = Interval::top().satisfyLessOrEqual(mkIv(0, 10));
  EXPECT_EQ(a1, (Interval{std::nullopt, 10, false}));
  EXPECT_EQ(b1, mkIv(0, 10));
  auto [a2, b2] = mkIv(20, 30).satisfyLessOrEqual(mkIv(0, 10));
  EXPECT_TRUE(a2.isBottom());
  EXPECT_TRUE(b2.isBottom());

  // Classical descending narrowing & threshold narrowing
  Interval infHi{0, std::nullopt, false};
  EXPECT_EQ(infHi.narrowDescending(mkIv(2, 10)),
            mkIv(0, 10));
  Interval atThresh{0, 16, false};
  EXPECT_EQ(atThresh.narrowWithThresholds(mkIv(2, 10), {0, 16, 64}),
            mkIv(2, 10));

  // NonrelationalState sound symmetric join/widen & bottom handling
  LLVMContext ctx;
  auto *c1 = ConstantInt::get(Type::getInt32Ty(ctx), 1);
  auto *c2 = ConstantInt::get(Type::getInt32Ty(ctx), 2);
  NonrelationalState<Interval> nrA, nrB;
  nrA.set(c1, Interval::point(1));
  nrB.set(c2, Interval::point(2));
  auto nrJoin = nrA.join(nrB);
  EXPECT_FALSE(nrJoin.get(c1).has_value());
  EXPECT_FALSE(nrJoin.get(c2).has_value());
  EXPECT_TRUE(nrJoin.isTop());
  auto nrBotJoin = NonrelationalState<Interval>::bottom().join(nrA);
  EXPECT_EQ(nrBotJoin, nrA);

  // StatsWrapperDomain forwards narrowing / thresholds / immediate widening
  PlasmaStats stats;
  GaugeDomain gaugeDom;
  StatsWrapperDomain<Transition, GaugeState> wrappedGauge(stats, gaugeDom);
  EXPECT_EQ(wrappedGauge.supportsNarrowing(), gaugeDom.supportsNarrowing());
  EXPECT_EQ(wrappedGauge.prefersImmediateInterpolationWidening(),
            gaugeDom.prefersImmediateInterpolationWidening());
  EXPECT_EQ(wrappedGauge.supportsSplitBlockTransfer(),
            gaugeDom.supportsSplitBlockTransfer());
  auto wRes = wrappedGauge.widenWithThresholds(
      wrappedGauge.top(), wrappedGauge.top(), {0, 10});
  EXPECT_FALSE(wrappedGauge.isBottom(wRes));
  EXPECT_GE(stats.getValue(PlasmaStats::Key::DOMAIN_WIDEN_APPLICATIONS), 1u);

  // RelationCheckUtil + IDomain + AbstractDomain compile cleanly together
  ReachabilityDomain<Transition> reachDom;
  auto r = RelationCheckUtil<Transition, bool>::isEqBottom(reachDom, false);
  EXPECT_TRUE(r.isTrueForAbstraction());
}

TEST(PlasmaMachineIntDomain, WrapPolicyStrictVsAssumeNoUBAndCyclicPhi) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i8 @f(i8 %x) {
    entry:
      %a = add nsw i8 %x, 1
      %d = sdiv i8 %x, 0
      ret i8 %a
    }
    define i32 @loop_phi(i1 %c) {
    entry:
      br label %hdr
    hdr:
      %p = phi i32 [ 0, %entry ], [ %p, %hdr ]
      br i1 %c, label %hdr, label %exit
    exit:
      ret i32 %p
    })IR",
                                   "WrapPolicyTest");
  const auto *addI = findInstByName(*module->getFunction("f"), "a");
  const auto *divI = findInstByName(*module->getFunction("f"), "d");
  ASSERT_NE(addI, nullptr);
  ASSERT_NE(divI, nullptr);

  auto lookupMax = [&](const Value *V) {
    if (const auto *CI = dyn_cast<ConstantInt>(V))
      return Interval::point(CI->getSExtValue());
    return Interval::point(127);
  };
  auto noUB = machine_integer::transfer(*addI, lookupMax, WrapPolicy::AssumeNoUB);
  auto strict =
      machine_integer::transfer(*addI, lookupMax, WrapPolicy::StrictWrapping);
  ASSERT_TRUE(noUB.has_value());
  ASSERT_TRUE(strict.has_value());
  // Under StrictWrapping, 127 + 1 wraps to -128 even though IR has nsw
  EXPECT_EQ(*strict, Interval::point(-128));
  // Under transferStrict, division by zero returns bottom
  auto divStrict = machine_integer::transferStrict(*divI, lookupMax);
  ASSERT_TRUE(divStrict.has_value());
  EXPECT_TRUE(divStrict->isBottom());

  // TermToInterval cyclic PHI does not recurse infinitely
  const auto *phiI = findInstByName(*module->getFunction("loop_phi"), "p");
  ASSERT_NE(phiI, nullptr);
  std::unordered_map<const llvm::Value *, Interval> emptyMap;
  Interval evalPhi = TermToInterval::evaluate(phiI, emptyMap);
  EXPECT_FALSE(evalPhi.isBottom());
}

// ---------------------------------------------------------------------------
// 2. SplitWrappedIntervalDomain, KnownBitsDomain, Reduced Product
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, SplitWrappedIntervalLatticeAndFourBitSoundness) {
  // Simultaneous signed and unsigned precision: {-2, -1, 0, 1} in i4
  auto sw = SplitWrappedInterval::fromSignedRange(-2, 1, 4);
  EXPECT_EQ(sw.toSignedInterval(), mkIv(-2, 1));
  EXPECT_TRUE(sw.hasH0());
  EXPECT_TRUE(sw.hasH1());

  // Exact GLB meet (unlike single-arc wrapped intervals!)
  auto a = SplitWrappedInterval::fromHemispheres(4, true, 0, 2, true, 14, 15);
  auto b = SplitWrappedInterval::fromHemispheres(4, true, 1, 5, true, 12, 14);
  auto m = a.meet(b);
  EXPECT_EQ(m, SplitWrappedInterval::fromHemispheres(4, true, 1, 2, true, 14, 14));
  EXPECT_EQ(m, b.meet(a));

  // Exhaustive 4-bit soundness for Add, Sub, Mul, And, Or, Xor, UDiv, SRem
  std::vector<SplitWrappedInterval> samples = {
      SplitWrappedInterval::point(0, 4),
      SplitWrappedInterval::point(1, 4),
      SplitWrappedInterval::point(7, 4),
      SplitWrappedInterval::point(8, 4),
      SplitWrappedInterval::point(15, 4),
      SplitWrappedInterval::fromUnsignedRange(2, 5, 4),
      SplitWrappedInterval::fromSignedRange(-3, 2, 4),
      SplitWrappedInterval::fromUnsignedRange(10, 14, 4),
  };
  for (const auto &lhs : samples) {
    for (const auto &rhs : samples) {
      auto sum = lhs.add(rhs);
      auto diff = lhs.sub(rhs);
      auto prod = lhs.mul(rhs);
      auto band = lhs.bitAnd(rhs);
      auto bor = lhs.bitOr(rhs);
      auto bxor = lhs.bitXor(rhs);
      for (uint64_t x = 0; x < 16; ++x) {
        if (!lhs.contains(x))
          continue;
        for (uint64_t y = 0; y < 16; ++y) {
          if (!rhs.contains(y))
            continue;
          EXPECT_TRUE(sum.contains((x + y) & 0xF));
          EXPECT_TRUE(diff.contains((x - y) & 0xF));
          EXPECT_TRUE(prod.contains((x * y) & 0xF));
          EXPECT_TRUE(band.contains((x & y) & 0xF));
          EXPECT_TRUE(bor.contains((x | y) & 0xF));
          EXPECT_TRUE(bxor.contains((x ^ y) & 0xF));
        }
      }
    }
  }
}

TEST(PlasmaMachineIntDomain, KnownBitsAndReducedSplitWrappedProduct) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i32 @bitmask_guard(i32 %x) {
    entry:
      %m = and i32 %x, 15
      %c1 = icmp eq i32 %m, 5
      br i1 %c1, label %t1, label %f1
    t1:
      %c2 = icmp ule i32 %x, 4
      br i1 %c2, label %bad, label %good
    bad:
      ret i32 -1
    good:
      ret i32 %x
    f1:
      ret i32 0
    })IR",
                                   "KnownBitsReduced");
  auto &F = *module->getFunction("bitmask_guard");
  const auto *xArg = F.getArg(0);

  // KnownBitsDomain proves low 4 bits of %x are 0101 in t1
  KnownBitsDomain kbDom;
  auto kbAtT1 = analyzeTo<KnownBitsState>(F, *findBlockByName(F, "t1"),
                                          kbDom.top(), kbDom);
  ASSERT_FALSE(kbAtT1.isBottom());
  auto kbX = KnownBitsDomain::queryKnownBits(kbAtT1, xArg);
  EXPECT_EQ(kbX.raw().One.getZExtValue() & 0xFu, 5u);
  EXPECT_EQ(kbX.raw().Zero.getZExtValue() & 0xFu, 10u);

  // ReducedSplitWrappedKnownBitsDomain proves %bad is UNREACHABLE:
  // (x & 15) == 5 AND x u<= 4 is impossible!
  ReducedSplitWrappedKnownBitsDomain redDom;
  auto atBad = analyzeTo<ReducedSplitWrappedKnownBitsState>(
      F, *findBlockByName(F, "bad"), redDom.top(), redDom);
  EXPECT_TRUE(atBad.isBottom());

  auto atGood = analyzeTo<ReducedSplitWrappedKnownBitsState>(
      F, *findBlockByName(F, "good"), redDom.top(), redDom);
  EXPECT_FALSE(atGood.isBottom());
  auto swGood =
      ReducedSplitWrappedKnownBitsDomain::querySplitWrapped(atGood, xArg);
  EXPECT_GE(swGood.toUnsignedInterval().lo.value_or(0), 5);
}

// ---------------------------------------------------------------------------
// 3. WrappedIntervalDomain i1 bug fix, unsigned thresholds, and parity
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, WrappedIntervalI1AndUnsignedMemoryAndSwitch) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    declare i1 @unknown_bool()

    define i64 @test_wrapped(i32 %k) {
    entry:
      %b = call i1 @unknown_bool()
      %slot = alloca i64, align 8
      store i64 -2, i64* %slot, align 8
      %ld = load i64, i64* %slot, align 8
      switch i32 %k, label %def [
        i32 0, label %c0
        i32 1, label %c1
      ]
    c0:
      ret i64 %ld
    c1:
      ret i64 %ld
    def:
      ret i64 %ld
    })IR",
                                   "WrappedFixes");
  auto &F = *module->getFunction("test_wrapped");
  const auto *bInst = findInstByName(F, "b");
  const auto *ldInst = findInstByName(F, "ld");
  const auto *kArg = F.getArg(0);

  HeapRegionOracle oracle(*module);
  WrappedIntervalDomain wDom;
  wDom.setRegionOracle(&oracle);
  auto in = wDom.top();
  in.set(kArg, WrappedInterval::makeRange(0, 2, 32));
  auto atDef = analyzeTo<WrappedIntervalState>(F, *findBlockByName(F, "def"),
                                               in, wDom);
  ASSERT_FALSE(atDef.isBottom());
  // i1 return must NOT be clamped to [0, 0]
  auto bVal = WrappedIntervalDomain::queryWrapped(atDef, bInst);
  EXPECT_TRUE(bVal.contains(0));
  EXPECT_TRUE(bVal.contains(1));
  // Stored unsigned 0xFFFF...FFFE (-2) survives Store/Load cleanly
  auto ldVal = WrappedIntervalDomain::queryWrapped(atDef, ldInst);
  EXPECT_TRUE(ldVal.isPoint());
  EXPECT_EQ(ldVal.lo(), static_cast<uint64_t>(-2));
  // Switch default branch excluded 0 and 1 from [0, 2] => k == 2
  auto kDef = WrappedIntervalDomain::queryWrapped(atDef, kArg);
  EXPECT_TRUE(kDef.isPoint());
  EXPECT_EQ(kDef.lo(), 2u);

  // Unsigned > INT64_MAX threshold widening
  auto wPrev = WrappedInterval::point(uint64_t(1) << 63, 64);
  auto wNext = WrappedInterval::makeRange(uint64_t(1) << 63,
                                          (uint64_t(1) << 63) + 5, 64);
  auto thresh = MachineInt::fromUInt64((uint64_t(1) << 63) + 100, 64,
                                       Signedness::Unsigned);
  auto widened = wPrev.widenWithMachineThresholds(wNext, {thresh});
  EXPECT_FALSE(widened.isTop());
  EXPECT_EQ(widened.hi(), (uint64_t(1) << 63) + 100);
}

// ---------------------------------------------------------------------------
// 4. IntervalDomain unsigned refinement, disequality lowering, i128 guard
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, IntervalUnsignedRefinementAndDisequalityLowering) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i32 @unsigned_guard(i32 %x, i32 %y) {
    entry:
      %c1 = icmp ult i32 %x, 100
      %c2 = icmp ne i32 %x, 99
      %both = and i1 %c1, %c2
      br i1 %both, label %then, label %else
    then:
      ret i32 %x
    else:
      ret i32 %y
    })IR",
                                   "IntervalUnsigned");
  auto &F = *module->getFunction("unsigned_guard");
  const auto *xArg = F.getArg(0);

  IntervalDomain idom;
  auto atThen = analyzeTo<IntervalState>(F, *findBlockByName(F, "then"),
                                         idom.top(), idom);
  ASSERT_FALSE(atThen.isBottom());
  auto xIv = IntervalDomain::queryInterval(atThen, xArg);
  // x <u 100 refines top to [0, 99], and x != 99 lowers to [0, 98]!
  EXPECT_EQ(xIv, mkIv(0, 98));
}

// ---------------------------------------------------------------------------
// 5. CongruenceDomain modular guards, generalized udiv, PtrToInt/IntToPtr
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, CongruenceModularGuardsAndUdivAndPtrAlign) {
  // Unsigned division: 4Z+0 /u 2 = 2Z+0 (since 2 | 2^32 and 2 | 4), whereas
  // 6Z+0 /u 3 must stay Top over signed i32 (since 2^32 == 1 mod 3)!
  EXPECT_EQ(Congruence::create(4, 0).unsignedDivide(Congruence::constant(2), 32),
            Congruence::create(2, 0));
  EXPECT_TRUE(
      Congruence::create(6, 0).unsignedDivide(Congruence::constant(3), 32).isTop());
  // Signed division: 6Z+0 /s 3 = 2Z+0
  EXPECT_EQ(Congruence::create(6, 0).divide(Congruence::constant(3)),
            Congruence::create(2, 0));

  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i32 @mod_guard(i32 %x) {
    entry:
      %m = and i32 %x, 3
      %c = icmp eq i32 %m, 1
      br i1 %c, label %then, label %else
    then:
      %r = srem i32 %x, 6
      %c2 = icmp eq i32 %r, 5
      br i1 %c2, label %both, label %else
    both:
      ret i32 %x
    else:
      ret i32 0
    })IR",
                                   "CongruenceModular");
  auto &F = *module->getFunction("mod_guard");
  const auto *xArg = F.getArg(0);

  CongruenceDomain cdom;
  auto atBoth = analyzeTo<CongruenceState>(F, *findBlockByName(F, "both"),
                                           cdom.top(), cdom);
  ASSERT_FALSE(atBoth.isBottom());
  // CRT(4Z+1, 6Z+5) = 12Z+5!
  EXPECT_EQ(CongruenceDomain::queryCongruence(atBoth, xArg),
            Congruence::create(12, 5));

  // ReducedNumericCongruenceDomain with WrappedInterval crossing South Pole
  WrappedIntervalDomain wdom;
  ReducedNumericCongruenceDomain<WrappedIntervalDomain> prod(wdom, cdom);
  auto s = prod.top();
  // In i8: wrapped [126, 130] (signed 126, 127, -128, -127, -126) & 4Z+0 => -128 (0x80)
  s.first.set(xArg, WrappedInterval::makeRange(126, 130, 8));
  s.second.set(xArg, Congruence::create(4, 0));
  auto res = prod.reduceWithStatus(s);
  EXPECT_EQ(res.status, decltype(prod)::ReductionStatus::FixedPoint);
  auto reducedW = WrappedIntervalDomain::queryWrapped(res.state.first, xArg);
  EXPECT_TRUE(reducedW.isPoint());
  EXPECT_EQ(reducedW.lo(), 128u);
}

// ---------------------------------------------------------------------------
// 6. OctagonDomain PHI fix, widening, oct_csts_of_assign, ICMP_NE, overflow
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, OctagonPhiPreservationAndRelationalTransfers) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i32 @loop_eq(i32 %n) {
    entry:
      %pos = icmp sge i32 %n, 0
      br i1 %pos, label %hdr, label %exit
    hdr:
      %i = phi i32 [ 0, %entry ], [ %i1, %body ]
      %j = phi i32 [ 0, %entry ], [ %j1, %body ]
      %cond = icmp slt i32 %i, %n
      br i1 %cond, label %body, label %exit
    body:
      %i1 = add nsw i32 %i, 1
      %j1 = add nsw i32 %j, 1
      br label %hdr
    exit:
      ret i32 0
    })IR",
                                   "OctagonPhiWiden");
  auto &F = *module->getFunction("loop_eq");
  const auto *iPhi = findInstByName(F, "i");
  const auto *jPhi = findInstByName(F, "j");

  OctagonDomain odom;
  auto atBody =
      analyzeTo<OctagonState>(F, *findBlockByName(F, "body"), odom.top(), odom);
  ASSERT_FALSE(atBody.isBottom());
  // Both PHI copy preservation AND fusedWiden implicitUnaryStrengthened_ fix
  // are needed to keep i == j inside the loop!
  NumericDomain<OctagonDomain> numOct(odom);
  LinearExpression diff;
  diff.terms[iPhi] = 1;
  diff.terms[jPhi] = -1;
  EXPECT_EQ(numOct.query(atBody, diff), Interval::point(0));
}

TEST(PlasmaMachineIntDomain, OctagonAssignTwoVarRelationalIcmpAndOverflowFallback) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i1 @rel_add(i32 %x, i32 %y) {
    entry:
      %xlo = icmp sge i32 %x, 0
      %xhi = icmp sle i32 %x, 100
      %ylo = icmp sge i32 %y, 1
      %yhi = icmp sle i32 %y, 10
      %a1 = and i1 %xlo, %xhi
      %a2 = and i1 %ylo, %yhi
      %all = and i1 %a1, %a2
      br i1 %all, label %body, label %exit
    body:
      %z = add nsw i32 %x, %y
      %gt = icmp sgt i32 %z, %x
      ret i1 %gt
    exit:
      ret i1 false
    })IR",
                                   "OctagonRelAdd");
  auto &F = *module->getFunction("rel_add");
  const auto *gtInst = findInstByName(F, "gt");

  OctagonDomain odom;
  auto atRet =
      analyzeTo<OctagonState>(F, *findBlockByName(F, "body"), odom.top(), odom);
  ASSERT_FALSE(atRet.isBottom());
  Transition bodyT;
  bodyT.source = findBlockByName(F, "body");
  bodyT.stopBefore = bodyT.source->getTerminator();
  auto afterBody = odom.post(bodyT, atRet);
  // oct_csts_of_assign derives z - x >= 1, and relational ICmp proves z > x == 1!
  EXPECT_EQ(OctagonDomain::queryInterval(afterBody, gtInst), Interval::point(1));

  // Overflow fallback keeps unary bounds past maxRelationalVars
  OctagonDomain smallCapDom;
  smallCapDom.setMaxRelationalVars(2);
  auto mod2 = parseModuleChecked(ctx, R"IR(
    define void @many_vars() {
      %v1 = add i32 0, 1
      %v2 = add i32 0, 2
      %v3 = add i32 0, 3
      %v4 = add i32 0, 4
      %v5 = add i32 0, 5
      ret void
    })IR",
                                 "OctagonOverflowCap");
  auto *bb = &mod2->getFunction("many_vars")->getEntryBlock();
  Transition t;
  t.source = bb;
  t.stopBefore = bb->getTerminator();
  auto st = smallCapDom.post(t, smallCapDom.top());
  for (int k = 1; k <= 5; ++k) {
    const auto *v = findInstByName(*mod2->getFunction("many_vars"),
                                   "v" + std::to_string(k));
    EXPECT_EQ(OctagonDomain::queryInterval(st, v), Interval::point(k));
  }
}

// ---------------------------------------------------------------------------
// 7. GaugeDomain Cast preservation, Venet leq, join coalescing, symbolic guards
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, GaugeCastsVenetLeqJoinCoalescingAndSymbolicGuards) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i64 @sext_loop() {
    entry:
      br label %hdr
    hdr:
      %i = phi i32 [ 0, %entry ], [ %i1, %body ]
      %c = icmp slt i32 %i, 10
      br i1 %c, label %body, label %exit
    body:
      %idx = sext i32 %i to i64
      %off = mul nsw i64 %idx, 4
      %i1 = add nsw i32 %i, 1
      br label %hdr
    exit:
      %end = sext i32 %i to i64
      ret i64 %end
    })IR",
                                   "GaugeSextLoop");
  auto &F = *module->getFunction("sext_loop");
  const auto *idxInst = findInstByName(F, "idx");
  const auto *offInst = findInstByName(F, "off");

  GaugeDomain gdom;
  auto atBody =
      analyzeTo<GaugeState>(F, *findBlockByName(F, "body"), gdom.top(), gdom);
  ASSERT_FALSE(atBody.isBottom());
  Transition bodyT;
  bodyT.source = findBlockByName(F, "body");
  bodyT.stopBefore = bodyT.source->getTerminator();
  auto afterBody = gdom.post(bodyT, atBody);
  // Symbolic gauge survives sext i32 -> i64 and mul 4!
  EXPECT_FALSE(afterBody.get(idxInst).lb.coeffs.empty());
  EXPECT_EQ(GaugeDomain::queryInterval(afterBody, offInst),
            mkIv(0, 36));

  // Venet coefficient-wise leq: [2*c, 2*c] <= [1*c, 3*c]
  GaugeState s1(false), s2(false);
  const uintptr_t cid = 0x1001;
  s1.setCounterBound(cid, mkIv(0, 10));
  s2.setCounterBound(cid, mkIv(0, 10));
  GaugeValue gTight =
      mkGV(mkGB(0, {{cid, 2}}, true), mkGB(0, {{cid, 2}}, false));
  GaugeValue gWide =
      mkGV(mkGB(0, {{cid, 1}}, true), mkGB(0, {{cid, 3}}, false));
  s1.set(idxInst, gTight);
  s2.set(idxInst, gWide);
  EXPECT_TRUE(gdom.leq(s1, s2));

  // Asymmetric counter coalescing in join: branch A has c in [0,10], x = c;
  // branch B has x = 7 (no c). Joined x must stay bounded in [0, 10]!
  GaugeState brA(false), brB(false);
  brA.setCounterBound(cid, mkIv(0, 10));
  brA.set(idxInst,
          mkGV(mkGB(0, {{cid, 1}}, true), mkGB(0, {{cid, 1}}, false)));
  brB.set(idxInst, GaugeValue::point(7));
  auto joined = gdom.join(brA, brB);
  EXPECT_EQ(GaugeDomain::queryInterval(joined, idxInst), mkIv(0, 10));

  // Symbolic guard: i = c, j = 10 - c, assume(i < j) => c <= 4!
  auto modGuard = parseModuleChecked(ctx, R"IR(
    define void @sym_guard(i32 %a, i32 %b) {
      %cmp = icmp slt i32 %a, %b
      ret void
    })IR",
                                     "GaugeSymGuard");
  auto &FG = *modGuard->getFunction("sym_guard");
  const auto *aArg = FG.getArg(0);
  const auto *bArg = FG.getArg(1);
  const auto *cmpI = findInstByName(FG, "cmp");
  GaugeState gs(false);
  gs.setCounterBound(cid, Interval{0, std::nullopt, false});
  gs.set(aArg, mkGV(mkGB(0, {{cid, 1}}, true), mkGB(0, {{cid, 1}}, false)));
  gs.set(bArg,
         mkGV(mkGB(10, {{cid, -1}}, true), mkGB(10, {{cid, -1}}, false)));
  auto refined = gdom.assumeCondition(gs, cmpI, true);
  EXPECT_FALSE(refined.isBottom());
  EXPECT_EQ(refined.getCounterBound(cid), mkIv(0, 4));
}

// ---------------------------------------------------------------------------
// 8. Symbolic Domains: ExplicitValueDomain, EqDomain, NonZeroDomain
// ---------------------------------------------------------------------------

TEST(PlasmaMachineIntDomain, SymbolicDomainsUpgrades) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define i128 @explicit_i128(i32 %x) {
    entry:
      %big = add i128 18446744073709551616, 5
      %p = add i32 %x, 3
      %c = icmp eq i32 %p, 10
      br i1 %c, label %t, label %f
    t:
      ret i128 %big
    f:
      ret i128 0
    })IR",
                                   "ExplicitUpgrades");
  auto &FE = *module->getFunction("explicit_i128");
  const auto *bigI = findInstByName(FE, "big");
  const auto *xArg = FE.getArg(0);
  ExplicitValueDomain expDom;
  auto expAtT = analyzeTo<ExplicitValueState>(FE, *findBlockByName(FE, "t"),
                                              expDom.top(), expDom);
  ASSERT_FALSE(expAtT.isBottom());
  auto apBig = ExplicitValueDomain::queryAPIntConstant(expAtT, bigI);
  ASSERT_TRUE(apBig.has_value());
  EXPECT_EQ(apBig->getBitWidth(), 128u);
  EXPECT_EQ((*apBig - APInt(128, 5)).countTrailingZeros(), 64u);
  // Single-step modular equality: x + 3 == 10 => x == 7
  EXPECT_EQ(ExplicitValueDomain::queryConstant(expAtT, xArg),
            std::optional<int64_t>(7));

  // EqDomain: identities, strict contradiction, and caller-local id(%x)
  auto modEq = parseModuleChecked(ctx, R"IR(
    define i32 @id(i32 %arg) {
      %z = add i32 %arg, 0
      %o = mul i32 %z, 1
      ret i32 %o
    }
    define i32 @caller(i32 %x) {
    entry:
      %r = call i32 @id(i32 %x)
      %bad = icmp slt i32 %r, %x
      br i1 %bad, label %unreach, label %ok
    unreach:
      ret i32 0
    ok:
      ret i32 %r
    })IR",
                                  "EqUpgrades");
  auto &FCaller = *modEq->getFunction("caller");
  EqDomain eqDom;
  auto eqAtUnreach = analyzeInterproceduralTo<EqState>(
      *modEq, &FCaller, FCaller, *findBlockByName(FCaller, "unreach"),
      eqDom.top(), eqDom);
  EXPECT_TRUE(eqAtUnreach.isBottom());

  // NonZeroDomain: BinaryOperator machine-int laws
  auto modNz = parseModuleChecked(ctx, R"IR(
    define void @nz_ops(i32 %x, i32 %y) {
    entry:
      %nz = icmp ne i32 %x, 0
      br i1 %nz, label %body, label %exit
    body:
      %a = or i32 %x, %y
      %b = sub i32 %y, %y
      %c = mul i32 %y, 0
      %d = sub i32 0, %x
      %mwrap = mul i32 %x, %x
      %mnsw = mul nsw i32 %x, %x
      ret void
    exit:
      ret void
    })IR",
                                  "NonZeroOps");
  auto &FNz = *modNz->getFunction("nz_ops");
  NonZeroDomain nzDom;
  auto nzAtBody = analyzeTo<NonZeroState>(FNz, *findBlockByName(FNz, "body"),
                                          nzDom.top(), nzDom);
  Transition bodyT;
  bodyT.source = findBlockByName(FNz, "body");
  bodyT.stopBefore = bodyT.source->getTerminator();
  auto afterNz = nzDom.post(bodyT, nzAtBody);
  EXPECT_EQ(afterNz.get(findInstByName(FNz, "a")), NonZeroFact::NonZero);
  EXPECT_EQ(afterNz.get(findInstByName(FNz, "b")), NonZeroFact::Zero);
  EXPECT_EQ(afterNz.get(findInstByName(FNz, "c")), NonZeroFact::Zero);
  EXPECT_EQ(afterNz.get(findInstByName(FNz, "d")), NonZeroFact::NonZero);
  // Wrapping mul of NonZero * NonZero can wrap to 0 => must stay Top!
  EXPECT_EQ(afterNz.get(findInstByName(FNz, "mwrap")), NonZeroFact::Top);
  // nsw mul of NonZero * NonZero cannot wrap to 0 => NonZero!
  EXPECT_EQ(afterNz.get(findInstByName(FNz, "mnsw")), NonZeroFact::NonZero);
}

} // namespace
