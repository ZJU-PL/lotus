#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {
class PlasmaEqDomainParity : public testing::Test {
protected:
  LLVMContext context;
  std::unique_ptr<Module> module = parseModuleChecked(context, R"IR(
    define void @f(i32 %x, i32 %y, i32 %z, i32 %w, i32* %p, i64 %wide) {
      ret void
    }
  )IR", "PlasmaEqDomainParity");
  const Value *x = module->getFunction("f")->getArg(0);
  const Value *y = module->getFunction("f")->getArg(1);
  const Value *z = module->getFunction("f")->getArg(2);
  const Value *w = module->getFunction("f")->getArg(3);
  const Value *p = module->getFunction("f")->getArg(4);
  const Value *wide = module->getFunction("f")->getArg(5);
  const ConstantInt *zero = ConstantInt::get(Type::getInt32Ty(context), 0);
  const ConstantInt *one = ConstantInt::get(Type::getInt32Ty(context), 1);
  const RegionKey cell{1, 0, 4, false};
  EqDomain domain;
};

TEST_F(PlasmaEqDomainParity, ScalarAndMemoryGreatestLowerBoundLaws) {
  std::vector<EqState> states{domain.bottom()};
  for (unsigned mask = 0; mask != 8; ++mask) {
    for (unsigned memory = 0; memory != 3; ++memory) {
      EqState state;
      if (mask & 1)
        state.unite(x, y);
      if (mask & 2)
        state.unite(y, z);
      if (mask & 4)
        state.unite(z, zero);
      if (memory == 1)
        state.setMemory(p, x);
      if (memory == 2) {
        state.setMemory(p, y);
        state.setRegionMemory(cell, z);
      }
      states.push_back(state);
    }
  }
  EqState differentConstant;
  differentConstant.unite(x, one);
  states.push_back(differentConstant);

  ASSERT_TRUE(domain.supportsMeet());
  ASSERT_TRUE(domain.supportsNarrowing());
  for (unsigned ai = 0; ai != states.size(); ++ai) {
    SCOPED_TRACE(ai);
    const auto &a = states[ai];
    EXPECT_EQ(domain.meet(a, a), a);
    EXPECT_EQ(domain.meet(a, domain.top()), a);
    for (unsigned bi = 0; bi != states.size(); ++bi) {
      SCOPED_TRACE(bi);
      const auto &b = states[bi];
      const auto meet = domain.meet(a, b);
      const auto join = domain.join(a, b);
      ASSERT_TRUE(domain.leq(meet, a));
      ASSERT_TRUE(domain.leq(meet, b));
      ASSERT_TRUE(domain.leq(a, join));
      ASSERT_TRUE(domain.leq(b, join));
      EXPECT_EQ(meet, domain.meet(b, a));
      EXPECT_EQ(join, domain.join(b, a));
      EXPECT_EQ(domain.narrow(a, b), meet);
      EXPECT_EQ(domain.join(a, meet), a);
      EXPECT_EQ(domain.meet(a, join), a);
      for (const auto &lower : states)
        if (domain.leq(lower, a) && domain.leq(lower, b))
          ASSERT_TRUE(domain.leq(lower, meet));
    }
  }
}

TEST_F(PlasmaEqDomainParity, MemoryConjunctionConnectsScalarClasses) {
  EqState a, b;
  a.setMemory(p, x);
  a.setRegionMemory(cell, z);
  b.setMemory(p, y);
  b.setRegionMemory(cell, w);
  b.unite(y, z);
  const auto meet = domain.meet(a, b);
  EXPECT_EQ(meet.find(x), meet.find(w));
  EXPECT_EQ(meet.getMemory(p), meet.find(x));
  EXPECT_EQ(meet.getRegionMemory(cell), meet.find(x));
  EXPECT_TRUE(meet.isContainedIn(a));
  EXPECT_TRUE(meet.isContainedIn(b));
  EXPECT_NE(a.find(x), a.find(w));
  EXPECT_NE(b.find(x), b.find(w));
}

TEST_F(PlasmaEqDomainParity, OverlappingDifferentWidthsSurviveLatticeOperations) {
  const RegionKey overlapping{1, 0, 8, false};
  EqState a, b;
  a.setRegionMemory(cell, x);
  b.setRegionMemory(overlapping, wide);
  const auto meet = domain.meet(a, b);
  EXPECT_EQ(meet.regionMemory().size(), 2u);
  EXPECT_EQ(meet.getRegionMemory(cell), x);
  EXPECT_EQ(meet.getRegionMemory(overlapping), wide);
  EXPECT_TRUE(meet.isContainedIn(a));
  EXPECT_TRUE(meet.isContainedIn(b));
  EXPECT_EQ(meet.join(meet), meet);
  EXPECT_EQ(meet.meet(meet), meet);
  EXPECT_EQ(domain.project(meet, {x, wide}), meet);
  auto renamed = domain.rename(meet, {{x, y}});
  EXPECT_EQ(renamed.regionMemory().size(), 2u);
  EXPECT_EQ(renamed.getRegionMemory(cell), y);
  EXPECT_EQ(renamed.getRegionMemory(overlapping), wide);
  // Store semantics still invalidate distinct overlapping cells.
  renamed.setRegionMemory(cell, z);
  EXPECT_EQ(renamed.regionMemory().size(), 1u);
  EXPECT_EQ(renamed.getRegionMemory(overlapping), nullptr);
}

TEST_F(PlasmaEqDomainParity, ConstantConflictsIncludeMemoryAndNonconstantRoots) {
  EqState a, b;
  a.unite(zero, x); // Deliberately leave a nonconstant union-find root.
  b.unite(one, y);
  a.setMemory(p, x);
  b.setMemory(p, y);
  EXPECT_EQ(a.knownInteger(x), zero);
  EXPECT_EQ(domain.queryConstant(a, x), std::optional<int64_t>(0));
  EXPECT_TRUE(a.meet(b).isBottom());
  a.clearMemory();
  b.clearMemory();
  a.setRegionMemory(cell, x);
  b.setRegionMemory(cell, y);
  EXPECT_TRUE(a.meet(b).isBottom());
  EXPECT_TRUE(b.meet(a).isBottom());

  EqState conflict;
  conflict.unite(zero, x);
  conflict.unite(one, y);
  conflict.unite(x, y);
  EXPECT_TRUE(conflict.isBottom());
  conflict.ensure(z);
  conflict.setMemory(p, z);
  conflict.setRegionMemory(cell, z);
  EXPECT_TRUE(conflict.keys().empty());
  EXPECT_TRUE(conflict.memory().empty());
  EXPECT_TRUE(conflict.regionMemory().empty());
  EXPECT_EQ(conflict, domain.bottom());
}

TEST_F(PlasmaEqDomainParity, TransferFindsConstantsBehindVariableRepresentatives) {
  auto arithmetic = parseModuleChecked(context, R"IR(
    define void @arithmetic(i32 %input) {
      %sum = add i32 %input, 1
      %equal = icmp eq i32 %sum, 1
      ret void
    }
  )IR", "EqConstantRepresentative");
  const auto *function = arithmetic->getFunction("arithmetic");
  EqState state;
  state.unite(zero, function->getArg(0));
  EXPECT_EQ(state.find(zero), function->getArg(0));
  Transition edge;
  edge.source = &arithmetic->getFunction("arithmetic")->getEntryBlock();
  const auto result = domain.post(edge, state);
  const auto *sum = &function->getEntryBlock().front();
  const auto *equal = sum->getNextNode();
  EXPECT_EQ(result.knownInteger(sum), one);
  ASSERT_NE(result.knownInteger(equal), nullptr);
  EXPECT_TRUE(result.knownInteger(equal)->isOne());
}

TEST_F(PlasmaEqDomainParity, PointerAndDifferentWidthConstantsStayConservative) {
  const auto *null32 = ConstantPointerNull::get(Type::getInt32PtrTy(context));
  const auto *null8 = ConstantPointerNull::get(Type::getInt8PtrTy(context));
  EqState a, b;
  a.unite(p, null32);
  b.unite(p, null8);
  EXPECT_FALSE(a.meet(b).isBottom());
  EqState variableRoot;
  variableRoot.unite(null8, p);
  EXPECT_EQ(variableRoot.find(null8), p);
  EXPECT_EQ(domain.queryConstant(variableRoot, p), std::optional<int64_t>(0));
  EXPECT_TRUE(domain.assumeCondition(variableRoot, p, true).isBottom());
  const auto *wideZero = ConstantInt::get(Type::getInt64Ty(context), 0);
  const auto *wideOne = ConstantInt::get(Type::getInt64Ty(context), 1);
  EqState mixed;
  mixed.unite(x, zero);
  mixed.unite(x, wideOne);
  EXPECT_FALSE(mixed.isBottom());
  mixed.unite(x, wideZero);
  EXPECT_TRUE(mixed.isBottom());
}

TEST_F(PlasmaEqDomainParity, ProjectionAndForgetPreserveSurvivingMemoryEqualities) {
  EqState state;
  state.unite(zero, x);
  state.unite(y, x);
  state.unite(z, x);
  state.setMemory(p, x);
  state.setRegionMemory(cell, x);
  state.ensure(w);
  const auto projected = domain.project(state, {y});
  EXPECT_EQ(projected.find(y), projected.find(zero));
  EXPECT_EQ(projected.knownInteger(y), zero);
  EXPECT_EQ(projected.getMemory(p), projected.find(y));
  EXPECT_EQ(projected.getRegionMemory(cell), projected.find(y));
  EXPECT_EQ(projected.find(x), x);
  EXPECT_EQ(projected.find(z), z);
  EXPECT_EQ(domain.trackedVariables(projected), std::vector<const Value *>{y});
  const auto forgotten = domain.forget(state, x);
  EXPECT_EQ(forgotten.find(y), forgotten.find(z));
  EXPECT_EQ(forgotten.knownInteger(y), zero);
  EXPECT_EQ(forgotten.getRegionMemory(cell), forgotten.find(y));
  EXPECT_EQ(forgotten.find(x), x);
  EXPECT_EQ(state.find(x), state.find(y));
}

TEST_F(PlasmaEqDomainParity, MemoryOnlyRepresentativesParticipateInJoinAndRename) {
  EqState a, b;
  a.setMemory(p, x);
  a.setRegionMemory(cell, x);
  b.unite(x, y);
  b.setMemory(p, y);
  b.setRegionMemory(cell, y);
  EXPECT_EQ(a.join(b), a);
  EXPECT_EQ(b.join(a), a);
  const auto renamed = domain.rename(a, {{x, z}});
  EXPECT_EQ(renamed.getMemory(p), z);
  EXPECT_EQ(renamed.getRegionMemory(cell), z);
  EXPECT_EQ(domain.trackedVariables(renamed), std::vector<const Value *>{z});
  EXPECT_EQ(domain.project(a, {}), domain.top());
  EXPECT_EQ(domain.forget(a, x), domain.top());
}

TEST_F(PlasmaEqDomainParity, ParallelRenameHandlesCyclesAndOverwrittenTargets) {
  EqState state;
  state.unite(x, zero);
  state.unite(y, one);
  state.unite(z, x);
  state.setMemory(p, x);
  state.setRegionMemory(cell, y);
  const auto swapped = domain.rename(state, {{x, y}, {y, x}});
  EXPECT_EQ(swapped.knownInteger(x), one);
  EXPECT_EQ(swapped.knownInteger(y), zero);
  EXPECT_EQ(swapped.find(z), swapped.find(y));
  EXPECT_EQ(swapped.getMemory(p), swapped.find(y));
  EXPECT_EQ(swapped.getRegionMemory(cell), swapped.find(x));
  EXPECT_EQ(domain.rename(swapped, {{x, y}, {y, x}}), state);

  const auto overwritten = domain.rename(state, {{x, y}});
  EXPECT_FALSE(overwritten.isBottom());
  EXPECT_EQ(overwritten.knownInteger(y), zero);
  EXPECT_EQ(overwritten.find(x), x);
  EXPECT_EQ(overwritten.find(z), overwritten.find(y));
  // The old y value remains expressible as the constant 1 in memory.
  EXPECT_EQ(overwritten.getRegionMemory(cell), overwritten.find(one));
  EXPECT_EQ(state.knownInteger(y), one);

  EqState unknownSource;
  unknownSource.setMemory(p, y);
  EXPECT_EQ(domain.rename(unknownSource, {{x, y}}), domain.top());

  EqState equivalentSources;
  equivalentSources.unite(x, y);
  const auto both = domain.rename(equivalentSources, {{x, z}, {y, w}});
  EXPECT_EQ(both.find(z), both.find(w));
  EXPECT_EQ(both.find(x), x);
  EXPECT_EQ(both.find(y), y);
}

TEST_F(PlasmaEqDomainParity, CopyPreservesSourcesAndDropsOldDestination) {
  EqState state;
  state.unite(x, zero);
  state.unite(y, one);
  state.unite(z, y);
  state.setMemory(p, y);
  const auto copied = domain.assignCopy(state, y, x);
  EXPECT_FALSE(copied.isBottom());
  EXPECT_EQ(copied.knownInteger(y), zero);
  EXPECT_EQ(copied.knownInteger(z), one);
  EXPECT_EQ(copied.getMemory(p), copied.find(one));
  EXPECT_EQ(domain.assignCopy(state, x, x), state);
  EXPECT_EQ(domain.assignCopy(domain.bottom(), x, y), domain.bottom());
  const auto unknown = domain.assignCopy(state, y,
                                        UndefValue::get(y->getType()));
  EXPECT_EQ(unknown.find(y), y);
  EXPECT_EQ(unknown.knownInteger(y), nullptr);
  EXPECT_EQ(unknown.knownInteger(z), one);
}

TEST_F(PlasmaEqDomainParity, InvalidRenameAndCopyAreRejected) {
  EXPECT_THROW(domain.rename(domain.top(), {{x, z}, {y, z}}),
               std::invalid_argument);
  EXPECT_THROW(domain.rename(domain.top(), {{x, wide}}), std::invalid_argument);
  EXPECT_THROW(domain.rename(domain.top(), {{zero, x}}), std::invalid_argument);
  EXPECT_THROW(domain.rename(domain.top(), {{x, zero}}), std::invalid_argument);
  EXPECT_THROW(domain.assignCopy(domain.top(), x, wide), std::invalid_argument);
  EXPECT_THROW(domain.assignCopy(domain.top(), zero, x), std::invalid_argument);
}
} // namespace
