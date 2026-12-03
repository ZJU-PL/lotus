#include "llvm/IR/Instructions.h"

#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Core/CompoundDomain.h"
#include "Verification/Plasma/Domain/Core/MemoryValueDomain.h"
#include "Verification/Plasma/Domain/Core/PartitioningDomain.h"
#include "Verification/Plasma/Domain/Core/ProductDomain.h"
#include "Verification/Plasma/Domain/Core/ReducedProductDomain.h"
#include "Verification/Plasma/Domain/Core/StatsWrapperDomain.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/NumericDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/TermToInterval.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/Plasma/Domain/Symbolic/TermNumericDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"
#include "gtest/gtest.h"

using namespace lotus::plasma;
using namespace lotus::unittest;
using namespace llvm;

namespace {
TEST(PlasmaDomain, MachineIntegerRegressions) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f() {
      %z = zext i8 -1 to i32
      %s = sext i1 true to i32
      %r = urem i8 -1, 7
      %a = add i8 127, 1
      %o = add i64 9223372036854775807, 1
      %d = sdiv i8 -12, 3
      %b = or i8 2, 4
      ret void
    })IR",
                                   "MachineIntegerRegressions");
  auto *bb = &module->getFunction("f")->getEntryBlock();
  Transition t;
  t.source = bb;
  t.stopBefore = bb->getTerminator();
  IntervalDomain id;
  CongruenceDomain cd;
  GaugeDomain gd;
  WrappedIntervalDomain wd;
  auto is = id.post(t, id.top());
  auto cs = cd.post(t, cd.top());
  auto gs = gd.post(t, gd.top());
  auto ws = wd.post(t, wd.top());
  int64_t expected[] = {255, -1, 3, -128, INT64_MIN, -4, 6};
  unsigned n = 0;
  for (auto &inst : *bb) {
    if (inst.isTerminator())
      break;
    SCOPED_TRACE(inst.getName().str());
    EXPECT_EQ(id.queryInterval(is, &inst), Interval::point(expected[n]));
    EXPECT_EQ(cd.queryInterval(cs, &inst), Interval::point(expected[n]));
    EXPECT_EQ(gd.queryInterval(gs, &inst), Interval::point(expected[n]));
    EXPECT_EQ(wd.queryInterval(ws, &inst), Interval::point(expected[n]));
    ++n;
  }
}

TEST(PlasmaDomain, ExplicitValuesUseMachineWidthForWrappingAndShifts) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f() {
      %wrapped = add i64 9223372036854775807, 1
      %shifted = shl i8 3, 2
      %logical = lshr i8 -1, 1
      ret void
    })IR",
                                   "ExplicitMachineArithmetic");
  auto *bb = &module->getFunction("f")->getEntryBlock();
  Transition t;
  t.source = bb;
  t.stopBefore = bb->getTerminator();
  ExplicitValueDomain domain;
  auto state = domain.post(t, domain.top());
  EXPECT_EQ(ExplicitValueDomain::queryConstant(
                state, &*std::next(bb->begin(), 0)),
            std::optional<int64_t>(std::numeric_limits<int64_t>::min()));
  EXPECT_EQ(ExplicitValueDomain::queryConstant(
                state, &*std::next(bb->begin(), 1)),
            std::optional<int64_t>(12));
  EXPECT_EQ(ExplicitValueDomain::queryConstant(
                state, &*std::next(bb->begin(), 2)),
            std::optional<int64_t>(127));
}

TEST(PlasmaDomain, GaugeExposesRepresentableMeet) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, "define void @f(i32 %x) { ret void }",
                                   "GaugeMeet");
  auto *x = module->getFunction("f")->getArg(0);
  GaugeDomain domain;
  EXPECT_TRUE(domain.supportsMeet());
  auto a = domain.top();
  auto b = domain.top();
  a.set(x, GaugeValue::fromInterval({0, 10, false}));
  b.set(x, GaugeValue::fromInterval({5, 15, false}));
  auto m = domain.meet(a, b);
  EXPECT_TRUE(domain.leq(m, a));
  EXPECT_TRUE(domain.leq(m, b));
  EXPECT_EQ(domain.queryInterval(m, x), (Interval{5, 10, false}));
}

TEST(PlasmaDomain, CongruenceLatticeAndLargeCRT) {
  std::vector<Congruence> values{Congruence::top(), Congruence::bottom()};
  for (int r = -8; r <= 8; ++r) {
    values.push_back(Congruence::constant(r));
    for (unsigned m = 2; m <= 8; ++m)
      values.push_back(Congruence::create(m, r));
  }
  for (const auto &a : values)
    for (const auto &b : values) {
      auto j = a.join(b), m = a.meet(b);
      ASSERT_TRUE(a.leq(j));
      ASSERT_TRUE(b.leq(j));
      ASSERT_EQ(j, b.join(a));
      ASSERT_EQ(m, b.meet(a));
      ASSERT_TRUE(m.leq(a));
      ASSERT_TRUE(m.leq(b));
      for (int x = -16; x <= 16; ++x)
        ASSERT_EQ(m.contains(x), a.contains(x) && b.contains(x));
    }
  auto a = Congruence::create(4294967291ULL, -1);
  auto b = Congruence::create(4294967279ULL, -1);
  auto m = a.meet(b);
  EXPECT_TRUE(m.leq(a));
  EXPECT_TRUE(m.leq(b));
  EXPECT_TRUE(m.contains(-1));
  EXPECT_GT(m.mod(), Integer(INT64_MAX));
  EXPECT_EQ(Congruence::create(3, 0).wrapToBitWidth(32, true),
            Congruence::create(3, 0));
  EXPECT_EQ(Congruence::create(6, 0).divide(Congruence::constant(3)),
            Congruence::create(2, 0));
}

TEST(PlasmaDomain, OctagonTightClosure) {
  OctagonMatrix matrix(2);
  matrix.set(1, 0, 2);  // x <= 1
  matrix.set(2, 3, -4); // y >= 2
  auto closed = matrix.strongClosure();
  EXPECT_EQ(closed.get(2, 0), std::optional<int64_t>(-1));
  OctagonMatrix impossible(1);
  impossible.set(1, 0, 1);
  impossible.set(0, 1, -1);
  EXPECT_TRUE(impossible.strongClosure().hasNegativeSelfLoop());
  auto again = closed.strongClosure();
  for (unsigned i = 0; i < 4; ++i)
    for (unsigned j = 0; j < 4; ++j)
      EXPECT_EQ(closed.get(i, j), again.get(i, j));
}

TEST(PlasmaDomain, ReducedProductWritesBackAndReducesWithinBlock) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i8 %x, i8 %k) {
      %even = mul i8 %k, 2
      %sum = add i8 %x, %even
      ret void
    })IR",
                                   "ProductReduction");
  auto *f = module->getFunction("f");
  IntervalDomain id;
  CongruenceDomain cd;
  ReducedNumericCongruenceDomain<IntervalDomain> product(id, cd);
  auto state = product.top();
  auto *x = f->getArg(0);
  state.first.set(x, {1, 8, false});
  state.second.set(x, Congruence::create(2, 0));
  state = product.assumeCondition(state, ConstantInt::getTrue(ctx));
  EXPECT_EQ(id.queryInterval(state.first, x), (Interval{2, 8, false}));
  state.first.set(x, Interval::point(4));
  state.second.set(x, Congruence::top());
  state = product.assumeCondition(state, ConstantInt::getTrue(ctx));
  EXPECT_EQ(cd.queryCongruence(state.second, x), Congruence::constant(4));
  EXPECT_TRUE(id.supportsMeet());
  EXPECT_TRUE(OctagonDomain().supportsMeet());
  EXPECT_TRUE(product.supportsMeet());
}

TEST(PlasmaDomain, LinearAssumptionsPropagateIntoOperands) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i32 %x, i32 %y) {
      %sum = add nsw i32 %x, %y
      %limit = icmp sle i32 %sum, 10
      %twice = mul nsw i32 %y, 2
      %affine = add nsw i32 %x, %twice
      %equal = icmp eq i32 %affine, 1
      ret void
    })IR",
                                   "LinearAssumptions");
  auto *f = module->getFunction("f");
  auto it = f->getEntryBlock().begin();
  const Value *limit = &*++it;
  ++it;
  ++it;
  const Value *equal = &*++it;
  IntervalDomain id;
  auto state = id.top();
  state.set(f->getArg(1), {4, 8, false});
  state = id.assumeCondition(state, limit);
  EXPECT_EQ(id.queryInterval(state, f->getArg(0)).hi,
            std::optional<int64_t>(6));
  CongruenceDomain cd;
  auto cs = cd.assumeCondition(cd.top(), equal);
  EXPECT_EQ(cd.queryCongruence(cs, f->getArg(0)), Congruence::create(2, 1));
}

TEST(PlasmaDomain, ScalarTransfersMatchConcreteBitvectors) {
  // Exhaust all 4-bit pairs, plus boundary values at larger widths. The oracle
  // uses concrete APInt operations, independently of ConstantRange transfer.
  const char *ops[] = {"add", "sub",  "mul",  "sdiv", "udiv", "srem", "urem",
                       "shl", "lshr", "ashr", "and",  "or",   "xor"};
  for (unsigned bits : {1u, 4u, 8u, 32u, 64u})
    for (const char *op : ops) {
      LLVMContext ctx;
      std::string type = "i" + std::to_string(bits);
      std::string ir = "define " + type + " @f(" + type + " %x, " + type +
                       " %y) { %r = " + op + " " + type + " %x, %y ret " +
                       type + " %r }";
      auto module = parseModuleChecked(ctx, ir.c_str(), "ScalarTransfers");
      auto *f = module->getFunction("f");
      auto *inst = &f->getEntryBlock().front();
      Transition t;
      t.source = &f->getEntryBlock();
      t.stopBefore = t.source->getTerminator();
      IntervalDomain id;
      CongruenceDomain cd;
      GaugeDomain gd;
      WrappedIntervalDomain wd;
      OctagonDomain od;
      std::vector<uint64_t> inputs;
      if (bits <= 4)
        for (uint64_t n = 0; n < (uint64_t{1} << bits); ++n)
          inputs.push_back(n);
      else
        inputs = {0,
                  1,
                  2,
                  3,
                  APInt::getSignedMaxValue(bits).getZExtValue(),
                  APInt::getSignedMinValue(bits).getZExtValue(),
                  APInt::getMaxValue(bits).getZExtValue()};
      for (auto av : inputs)
        for (auto bv : inputs) {
          APInt a(bits, av), b(bits, bv), expected(bits, 0);
          switch (inst->getOpcode()) {
          case Instruction::Add:
            expected = a + b;
            break;
          case Instruction::Sub:
            expected = a - b;
            break;
          case Instruction::Mul:
            expected = a * b;
            break;
          case Instruction::SDiv:
            if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes()))
              continue;
            expected = a.sdiv(b);
            break;
          case Instruction::UDiv:
            if (b.isZero())
              continue;
            expected = a.udiv(b);
            break;
          case Instruction::SRem:
            if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes()))
              continue;
            expected = a.srem(b);
            break;
          case Instruction::URem:
            if (b.isZero())
              continue;
            expected = a.urem(b);
            break;
          case Instruction::Shl:
            if (bv >= bits)
              continue;
            expected = a.shl(bv);
            break;
          case Instruction::LShr:
            if (bv >= bits)
              continue;
            expected = a.lshr(bv);
            break;
          case Instruction::AShr:
            if (bv >= bits)
              continue;
            expected = a.ashr(bv);
            break;
          case Instruction::And:
            expected = a & b;
            break;
          case Instruction::Or:
            expected = a | b;
            break;
          case Instruction::Xor:
            expected = a ^ b;
            break;
          default:
            FAIL();
          }
          auto signedValue = [bits](const APInt &n) {
            return bits == 1 ? static_cast<int64_t>(n.getZExtValue())
                             : n.getSExtValue();
          };
          auto is = id.top();
          auto cs = cd.top();
          auto gs = gd.top();
          auto ws = wd.top();
          auto os = od.top();
          for (unsigned n = 0; n < 2; ++n) {
            auto *arg = f->getArg(n);
            auto value = signedValue(n == 0 ? a : b);
            is.set(arg, Interval::point(value));
            cs.set(arg, Congruence::constant(value));
            gs.set(arg, GaugeValue::point(value));
            ws.set(arg, WrappedInterval::point(n == 0 ? av : bv, bits));
            od.refineInterval(os, arg, Interval::point(value));
          }
          const auto want = Interval::point(signedValue(expected));
          SCOPED_TRACE(std::string(op) + " i" + std::to_string(bits) + " " +
                       std::to_string(av) + "," + std::to_string(bv));
          ASSERT_EQ(id.queryInterval(id.post(t, is), inst), want);
          ASSERT_EQ(cd.queryInterval(cd.post(t, cs), inst), want);
          ASSERT_EQ(gd.queryInterval(gd.post(t, gs), inst), want);
          ASSERT_EQ(wd.queryInterval(wd.post(t, ws), inst), want);
          auto oct = od.queryInterval(od.post(t, os), inst);
          ASSERT_TRUE(IntervalDomain::intervalLeq(want, oct));
        }
    }
}

TEST(PlasmaDomain, NumericalAPIProjectionRenamingAndBackwardAssignment) {
  LLVMContext ctx;
  auto module = parseModuleChecked(
      ctx, "define void @f(i32 %x, i32 %y, i32 %z, i32 %w) { ret void }",
      "NumericAPI");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1);
  auto *z = f->getArg(2), *w = f->getArg(3);
  IntervalDomain domain;
  NumericDomain<IntervalDomain> api(domain);
  auto state = domain.top();
  state.set(x, {0, 10, false});
  state.set(y, Interval::point(7));
  LinearExpression projected;
  projected.terms[x] = 1;
  projected.terms[y] = 1;
  EXPECT_EQ(api.query(state, projected), (Interval{7, 17, false}));
  state.set(x, {-2, -1, false});
  EXPECT_EQ(api.queryUnsigned(state, x),
            (Interval{4294967294LL, 4294967295LL, false}));
  state.set(x, {0, 10, false});
  auto renamed = api.rename(state, {{x, y}, {y, x}});
  EXPECT_EQ(api.query(renamed, x), Interval::point(7));
  EXPECT_EQ(api.query(renamed, y), (Interval{0, 10, false}));
  EXPECT_TRUE(api.query(api.project(state, {x}), y).isTop());
  LinearExpression expression;
  expression.constant = 1;
  expression.terms[x] = 1;
  auto post = domain.top();
  post.set(x, Interval::point(5));
  EXPECT_EQ(api.query(api.backwardAssign(state, post, x, expression), x),
            Interval::point(4));
  EXPECT_FALSE(api.toConstraints(state).empty());
  CongruenceDomain cd;
  NumericDomain<CongruenceDomain> ca(cd);
  auto cs = cd.top();
  cs.set(x, Congruence::create(3, 1));
  cs = ca.rename(cs, {{x, y}});
  EXPECT_EQ(cs.get(y), Congruence::create(3, 1));
  LinearExpression parity;
  parity.terms[x] = 1;
  parity.terms[y] = 2;
  parity.constant = -1;
  auto constrained = ca.add(cd.top(), {{parity, LinearRelation::Equal}});
  EXPECT_EQ(constrained.get(x), Congruence::create(2, 1));
  OctagonDomain od;
  NumericDomain<OctagonDomain> oa(od);
  LinearExpression relation;
  relation.terms[x] = 1;
  relation.terms[y] = -1;
  relation.constant = -3;
  auto relational = oa.add(od.top(), {{relation, LinearRelation::LessEqual}});
  EXPECT_TRUE(oa.entails(relational, {relation, LinearRelation::LessEqual}));
  OctagonMatrix matrix(2);
  matrix.set(0, 2, 0);
  matrix.set(2, 0, 0);
  matrix.set(1, 0, 8);
  matrix.set(0, 1, -8);
  OctagonState os({{x, 0}, {y, 1}}, matrix);
  os = oa.rename(os, {{x, z}, {y, w}});
  EXPECT_EQ(oa.query(os, z), Interval::point(4));
  EXPECT_EQ(oa.query(os, w), Interval::point(4));
  os = oa.forget(os, z);
  EXPECT_EQ(oa.query(os, w), Interval::point(4));
  EXPECT_THROW(api.rename(state, {{x, z}, {y, z}}), std::invalid_argument);
}

TEST(PlasmaDomain, TermToIntervalCoversMachineArithmeticAndCasts) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i8 %x) {
      %mul = mul i8 %x, 3
      %shift = shl i8 %mul, 1
      %wide = zext i8 %shift to i32
      ret void
    })IR",
                                   "TermIntervalArithmetic");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0);
  std::unordered_map<const llvm::Value *, Interval> values;
  values[x] = Interval{1, 2, false};
  auto &mul = *std::next(f->getEntryBlock().begin(), 0);
  auto &shift = *std::next(f->getEntryBlock().begin(), 1);
  auto &wide = *std::next(f->getEntryBlock().begin(), 2);
  EXPECT_EQ(TermToInterval::evaluate(&mul, values), (Interval{3, 6, false}));
  EXPECT_EQ(TermToInterval::evaluate(&shift, values), (Interval{6, 12, false}));
  EXPECT_EQ(TermToInterval::evaluate(&wide, values), (Interval{6, 12, false}));
}

TEST(PlasmaDomain, GaugeCounterLifecycleAndSymbolicMemory) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, "define void @f(i32 %x) { ret void }",
                                   "GaugeCounters");
  auto *x = module->getFunction("f")->getArg(0);
  GaugeDomain domain;
  auto state = domain.top();
  GaugeDomain::counterInit(state, 1, 2);
  GaugeValue value = GaugeValue::point(3);
  value.lb.coeffs[1] = 4;
  value.ub.coeffs[1] = 4;
  state.set(x, value);
  RegionKey key{1, 0, 4, false};
  state.regionMemory().strongUpdate(key, value);
  EXPECT_EQ(domain.queryInterval(state, x), Interval::point(11));
  GaugeDomain::counterIncrement(state, 1, 3);
  EXPECT_EQ(domain.queryInterval(state, x), Interval::point(11));
  EXPECT_EQ(state.regionMemory().lookup(key).toInterval(state.counterBounds()),
            Interval::point(11));
  GaugeDomain::counterForget(state, 1);
  EXPECT_EQ(domain.queryInterval(state, x), Interval::point(11));
  EXPECT_TRUE(state.get(x).lb.coeffs.empty());
  EXPECT_TRUE(state.regionMemory().lookup(key).lb.coeffs.empty());
  GaugeValue divisible = GaugeValue::point(4);
  divisible.lb.coeffs[1] = 2;
  divisible.ub.coeffs[1] = 2;
  auto divided = divisible.divideExact(2);
  ASSERT_TRUE(divided.has_value());
  EXPECT_EQ(divided->toInterval({{1, Interval{0, 3, false}}}),
            (Interval{2, 5, false}));
  state.setCounterBound(1, {0, 10, false});
  state.setCounterBound(2, {3, 4, false});
  value = GaugeValue::point(0);
  value.lb.coeffs = {{1, 1}, {2, 1}};
  value.ub.coeffs = value.lb.coeffs;
  state.set(x, value);
  GaugeDomain::refineInterval(state, x, {std::nullopt, 8, false});
  EXPECT_EQ(state.getCounterBound(1).hi, std::optional<int64_t>(5));
}

TEST(PlasmaDomain, CongruenceNonSingletonBitwiseAndUnsignedRemainder) {
  for (unsigned width : {4u, 8u})
    for (unsigned m : {2u, 3u, 4u, 6u})
      for (int r = 0; r < 4; ++r) {
        auto c = Congruence::create(m, r);
        for (unsigned mask : {0u, 1u, 3u, 7u})
          for (unsigned op :
               {Instruction::And, Instruction::Or, Instruction::Xor}) {
            auto result = c.bitwise(op, Congruence::constant(mask), width);
            for (int x = -(1 << (width - 1)); x < (1 << (width - 1)); ++x)
              if (c.contains(x)) {
                APInt a(width, x), b(width, mask);
                APInt answer = op == Instruction::And  ? (a & b)
                               : op == Instruction::Or ? (a | b)
                                                       : (a ^ b);
                EXPECT_TRUE(result.contains(answer.getSExtValue()));
              }
          }
      }
}

TEST(PlasmaDomain, BooleanSignedComparisonsPoisonAndWideFallback) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i128 %wide, i8 %x) {
      %cmp = icmp slt i1 true, false
      %poison = add nsw i8 127, 1
      %shift = shl i8 %x, 8
      ret void
    })IR",
                                   "IntegerBoundaries");
  auto *f = module->getFunction("f");
  auto *cmp = &f->getEntryBlock().front();
  auto *poison = cmp->getNextNode();
  auto *shift = poison->getNextNode();
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  GaugeDomain gd;
  CongruenceDomain cd;
  WrappedIntervalDomain wd;
  auto gs = gd.post(edge, gd.top());
  auto cs = cd.post(edge, cd.top());
  EXPECT_EQ(gd.queryInterval(gs, cmp), Interval::point(1));
  EXPECT_EQ(cd.queryInterval(cs, cmp), Interval::point(1));
  EXPECT_TRUE(IntervalDomain::intervalLeq(Interval{-128, 127, false},
                                          gd.queryInterval(gs, poison)));
  EXPECT_TRUE(cd.queryCongruence(cs, shift).isTop());
  EXPECT_TRUE(wd.queryInterval(wd.top(), f->getArg(0)).isTop());
}

TEST(PlasmaDomain, PointerMeetPreservesSharedNullAlternative) {
  const auto a = PointerAbstractValue::singleton(1, Interval::point(0),
                                                 Interval::point(8), true);
  const auto b = PointerAbstractValue::singleton(1, Interval::point(4),
                                                 Interval::point(8), true);
  const auto common = a.narrow(b);
  EXPECT_TRUE(common.isDefinitelyNull());
  EXPECT_TRUE(PointerAbstractValue::nullPtr().leq(common));
  auto unknown = PointerAbstractValue::top();
  unknown.offset = Interval::point(2);
  unknown.allocBytes = Interval::point(8);
  EXPECT_TRUE(a.narrow(unknown).isDefinitelyNull());
  EXPECT_EQ(a.narrow(unknown), unknown.narrow(a));
  EXPECT_TRUE(PointerAbstractValue::nullPtr().leq(unknown));
}

TEST(PlasmaDomain, GaugeInclusionShiftsAllCountersTogether) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, "define void @f(i32 %x) { ret void }",
                                   "GaugeInclusion");
  auto *x = module->getFunction("f")->getArg(0);
  GaugeDomain domain;
  auto a = domain.top(), b = domain.top();
  GaugeValue zero = GaugeValue::point(0);
  zero.lb.coeffs = {{1, 1}, {2, 1}};
  zero.ub.coeffs = zero.lb.coeffs;
  a.set(x, zero);
  a.setCounterBound(1, Interval::point(0));
  a.setCounterBound(2, Interval::point(0));
  auto one = zero;
  one.lb.constant = -1;
  one.ub.constant = -1;
  b.set(x, one);
  b.setCounterBound(1, Interval::point(1));
  b.setCounterBound(2, Interval::point(1));
  ASSERT_EQ(domain.queryInterval(a, x), Interval::point(0));
  ASSERT_EQ(domain.queryInterval(b, x), Interval::point(1));
  EXPECT_FALSE(domain.leq(a, b));
  one.lb.constant = -2;
  one.ub.constant = -2;
  b.set(x, one);
  EXPECT_TRUE(domain.leq(a, b));
}

TEST(PlasmaDomain, CongruenceReexecutionHavocsUnknownResults) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    declare i32 @nondet()
    declare i8* @unknown_pointer()
    define void @f(float %arg) {
      %call = call i32 @nondet()
      %pointer = call i8* @unknown_pointer()
      %bits = bitcast float %arg to i32
      ret void
    })IR",
                                   "CongruenceReexecution");
  auto *f = module->getFunction("f");
  auto *call = &f->getEntryBlock().front(), *pointer = call->getNextNode(),
       *bits = pointer->getNextNode();
  CongruenceDomain domain;
  auto state = domain.top();
  state.set(call, Congruence::constant(7));
  state.set(bits, Congruence::constant(42));
  state.setPtrAlignment(pointer, Congruence::create(16, 0));
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto result = domain.post(edge, state);
  EXPECT_TRUE(result.get(call).isTop());
  EXPECT_TRUE(result.get(bits).isTop());
  EXPECT_TRUE(result.getPtrAlignment(pointer).isTop());
}

TEST(PlasmaDomain, GaugeMeetSymmetricCounterAlignmentAndContradiction) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i32 %x, i32 %y, i32 %z) {
      ret void
    })IR",
                                   "GaugeMeetFull");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0);
  auto *y = f->getArg(1);
  auto *z = f->getArg(2);
  GaugeDomain domain;

  // 1. Functional counter alignment preserves affine relations from both sides.
  auto a = domain.top();
  a.setCounterBound(1, {0, 10, false});
  GaugeValue gxA = GaugeValue::point(0);
  gxA.lb.coeffs[1] = 1;
  gxA.ub.coeffs[1] = 1;
  a.set(x, gxA); // x = c1, c1 in [0, 10]

  auto b = domain.top();
  b.setCounterBound(2, {2, 8, false});
  GaugeValue gxB = GaugeValue::point(0);
  gxB.lb.coeffs[2] = 1;
  gxB.ub.coeffs[2] = 1;
  GaugeValue gyB = GaugeValue::point(1);
  gyB.lb.coeffs[2] = 2;
  gyB.ub.coeffs[2] = 2;
  b.set(x, gxB); // x = c2
  b.set(y, gyB); // y = 1 + 2*c2, c2 in [2, 8] => [5, 17]

  EXPECT_EQ(domain.meet(a, domain.top()), a);
  EXPECT_EQ(domain.meet(domain.top(), a), a);
  EXPECT_TRUE(domain.isBottom(domain.meet(a, domain.bottom())));
  EXPECT_TRUE(domain.isBottom(domain.meet(domain.bottom(), a)));

  const auto mAB = domain.meet(a, b);
  const auto mBA = domain.meet(b, a);
  ASSERT_FALSE(domain.isBottom(mAB));
  ASSERT_FALSE(domain.isBottom(mBA));
  EXPECT_EQ(domain.queryInterval(mAB, x), (Interval{2, 8, false}));
  EXPECT_EQ(domain.queryInterval(mAB, y), (Interval{5, 17, false}));
  EXPECT_EQ(domain.queryInterval(mBA, x), (Interval{2, 8, false}));
  EXPECT_EQ(domain.queryInterval(mBA, y), (Interval{5, 17, false}));
  EXPECT_TRUE(domain.leq(mAB, a));
  EXPECT_TRUE(domain.leq(mAB, b));

  // 2. Colliding unrelated counter IDs are alpha-renamed rather than conflated.
  auto left = domain.top();
  left.setCounterBound(1, {1, 3, false});
  left.set(x, gxA.scale(2)); // x = 2 * c1 in [2, 6]
  auto right = domain.top();
  right.setCounterBound(1, {2, 4, false});
  right.set(z, gxA.scale(3)); // z = 3 * d1 in [6, 12]
  const auto separated = domain.meet(left, right);
  EXPECT_FALSE(domain.isBottom(separated));
  EXPECT_EQ(domain.queryInterval(separated, x), (Interval{2, 6, false}));
  EXPECT_EQ(domain.queryInterval(separated, z), (Interval{6, 12, false}));

  // 3. Incompatible functional counter shifts collapse cleanly to bottom.
  auto ca = domain.top();
  ca.setCounterBound(1, {0, 10, false});
  ca.set(x, gxA);
  ca.set(y, gxA);
  auto cb = domain.top();
  cb.setCounterBound(2, {0, 10, false});
  cb.set(x, gxB);
  GaugeValue gxBPlusOne = gxB;
  gxBPlusOne.lb.constant = 1;
  gxBPlusOne.ub.constant = 1;
  cb.set(y, gxBPlusOne);
  EXPECT_TRUE(domain.isBottom(domain.meet(ca, cb)));
}

TEST(PlasmaDomain, WrappedIntervalMeetAndIntervalNarrowWithThresholds) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i32 %x, i32 %y, i32 %z, i8* %p) {
      %c = add nsw i32 %x, 1
      ret void
    })IR",
                                   "WrappedMeetAndThresholds");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0);
  auto *y = f->getArg(1);
  auto *z = f->getArg(2);
  auto *p = f->getArg(3);

  WrappedIntervalDomain wdom;
  EXPECT_TRUE(wdom.supportsMeet());
  auto wa = wdom.top();
  auto wb = wdom.top();
  wa.set(x, WrappedInterval::makeRange(0, 10, 32));
  wb.set(x, WrappedInterval::makeRange(4, 20, 32));
  wa.setOrigin(y, {x, 2, 1});
  wb.setOrigin(y, {x, 2, 1});
  wb.setOrigin(z, {x, 5, 1});
  RegionKey rk{1, 0, 4, false};
  wa.wrappedRegionMemory()[rk] = WrappedInterval::makeRange(0, 10, 32);
  wb.zeroInitRegions().insert(1);
  wa.setPointer(p, PointerAbstractValue::singleton(1, {0, 8, false},
                                                   Interval::point(16), true));
  wb.setPointer(p, PointerAbstractValue::singleton(1, {4, 12, false},
                                                   Interval::point(16), false));

  const auto met = wdom.meet(wa, wb);
  ASSERT_FALSE(wdom.isBottom(met));
  EXPECT_TRUE(wdom.leq(met, wa));
  EXPECT_TRUE(wdom.leq(met, wb));
  EXPECT_EQ(wdom.queryInterval(met, x), (Interval{4, 10, false}));
  ASSERT_TRUE(met.getOrigin(y).has_value());
  ASSERT_TRUE(met.getOrigin(z).has_value());
  EXPECT_TRUE(met.zeroInitRegions().count(1) != 0);
  EXPECT_EQ(met.wrappedRegionMemory().at(rk),
            WrappedInterval::point(0, 32));
  ASSERT_TRUE(met.getPointer(p).has_value());
  EXPECT_FALSE(met.getPointer(p)->mayBeNull);
  EXPECT_EQ(met.getPointer(p)->offset, (Interval{4, 8, false}));

  auto bad = wdom.top();
  bad.set(x, WrappedInterval::makeRange(50, 60, 32));
  EXPECT_TRUE(wdom.isBottom(wdom.meet(wa, bad)));

  IntervalDomain idom;
  auto ia = idom.top();
  auto ib = idom.top();
  ia.set(x, {16, 64, false});
  ia.set(y, {0, std::nullopt, false});
  ia.set(z, {0, 77, false});
  ib.set(x, {20, 50, false});
  ib.set(y, {5, 32, false});
  ib.set(z, {10, 50, false});
  const auto narrowed = idom.narrowWithThresholds(ia, ib, {16, 32, 64});
  EXPECT_EQ(idom.queryInterval(narrowed, x), (Interval{20, 50, false}));
  EXPECT_EQ(idom.queryInterval(narrowed, y), (Interval{0, 32, false}));
  EXPECT_EQ(idom.queryInterval(narrowed, z), (Interval{0, 77, false}));
}

TEST(PlasmaDomain, PolymorphicBackwardPostThroughAbstractDomainAndProducts) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i32 %x) {
    entry:
      %y = add nsw i32 %x, 1
      br label %exit
    exit:
      ret void
    })IR",
                                   "PolymorphicBackward");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0);
  auto *entry = &f->getEntryBlock();
  auto *exitBB = entry->getNextNode();
  auto *y = &entry->front();
  Transition edge = Transition::makeEdge(1, entry, exitBB);

  auto checkBackward = [&](auto &dom, auto makeState) {
    AbstractDomain<Transition, typename std::decay_t<decltype(dom)>::State> *abs =
        &dom;
    EXPECT_TRUE(abs->supportsBackwardPost());
    auto preInv = dom.top();
    auto postSt = makeState(y, {5, 10, false});
    auto back = abs->backwardPost(edge, preInv, postSt);
    EXPECT_FALSE(abs->isBottom(back));
    EXPECT_EQ(dom.queryInterval(back, x), (Interval{4, 9, false}));
  };

  IntervalDomain idom;
  checkBackward(idom, [&](const Value *v, Interval iv) {
    auto s = idom.top();
    s.set(v, iv);
    return s;
  });
  WrappedIntervalDomain wdom;
  checkBackward(wdom, [&](const Value *v, Interval iv) {
    auto s = wdom.top();
    s.set(v, WrappedInterval::makeRange(static_cast<uint64_t>(*iv.lo),
                                        static_cast<uint64_t>(*iv.hi), 32));
    return s;
  });
  SplitWrappedIntervalDomain swdom;
  checkBackward(swdom, [&](const Value *v, Interval iv) {
    auto s = swdom.top();
    s.set(v, SplitWrappedInterval::fromSignedRange(*iv.lo, *iv.hi, 32));
    return s;
  });
  ZoneDomain zdom;
  checkBackward(zdom, [&](const Value *v, Interval iv) {
    auto s = zdom.top();
    ZoneDomain::refineInterval(s, v, iv);
    return s;
  });
  OctagonDomain odom;
  checkBackward(odom, [&](const Value *v, Interval iv) {
    auto s = odom.top();
    OctagonDomain::refineInterval(s, v, iv);
    return s;
  });
  PackedZoneDomain pzdom;
  checkBackward(pzdom, [&](const Value *v, Interval iv) {
    auto s = pzdom.top();
    PackedZoneDomain::refineInterval(s, v, iv);
    return s;
  });
  PackedOctagonDomain podom;
  checkBackward(podom, [&](const Value *v, Interval iv) {
    auto s = podom.top();
    PackedOctagonDomain::refineInterval(s, v, iv);
    return s;
  });

  KnownBitsDomain kbdom;
  AbstractDomain<Transition, KnownBitsState> *kbAbs = &kbdom;
  EXPECT_TRUE(kbAbs->supportsBackwardPost());
  GaugeDomain gdom;
  AbstractDomain<Transition, GaugeState> *gAbs = &gdom;
  EXPECT_TRUE(gAbs->supportsBackwardPost());

  ReducedSplitWrappedKnownBitsDomain swkb;
  AbstractDomain<Transition, ReducedSplitWrappedKnownBitsState> *swkbAbs = &swkb;
  EXPECT_TRUE(swkbAbs->supportsBackwardPost());
  auto swkbPost = swkb.top();
  swkbPost.splitWrapped.set(y, SplitWrappedInterval::fromSignedRange(5, 10, 32));
  swkb.reduce(swkbPost);
  auto swkbBack = swkbAbs->backwardPost(edge, swkb.top(), swkbPost);
  EXPECT_EQ(swkb.queryInterval(swkbBack, x), (Interval{4, 9, false}));

  ZoneSplitWrappedDomain redDom;
  AbstractDomain<Transition, ZoneSplitWrappedDomain::State> *redAbs = &redDom;
  EXPECT_TRUE(redAbs->supportsBackwardPost());
  auto redPost = redDom.top();
  ZoneDomain::refineInterval(redPost.first, y, {5, 10, false});
  redDom.reduce(redPost);
  auto redBack = redAbs->backwardPost(edge, redDom.top(), redPost);
  EXPECT_EQ(redDom.queryInterval(redBack, x), (Interval{4, 9, false}));

  CongruenceDomain congDom;
  ReducedNumericCongruenceDomain<IntervalDomain> congProd(idom, congDom);
  AbstractDomain<Transition, decltype(congProd)::State> *congAbs = &congProd;
  EXPECT_TRUE(congAbs->supportsBackwardPost());
  auto cpPost = congProd.top();
  cpPost.first.set(y, Interval::point(6));
  cpPost.second.set(y, Congruence::constant(6));
  auto cpBack = congAbs->backwardPost(edge, congProd.top(), cpPost);
  EXPECT_EQ(congProd.queryInterval(cpBack, x), Interval::point(5));

  PartitioningDomain<Transition, IntervalDomain> partDom(idom);
  PlasmaStats stats;
  StatsWrapperDomain<Transition,
                     PartitioningDomain<Transition, IntervalDomain>::State>
      wrappedPart(stats, partDom);
  EXPECT_TRUE(wrappedPart.supportsBackwardPost());
  auto wpBack = wrappedPart.backwardPost(edge, partDom.top(),
                                         partDom.lift([&] {
                                           auto s = idom.top();
                                           s.set(y, Interval::point(7));
                                           return s;
                                         }()));
  EXPECT_EQ(partDom.queryInterval(wpBack, x), Interval::point(6));
}

TEST(PlasmaDomain, NonRelationalAndSymbolicVariableTransforms) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f(i32 %a, i32 %b, i32 %c, i8* %p, i8* %q) {
      ret void
    })IR",
                                   "NonRelTransforms");
  auto *f = module->getFunction("f");
  auto *a = f->getArg(0);
  auto *b = f->getArg(1);
  auto *c = f->getArg(2);
  auto *p = f->getArg(3);
  auto *q = f->getArg(4);

  // IntervalDomain + minimize
  {
    IntervalDomain id;
    auto s = id.top();
    s.set(a, {1, 5, false});
    s.set(b, {10, 20, false});
    s.setPointer(p, PointerAbstractValue::nullPtr());
    auto ex = id.expand(s, a, c);
    EXPECT_EQ(id.queryInterval(ex, c), (Interval{1, 5, false}));
    ex = id.forget(ex, std::vector<const Value *>{a, p});
    EXPECT_TRUE(id.queryInterval(ex, a).isTop());
    EXPECT_TRUE(id.queryPointer(ex, p).isTop());
    auto pr = id.project(ex, {b});
    EXPECT_TRUE(id.queryInterval(pr, c).isTop());
    EXPECT_EQ(id.queryInterval(pr, b), (Interval{10, 20, false}));
    auto rn = id.rename(pr, {{b, a}});
    EXPECT_TRUE(id.queryInterval(rn, b).isTop());
    EXPECT_EQ(id.queryInterval(rn, a), (Interval{10, 20, false}));
    auto minS = id.minimize(rn);
    EXPECT_EQ(minS, rn);
    EXPECT_TRUE(id.isBottom(id.minimize(id.bottom())));
    EXPECT_THROW(id.rename(s, {{a, b}, {c, b}}), std::invalid_argument);
    EXPECT_THROW(id.expand(s, a, p), std::invalid_argument);
  }

  // Congruence, WrappedInterval, SplitWrappedInterval, KnownBits
  {
    CongruenceDomain cd;
    auto cs = cd.top();
    cs.set(a, Congruence::create(4, 2));
    cs = cd.expand(cs, a, b);
    EXPECT_EQ(cs.get(b), Congruence::create(4, 2));
    cs = cd.rename(cs, {{a, b}, {b, c}});
    EXPECT_TRUE(cs.get(a).isTop());
    EXPECT_EQ(cs.get(b), Congruence::create(4, 2));
    EXPECT_EQ(cs.get(c), Congruence::create(4, 2));
    cs = cd.project(cs, {b});
    EXPECT_TRUE(cs.get(c).isTop());
    EXPECT_EQ(cd.minimize(cs).get(b), Congruence::create(4, 2));

    WrappedIntervalDomain wd;
    auto ws = wd.top();
    ws.set(a, WrappedInterval::makeRange(2, 6, 32));
    ws.setOrigin(b, {a, 1, 1});
    ws = wd.expand(ws, a, c);
    EXPECT_EQ(wd.queryInterval(ws, c), (Interval{2, 6, false}));
    ws = wd.forget(ws, a);
    EXPECT_FALSE(ws.getOrigin(b).has_value());

    SplitWrappedIntervalDomain swd;
    auto sws = swd.top();
    sws.set(a, SplitWrappedInterval::fromSignedRange(3, 9, 32));
    sws = swd.expand(sws, a, b);
    EXPECT_EQ(swd.queryInterval(sws, b), (Interval{3, 9, false}));
    sws = swd.project(sws, {b});
    EXPECT_TRUE(swd.queryInterval(sws, a).isTop());

    KnownBitsDomain kbd;
    auto kbs = kbd.top();
    kbs.set(a, KnownBitsValue::constant(llvm::APInt(32, 12)));
    kbs = kbd.expand(kbs, a, b);
    EXPECT_EQ(kbd.queryInterval(kbs, b), Interval::point(12));
    kbs = kbd.rename(kbs, {{b, c}});
    EXPECT_FALSE(kbs.get(b).has_value());
    EXPECT_EQ(kbd.queryInterval(kbs, b), machine_integer::range(32));
    EXPECT_EQ(kbd.queryInterval(kbs, c), Interval::point(12));
  }

  // Symbolic domains + Non-relational reduced products
  {
    SignDomain sd;
    auto ss = sd.top();
    ss.set(a, SignValue(SignValue::Kind::GTZ));
    ss = sd.expand(ss, a, b);
    EXPECT_EQ(ss.get(b), SignValue(SignValue::Kind::GTZ));
    ss = sd.rename(ss, {{a, c}, {b, a}});
    EXPECT_EQ(ss.get(c), SignValue(SignValue::Kind::GTZ));
    EXPECT_EQ(ss.get(a), SignValue(SignValue::Kind::GTZ));
    ss = sd.project(ss, {c});
    EXPECT_TRUE(ss.get(a).isTop());

    ExplicitValueDomain ed;
    auto es = ed.top();
    es.set(a, ExplicitValue::constant(llvm::APInt(32, 7)));
    es = ed.expand(es, a, b);
    EXPECT_EQ(ExplicitValueDomain::queryConstant(es, b),
              std::optional<int64_t>(7));
    es = ed.forget(es, std::vector<const Value *>{a, b});
    EXPECT_EQ(ExplicitValueDomain::queryConstant(es, a), std::nullopt);
    EXPECT_EQ(ExplicitValueDomain::queryConstant(es, b), std::nullopt);

    NonZeroDomain nzd;
    auto nzs = nzd.top();
    nzs.set(p, NonZeroFact::NonZero);
    nzs = nzd.expand(nzs, p, q);
    EXPECT_EQ(nzs.get(q), NonZeroFact::NonZero);
    nzs = nzd.project(nzs, {q});
    EXPECT_TRUE(nzs.get(p) == NonZeroFact::Top);

    UninitializedDomain ud;
    auto us = ud.top();
    us.setScalar(a, UninitializedValue::initialized());
    us = ud.expand(us, a, b);
    EXPECT_EQ(us.getScalar(b), UninitializedValue::initialized());

    LifetimeDomain ld;
    auto ls = ld.top();
    ls.setPointer(p, PointerAbstractValue::singleton(1));
    ls = ld.rename(ls, {{p, q}});
    ASSERT_TRUE(ls.getPointer(q).has_value());
    EXPECT_EQ(ls.getPointer(q)->singleKnownRegionId(),
              std::optional<uint32_t>(1));
    EXPECT_TRUE(ld.isTop(ld.forget(ls, q)));

    ReducedSplitWrappedKnownBitsDomain swkb;
    auto rp = swkb.top();
    rp.splitWrapped.set(a, SplitWrappedInterval::fromSignedRange(4, 7, 32));
    rp.knownBits.set(a, KnownBitsValue::fromConstantRange(
                            llvm::ConstantRange(llvm::APInt(32, 6),
                                                llvm::APInt(32, 8))));
    swkb.reduce(rp);
    rp = swkb.expand(rp, a, b);
    EXPECT_EQ(swkb.queryInterval(rp, b), (Interval{6, 7, false}));
    rp = swkb.project(rp, {b});
    EXPECT_FALSE(rp.splitWrapped.get(a).has_value());
    EXPECT_FALSE(rp.knownBits.get(a).has_value());
    EXPECT_EQ(swkb.queryInterval(rp, a), machine_integer::range(32));
    rp = swkb.minimize(rp);
    EXPECT_EQ(swkb.queryInterval(rp, b), (Interval{6, 7, false}));

    ReducedSignExplicitValueDomain rse;
    auto rses = rse.top();
    rses.sign.set(a, SignValue(SignValue::Kind::LTZ));
    rses.explicitVal.set(a, ExplicitValue::constant(llvm::APInt(32, -5)));
    rses = rse.expand(rses, a, b);
    EXPECT_EQ(rse.queryInterval(rses, b), Interval::point(-5));
    rses = rse.forget(rses, a);
    EXPECT_TRUE(rses.sign.get(a).isTop());
    EXPECT_EQ(ExplicitValueDomain::queryConstant(rses.explicitVal, a),
              std::nullopt);
    EXPECT_EQ(rse.queryInterval(rses, a), machine_integer::range(32));

    IntervalDomain id;
    CongruenceDomain cd;
    ReducedNumericCongruenceDomain<IntervalDomain> rnc(id, cd);
    auto rncs = rnc.top();
    rncs.first.set(a, {1, 8, false});
    rncs.second.set(a, Congruence::create(4, 2)); // [2, 6]
    rncs = rnc.expand(rncs, a, b);
    EXPECT_EQ(rnc.queryInterval(rncs, b), (Interval{2, 6, false}));
    rncs = rnc.project(rncs, {b});
    EXPECT_TRUE(rnc.queryInterval(rncs, a).isTop());
    rncs = rnc.minimize(rncs);
    EXPECT_EQ(rnc.queryInterval(rncs, b), (Interval{2, 6, false}));
  }
}

TEST(PlasmaDomain, RemainingDomainAndCombinatorTransformParity) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    define void @f(i32 %a, i32 %b, i32 %c, i8* %p, i8* %q) {
    entry:
      %cmp = icmp eq i32 %a, %b
      ret void
    }
  )IR",
                              "RemainingTransforms");
  Function *F = M->getFunction("f");
  Value *a = F->getArg(0), *b = F->getArg(1), *c = F->getArg(2),
        *p = F->getArg(3), *q = F->getArg(4);
  ConstantInt *c5 = ConstantInt::get(Type::getInt32Ty(ctx), 5);

  // 1. EqDomain: batch forget, expand (constant + disequality without equating
  //    non-constant peers), minimize.
  {
    EqDomain eqDom;
    EqState s;
    s.unite(a, c5);
    s.unite(b, c);
    s.addDisequality(a, b);
    s = eqDom.expand(s, a, c);
    // a == 5 => c == 5 and c != b, whereas non-constant expand doesn't unify.
    EXPECT_EQ(EqDomain::queryConstant(s, c), std::optional<int64_t>(5));
    EXPECT_TRUE(s.areDefinitelyNotEqual(c, b));

    EqState s2;
    s2.unite(a, b);
    s2.addDisequality(a, c);
    s2 = eqDom.expand(s2, a, c);
    EXPECT_FALSE(s2.isBottom());
    EXPECT_NE(s2.find(a), s2.find(c));

    EqState minS;
    minS.ensure(a);
    minS.unite(b, c5);
    minS = eqDom.minimize(minS);
    EXPECT_EQ(EqDomain::queryConstant(minS, b), std::optional<int64_t>(5));
    minS = eqDom.forget(minS, std::vector<const Value *>{a, b});
    EXPECT_EQ(EqDomain::queryConstant(minS, b), std::nullopt);
  }

  // 2. TermNumericDomain<IntervalDomain>: transforms + polymorphic dispatch.
  {
    EqDomain eqDom;
    IntervalDomain ivDom;
    TermNumericDomain<IntervalDomain> termDom(eqDom, ivDom);
    auto st = termDom.top();
    st.first.unite(a, b);
    st.second.set(a, {3, 7, false});
    st = termDom.reduce(std::move(st));
    EXPECT_EQ(IntervalDomain::queryInterval(st.second, b),
              (Interval{3, 7, false}));

    st = termDom.expand(st, a, c);
    EXPECT_EQ(IntervalDomain::queryInterval(st.second, c),
              (Interval{3, 7, false}));
    st = termDom.project(st, {c});
    EXPECT_TRUE(IntervalDomain::queryInterval(st.second, a).isTop());
    st = termDom.rename(st, {{c, a}});
    EXPECT_EQ(IntervalDomain::queryInterval(st.second, a),
              (Interval{3, 7, false}));
    st = termDom.minimize(st);
    EXPECT_EQ(IntervalDomain::queryInterval(st.second, a),
              (Interval{3, 7, false}));

    const AbstractDomain<Transition, TermNumericDomain<IntervalDomain>::State>
        &poly = termDom;
    EXPECT_TRUE(poly.supportsForget());
    EXPECT_TRUE(poly.supportsProject());
    EXPECT_TRUE(poly.supportsRename());
    EXPECT_TRUE(poly.supportsExpand());
    EXPECT_TRUE(poly.supportsMinimize());
    auto forgotten = poly.forgetVars(st, {a});
    EXPECT_TRUE(IntervalDomain::queryInterval(forgotten.second, a).isTop());
  }

  // 3. GaugeDomain scalar transforms + sound expand.
  {
    GaugeDomain gd;
    GaugeState gs;
    const uintptr_t kCid = 77;
    GaugeDomain::counterInit(gs, kCid, 0);
    GaugeDomain::counterMark(gs, kCid);
    gs.setCounterBound(kCid, {0, 10, false});
    GaugeValue ga;
    ga.lb.finite = true;
    ga.lb.isLower = true;
    ga.lb.coeffs[kCid] = 1;
    ga.ub.finite = true;
    ga.ub.isLower = false;
    ga.ub.coeffs[kCid] = 1;
    gs.set(a, ga);
    gs.setPointer(p, PointerAbstractValue::singleton(3, {0, 4, false},
                                                     Interval::point(8), false));

    gs = gd.expand(gs, a, b);
    EXPECT_EQ(GaugeDomain::queryInterval(gs, b), (Interval{0, 10, false}));
    // Expanded b must NOT be falsely tied to counter kCid (a - b == 1 feasible).
    LinearConstraint diffOne;
    diffOne.expression.terms[a] = 1;
    diffOne.expression.terms[b] = -1;
    diffOne.expression.constant = -1;
    diffOne.relation = LinearRelation::Equal;
    GaugeState testSat = gs;
    GaugeDomain::addConstraints(testSat, {diffOne});
    EXPECT_FALSE(gd.isBottom(testSat));

    gs = gd.rename(gs, {{a, c}, {p, q}});
    EXPECT_EQ(GaugeDomain::queryInterval(gs, c), (Interval{0, 10, false}));
    EXPECT_EQ(GaugeDomain::queryPointer(gs, q).offset, (Interval{0, 4, false}));
    gs = gd.project(gs, {c, q});
    EXPECT_TRUE(GaugeDomain::queryInterval(gs, b).isTop());
    gs = gd.minimize(gs);
    EXPECT_EQ(GaugeDomain::queryInterval(gs, c), (Interval{0, 10, false}));
    gs = gd.forget(gs, c);
    EXPECT_TRUE(GaugeDomain::queryInterval(gs, c).isTop());
  }

  // 4. StatsWrapperDomain, CompoundDomain, and MemoryValueDomain forwarding.
  {
    IntervalDomain ivDom;
    PlasmaStats stats;
    StatsWrapperDomain<Transition, IntervalState> wrapped(stats, ivDom);
    auto ws = wrapped.top();
    ws.set(a, {1, 9, false});
    ws = wrapped.expand(ws, a, b);
    EXPECT_EQ(IntervalDomain::queryInterval(ws, b), (Interval{1, 9, false}));
    ws = wrapped.project(ws, {b});
    EXPECT_TRUE(IntervalDomain::queryInterval(ws, a).isTop());
    ws = wrapped.rename(ws, {{b, c}});
    EXPECT_EQ(IntervalDomain::queryInterval(ws, c), (Interval{1, 9, false}));
    ws = wrapped.minimize(ws);
    EXPECT_EQ(IntervalDomain::queryInterval(ws, c), (Interval{1, 9, false}));

    NonZeroDomain nzd;
    CompoundDomain<Transition, IntervalState, NonZeroState> comp(ivDom, nzd);
    CompoundDomain<Transition, IntervalState, NonZeroState>::State cs{
        ivDom.top(), nzd.top()};
    cs.first.set(a, {2, 4, false});
    cs.second.set(a, NonZeroFact::NonZero);
    cs = comp.expand(cs, a, b);
    EXPECT_EQ(cs.second.get(b), NonZeroFact::NonZero);
    cs = comp.project(cs, {b});
    EXPECT_TRUE(IntervalDomain::queryInterval(cs.first, a).isTop());
    cs = comp.forget(cs, b);
    EXPECT_TRUE(comp.isTop(cs));

    MemoryValueDomain<IntervalDomain> memDom(ivDom);
    auto ms = memDom.top();
    ms.base.set(a, {5, 10, false});
    ms.setPointer(p, PointerAbstractValue::singleton(1));
    // Synthetic cell token must survive project({b})!
    const RegionKey rk{1, 0, 4, false};
    const Value *cell = ms.cellPool->getOrCreate(rk, Type::getInt32Ty(ctx));
    ASSERT_NE(cell, nullptr);
    ms.activeCells.emplace(MemoryCellKey{rk, Type::getInt32Ty(ctx)}, cell);
    ms.base.set(cell, Interval::point(42));
    ms = memDom.expand(ms, a, b);
    EXPECT_EQ(IntervalDomain::queryInterval(ms.base, b),
              (Interval{5, 10, false}));
    ms = memDom.project(ms, {b});
    EXPECT_TRUE(IntervalDomain::queryInterval(ms.base, a).isTop());
    EXPECT_FALSE(ms.getPointer(p).has_value());
    EXPECT_EQ(IntervalDomain::queryInterval(ms.base, cell),
              Interval::point(42));
    EXPECT_TRUE(memDom.supportsBackwardPost());
  }
}
} // namespace
