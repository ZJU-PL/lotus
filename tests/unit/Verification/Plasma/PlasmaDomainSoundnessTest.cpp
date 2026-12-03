#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/NumericDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {

bool contains(const Interval &interval, int64_t n) {
  return !interval.isBottom() && (!interval.lo || *interval.lo <= n) &&
         (!interval.hi || n <= *interval.hi);
}

std::optional<APInt> evaluate(unsigned opcode, const APInt &a, const APInt &b,
                              bool nsw) {
  bool overflow = false;
  APInt result(a.getBitWidth(), 0);
  switch (opcode) {
  case Instruction::Add:
    result = a.sadd_ov(b, overflow);
    break;
  case Instruction::Sub:
    result = a.ssub_ov(b, overflow);
    break;
  case Instruction::Mul:
    result = a.smul_ov(b, overflow);
    break;
  case Instruction::SDiv:
    if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes()))
      return std::nullopt;
    result = a.sdiv(b);
    break;
  case Instruction::UDiv:
    if (b.isZero())
      return std::nullopt;
    result = a.udiv(b);
    break;
  case Instruction::SRem:
    if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes()))
      return std::nullopt;
    result = a.srem(b);
    break;
  case Instruction::URem:
    if (b.isZero())
      return std::nullopt;
    result = a.urem(b);
    break;
  case Instruction::Shl:
    if (b.getZExtValue() >= a.getBitWidth())
      return std::nullopt;
    result = a.sshl_ov(b, overflow);
    break;
  case Instruction::LShr:
    if (b.getZExtValue() >= a.getBitWidth())
      return std::nullopt;
    result = a.lshr(b);
    break;
  case Instruction::AShr:
    if (b.getZExtValue() >= a.getBitWidth())
      return std::nullopt;
    result = a.ashr(b);
    break;
  case Instruction::And:
    result = a & b;
    break;
  case Instruction::Or:
    result = a | b;
    break;
  case Instruction::Xor:
    result = a ^ b;
    break;
  default:
    ADD_FAILURE() << "Unexpected opcode";
    return std::nullopt;
  }
  return nsw && overflow ? std::nullopt : std::optional<APInt>(result);
}

TEST(PlasmaDomainSoundness, AllThreeBitIntervalsCoverConcreteArithmetic) {
  const char *operations[] = {"add",     "sub",    "mul", "sdiv",    "udiv",
                              "srem",    "urem",   "shl", "lshr",    "ashr",
                              "and",     "or",     "xor", "add nsw", "sub nsw",
                              "mul nsw", "shl nsw"};
  for (const char *operation : operations) {
    LLVMContext ctx;
    const std::string ir = std::string("define i3 @f(i3 %x, i3 %y) { %r = ") +
                           operation + " i3 %x, %y ret i3 %r }";
    auto module = parseModuleChecked(ctx, ir.c_str(), "IntervalSoundness");
    auto *f = module->getFunction("f");
    auto *inst = &f->getEntryBlock().front();
    Transition edge;
    edge.source = &f->getEntryBlock();
    edge.stopBefore = edge.source->getTerminator();
    const bool nsw = std::string(operation).find("nsw") != std::string::npos;
    IntervalDomain id;
    GaugeDomain gd;
    WrappedIntervalDomain wd;
    OctagonDomain od;
    CongruenceDomain cd;
    for (int loA = -4; loA < 4; ++loA)
      for (int hiA = loA; hiA < 4; ++hiA)
        for (int loB = -4; loB < 4; ++loB)
          for (int hiB = loB; hiB < 4; ++hiB) {
            SCOPED_TRACE(std::string(operation) + " [" + std::to_string(loA) +
                         "," + std::to_string(hiA) + "] [" +
                         std::to_string(loB) + "," + std::to_string(hiB) + "]");
            auto is = id.top();
            auto gs = gd.top();
            auto ws = wd.top();
            auto os = od.top();
            auto cs = cd.top();
            for (unsigned n = 0; n < 2; ++n) {
              int lo = n == 0 ? loA : loB, hi = n == 0 ? hiA : hiB;
              auto *arg = f->getArg(n);
              Interval range{lo, hi, false};
              is.set(arg, range);
              gs.set(arg, GaugeValue::fromInterval(range));
              ws.set(arg, WrappedInterval::makeRange(lo, hi, 3));
              od.refineInterval(os, arg, range);
              Congruence congruence = Congruence::bottom();
              for (int v = lo; v <= hi; ++v)
                congruence = congruence.join(Congruence::constant(v));
              cs.set(arg, congruence);
            }
            auto i = id.queryInterval(id.post(edge, is), inst);
            auto g = gd.queryInterval(gd.post(edge, gs), inst);
            auto w = wd.queryWrapped(wd.post(edge, ws), inst);
            auto o = od.queryInterval(od.post(edge, os), inst);
            auto c = cd.queryCongruence(cd.post(edge, cs), inst);
            for (int a = loA; a <= hiA; ++a)
              for (int b = loB; b <= hiB; ++b) {
                auto expected =
                    evaluate(inst->getOpcode(), APInt(3, a), APInt(3, b), nsw);
                if (!expected)
                  continue;
                int64_t value = expected->getSExtValue();
                ASSERT_TRUE(contains(i, value)) << "Interval " << value;
                ASSERT_TRUE(contains(g, value)) << "Gauge " << value;
                ASSERT_TRUE(w.contains(expected->getZExtValue()))
                    << "Wrapped " << value;
                ASSERT_TRUE(contains(o, value)) << "Octagon " << value;
                ASSERT_TRUE(c.contains(value)) << "Congruence " << value;
              }
          }
  }
}

TEST(PlasmaDomainSoundness, AllFourBitCircularIntervalsPreserveLatticeBounds) {
  std::vector<WrappedInterval> values{WrappedInterval::bottom(4),
                                      WrappedInterval::top(4)};
  for (unsigned a = 0; a < 16; ++a)
    for (unsigned b = 0; b < 16; ++b)
      values.push_back(WrappedInterval::makeRange(a, b, 4));
  for (const auto &a : values)
    for (const auto &b : values) {
      auto joined = a.join(b), widened = a.widen(b), met = a.meet(b);
      const auto narrowed = a.narrow(b);
      ASSERT_TRUE(narrowed.leq(a));
      for (unsigned x = 0; x < 16; ++x) {
        if (a.contains(x) || b.contains(x)) {
          ASSERT_TRUE(joined.contains(x));
          ASSERT_TRUE(widened.contains(x));
        }
        if (a.contains(x) && b.contains(x)) {
          ASSERT_TRUE(met.contains(x));
          ASSERT_TRUE(narrowed.contains(x));
        }
        if (a.leq(b) && a.contains(x))
          ASSERT_TRUE(b.contains(x));
      }
    }
}

bool pointerContains(const PointerAbstractValue &p, uint32_t base,
                     int64_t offset, int64_t size) {
  if (p.isBottom())
    return false;
  if (base == 0)
    return p.mayBeNull;
  return (p.kind == PointerAbstractValue::BaseKind::Unknown ||
          p.regionIds.count(base)) &&
         contains(p.offset, offset) && contains(p.allocBytes, size);
}

TEST(PlasmaDomainSoundness, PointerLatticeCoversNullAndNonNullDisjuncts) {
  std::vector<PointerAbstractValue> values{PointerAbstractValue::bottom(),
                                           PointerAbstractValue::nullPtr()};
  for (unsigned bases = 1; bases <= 4; ++bases)
    for (bool nullable : {false, true})
      for (const Interval &offset : {Interval::point(0), Interval::point(1),
                                     Interval{-1, 1, false}, Interval::top()})
        for (const Interval &size :
             {Interval::point(1), Interval::point(2), Interval::top()}) {
          auto p = PointerAbstractValue::top();
          p.mayBeNull = nullable;
          p.offset = offset;
          p.allocBytes = size;
          if (bases < 4) {
            p.kind = PointerAbstractValue::BaseKind::KnownSet;
            if (bases & 1)
              p.regionIds.insert(1);
            if (bases & 2)
              p.regionIds.insert(2);
          }
          values.push_back(p);
        }
  for (const auto &a : values)
    for (const auto &b : values) {
      auto joined = a.join(b), widened = a.widen(b), met = a.narrow(b);
      EXPECT_EQ(met, b.narrow(a));
      for (uint32_t base = 0; base < 4; ++base)
        for (int off = -2; off <= 2; ++off)
          for (int size = 0; size <= 3; ++size) {
            bool inA = pointerContains(a, base, off, size),
                 inB = pointerContains(b, base, off, size);
            if (inA || inB) {
              ASSERT_TRUE(pointerContains(joined, base, off, size));
              ASSERT_TRUE(pointerContains(widened, base, off, size));
            }
            ASSERT_EQ(pointerContains(met, base, off, size), inA && inB);
            if (a.leq(b) && inA)
              ASSERT_TRUE(inB);
          }
    }
}

TEST(PlasmaDomainSoundness, AtomicWritesCannotProveStaleMemoryAssertions) {
  for (const char *write :
       {"%old = atomicrmw xchg i32* %p, i32 1 seq_cst",
        "%pair = cmpxchg i32* %p, i32 0, i32 1 seq_cst seq_cst"}) {
    LLVMContext ctx;
    std::string ir = std::string(R"IR(
      declare void @__VERIFIER_assert(i32)
      define void @f() {
        %p=alloca i32
        store i32 0, i32* %p
        %saved=load i32, i32* %p
    )IR") + write + R"IR(
        %still_zero=icmp eq i32 %saved, 0
        %s=zext i1 %still_zero to i32
        call void @__VERIFIER_assert(i32 %s)
        %now=load i32, i32* %p
        %wrong=icmp eq i32 %now, 0
        %w=zext i1 %wrong to i32
        call void @__VERIFIER_assert(i32 %w)
        ret void
      })IR";
    auto module = parseModuleChecked(ctx, ir.c_str(), "AtomicMemory");
    for (const char *name :
         {"Interval", "Octagon", "Wrapped", "Gauge", "Congruence", "Eq",
          "ExplicitValue", "IntervalCongruence", "OctagonCongruence",
          "GaugeCongruence"}) {
      SCOPED_TRACE(std::string(name) + " " + write);
      PlasmaPropertyOptions options;
      options.abstractDomain = name;
      auto report =
          analyzeFunctionProperties(*module, *module->getFunction("f"),
                                    {PropertyKind::Assertion}, options);
      const auto &assertions = report.byProperty.at(PropertyKind::Assertion);
      EXPECT_EQ(assertions.total(), 2u);
      EXPECT_EQ(assertions.unreachable, 0u);
      for (const auto &finding : report.findings) {
        const auto *call = dyn_cast<CallBase>(finding.instruction);
        ASSERT_NE(call, nullptr);
        if (call->getArgOperand(0)->getName() == "w") {
          EXPECT_NE(finding.verdict, symabs_ai::PropertyVerdict::Safe);
          EXPECT_NE(finding.verdict, symabs_ai::PropertyVerdict::Unreachable);
        } else {
          // Some alias backends cannot identify the initial cmpxchg cell;
          // the saved register may be unknown, but cannot be a definite error.
          EXPECT_NE(finding.verdict, symabs_ai::PropertyVerdict::Error);
        }
      }
    }
  }
}

TEST(PlasmaDomainSoundness, SparseExpressionsAndInvalidInputsAreHandled) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, "define void @f(i8 %x) { ret void }",
                                   "SparseExpressions");
  auto *x = module->getFunction("f")->getArg(0);
  LinearExpression expression;
  expression.terms[x] = 2;
  expression.constant = 5;
  expression.add(expression, -1);
  EXPECT_TRUE(expression.terms.empty());
  EXPECT_EQ(expression.constant, Integer(0));
  expression.terms[x] = 0;
  expression.constant = 1;
  IntervalDomain domain;
  NumericDomain<IntervalDomain> api(domain);
  EXPECT_TRUE(domain.isBottom(
      api.add(domain.top(), {{expression, LinearRelation::LessEqual}})));
  expression.constant = 0;
  EXPECT_FALSE(domain.isBottom(
      api.add(domain.top(), {{expression, LinearRelation::Equal}})));
  expression.terms[nullptr] = 1;
  EXPECT_THROW(api.add(domain.top(), {{expression, LinearRelation::Equal}}),
               std::invalid_argument);
  EXPECT_THROW(api.assign(domain.top(), nullptr, {}), std::invalid_argument);
  EXPECT_THROW(api.backwardAssign(domain.top(), domain.top(), nullptr, {}),
               std::invalid_argument);
  EXPECT_THROW(Integer(1) / Integer(0), std::domain_error);
  EXPECT_THROW(Integer(1) % Integer(0), std::domain_error);
  Interval empty{2, 1, false};
  EXPECT_TRUE(empty.isBottom());
  EXPECT_EQ(empty, Interval::bottom());
  auto state = domain.top();
  state.set(x, empty);
  EXPECT_TRUE(domain.isBottom(state));
  GaugeState gauge;
  gauge.setCounterBound(1, {-2, -1, false});
  EXPECT_TRUE(gauge.isBottom());
}

TEST(PlasmaDomainSoundness, NativeCongruenceCoefficientsStayBounded) {
  auto value = Congruence::create(2, 0);
  for (unsigned i = 0; i < 64; ++i)
    value = value.mul(value).wrapToBitWidth(64, true);
  EXPECT_TRUE(value.isConstant());
  EXPECT_EQ(value.constantValue(), 0);
  auto noDefinedResult = Congruence::create(256, 127)
                             .mul(Congruence::constant(2))
                             .wrapToBitWidth(8, true);
  EXPECT_TRUE(noDefinedResult.isTop());
}

TEST(PlasmaDomainSoundness, AlignmentRespectsExplicitContractsAndSignedIndices) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    target datalayout = "e-p:64:64:64:32-i64:64"
    @g = global i64 0, align 1
    @natural = global i64 0
    declare align 32 i8* @aligned_result()
    define void @f() {
      %under = alloca i64, align 1
      %base = alloca i8, align 16
      %minus = getelementptr i8, i8* %base, i1 true
      %back = getelementptr i8, i8* %minus, i64 1
      %call = call i8* @aligned_result()
      ret void
    })IR",
                                   "PointerAlignment");
  HeapRegionOracle oracle(*module);
  CongruenceDomain domain(nullptr, nullptr, &oracle);
  auto *f = module->getFunction("f");
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto state = domain.post(edge, domain.top());
  auto it = f->getEntryBlock().begin();
  auto *under = &*it++;
  auto *base = &*it++;
  auto *minus = &*it++;
  auto *back = &*it++;
  auto *call = &*it++;
  EXPECT_TRUE(domain.queryPointerAlignment(state, under).isTop());
  EXPECT_TRUE(
      domain
          .queryPointerAlignment(state, module->getGlobalVariable("g"), &oracle)
          .isTop());
  EXPECT_EQ(domain.queryPointerAlignment(
                state, module->getGlobalVariable("natural"), &oracle),
            Congruence::create(8, 0));
  EXPECT_EQ(domain.queryPointerAlignment(state, base),
            Congruence::create(16, 0));
  EXPECT_EQ(domain.queryPointerAlignment(state, minus),
            Congruence::create(16, 15));
  EXPECT_EQ(domain.queryPointerAlignment(state, back),
            Congruence::create(16, 0));
  EXPECT_EQ(domain.queryPointerAlignment(state, call),
            Congruence::create(32, 0));
}

TEST(PlasmaDomainSoundness, GepDisplacementsUseTargetIndexWidth) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    target datalayout = "e-p:64:64:64:32"
    define void @f(i8* %base, i64 %index, i1 %boolean) {
      %constant = getelementptr i8, i8* %base, i64 4294967295
      %variable = getelementptr i8, i8* %base, i64 %index
      %bool = getelementptr i8, i8* %base, i1 %boolean
      ret void
    })IR",
                                   "GepIndexWidth");
  auto *f = module->getFunction("f");
  auto it = f->getEntryBlock().begin();
  for (const Interval &index : {Interval::point(4294967295LL),
                                Interval{4294967294LL, 4294967295LL, false}}) {
    auto query = [&](const Value *v) {
      return v == f->getArg(1) ? index : Interval{0, 1, false};
    };
    EXPECT_EQ(computeGepByteDelta(*cast<GEPOperator>(&*it),
                                  module->getDataLayout(), query),
              Interval::point(-1));
    EXPECT_EQ(
        computeGepByteDelta(*cast<GEPOperator>(&*std::next(it)),
                            module->getDataLayout(), query),
        (index.isPoint() ? Interval::point(-1) : Interval{-2, -1, false}));
    EXPECT_EQ(computeGepByteDelta(*cast<GEPOperator>(&*std::next(it, 2)),
                                  module->getDataLayout(), query),
              (Interval{-1, 0, false}));
  }
}

TEST(PlasmaDomainSoundness, BlockWiseTransfersInvalidateUnsupportedMemoryWrites) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    declare i32 @pure() readnone
    define void @f(i32* %p, i32 %saved) {
      %r = call i32 @pure()
      %old = atomicrmw xchg i32* %p, i32 1 seq_cst
      ret void
    })IR",
                                   "FastMemoryHavoc");
  auto *f = module->getFunction("f");
  auto *atomic = f->getEntryBlock().front().getNextNode();
  RegionKey cell{1, 0, 4, false};
  for (auto strategy : {BlockTransferStrategy::InstructionWise,
                        BlockTransferStrategy::BlockWise}) {
    BlockTransferPolicy policy(strategy);
    IntervalDomain id(&policy);
    OctagonDomain od(&policy);
    auto is = id.top();
    is.regionMemory().strongUpdate(cell, Interval::point(0));
    is.setMemory(f->getArg(0), Interval::point(0));
    is.set(f->getArg(1), Interval::point(7));
    Transition edge;
    edge.source = &f->getEntryBlock();
    edge.stopBefore = atomic;
    is = id.post(edge, is);
    EXPECT_EQ(is.regionMemory().lookup(cell), Interval::point(0));
    edge.segmentStart = atomic;
    edge.stopBefore = edge.source->getTerminator();
    is = id.post(edge, is);
    EXPECT_TRUE(is.regionMemory().empty());
    EXPECT_FALSE(is.getMemory(f->getArg(0)).has_value());
    EXPECT_EQ(id.queryInterval(is, f->getArg(1)), Interval::point(7));
    OctagonMatrix matrix(1);
    matrix.set(0, 1, 0);
    matrix.set(1, 0, 0);
    OctagonState os({}, {{cell, 0}}, matrix);
    os.regionMemory().strongUpdate(cell, Interval::point(0));
    os = od.post(edge, os);
    EXPECT_TRUE(os.regionMemory().empty());
    EXPECT_TRUE(os.regionToIndex().empty());
  }
}

TEST(PlasmaDomainSoundness, NonzeroGepFromNullDoesNotRemainNull) {
  LLVMContext ctx;
  auto module = parseModuleChecked(ctx, R"IR(
    define void @f() {
      %nonzero = getelementptr i8, i8* null, i64 1
      %zero = getelementptr i8, i8* null, i64 0
      ret void
    })IR",
                                   "NullArithmetic");
  auto *f = module->getFunction("f");
  auto *nonzero = &f->getEntryBlock().front();
  auto *zero = nonzero->getNextNode();
  Transition edge;
  edge.source = &f->getEntryBlock();
  edge.stopBefore = edge.source->getTerminator();
  auto check = [&](auto &domain) {
    auto state = domain.post(edge, domain.top());
    EXPECT_TRUE(domain.queryPointer(state, nonzero).isDefinitelyNonNull());
    EXPECT_TRUE(domain.queryPointer(state, zero).isDefinitelyNull());
  };
  IntervalDomain interval;
  GaugeDomain gauge;
  WrappedIntervalDomain wrapped;
  OctagonDomain octagon;
  check(interval);
  check(gauge);
  check(wrapped);
  check(octagon);
  auto nullable = PointerAbstractValue::singleton(1, Interval::point(0),
                                                  Interval::point(8), true);
  EXPECT_EQ(addPointerOffset(nullable, Interval::point(1), false).kind,
            PointerAbstractValue::BaseKind::Unknown);
}
} // namespace
