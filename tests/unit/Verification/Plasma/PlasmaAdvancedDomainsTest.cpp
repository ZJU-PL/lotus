//===-- PlasmaAdvancedDomainsTest.cpp ---------------------------------------===//
//
// Comprehensive unit tests for Plasma Wave 1 / Wave 2 advanced abstract domains:
//   1. VarPackMap & PackedOctagonDomain (200+ var scaling, relational ICmp,
//      ICMP_NE lowering, PHI loops, narrowDescending)
//   2. OctagonMatrix reverse-adjacency _preds, Johnson feasible potentials,
//      closeAfterEdge, and OctagonDomain::narrowDescending
//   3. GaugeDomain explicit counter lifecycle, section-guided widening
//      interpolation, symbolic GEP pointer gauge offsets, narrowDescending
//   4. Generic ReducedDomainProduct (OctagonSplitWrapped, SplitWrappedCongruence,
//      OctagonSplitWrappedKnownBits 3-way, GaugeSplitWrapped)
//   5. EqDomain stored disequalities, Herbrand congruence closure,
//      memory-versioned array select, and TermNumericDomain<SplitWrappedInterval>
//   6. SignDomain 8-element lattice, ReducedSignExplicitValueDomain, and
//      NonZeroDomain post-dereference non-null refinement
//   7. Granger Theorem 4.4 coupled linear congruence solver
//   8. General BackwardTransfer engine (binary ops, casts, select, backwardPost)
//   9. PropertyChecker end-to-end with all new domains & threshold narrowing
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/APInt.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/KnownBits.h"

#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"
#include "Verification/Plasma/Domain/Core/PartitioningDomain.h"
#include "Verification/Plasma/Domain/Core/ReducedProductDomain.h"
#include "Verification/Plasma/Domain/Core/VarPackingDomain.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/NumericDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/OctagonMatrix.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/Plasma/Domain/Symbolic/TermNumericDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"
#include "Verification/Plasma/Plasma.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "gtest/gtest.h"

#include <cstdint>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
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

static const Argument *findArgByName(const Function &F, llvm::StringRef name) {
  for (const auto &Arg : F.args())
    if (Arg.getName() == name)
      return &Arg;
  return nullptr;
}

static Interval mkIv(int64_t lo, int64_t hi) { return Interval{lo, hi, false}; }

static LinearConstraint
mkLinearEq(std::initializer_list<std::pair<const llvm::Value *, int64_t>> terms,
           int64_t constant) {
  LinearConstraint c;
  c.relation = LinearRelation::Equal;
  c.expression.constant = Integer(constant);
  for (const auto &kv : terms)
    c.expression.terms[kv.first] = Integer(kv.second);
  return c;
}

static LinearConstraint
mkLinearLe(std::initializer_list<std::pair<const llvm::Value *, int64_t>> terms,
           int64_t constant) {
  LinearConstraint c;
  c.relation = LinearRelation::LessEqual;
  c.expression.constant = Integer(constant);
  for (const auto &kv : terms)
    c.expression.terms[kv.first] = Integer(kv.second);
  return c;
}

// ===========================================================================
// 1. VarPackingAndPackedOctagonScaling
// ===========================================================================

TEST(PlasmaAdvancedDomains, VarPackingAndPackedOctagonScaling) {
  // --- Part A: VarPackMap O(1) copy, structural sharing, mergePacks, forget ---
  {
    VarPackMap<int, int, int> m;
    const auto id1 = m.createPack({1, 2}, 10);
    const auto id2 = m.createPack({3, 4}, 20);
    const auto id3 = m.createPack({5, 6}, 30);
    m.setUnary(100, 7);

    EXPECT_EQ(m.packCount(), 3u);
    EXPECT_EQ(m.packedVarCount(), 6u);
    EXPECT_EQ(m.unaryVarCount(), 1u);
    EXPECT_EQ(m.totalVarCount(), 7u);

    // O(1) copy shares persistent AVL roots identically.
    VarPackMap<int, int, int> copy = m;
    EXPECT_TRUE(m.sameStructure(copy));
    EXPECT_EQ(m, copy);

    // Mutating pack id1 does not copy untouched pack id2 or id3.
    copy.setPack(id1, 11);
    EXPECT_FALSE(m.sameStructure(copy));
    EXPECT_NE(m, copy);
    EXPECT_EQ(m.getPack(id2).get(), copy.getPack(id2).get());
    EXPECT_EQ(m.getPack(id3).get(), copy.getPack(id3).get());
    ASSERT_NE(m.getPack(id1), nullptr);
    ASSERT_NE(copy.getPack(id1), nullptr);
    EXPECT_EQ(*m.getPack(id1), 10);
    EXPECT_EQ(*copy.getPack(id1), 11);

    // Dynamic mergePacks combines id1 and id2.
    const auto mergedId =
        copy.mergePacks(id1, id2, [](int a, int b) { return a + b; });
    EXPECT_EQ(copy.packCount(), 2u);
    EXPECT_EQ(copy.findPackId(1), mergedId);
    EXPECT_EQ(copy.findPackId(2), mergedId);
    EXPECT_EQ(copy.findPackId(3), mergedId);
    EXPECT_EQ(copy.findPackId(4), mergedId);
    ASSERT_NE(copy.getPack(mergedId), nullptr);
    EXPECT_EQ(*copy.getPack(mergedId), 31);

    // forgetVar removes variable from pack, and deletes pack when empty.
    EXPECT_TRUE(copy.forgetVar(5, [](int domVal, int) { return domVal - 5; }));
    EXPECT_FALSE(copy.containsPackedVar(5));
    EXPECT_TRUE(copy.containsPackedVar(6));
    EXPECT_EQ(copy.packCount(), 2u);
    ASSERT_NE(copy.findPack(6), nullptr);
    EXPECT_EQ(*copy.findPack(6), 25);

    EXPECT_TRUE(copy.forgetVar(6, [](int domVal, int) { return domVal; }));
    EXPECT_FALSE(copy.containsPackedVar(6));
    EXPECT_EQ(copy.packCount(), 1u);

    // forgetVar also removes unary variables.
    EXPECT_TRUE(copy.forgetVar(100, [](int domVal, int) { return domVal; }));
    EXPECT_FALSE(copy.containsUnary(100));
    EXPECT_EQ(copy.unaryVarCount(), 0u);
  }

  // --- Part B: PackedOctagonDomain 240-variable scaling (60 disjoint packs) ---
  {
    constexpr unsigned kNumChains = 60;
    std::ostringstream ir;
    ir << "define i32 @packed_scale(";
    for (unsigned k = 0; k < kNumChains; ++k) {
      if (k > 0)
        ir << ", ";
      ir << "i32 %x" << k;
    }
    ir << ") {\nentry:\n";
    for (unsigned k = 0; k < kNumChains; ++k) {
      ir << "  %y" << k << " = add nsw i32 %x" << k << ", 1\n";
      ir << "  %z" << k << " = add nsw i32 %y" << k << ", 2\n";
      ir << "  %w" << k << " = add nsw i32 %z" << k << ", 3\n";
    }
    ir << "  ret i32 %w0\n}\n";

    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir.str(), "PackedScale60");
    Function *F = getFunctionChecked(*M, "packed_scale");

    PackedOctagonDomain dom;
    auto out = dom.applyBlockTransfer(&F->getEntryBlock(), dom.top());
    ASSERT_FALSE(dom.isBottom(out));

    // 60 independent 4-variable chains (240 total vars, far above 128 cliff).
    EXPECT_EQ(out.packCount(), kNumChains);
    EXPECT_GE(PackedOctagonDomain::trackedVariables(out).size(), 200u);

    for (unsigned k = 0; k < kNumChains; ++k) {
      const Value *xk = findArgByName(*F, "x" + std::to_string(k));
      const Value *yk = findInstByName(*F, "y" + std::to_string(k));
      const Value *zk = findInstByName(*F, "z" + std::to_string(k));
      const Value *wk = findInstByName(*F, "w" + std::to_string(k));
      ASSERT_NE(xk, nullptr);
      ASSERT_NE(yk, nullptr);
      ASSERT_NE(zk, nullptr);
      ASSERT_NE(wk, nullptr);

      // y_k - x_k == 1
      EXPECT_EQ(PackedOctagonDomain::queryDiffBound(out, yk, xk), 1)
          << "chain " << k;
      EXPECT_EQ(PackedOctagonDomain::queryDiffBound(out, xk, yk), -1)
          << "chain " << k;
      // z_k - x_k == 3, w_k - x_k == 6
      EXPECT_EQ(PackedOctagonDomain::queryDiffBound(out, zk, xk), 3)
          << "chain " << k;
      EXPECT_EQ(PackedOctagonDomain::queryDiffBound(out, wk, xk), 6)
          << "chain " << k;
    }
  }

  // --- Part C: Relational ICmp, ICMP_NE lowering, PHI loop, narrowDescending --
  {
    const char *ir = R"IR(
      define i32 @packed_rel_and_loop(i32 %a, i32 %b) {
      entry:
        %le = icmp sle i32 %a, %b
        %ne = icmp ne i32 %a, %b
        %eq = icmp eq i32 %a, %b
        br label %header

      header:
        %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
        %j = phi i32 [ 0, %entry ], [ %j.next, %body ]
        %cond = icmp slt i32 %i, 10
        br i1 %cond, label %body, label %exit

      body:
        %i.next = add nsw i32 %i, 1
        %j.next = add nsw i32 %j, 1
        br label %header

      exit:
        ret i32 %j
      }
    )IR";

    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "PackedRelLoop");
    Function *F = getFunctionChecked(*M, "packed_rel_and_loop");
    const Value *a = findArgByName(*F, "a");
    const Value *b = findArgByName(*F, "b");
    const Value *le = findInstByName(*F, "le");
    const Value *ne = findInstByName(*F, "ne");
    const Value *eq = findInstByName(*F, "eq");
    const Value *iVal = findInstByName(*F, "i");
    const Value *jVal = findInstByName(*F, "j");
    BasicBlock *exitBB = findBlockByName(*F, "exit");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(le, nullptr);
    ASSERT_NE(ne, nullptr);
    ASSERT_NE(eq, nullptr);
    ASSERT_NE(iVal, nullptr);
    ASSERT_NE(jVal, nullptr);
    ASSERT_NE(exitBB, nullptr);

    PackedOctagonDomain dom;

    // Relational ICmp + ICMP_NE lowering: a <= b && a != b => a - b <= -1.
    auto s = dom.assumeCondition(dom.top(), le, true);
    EXPECT_EQ(PackedOctagonDomain::queryDiffBound(s, a, b), 0);
    s = dom.assumeCondition(s, ne, true);
    ASSERT_FALSE(dom.isBottom(s));
    EXPECT_EQ(PackedOctagonDomain::queryDiffBound(s, a, b), -1);
    EXPECT_TRUE(dom.isBottom(dom.assumeCondition(s, eq, true)));

    // PHI loop analysis preserves i == j and narrows i, j to 10 at exit.
    PlasmaOptions opts;
    opts.loopWidenDelay = 1;
    opts.enableNarrowing = true;
    opts.narrowingIterations = 2;
    opts.useLoopThresholds = true;
    auto exitState = analyzeTo(*F, *exitBB, dom.top(), dom, opts);
    ASSERT_FALSE(dom.isBottom(exitState));
    EXPECT_EQ(PackedOctagonDomain::queryInterval(exitState, iVal),
              Interval::point(10));
    EXPECT_EQ(PackedOctagonDomain::queryInterval(exitState, jVal),
              Interval::point(10));
    EXPECT_EQ(PackedOctagonDomain::queryDiffBound(exitState, iVal, jVal), 0);
    EXPECT_EQ(PackedOctagonDomain::queryDiffBound(exitState, jVal, iVal), 0);

    // narrowDescending: tightens +inf while leaving finite bounds untouched.
    auto prev = dom.top();
    PackedOctagonDomain::refineInterval(prev, a,
                                        Interval{int64_t{0}, std::nullopt, false});
    PackedOctagonDomain::refineInterval(prev, b, mkIv(0, 100));

    auto next = dom.top();
    PackedOctagonDomain::refineInterval(next, a, mkIv(0, 10));
    PackedOctagonDomain::refineInterval(next, b, mkIv(0, 40));

    auto narrowed = dom.narrowDescending(prev, next);
    ASSERT_FALSE(dom.isBottom(narrowed));
    EXPECT_EQ(PackedOctagonDomain::queryInterval(narrowed, a), mkIv(0, 10));
    EXPECT_EQ(PackedOctagonDomain::queryInterval(narrowed, b), mkIv(0, 100));
  }
}

// ===========================================================================
// 2. OctagonMatrixPredsPotentialsAndNarrowDescending
// ===========================================================================

TEST(PlasmaAdvancedDomains, OctagonMatrixPredsPotentialsAndNarrowDescending) {
  // --- Part A: relaxVarInPlace using reverse adjacency _preds ---
  {
    OctagonMatrix m(3);
    // v0 - v1 <= 2  =>  term(0) - term(2) <= 2 and term(3) - term(1) <= 2
    m.setMin(2, 0, 2);
    m.setMin(1, 3, 2);
    // v1 - v2 <= 3  =>  term(2) - term(4) <= 3 and term(5) - term(3) <= 3
    m.setMin(4, 2, 3);
    m.setMin(3, 5, 3);
    // v0 <= 10  =>  2*v0 <= 20  =>  term(0) - term(1) <= 20
    m.setMin(1, 0, 20);
    // v2 >= 0   => -2*v2 <= 0   =>  term(5) - term(4) <= 0
    m.setMin(4, 5, 0);

    m.strongClosureInPlace();
    ASSERT_FALSE(m.hasNegativeSelfLoop());
    EXPECT_EQ(m.get(4, 0), 5); // transitive v0 - v2 <= 5
    EXPECT_FALSE(m.preds(2).empty());
    EXPECT_FALSE(m.preds(3).empty());

    // Relax v1 (index 1 => nodes 2, 3) using reverse adjacency _preds.
    m.relaxVarInPlace(1);
    EXPECT_FALSE(m.hasAnyConstraintOnVar(1));
    EXPECT_TRUE(m.preds(2).empty());
    EXPECT_TRUE(m.preds(3).empty());

    // Transitive constraint on v0 and v2 survives relaxing v1.
    EXPECT_EQ(m.get(4, 0), 5);
    EXPECT_EQ(m.get(1, 0), 20);
    EXPECT_EQ(m.get(4, 5), 0);
  }

  // --- Part B: computeFeasiblePotentials and closeAfterEdge ---
  {
    OctagonMatrix m(3);
    // v0 - v1 <= 5, v1 - v2 <= 4
    m.setMin(2, 0, 5);
    m.setMin(1, 3, 5);
    m.setMin(4, 2, 4);
    m.setMin(3, 5, 4);

    ASSERT_TRUE(m.computeFeasiblePotentials());
    ASSERT_TRUE(m.hasValidPotentials());
    const auto &pots = m.potentials();
    ASSERT_EQ(pots.size(), m.dim());

    // Verify Johnson potential invariant: p[i] + w(i, j) - p[j] >= 0.
    m.forEachExplicitEntry([&](std::size_t row, std::size_t col, int64_t val) {
      EXPECT_GE(static_cast<__int128>(pots[row]) + val - pots[col], 0)
          << "edge (" << row << ", " << col << ") = " << val;
    });

    m.strongClosureInPlace();
    EXPECT_EQ(m.get(4, 0), 9);

    // Tighten v0 - v2 <= 6 and incrementally close via closeAfterEdge.
    m.setMin(4, 0, 6);
    m.setMin(1, 5, 6);
    const auto upd = m.closeAfterEdge(4, 0);
    EXPECT_NE(upd, OctagonMatrix::ClosureUpdate::Bottom);
    EXPECT_EQ(m.get(4, 0), 6);
    EXPECT_EQ(m.get(1, 5), 6);

    // Add contradicting edge v2 - v0 <= -7 => negative cycle => Bottom.
    m.setMin(0, 4, -7);
    m.setMin(5, 1, -7);
    const auto botUpd = m.closeAfterEdge(0, 4);
    EXPECT_EQ(botUpd, OctagonMatrix::ClosureUpdate::Bottom);
    EXPECT_TRUE(m.hasNegativeSelfLoop());
    EXPECT_FALSE(m.computeFeasiblePotentials());
  }

  // --- Part C: OctagonDomain::narrowDescending ---
  {
    const char *ir = R"IR(
      define void @oct_narrow_desc(i32 %x, i32 %y, i32 %z) {
      entry:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "OctNarrowDesc");
    Function *F = getFunctionChecked(*M, "oct_narrow_desc");
    const Value *x = findArgByName(*F, "x");
    const Value *y = findArgByName(*F, "y");
    const Value *z = findArgByName(*F, "z");
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);
    ASSERT_NE(z, nullptr);

    OctagonDomain dom;
    auto prev = dom.top();
    OctagonDomain::refineInterval(prev, x,
                                  Interval{int64_t{0}, std::nullopt, false});
    OctagonDomain::refineInterval(prev, y, mkIv(0, 100));

    auto next = dom.top();
    OctagonDomain::refineInterval(next, x, mkIv(0, 10));
    OctagonDomain::refineInterval(next, y, mkIv(0, 40));
    OctagonDomain::addConstraints(next, {mkLinearLe({{z, 1}, {x, -1}}, -3)});

    auto narrowed = dom.narrowDescending(prev, next);
    ASSERT_FALSE(dom.isBottom(narrowed));

    // x upper bound tightened from +inf to 10; finite bound on y (100) stays.
    EXPECT_EQ(OctagonDomain::queryInterval(narrowed, x), mkIv(0, 10));
    EXPECT_EQ(OctagonDomain::queryInterval(narrowed, y), mkIv(0, 100));
    // Relational bound z - x <= 3 was +inf in prev, so it is adopted.
    NumericDomain<OctagonDomain> numOct(dom);
    LinearExpression zMinusX;
    zMinusX.terms[z] = 1;
    zMinusX.terms[x] = -1;
    Interval diffIv = numOct.query(narrowed, zMinusX);
    ASSERT_TRUE(diffIv.hi.has_value());
    EXPECT_LE(*diffIv.hi, 3);
  }
}

// ===========================================================================
// 3. GaugeSectionDomainAndSymbolicPointerOffsets
// ===========================================================================

TEST(PlasmaAdvancedDomains, GaugeSectionDomainAndSymbolicPointerOffsets) {
  // --- Part A: Explicit counter lifecycle & section-guided widening ---
  {
    const char *ir = R"IR(
      define void @gauge_sec(i32 %x, i32 %y) {
      entry:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "GaugeSec");
    Function *F = getFunctionChecked(*M, "gauge_sec");
    const Value *x = findArgByName(*F, "x");
    const Value *y = findArgByName(*F, "y");
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);

    constexpr uintptr_t kCid = 0x4242;
    GaugeDomain gDom;

    GaugeState s0;
    s0.counterInit(kCid, 0);
    EXPECT_EQ(s0.getSection(kCid), 0);
    EXPECT_EQ(s0.getCounterBound(kCid), Interval::point(0));
    s0.set(x, GaugeValue::point(10));
    s0.set(y, GaugeValue::point(100));

    GaugeState s1 = s0;
    s1.counterIncrement(kCid, 1);
    EXPECT_EQ(s1.getSection(kCid), 1);
    EXPECT_EQ(s1.getCounterBound(kCid), Interval::point(1));
    s1.set(x, GaugeValue::point(14));
    s1.set(y, GaugeValue::point(97));

    // Section-guided widening interpolates x = 10 + 4*c, y = 100 - 3*c.
    GaugeState widened = gDom.widen(s0, s1);
    ASSERT_FALSE(widened.isBottom());
    EXPECT_FALSE(widened.getSection(kCid).has_value());
    const Interval cb = widened.getCounterBound(kCid);
    EXPECT_EQ(cb.lo, 0);
    EXPECT_FALSE(cb.hi.has_value());

    const GaugeValue gx = widened.get(x);
    const GaugeValue gy = widened.get(y);
    ASSERT_TRUE(gx.lb.finite && gx.ub.finite);
    ASSERT_TRUE(gy.lb.finite && gy.ub.finite);
    EXPECT_EQ(gx.lb.constant, 10);
    EXPECT_EQ(gx.ub.constant, 10);
    ASSERT_EQ(gx.lb.coeffs.count(kCid), 1u);
    EXPECT_EQ(gx.lb.coeffs.at(kCid), 4);
    EXPECT_EQ(gx.ub.coeffs.at(kCid), 4);
    EXPECT_EQ(gy.lb.constant, 100);
    EXPECT_EQ(gy.ub.constant, 100);
    ASSERT_EQ(gy.lb.coeffs.count(kCid), 1u);
    EXPECT_EQ(gy.lb.coeffs.at(kCid), -3);
    EXPECT_EQ(gy.ub.coeffs.at(kCid), -3);

    // counterIncrement shifts affine gauges inversely so concrete values match.
    GaugeState shifted = widened;
    shifted.counterIncrement(kCid, 2);
    EXPECT_EQ(shifted.getCounterBound(kCid).lo, 2);
    EXPECT_EQ(shifted.get(x).lb.constant, 2); // 10 - 4*2 = 2
    EXPECT_EQ(GaugeDomain::queryInterval(shifted, x).lo, 10);

    // counterMark clears constant section and opens upper counter bound.
    GaugeState marked = s1;
    marked.counterMark(kCid);
    EXPECT_FALSE(marked.getSection(kCid).has_value());
    EXPECT_EQ(marked.getCounterBound(kCid).lo, 1);
    EXPECT_FALSE(marked.getCounterBound(kCid).hi.has_value());

    // counterUnmark / counterForget eliminates the counter cleanly.
    GaugeState forgotten = widened;
    forgotten.setCounterBound(kCid, mkIv(0, 5));
    forgotten.counterUnmark(kCid);
    EXPECT_EQ(forgotten.counterBounds().count(kCid), 0u);
    EXPECT_EQ(GaugeDomain::queryInterval(forgotten, x), mkIv(10, 30));
    EXPECT_EQ(GaugeDomain::queryInterval(forgotten, y), mkIv(85, 100));
  }

  // --- Part B: Symbolic GEP pointer gauge offsets & loop guard tightening ---
  {
    const char *ir = R"IR(
      target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
      define void @gep_gauge_loop() {
      entry:
        %arr = alloca [10 x i32], align 4
        %base = getelementptr inbounds [10 x i32], [10 x i32]* %arr, i32 0, i32 0
        br label %header

      header:
        %i = phi i32 [ 0, %entry ], [ %i.next, %after_gep ]
        %cond = icmp slt i32 %i, 10
        br i1 %cond, label %body, label %exit

      body:
        %p = getelementptr inbounds i32, i32* %base, i32 %i
        br label %after_gep

      after_gep:
        %i.next = add nsw i32 %i, 1
        br label %header

      exit:
        ret void
      }
    )IR";

    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "GepGaugeLoop");
    Function *F = getFunctionChecked(*M, "gep_gauge_loop");
    const Value *p = findInstByName(*F, "p");
    const Value *iVal = findInstByName(*F, "i");
    const Value *cond = findInstByName(*F, "cond");
    BasicBlock *afterGepBB = findBlockByName(*F, "after_gep");
    ASSERT_NE(p, nullptr);
    ASSERT_NE(iVal, nullptr);
    ASSERT_NE(cond, nullptr);
    ASSERT_NE(afterGepBB, nullptr);

    GaugeDomain gDom;
    PlasmaOptions opts;
    opts.loopWidenDelay = 1;
    opts.enableNarrowing = true;
    opts.narrowingIterations = 2;
    auto st = analyzeTo(*F, *afterGepBB, gDom.top(), gDom, opts);
    ASSERT_FALSE(st.isBottom());

    // Pointer gauge offset for %p has symbolic slope 4*c.
    const GaugeValue pGauge = GaugeDomain::queryPointerGaugeOffset(st, p);
    ASSERT_FALSE(pGauge.isBottom());
    ASSERT_TRUE(pGauge.lb.finite && pGauge.ub.finite);
    bool hasSlope4 = false;
    for (const auto &term : pGauge.ub.coeffs) {
      if (term.second == 4)
        hasSlope4 = true;
    }
    EXPECT_TRUE(hasSlope4);

    // Tightened loop guard i < 10 yields pointer offset [0, 36].
    const PointerAbstractValue pAbs = GaugeDomain::queryPointer(st, p);
    ASSERT_FALSE(pAbs.isBottom());
    EXPECT_EQ(pAbs.offset, mkIv(0, 36));

    // Direct test: unbounded counter c >= 0 with i = c and p offset = 4*c,
    // then assuming i < 10 tightens p's PointerAbstractValue::offset to [0, 36].
    GaugeState direct;
    constexpr uintptr_t kLoopCid = 0x9999;
    direct.setCounterBound(kLoopCid, Interval{int64_t{0}, std::nullopt, false});
    GaugeBound cBound;
    cBound.finite = true;
    cBound.isLower = true;
    cBound.constant = 0;
    cBound.coeffs[kLoopCid] = 1;
    GaugeBound cBoundHi = cBound;
    cBoundHi.isLower = false;
    GaugeValue gvI;
    gvI.lb = cBound;
    gvI.ub = cBoundHi;
    direct.set(iVal, gvI);
    direct.setPointer(p, PointerAbstractValue::singleton(
                             1, Interval{int64_t{0}, std::nullopt, false},
                             Interval::point(40), false));
    direct.setPointerGaugeOffset(p, gvI.scale(4));

    GaugeState refined = gDom.assumeCondition(direct, cond, true);
    ASSERT_FALSE(refined.isBottom());
    EXPECT_EQ(GaugeDomain::queryPointer(refined, p).offset, mkIv(0, 36));
  }

  // --- Part C: GaugeDomain::narrowDescending ---
  {
    const char *ir = R"IR(
      define void @gauge_narrow_desc(i32 %x, i32 %y) {
      entry:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "GaugeNarrowDesc");
    Function *F = getFunctionChecked(*M, "gauge_narrow_desc");
    const Value *x = findArgByName(*F, "x");
    const Value *y = findArgByName(*F, "y");
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);

    constexpr uintptr_t kCid = 0x5555;
    GaugeBound twoC;
    twoC.finite = true;
    twoC.isLower = true;
    twoC.constant = 0;
    twoC.coeffs[kCid] = 2;
    GaugeBound twoCHi = twoC;
    twoCHi.isLower = false;
    GaugeValue gvTwoC;
    gvTwoC.lb = twoC;
    gvTwoC.ub = twoCHi;

    GaugeState prev;
    prev.setCounterBound(kCid, Interval{int64_t{0}, std::nullopt, false});
    prev.set(x, gvTwoC);
    prev.set(y, GaugeValue::fromInterval(mkIv(0, 50)));

    GaugeState next;
    next.setCounterBound(kCid, mkIv(0, 10));
    next.set(x, gvTwoC);
    next.set(y, GaugeValue::fromInterval(mkIv(0, 20)));

    GaugeDomain gDom;
    GaugeState narrowed = gDom.narrowDescending(prev, next);
    ASSERT_FALSE(narrowed.isBottom());
    EXPECT_EQ(narrowed.getCounterBound(kCid), mkIv(0, 10));
    EXPECT_EQ(GaugeDomain::queryInterval(narrowed, x), mkIv(0, 20));
    // Finite upper bound 50 on y is left untouched by narrowDescending.
    EXPECT_EQ(GaugeDomain::queryInterval(narrowed, y), mkIv(0, 50));
  }
}

// ===========================================================================
// 4. GenericReducedDomainProducts
// ===========================================================================

TEST(PlasmaAdvancedDomains, GenericReducedDomainProducts) {
  // --- Part A: OctagonSplitWrappedDomain (relational + wrapping i8) ---
  {
    const char *ir = R"IR(
      define void @oct_sw(i32 %x, i32 %y, i8 %a) {
      entry:
        %eq = icmp eq i32 %x, %y
        %lo_a = icmp uge i8 %a, 250
        %wrapped = add i8 %a, 10
        br label %exit
      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "OctSW");
    Function *F = getFunctionChecked(*M, "oct_sw");
    const Value *x = findArgByName(*F, "x");
    const Value *y = findArgByName(*F, "y");
    const Value *a = findArgByName(*F, "a");
    const Value *eq = findInstByName(*F, "eq");
    const Value *loA = findInstByName(*F, "lo_a");
    const Value *wrapped = findInstByName(*F, "wrapped");
    BasicBlock *entryBB = findBlockByName(*F, "entry");
    BasicBlock *exitBB = findBlockByName(*F, "exit");

    OctagonSplitWrappedDomain prod;
    auto st = prod.top();
    st = prod.assumeCondition(st, eq, true);  // Octagon: x - y == 0
    st = prod.assumeCondition(st, loA, true); // SplitWrapped: a in [250, 255]
    SplitWrappedIntervalDomain::refineSplitWrapped(
        st.second, x, SplitWrappedInterval::fromSignedRange(5, 10, 32));
    prod.reduce(st);

    // Reduction transfers x in [5, 10] -> Octagon -> y in [5, 10] -> SplitWrapped.
    EXPECT_EQ(OctagonSplitWrappedDomain::queryInterval(st, y), mkIv(5, 10));
    EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(st.second, y),
              SplitWrappedInterval::fromSignedRange(5, 10, 32));
    EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(st.second, a),
              SplitWrappedInterval::fromUnsignedRange(250, 255, 8));

    // Wrapping i8 addition: [250, 255] + 10 mod 256 == [4, 9].
    auto after = prod.post(Transition::makeEdge(0, entryBB, exitBB), st);
    ASSERT_FALSE(prod.isBottom(after));
    EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(after.second,
                                                            wrapped),
              SplitWrappedInterval::fromUnsignedRange(4, 9, 8));
    EXPECT_EQ(OctagonDomain::queryInterval(after.first, wrapped), mkIv(4, 9));
  }

  // --- Part B: SplitWrappedCongruenceDomain (South-Pole crossing i8) ---
  {
    const char *ir = R"IR(
      define void @sw_cong(i8 %x) {
      entry:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "SWCong");
    Function *F = getFunctionChecked(*M, "sw_cong");
    const Value *x = findArgByName(*F, "x");
    ASSERT_NE(x, nullptr);

    SplitWrappedCongruenceDomain prod;
    auto st = prod.top();
    // South-Pole-crossing unsigned range [126, 130] (signed {126,127,-128,-127,-126})
    st.first.set(x, SplitWrappedInterval::fromUnsignedRange(126, 130, 8));
    // Congruence 4Z + 0
    st.second.set(x, Congruence::create(4, 0));

    auto res = prod.reduceWithStatus(st);
    EXPECT_EQ(res.status, ReducedProductStatus::FixedPoint);
    ASSERT_FALSE(prod.isBottom(st));

    const auto sw = SplitWrappedIntervalDomain::querySplitWrapped(st.first, x);
    EXPECT_TRUE(sw.isSingleton());
    EXPECT_EQ(sw.singletonBits(), 128u);

    const auto cg = CongruenceDomain::queryCongruence(st.second, x);
    EXPECT_TRUE(cg.isExactConstant());
    EXPECT_EQ(cg.constantValue(), -128);
  }

  // --- Part C: OctagonSplitWrappedKnownBitsDomain (3-way product => Bottom) ---
  {
    const char *ir = R"IR(
      define void @three_way(i32 %x) {
      entry:
        %masked = and i32 %x, 15
        %is5 = icmp eq i32 %masked, 5
        %y = add nsw i32 %x, 1
        %yle5 = icmp ule i32 %y, 5
        br i1 %is5, label %b1, label %exit
      b1:
        br i1 %yle5, label %impossible, label %exit
      impossible:
        ret void
      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "ThreeWay");
    Function *F = getFunctionChecked(*M, "three_way");
    BasicBlock *impBB = findBlockByName(*F, "impossible");
    ASSERT_NE(impBB, nullptr);

    OctagonSplitWrappedKnownBitsDomain prod;
    auto st = analyzeTo(*F, *impBB, prod.top(), prod);
    EXPECT_TRUE(prod.isBottom(st));
  }

  // --- Part D: GaugeSplitWrappedDomain (loop counter + wrapped arithmetic) ---
  {
    const char *ir = R"IR(
      define void @gauge_sw_loop() {
      entry:
        br label %header

      header:
        %i = phi i32 [ 0, %entry ], [ %i.next, %after_wrap ]
        %cond = icmp slt i32 %i, 10
        br i1 %cond, label %body, label %exit

      body:
        %tr = trunc i32 %i to i8
        %w = add i8 %tr, -6
        br label %after_wrap

      after_wrap:
        %i.next = add nsw i32 %i, 1
        br label %header

      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "GaugeSWLoop");
    Function *F = getFunctionChecked(*M, "gauge_sw_loop");
    const Value *iVal = findInstByName(*F, "i");
    const Value *wVal = findInstByName(*F, "w");
    BasicBlock *afterWrapBB = findBlockByName(*F, "after_wrap");
    ASSERT_NE(iVal, nullptr);
    ASSERT_NE(wVal, nullptr);
    ASSERT_NE(afterWrapBB, nullptr);

    GaugeSplitWrappedDomain prod;
    PlasmaOptions opts;
    opts.loopWidenDelay = 1;
    opts.enableNarrowing = true;
    opts.narrowingIterations = 2;
    auto st = analyzeTo(*F, *afterWrapBB, prod.top(), prod, opts);
    ASSERT_FALSE(prod.isBottom(st));

    // Gauge pins i in [0, 9]; reduction feeds into SplitWrapped so w = i - 6
    // (mod 256) wraps cleanly into H1:[250, 255] U H0:[0, 3].
    EXPECT_EQ(GaugeSplitWrappedDomain::queryInterval(st, iVal), mkIv(0, 9));
    const auto wSW =
        SplitWrappedIntervalDomain::querySplitWrapped(st.second, wVal);
    ASSERT_FALSE(wSW.isBottom());
    EXPECT_FALSE(wSW.isTop());
    EXPECT_TRUE(wSW.contains(250)); // 0 - 6 mod 256 = 250
    EXPECT_TRUE(wSW.contains(3));   // 9 - 6 = 3
    EXPECT_FALSE(wSW.contains(100));
  }
}

// ===========================================================================
// 5. EqDomainHerbrandCongruenceClosureArraySelectAndDisequalities
// ===========================================================================

TEST(PlasmaAdvancedDomains,
     EqDomainHerbrandCongruenceClosureArraySelectAndDisequalities) {
  // --- Part A: Stored disequalities, ICmp folding, join intersection ---
  {
    const char *ir = R"IR(
      define void @eq_diseq(i32 %x, i32 %y, i32 %z) {
      entry:
        %c_ne = icmp ne i32 %x, %y
        %c_eq = icmp eq i32 %x, %y
        br i1 %c_ne, label %neq_bb, label %exit

      neq_bb:
        %r_ne = icmp ne i32 %x, %y
        %r_eq = icmp eq i32 %x, %y
        br label %exit

      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "EqDiseq");
    Function *F = getFunctionChecked(*M, "eq_diseq");
    const Value *x = findArgByName(*F, "x");
    const Value *y = findArgByName(*F, "y");
    const Value *z = findArgByName(*F, "z");
    const Value *cNe = findInstByName(*F, "c_ne");
    const Value *cEq = findInstByName(*F, "c_eq");
    const Value *rNe = findInstByName(*F, "r_ne");
    const Value *rEq = findInstByName(*F, "r_eq");
    BasicBlock *entryBB = findBlockByName(*F, "entry");
    BasicBlock *neqBB = findBlockByName(*F, "neq_bb");
    BasicBlock *exitBB = findBlockByName(*F, "exit");

    EqDomain eqDom;
    auto sNe = eqDom.assumeCondition(eqDom.top(), cNe, true);
    ASSERT_FALSE(sNe.isBottom());
    EXPECT_TRUE(sNe.areDefinitelyNotEqual(x, y));

    // assume(x != y) then assume(x == y) => Bottom.
    auto bot = eqDom.assumeCondition(sNe, cEq, true);
    EXPECT_TRUE(bot.isBottom());

    // Transfer in neq_bb folds icmp ne -> 1 and icmp eq -> 0.
    auto atNeq = eqDom.post(Transition::makeEdge(0, entryBB, neqBB), eqDom.top());
    auto afterNeq = eqDom.post(Transition::makeEdge(1, neqBB, exitBB), atNeq);
    ASSERT_FALSE(afterNeq.isBottom());
    EXPECT_EQ(EqDomain::queryConstant(afterNeq, rNe), 1);
    EXPECT_EQ(EqDomain::queryConstant(afterNeq, rEq), 0);

    // Join intersects stored disequalities.
    EqState sA, sB;
    sA.addDisequality(x, y);
    sA.addDisequality(x, z);
    sB.addDisequality(x, y);
    EqState joined = eqDom.join(sA, sB);
    EXPECT_TRUE(joined.areDefinitelyNotEqual(x, y));
    EXPECT_FALSE(joined.areDefinitelyNotEqual(x, z));
  }

  // --- Part B: Herbrand congruence closure (including commutativity) ---
  {
    const char *ir = R"IR(
      define void @eq_herbrand(i32 %x, i32 %y, i32 %z) {
      entry:
        %a = mul i32 %x, %z
        %b = mul i32 %y, %z
        %p = add i32 %x, %z
        %q = add i32 %z, %y
        %eq = icmp eq i32 %x, %y
        br i1 %eq, label %same, label %exit

      same:
        ret void

      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "EqHerbrand");
    Function *F = getFunctionChecked(*M, "eq_herbrand");
    const Value *a = findInstByName(*F, "a");
    const Value *b = findInstByName(*F, "b");
    const Value *p = findInstByName(*F, "p");
    const Value *q = findInstByName(*F, "q");
    BasicBlock *entryBB = findBlockByName(*F, "entry");
    BasicBlock *sameBB = findBlockByName(*F, "same");

    EqDomain eqDom;
    auto s = eqDom.post(Transition::makeEdge(0, entryBB, sameBB), eqDom.top());
    ASSERT_FALSE(s.isBottom());
    EXPECT_EQ(s.find(a), s.find(b)); // mul(x, z) == mul(y, z)
    EXPECT_EQ(s.find(p), s.find(q)); // commutative add(x, z) == add(z, y)
  }

  // --- Part C: Memory-versioned array select ---
  {
    const char *ir = R"IR(
      define void @eq_array_select(i32* %arr, i32 %i, i32 %j, i32 %k, i32 %val) {
      entry:
        %eq = icmp eq i32 %i, %j
        br i1 %eq, label %body, label %exit

      body:
        %pi = getelementptr inbounds i32, i32* %arr, i32 %i
        %v1 = load i32, i32* %pi, align 4
        %pj = getelementptr inbounds i32, i32* %arr, i32 %j
        %v2 = load i32, i32* %pj, align 4
        %pk = getelementptr inbounds i32, i32* %arr, i32 %k
        store i32 %val, i32* %pk, align 4
        %pj2 = getelementptr inbounds i32, i32* %arr, i32 %j
        %v3 = load i32, i32* %pj2, align 4
        br label %exit

      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "EqArraySel");
    Function *F = getFunctionChecked(*M, "eq_array_select");
    const Value *v1 = findInstByName(*F, "v1");
    const Value *v2 = findInstByName(*F, "v2");
    const Value *v3 = findInstByName(*F, "v3");
    BasicBlock *entryBB = findBlockByName(*F, "entry");
    BasicBlock *bodyBB = findBlockByName(*F, "body");
    BasicBlock *exitBB = findBlockByName(*F, "exit");

    EqDomain eqDom;
    auto sBody = eqDom.post(Transition::makeEdge(0, entryBB, bodyBB), eqDom.top());
    auto sAfter = eqDom.post(Transition::makeEdge(1, bodyBB, exitBB), sBody);
    ASSERT_FALSE(sAfter.isBottom());

    // Pre-store loads from arr[i] and arr[j] with i == j are equated.
    EXPECT_EQ(sAfter.find(v1), sAfter.find(v2));
    // Post-store load is at a bumped memory version: NOT falsely equated.
    EXPECT_NE(sAfter.find(v1), sAfter.find(v3));
    EXPECT_NE(sAfter.find(v2), sAfter.find(v3));
  }

  // --- Part D: TermNumericDomain<SplitWrappedIntervalDomain> ---
  {
    const char *ir = R"IR(
      define void @term_sw(i32 %x, i32 %y, i32 %z) {
      entry:
        %a = mul i32 %x, %z
        %b = mul i32 %y, %z
        %eq = icmp eq i32 %x, %y
        br i1 %eq, label %same, label %exit

      same:
        %lt10 = icmp ult i32 %a, 10
        br i1 %lt10, label %bounded, label %exit

      bounded:
        ret void

      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "TermSW");
    Function *F = getFunctionChecked(*M, "term_sw");
    const Value *a = findInstByName(*F, "a");
    const Value *b = findInstByName(*F, "b");
    BasicBlock *boundedBB = findBlockByName(*F, "bounded");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(boundedBB, nullptr);

    EqDomain eqDom;
    SplitWrappedIntervalDomain swDom;
    TermNumericDomain<SplitWrappedIntervalDomain> termDom(eqDom, swDom);

    auto st = analyzeTo(*F, *boundedBB, termDom.top(), termDom);
    ASSERT_FALSE(termDom.isBottom(st));
    EXPECT_TRUE(TermNumericDomain<SplitWrappedIntervalDomain>::areEqual(st, a, b));
    EXPECT_EQ(
        TermNumericDomain<SplitWrappedIntervalDomain>::queryInterval(st, b),
        mkIv(0, 9));
    EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(st.second, b),
              SplitWrappedInterval::fromUnsignedRange(0, 9, 32));
  }
}

// ===========================================================================
// 6. SignDomainReducedProductAndNonZeroDeref
// ===========================================================================

TEST(PlasmaAdvancedDomains, SignDomainReducedProductAndNonZeroDeref) {
  // --- Part A: 8-element SignValue lattice ---
  {
    const SignValue bot = SignValue::bottom();
    const SignValue ltz = SignValue::ltz();
    const SignValue eqz = SignValue::eqz();
    const SignValue gtz = SignValue::gtz();
    const SignValue lez = SignValue::lez();
    const SignValue nez = SignValue::nez();
    const SignValue gez = SignValue::gez();
    const SignValue top = SignValue::top();

    EXPECT_EQ(ltz.join(gtz), nez);
    EXPECT_EQ(ltz.join(eqz), lez);
    EXPECT_EQ(gtz.join(eqz), gez);
    EXPECT_EQ(lez.join(gez), top);
    EXPECT_EQ(bot.join(ltz), ltz);

    EXPECT_EQ(lez.meet(gez), eqz);
    EXPECT_EQ(lez.meet(nez), ltz);
    EXPECT_EQ(gez.meet(nez), gtz);
    EXPECT_EQ(ltz.meet(gtz), bot);
    EXPECT_EQ(top.meet(nez), nez);

    for (SignValue v : {bot, ltz, eqz, gtz, lez, nez, gez, top}) {
      EXPECT_TRUE(bot.leq(v));
      EXPECT_TRUE(v.leq(top));
      EXPECT_TRUE(v.leq(v));
    }
    EXPECT_TRUE(ltz.leq(lez));
    EXPECT_TRUE(ltz.leq(nez));
    EXPECT_FALSE(ltz.leq(gez));
    EXPECT_TRUE(gtz.leq(gez));
    EXPECT_TRUE(gtz.leq(nez));
    EXPECT_FALSE(gtz.leq(lez));
  }

  // --- Part B: SignDomain LLVM IR transfers & branch refinement ---
  {
    const char *ir = R"IR(
      define void @sign_transfers(i32 %x, i32 %y, i8 %b) {
      entry:
        %x_pos = icmp sgt i32 %x, 0
        br i1 %x_pos, label %pos_x, label %neg_or_zero_x

      pos_x:
        %y_pos = icmp sgt i32 %y, 0
        br i1 %y_pos, label %both_pos, label %exit

      both_pos:
        %sum_nsw = add nsw i32 %x, %y
        %sum_wrap = add i32 %x, %y
        %zext_b = zext i8 %b to i32
        %shr1 = lshr i32 %x, 1
        %and0 = and i32 %x, 0
        br label %exit

      neg_or_zero_x:
        ret void

      exit:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "SignTransfers");
    Function *F = getFunctionChecked(*M, "sign_transfers");
    const Value *x = findArgByName(*F, "x");
    const Value *sumNsw = findInstByName(*F, "sum_nsw");
    const Value *sumWrap = findInstByName(*F, "sum_wrap");
    const Value *zextB = findInstByName(*F, "zext_b");
    const Value *shr1 = findInstByName(*F, "shr1");
    const Value *and0 = findInstByName(*F, "and0");
    BasicBlock *entryBB = findBlockByName(*F, "entry");
    BasicBlock *posXBB = findBlockByName(*F, "pos_x");
    BasicBlock *negOrZeroBB = findBlockByName(*F, "neg_or_zero_x");
    BasicBlock *bothPosBB = findBlockByName(*F, "both_pos");
    BasicBlock *exitBB = findBlockByName(*F, "exit");

    SignDomain signDom;

    // Branch refinement: true -> GTZ, false -> LEZ.
    auto sPos = signDom.post(Transition::makeEdge(0, entryBB, posXBB),
                             signDom.top());
    EXPECT_EQ(SignDomain::querySign(sPos, x), SignValue::gtz());
    auto sLez = signDom.post(Transition::makeEdge(1, entryBB, negOrZeroBB),
                             signDom.top());
    EXPECT_EQ(SignDomain::querySign(sLez, x), SignValue::lez());

    auto sBoth = signDom.post(Transition::makeEdge(2, posXBB, bothPosBB), sPos);
    auto sAfter =
        signDom.post(Transition::makeEdge(3, bothPosBB, exitBB), sBoth);
    ASSERT_FALSE(sAfter.isBottom());

    EXPECT_EQ(SignDomain::querySign(sAfter, sumNsw), SignValue::gtz());
    EXPECT_EQ(SignDomain::querySign(sAfter, sumWrap), SignValue::top());
    EXPECT_EQ(SignDomain::querySign(sAfter, zextB), SignValue::gez());
    EXPECT_EQ(SignDomain::querySign(sAfter, shr1), SignValue::gez());
    EXPECT_EQ(SignDomain::querySign(sAfter, and0), SignValue::eqz());
  }

  // --- Part C: ReducedSignExplicitValueDomain ---
  {
    const char *ir = R"IR(
      define void @sign_explicit(i32 %x, i32 %y, i32 %z) {
      entry:
        ret void
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "SignExplicit");
    Function *F = getFunctionChecked(*M, "sign_explicit");
    const Value *x = findArgByName(*F, "x");
    const Value *y = findArgByName(*F, "y");
    const Value *z = findArgByName(*F, "z");

    ReducedSignExplicitValueDomain dom;
    auto st = dom.top();

    // EQZ -> explicit constant 0.
    st.sign.set(x, SignValue::eqz());
    // Explicit constant 5 -> GTZ.
    st.explicitVal.set(y, ExplicitValue::constant(APInt(32, 5, true)));
    ReducedSignExplicitValueDomain::reduce(st);
    ASSERT_FALSE(st.isBottom());
    EXPECT_EQ(ReducedSignExplicitValueDomain::queryConstant(st, x), 0);
    EXPECT_EQ(ReducedSignExplicitValueDomain::querySign(st, y), SignValue::gtz());

    // LTZ meet constant 5 -> Bottom.
    auto conflict = dom.top();
    conflict.sign.set(z, SignValue::ltz());
    conflict.explicitVal.set(z, ExplicitValue::constant(APInt(32, 5, true)));
    ReducedSignExplicitValueDomain::reduce(conflict);
    EXPECT_TRUE(conflict.isBottom());
  }

  // --- Part D: NonZeroDomain post-dereference non-null refinement ---
  {
    const char *ir = R"IR(
      define i32 @nz_deref(i32* %p) {
      entry:
        %v = load i32, i32* %p, align 4
        br label %after
      after:
        ret i32 %v
      }
    )IR";
    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "NzDeref");
    Function *F = getFunctionChecked(*M, "nz_deref");
    const Value *p = findArgByName(*F, "p");
    BasicBlock *entryBB = findBlockByName(*F, "entry");
    BasicBlock *afterBB = findBlockByName(*F, "after");

    NonZeroDomain nzDom;
    EXPECT_TRUE(nzDom.getRefineOnDereference());
    auto out = nzDom.post(Transition::makeEdge(0, entryBB, afterBB), nzDom.top());
    ASSERT_FALSE(out.isBottom());
    EXPECT_EQ(NonZeroDomain::queryFact(out, p), NonZeroFact::NonZero);

    // When disabled, dereferencing does not refine %p.
    nzDom.setRefineOnDereference(false);
    auto outNoRefine =
        nzDom.post(Transition::makeEdge(0, entryBB, afterBB), nzDom.top());
    EXPECT_EQ(NonZeroDomain::queryFact(outNoRefine, p), NonZeroFact::Top);
  }
}

// ===========================================================================
// 7. GrangerCoupledLinearCongruenceSolver
// ===========================================================================

TEST(PlasmaAdvancedDomains, GrangerCoupledLinearCongruenceSolver) {
  const char *ir = R"IR(
    define void @granger_vars(i32 %x, i32 %y) {
    entry:
      ret void
    }
  )IR";
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "GrangerVars");
  Function *F = getFunctionChecked(*M, "granger_vars");
  const Value *x = findArgByName(*F, "x");
  const Value *y = findArgByName(*F, "y");
  ASSERT_NE(x, nullptr);
  ASSERT_NE(y, nullptr);

  // 1. {x + y == 0, x - y == 1} -> Bottom (no integer solution).
  {
    CongruenceState st;
    CongruenceDomain::solveCoupledLinearCongruences(
        st, {mkLinearEq({{x, 1}, {y, 1}}, 0),
             mkLinearEq({{x, 1}, {y, -1}}, -1)});
    EXPECT_TRUE(st.isBottom());
  }

  // 2. {x + y == 0, x - y == 2} -> x == 1, y == -1.
  {
    CongruenceState st;
    CongruenceDomain::solveCoupledLinearCongruences(
        st, {mkLinearEq({{x, 1}, {y, 1}}, 0),
             mkLinearEq({{x, 1}, {y, -1}}, -2)});
    ASSERT_FALSE(st.isBottom());
    const auto cx = CongruenceDomain::queryCongruence(st, x);
    const auto cy = CongruenceDomain::queryCongruence(st, y);
    EXPECT_TRUE(cx.isExactConstant());
    EXPECT_TRUE(cy.isExactConstant());
    EXPECT_EQ(cx.constantValue(), 1);
    EXPECT_EQ(cy.constantValue(), -1);
  }

  // 3. {x + 2*y == 1, x - 2*y == 3} -> Bottom (4*y == -2 has no int sol).
  {
    CongruenceState st;
    CongruenceDomain::solveCoupledLinearCongruences(
        st, {mkLinearEq({{x, 1}, {y, 2}}, -1),
             mkLinearEq({{x, 1}, {y, -2}}, -3)});
    EXPECT_TRUE(st.isBottom());
  }

  // 4. {2*x + 3*y == 1, 4*x + 6*y == 3} -> Bottom (inconsistent parallel rows).
  {
    CongruenceState st;
    CongruenceDomain::solveCoupledLinearCongruences(
        st, {mkLinearEq({{x, 2}, {y, 3}}, -1),
             mkLinearEq({{x, 4}, {y, 6}}, -3)});
    EXPECT_TRUE(st.isBottom());
  }

  // 5. Coupled modular slack: {x + y == 0} with x in 2Z+0, y in 2Z+1 -> Bottom.
  {
    CongruenceState st;
    st.set(x, Congruence::create(2, 0));
    st.set(y, Congruence::create(2, 1));
    CongruenceDomain::solveCoupledLinearCongruences(
        st, {mkLinearEq({{x, 1}, {y, 1}}, 0)});
    EXPECT_TRUE(st.isBottom());
  }

  // 6. {x + y == 0} with x in 2Z+0, y in 2Z+0 stays feasible; adding x - y == 4
  //    solves to x == 2, y == -2.
  {
    CongruenceState st;
    st.set(x, Congruence::create(2, 0));
    st.set(y, Congruence::create(2, 0));
    CongruenceDomain::solveCoupledLinearCongruences(
        st, {mkLinearEq({{x, 1}, {y, 1}}, 0)});
    ASSERT_FALSE(st.isBottom());

    CongruenceDomain::solveCoupledLinearCongruences(
        st, {mkLinearEq({{x, 1}, {y, -1}}, -4),
             mkLinearEq({{x, 1}, {y, 1}}, 0)});
    ASSERT_FALSE(st.isBottom());
    EXPECT_EQ(CongruenceDomain::queryCongruence(st, x), Congruence::constant(2));
    EXPECT_EQ(CongruenceDomain::queryCongruence(st, y),
              Congruence::constant(-2));
  }
}

// ===========================================================================
// 8. GeneralBackwardTransferEngine
// ===========================================================================

TEST(PlasmaAdvancedDomains, GeneralBackwardTransferEngine) {
  const char *ir = R"IR(
    define i32 @backward_ops(i8 %x8, i8 %y8, i32 %x32, i32 %y32) {
    entry:
      %add8 = add i8 %x8, 5
      %sub8 = sub i8 %x8, 3
      %mul8 = mul i8 %x8, 3
      %udiv8 = udiv i8 %x8, 4
      %and8 = and i8 %x8, 15
      %or8 = or i8 %x8, 15
      %xor8 = xor i8 %x8, 5
      %shl8 = shl i8 %x8, 2
      %lshr8 = lshr i8 %x8, 2

      %add32 = add nsw i32 %x32, 7
      %sub32 = sub nsw i32 %x32, 4
      %mul32 = mul nsw i32 %x32, 3
      %udiv32 = udiv i32 %x32, 4
      %shl32 = shl nsw i32 %x32, 2
      %lshr32 = lshr i32 %x32, 2

      %zext32 = zext i8 %x8 to i32
      %sext32 = sext i8 %x8 to i32
      %trunc8 = trunc i32 %x32 to i8

      %gt0 = icmp sgt i32 %y32, 0
      %sel = select i1 %gt0, i32 10, i32 20
      br label %chain

    chain:
      %t1 = add nsw i32 %x32, 3
      %t2 = shl nsw i32 %t1, 1
      %t3 = add nsw i32 %t2, 4
      br label %exit

    exit:
      ret i32 %t3
    }
  )IR";

  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, ir, "BackwardOps");
  Function *F = getFunctionChecked(*M, "backward_ops");

  const Value *x8 = findArgByName(*F, "x8");
  const Value *x32 = findArgByName(*F, "x32");
  const Value *y32 = findArgByName(*F, "y32");
  const auto *add8 = cast<BinaryOperator>(findInstByName(*F, "add8"));
  const auto *sub8 = cast<BinaryOperator>(findInstByName(*F, "sub8"));
  const auto *mul8 = cast<BinaryOperator>(findInstByName(*F, "mul8"));
  const auto *udiv8 = cast<BinaryOperator>(findInstByName(*F, "udiv8"));
  const auto *and8 = cast<BinaryOperator>(findInstByName(*F, "and8"));
  const auto *or8 = cast<BinaryOperator>(findInstByName(*F, "or8"));
  const auto *xor8 = cast<BinaryOperator>(findInstByName(*F, "xor8"));
  const auto *shl8 = cast<BinaryOperator>(findInstByName(*F, "shl8"));
  const auto *lshr8 = cast<BinaryOperator>(findInstByName(*F, "lshr8"));
  const auto *add32 = cast<BinaryOperator>(findInstByName(*F, "add32"));
  const auto *sub32 = cast<BinaryOperator>(findInstByName(*F, "sub32"));
  const auto *mul32 = cast<BinaryOperator>(findInstByName(*F, "mul32"));
  const auto *udiv32 = cast<BinaryOperator>(findInstByName(*F, "udiv32"));
  const auto *shl32 = cast<BinaryOperator>(findInstByName(*F, "shl32"));
  const auto *lshr32 = cast<BinaryOperator>(findInstByName(*F, "lshr32"));
  const auto *zext32 = cast<CastInst>(findInstByName(*F, "zext32"));
  const auto *sext32 = cast<CastInst>(findInstByName(*F, "sext32"));
  const auto *trunc8 = cast<CastInst>(findInstByName(*F, "trunc8"));
  const auto *sel = cast<SelectInst>(findInstByName(*F, "sel"));
  const Value *t3 = findInstByName(*F, "t3");
  BasicBlock *chainBB = findBlockByName(*F, "chain");
  BasicBlock *exitBB = findBlockByName(*F, "exit");

  // --- A. SplitWrappedIntervalDomain: all 9 binary ops + casts + select ---
  {
    SplitWrappedIntervalDomain swDom;
    NumericDomain<SplitWrappedIntervalDomain> numSW(swDom);

    // Add: x8 + 5 == 2 (mod 256) => x8 == 253
    {
      auto post = swDom.top();
      post.set(add8, SplitWrappedInterval::point(2, 8));
      auto pre = numSW.backwardApply(*add8, swDom.top(), post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::point(253, 8));
    }
    // Sub: x8 - 3 == 10 => x8 == 13
    {
      auto post = swDom.top();
      post.set(sub8, SplitWrappedInterval::point(10, 8));
      auto pre = numSW.backwardApply(*sub8, swDom.top(), post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::point(13, 8));
    }
    // Mul (odd factor mod 2^8): 3 * x8 == 1 (mod 256) => x8 == 171 (3*171=513)
    {
      auto post = swDom.top();
      post.set(mul8, SplitWrappedInterval::point(1, 8));
      auto pre = numSW.backwardApply(*mul8, swDom.top(), post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::point(171, 8));
    }
    // UDiv: x8 udiv 4 == 3 => x8 in [12, 15]
    {
      auto post = swDom.top();
      post.set(udiv8, SplitWrappedInterval::point(3, 8));
      auto pre = numSW.backwardApply(*udiv8, swDom.top(), post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::fromUnsignedRange(12, 15, 8));
    }
    // And: (x8 & 15) == 5 with x8 in [0, 10] => x8 == 5
    {
      auto preIn = swDom.top();
      preIn.set(x8, SplitWrappedInterval::fromUnsignedRange(0, 10, 8));
      auto post = swDom.top();
      post.set(and8, SplitWrappedInterval::point(5, 8));
      auto pre = numSW.backwardApply(*and8, preIn, post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::point(5, 8));
    }
    // Or: (x8 | 15) == 31 => upper 4 bits of x8 are 0001 => x8 in [16, 31]
    {
      auto post = swDom.top();
      post.set(or8, SplitWrappedInterval::point(31, 8));
      auto pre = numSW.backwardApply(*or8, swDom.top(), post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::fromUnsignedRange(16, 31, 8));
    }
    // Xor: (x8 ^ 5) == 12 => x8 == 9
    {
      auto post = swDom.top();
      post.set(xor8, SplitWrappedInterval::point(12, 8));
      auto pre = numSW.backwardApply(*xor8, swDom.top(), post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::point(9, 8));
    }
    // Shl: (x8 << 2) == 20 with x8 in [0, 63] => x8 == 5
    {
      auto preIn = swDom.top();
      preIn.set(x8, SplitWrappedInterval::fromUnsignedRange(0, 63, 8));
      auto post = swDom.top();
      post.set(shl8, SplitWrappedInterval::point(20, 8));
      auto pre = numSW.backwardApply(*shl8, preIn, post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::point(5, 8));
    }
    // LShr: (x8 >> 2) == 3 => x8 in [12, 15]
    {
      auto post = swDom.top();
      post.set(lshr8, SplitWrappedInterval::point(3, 8));
      auto pre = numSW.backwardApply(*lshr8, swDom.top(), post);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(pre, x8),
                SplitWrappedInterval::fromUnsignedRange(12, 15, 8));
    }
    // Casts: ZExt, SExt, Trunc
    {
      auto postZ = swDom.top();
      postZ.set(zext32, SplitWrappedInterval::fromUnsignedRange(0, 10, 32));
      auto preZ = numSW.backwardCast(*zext32, swDom.top(), postZ);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(preZ, x8),
                SplitWrappedInterval::fromUnsignedRange(0, 10, 8));

      auto postZBad = swDom.top();
      postZBad.set(zext32, SplitWrappedInterval::point(300, 32));
      EXPECT_TRUE(
          swDom.isBottom(numSW.backwardCast(*zext32, swDom.top(), postZBad)));

      auto postS = swDom.top();
      postS.set(sext32, SplitWrappedInterval::fromSignedRange(-5, 5, 32));
      auto preS = numSW.backwardCast(*sext32, swDom.top(), postS);
      EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(preS, x8),
                SplitWrappedInterval::fromSignedRange(-5, 5, 8));

      auto postSBad = swDom.top();
      postSBad.set(sext32, SplitWrappedInterval::point(200, 32));
      EXPECT_TRUE(
          swDom.isBottom(numSW.backwardCast(*sext32, swDom.top(), postSBad)));
    }
    // Select: sel == 10 forces %gt0 == true => %y32 >= 1
    {
      auto postSel = swDom.top();
      postSel.set(sel, SplitWrappedInterval::point(10, 32));
      auto preSel = numSW.backwardSelect(*sel, swDom.top(), postSel);
      ASSERT_FALSE(swDom.isBottom(preSel));
      const Interval yIv = SplitWrappedIntervalDomain::queryInterval(preSel, y32);
      ASSERT_TRUE(yIv.lo.has_value());
      EXPECT_GE(*yIv.lo, 1);
    }
  }

  // --- B. KnownBitsDomain: Add, Sub, Mul (odd), UDiv, And, Or, Xor, Shl, LShr, Trunc ---
  {
    KnownBitsDomain kbDom;
    BackwardTransfer<KnownBitsDomain> bwKB(kbDom);

    // Add: x8 + 5 == 12 => x8 == 7
    {
      auto post = kbDom.top();
      post.set(add8, KnownBitsValue::constant(12, 8));
      auto pre = bwKB.backwardApply(*add8, kbDom.top(), post);
      EXPECT_EQ(KnownBitsDomain::queryKnownBits(pre, x8),
                KnownBitsValue::constant(7, 8));
    }
    // Sub: x8 - 3 == 10 => x8 == 13
    {
      auto post = kbDom.top();
      post.set(sub8, KnownBitsValue::constant(10, 8));
      auto pre = bwKB.backwardApply(*sub8, kbDom.top(), post);
      EXPECT_EQ(KnownBitsDomain::queryKnownBits(pre, x8),
                KnownBitsValue::constant(13, 8));
    }
    // Mul odd factor: 3 * x8 == 1 (mod 256) => x8 == 171
    {
      auto post = kbDom.top();
      post.set(mul8, KnownBitsValue::constant(1, 8));
      auto pre = bwKB.backwardApply(*mul8, kbDom.top(), post);
      EXPECT_EQ(KnownBitsDomain::queryKnownBits(pre, x8),
                KnownBitsValue::constant(171, 8));
    }
    // UDiv: x8 udiv 4 == 3 => x8 in [12, 15] => upper 6 bits 000011xx
    {
      auto post = kbDom.top();
      post.set(udiv8, KnownBitsValue::constant(3, 8));
      auto pre = bwKB.backwardApply(*udiv8, kbDom.top(), post);
      const auto kb = KnownBitsDomain::queryKnownBits(pre, x8);
      EXPECT_EQ(kb.knownOne().getZExtValue(), 0x0Cu);
      EXPECT_EQ(kb.knownZero().getZExtValue(), 0xF0u);
    }
    // And / Or / Xor / Shl / LShr
    {
      auto postAnd = kbDom.top();
      postAnd.set(and8, KnownBitsValue::constant(5, 8));
      auto preAnd = bwKB.backwardApply(*and8, kbDom.top(), postAnd);
      const auto kbAnd = KnownBitsDomain::queryKnownBits(preAnd, x8);
      EXPECT_EQ(kbAnd.knownOne().getZExtValue() & 0xFu, 5u);
      EXPECT_EQ(kbAnd.knownZero().getZExtValue() & 0xFu, 10u);

      auto postOr = kbDom.top();
      postOr.set(or8, KnownBitsValue::constant(0x3F, 8));
      auto preOr = bwKB.backwardApply(*or8, kbDom.top(), postOr);
      const auto kbOr = KnownBitsDomain::queryKnownBits(preOr, x8);
      EXPECT_EQ(kbOr.knownOne().getZExtValue() & 0xF0u, 0x30u);
      EXPECT_EQ(kbOr.knownZero().getZExtValue() & 0xF0u, 0xC0u);

      auto postXor = kbDom.top();
      postXor.set(xor8, KnownBitsValue::constant(12, 8));
      auto preXor = bwKB.backwardApply(*xor8, kbDom.top(), postXor);
      EXPECT_EQ(KnownBitsDomain::queryKnownBits(preXor, x8),
                KnownBitsValue::constant(9, 8));

      auto postShl = kbDom.top();
      postShl.set(shl8, KnownBitsValue::constant(20, 8));
      auto preShl = bwKB.backwardApply(*shl8, kbDom.top(), postShl);
      const auto kbShl = KnownBitsDomain::queryKnownBits(preShl, x8);
      EXPECT_EQ(kbShl.knownOne().getZExtValue() & 0x3Fu, 5u);
      EXPECT_EQ(kbShl.knownZero().getZExtValue() & 0x3Fu, 0x3Au);

      auto postLShr = kbDom.top();
      postLShr.set(lshr8, KnownBitsValue::constant(3, 8));
      auto preLShr = bwKB.backwardApply(*lshr8, kbDom.top(), postLShr);
      const auto kbLShr = KnownBitsDomain::queryKnownBits(preLShr, x8);
      EXPECT_EQ(kbLShr.knownOne().getZExtValue(), 0x0Cu);
      EXPECT_EQ(kbLShr.knownZero().getZExtValue(), 0xF0u);
    }
    // Trunc: trunc i32 %x32 to i8 == 5 => low 8 bits of %x32 are 00000101
    {
      auto postTr = kbDom.top();
      postTr.set(trunc8, KnownBitsValue::constant(5, 8));
      auto preTr = bwKB.backwardCast(*trunc8, kbDom.top(), postTr);
      const auto kbTr = KnownBitsDomain::queryKnownBits(preTr, x32);
      EXPECT_EQ(kbTr.knownOne().getZExtValue() & 0xFFu, 5u);
      EXPECT_EQ(kbTr.knownZero().getZExtValue() & 0xFFu, 0xFAu);
    }
  }

  // --- C. CongruenceDomain: Add, Sub, Mul (odd), Shl ---
  {
    CongruenceDomain cgDom;
    NumericDomain<CongruenceDomain> numCG(cgDom);

    auto postAdd = cgDom.top();
    postAdd.set(add32, Congruence::constant(19));
    auto preAdd = numCG.backwardApply(*add32, cgDom.top(), postAdd);
    EXPECT_EQ(CongruenceDomain::queryCongruence(preAdd, x32),
              Congruence::constant(12));

    auto postMul = cgDom.top();
    postMul.set(mul8, Congruence::constant(1));
    auto preMul = numCG.backwardApply(*mul8, cgDom.top(), postMul);
    const auto cgMul = CongruenceDomain::queryCongruence(preMul, x8);
    EXPECT_FALSE(cgMul.isBottom());
    EXPECT_TRUE(cgMul.contains(-85)); // 171 signed as i8 is -85

    auto postShl = cgDom.top();
    postShl.set(shl32, Congruence::constant(20));
    auto preShl = numCG.backwardApply(*shl32, cgDom.top(), postShl);
    EXPECT_EQ(CongruenceDomain::queryCongruence(preShl, x32),
              Congruence::constant(5));
  }

  // --- D. IntervalDomain & OctagonDomain: binary ops + multi-inst backwardPost ---
  {
    IntervalDomain ivDom;
    NumericDomain<IntervalDomain> numIv(ivDom);

    auto postSub = ivDom.top();
    postSub.set(sub32, mkIv(6, 10));
    auto preSub = numIv.backwardApply(*sub32, ivDom.top(), postSub);
    EXPECT_EQ(IntervalDomain::queryInterval(preSub, x32), mkIv(10, 14));

    auto postMul = ivDom.top();
    postMul.set(mul32, mkIv(9, 15));
    auto preMul = numIv.backwardApply(*mul32, ivDom.top(), postMul);
    EXPECT_EQ(IntervalDomain::queryInterval(preMul, x32), mkIv(3, 5));

    auto postUDiv = ivDom.top();
    postUDiv.set(udiv32, Interval::point(3));
    auto preInPos = ivDom.top();
    preInPos.set(x32, mkIv(0, 100));
    auto preUDiv = numIv.backwardApply(*udiv32, preInPos, postUDiv);
    EXPECT_EQ(IntervalDomain::queryInterval(preUDiv, x32), mkIv(12, 15));

    auto postLShr = ivDom.top();
    postLShr.set(lshr32, Interval::point(3));
    auto preLShr = numIv.backwardApply(*lshr32, preInPos, postLShr);
    EXPECT_EQ(IntervalDomain::queryInterval(preLShr, x32), mkIv(12, 15));

    // Multi-instruction backwardPost on chain: t1 = x32 + 3; t2 = t1 << 1; t3 = t2 + 4.
    // Post: t3 == 20 => t2 == 16 => t1 == 8 => x32 == 5.
    auto postChain = ivDom.top();
    postChain.set(t3, Interval::point(20));
    auto preChainIv = numIv.backwardPost(
        Transition::makeEdge(0, chainBB, exitBB), preInPos, postChain);
    EXPECT_EQ(IntervalDomain::queryInterval(preChainIv, x32),
              Interval::point(5));

    // OctagonDomain backwardApply + multi-instruction backwardPost.
    OctagonDomain octDom;
    NumericDomain<OctagonDomain> numOct(octDom);

    auto octPre = octDom.top();
    OctagonDomain::refineInterval(octPre, x32, mkIv(0, 100));
    auto octPost = octDom.top();
    OctagonDomain::refineInterval(octPost, t3, Interval::point(20));
    auto octChainPre = numOct.backwardPost(
        Transition::makeEdge(0, chainBB, exitBB), octPre, octPost);
    ASSERT_FALSE(octDom.isBottom(octChainPre));
    EXPECT_EQ(OctagonDomain::queryInterval(octChainPre, x32),
              Interval::point(5));

    // SplitWrappedIntervalDomain multi-instruction backwardPost as well.
    SplitWrappedIntervalDomain swDom;
    NumericDomain<SplitWrappedIntervalDomain> numSW(swDom);
    auto swPre = swDom.top();
    swPre.set(x32, SplitWrappedInterval::fromSignedRange(0, 100, 32));
    auto swPost = swDom.top();
    swPost.set(t3, SplitWrappedInterval::point(20, 32));
    auto swChainPre = numSW.backwardPost(
        Transition::makeEdge(0, chainBB, exitBB), swPre, swPost);
    EXPECT_EQ(SplitWrappedIntervalDomain::querySplitWrapped(swChainPre, x32),
              SplitWrappedInterval::point(5, 32));
  }
}

// ===========================================================================
// 9. PropertyCheckerEndToEndWithNewDomains
// ===========================================================================

TEST(PlasmaAdvancedDomains, PropertyCheckerEndToEndWithNewDomains) {
  // --- Part A: Safe/Warning DivByZero & Safe/Unreachable Assertion across all 7 domains ---
  {
    const char *ir = R"IR(
      declare void @__VERIFIER_assert(i32)
      declare void @__assert_fail(i8*, i8*, i32, i8*) noreturn

      define i32 @prop_new_domains(i32 %x, i32 %y) {
      entry:
        %is_pos = icmp sgt i32 %x, 0
        br i1 %is_pos, label %pos_bb, label %check_neg

      pos_bb:
        %z = zext i1 %is_pos to i32
        call void @__VERIFIER_assert(i32 %z)
        %safe_div = sdiv i32 100, %x
        %warn_div = sdiv i32 100, %y
        %sum = add i32 %safe_div, %warn_div
        ret i32 %sum

      check_neg:
        %is_neg = icmp slt i32 %x, 0
        br i1 %is_neg, label %neg_bb, label %ok_exit

      neg_bb:
        %gt5 = icmp sgt i32 %x, 5
        br i1 %gt5, label %impossible, label %ok_exit

      impossible:
        call void @__assert_fail(i8* null, i8* null, i32 1, i8* null)
        unreachable

      ok_exit:
        ret i32 0
      }
    )IR";

    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "PropNewDomains");
    Function *F = getFunctionChecked(*M, "prop_new_domains");
    const PropertyKind props[] = {PropertyKind::Assertion,
                                  PropertyKind::DivisionByZero};

    const char *domains[] = {
        "SplitWrapped",       "KnownBits",     "SplitWrappedKnownBits",
        "PackedOctagon",      "OctagonSplitWrapped", "Sign",
        "TermSplitWrapped",
    };

    for (const char *domName : domains) {
      PlasmaPropertyOptions opt;
      opt.abstractDomain = domName;
      PropertyCheckReport rep = analyzeFunctionProperties(*M, *F, props, opt);

      const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
      EXPECT_EQ(ac.safe, 1u) << domName;
      EXPECT_EQ(ac.error, 0u) << domName;
      EXPECT_EQ(ac.unreachable, 1u) << domName;

      const auto &dc = rep.byProperty.at(PropertyKind::DivisionByZero);
      EXPECT_EQ(dc.safe, 1u) << domName;
      EXPECT_EQ(dc.warning, 1u) << domName;
      EXPECT_EQ(dc.error, 0u) << domName;
    }
  }

  // --- Part B: Loop widening thresholds & narrowWithThresholds (Regex + WTO) ---
  {
    const char *ir = R"IR(
      declare void @__VERIFIER_assert(i32)

      define i32 @threshold_narrow_loop() {
      entry:
        br label %header

      header:
        %i = phi i32 [ 0, %entry ], [ %next, %body ]
        %cond = icmp slt i32 %i, 100
        br i1 %cond, label %body, label %exit

      body:
        %next = add nsw i32 %i, 1
        br label %header

      exit:
        %ok = icmp eq i32 %i, 100
        %ok32 = zext i1 %ok to i32
        call void @__VERIFIER_assert(i32 %ok32)
        ret i32 %i
      }
    )IR";

    LLVMContext ctx;
    auto M = parseModuleChecked(ctx, ir, "ThresholdNarrowLoop");
    Function *F = getFunctionChecked(*M, "threshold_narrow_loop");
    const Value *iVal = findInstByName(*F, "i");
    BasicBlock *exitBB = findBlockByName(*F, "exit");
    ASSERT_NE(iVal, nullptr);
    ASSERT_NE(exitBB, nullptr);

    for (PlasmaEngineKind engine : {PlasmaEngineKind::Regex, PlasmaEngineKind::Wto}) {
      PlasmaOptions opts;
      opts.engine = engine;
      opts.loopWidenDelay = 1;
      opts.enableNarrowing = true;
      opts.narrowingIterations = 2;
      opts.useLoopThresholds = true;

      SplitWrappedIntervalDomain swDom;
      auto swExit = analyzeTo(*F, *exitBB, swDom.top(), swDom, opts);
      ASSERT_FALSE(swDom.isBottom(swExit));
      EXPECT_EQ(SplitWrappedIntervalDomain::queryInterval(swExit, iVal),
                Interval::point(100));

      PackedOctagonDomain poDom;
      auto poExit = analyzeTo(*F, *exitBB, poDom.top(), poDom, opts);
      ASSERT_FALSE(poDom.isBottom(poExit));
      EXPECT_EQ(PackedOctagonDomain::queryInterval(poExit, iVal),
                Interval::point(100));

      // End-to-end PropertyChecker loop assertion proof with threshold narrowing.
      const PropertyKind props[] = {PropertyKind::Assertion};
      for (const char *domName :
           {"SplitWrapped", "PackedOctagon", "OctagonSplitWrapped"}) {
        PlasmaPropertyOptions pOpt;
        pOpt.abstractDomain = domName;
        pOpt.engine = engine;
        pOpt.loopWidenDelay = 1;
        pOpt.enableNarrowing = true;
        pOpt.narrowingIterations = 2;
        pOpt.useLoopThresholds = true;
        PropertyCheckReport rep =
            analyzeFunctionProperties(*M, *F, props, pOpt);
        const auto &ac = rep.byProperty.at(PropertyKind::Assertion);
        EXPECT_EQ(ac.safe, 1u) << domName;
        EXPECT_EQ(ac.warning, 0u) << domName;
        EXPECT_EQ(ac.error, 0u) << domName;
      }
    }
  }
}

TEST(PlasmaAdvancedDomains,
     PartitioningExplicitPriorityCoalesceAndUninitializedSliceCap) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    define void @f(i32 %a, i32 %b, i32 %c) {
      ret void
    }
  )IR",
                              "PartAndUninit");
  auto *F = M->getFunction("f");
  const Value *va = F->getArg(0);
  const Value *vb = F->getArg(1);
  const Value *vc = F->getArg(2);

  // 1. PartitionKey::withBindingPreferring preserves explicit partition vars
  // over higher-numbered non-explicit bindings when hitting maxKeyVars.
  IntervalDomain idom;
  PartitioningDomain<Transition, IntervalDomain> pdom(
      idom, /*maxPartitions=*/2, /*autoPartition=*/true, /*maxKeyVars=*/2);
  EXPECT_EQ(pdom.maxPartitions(), 2u);
  EXPECT_EQ(pdom.maxKeyVars(), 2u);
  pdom.addPartitionVar(vc);

  PartitionKey key;
  key = key.withBindingPreferring(vc, 1, pdom.maxKeyVars(), pdom.partitionVars());
  key = key.withBindingPreferring(va, 0, pdom.maxKeyVars(), pdom.partitionVars());
  key = key.withBindingPreferring(vb, 0, pdom.maxKeyVars(), pdom.partitionVars());
  EXPECT_EQ(key.size(), 2u);
  EXPECT_EQ(key.get(vc), std::optional<int64_t>(1));

  // Identical base states coalesce first when partition count exceeds maxPartitions.
  IntervalState stSame = idom.top();
  stSame.set(va, {1, 5, false});
  IntervalState stOther = idom.top();
  stOther.set(va, {10, 20, false});
  PartitionKey k1, k2, k3;
  k1 = k1.withBinding(va, 1, 2);
  k2 = k2.withBinding(va, 2, 2);
  k3 = k3.withBinding(vc, 1, 2);
  auto joined = pdom.join(pdom.join(pdom.lift(stSame, k1), pdom.lift(stSame, k2)),
                          pdom.lift(stOther, k3));
  EXPECT_LE(joined.size(), 2u);
  // k1 and k2 (both stSame) should coalesce cleanly, retaining [1, 5] and [10, 20] separately.
  bool foundSame = false;
  bool foundOther = false;
  for (const auto &kv : joined.partitions()) {
    const Interval iv = IntervalDomain::queryInterval(kv.second, va);
    if (iv == (Interval{1, 5, false}))
      foundSame = true;
    else if (iv == (Interval{10, 20, false}))
      foundOther = true;
  }
  EXPECT_TRUE(foundSame);
  EXPECT_TRUE(foundOther);

  // 2. UninitializedDomain RegionInitState preserves up to 256 slices by default
  // and soundly coarsens when passed a smaller explicit maxSlices cap.
  RegionInitState rstate;
  EXPECT_EQ(RegionInitState::kMaxSlices, 256u);
  for (int64_t i = 0; i < 100; ++i) {
    rstate.slices.push_back(
        ByteRangeSlice{i * 4, i * 4 + 2, UninitializedValue::initialized()});
  }
  rstate.normalize();
  EXPECT_EQ(rstate.slices.size(), 100u);

  RegionInitState capped = rstate;
  capped.normalize(/*maxSlices=*/32);
  EXPECT_LE(capped.slices.size(), 32u);
}

} // namespace
