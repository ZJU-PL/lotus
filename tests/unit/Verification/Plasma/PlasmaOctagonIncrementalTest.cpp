#include "llvm/IR/Instructions.h"

#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/OctagonMatrix.h"
#include "gtest/gtest.h"

#include <array>
#include <cstdint>
#include <limits>
#include <random>

using lotus::plasma::OctagonMatrix;

namespace {

using Update = OctagonMatrix::ClosureUpdate;

void expectSameClosure(const OctagonMatrix &actual,
                       const OctagonMatrix &expected) {
  ASSERT_EQ(actual.dim(), expected.dim());
  ASSERT_EQ(actual.hasNegativeSelfLoop(), expected.hasNegativeSelfLoop());
  // The magnitude of a negative diagonal is not a canonical bottom encoding.
  if (expected.hasNegativeSelfLoop())
    return;
  for (std::size_t i = 0; i < actual.dim(); ++i)
    for (std::size_t j = 0; j < actual.dim(); ++j)
      ASSERT_EQ(actual.get(i, j), expected.get(i, j)) << i << ", " << j;
}

void expectTightClosed(const OctagonMatrix &matrix) {
  if (matrix.hasNegativeSelfLoop())
    return;
  for (std::size_t i = 0; i < matrix.dim(); ++i) {
    ASSERT_EQ(matrix.get(i, i), 0);
    if (auto unary = matrix.get(i, i ^ 1))
      ASSERT_EQ(*unary % 2, 0);
    for (std::size_t j = 0; j < matrix.dim(); ++j) {
      const auto bound = matrix.get(i, j);
      ASSERT_EQ(bound, matrix.get(j ^ 1, i ^ 1));
      if (auto left = matrix.get(i, i ^ 1))
        if (auto right = matrix.get(j ^ 1, j)) {
          ASSERT_TRUE(bound.has_value());
          ASSERT_LE(static_cast<__int128>(*bound),
                    static_cast<__int128>(*left) / 2 + *right / 2);
        }
      for (std::size_t k = 0; k < matrix.dim(); ++k)
        if (auto left = matrix.get(i, k))
          if (auto right = matrix.get(k, j)) {
            ASSERT_TRUE(bound.has_value());
            ASSERT_LE(static_cast<__int128>(*bound),
                      static_cast<__int128>(*left) + *right);
          }
    }
  }
}

Update addAndCompare(OctagonMatrix &incremental, OctagonMatrix &reference,
                     std::size_t i, std::size_t j, int64_t bound) {
  reference.setMin(i, j, bound);
  reference.setMin(j ^ 1, i ^ 1, bound);
  reference.strongClosureInPlace();
  const Update result = incremental.tightenAndClose(i, j, bound);
  expectSameClosure(incremental, reference);
  return result;
}

TEST(PlasmaOctagonIncremental, RepeatedGeneratedSatisfiableConstraints) {
  std::mt19937_64 random(0x51fa0c7aULL);
  std::size_t incrementalUpdates = 0;
  for (std::size_t variables = 1; variables <= 10; ++variables)
    for (unsigned trial = 0; trial < 40; ++trial) {
      SCOPED_TRACE(::testing::Message()
                   << variables << " vars, trial " << trial);
      std::vector<int64_t> witness(variables);
      for (auto &value : witness)
        value = static_cast<int64_t>(random() % 41) - 20;
      auto term = [&](std::size_t node) {
        return (node & 1) ? -witness[node / 2] : witness[node / 2];
      };
      OctagonMatrix actual(variables);
      actual.strongClosureInPlace();
      OctagonMatrix expected = actual;
      for (unsigned step = 0; step < 60; ++step) {
        SCOPED_TRACE(step);
        const std::size_t i = random() % actual.dim();
        // Exercise unary edges deliberately as well as arbitrary binary ones.
        const std::size_t j = step % 3 ? random() % actual.dim() : (i ^ 1);
        const int64_t bound =
            term(j) - term(i) + static_cast<int64_t>(random() % 13);
        const auto result = addAndCompare(actual, expected, i, j, bound);
        ASSERT_FALSE(actual.hasNegativeSelfLoop());
        ASSERT_NE(result, Update::FullClosure);
        incrementalUpdates += result == Update::Incremental;
      }
      expectTightClosed(actual);
    }
  EXPECT_GT(incrementalUpdates, 4000U);
}

TEST(PlasmaOctagonIncremental, GeneratedConstraintsDetectInconsistency) {
  std::mt19937_64 random(0xb0770c7aULL);
  std::size_t bottoms = 0;
  for (std::size_t variables = 1; variables <= 8; ++variables)
    for (unsigned trial = 0; trial < 80; ++trial) {
      SCOPED_TRACE(::testing::Message()
                   << variables << " vars, trial " << trial);
      OctagonMatrix actual(variables);
      actual.strongClosureInPlace();
      OctagonMatrix expected = actual;
      for (unsigned step = 0; step < 50; ++step) {
        SCOPED_TRACE(step);
        const auto result = addAndCompare(
            actual, expected, random() % actual.dim(), random() % actual.dim(),
            static_cast<int64_t>(random() % 31) - 15);
        ASSERT_NE(result, Update::FullClosure);
        if (actual.hasNegativeSelfLoop()) {
          ++bottoms;
          EXPECT_EQ(result, Update::Bottom);
          break;
        }
        expectTightClosed(actual);
      }
    }
  EXPECT_GT(bottoms, 600U);
}

TEST(PlasmaOctagonIncremental, DisconnectedComponentsAndUnaryStrengthening) {
  OctagonMatrix actual(6);
  actual.set(0, 2, 8);
  actual.set(2, 0, 4);
  actual.set(4, 6, 12);
  actual.set(6, 4, 6);
  actual.strongClosureInPlace();
  ASSERT_EQ(actual.connectedComponents().size(), 4U);
  OctagonMatrix expected = actual;
  EXPECT_EQ(addAndCompare(actual, expected, 2, 4, 3), Update::Incremental);
  EXPECT_EQ(addAndCompare(actual, expected, 1, 0, 19), Update::Incremental);
  EXPECT_EQ(addAndCompare(actual, expected, 8, 9, -5), Update::Incremental);
  EXPECT_EQ(addAndCompare(actual, expected, 11, 10, 17), Update::Incremental);
  EXPECT_EQ(addAndCompare(actual, expected, 8, 0, 2), Update::Incremental);
  expectTightClosed(actual);
}

TEST(PlasmaOctagonIncremental, IntegerInconsistencyAndExistingBottom) {
  OctagonMatrix actual(1);
  actual.set(0, 1, -1); // x >= 1 after integer tightening.
  actual.strongClosureInPlace();
  OctagonMatrix expected = actual;
  EXPECT_EQ(addAndCompare(actual, expected, 1, 0, 1), Update::Bottom);
  EXPECT_TRUE(actual.hasNegativeSelfLoop());
  // Adding any constraint to bottom cannot make it consistent again.
  EXPECT_EQ(actual.tightenAndClose(0, 1, 100), Update::Bottom);
  EXPECT_TRUE(actual.hasNegativeSelfLoop());
}

TEST(PlasmaOctagonIncremental, CoherentEdgeCanIntroduceNegativeCycle) {
  OctagonMatrix actual(2);
  actual.set(0, 1, 0); // x >= 0.
  actual.set(3, 2, 0); // y <= 0.
  actual.strongClosureInPlace();
  OctagonMatrix expected = actual;
  // x - y <= -1 contradicts the existing independent unary bounds.
  EXPECT_EQ(addAndCompare(actual, expected, 2, 0, -1), Update::Bottom);
}

TEST(PlasmaOctagonIncremental, SpareStrideAbsentDiagonalsAndNoOp) {
  OctagonMatrix actual(1);
  actual.strongClosureInPlace();
  actual.appendVarInPlace();
  actual.appendVarInPlace();
  ASSERT_GT(actual.stride(), actual.dim());
  OctagonMatrix expected = actual;
  EXPECT_EQ(addAndCompare(actual, expected, 0, 2, -3), Update::Incremental);
  EXPECT_EQ(addAndCompare(actual, expected, 2, 4, 5), Update::Incremental);
  EXPECT_EQ(addAndCompare(actual, expected, 0, 2, -2), Update::Unchanged);
  EXPECT_EQ(addAndCompare(actual, expected, 0, 0, 0), Update::Unchanged);
  expectTightClosed(actual);
  EXPECT_EQ(actual.tightenAndClose(99, 1, 0), Update::Unchanged);
  expectSameClosure(actual, expected);
  OctagonMatrix empty;
  EXPECT_EQ(empty.tightenAndClose(0, 0, -1), Update::Unchanged);
}

TEST(PlasmaOctagonIncremental, Int64BoundariesPreserveFullClosurePolicy) {
  constexpr int64_t minimum = std::numeric_limits<int64_t>::min();
  constexpr int64_t maximum = std::numeric_limits<int64_t>::max();
  constexpr std::array<int64_t, 11> bounds{
      minimum, minimum + 1, minimum / 2, -7,          -1,     0,
      1,       7,           maximum / 2, maximum - 1, maximum};
  std::mt19937_64 random(0x0f10c7aULL);
  unsigned fallbacks = 0;
  for (unsigned trial = 0; trial < 500; ++trial) {
    SCOPED_TRACE(trial);
    OctagonMatrix actual(1 + random() % 5);
    actual.strongClosureInPlace();
    OctagonMatrix expected = actual;
    for (unsigned step = 0; step < 25; ++step) {
      SCOPED_TRACE(step);
      const auto result = addAndCompare(
          actual, expected, random() % actual.dim(), random() % actual.dim(),
          bounds[random() % bounds.size()]);
      fallbacks += result == Update::FullClosure;
      if (actual.hasNegativeSelfLoop())
        break;
    }
  }
  EXPECT_GT(fallbacks, 500U);
}

TEST(PlasmaOctagonIncremental, HeadroomBoundaryUsesCertifiedFastPath) {
  constexpr int64_t maximum = std::numeric_limits<int64_t>::max();
  OctagonMatrix actual(3);
  const int64_t safe = maximum / 12;
  actual.set(0, 2, safe);
  actual.set(2, 4, -safe);
  actual.strongClosureInPlace();
  OctagonMatrix expected = actual;
  EXPECT_EQ(addAndCompare(actual, expected, 0, 4, -1), Update::Incremental);
  expectTightClosed(actual);
  EXPECT_EQ(addAndCompare(actual, expected, 4, 5, safe + 1),
            Update::FullClosure);
}

TEST(PlasmaOctagonIncremental,
     OverflowFallbackUsesWideArithmeticForCancellationAndNegativeCycles) {
  constexpr int64_t maximum = std::numeric_limits<int64_t>::max();
  constexpr int64_t minimum = std::numeric_limits<int64_t>::min();
  OctagonMatrix actual(4);
  actual.strongClosureInPlace();
  OctagonMatrix expected = actual;
  EXPECT_EQ(addAndCompare(actual, expected, 0, 2, maximum),
            Update::FullClosure);
  EXPECT_EQ(addAndCompare(actual, expected, 2, 4, 1), Update::FullClosure);
  EXPECT_EQ(addAndCompare(actual, expected, 4, 6, -maximum),
            Update::FullClosure);
  // Wide __int128 temporary closure captures MAX + 1 - MAX = 1 in a single pass.
  EXPECT_EQ(actual.get(0, 6), 1);
  EXPECT_EQ(actual.get(7, 1), 1);
  // Closing a negative cycle hidden behind positive overflow detects bottom.
  EXPECT_EQ(addAndCompare(actual, expected, 6, 0, -2), Update::FullClosure);
  EXPECT_TRUE(actual.hasNegativeSelfLoop());

  // Negative overflow cancellation: MIN + (-1) + MAX = -2.
  OctagonMatrix negCancel(4);
  negCancel.set(0, 2, minimum);
  negCancel.set(2, 4, -1);
  negCancel.set(4, 6, maximum);
  negCancel.strongClosureInPlace();
  EXPECT_FALSE(negCancel.hasNegativeSelfLoop());
  EXPECT_EQ(negCancel.get(0, 6), -2);

  // Single-variable negative overflow contradiction: MIN + (-1) < 0.
  OctagonMatrix unaryNegOverflow(1);
  unaryNegOverflow.set(0, 1, minimum);
  unaryNegOverflow.set(1, 0, -1);
  unaryNegOverflow.strongClosureInPlace();
  EXPECT_TRUE(unaryNegOverflow.hasNegativeSelfLoop());
}

TEST(PlasmaOctagonIncremental, SparseStorageScalesSubQuadratically) {
  constexpr std::size_t nVars = 256;
  OctagonMatrix matrix(nVars);
  for (std::size_t v = 0; v < nVars; ++v) {
    matrix.set(2 * v, 2 * v + 1, 0);
    matrix.set(2 * v + 1, 2 * v, 200);
  }
  for (std::size_t v = 0; v < 64; v += 2) {
    matrix.set(2 * v, 2 * (v + 1), 5);
    matrix.set(2 * (v + 1), 2 * v, 5);
  }
  matrix.strongClosureInPlace();
  EXPECT_FALSE(matrix.hasNegativeSelfLoop());
  EXPECT_EQ(matrix.get(2 * 200 + 1, 2 * 250), 200);
  const std::size_t denseBytes =
      (2 * nVars) * (2 * nVars) * (sizeof(int64_t) + 1);
  EXPECT_LT(matrix.estimatedMemoryBytes() * 10, denseBytes);
  EXPECT_EQ(matrix.tightenAndClose(0, 2, 3), Update::Incremental);
  EXPECT_EQ(matrix.get(0, 2), 3);
}

llvm::Instruction *findInstruction(llvm::Function *function,
                                   llvm::StringRef name) {
  for (auto &block : *function)
    for (auto &instruction : block)
      if (instruction.getName() == name)
        return &instruction;
  return nullptr;
}

void expectArgumentBounds(const lotus::plasma::OctagonState &state,
                          llvm::Function *function,
                          const OctagonMatrix &reference) {
  ASSERT_FALSE(state.hasNegativeSelfLoop());
  // The stored matrix itself carries closure; querying it needs no lazy cache.
  EXPECT_EQ(&state.matrix(), &state.closedMatrix());
  expectTightClosed(state.matrix());
  for (std::size_t i = 0; i < reference.dim(); ++i) {
    const auto first = state.varToIndex().find(function->getArg(i / 2));
    ASSERT_NE(first, state.varToIndex().end());
    for (std::size_t j = 0; j < reference.dim(); ++j) {
      const auto second = state.varToIndex().find(function->getArg(j / 2));
      ASSERT_NE(second, state.varToIndex().end());
      EXPECT_EQ(state.matrix().get(2 * first->second + (i & 1),
                                   2 * second->second + (j & 1)),
                reference.get(i, j));
    }
  }
}

TEST(PlasmaOctagonIncremental, DomainRefinementPreservesClosedRelations) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module = lotus::unittest::parseModuleChecked(
      context, "define void @f(i32 %x, i32 %y, i32 %z) { ret void }",
      "OctagonIncrementalIntervals");
  auto *function = module->getFunction("f");
  OctagonMatrix reference(3);
  for (std::size_t variable = 0; variable < 3; ++variable) {
    reference.set(2 * variable, 2 * variable + 1, 40);
    reference.set(2 * variable + 1, 2 * variable, 40);
  }
  reference.set(2, 0, 5); // x - y <= 5.
  reference.set(4, 2, 7); // y - z <= 7.
  reference.strongClosureInPlace();
  OctagonState state({{function->getArg(0), 0},
                      {function->getArg(1), 1},
                      {function->getArg(2), 2}},
                     reference, false, true);
  OctagonDomain domain;
  for (int64_t upper = 10; upper >= 0; --upper) {
    domain.refineInterval(state, function->getArg(2),
                          Interval{std::nullopt, upper, false});
    reference.setMin(5, 4, 2 * upper);
    reference.strongClosureInPlace();
    expectArgumentBounds(state, function, reference);
  }
  EXPECT_EQ(domain.queryInterval(state, function->getArg(0)).hi, 12);
  domain.refineInterval(state, function->getArg(0), {13, std::nullopt, false});
  EXPECT_TRUE(domain.isBottom(state));
}

TEST(PlasmaOctagonIncremental, DomainAssumptionsMatchFullClosure) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module =
      lotus::unittest::parseModuleChecked(context, R"IR(
    define void @f(i32 %x, i32 %y, i32 %z) {
      %ceiling = icmp sle i32 %z, 5
      %floor = icmp sge i32 %x, -5
      %less = icmp slt i32 %x, %y
      %ordered = icmp sle i32 %y, %z
      %equal = icmp eq i32 %y, %z
      %impossible = icmp sge i32 %x, %z
      ret void
    })IR",
                                          "OctagonIncrementalAssumptions");
  auto *function = module->getFunction("f");
  OctagonMatrix reference(3);
  for (std::size_t variable = 0; variable < 3; ++variable) {
    reference.set(2 * variable, 2 * variable + 1, 60);
    reference.set(2 * variable + 1, 2 * variable, 60);
  }
  reference.strongClosureInPlace();
  OctagonState state({{function->getArg(0), 0},
                      {function->getArg(1), 1},
                      {function->getArg(2), 2}},
                     reference, false, true);
  OctagonDomain domain;
  auto assume = [&](const char *name, std::size_t row, std::size_t col,
                    int64_t bound, bool equality = false) {
    state =
        domain.assumeCondition(state, findInstruction(function, name), true);
    reference.setMin(row, col, bound);
    if (equality)
      reference.setMin(col, row, -bound);
    reference.strongClosureInPlace();
    expectArgumentBounds(state, function, reference);
  };
  assume("ceiling", 5, 4, 10);
  assume("floor", 0, 1, 10);
  assume("less", 2, 0, -1);
  assume("ordered", 4, 2, 0);
  assume("equal", 4, 2, 0, true);
  EXPECT_EQ(domain.queryInterval(state, function->getArg(0)),
            (Interval{-5, 4, false}));
  EXPECT_TRUE(domain.isBottom(domain.assumeCondition(
      state, findInstruction(function, "impossible"), true)));
}

TEST(PlasmaOctagonIncremental, DomainAssignmentsThenAssumptionKeepClosure) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module =
      lotus::unittest::parseModuleChecked(context, R"IR(
    define void @f(i32 %x) {
      %copy = add nsw i32 %x, 0
      %zero = mul i32 %x, 0
      %next = add nsw i32 %copy, 2
      %guard = icmp slt i32 %next, 7
      ret void
    })IR",
                                          "OctagonIncrementalAssignments");
  auto *function = module->getFunction("f");
  OctagonDomain domain;
  auto state = domain.top();
  domain.refineInterval(state, function->getArg(0), {0, 10, false});
  state = domain.applyBlockTransfer(&function->getEntryBlock(), state);
  state =
      domain.assumeCondition(state, findInstruction(function, "guard"), true);
  ASSERT_FALSE(domain.isBottom(state));
  EXPECT_EQ(&state.matrix(), &state.closedMatrix());
  expectTightClosed(state.matrix());
  EXPECT_EQ(domain.queryInterval(state, function->getArg(0)),
            (Interval{0, 4, false}));
  EXPECT_EQ(domain.queryInterval(state, findInstruction(function, "copy")),
            (Interval{0, 4, false}));
  EXPECT_EQ(domain.queryInterval(state, findInstruction(function, "zero")),
            Interval::point(0));
  EXPECT_EQ(domain.queryInterval(state, findInstruction(function, "next")),
            (Interval{2, 6, false}));
}

TEST(PlasmaOctagonIncremental, PointerAssumptionsRetainOffsetClosure) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module =
      lotus::unittest::parseModuleChecked(context, R"IR(
    define void @f(i8* %p, i8* %q) {
      %equal = icmp eq i8* %p, %q
      %less = icmp ult i8* %p, %q
      ret void
    })IR",
                                          "OctagonIncrementalPointerOffsets");
  auto *function = module->getFunction("f");
  auto *p = function->getArg(0), *q = function->getArg(1);
  OctagonMatrix offsets(2);
  offsets.set(0, 1, 0);
  offsets.set(1, 0, 20);
  offsets.set(2, 3, -10);
  offsets.set(3, 2, 30);
  offsets.strongClosureInPlace();
  OctagonState state({}, {}, {{p, 0}, {q, 1}}, {}, offsets, false, true);
  state.setPointer(p, PointerAbstractValue::singleton(123, {0, 10, false},
                                                      Interval::point(32)));
  state.setPointer(q, PointerAbstractValue::singleton(123, {5, 15, false},
                                                      Interval::point(32)));
  OctagonDomain domain;
  auto equal =
      domain.assumeCondition(state, findInstruction(function, "equal"), true);
  ASSERT_FALSE(domain.isBottom(equal));
  EXPECT_EQ(&equal.matrix(), &equal.closedMatrix());
  expectTightClosed(equal.matrix());
  EXPECT_EQ(domain.queryPointer(equal, p).offset, (Interval{5, 10, false}));
  EXPECT_EQ(domain.queryPointer(equal, q).offset, (Interval{5, 10, false}));
  auto pIndex = equal.ptrOffsetToIndex().at(p);
  auto qIndex = equal.ptrOffsetToIndex().at(q);
  EXPECT_EQ(equal.matrix().get(2 * pIndex, 2 * qIndex), 0);
  EXPECT_EQ(equal.matrix().get(2 * qIndex, 2 * pIndex), 0);
  EXPECT_TRUE(domain.isBottom(
      domain.assumeCondition(equal, findInstruction(function, "less"), true)));
  auto less =
      domain.assumeCondition(state, findInstruction(function, "less"), true);
  ASSERT_FALSE(domain.isBottom(less));
  pIndex = less.ptrOffsetToIndex().at(p);
  qIndex = less.ptrOffsetToIndex().at(q);
  EXPECT_EQ(less.matrix().get(2 * qIndex, 2 * pIndex), -1);
  expectTightClosed(less.matrix());
}

TEST(PlasmaOctagonIncremental, ReturnPreservesPrivateCellsAndTypedSummaries) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module =
      lotus::unittest::parseModuleChecked(context, R"IR(
    target datalayout = "e-p:64:64-i64:64"
    define void @callee() { ret void }
    define void @caller() {
      %private = alloca [64 x i8]
      %private_pointers = alloca [4 x i8*]
      call void @callee()
      ret void
    })IR",
                                          "OctagonPrivateMemoryConjunctions");
  auto *caller = module->getFunction("caller");
  auto *callee = module->getFunction("callee");
  HeapRegionOracle oracle(*module);
  OctagonDomain domain(nullptr, nullptr, &oracle);
  auto numericRegion = oracle.getCanonicalAllocationRegionId(
      *caller, *findInstruction(caller, "private"));
  auto pointerRegion = oracle.getCanonicalAllocationRegionId(
      *caller, *findInstruction(caller, "private_pointers"));
  ASSERT_TRUE(numericRegion.has_value());
  ASSERT_TRUE(pointerRegion.has_value());
  ASSERT_TRUE(oracle.isStrictlyLocalTo(*numericRegion, *caller));
  ASSERT_TRUE(oracle.isStrictlyLocalTo(*pointerRegion, *caller));
  const RegionKey byteCell{*numericRegion, 0, 1, false};
  const RegionKey wordCell{*numericRegion, 8, 4, false};
  const RegionKey pointerCell{*pointerRegion, 0, 8, false};
  auto state = domain.top();
  state.regionMemory().strongUpdate(byteCell, Interval::point(3));
  state.regionMemory().strongUpdate(wordCell, Interval::point(12));
  state.regionMemory().setSmashedConstraint(*numericRegion, {0, 8, false}, 1);
  state.regionMemory().setSmashedConstraint(*numericRegion, {0, 20, false}, 4);
  state.pointerRegionMemory().strongUpdate(pointerCell,
                                           PointerAbstractValue::nullPtr());
  state.pointerRegionMemory().setSmashedConstraint(
      *pointerRegion, PointerAbstractValue::nullPtr(), 4);
  state.pointerRegionMemory().setSmashedConstraint(
      *pointerRegion, PointerAbstractValue::nullPtr(), 8);
  state.zeroInitRegions().insert(*pointerRegion);
  Transition transition;
  transition.source = &caller->getEntryBlock();
  transition.call = llvm::cast<llvm::CallBase>(
      caller->getEntryBlock().getTerminator()->getPrevNode());
  transition.callee = callee;
  transition.kind = TransitionKind::ReturnSummary;
  auto result = domain.postReturn(transition, state, domain.top());
  ASSERT_FALSE(domain.isBottom(result));
  EXPECT_EQ(result.regionMemory().entries(), state.regionMemory().entries());
  EXPECT_EQ(result.regionMemory().smashedEntries().size(), 2U);
  EXPECT_EQ(result.regionMemory().lookupSmashed(*numericRegion, 1),
            (Interval{0, 8, false}));
  EXPECT_EQ(result.regionMemory().lookupSmashed(*numericRegion, 4),
            (Interval{0, 20, false}));
  EXPECT_EQ(result.pointerRegionMemory().entries().size(), 1U);
  EXPECT_TRUE(
      result.pointerRegionMemory().lookup(pointerCell).isDefinitelyNull());
  EXPECT_EQ(result.pointerRegionMemory().smashedEntries().size(), 2U);
  EXPECT_TRUE(result.pointerRegionMemory()
                  .lookupSmashed(*pointerRegion, 4)
                  .isDefinitelyNull());
  EXPECT_TRUE(result.pointerRegionMemory()
                  .lookupSmashed(*pointerRegion, 8)
                  .isDefinitelyNull());
  EXPECT_TRUE(result.zeroInitRegions().count(*pointerRegion));

  // Stale private facts in a summary must also disappear when the caller
  // had no fact to restore. Include a DBM-only cell as well as both value
  // kinds, typed summaries, and the zero-initialization shortcut.
  OctagonMatrix staleMatrix(1);
  staleMatrix.set(0, 1, -84);
  staleMatrix.set(1, 0, 84);
  OctagonState stale({}, {{wordCell, 0}}, staleMatrix);
  stale.regionMemory() = state.regionMemory();
  stale.pointerRegionMemory() = state.pointerRegionMemory();
  stale.zeroInitRegions() = state.zeroInitRegions();
  auto unknownCaller = domain.postReturn(transition, domain.top(), stale);
  ASSERT_FALSE(domain.isBottom(unknownCaller));
  EXPECT_TRUE(unknownCaller.regionMemory().empty());
  EXPECT_TRUE(unknownCaller.pointerRegionMemory().empty());
  EXPECT_TRUE(unknownCaller.zeroInitRegions().empty());
  EXPECT_TRUE(unknownCaller.regionToIndex().empty());
}

TEST(PlasmaOctagonIncremental, LargeUnaryBoundsKeepRepresentableSides) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module = lotus::unittest::parseModuleChecked(
      context, "define void @f(i64 %x, i64 %y) { ret void }",
      "OctagonLargeUnaryBounds");
  auto *function = module->getFunction("f");
  auto *x = function->getArg(0), *y = function->getArg(1);
  constexpr int64_t minimum = std::numeric_limits<int64_t>::min();
  constexpr int64_t maximum = std::numeric_limits<int64_t>::max();
  constexpr int64_t halfRange = int64_t{1} << 62;
  const std::array<std::pair<int64_t, Interval>, 7> cases{{
      {minimum, {std::nullopt, -halfRange, false}},
      {-halfRange, {std::nullopt, -halfRange, false}},
      {-halfRange + 1, Interval::point(-halfRange + 1)},
      {0, Interval::point(0)},
      {halfRange - 1, Interval::point(halfRange - 1)},
      {halfRange, {halfRange, std::nullopt, false}},
      {maximum, {halfRange, std::nullopt, false}},
  }};
  OctagonDomain domain;
  for (const auto &test : cases) {
    SCOPED_TRACE(test.first);
    auto assigned = domain.top();
    LinearExpression constant;
    constant.constant = test.first;
    domain.assignLinear(assigned, x, constant);
    EXPECT_EQ(domain.queryInterval(assigned, x), test.second);
    auto refined = domain.top();
    domain.refineInterval(refined, x, Interval::point(test.first));
    EXPECT_EQ(domain.queryInterval(refined, x), test.second);
    EXPECT_FALSE(domain.isBottom(assigned));
    EXPECT_FALSE(domain.isBottom(refined));
  }
  // Non-singleton interval assignment uses the same outward encoding.
  for (int sign : {-1, 1}) {
    auto state = domain.top();
    domain.refineInterval(state, x, {2, 3, false});
    LinearExpression scaled;
    scaled.terms[x] = Integer(sign) * Integer(int64_t{1} << 61);
    domain.assignLinear(state, y, scaled);
    EXPECT_EQ(domain.queryInterval(state, y),
              sign > 0 ? (Interval{halfRange, std::nullopt, false})
                       : (Interval{std::nullopt, -halfRange, false}));
  }
}

TEST(PlasmaOctagonIncremental, NegatedWideConstantsKeepRepresentableRelations) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module = lotus::unittest::parseModuleChecked(
      context, "define void @f(i64 %x, i64 %y) { ret void }",
      "OctagonWideConstraintConstant");
  auto *function = module->getFunction("f");
  auto *x = function->getArg(0), *y = function->getArg(1);
  OctagonDomain domain;
  for (int64_t extra : {0, 17}) {
    auto state = domain.top();
    LinearConstraint constraint;
    constraint.expression.terms[x] = 1;
    constraint.expression.terms[y] = -1;
    constraint.expression.constant = Integer::powerOfTwo(63) + Integer(extra);
    domain.addConstraints(state, {constraint});
    ASSERT_FALSE(domain.isBottom(state));
    const auto xi = state.varToIndex().find(x), yi = state.varToIndex().find(y);
    ASSERT_NE(xi, state.varToIndex().end());
    ASSERT_NE(yi, state.varToIndex().end());
    EXPECT_EQ(state.closedMatrix().get(2 * yi->second, 2 * xi->second),
              std::numeric_limits<int64_t>::min());
  }
  // Positive overflow must become infinity, never an unsound finite cap.
  auto unconstrained = domain.top();
  LinearConstraint loose;
  loose.expression.terms[x] = 1;
  loose.expression.terms[y] = -1;
  loose.expression.constant = -Integer::powerOfTwo(63);
  domain.addConstraints(unconstrained, {loose});
  EXPECT_TRUE(domain.queryInterval(unconstrained, x).isTop());
  EXPECT_TRUE(domain.queryInterval(unconstrained, y).isTop());
  EXPECT_TRUE(unconstrained.varToIndex().empty());
}

TEST(PlasmaOctagonIncremental, MemoryProjectionRefinesRelationalCellsAndScalars) {
  using namespace lotus::plasma;
  llvm::LLVMContext context;
  auto module = lotus::unittest::parseModuleChecked(
      context, "define void @f(i32 %x) { ret void }",
      "OctagonRelationalMemoryProjection");
  auto *x = module->getFunction("f")->getArg(0);
  const RegionKey cell{71, 0, 4, false};
  const RegionKey overlapping{71, 0, 8, false};
  OctagonMatrix matrix(2);
  matrix.set(0, 1, 0);
  matrix.set(1, 0, 20);
  matrix.set(0, 2, 0);
  matrix.set(2, 0, 0);
  matrix.strongClosureInPlace();
  OctagonState state({{x, 0}}, {{cell, 1}}, matrix, false, true);
  OctagonDomain domain;
  EXPECT_TRUE(state.regionMemory().empty());
  EXPECT_EQ(domain.trackedRegionMemory(state), std::vector<RegionKey>{cell});
  EXPECT_EQ(domain.queryRegionMemory(state, cell), (Interval{0, 10, false}));
  state.regionMemory().strongUpdate(overlapping, {0, 100, false});
  domain.refineRegionMemory(state, cell, {3, 7, false});
  ASSERT_FALSE(domain.isBottom(state));
  EXPECT_EQ(domain.queryInterval(state, x), (Interval{3, 7, false}));
  EXPECT_EQ(domain.queryRegionMemory(state, cell), (Interval{3, 7, false}));
  EXPECT_EQ(state.regionMemory().lookup(overlapping),
            (Interval{0, 100, false}));
  EXPECT_EQ(domain.trackedRegionMemory(state).size(), 2U);
  const auto before = state;
  domain.refineRegionMemory(state, cell, {3, 7, false});
  EXPECT_EQ(state, before);
  domain.refineRegionMemory(state, cell, Interval::top());
  EXPECT_EQ(state, before);
  domain.refineRegionMemory(state, cell, {11, 12, false});
  EXPECT_TRUE(domain.isBottom(state));
}

TEST(PlasmaOctagonIncremental, FusedJoinMatchesReferenceMaxStrongClosure) {
  std::mt19937_64 rng(0x51fa4017ULL);
  for (unsigned trial = 0; trial < 150; ++trial) {
    const std::size_t n1 = 2 + (rng() % 7);
    const std::size_t n2 = 2 + (rng() % 7);
    auto makeConsistent = [&](std::size_t nVars) {
      std::vector<int64_t> witness(nVars);
      for (auto &w : witness)
        w = static_cast<int64_t>(rng() % 41) - 20;
      auto term = [&](std::size_t node) {
        return (node & 1) ? -witness[node / 2] : witness[node / 2];
      };
      OctagonMatrix m(nVars);
      m.initializeEmptyClosed();
      const unsigned steps = 3 + (rng() % 18);
      for (unsigned s = 0; s < steps; ++s) {
        const std::size_t i = rng() % m.dim();
        const std::size_t j = (s % 3 == 0) ? (i ^ 1) : (rng() % m.dim());
        const int64_t c = term(j) - term(i) + static_cast<int64_t>(rng() % 9);
        const auto up = m.tightenAndClose(i, j, c);
        EXPECT_NE(up, Update::Bottom);
      }
      EXPECT_FALSE(m.hasNegativeSelfLoop());
      return m;
    };

    OctagonMatrix c1 = makeConsistent(n1);
    OctagonMatrix c2 = makeConsistent(n2);
    const std::size_t sharedCount = 1 + (rng() % std::min(n1, n2));
    std::vector<std::pair<std::size_t, std::size_t>> sharedPairs;
    for (std::size_t u = 0; u < sharedCount; ++u)
      sharedPairs.emplace_back((u * 3 + trial) % n1, (u * 5 + 1) % n2);
    // Deduplicate indices so each matrix variable maps at most once.
    std::vector<bool> used1(n1, false), used2(n2, false);
    std::vector<std::pair<std::size_t, std::size_t>> uniqueShared;
    for (const auto &p : sharedPairs) {
      if (!used1[p.first] && !used2[p.second]) {
        used1[p.first] = true;
        used2[p.second] = true;
        uniqueShared.push_back(p);
      }
    }
    ASSERT_FALSE(uniqueShared.empty());

    std::vector<std::size_t> keptPositions;
    OctagonMatrix fast =
        OctagonMatrix::fusedJoin(c1, c2, uniqueShared, keptPositions);
    EXPECT_TRUE(fast.isSparseClosed());
    EXPECT_FALSE(fast.hasNegativeSelfLoop());

    // Reference: rearrange both onto keptPositions, materialize, max, close.
    const std::size_t k = keptPositions.size();
    std::vector<std::size_t> copy1(2 * k), copy2(2 * k);
    for (std::size_t a = 0; a < k; ++a) {
      const auto &sp = uniqueShared[keptPositions[a]];
      copy1[2 * a] = 2 * sp.first;
      copy1[2 * a + 1] = 2 * sp.first + 1;
      copy2[2 * a] = 2 * sp.second;
      copy2[2 * a + 1] = 2 * sp.second + 1;
    }
    OctagonMatrix r1 = c1.rearrange(copy1);
    OctagonMatrix r2 = c2.rearrange(copy2);
    OctagonMatrix ref = r1.max(r2);
    ref.strongClosureInPlace();
    expectSameClosure(fast, ref);
  }
}

TEST(PlasmaOctagonIncremental, MergeDisjointPreservesClosureAndNegLoopScanMatches) {
  std::mt19937_64 rng(0x51fad150ULL);
  for (unsigned trial = 0; trial < 100; ++trial) {
    const std::size_t na = 1 + (rng() % 5);
    const std::size_t nb = 1 + (rng() % 5);
    auto makeMat = [&](std::size_t nVars) {
      OctagonMatrix m(nVars);
      m.initializeEmptyClosed();
      std::vector<int64_t> w(nVars);
      for (auto &x : w)
        x = static_cast<int64_t>(rng() % 31) - 15;
      auto term = [&](std::size_t node) {
        return (node & 1) ? -w[node / 2] : w[node / 2];
      };
      for (unsigned s = 0; s < 10; ++s) {
        const std::size_t i = rng() % m.dim();
        const std::size_t j = rng() % m.dim();
        m.tightenAndClose(i, j, term(j) - term(i) + 3);
      }
      return m;
    };
    OctagonMatrix a = makeMat(na);
    OctagonMatrix b = makeMat(nb);
    std::vector<std::pair<std::size_t, std::size_t>> mapA, mapB;
    for (std::size_t i = 0; i < na; ++i)
      mapA.emplace_back(i, i);
    for (std::size_t j = 0; j < nb; ++j)
      mapB.emplace_back(j, na + j);

    OctagonMatrix fast =
        OctagonMatrix::mergeDisjoint(a, mapA, b, mapB, na + nb, true);
    OctagonMatrix ref =
        OctagonMatrix::mergeDisjoint(a, mapA, b, mapB, na + nb, false);
    ref.strongClosureInPlace();
    EXPECT_TRUE(fast.isSparseClosed());
    expectSameClosure(fast, ref);

    // Check maybeNegSelfLoop_ / hasNegativeSelfLoop() parity with explicit scan.
    EXPECT_FALSE(fast.hasNegativeSelfLoop());
    if (fast.dim() >= 2) {
      fast.set(0, 0, -2);
      EXPECT_TRUE(fast.hasNegativeSelfLoop());
      fast.relaxVarInPlace(0);
      EXPECT_FALSE(fast.hasNegativeSelfLoop());
    }
  }
}

} // namespace
