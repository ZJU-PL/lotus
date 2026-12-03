#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {
template <typename Domain> struct FiniteTraits;
template <> struct FiniteTraits<ExplicitValueDomain> {
  static ExplicitValue top() { return ExplicitValue::top(); }
  static ExplicitValue zero() { return ExplicitValue::constant(0); }
  static ExplicitValue nonzero() { return ExplicitValue::constant(1); }
  static ExplicitValue get(const ExplicitValueState &s, const Value *v) {
    return *s.get(v);
  }
};
template <> struct FiniteTraits<NonZeroDomain> {
  static NonZeroFact top() { return NonZeroFact::Top; }
  static NonZeroFact zero() { return NonZeroFact::Zero; }
  static NonZeroFact nonzero() { return NonZeroFact::NonZero; }
  static NonZeroFact get(const NonZeroState &s, const Value *v) {
    return s.get(v);
  }
};

class PlasmaFiniteDomainParity : public testing::Test {
protected:
  LLVMContext context;
  std::unique_ptr<Module> module = parseModuleChecked(context, R"IR(
    define void @f(i32 %x, i32 %y, i32 %z, i32* %p, i32* %q,
                   i32* nonnull %nonnull) {
      %local = alloca i32
      ret void
    }
  )IR", "PlasmaFiniteDomainParity");
  const Value *x = module->getFunction("f")->getArg(0);
  const Value *y = module->getFunction("f")->getArg(1);
  const Value *z = module->getFunction("f")->getArg(2);
  const Value *p = module->getFunction("f")->getArg(3);
  const Value *q = module->getFunction("f")->getArg(4);
  const Value *nonnull = module->getFunction("f")->getArg(5);
  const Value *local = &module->getFunction("f")->getEntryBlock().front();
  const ConstantInt *zero = ConstantInt::get(Type::getInt32Ty(context), 0);
  const ConstantInt *one = ConstantInt::get(Type::getInt32Ty(context), 1);
  const RegionKey cell{1, 0, 4, false};

  template <typename Domain> void checkLattice() {
    using Traits = FiniteTraits<Domain>;
    using State = typename Domain::State;
    Domain domain;
    const auto values = {Traits::top(), Traits::zero(), Traits::nonzero()};
    std::vector<State> states{domain.bottom()};
    for (const auto &vx : values)
      for (const auto &vy : values)
        for (const auto &vm : values) {
          State state;
          state.set(x, vx);
          state.set(y, vy);
          state.regionMemory().strongUpdate(cell, vm);
          states.push_back(state);
        }
    State zeroInitialized;
    zeroInitialized.zeroInitRegions().insert(cell.regionId);
    states.push_back(zeroInitialized);
    State summary;
    summary.regionMemory().setSmashed(cell.regionId, Traits::zero(), 4);
    states.push_back(summary);
    EXPECT_TRUE(domain.supportsMeet());
    EXPECT_TRUE(domain.supportsNarrowing());
    for (unsigned ai = 0; ai != states.size(); ++ai) {
      SCOPED_TRACE(ai);
      const auto &a = states[ai];
      EXPECT_TRUE(domain.equal(a.meet(a), a));
      EXPECT_TRUE(domain.equal(a.meet(domain.top()), a));
      for (unsigned bi = 0; bi != states.size(); ++bi) {
        SCOPED_TRACE(bi);
        const auto &b = states[bi];
        const auto meet = domain.meet(a, b);
        const auto join = domain.join(a, b);
        ASSERT_TRUE(domain.leq(meet, a));
        ASSERT_TRUE(domain.leq(meet, b));
        EXPECT_TRUE(domain.equal(meet, domain.meet(b, a)));
        EXPECT_TRUE(domain.equal(domain.narrow(a, b), meet));
        EXPECT_TRUE(domain.equal(domain.meet(a, join), a));
        EXPECT_TRUE(domain.equal(domain.join(a, meet), a));
        for (const auto &lower : states)
          if (domain.leq(lower, a) && domain.leq(lower, b))
            ASSERT_TRUE(domain.leq(lower, meet));
      }
    }
  }

  template <typename Domain> void checkContradictions() {
    using Traits = FiniteTraits<Domain>;
    Domain domain;
    typename Domain::State a, b;
    a.set(x, Traits::zero());
    b.set(x, Traits::nonzero());
    auto result = domain.meet(a, b);
    EXPECT_TRUE(result.isBottom());
    EXPECT_EQ(result, domain.bottom());
    EXPECT_TRUE(Domain::trackedVariables(result).empty());
    EXPECT_TRUE(result.regionMemory().empty());
    EXPECT_TRUE(result.zeroInitRegions().empty());
    a = domain.top();
    b = domain.top();
    a.regionMemory().strongUpdate(cell, Traits::zero());
    b.regionMemory().strongUpdate(cell, Traits::nonzero());
    EXPECT_EQ(a.meet(b), domain.bottom());
    b.regionMemory().setSmashed(cell.regionId, Traits::nonzero(), cell.size);
    EXPECT_EQ(a.meet(b), domain.bottom());
    a = domain.top();
    a.zeroInitRegions().insert(cell.regionId);
    EXPECT_EQ(a.meet(b), domain.bottom());
    b.regionMemory().setSmashed(cell.regionId, Traits::zero(), 8);
    EXPECT_FALSE(a.meet(b).isBottom());
    b.regionMemory().strongUpdate(cell, Traits::nonzero());
    EXPECT_EQ(a.meet(b), domain.bottom());
    result.set(x, Traits::zero());
    EXPECT_TRUE(Domain::trackedVariables(result).empty());
    EXPECT_EQ(domain.narrow(a, domain.bottom()), domain.bottom());
    auto dirtyBottom = domain.bottom();
    dirtyBottom.regionMemory().strongUpdate(cell, Traits::zero());
    dirtyBottom.zeroInitRegions().insert(1);
    EXPECT_EQ(dirtyBottom, domain.bottom());
    const auto normalized = dirtyBottom.meet(domain.top());
    EXPECT_TRUE(normalized.regionMemory().empty());
    EXPECT_TRUE(normalized.zeroInitRegions().empty());
  }

  template <typename Domain> void checkLargeIntersection() {
    using Traits = FiniteTraits<Domain>;
    Domain domain;
    typename Domain::State a, b;
    for (unsigned i = 0; i != 100; ++i) {
      a.regionMemory().strongUpdate(RegionKey{1, 4 * i, 4, false},
                                    Traits::zero());
      b.regionMemory().strongUpdate(RegionKey{1, 400 + 4 * i, 4, false},
                                    Traits::nonzero());
    }
    const auto result = a.meet(b);
    EXPECT_EQ(result.regionMemory().entries().size(), 200u);
    EXPECT_TRUE(domain.leq(result, a));
    EXPECT_TRUE(domain.leq(result, b));
    EXPECT_TRUE(domain.equal(result.meet(result), result));
    EXPECT_TRUE(domain.equal(domain.join(result, result), result));
  }

  template <typename Domain> void checkVariables() {
    using Traits = FiniteTraits<Domain>;
    Domain domain;
    typename Domain::State state;
    state.set(x, Traits::zero());
    state.set(y, Traits::nonzero());
    state.regionMemory().strongUpdate(cell, Traits::zero());
    state.zeroInitRegions().insert(2);
    const auto swapped = domain.rename(state, {{x, y}, {y, x}});
    EXPECT_EQ(Traits::get(swapped, x), Traits::nonzero());
    EXPECT_EQ(Traits::get(swapped, y), Traits::zero());
    EXPECT_EQ(domain.rename(swapped, {{x, y}, {y, x}}), state);
    const auto overwritten = domain.rename(state, {{x, y}});
    EXPECT_EQ(Traits::get(overwritten, x), Traits::top());
    EXPECT_EQ(Traits::get(overwritten, y), Traits::zero());
    const auto unknownSource = domain.rename(state, {{z, y}});
    EXPECT_EQ(Traits::get(unknownSource, y), Traits::top());
    const auto forgotten = domain.forget(state, x);
    EXPECT_EQ(Traits::get(forgotten, x), Traits::top());
    EXPECT_EQ(Traits::get(forgotten, y), Traits::nonzero());
    const auto projected = domain.project(state, {x});
    EXPECT_EQ(Domain::trackedVariables(projected), std::vector<const Value *>{x});
    EXPECT_EQ(projected.regionMemory(), state.regionMemory());
    EXPECT_EQ(projected.zeroInitRegions(), state.zeroInitRegions());
    const auto copied = domain.assignCopy(state, y, x);
    EXPECT_EQ(Traits::get(copied, y), Traits::zero());
    EXPECT_EQ(Traits::get(copied, x), Traits::zero());
    EXPECT_EQ(domain.assignCopy(state, x, x), state);
    EXPECT_EQ(domain.assignCopy(domain.bottom(), x, y), domain.bottom());
    EXPECT_EQ(Traits::get(domain.assignCopy(state, y, z), y), Traits::top());
    EXPECT_THROW(domain.rename(state, {{x, z}, {y, z}}), std::invalid_argument);
    EXPECT_THROW(domain.rename(state, {{x, p}}), std::invalid_argument);
    EXPECT_THROW(domain.rename(state, {{x, zero}}), std::invalid_argument);
    EXPECT_THROW(domain.rename(state, {{zero, x}}), std::invalid_argument);
    EXPECT_THROW(domain.assignCopy(state, x, p), std::invalid_argument);
    EXPECT_THROW(domain.assignCopy(state, zero, x), std::invalid_argument);
  }

  template <typename Domain> void checkLiteralCopies() {
    using Traits = FiniteTraits<Domain>;
    Domain domain;
    typename Domain::State state;
    state.set(x, Traits::nonzero());
    EXPECT_EQ(Traits::get(domain.assignCopy(state, x, zero), x), Traits::zero());
    EXPECT_EQ(Traits::get(domain.assignCopy(state, x, one), x), Traits::nonzero());
    const auto *null = ConstantPointerNull::get(Type::getInt32PtrTy(context));
    EXPECT_EQ(Traits::get(domain.assignCopy(state, p, null), p), Traits::zero());
    state.set(UndefValue::get(x->getType()), Traits::nonzero());
    state.set(PoisonValue::get(x->getType()), Traits::nonzero());
    EXPECT_EQ(Traits::get(domain.assignCopy(state, x,
                                          UndefValue::get(x->getType())), x),
              Traits::top());
    EXPECT_EQ(Traits::get(domain.assignCopy(state, x,
                                          PoisonValue::get(x->getType())), x),
              Traits::top());
    // Raw carrier lookup deliberately differs from LLVM-aware literal queries.
    EXPECT_EQ(Traits::get(domain.top(), zero), Traits::top());
    EXPECT_EQ(Traits::get(domain.top(), nonnull), Traits::top());
    EXPECT_EQ(Traits::get(domain.top(), local), Traits::top());
  }

  template <typename Domain> void checkFrameRestoration() {
    using Traits = FiniteTraits<Domain>;
    auto frames = parseModuleChecked(context, R"IR(
      target datalayout = "e-p:64:64-i64:64"
      @shared = global [4 x i64] zeroinitializer
      define i32 @callee() {
        %local = alloca [4 x i64]
        ret i32 0
      }
      define i32 @caller() {
        %private = alloca [4 x i64]
        %summaries = alloca [4 x i64]
        %result = call i32 @callee()
        ret i32 %result
      }
    )IR", "FiniteDomainFrames");
    auto *caller = frames->getFunction("caller");
    auto *callee = frames->getFunction("callee");
    HeapRegionOracle oracle(*frames);
    Domain domain(nullptr, nullptr, &oracle);
    const auto privateId = oracle.getCanonicalAllocationRegionId(
        *caller, *findInstructionByName(caller, "private"));
    const auto summariesId = oracle.getCanonicalAllocationRegionId(
        *caller, *findInstructionByName(caller, "summaries"));
    const auto localId = oracle.getCanonicalAllocationRegionId(
        *callee, *findInstructionByName(callee, "local"));
    const auto sharedId = oracle.getGlobalRegionId(frames->getGlobalVariable("shared"));
    ASSERT_TRUE(privateId && summariesId && localId && sharedId);
    ASSERT_TRUE(oracle.isStrictlyLocalTo(*privateId, *caller));
    ASSERT_TRUE(oracle.isStrictlyLocalTo(*summariesId, *caller));
    const RegionKey narrow{*privateId, 0, 4, false};
    const RegionKey wide{*privateId, 0, 8, false};
    const RegionKey localCell{*localId, 0, 4, false};
    const RegionKey sharedCell{*sharedId, 0, 4, false};
    auto state = domain.top();
    auto additional = domain.top();
    state.regionMemory().strongUpdate(narrow, Traits::zero());
    additional.regionMemory().strongUpdate(wide, Traits::zero());
    state = state.meet(additional);
    for (uint64_t width : {4u, 8u}) {
      auto constraint = domain.top();
      constraint.regionMemory().setSmashed(*privateId, Traits::zero(), width);
      constraint.regionMemory().setSmashed(*summariesId, Traits::zero(), width);
      state = state.meet(constraint);
    }
    state.regionMemory().strongUpdate(sharedCell, Traits::zero());
    state.zeroInitRegions() = {*privateId, *summariesId};
    Transition call;
    call.source = &caller->getEntryBlock();
    call.call = cast<CallBase>(findInstructionByName(caller, "result"));
    call.callee = callee;
    call.kind = TransitionKind::ReturnSummary;
    const auto entry = domain.postCall(call, state);
    EXPECT_EQ(entry.regionMemory().lookup(narrow), Traits::top());
    EXPECT_EQ(entry.regionMemory().lookupSmashed(*summariesId, 4), Traits::top());
    EXPECT_EQ(entry.regionMemory().lookup(sharedCell), Traits::zero());
    EXPECT_TRUE(entry.zeroInitRegions().empty());

    auto summary = domain.top();
    summary.regionMemory().strongUpdate(sharedCell, Traits::nonzero());
    summary.regionMemory().setSmashed(*localId, Traits::zero(), 4);
    summary.zeroInitRegions().insert(*localId);
    const auto result = domain.postReturn(call, state, summary);
    EXPECT_EQ(result.regionMemory().entries().count(narrow), 1u);
    EXPECT_EQ(result.regionMemory().entries().count(wide), 1u);
    EXPECT_EQ(result.regionMemory().lookup(narrow), Traits::zero());
    EXPECT_EQ(result.regionMemory().lookup(wide), Traits::zero());
    EXPECT_EQ(result.regionMemory().smashedEntries().count(*privateId), 2u);
    EXPECT_EQ(result.regionMemory().smashedEntries().count(*summariesId), 2u);
    for (uint64_t width : {4u, 8u}) {
      EXPECT_EQ(result.regionMemory().lookupSmashed(*privateId, width), Traits::zero());
      EXPECT_EQ(result.regionMemory().lookupSmashed(*summariesId, width), Traits::zero());
    }
    EXPECT_EQ(result.regionMemory().lookup(sharedCell), Traits::nonzero());
    EXPECT_EQ(result.regionMemory().lookup(localCell), Traits::top());
    EXPECT_EQ(result.zeroInitRegions(), (std::set<uint32_t>{*privateId, *summariesId}));
    EXPECT_EQ(Traits::get(result, call.call), Traits::zero());
    summary.regionMemory().setSmashed(*privateId, Traits::nonzero(), 4);
    summary.regionMemory().setSmashed(*summariesId, Traits::zero(), 8);
    summary.zeroInitRegions().insert(*summariesId);
    const auto unknownCaller = domain.postReturn(call, domain.top(), summary);
    EXPECT_EQ(unknownCaller.regionMemory().lookup(narrow), Traits::top());
    EXPECT_EQ(unknownCaller.regionMemory().lookupSmashed(*summariesId, 8),
              Traits::top());
    EXPECT_TRUE(unknownCaller.zeroInitRegions().empty());
  }
};

TEST_F(PlasmaFiniteDomainParity, ExplicitLatticeLaws) {
  checkLattice<ExplicitValueDomain>();
}
TEST_F(PlasmaFiniteDomainParity, NonzeroLatticeLaws) {
  checkLattice<NonZeroDomain>();
}
TEST_F(PlasmaFiniteDomainParity, ExplicitContradictionsNormalizeBottom) {
  checkContradictions<ExplicitValueDomain>();
}
TEST_F(PlasmaFiniteDomainParity, NonzeroContradictionsNormalizeBottom) {
  checkContradictions<NonZeroDomain>();
}
TEST_F(PlasmaFiniteDomainParity, ExplicitLargeIntersectionPreservesAllCells) {
  checkLargeIntersection<ExplicitValueDomain>();
}
TEST_F(PlasmaFiniteDomainParity, NonzeroLargeIntersectionPreservesAllCells) {
  checkLargeIntersection<NonZeroDomain>();
}
TEST_F(PlasmaFiniteDomainParity, ExplicitVariableOperations) {
  checkVariables<ExplicitValueDomain>();
}
TEST_F(PlasmaFiniteDomainParity, NonzeroVariableOperations) {
  checkVariables<NonZeroDomain>();
}
TEST_F(PlasmaFiniteDomainParity, ExplicitCopiesRecognizeLiterals) {
  checkLiteralCopies<ExplicitValueDomain>();
  EXPECT_EQ(ExplicitValueDomain::queryConstant(ExplicitValueState{}, zero),
            std::optional<int64_t>(0));
}
TEST_F(PlasmaFiniteDomainParity, NonzeroCopiesRecognizeLiterals) {
  checkLiteralCopies<NonZeroDomain>();
  EXPECT_EQ(NonZeroDomain::queryFact(NonZeroState{}, zero), NonZeroFact::Zero);
}
TEST_F(PlasmaFiniteDomainParity, ExplicitFrameRestorationCopiesAllConstraints) {
  checkFrameRestoration<ExplicitValueDomain>();
}
TEST_F(PlasmaFiniteDomainParity, NonzeroFrameRestorationCopiesAllConstraints) {
  checkFrameRestoration<NonZeroDomain>();
}

TEST_F(PlasmaFiniteDomainParity, TypedSummariesAreConjunctiveAndWidthSpecific) {
  ExplicitValueDomain explicitDomain;
  ExplicitValueState a, b;
  a.regionMemory().setSmashed(1, ExplicitValue::constant(1), 4);
  b.regionMemory().setSmashed(1, ExplicitValue::constant(4294967297LL), 8);
  const auto result = a.meet(b);
  ASSERT_FALSE(result.isBottom());
  EXPECT_EQ(result.regionMemory().smashedEntries().size(), 2u);
  EXPECT_EQ(result.regionMemory().lookupSmashed(1, 4), ExplicitValue::constant(1));
  EXPECT_EQ(result.regionMemory().lookupSmashed(1, 8),
            ExplicitValue::constant(4294967297LL));
  EXPECT_TRUE(result.regionMemory().lookupSmashed(1, 2).isTop());
  EXPECT_TRUE(explicitDomain.leq(result, a));
  EXPECT_TRUE(explicitDomain.leq(result, b));
  ExplicitValueState conflicting;
  conflicting.regionMemory().setSmashed(1, ExplicitValue::constant(2), 4);
  EXPECT_TRUE(result.meet(conflicting).isBottom());

  NonZeroDomain nonzeroDomain;
  NonZeroState na, nb;
  na.regionMemory().setSmashed(1, NonZeroFact::NonZero, 4);
  nb.regionMemory().setSmashed(1, NonZeroFact::NonZero, 8);
  const auto nonzeroResult = na.meet(nb);
  EXPECT_EQ(nonzeroResult.regionMemory().smashedEntries().size(), 2u);
  EXPECT_EQ(nonzeroResult.regionMemory().lookupSmashed(1, 2), NonZeroFact::Top);
  EXPECT_TRUE(nonzeroDomain.leq(nonzeroResult, na));
  EXPECT_TRUE(nonzeroDomain.leq(nonzeroResult, nb));
  NonZeroState zeros;
  zeros.regionMemory().setSmashed(1, NonZeroFact::Zero);
  EXPECT_TRUE(nonzeroResult.meet(zeros).isBottom());
}

TEST_F(PlasmaFiniteDomainParity, OverlappingCellsSurviveMeet) {
  ExplicitValueState a, b;
  const RegionKey wide{1, 0, 8, false};
  a.regionMemory().strongUpdate(cell, ExplicitValue::constant(1));
  b.regionMemory().strongUpdate(wide, ExplicitValue::constant(4294967297LL));
  auto result = a.meet(b);
  EXPECT_EQ(result.regionMemory().entries().size(), 2u);
  EXPECT_EQ(result.regionMemory().lookup(cell), ExplicitValue::constant(1));
  EXPECT_EQ(result.regionMemory().lookup(wide),
            ExplicitValue::constant(4294967297LL));
  result.regionMemory().strongUpdate(cell, ExplicitValue::constant(0));
  EXPECT_EQ(result.regionMemory().entries().size(), 1u);
}

TEST_F(PlasmaFiniteDomainParity, ExplicitLegacyMemoryAndTopEntries) {
  ExplicitValueState a, b;
  a.setMemory(p, ExplicitValue::constant(0));
  b.setMemory(p, ExplicitValue::constant(1));
  EXPECT_TRUE(a.meet(b).isBottom());
  b.setMemory(p, ExplicitValue::top());
  b.setMemory(q, ExplicitValue::constant(1));
  const auto result = a.meet(b);
  EXPECT_EQ(result.memory_.size(), 2u);
  EXPECT_EQ(result.getMemory(p)->value, std::optional<int64_t>(0));
  EXPECT_EQ(result.getMemory(q)->value, std::optional<int64_t>(1));
  EXPECT_EQ(ExplicitValueDomain().project(result, {}).memory_, result.memory_);
  // Public maps may contain redundant top entries; lattice queries must not
  // dereference their empty optional payloads.
  ExplicitValueState redundant;
  redundant.map_[x] = ExplicitValue::top();
  redundant.memory_[p] = ExplicitValue::top();
  ExplicitValueDomain domain;
  EXPECT_TRUE(domain.equal(redundant, domain.top()));
  EXPECT_TRUE(domain.equal(redundant.meet(domain.top()), domain.top()));
  EXPECT_TRUE(domain.equal(domain.join(redundant, domain.top()), domain.top()));
}

TEST_F(PlasmaFiniteDomainParity, MutablePointerNamesDoNotRegainIntrinsicFacts) {
  NonZeroDomain domain;
  NonZeroState state;
  state.set(nonnull, NonZeroFact::Zero);
  state.set(local, NonZeroFact::Zero);
  state.set(p, NonZeroFact::NonZero);
  EXPECT_EQ(domain.forget(state, nonnull).get(nonnull), NonZeroFact::Top);
  EXPECT_EQ(domain.project(state, {p}).get(local), NonZeroFact::Top);
  const auto renamed = domain.rename(state, {{nonnull, q}});
  EXPECT_EQ(renamed.get(nonnull), NonZeroFact::Top);
  EXPECT_EQ(renamed.get(q), NonZeroFact::Zero);
  EXPECT_EQ(domain.assignCopy(domain.top(), q, nonnull).get(q), NonZeroFact::Top);
  EXPECT_EQ(domain.assignCopy(state, p, local).get(p), NonZeroFact::Zero);
  // Existing LLVM transfer queries retain their attribute/definition behavior.
  EXPECT_EQ(NonZeroDomain::queryFact(domain.top(), nonnull), NonZeroFact::NonZero);
  EXPECT_EQ(NonZeroDomain::queryFact(domain.top(), local), NonZeroFact::NonZero);
}
} // namespace
