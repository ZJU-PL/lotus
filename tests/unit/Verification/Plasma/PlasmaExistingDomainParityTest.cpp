#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/NumericDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {
bool includes(const Interval &interval, __int128 value) {
  return !interval.isBottom() && (!interval.lo || *interval.lo <= value) &&
         (!interval.hi || value <= *interval.hi);
}

TEST(PlasmaDomainParity, CongruenceAlgebraicIdentitiesPreserveNonSingletons) {
  const auto stride = Congruence::create(3, 1);
  EXPECT_EQ(stride.logicalShiftRight(0, 32), stride);
  EXPECT_EQ(stride.unsignedDivide(Congruence::constant(1), 32), stride);
  EXPECT_EQ(stride.bitwise(Instruction::And, Congruence::constant(-1), 32),
            stride);
  EXPECT_EQ(stride.bitwise(Instruction::Or, Congruence::constant(0), 32),
            stride);
  EXPECT_EQ(stride.bitwise(Instruction::Xor, Congruence::constant(0), 32),
            stride);
  EXPECT_EQ(Congruence::create(8, 4).logicalShiftRight(1, 32),
            Congruence::create(4, 2));
  EXPECT_EQ(
      Congruence::create(4, 0).unsignedDivide(Congruence::constant(2), 32),
      Congruence::create(2, 0));
  EXPECT_EQ(Congruence::constant(3).divide(Congruence::constant(2)),
            Congruence::constant(1));
  for (int divisor : {-3, -1, 1, 3})
    EXPECT_EQ(Congruence::create(6, 0).remainder(Congruence::constant(divisor)),
              Congruence::constant(0));
  EXPECT_EQ(Congruence::constant(0).divide(Congruence::top()),
            Congruence::constant(0));
  EXPECT_EQ(Congruence::constant(0).remainder(Congruence::top()),
            Congruence::constant(0));
}

TEST(PlasmaDomainParity, CongruenceShiftsCoverEveryFourBitRepresentative) {
  for (unsigned modulus = 0; modulus <= 8; ++modulus)
    for (int residue = -8; residue <= 7; ++residue)
      for (unsigned countModulus = 0; countModulus <= 4; ++countModulus)
        for (int countResidue = 0; countResidue < 4; ++countResidue)
          for (unsigned opcode :
               {Instruction::Shl, Instruction::LShr, Instruction::AShr}) {
            auto value = Congruence::create(modulus, residue);
            auto counts = Congruence::create(countModulus, countResidue);
            auto result = value.shift(opcode, counts, 4);
            auto noWrap = value.shift(opcode, counts, 4, true);
            for (int x = -8; x < 8; ++x)
              for (unsigned count = 0; count < 4; ++count) {
                if (!value.contains(x) || !counts.contains(count))
                  continue;
                APInt input(4, x);
                APInt expected = opcode == Instruction::LShr ? input.lshr(count)
                                 : opcode == Instruction::AShr
                                     ? input.ashr(count)
                                     : input.shl(count);
                ASSERT_TRUE(result.contains(expected.getSExtValue()));
                bool overflow = false;
                if (opcode == Instruction::Shl)
                  (void)input.sshl_ov(APInt(4, count), overflow);
                if (!overflow)
                  ASSERT_TRUE(noWrap.contains(expected.getSExtValue()));
              }
          }
}

TEST(PlasmaDomainParity, CongruenceLLVMTransfersKeepIdentityFacts) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i32 %x) {
      %shift = lshr i32 %x, 0
      %div = udiv i32 %x, 1
      %mask = and i32 %x, -1
      %or = or i32 %x, 0
      %same = and i32 %x, %x
      %difference = sub i32 %x, %x
      %xor = xor i32 %x, %x
      %undef = xor i32 undef, undef
      ret void
    })IR",
                                   "CongruenceIdentities");
  auto *function = module->getFunction("f");
  CongruenceDomain domain;
  auto state = domain.top();
  state.set(function->getArg(0), Congruence::create(3, 1));
  Transition edge;
  edge.source = &function->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  state = domain.post(edge, state);
  for (auto &instruction : function->getEntryBlock()) {
    if (instruction.isTerminator())
      break;
    SCOPED_TRACE(instruction.getName().str());
    if (instruction.getName() == "difference" || instruction.getName() == "xor")
      EXPECT_EQ(state.get(&instruction), Congruence::constant(0));
    else if (instruction.getName() == "undef")
      EXPECT_TRUE(state.get(&instruction).isTop());
    else
      EXPECT_EQ(state.get(&instruction), Congruence::create(3, 1));
  }
}

TEST(PlasmaDomainParity, IntervalInfiniteEndpointsAndOutwardRounding) {
  const Interval positive{2, std::nullopt, false};
  const Interval negative{std::nullopt, -3, false};
  EXPECT_EQ(positive.multiply(Interval::point(3)),
            (Interval{6, std::nullopt, false}));
  EXPECT_EQ(positive.multiply(negative), (Interval{std::nullopt, -6, false}));
  EXPECT_EQ(negative.multiply(negative), (Interval{9, std::nullopt, false}));
  EXPECT_EQ(Interval::top().multiply(Interval::point(0)), Interval::point(0));
  EXPECT_EQ(positive.divide(Interval::point(2)),
            (Interval{1, std::nullopt, false}));
  EXPECT_EQ(Interval::point(12).divide(positive), (Interval{0, 6, false}));
  EXPECT_EQ(Interval::point(0).divide(Interval::top()), Interval::point(0));
  EXPECT_TRUE(Interval::point(12).divide(Interval::point(0)).isTop());
  const auto max = std::numeric_limits<int64_t>::max();
  const auto min = std::numeric_limits<int64_t>::min();
  EXPECT_EQ(Interval::point(max).add(Interval::point(1)),
            (Interval{max, std::nullopt, false}));
  EXPECT_EQ(Interval::point(min).subtract(Interval::point(1)),
            (Interval{std::nullopt, min, false}));
  EXPECT_EQ(Interval::point(min).divide(Interval::point(-1)),
            (Interval{max, std::nullopt, false}));
  EXPECT_TRUE(includes(Interval{min, std::nullopt, false}.complement(),
                       static_cast<__int128>(min) - 1));
}

TEST(PlasmaDomainParity, IntervalArithmeticContainsConcreteFiniteSamples) {
  const std::vector<Interval> intervals = {Interval::top(),
                                           {std::nullopt, -3, false},
                                           {std::nullopt, 0, false},
                                           {std::nullopt, 3, false},
                                           {-3, std::nullopt, false},
                                           {0, std::nullopt, false},
                                           {3, std::nullopt, false},
                                           {-3, -1, false},
                                           {-3, 3, false},
                                           {1, 3, false},
                                           Interval::point(0),
                                           Interval::point(1),
                                           Interval::point(-1),
                                           Interval::point(INT64_MIN),
                                           Interval::point(INT64_MAX)};
  const int64_t samples[] = {
      INT64_MIN, INT64_MIN + 1, -100,          -3,       -1, 0, 1,
      3,         100,           INT64_MAX - 1, INT64_MAX};
  for (const auto &a : intervals)
    for (const auto &b : intervals) {
      auto sum = a.add(b), difference = a.subtract(b), product = a.multiply(b),
           quotient = a.divide(b);
      for (int64_t x : samples)
        for (int64_t y : samples) {
          if (!includes(a, x) || !includes(b, y))
            continue;
          ASSERT_TRUE(includes(sum, static_cast<__int128>(x) + y));
          ASSERT_TRUE(includes(difference, static_cast<__int128>(x) - y));
          ASSERT_TRUE(includes(product, static_cast<__int128>(x) * y));
          if (y != 0)
            ASSERT_TRUE(includes(quotient, static_cast<__int128>(x) / y));
        }
    }
}

TEST(PlasmaDomainParity, CongruenceUnsignedOperationsCoverFourBitClasses) {
  for (unsigned m = 0; m <= 8; ++m)
    for (int r = -8; r < 8; ++r)
      for (unsigned d = 0; d <= 4; ++d)
        for (int t = -8; t < 8; ++t) {
          const auto lhs = Congruence::create(m, r),
                     rhs = Congruence::create(d, t);
          auto quotient = lhs.unsignedDivide(rhs, 4),
               remainder = lhs.unsignedRemainder(rhs, 4);
          for (int a = -8; a < 8; ++a)
            for (int b = -8; b < 8; ++b) {
              if (b == 0 || !lhs.contains(a) || !rhs.contains(b))
                continue;
              ASSERT_TRUE(quotient.contains(
                  APInt(4, a).udiv(APInt(4, b)).getSExtValue()));
              ASSERT_TRUE(remainder.contains(
                  APInt(4, a).urem(APInt(4, b)).getSExtValue()));
            }
        }
}

TEST(PlasmaDomainParity, ConstraintWorklistPropagatesReverseChainsWithinBudget) {
  for (unsigned length : {8u, 64u, 256u}) {
    LLVMContext context;
    std::string ir = "define void @f(";
    for (unsigned i = 0; i < length; ++i) {
      if (i)
        ir += ", ";
      ir += "i32 %x" + std::to_string(i);
    }
    ir += ") { ret void }";
    auto module = parseModuleChecked(context, ir.c_str(), "ConstraintWorklist");
    auto *function = module->getFunction("f");
    std::vector<LinearConstraint> constraints;
    for (unsigned i = length - 1; i > 0; --i) {
      LinearExpression e;
      e.terms[function->getArg(i)] = 1;
      e.terms[function->getArg(i - 1)] = -1;
      e.constant = -1;
      constraints.push_back({e, LinearRelation::Equal});
    }
    LinearExpression anchor;
    anchor.terms[function->getArg(0)] = 1;
    constraints.push_back({anchor, LinearRelation::Equal});
    IntervalDomain domain;
    auto state = domain.top();
    unsigned queries = 0;
    ASSERT_TRUE(solveLinearConstraints(
        constraints,
        [&](const Value *v) {
          ++queries;
          return domain.queryInterval(state, v);
        },
        [&](const Value *v, const Interval &iv) {
          domain.refineInterval(state, v, iv);
          return !state.isBottom();
        },
        8, true));
    EXPECT_EQ(domain.queryInterval(state, function->getArg(length - 1)),
              Interval::point(length - 1));
    EXPECT_LT(queries, 100u * length);
  }
}

TEST(PlasmaDomainParity, ConstraintWorklistObservesIndirectRefinement) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x,i32 %y,i32 %z) { ret void }",
      "IndirectRefinement");
  auto *function = module->getFunction("f");
  auto *x = function->getArg(0), *y = function->getArg(1),
       *z = function->getArg(2);
  LinearExpression sum;
  sum.terms[y] = 1;
  sum.terms[z] = 1;
  sum.constant = -10;
  LinearExpression trigger;
  trigger.terms[x] = 1;
  IntervalDomain domain;
  auto state = domain.top();
  EXPECT_FALSE(solveLinearConstraints(
      {{sum, LinearRelation::LessEqual}, {trigger, LinearRelation::LessEqual}},
      [&](const Value *v) { return domain.queryInterval(state, v); },
      [&](const Value *v, const Interval &iv) {
        domain.refineInterval(state, v, iv);
        if (v == x) {
          state.set(y, Interval::point(8));
          state.set(z, Interval::point(8));
        }
        return !state.isBottom();
      }));
}

TEST(PlasmaDomainParity,
     IntervalDisequalityRefinesEndpointsAndExpressionAliasing) {
  LLVMContext context;
  auto module =
      parseModuleChecked(context, "define void @f(i32 %x,i32 %y) { ret void }",
                         "IntervalDisequality");
  auto *x = module->getFunction("f")->getArg(0),
       *y = module->getFunction("f")->getArg(1);
  IntervalDomain domain;
  NumericDomain<IntervalDomain> numeric(domain);
  auto state = domain.top();
  state.set(x, {0, 5, false});
  LinearExpression nonzero;
  nonzero.terms[x] = 1;
  state = numeric.add(state, {{nonzero, LinearRelation::NotEqual}});
  EXPECT_EQ(domain.queryInterval(state, x), (Interval{1, 5, false}));
  LinearExpression expression;
  expression.terms[x] = 2;
  expression.terms[y] = 3;
  expression.constant = 5;
  expression.add(expression, expression.terms[x]);
  EXPECT_EQ(expression.terms[x], Integer(6));
  EXPECT_EQ(expression.terms[y], Integer(9));
  EXPECT_EQ(expression.constant, Integer(15));
}

TEST(PlasmaDomainParity, MathematicalCongruenceDivisionAndRemainder) {
  EXPECT_EQ(Congruence::constant(5).divide(Congruence::create(4, 2)),
            Congruence::create(2, 0));
  EXPECT_EQ(Congruence::constant(1).divide(Congruence::create(4, 2)),
            Congruence::constant(0));
  EXPECT_EQ(Congruence::constant(4).remainder(Congruence::create(2, 0)),
            Congruence::create(4, 0));
  EXPECT_EQ(Congruence::create(4, 0).remainder(Congruence::create(6, 0)),
            Congruence::create(2, 0));
  std::vector<Congruence> values;
  std::vector<std::vector<int>> representatives;
  for (unsigned m = 0; m <= 8; ++m)
    for (int r = -8; r <= 8; ++r) {
      values.push_back(Congruence::create(m, r));
      representatives.emplace_back();
      for (int value = -24; value <= 24; ++value)
        if (values.back().contains(value))
          representatives.back().push_back(value);
    }
  for (std::size_t i = 0; i < values.size(); ++i)
    for (std::size_t j = 0; j < values.size(); ++j) {
      auto quotient = values[i].divide(values[j]),
           remainder = values[i].remainder(values[j]);
      for (int x : representatives[i])
        for (int y : representatives[j]) {
          if (y == 0)
            continue;
          ASSERT_TRUE(quotient.contains(x / y));
          ASSERT_TRUE(remainder.contains(x % y));
        }
    }
}

TEST(PlasmaDomainParity, OctagonAPIAssignmentPreservesRelationsAndSelfUpdates) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x,i32 %y,i32 %z) { ret void }",
      "OctagonAssignments");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *z = f->getArg(2);
  OctagonDomain domain;
  NumericDomain<OctagonDomain> api(domain);
  auto state = domain.top();
  domain.refineInterval(state, x, {0, 10, false});
  LinearExpression copy;
  copy.terms[x] = 1;
  state = api.assign(state, y, copy);
  LinearExpression same = copy;
  same.terms[y] = -1;
  EXPECT_TRUE(api.entails(state, {same, LinearRelation::Equal}));
  LinearExpression shifted = copy;
  shifted.constant = 2;
  state = api.assign(state, z, shifted);
  LinearExpression self = copy;
  self.constant = 1;
  state = api.assign(state, x, self);
  LinearExpression relation;
  relation.terms[x] = 1;
  relation.terms[y] = -1;
  relation.constant = -1;
  EXPECT_TRUE(api.entails(state, {relation, LinearRelation::Equal}));
  EXPECT_EQ(api.query(state, x), (Interval{1, 11, false}));
  self.terms[x] = -1;
  self.constant = 3;
  state = api.assign(state, x, self);
  relation.terms[y] = 1;
  relation.constant = -2;
  EXPECT_TRUE(api.entails(state, {relation, LinearRelation::Equal}));
  EXPECT_EQ(api.query(state, x), (Interval{-8, 2, false}));
  LinearExpression unchanged;
  unchanged.terms[z] = 1;
  unchanged.terms[y] = -1;
  unchanged.constant = -2;
  EXPECT_TRUE(api.entails(state, {unchanged, LinearRelation::Equal}));
  // Newly introduced, unconstrained variables still retain a copy equality.
  auto unknown = api.assign(domain.top(), y, copy);
  EXPECT_TRUE(api.entails(unknown, {same, LinearRelation::Equal}));
}

TEST(PlasmaDomainParity, AssignmentUsesDomainSpecificRepresentations) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x,i32 %y,i32 %z) { ret void }",
      "SpecializedAssignments");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *z = f->getArg(2);
  LinearExpression copy;
  copy.terms[x] = 1;
  CongruenceDomain cd;
  NumericDomain<CongruenceDomain> ca(cd);
  auto cs = cd.top();
  cs.set(x, Congruence::create(3, 1));
  cs = ca.assign(cs, y, copy);
  EXPECT_EQ(cd.queryCongruence(cs, y), Congruence::create(3, 1));
  auto moduloCopy = copy;
  moduloCopy.terms[x] = Integer::powerOfTwo(32) + 1;
  moduloCopy.constant = Integer::powerOfTwo(32);
  cs = ca.assign(cs, y, moduloCopy);
  EXPECT_EQ(cd.queryCongruence(cs, y), Congruence::create(3, 1));
  auto wrapped = copy;
  wrapped.terms[x] = Integer::powerOfTwo(32);
  wrapped.constant = 5;
  cs = ca.assign(cs, y, wrapped);
  EXPECT_EQ(ca.query(cs, y), Interval::point(5));
  IntervalDomain id;
  NumericDomain<IntervalDomain> ia(id);
  auto is = id.top();
  is.set(x, {0, std::nullopt, false});
  is = ia.assign(is, y, copy);
  EXPECT_EQ(ia.query(is, y), (Interval{0, INT32_MAX, false}));
  GaugeDomain gd;
  NumericDomain<GaugeDomain> ga(gd);
  auto gs = gd.top();
  gs.setCounterBound(1, {0, 10, false});
  auto value = GaugeValue::point(1);
  value.lb.coeffs[1] = 2;
  value.ub.coeffs[1] = 2;
  gs.set(x, value);
  auto plus = copy;
  plus.constant = 3;
  gs = ga.assign(gs, y, plus);
  EXPECT_EQ(gs.get(y).lb.coeffs.at(1), 2);
  EXPECT_EQ(gs.get(y).lb.constant, 4);
  LinearExpression difference;
  difference.terms[x] = 1;
  difference.terms[y] = -1;
  gs = ga.assign(gs, z, difference);
  EXPECT_EQ(ga.query(gs, z), Interval::point(-3));
  plus.constant = Integer::powerOfTwo(32);
  gs = ga.assign(gs, y, plus);
  EXPECT_EQ(gs.get(y), gs.get(x));
}

TEST(PlasmaDomainParity, WrappedValueAndLLVMTransfersShareArithmetic) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8 %x,i8 %y) { %r = mul i8 %x, 1 ret void }",
      "WrappedArithmetic");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1);
  WrappedIntervalDomain domain;
  NumericDomain<WrappedIntervalDomain> api(domain);
  const auto arc = WrappedInterval::makeRange(100, 50, 8);
  EXPECT_THROW(arc.binary(Instruction::FAdd, arc), std::invalid_argument);
  EXPECT_THROW(arc.binary(Instruction::UDiv, arc,
                          OverflowingBinaryOperator::NoSignedWrap),
               std::invalid_argument);
  EXPECT_TRUE(arc.mul(WrappedInterval::point(1, 8)).leq(arc));
  auto state = domain.top();
  state.set(x, arc);
  LinearExpression copy;
  copy.terms[x] = 1;
  state = api.assign(state, y, copy);
  EXPECT_TRUE(domain.queryWrapped(state, y).leq(arc));
  EXPECT_TRUE(arc.leq(domain.queryWrapped(state, y)));
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto result = domain.post(edge, state);
  auto *instruction = &f->getEntryBlock().front();
  EXPECT_TRUE(domain.queryWrapped(result, instruction).leq(arc));
  EXPECT_TRUE(arc.leq(domain.queryWrapped(result, instruction)));
}

TEST(PlasmaDomainParity, SelfSubtractionIsPreciseAcrossNativeDomains) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i32 %x) { %r = sub i32 %x, %x ret void }",
      "SelfSubtraction");
  auto *f = module->getFunction("f");
  auto *instruction = &f->getEntryBlock().front();
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto check = [&](auto &domain) {
    auto state = domain.post(edge, domain.top());
    EXPECT_EQ(domain.queryInterval(state, instruction), Interval::point(0));
  };
  IntervalDomain interval;
  CongruenceDomain congruence;
  GaugeDomain gauge;
  OctagonDomain octagon;
  WrappedIntervalDomain wrapped;
  check(interval);
  check(congruence);
  check(gauge);
  check(octagon);
  check(wrapped);
}

TEST(PlasmaDomainParity, BackwardUnitAffineAssignmentPreservesOctagonRelations) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8 %x,i8 %y,i8 %z) { ret void }",
      "BackwardRelations");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *z = f->getArg(2);
  OctagonDomain domain;
  NumericDomain<OctagonDomain> api(domain);
  auto invariant = domain.top();
  domain.refineInterval(invariant, x, {-10, 10, false});
  OctagonMatrix matrix(3);
  matrix.set(2, 0, 3);
  matrix.set(0, 2, -3); // y-z=3
  matrix.set(4, 0, 5);
  matrix.set(0, 4, -5); // y-memory=5
  RegionKey cell{1, 0, 1, false};
  OctagonState post({{y, 0}, {z, 1}}, {{cell, 2}}, matrix);
  LinearExpression expression;
  expression.terms[x] = 1;
  expression.constant = 2;
  auto pre = api.backwardAssign(invariant, post, y, expression);
  LinearExpression relation;
  relation.terms[x] = 1;
  relation.terms[z] = -1;
  relation.constant = -1;
  EXPECT_TRUE(api.entails(pre, {relation, LinearRelation::Equal}));
  auto xi = pre.varToIndex().at(x), mi = pre.regionToIndex().at(cell);
  EXPECT_EQ(pre.closedMatrix().get(2 * mi, 2 * xi), std::optional<int64_t>(3));
  EXPECT_EQ(pre.closedMatrix().get(2 * xi, 2 * mi), std::optional<int64_t>(-3));
  auto selfPost = domain.top();
  relation.terms.clear();
  relation.terms[x] = 1;
  relation.terms[y] = -1;
  relation.constant = -2;
  domain.addConstraints(selfPost, {{relation, LinearRelation::Equal}});
  expression.terms[x] = -1;
  expression.constant = 4;
  pre = api.backwardAssign(invariant, selfPost, x, expression);
  relation.terms[y] = 1; // old x+y=2
  EXPECT_TRUE(api.entails(pre, {relation, LinearRelation::Equal}));
  // Constant assignment must propagate the output's relation before forgetting
  // it.
  expression.terms.clear();
  expression.constant = 0;
  pre = api.backwardAssign(domain.top(), selfPost, x, expression);
  EXPECT_EQ(api.query(pre, y), Interval::point(-2));
}

TEST(PlasmaDomainParity, ModularBackwardAssignmentRecoversBoundaryInputs) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8 %x,i8 %y,i32 %wide) { ret void }",
      "BackwardWrapping");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *wide = f->getArg(2);
  LinearExpression expression;
  expression.terms[x] = 1;
  expression.constant = 1;
  auto check = [&](auto &domain) {
    using Domain = std::decay_t<decltype(domain)>;
    NumericDomain<Domain> api(domain);
    auto post = domain.top();
    domain.refineInterval(post, y, Interval::point(-128));
    auto pre = api.backwardAssign(domain.top(), post, y, expression);
    EXPECT_EQ(api.query(pre, x), Interval::point(127));
    auto invariant = domain.top();
    domain.refineInterval(invariant, wide, {250, 260, false});
    post = domain.top();
    domain.refineInterval(post, y, Interval::point(1));
    LinearExpression truncation;
    truncation.terms[wide] = 1;
    pre = api.backwardAssign(invariant, post, y, truncation);
    // A congruence alone cannot retain the input range [250,260], but it must
    // preserve the modulo-256 preimage, which includes 257.
    if constexpr (std::is_same<Domain, CongruenceDomain>::value)
      EXPECT_TRUE(domain.queryCongruence(pre, wide).contains(257));
    else
      EXPECT_EQ(api.query(pre, wide), Interval::point(257));
  };
  IntervalDomain interval;
  CongruenceDomain congruence;
  GaugeDomain gauge;
  OctagonDomain octagon;
  WrappedIntervalDomain wrapped;
  check(interval);
  check(congruence);
  check(gauge);
  check(octagon);
  check(wrapped);
}

TEST(PlasmaDomainParity, BackwardCongruenceSolvesAffineModularEquations) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8 %x,i8 %y) { ret void }", "ModularPreimages");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1);
  CongruenceDomain domain;
  NumericDomain<CongruenceDomain> api(domain);
  auto post = domain.top();
  post.set(y, Congruence::constant(4));
  LinearExpression expression;
  expression.terms[x] = 2;
  auto pre = api.backwardAssign(domain.top(), post, y, expression);
  EXPECT_EQ(domain.queryCongruence(pre, x), Congruence::create(128, 2));
  expression.terms[x] = 3;
  expression.constant = 1;
  post.set(y, Congruence::create(2, 0));
  pre = api.backwardAssign(domain.top(), post, y, expression);
  EXPECT_EQ(domain.queryCongruence(pre, x), Congruence::create(2, 1));
  expression.terms[x] = 1;
  expression.constant = 0;
  post.set(y, Congruence::create(3, 1));
  pre = api.backwardAssign(domain.top(), post, y, expression);
  EXPECT_EQ(domain.queryCongruence(pre, x), Congruence::create(3, 1));
}

TEST(PlasmaDomainParity, BackwardWrappedRangesAndGaugeCounterRefinement) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8 %x,i8 %y) { ret void }", "BackwardRanges");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1);
  WrappedIntervalDomain wrapped;
  NumericDomain<WrappedIntervalDomain> wa(wrapped);
  auto post = wrapped.top();
  post.set(y, WrappedInterval::makeRange(100, 50, 8));
  LinearExpression expression;
  expression.terms[x] = 1;
  expression.constant = 1;
  auto pre = wa.backwardAssign(wrapped.top(), post, y, expression);
  auto expected = WrappedInterval::makeRange(99, 49, 8),
       actual = wrapped.queryWrapped(pre, x);
  EXPECT_TRUE(expected.leq(actual));
  EXPECT_TRUE(actual.leq(expected));
  GaugeDomain gauge;
  NumericDomain<GaugeDomain> ga(gauge);
  auto gp = gauge.top(), gi = gauge.top();
  gp.setCounterBound(1, {0, 10, false});
  gi.setCounterBound(2, {0, 20, false});
  auto value = GaugeValue::point(0);
  value.lb.coeffs[1] = 1;
  value.ub.coeffs[1] = 1;
  gp.set(x, value);
  gp.set(y, value.scale(2));
  value.lb.coeffs = {{2, 1}};
  value.ub.coeffs = {{2, 1}};
  gi.set(y, value);
  expression.terms.clear();
  expression.constant = 0;
  auto result = ga.backwardAssign(gi, gp, x, expression);
  EXPECT_EQ(ga.query(result, y), Interval::point(0));
  EXPECT_EQ(result.counterBounds().count(1), 0u);
}

TEST(PlasmaDomainParity, UniformWrappingRetainsOctagonalAssignmentRelations) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8 %x,i8 %y,i8 %z) { ret void }", "UniformWrap");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *z = f->getArg(2);
  OctagonDomain domain;
  NumericDomain<OctagonDomain> api(domain);
  auto invariant = domain.top();
  domain.refineInterval(invariant, x, {120, 127, false});
  LinearExpression expression;
  expression.terms[x] = 1;
  expression.constant = 10;
  auto forward = api.assign(invariant, y, expression);
  LinearExpression relation;
  relation.terms[y] = 1;
  relation.terms[x] = -1;
  relation.constant = 246;
  EXPECT_TRUE(api.entails(forward, {relation, LinearRelation::Equal}));
  auto post = domain.top();
  relation.terms.clear();
  relation.terms[y] = 1;
  relation.terms[z] = -1;
  relation.constant = 1;
  domain.addConstraints(post, {{relation, LinearRelation::Equal}});
  auto pre = api.backwardAssign(invariant, post, y, expression);
  relation.terms.clear();
  relation.terms[x] = 1;
  relation.terms[z] = -1;
  relation.constant = -245;
  EXPECT_TRUE(api.entails(pre, {relation, LinearRelation::Equal}));
}

template <typename Domain>
void checkBackwardConcreteInputs(Domain &domain, Function &function) {
  NumericDomain<Domain> api(domain);
  auto *x = function.getArg(0), *y = function.getArg(1);
  auto member = [&](const typename Domain::State &state, const Value *variable,
                    int value) {
    if (domain.isBottom(state))
      return false;
    if constexpr (std::is_same<Domain, CongruenceDomain>::value)
      return domain.queryCongruence(state, variable).contains(value);
    else if constexpr (std::is_same<Domain, WrappedIntervalDomain>::value)
      return domain.queryWrapped(state, variable)
          .contains(APInt(3, value).getZExtValue());
    else
      return includes(domain.queryInterval(state, variable), value);
  };
  std::vector<Interval> outputs{{-4, 3, false}, {-4, -1, false}, {0, 3, false}};
  for (int value = -4; value < 4; ++value)
    outputs.push_back(Interval::point(value));
  for (int lower = -4; lower < 4; ++lower)
    for (int upper = lower; upper < 4; ++upper)
      for (const auto &output : outputs)
        for (int coefficient : {-2, -1, 0, 1, 2})
          for (int offset : {-4, -1, 0, 1, 3})
            for (bool self : {false, true}) {
              auto invariant = domain.top(), post = domain.top();
              auto *destination = self ? x : y;
              domain.refineInterval(invariant, x, {lower, upper, false});
              domain.refineInterval(post, destination, output);
              LinearExpression expression;
              expression.terms[x] = coefficient;
              expression.constant = offset;
              auto pre =
                  api.backwardAssign(invariant, post, destination, expression);
              for (int value = -4; value < 4; ++value) {
                if (!member(invariant, x, value))
                  continue;
                int result =
                    APInt(3, coefficient * value + offset).getSExtValue();
                if (member(post, destination, result))
                  ASSERT_TRUE(member(pre, x, value))
                      << "coefficient=" << coefficient << " offset=" << offset
                      << " value=" << value << " self=" << self;
              }
            }
}

TEST(PlasmaDomainParity, BackwardAssignmentsKeepEveryLegalThreeBitInput) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i3 %x,i3 %y) { ret void }", "BackwardConcrete");
  auto &function = *module->getFunction("f");
  IntervalDomain interval;
  CongruenceDomain congruence;
  GaugeDomain gauge;
  OctagonDomain octagon;
  WrappedIntervalDomain wrapped;
  checkBackwardConcreteInputs(interval, function);
  checkBackwardConcreteInputs(congruence, function);
  checkBackwardConcreteInputs(gauge, function);
  checkBackwardConcreteInputs(octagon, function);
  checkBackwardConcreteInputs(wrapped, function);
}
TEST(PlasmaDomainParity, WrappedGuardsPropagateThroughAffineAndCastChains) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i8 %x) {
      %a = add i8 %x, 5
      %b = sub i8 10, %a
      %wide = zext i8 %b to i16
      %cmp = icmp eq i16 %wide, 2
      ret void
    })IR",
                                   "WrappedChain");
  auto *f = module->getFunction("f");
  auto it = f->getEntryBlock().begin();
  auto *a = &*it++, *b = &*it++, *wide = &*it++, *cmp = &*it++;
  WrappedIntervalDomain domain;
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto state = domain.post(edge, domain.top());
  auto refined = domain.assumeCondition(state, cmp, true);
  EXPECT_EQ(domain.queryInterval(refined, f->getArg(0)), Interval::point(3));
  EXPECT_EQ(domain.queryInterval(refined, a), Interval::point(8));
  EXPECT_EQ(domain.queryInterval(refined, b), Interval::point(2));
  EXPECT_EQ(domain.queryInterval(refined, wide), Interval::point(2));
  EXPECT_TRUE(domain.leq(refined, state));
}

TEST(PlasmaDomainParity, WrappedTruncationGuardsRevisitConjuncts) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i16 %x) {
      %low = trunc i16 %x to i8
      %lower = icmp uge i8 %low, 1
      %upper = icmp ule i8 %low, 3
      %both = and i1 %lower, %upper
      ret void
    })IR",
                                   "WrappedTruncation");
  auto *f = module->getFunction("f");
  auto *condition = f->getEntryBlock().getTerminator()->getPrevNode();
  WrappedIntervalDomain domain;
  auto state = domain.top();
  state.set(f->getArg(0), WrappedInterval::makeRange(250, 260, 16));
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  state = domain.post(edge, state);
  state = domain.assumeCondition(state, condition, true);
  EXPECT_EQ(domain.queryInterval(state, f->getArg(0)),
            (Interval{257, 259, false}));
}

TEST(PlasmaDomainParity, WrappedComparisonFiltersCoverAllSmallBitvectors) {
  const char *predicates[] = {"eq",  "ne",  "ult", "ule", "ugt",
                              "uge", "slt", "sle", "sgt", "sge"};
  for (unsigned width : {1u, 3u})
    for (const char *predicate : predicates) {
      LLVMContext context;
      const std::string type = "i" + std::to_string(width);
      const std::string ir = "define void @f(" + type + " %x, " + type +
                             " %y) { %cmp = icmp " + predicate + " " + type +
                             " %x, %y ret void }";
      auto module =
          parseModuleChecked(context, ir.c_str(), "WrappedPredicates");
      auto *f = module->getFunction("f");
      auto *cmp = cast<ICmpInst>(&f->getEntryBlock().front());
      WrappedIntervalDomain domain;
      const unsigned cardinality = 1u << width;
      for (unsigned a = 0; a < cardinality; ++a)
        for (unsigned b = 0; b < cardinality; ++b)
          for (unsigned c = 0; c < cardinality; ++c)
            for (unsigned d = 0; d < cardinality; ++d)
              for (bool truth : {false, true}) {
                auto left = WrappedInterval::makeRange(a, b, width),
                     right = WrappedInterval::makeRange(c, d, width);
                auto state = domain.top();
                state.set(f->getArg(0), left);
                state.set(f->getArg(1), right);
                const auto filtered = domain.assumeCondition(state, cmp, truth);
                EXPECT_TRUE(
                    domain.queryWrapped(filtered, f->getArg(0)).leq(left));
                EXPECT_TRUE(
                    domain.queryWrapped(filtered, f->getArg(1)).leq(right));
                for (unsigned x = 0; x < cardinality; ++x)
                  for (unsigned y = 0; y < cardinality; ++y) {
                    if (!left.contains(x) || !right.contains(y) ||
                        ICmpInst::compare(APInt(width, x), APInt(width, y),
                                          cmp->getPredicate()) != truth)
                      continue;
                    ASSERT_FALSE(domain.isBottom(filtered))
                        << predicate << " width=" << width;
                    ASSERT_TRUE(
                        domain.queryWrapped(filtered, f->getArg(0)).contains(x))
                        << predicate;
                    ASSERT_TRUE(
                        domain.queryWrapped(filtered, f->getArg(1)).contains(y))
                        << predicate;
                  }
              }
    }
}

TEST(PlasmaDomainParity, WrappedCastPreimagesCoverEveryConcreteSource) {
  struct CastCase {
    const char *opcode;
    unsigned source;
    unsigned destination;
  };
  for (const auto &castCase :
       {CastCase{"zext", 1, 4}, CastCase{"sext", 1, 4}, CastCase{"zext", 2, 4},
        CastCase{"sext", 2, 4}, CastCase{"trunc", 4, 2}})
    for (const char *predicate : {"eq", "ult", "sge"}) {
      LLVMContext context;
      const std::string sourceType = "i" + std::to_string(castCase.source),
                        destinationType =
                            "i" + std::to_string(castCase.destination);
      const std::string ir =
          "define void @f(" + sourceType + " %x, " + destinationType +
          " %limit) { %cast = " + castCase.opcode + " " + sourceType +
          " %x to " + destinationType + " %cmp = icmp " + predicate + " " +
          destinationType + " %cast, %limit ret void }";
      auto module =
          parseModuleChecked(context, ir.c_str(), "WrappedCastPreimages");
      auto *f = module->getFunction("f");
      auto *castInst = &f->getEntryBlock().front();
      auto *cmp = cast<ICmpInst>(castInst->getNextNode());
      WrappedIntervalDomain domain;
      Transition edge;
      edge.source = &f->getEntryBlock();
      edge.stopBefore = edge.source->getTerminator();
      for (unsigned lower = 0; lower < (1u << castCase.source); ++lower)
        for (unsigned upper = 0; upper < (1u << castCase.source); ++upper)
          for (unsigned limit = 0; limit < (1u << castCase.destination);
               ++limit) {
            const auto input =
                WrappedInterval::makeRange(lower, upper, castCase.source);
            auto state = domain.top();
            state.set(f->getArg(0), input);
            state.set(f->getArg(1),
                      WrappedInterval::point(limit, castCase.destination));
            state = domain.post(edge, state);
            for (bool truth : {false, true}) {
              auto filtered = domain.assumeCondition(state, cmp, truth);
              for (unsigned x = 0; x < (1u << castCase.source); ++x) {
                if (!input.contains(x))
                  continue;
                APInt value(castCase.source, x);
                auto result = castInst->getOpcode() == Instruction::ZExt
                                  ? value.zext(castCase.destination)
                              : castInst->getOpcode() == Instruction::SExt
                                  ? value.sext(castCase.destination)
                                  : value.trunc(castCase.destination);
                if (ICmpInst::compare(result,
                                      APInt(castCase.destination, limit),
                                      cmp->getPredicate()) != truth)
                  continue;
                ASSERT_FALSE(domain.isBottom(filtered))
                    << castCase.opcode << " " << predicate;
                ASSERT_TRUE(
                    domain.queryWrapped(filtered, f->getArg(0)).contains(x))
                    << castCase.opcode << " " << predicate;
              }
            }
          }
    }
}

TEST(PlasmaDomainParity, WrappedOriginsRespectInclusionAndRedefinition) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i8 %arg, i8 %copy, i8 %renamed) {
    entry:
      br label %loop
    loop:
      %x = phi i8 [ %arg, %entry ], [ %next, %body ]
      %y = add i8 %x, 5
      br label %body
    body:
      %next = add i8 %x, 1
      %old_condition = icmp eq i8 %y, 5
      br label %loop
    })IR",
                                   "WrappedOriginLifetime");
  auto *f = module->getFunction("f");
  auto *loop = &*std::next(f->begin());
  auto *body = &*std::next(f->begin(), 2);
  auto *x = &loop->front(), *y = x->getNextNode();
  auto *condition = body->getTerminator()->getPrevNode();
  WrappedIntervalDomain domain;
  NumericDomain<WrappedIntervalDomain> api(domain);
  auto relationship = domain.top();
  relationship.setOrigin(f->getArg(1), {f->getArg(0), 5});
  EXPECT_FALSE(domain.leq(domain.top(), relationship));
  EXPECT_TRUE(domain.leq(relationship, domain.top()));
  auto renamed = api.rename(relationship, {{f->getArg(0), f->getArg(2)}});
  EXPECT_EQ(renamed.originUsers(f->getArg(0)).size(), 0u);
  EXPECT_EQ(renamed.originUsers(f->getArg(2)).count(f->getArg(1)), 1u);
  LinearExpression constant;
  constant.constant = 7;
  renamed = api.assign(renamed, f->getArg(2), constant);
  EXPECT_FALSE(renamed.getOrigin(f->getArg(1)).has_value());
  auto state = domain.top();
  state.set(x, WrappedInterval::point(0, 8));
  state = domain.post(Transition::makeEdge(0, loop, body), state);
  ASSERT_TRUE(state.getOrigin(y).has_value());
  state = domain.post(Transition::makeEdge(1, body, loop), state);
  EXPECT_FALSE(state.getOrigin(y).has_value());
  EXPECT_EQ(domain.queryInterval(state, x), Interval::point(1));
  auto refined = domain.assumeCondition(state, condition, true);
  EXPECT_FALSE(domain.isBottom(refined));
  EXPECT_EQ(domain.queryInterval(refined, x), Interval::point(1));
}

TEST(PlasmaDomainParity, WrappedGeneralArithmeticGuardsRetainBackwardPrecision) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i32 %x, i32 %y) {
      %sum = add i32 %x, %y
      %product = mul nsw i32 %x, 2
      %sum_guard = icmp sle i32 %sum, 10
      %product_guard = icmp sle i32 %product, 10
      ret void
    })IR",
                                   "WrappedArithmeticGuards");
  auto *f = module->getFunction("f");
  auto it = f->getEntryBlock().begin();
  ++it;
  ++it;
  auto *sumGuard = &*it++, *productGuard = &*it++;
  WrappedIntervalDomain domain;
  auto initial = domain.top();
  initial.set(f->getArg(0), WrappedInterval::makeRange(0, 10, 32));
  initial.set(f->getArg(1), WrappedInterval::makeRange(4, 8, 32));
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto state = domain.post(edge, initial);
  auto sum = domain.assumeCondition(state, sumGuard, true);
  EXPECT_EQ(domain.queryInterval(sum, f->getArg(0)), (Interval{0, 6, false}));
  auto product = domain.assumeCondition(state, productGuard, true);
  EXPECT_EQ(domain.queryInterval(product, f->getArg(0)),
            (Interval{0, 5, false}));
}

TEST(PlasmaDomainParity, WrappedPotentialPoisonDoesNotPruneUnrelatedInputGuards) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i8 %x) {
      %possibly_poison = add nsw i8 %x, 1
      %frozen = freeze i8 %possibly_poison
      %guard = icmp eq i8 %x, 127
      ret void
    })IR",
                                   "WrappedDefinednessBoundary");
  auto *f = module->getFunction("f");
  auto *producer = &f->getEntryBlock().front();
  auto *frozen = producer->getNextNode(), *condition = frozen->getNextNode();
  WrappedIntervalDomain domain;
  auto state = domain.top();
  state.set(f->getArg(0), WrappedInterval::makeRange(0, 127, 8));
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  state = domain.post(edge, state);
  ASSERT_TRUE(state.getOrigin(producer).has_value());
  EXPECT_EQ(state.getOrigin(producer)->kind,
            WrappedIntervalState::AffineOrigin::Kind::Definition);
  auto guarded = domain.assumeCondition(state, condition, true);
  EXPECT_FALSE(domain.isBottom(guarded));
  EXPECT_EQ(domain.queryInterval(guarded, f->getArg(0)), Interval::point(127));
  EXPECT_TRUE(domain.queryWrapped(guarded, frozen).isTop());
}

TEST(PlasmaDomainParity,
     WrappedGenericAssignmentInvalidatesStaticExpressionExpansion) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    define void @f(i8 %x, i8 %z) {
      %value = add nsw i8 %x, 1
      %condition = icmp eq i8 %value, 15
      ret void
    })IR",
                                   "WrappedDefinitionReplacement");
  auto *f = module->getFunction("f");
  auto *value = &f->getEntryBlock().front();
  auto *condition = value->getNextNode();
  WrappedIntervalDomain domain;
  NumericDomain<WrappedIntervalDomain> api(domain);
  auto state = domain.top();
  state.set(f->getArg(0), WrappedInterval::point(0, 8));
  state.set(f->getArg(1), WrappedInterval::point(10, 8));
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = condition;
  state = domain.post(edge, state);
  LinearExpression replacement;
  replacement.terms[f->getArg(1)] = 1;
  replacement.constant = 5;
  state = api.assign(state, value, replacement);
  ASSERT_TRUE(state.getOrigin(value).has_value());
  EXPECT_FALSE(state.getOrigin(value)->fromInstruction);
  state = domain.assumeCondition(state, condition, true);
  EXPECT_FALSE(domain.isBottom(state));
  EXPECT_EQ(domain.queryInterval(state, f->getArg(0)), Interval::point(0));
}

TEST(PlasmaDomainParity,
     BackwardWrappedAssignmentRetainsUnchangedOriginRelations) {
  LLVMContext context;
  auto module = parseModuleChecked(
      context, "define void @f(i8 %x,i8 %y,i8 %z) { ret void }",
      "UnchangedOrigins");
  auto *f = module->getFunction("f");
  auto *x = f->getArg(0), *y = f->getArg(1), *z = f->getArg(2);
  WrappedIntervalDomain domain;
  NumericDomain<WrappedIntervalDomain> api(domain);
  auto post = domain.top();
  post.setOrigin(z, {y, 3});
  post.set(z, WrappedInterval::point(8, 8));
  LinearExpression value;
  value.constant = 0;
  auto pre = api.backwardAssign(domain.top(), post, x, value);
  ASSERT_TRUE(pre.getOrigin(z).has_value());
  EXPECT_EQ(domain.queryInterval(pre, y), Interval::point(5));
  EXPECT_EQ(domain.queryInterval(pre, z), Interval::point(8));
}

TEST(PlasmaDomainParity, GaugeStoresInvalidateOverlappingValueKinds) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    @global_zero = global i64 0
    declare void @unknown_writer()
    define void @clobber() { call void @unknown_writer() ret void }
    define void @integer_over_pointer() {
      %slot = alloca i8*
      store i8* null, i8** %slot
      %integer_slot = bitcast i8** %slot to i64*
      store i64 7, i64* %integer_slot
      %loaded = load i8*, i8** %slot
      ret void
    }
    define void @pointer_over_integer(i8* %value) {
      %slot = alloca i64
      store i64 7, i64* %slot
      %pointer_slot = bitcast i64* %slot to i8**
      store i8* %value, i8** %pointer_slot
      %loaded = load i64, i64* %slot
      ret void
    })IR",
                                   "GaugeTypedStores");
  HeapRegionOracle oracle(*module);
  GaugeDomain domain(nullptr, nullptr, &oracle);
  for (const char *name : {"integer_over_pointer", "pointer_over_integer"}) {
    auto *function = module->getFunction(name);
    Transition edge;
    edge.source = &function->getEntryBlock();
    edge.stopBefore = edge.source->getTerminator();
    auto result = domain.post(edge, domain.top());
    auto *loaded = edge.stopBefore->getPrevNode();
    if (loaded->getType()->isPointerTy())
      EXPECT_TRUE(domain.queryPointer(result, loaded, &oracle).isTop());
    else
      EXPECT_TRUE(domain.queryInterval(result, loaded).isTop());
  }
  const auto region =
      oracle.getGlobalRegionId(module->getGlobalVariable("global_zero"));
  ASSERT_TRUE(region.has_value());
  auto state = domain.top();
  state.zeroInitRegions().insert(*region);
  state.regionMemory().setSmashed(*region, GaugeValue::point(0));
  state.pointerRegionMemory().setSmashed(*region,
                                         PointerAbstractValue::nullPtr());
  auto *clobber = module->getFunction("clobber");
  Transition call;
  call.source = &clobber->getEntryBlock();
  call.stopBefore = call.source->getTerminator();
  state = domain.post(call, state);
  EXPECT_TRUE(state.zeroInitRegions().empty());
  EXPECT_TRUE(state.regionMemory().empty());
  EXPECT_TRUE(state.pointerRegionMemory().empty());
}
TEST(PlasmaDomainParity, IntervalReturnRejectsStalePrivateSummaryFacts) {
  LLVMContext context;
  auto module = parseModuleChecked(context, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    define void @callee() { ret void }
    define void @caller() {
      %private = alloca [32 x i8]
      call void @callee()
      ret void
    }
  )IR", "IntervalPrivateFrames");
  auto *caller = module->getFunction("caller");
  HeapRegionOracle oracle(*module);
  IntervalDomain domain(nullptr, nullptr, &oracle);
  const auto region = oracle.getCanonicalAllocationRegionId(
      *caller, caller->getEntryBlock().front());
  ASSERT_TRUE(region);
  ASSERT_TRUE(oracle.isStrictlyLocalTo(*region, *caller));
  const RegionKey cell{*region, 0, 8, false};
  auto summary = domain.top();
  summary.regionMemory().setSmashed(*region, Interval::point(0));
  summary.pointerRegionMemory().setSmashed(*region,
                                          PointerAbstractValue::nullPtr());
  summary.zeroInitRegions().insert(*region);
  Transition call;
  call.source = &caller->getEntryBlock();
  call.call = cast<CallBase>(call.source->getTerminator()->getPrevNode());
  call.callee = module->getFunction("callee");
  call.kind = TransitionKind::ReturnSummary;
  auto result = domain.postReturn(call, domain.top(), summary);
  EXPECT_TRUE(result.regionMemory().empty());
  EXPECT_TRUE(result.pointerRegionMemory().empty());
  EXPECT_TRUE(result.zeroInitRegions().empty());
  auto original = domain.top();
  original.regionMemory().setSmashed(*region, {0, 10, false}, 8);
  original.regionMemory().refineCellWithFn(
      cell, Interval::point(7), [](const Interval &a, const Interval &b) {
        return a.intersect(b);
      });
  result = domain.postReturn(call, original, summary);
  EXPECT_EQ(result.regionMemory(), original.regionMemory());
  EXPECT_TRUE(result.zeroInitRegions().empty());
}
} // namespace
