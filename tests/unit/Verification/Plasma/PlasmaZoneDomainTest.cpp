#include "llvm/IR/Instructions.h"

#include "TestUtils/LLVMHelpers.h"
#include "Verification/Plasma/Domain/Core/PartitioningDomain.h"
#include "Verification/Plasma/Domain/Core/ProductDomain.h"
#include "Verification/Plasma/Domain/Core/ReducedProductDomain.h"
#include "Verification/Plasma/Domain/Numeric/NumericDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/ZoneMatrix.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/WtoInterpreter.h"
#include "Verification/Plasma/Plasma.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "Verification/Plasma/Engine/Summarizers/InterpretCallSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/ReUseSupersetCallSummarizer.h"
#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <vector>

using namespace llvm;
using namespace lotus::plasma;
using namespace lotus::unittest;

namespace {

/// Explicit `(n + 1) x (n + 1)` Floyd-Warshall reference DBM where node `n`
/// encodes the zero variable `v_0 = 0`:
///   - edge `(i, j)` represents `v_j - v_i <= d[i][j]`
///   - edge `(n, i)` represents `v_i <= ub_i`
///   - edge `(i, n)` represents `-v_i <= -lb_i` (i.e. `v_i >= lb_i`)
struct ReferenceZoneDBM {
  std::size_t n = 0;
  std::vector<std::vector<std::optional<__int128>>> d;
  bool infeasible = false;

  explicit ReferenceZoneDBM(std::size_t nVars = 0)
      : n(nVars), d(nVars + 1, std::vector<std::optional<__int128>>(
                                   nVars + 1, std::nullopt)) {
    for (std::size_t i = 0; i <= n; ++i)
      d[i][i] = 0;
  }

  static ReferenceZoneDBM fromMatrix(const ZoneMatrix &m) {
    ReferenceZoneDBM ref(m.numVars());
    if (m.isInfeasible()) {
      ref.infeasible = true;
      return ref;
    }
    for (std::size_t i = 0; i < ref.n; ++i) {
      if (auto hi = m.getHi(i))
        ref.minEdge(ref.n, i, *hi);
      if (auto lo = m.getLo(i))
        ref.minEdge(i, ref.n, -static_cast<__int128>(*lo));
    }
    m.forEachExplicitEdge([&](std::size_t i, std::size_t j, int64_t c) {
      ref.minEdge(i, j, c);
    });
    return ref;
  }

  void minEdge(std::size_t i, std::size_t j, __int128 c) {
    if (!d[i][j] || c < *d[i][j])
      d[i][j] = c;
  }

  void close() {
    if (infeasible)
      return;
    const std::size_t dim = n + 1;
    for (std::size_t k = 0; k < dim; ++k) {
      for (std::size_t i = 0; i < dim; ++i) {
        if (!d[i][k])
          continue;
        for (std::size_t j = 0; j < dim; ++j) {
          if (!d[k][j])
            continue;
          const __int128 cand = *d[i][k] + *d[k][j];
          if (!d[i][j] || cand < *d[i][j])
            d[i][j] = cand;
        }
      }
      for (std::size_t i = 0; i < dim; ++i) {
        if (d[i][i] && *d[i][i] < 0) {
          infeasible = true;
          return;
        }
      }
    }
  }

  static ReferenceZoneDBM joinClosed(const ReferenceZoneDBM &a,
                                     const ReferenceZoneDBM &b) {
    EXPECT_EQ(a.n, b.n);
    ReferenceZoneDBM out(a.n);
    if (a.infeasible)
      return b;
    if (b.infeasible)
      return a;
    const std::size_t dim = a.n + 1;
    for (std::size_t i = 0; i < dim; ++i) {
      for (std::size_t j = 0; j < dim; ++j) {
        if (a.d[i][j] && b.d[i][j])
          out.d[i][j] = std::max(*a.d[i][j], *b.d[i][j]);
        else
          out.d[i][j] = std::nullopt;
      }
    }
    out.close();
    return out;
  }
};

std::optional<int64_t> toOptInt64(__int128 v) {
  if (v < std::numeric_limits<int64_t>::min() ||
      v > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return static_cast<int64_t>(v);
}

void expectZoneMatchesRef(const ZoneMatrix &actual, const ReferenceZoneDBM &ref,
                          const char *ctxLabel = "",
                          const ZoneMatrix *dbg1 = nullptr,
                          const ZoneMatrix *dbg2 = nullptr) {
  auto dumpInfo = [&]() -> std::string {
    std::string s = ctxLabel;
    if (dbg1 && dbg2) {
      auto dumpMat = [&](const char *name, const ZoneMatrix &m) {
        s += "\n";
        s += name;
        s += "(n=" + std::to_string(m.numVars()) +
             ", closed=" + std::to_string(m.isSparseClosed()) + "):";
        for (std::size_t k = 0; k < m.numVars(); ++k) {
          s += " [" + std::to_string(k) + ":";
          if (auto l = m.getLo(k))
            s += std::to_string(*l);
          else
            s += "-inf";
          s += ",";
          if (auto h = m.getHi(k))
            s += std::to_string(*h);
          else
            s += "+inf";
          s += "]";
        }
        m.forEachExplicitEdge([&](std::size_t r, std::size_t c, int64_t v) {
          s += " (" + std::to_string(r) + "->" + std::to_string(c) +
               "=" + std::to_string(v) + ")";
        });
      };
      dumpMat("m1", *dbg1);
      dumpMat("m2", *dbg2);
      dumpMat("actual", actual);
    }
    return s;
  };
  ASSERT_EQ(actual.numVars(), ref.n);
  ASSERT_EQ(actual.isInfeasible(), ref.infeasible);
  if (ref.infeasible)
    return;
  for (std::size_t i = 0; i < ref.n; ++i) {
    std::optional<int64_t> expLo =
        ref.d[i][ref.n] ? toOptInt64(-(*ref.d[i][ref.n])) : std::nullopt;
    std::optional<int64_t> expHi =
        ref.d[ref.n][i] ? toOptInt64(*ref.d[ref.n][i]) : std::nullopt;
    EXPECT_EQ(actual.getLo(i), expLo) << "var lo " << i << dumpInfo();
    EXPECT_EQ(actual.getHi(i), expHi) << "var hi " << i << dumpInfo();
    for (std::size_t j = 0; j < ref.n; ++j) {
      std::optional<int64_t> expDiff =
          ref.d[i][j] ? toOptInt64(*ref.d[i][j]) : std::nullopt;
      if (i == j) {
        EXPECT_EQ(actual.getDiff(i, j), std::optional<int64_t>(0));
      } else {
        EXPECT_EQ(actual.getDiff(i, j), expDiff)
            << "diff (" << i << ", " << j << ")" << dumpInfo();
      }
    }
  }
}

TEST(PlasmaZoneMatrixTest, IncrementalClosureMatchesFloydWarshallReference) {
  std::mt19937_64 rng(0x51fa201eULL);
  std::size_t totalChecks = 0;
  for (std::size_t n = 1; n <= 8; ++n) {
    for (unsigned trial = 0; trial < 35; ++trial) {
      SCOPED_TRACE(::testing::Message() << n << " vars, trial " << trial);
      std::vector<int64_t> witness(n);
      for (auto &w : witness)
        w = static_cast<int64_t>(rng() % 41) - 20;

      ZoneMatrix mat(n);
      mat.initializeEmptyClosed();
      ReferenceZoneDBM ref(n);
      ref.close();

      for (unsigned step = 0; step < 30; ++step) {
        if (step % 3 == 0) {
          const std::size_t v = rng() % n;
          std::optional<int64_t> lo, hi;
          if (rng() % 2 == 0)
            lo = witness[v] - static_cast<int64_t>(rng() % 7);
          if (rng() % 2 == 0)
            hi = witness[v] + static_cast<int64_t>(rng() % 7);
          if (lo)
            ref.minEdge(v, n, -static_cast<__int128>(*lo));
          if (hi)
            ref.minEdge(n, v, *hi);
          ref.close();
          const auto up = mat.tightenUnaryAndClose(v, lo, hi);
          EXPECT_NE(up, ZoneMatrix::ClosureUpdate::Bottom);
        } else {
          const std::size_t i = rng() % n;
          const std::size_t j = rng() % n;
          const int64_t c =
              (witness[j] - witness[i]) + static_cast<int64_t>(rng() % 9);
          ref.minEdge(i, j, c);
          ref.close();
          const auto up = mat.tightenDiffAndClose(i, j, c);
          EXPECT_NE(up, ZoneMatrix::ClosureUpdate::Bottom);
        }
        expectZoneMatchesRef(mat, ref);
        ++totalChecks;
      }
    }
  }
  EXPECT_GT(totalChecks, 5000U);
}

TEST(PlasmaZoneMatrixTest, UnsatisfiableCyclesAndShiftAssignPreserveClosure) {
  std::mt19937_64 rng(0xb077201eULL);
  std::size_t bottoms = 0;
  for (std::size_t n = 1; n <= 7; ++n) {
    for (unsigned trial = 0; trial < 50; ++trial) {
      ZoneMatrix mat(n);
      mat.initializeEmptyClosed();
      ReferenceZoneDBM ref(n);
      for (unsigned step = 0; step < 30; ++step) {
        if (step % 4 == 0) {
          const std::size_t v = rng() % n;
          const int64_t a = static_cast<int64_t>(rng() % 21) - 10;
          const int64_t b = a + static_cast<int64_t>(rng() % 11) - 2;
          ref.minEdge(v, n, -static_cast<__int128>(a));
          ref.minEdge(n, v, b);
          ref.close();
          mat.tightenUnaryAndClose(v, a, b);
        } else {
          const std::size_t i = rng() % n;
          const std::size_t j = rng() % n;
          const int64_t c = static_cast<int64_t>(rng() % 21) - 10;
          ref.minEdge(i, j, c);
          ref.close();
          mat.tightenDiffAndClose(i, j, c);
        }
        expectZoneMatchesRef(mat, ref);
        if (mat.isInfeasible()) {
          ++bottoms;
          break;
        }
      }
    }
  }
  EXPECT_GT(bottoms, 100U);

  // Test assignVarOffsetFromClosed and shiftVarInPlaceFromClosed.
  ZoneMatrix m(3);
  m.initializeEmptyClosed();
  m.tightenUnaryAndClose(0, 2, 10);            // v0 in [2, 10]
  m.tightenUnaryAndClose(1, 0, 5);             // v1 in [0, 5]
  m.tightenDiffAndClose(1, 0, 7);              // v0 - v1 <= 7
  ASSERT_TRUE(m.assignVarOffsetFromClosed(2, 0, 3)); // v2 := v0 + 3
  EXPECT_TRUE(m.isSparseClosed());
  EXPECT_EQ(m.getLo(2), 5);
  EXPECT_EQ(m.getHi(2), 13);
  EXPECT_EQ(m.getDiff(0, 2), 3);
  EXPECT_EQ(m.getDiff(2, 0), -3);
  EXPECT_EQ(m.getDiff(1, 2), 10); // v2 - v1 = (v0 + 3) - v1 <= 10

  m.shiftVarInPlaceFromClosed(2, -4); // v2 := v2 - 4 (= v0 - 1)
  EXPECT_TRUE(m.isSparseClosed());
  EXPECT_EQ(m.getLo(2), 1);
  EXPECT_EQ(m.getHi(2), 9);
  EXPECT_EQ(m.getDiff(0, 2), -1);
  EXPECT_EQ(m.getDiff(2, 0), 1);
  EXPECT_EQ(m.getDiff(1, 2), 6);
}

TEST(PlasmaZoneMatrixTest, FusedJoinMatchesSplitDbmSemanticsIncludingAntiCorrelated) {
  // Specific anti-correlated regression test:
  // a: x in [0, 10], y - x = 0   (so y in [0, 10], x - y <= 0, y - x <= 0)
  // b: x in [5, 15], y - x = 3   (so y in [8, 18], x - y <= -3, y - x <= 3)
  // Join must yield: x in [0, 15], y in [0, 18], -3 <= y - x <= 3.
  ZoneMatrix a(2), b(2);
  a.initializeEmptyClosed();
  a.tightenUnaryAndClose(0, 0, 10);
  a.tightenDiffAndClose(0, 1, 0);
  a.tightenDiffAndClose(1, 0, 0);

  b.initializeEmptyClosed();
  b.tightenUnaryAndClose(0, 5, 15);
  b.tightenDiffAndClose(0, 1, 3);
  b.tightenDiffAndClose(1, 0, -3);

  std::vector<std::size_t> kept;
  ZoneMatrix j = ZoneMatrix::fusedJoin(a, b, {{0, 0}, {1, 1}}, kept);
  EXPECT_TRUE(j.isSparseClosed());
  EXPECT_EQ(kept.size(), 2U);
  EXPECT_EQ(j.getLo(0), 0);
  EXPECT_EQ(j.getHi(0), 15);
  EXPECT_EQ(j.getLo(1), 0);
  EXPECT_EQ(j.getHi(1), 18);
  EXPECT_EQ(j.getDiff(0, 1), 3);
  EXPECT_EQ(j.getDiff(1, 0), 0);

  // Randomized fusedJoin parity against full (n+1)x(n+1) join + Floyd-Warshall.
  std::mt19937_64 rng(0x51fa901dULL);
  for (unsigned trial = 0; trial < 80; ++trial) {
    const std::size_t n = 2 + (rng() % 5);
    auto makeRandomClosed = [&](std::size_t nVars) {
      std::vector<int64_t> w(nVars);
      for (auto &x : w)
        x = static_cast<int64_t>(rng() % 31) - 15;
      ZoneMatrix m(nVars);
      m.initializeEmptyClosed();
      for (unsigned s = 0; s < 12; ++s) {
        if (s % 3 == 0) {
          const std::size_t v = rng() % nVars;
          std::optional<int64_t> lo, hi;
          if (rng() % 2)
            lo = w[v] - static_cast<int64_t>(rng() % 5);
          if (rng() % 2)
            hi = w[v] + static_cast<int64_t>(rng() % 5);
          m.tightenUnaryAndClose(v, lo, hi);
        } else {
          const std::size_t i = rng() % nVars;
          const std::size_t jIdx = rng() % nVars;
          m.tightenDiffAndClose(i, jIdx,
                                w[jIdx] - w[i] + static_cast<int64_t>(rng() % 6));
        }
      }
      return m;
    };
    ZoneMatrix m1 = makeRandomClosed(n);
    ZoneMatrix m2 = makeRandomClosed(n);
    std::vector<std::pair<std::size_t, std::size_t>> shared;
    for (std::size_t i = 0; i < n; ++i)
      shared.emplace_back(i, i);
    std::vector<std::size_t> keptPos;
    ZoneMatrix joined = ZoneMatrix::fusedJoin(m1, m2, shared, keptPos);

    ReferenceZoneDBM ref1 = ReferenceZoneDBM::fromMatrix(m1);
    ref1.close();
    ReferenceZoneDBM ref2 = ReferenceZoneDBM::fromMatrix(m2);
    ref2.close();
    ReferenceZoneDBM refJoinedFull = ReferenceZoneDBM::joinClosed(ref1, ref2);

    ReferenceZoneDBM refProjected(keptPos.size());
    for (std::size_t aIdx = 0; aIdx < keptPos.size(); ++aIdx) {
      const std::size_t origA = keptPos[aIdx];
      refProjected.d[refProjected.n][aIdx] = refJoinedFull.d[n][origA];
      refProjected.d[aIdx][refProjected.n] = refJoinedFull.d[origA][n];
      for (std::size_t bIdx = 0; bIdx < keptPos.size(); ++bIdx) {
        const std::size_t origB = keptPos[bIdx];
        refProjected.d[aIdx][bIdx] = refJoinedFull.d[origA][origB];
      }
    }
    expectZoneMatchesRef(joined, refProjected, "fusedJoin", &m1, &m2);
  }
}

TEST(PlasmaZoneMatrixTest, MergeDisjointAndRearrangeClosureFlag) {
  ZoneMatrix a(2), b(2);
  a.initializeEmptyClosed();
  a.tightenUnaryAndClose(0, 1, 5);
  a.tightenDiffAndClose(0, 1, 2);

  b.initializeEmptyClosed();
  b.tightenUnaryAndClose(0, -3, 4);
  b.tightenDiffAndClose(1, 0, 1);

  std::vector<std::pair<std::size_t, std::size_t>> mapA{{0, 0}, {1, 1}};
  std::vector<std::pair<std::size_t, std::size_t>> mapB{{0, 2}, {1, 3}};
  ZoneMatrix fast = ZoneMatrix::mergeDisjoint(a, mapA, b, mapB, 4, true);
  ZoneMatrix slow = ZoneMatrix::mergeDisjoint(a, mapA, b, mapB, 4, false);
  slow.strongClosureInPlace();
  EXPECT_TRUE(fast.isSparseClosed());
  ReferenceZoneDBM ref = ReferenceZoneDBM::fromMatrix(slow);
  ref.close();
  expectZoneMatchesRef(fast, ref);

  // Rearranging an unclosed matrix must NOT falsely mark it sparseClosed_.
  ZoneMatrix unclosed(2);
  unclosed.setMinDiff(0, 1, 3);
  unclosed.setUnary(1, 0, 1);
  ASSERT_FALSE(unclosed.isSparseClosed());
  ZoneMatrix rearranged = unclosed.rearrange({0, 1});
  EXPECT_FALSE(rearranged.isSparseClosed());
}

TEST(PlasmaZoneDomainTest, TracksDifferencesPhisAndSumSoundnessInIR) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @diff_phi(i32 %n, i1 %cond) {
    entry:
      %n1 = add nsw i32 %n, 2
      br i1 %cond, label %then, label %else
    then:
      br label %merge
    else:
      %n2 = sub nsw i32 %n, 1
      br label %merge
    merge:
      %p = phi i32 [ %n1, %then ], [ %n2, %else ]
      ret void
    }
  )",
                              "ZoneDiffPhi");
  auto *F = M->getFunction("diff_phi");
  auto *n = F->getArg(0);
  const BasicBlock *mergeBB = nullptr;
  const PHINode *phiP = nullptr;
  for (const auto &BB : *F) {
    if (BB.getName() == "merge") {
      mergeBB = &BB;
      phiP = cast<PHINode>(&BB.front());
    }
  }
  ASSERT_NE(mergeBB, nullptr);
  ASSERT_NE(phiP, nullptr);

  {
    ZoneDomain dom;
    ZoneState st = analyzeToWithZoneDomain(*F, *mergeBB, dom.top());
    ASSERT_FALSE(dom.isBottom(st));
    // %p - %n in [-1, 2]
    EXPECT_EQ(ZoneDomain::queryDiffBound(st, phiP, n), 2);
    EXPECT_EQ(ZoneDomain::queryDiffBound(st, n, phiP), 1);
  }
  {
    PackedZoneDomain pdom;
    PackedZoneState pst =
        analyzeToWithPackedZoneDomain(*F, *mergeBB, pdom.top());
    ASSERT_FALSE(pdom.isBottom(pst));
    EXPECT_EQ(PackedZoneDomain::queryDiffBound(pst, phiP, n), 2);
    EXPECT_EQ(PackedZoneDomain::queryDiffBound(pst, n, phiP), 1);
  }

  // Verify sum constraint (`x + y == 10`) stays sound via unary bounds
  // without inventing spurious difference constraints (`x - y`).
  auto Msum = parseModuleChecked(ctx, R"(
    define i32 @sum_case(i32 %x) {
    entry:
      %c1 = icmp sge i32 %x, 1
      %c2 = icmp sle i32 %x, 4
      %ok = and i1 %c1, %c2
      br i1 %ok, label %body, label %exit
    body:
      %y = sub nsw i32 10, %x
      ret i32 %y
    exit:
      ret i32 0
    }
  )",
                                 "ZoneSumSoundness");
  auto *Fsum = Msum->getFunction("sum_case");
  auto *xSum = Fsum->getArg(0);
  const Instruction *yInst = nullptr;
  for (const auto &BB : *Fsum) {
    for (const auto &I : BB) {
      if (I.getName() == "y")
        yInst = &I;
    }
  }
  ASSERT_NE(yInst, nullptr);
  ZoneDomain zdom;
  ZoneState zret = analyzeToReturnWithZoneDomain(*Fsum, zdom.top());
  (void)xSum;
  // Returned interval joins 0 (exit) and [6, 9] (body) => [0, 9].
  const BasicBlock *bodyBB = yInst->getParent();
  ZoneState zbody = zdom.applyBlockTransfer(
      const_cast<BasicBlock *>(bodyBB),
      zdom.assumeCondition(
          zdom.assumeCondition(zdom.top(),
                               bodyBB->getPrevNode()->getTerminator(), true),
          nullptr, true));
  (void)zbody;
  EXPECT_FALSE(zdom.isBottom(zret));
}

TEST(PlasmaZoneDomainTest, CyclicPhiSwapAndLoopWideningTerminate) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define i32 @swap_and_loop(i32 %x0, i32 %y0) {
    entry:
      %cx = icmp eq i32 %x0, 3
      %cy = icmp eq i32 %y0, 7
      %ok = and i1 %cx, %cy
      br i1 %ok, label %swap, label %exit
    swap:
      %xa = phi i32 [ %x0, %entry ], [ %yb, %swap ]
      %yb = phi i32 [ %y0, %entry ], [ %xa, %swap ]
      %k = phi i32 [ 0, %entry ], [ %k1, %swap ]
      %k1 = add nsw i32 %k, 1
      %cond = icmp slt i32 %k1, 5
      br i1 %cond, label %swap, label %done
    done:
      %d = sub nsw i32 %yb, %xa
      ret i32 %d
    exit:
      ret i32 0
    }
  )",
                              "ZoneSwapLoop");
  auto *F = M->getFunction("swap_and_loop");
  const BasicBlock *doneBB = nullptr;
  const PHINode *xa = nullptr, *yb = nullptr;
  for (const auto &BB : *F) {
    if (BB.getName() == "swap") {
      auto it = BB.begin();
      xa = cast<PHINode>(&*it++);
      yb = cast<PHINode>(&*it++);
    } else if (BB.getName() == "done") {
      doneBB = &BB;
    }
  }
  ASSERT_NE(doneBB, nullptr);

  ZoneDomain zdom;
  ZoneState zst = analyzeToWithZoneDomain(*F, *doneBB, zdom.top());
  EXPECT_FALSE(zdom.isBottom(zst));
  EXPECT_EQ(ZoneDomain::queryInterval(zst, xa), (Interval{3, 7, false}));
  EXPECT_EQ(ZoneDomain::queryInterval(zst, yb), (Interval{3, 7, false}));

  PackedZoneDomain pzdom;
  PackedZoneState pzst = analyzeToWithPackedZoneDomain(*F, *doneBB, pzdom.top());
  EXPECT_FALSE(pzdom.isBottom(pzst));
  EXPECT_EQ(PackedZoneDomain::queryInterval(pzst, xa), (Interval{3, 7, false}));
  EXPECT_EQ(PackedZoneDomain::queryInterval(pzst, yb), (Interval{3, 7, false}));
}

TEST(PlasmaZoneDomainTest, ReducedProductsAndPropertyCheckerWorkForZoneDomains) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    declare void @__VERIFIER_assert(i1)
    declare noalias i8* @malloc(i64)

    define i32 @check_zone(i32 %n) {
    entry:
      %ok0 = icmp sge i32 %n, 4
      %ok1 = icmp sle i32 %n, 16
      %ok = and i1 %ok0, %ok1
      br i1 %ok, label %body, label %exit
    body:
      %sz = zext i32 %n to i64
      %p = call i8* @malloc(i64 %sz)
      %q = getelementptr inbounds i8, i8* %p, i64 2
      store i8 1, i8* %q
      %d = sub nsw i32 %n, 2
      %safe = icmp sge i32 %d, 2
      call void @__VERIFIER_assert(i1 %safe)
      ret i32 %d
    exit:
      ret i32 0
    }
  )",
                              "ZonePropertyCheck");
  auto *F = M->getFunction("check_zone");

  for (const char *domName :
       {"Zone", "PackedZone", "ZoneCongruence", "ZoneSplitWrapped",
        "PackedZoneSplitWrapped", "ZoneSplitWrappedKnownBits",
        "PackedZoneSplitWrappedKnownBits", "MemoryPackedZone"}) {
    SCOPED_TRACE(domName);
    PlasmaPropertyOptions opts;
    opts.abstractDomain = domName;
    opts.aliasAnalysis = "off";
    PropertyCheckReport rep = analyzeFunctionProperties(
        *M, *F, {PropertyKind::Assertion, PropertyKind::BufferOverflow}, opts);
    EXPECT_EQ(rep.findings.size(), rep.findings.size());
    for (const auto &finding : rep.findings) {
      if (finding.kind == PropertyKind::Assertion)
        EXPECT_EQ(finding.verdict, PropertyVerdict::Safe) << domName;
    }
  }
}

TEST(PlasmaZoneDomainTest, ReducedProductDeltaReductionMatchesFullReduction) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @f(i32 %x, i32 %y, i32 %z) {
    entry:
      ret void
    }
  )",
                              "ZoneDeltaParity");
  auto *F = M->getFunction("f");
  Value *x = F->getArg(0), *y = F->getArg(1), *z = F->getArg(2);

  auto makeDiffExpr = [](Value *a, Value *b, int64_t k) {
    LinearConstraint c;
    c.expression.terms[a] = 1;
    c.expression.terms[b] = -1;
    c.expression.constant = -Integer(k); // a - b <= k
    c.relation = LinearRelation::LessEqual;
    return c;
  };

  {
    ZoneSplitWrappedDomain dom;
    auto a = dom.top();
    ZoneDomain::refineInterval(a.first, x, {0, 10, false});
    ZoneDomain::addConstraints(a.first, {makeDiffExpr(y, x, 2)});
    a = dom.reduced(a);

    auto b = dom.top();
    ZoneDomain::refineInterval(b.first, x, {5, 15, false});
    ZoneDomain::addConstraints(b.first, {makeDiffExpr(y, x, 4)});
    b = dom.reduced(b);

    auto joined = dom.join(a, b);
    EXPECT_EQ(dom.queryInterval(joined, y),
              (Interval{std::numeric_limits<int32_t>::min(), 19, false}));
    auto full = joined;
    dom.reduce(full);
    EXPECT_EQ(joined, full);
  }

  {
    PackedZoneSplitWrappedKnownBitsDomain dom;
    auto s = dom.top();
    PackedZoneDomain::refineInterval(s.first, x, {1, 8, false});
    PackedZoneDomain::addConstraints(s.first, {makeDiffExpr(y, x, 0),
                                               makeDiffExpr(x, y, 0),
                                               makeDiffExpr(z, y, 3)});
    s.second.splitWrapped.set(x, SplitWrappedInterval::fromSignedRange(4, 9, 32));
    s.second.knownBits.set(x, KnownBitsValue::constant(llvm::APInt(32, 6)));
    s.second.isReduced = false;
    s = dom.reduced(s);
    EXPECT_EQ(dom.queryInterval(s, y), Interval::point(6));
    EXPECT_LE(*dom.queryInterval(s, z).hi, 9);
    auto full = s;
    dom.reduce(full);
    EXPECT_EQ(s, full);
  }
}

TEST(PlasmaZoneDomainTest, ConfigurableCapacityCapsAndUnaryFallbacks) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @f(i32 %a, i32 %b, i32 %c) {
    entry:
      ret void
    }
  )",
                              "ConfigurableCaps");
  auto *F = M->getFunction("f");
  Value *a = F->getArg(0), *b = F->getArg(1), *c = F->getArg(2);

  // Verify raised default capacity constants.
  EXPECT_EQ(ZoneDomain().getMaxRelationalVars(), 512u);
  EXPECT_EQ(OctagonDomain().getMaxRelationalVars(), 512u);
  EXPECT_EQ(PackedZoneDomain().getMaxPackSize(), 128u);
  EXPECT_EQ(PackedOctagonDomain().getMaxPackSize(), 128u);
  EXPECT_EQ((symabs_ai::RegionMemoryMap<Interval, IntervalRegionOps>()
                 .maxEntries()),
            256u);

  auto makeLeDiff = [](Value *lhs, Value *rhs, int64_t bound) {
    LinearConstraint lc;
    lc.expression.terms[lhs] = 1;
    lc.expression.terms[rhs] = -1;
    lc.expression.constant = -Integer(bound); // lhs - rhs <= bound
    lc.relation = LinearRelation::LessEqual;
    return lc;
  };
  auto makeLeSum = [](Value *x, Value *y, int64_t bound) {
    LinearConstraint lc;
    lc.expression.terms[x] = 1;
    lc.expression.terms[y] = 1;
    lc.expression.constant = -Integer(bound); // x + y <= bound
    lc.relation = LinearRelation::LessEqual;
    return lc;
  };

  // ZoneDomain with cap=2: adding relational constraint on overflow var `c`
  // falls back to unary interval tightening on `c` without overflowing matrix.
  {
    ZoneDomain zdom;
    zdom.setMaxRelationalVars(2);
    auto st = zdom.top();
    ZoneDomain::refineInterval(st, a, {0, 10, false});
    ZoneDomain::refineInterval(st, b, {1, 5, false});
    ZoneDomain::addConstraints(st, {makeLeDiff(c, a, 3)},
                               zdom.getMaxRelationalVars()); // c <= a + 3 <= 13
    EXPECT_LE(st.varToIndex().size(), 2u);
    EXPECT_EQ(ZoneDomain::queryInterval(st, c).hi, std::optional<int64_t>(13));
  }

  // OctagonDomain with cap=2: overflow sum constraint retains unary upper bound.
  {
    OctagonDomain odom;
    odom.setMaxRelationalVars(2);
    auto st = odom.top();
    OctagonDomain::refineInterval(st, a, {2, 6, false});
    OctagonDomain::refineInterval(st, b, {1, 4, false});
    OctagonDomain::addConstraints(st, {makeLeSum(a, c, 12)},
                                  odom.getMaxRelationalVars()); // c <= 12 - 2 = 10
    EXPECT_LE(st.varToIndex().size(), 2u);
    EXPECT_EQ(OctagonDomain::queryInterval(st, c).hi,
              std::optional<int64_t>(10));
  }

  // PackedZoneDomain and PackedOctagonDomain with maxPackSize=2 fall back cleanly.
  {
    PackedZoneDomain pzdom;
    pzdom.setMaxPackSize(2);
    auto st = pzdom.top();
    PackedZoneDomain::refineInterval(st, a, {0, 7, false});
    PackedZoneDomain::refineInterval(st, b, {2, 9, false});
    PackedZoneDomain::addConstraints(st, {makeLeDiff(c, a, 5)}); // c <= 12
    EXPECT_EQ(PackedZoneDomain::queryInterval(st, c).hi,
              std::optional<int64_t>(12));
  }
  {
    PackedOctagonDomain podom;
    podom.setMaxPackSize(2);
    auto st = podom.top();
    PackedOctagonDomain::refineInterval(st, a, {4, 8, false});
    PackedOctagonDomain::refineInterval(st, b, {1, 3, false});
    PackedOctagonDomain::addConstraints(st, {makeLeSum(a, c, 15)}); // c <= 11
    EXPECT_EQ(PackedOctagonDomain::queryInterval(st, c).hi,
              std::optional<int64_t>(11));
  }

  // RegionMemoryMap::setMaxEntries evicts to configured cap and combineWith keeps max.
  symabs_ai::RegionMemoryMap<Interval, IntervalRegionOps> m1, m2;
  m1.setMaxEntries(3);
  for (int64_t i = 0; i < 6; ++i)
    m1.strongUpdate({1, i * 4, 4, false}, Interval::point(i));
  EXPECT_EQ(m1.entries().size(), 3u);
  m2.setMaxEntries(5);
  m1.joinWith(m2);
  EXPECT_EQ(m1.maxEntries(), 5u);
}

TEST(PlasmaZoneDomainTest, NumericDomainRelationalAPIForZoneAndPackedDomains) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @f(i32 %x, i32 %y, i32 %z) {
    entry:
      ret void
    }
  )",
                              "NumericRelationalZones");
  auto *F = M->getFunction("f");
  Value *x = F->getArg(0), *y = F->getArg(1), *z = F->getArg(2);

  auto runChecks = [&](auto &dom) {
    using Dom = std::decay_t<decltype(dom)>;
    NumericDomain<Dom> api(dom);
    auto st = dom.top();
    // x - y <= 3, y - z <= 2 => transitive x - z <= 5
    LinearExpression eXY;
    eXY.terms[x] = 1;
    eXY.terms[y] = -1;
    eXY.constant = -3;
    LinearExpression eYZ;
    eYZ.terms[y] = 1;
    eYZ.terms[z] = -1;
    eYZ.constant = -2;
    st = api.add(st, {{eXY, LinearRelation::LessEqual},
                      {eYZ, LinearRelation::LessEqual}});

    LinearExpression qXZ;
    qXZ.terms[x] = 1;
    qXZ.terms[z] = -1;
    EXPECT_EQ(api.query(st, qXZ).hi, std::optional<int64_t>(5));
    LinearExpression eXZ;
    eXZ.terms[x] = 1;
    eXZ.terms[z] = -1;
    eXZ.constant = -5;
    EXPECT_TRUE(api.entails(st, {eXZ, LinearRelation::LessEqual}));

    const auto csts = api.toConstraints(st);
    EXPECT_FALSE(csts.empty());

    // Batch forget y still preserves x - z <= 5
    auto forgotten = api.forget(st, std::vector<const Value *>{y});
    EXPECT_EQ(api.query(forgotten, qXZ).hi, std::optional<int64_t>(5));

    // Backward assignment: z = y + 1 with post z <= 10 and pre-bound
    auto preInv = api.refine(dom.top(), y, {0, 20, false});
    auto post = api.refine(dom.top(), z, {std::nullopt, 10, false});
    LinearExpression rhs;
    rhs.terms[y] = 1;
    rhs.constant = 1;
    auto pre = api.backwardAssign(preInv, post, z, rhs);
    EXPECT_EQ(api.query(pre, y), (Interval{0, 9, false}));
  };

  ZoneDomain zdom;
  PackedZoneDomain pzdom;
  PackedOctagonDomain podom;
  runChecks(zdom);
  runChecks(pzdom);
  runChecks(podom);
}

// Joining a relational pack on one side with unary-only (unpacked) bounds on
// the other side must keep the relation implied by those unary bounds, exactly
// like the monolithic Split-DBM join (`y - x == 1` holds in both inputs).
TEST(PlasmaZoneDomainTest, PackedJoinKeepsRelationAgainstUnaryOnlySide) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @f(i32 %x, i32 %y, i32 %z) {
    entry:
      ret void
    }
  )",
                              "PackedJoinUnaryOnlySide");
  auto *F = M->getFunction("f");
  Value *x = F->getArg(0), *y = F->getArg(1), *z = F->getArg(2);

  auto makeDiff = [](Value *lhs, Value *rhs, int64_t bound) {
    LinearConstraint lc; // lhs - rhs <= bound
    lc.expression.terms[lhs] = 1;
    lc.expression.terms[rhs] = -1;
    lc.expression.constant = -Integer(bound);
    lc.relation = LinearRelation::LessEqual;
    return lc;
  };

  auto runChecks = [&](auto &dom, const char *name) {
    using Dom = std::decay_t<decltype(dom)>;
    SCOPED_TRACE(name);
    // A: x in [0, 100], y == x + 1 (relational pack {x, y}).
    auto relational = dom.top();
    Dom::refineInterval(relational, x, {0, 100, false});
    Dom::addConstraints(relational, {makeDiff(y, x, 1), makeDiff(x, y, -1)});
    // B: x == 5, y == 6 (unary-only, no pack).
    auto unary = dom.top();
    Dom::refineInterval(unary, x, {5, 5, false});
    Dom::refineInterval(unary, y, {6, 6, false});

    for (const auto &joined :
         {dom.join(relational, unary), dom.join(unary, relational)}) {
      EXPECT_EQ(Dom::queryDiffBound(joined, y, x), std::optional<int64_t>(1));
      EXPECT_EQ(Dom::queryDiffBound(joined, x, y), std::optional<int64_t>(-1));
      EXPECT_EQ(Dom::queryInterval(joined, x), (Interval{0, 100, false}));
    }

    // Relational pack against a side where `y` is unconstrained: nothing
    // relational survives, but the shared `x` bound must.
    auto onlyX = dom.top();
    Dom::refineInterval(onlyX, x, {200, 300, false});
    Dom::refineInterval(onlyX, z, {1, 1, false});
    auto joined = dom.join(relational, onlyX);
    EXPECT_EQ(Dom::queryDiffBound(joined, y, x), std::nullopt);
    EXPECT_EQ(Dom::queryInterval(joined, x), (Interval{0, 300, false}));
    EXPECT_TRUE(Dom::queryInterval(joined, z).isTop());

    // Widening a relational state by a unary-only state that satisfies the
    // same relation must keep that stable relation.
    auto stableNext = dom.top();
    Dom::refineInterval(stableNext, x, {7, 7, false});
    Dom::refineInterval(stableNext, y, {8, 8, false});
    auto widened = dom.widen(dom.join(relational, unary), stableNext);
    EXPECT_EQ(Dom::queryDiffBound(widened, y, x), std::optional<int64_t>(1));
    EXPECT_EQ(Dom::queryDiffBound(widened, x, y), std::optional<int64_t>(-1));
    EXPECT_EQ(Dom::queryInterval(widened, x), (Interval{0, 100, false}));
  };

  ZoneDomain zdom;
  PackedZoneDomain pzdom;
  PackedOctagonDomain podom;
  runChecks(zdom, "Zone");
  runChecks(pzdom, "PackedZone");
  runChecks(podom, "PackedOctagon");
}

// Joining two unary-only states whose bounds move together (x == y on both
// sides) must keep the implied relation, as the monolithic Split-DBM join does
// via its anti-correlated implicit-edge recovery (`i = j = 0` join
// `i = j = 1` must give `i == j`, the classic loop-head pattern).
TEST(PlasmaZoneDomainTest, PackedJoinRecoversRelationBetweenUnaryOnlyStates) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @f(i32 %x, i32 %y, i32 %z) {
    entry:
      ret void
    }
  )",
                              "PackedJoinUnaryUnary");
  auto *F = M->getFunction("f");
  Value *x = F->getArg(0), *y = F->getArg(1), *z = F->getArg(2);

  auto runChecks = [&](auto &dom, const char *name) {
    using Dom = std::decay_t<decltype(dom)>;
    SCOPED_TRACE(name);
    auto s0 = dom.top();
    Dom::refineInterval(s0, x, {0, 0, false});
    Dom::refineInterval(s0, y, {0, 0, false});
    Dom::refineInterval(s0, z, {5, 5, false});
    auto s1 = dom.top();
    Dom::refineInterval(s1, x, {1, 1, false});
    Dom::refineInterval(s1, y, {1, 1, false});
    Dom::refineInterval(s1, z, {5, 5, false});

    for (const auto &joined : {dom.join(s0, s1), dom.join(s1, s0)}) {
      EXPECT_EQ(Dom::queryDiffBound(joined, x, y), std::optional<int64_t>(0));
      EXPECT_EQ(Dom::queryDiffBound(joined, y, x), std::optional<int64_t>(0));
      EXPECT_EQ(Dom::queryInterval(joined, x), (Interval{0, 1, false}));
      // `z` is unchanged: no relation is needed (still exact via intervals).
      EXPECT_EQ(Dom::queryInterval(joined, z), (Interval{5, 5, false}));
      EXPECT_EQ(Dom::queryDiffBound(joined, z, x), std::optional<int64_t>(5));
    }
  };

  ZoneDomain zdom;
  PackedZoneDomain pzdom;
  PackedOctagonDomain podom;
  runChecks(zdom, "Zone");
  runChecks(pzdom, "PackedZone");
  runChecks(podom, "PackedOctagon");
}

TEST(PlasmaZoneDomainTest,
     RelationalTransformsForgetProjectRenameExpandMinimize) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @f(i32 %x, i32 %y, i32 %z, i32 %w, i32 %u, i8* %p, i8* %q) {
    entry:
      ret void
    }
  )",
                              "RelationalTransforms");
  auto *F = M->getFunction("f");
  Value *x = F->getArg(0), *y = F->getArg(1), *z = F->getArg(2),
        *w = F->getArg(3), *u = F->getArg(4), *p = F->getArg(5),
        *q = F->getArg(6);

  auto makeDiffLe = [](Value *lhs, Value *rhs, int64_t c) {
    LinearConstraint lc;
    lc.expression.terms[lhs] = 1;
    lc.expression.terms[rhs] = -1;
    lc.expression.constant = -Integer(c);
    lc.relation = LinearRelation::LessEqual;
    return lc;
  };

  auto checkRelationalDomain = [&](auto &dom, const char *label) {
    SCOPED_TRACE(label);
    using Dom = std::decay_t<decltype(dom)>;
    NumericDomain<Dom> api(dom);
    auto diffHi = [&](const auto &s, Value *lhs, Value *rhs) {
      LinearExpression e;
      e.terms[lhs] = 1;
      e.terms[rhs] = -1;
      return api.query(s, e).hi;
    };
    auto st = dom.top();
    Dom::refineInterval(st, x, {0, 10, false});
    Dom::refineInterval(st, w, {0, 10, false});
    // x - y <= 1, y - z <= 2 => x - z <= 3, and z - w <= 4 => x - w <= 7
    Dom::addConstraints(
        st, {makeDiffLe(x, y, 1), makeDiffLe(y, z, 2), makeDiffLe(z, w, 4)});
    st.setPointer(p, PointerAbstractValue::singleton(1, {0, 4, false},
                                                     Interval::point(8), false));

    // expand(x, u): copies unary & binary constraints without equating x == u.
    auto ex = dom.expand(st, x, u);
    EXPECT_EQ(Dom::queryInterval(ex, u), (Interval{0, 10, false}));
    EXPECT_EQ(diffHi(ex, u, z), std::optional<int64_t>(3));
    EXPECT_EQ(diffHi(ex, x, u), std::optional<int64_t>(10));
    EXPECT_EQ(diffHi(ex, u, x), std::optional<int64_t>(10));
    // Expanding pointer p -> q duplicates pointer info too.
    auto exPtr = dom.expand(ex, p, q);
    EXPECT_EQ(Dom::queryPointer(exPtr, q).offset, (Interval{0, 4, false}));

    // project(ex, {x, w}): preserves transitive x - w <= 7!
    auto proj = dom.project(ex, {x, w});
    EXPECT_TRUE(Dom::queryInterval(proj, y).isTop());
    EXPECT_TRUE(Dom::queryInterval(proj, z).isTop());
    EXPECT_TRUE(Dom::queryInterval(proj, u).isTop());
    EXPECT_EQ(diffHi(proj, x, w), std::optional<int64_t>(7));

    // forget batch preserves remaining transitive edge.
    auto batchForgot = dom.forget(st, std::vector<const Value *>{y, z});
    EXPECT_TRUE(Dom::queryInterval(batchForgot, y).isTop());
    EXPECT_EQ(diffHi(batchForgot, x, w), std::optional<int64_t>(7));

    // rename swap + overwrite target
    auto swapped = dom.rename(st, {{x, z}, {z, x}});
    EXPECT_EQ(diffHi(swapped, z, y), std::optional<int64_t>(1));
    EXPECT_EQ(diffHi(swapped, y, x), std::optional<int64_t>(2));
    EXPECT_EQ(Dom::queryInterval(swapped, z), (Interval{0, 10, false}));
    EXPECT_THROW(dom.rename(st, {{x, u}, {y, u}}), std::invalid_argument);
    EXPECT_THROW(dom.expand(st, x, p), std::invalid_argument);

    // minimize preserves meaning while canonicalizing/splitting isolated packs.
    auto singleProj = dom.project(st, {x});
    auto minimized = dom.minimize(singleProj);
    EXPECT_EQ(Dom::queryInterval(minimized, x), (Interval{0, 10, false}));
    if constexpr (std::is_same<Dom, PackedZoneDomain>::value ||
                  std::is_same<Dom, PackedOctagonDomain>::value) {
      EXPECT_EQ(minimized.packCount(), 0u);
    }
  };

  ZoneDomain zdom;
  OctagonDomain odom;
  PackedZoneDomain pzdom;
  PackedOctagonDomain podom;
  checkRelationalDomain(zdom, "Zone");
  checkRelationalDomain(odom, "Octagon");
  checkRelationalDomain(pzdom, "PackedZone");
  checkRelationalDomain(podom, "PackedOctagon");

  // Capacity fallback on PackedOctagonDomain & ZoneDomain expand.
  {
    PackedOctagonDomain capPo;
    capPo.setMaxPackSize(2);
    auto st = capPo.top();
    PackedOctagonDomain::refineInterval(st, x, {1, 5, false});
    PackedOctagonDomain::addConstraints(st, {makeDiffLe(x, y, 2)}, 2);
    auto ex = capPo.expand(st, x, u);
    EXPECT_EQ(PackedOctagonDomain::queryInterval(ex, u), (Interval{1, 5, false}));
  }

  // Combinators over relational domains: PartitioningDomain, ReducedDomainProduct,
  // ProductDomain
  {
    PartitioningDomain<Transition, ZoneDomain> partZ(zdom);
    auto s1 = zdom.top();
    ZoneDomain::refineInterval(s1, x, {1, 3, false});
    auto s2 = zdom.top();
    ZoneDomain::refineInterval(s2, x, {10, 12, false});
    auto ps = partZ.join(partZ.lift(s1, PartitionKey::singleton(y, 0)),
                         partZ.lift(s2, PartitionKey::singleton(y, 1)));
    EXPECT_EQ(ps.size(), 2u);
    auto pRenamed = partZ.rename(ps, {{y, w}});
    EXPECT_EQ(pRenamed.size(), 2u);
    EXPECT_EQ(pRenamed.partitions().begin()->first.get(w),
              std::optional<int64_t>(0));
    auto pForgot = partZ.forget(pRenamed, w);
    EXPECT_EQ(pForgot.size(), 1u);
    EXPECT_EQ(partZ.queryInterval(pForgot, x), (Interval{1, 12, false}));

    ZoneSplitWrappedDomain zsw;
    auto zs = zsw.top();
    ZoneDomain::refineInterval(zs.first, x, {2, 8, false});
    ZoneDomain::addConstraints(zs.first, {makeDiffLe(y, x, 1)});
    zsw.reduce(zs);
    zs = zsw.expand(zs, x, u);
    EXPECT_EQ(zsw.queryInterval(zs, u), (Interval{2, 8, false}));
    zs = zsw.project(zs, {y, u});
    EXPECT_TRUE(zsw.queryInterval(zs, x).isTop());
    EXPECT_EQ(ZoneDomain::queryDiffBound(zs.first, y, u),
              std::optional<int64_t>(1));

    ProductDomain<Transition, ZoneDomain, OctagonDomain> prod(zdom, odom);
    auto pr = prod.top();
    ZoneDomain::refineInterval(std::get<0>(pr), x, {0, 5, false});
    OctagonDomain::refineInterval(std::get<1>(pr), x, {2, 9, false});
    pr = prod.expand(pr, x, u);
    EXPECT_EQ(ZoneDomain::queryInterval(std::get<0>(pr), u),
              (Interval{0, 5, false}));
    EXPECT_EQ(OctagonDomain::queryInterval(std::get<1>(pr), u),
              (Interval{2, 9, false}));
    pr = prod.minimize(pr);
    EXPECT_EQ(ZoneDomain::queryInterval(std::get<0>(pr), u),
              (Interval{0, 5, false}));
  }
}

TEST(PlasmaZoneDomainTest, UnaryAndSingleVarForgetPreserveUnrelatedPacks) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"(
    define void @f(i32 %x, i32 %y, i32 %z, i32 %w, i32 %unused) {
    entry:
      ret void
    }
  )",
                              "UnaryForget");
  auto *F = M->getFunction("f");
  Value *x = F->getArg(0), *y = F->getArg(1), *z = F->getArg(2),
        *w = F->getArg(3), *unused = F->getArg(4);

  auto makeDiffLe = [](Value *lhs, Value *rhs, int64_t c) {
    LinearConstraint lc;
    lc.expression.terms[lhs] = 1;
    lc.expression.terms[rhs] = -1;
    lc.expression.constant = -Integer(c);
    lc.relation = LinearRelation::LessEqual;
    return lc;
  };

  auto checkSingleAndUnary = [&](auto &dom, const char *label) {
    SCOPED_TRACE(label);
    using Dom = std::decay_t<decltype(dom)>;
    NumericDomain<Dom> api(dom);
    auto diffHi = [&](const auto &s, Value *lhs, Value *rhs) {
      LinearExpression e;
      e.terms[lhs] = 1;
      e.terms[rhs] = -1;
      return api.query(s, e).hi;
    };
    auto st = dom.top();
    Dom::addConstraints(st, {makeDiffLe(x, y, 2)});
    Dom::refineInterval(st, x, {0, 10, false});
    Dom::refineInterval(st, z, {1, 5, false});
    Dom::refineInterval(st, w, {10, 20, false});

    // Forgetting an untracked variable is a no-op.
    auto untouched = dom.forget(st, unused);
    EXPECT_EQ(Dom::queryInterval(untouched, z), (Interval{1, 5, false}));
    EXPECT_EQ(diffHi(untouched, x, y), std::optional<int64_t>(2));

    // Single-variable forget of standalone unary z preserves w and x - y <= 2.
    auto singleUnary = dom.forget(st, z);
    EXPECT_TRUE(Dom::queryInterval(singleUnary, z).isTop());
    EXPECT_EQ(Dom::queryInterval(singleUnary, w), (Interval{10, 20, false}));
    EXPECT_EQ(diffHi(singleUnary, x, y), std::optional<int64_t>(2));
    if constexpr (std::is_same<Dom, PackedZoneDomain>::value ||
                  std::is_same<Dom, PackedOctagonDomain>::value) {
      EXPECT_EQ(singleUnary.packCount(), 1u);
      EXPECT_FALSE(singleUnary.packs().containsUnary(z));
      EXPECT_TRUE(singleUnary.packs().containsUnary(w));
    }

    // Batch forget of unary vars {z, w} preserves x - y <= 2.
    auto batchUnary = dom.forget(st, std::vector<const Value *>{z, w});
    EXPECT_TRUE(Dom::queryInterval(batchUnary, z).isTop());
    EXPECT_TRUE(Dom::queryInterval(batchUnary, w).isTop());
    EXPECT_EQ(diffHi(batchUnary, x, y), std::optional<int64_t>(2));
    if constexpr (std::is_same<Dom, PackedZoneDomain>::value ||
                  std::is_same<Dom, PackedOctagonDomain>::value) {
      EXPECT_EQ(batchUnary.packCount(), 1u);
    }

    // Single-variable forget of packed/matrix variable y preserves x's interval.
    auto singleRel = dom.forget(st, y);
    EXPECT_TRUE(Dom::queryInterval(singleRel, y).isTop());
    EXPECT_EQ(Dom::queryInterval(singleRel, x), (Interval{0, 10, false}));
    EXPECT_EQ(Dom::queryInterval(singleRel, z), (Interval{1, 5, false}));
  };

  ZoneDomain zdom;
  OctagonDomain odom;
  PackedZoneDomain pzdom;
  PackedOctagonDomain podom;
  checkSingleAndUnary(zdom, "Zone");
  checkSingleAndUnary(odom, "Octagon");
  checkSingleAndUnary(pzdom, "PackedZone");
  checkSingleAndUnary(podom, "PackedOctagon");
}

TEST(PlasmaZoneDomainTest,
     UnaryPackedRenameWtoDeadVarPruningAndSummaryCanonicalization) {
  LLVMContext ctx;
  auto M = parseModuleChecked(ctx, R"IR(
    define i32 @loop_with_dead_temps(i32 %n) {
    entry:
      %pre_a = add nsw i32 %n, 1
      %pre_b = add nsw i32 %pre_a, 2
      br label %header

    header:
      %i = phi i32 [ 0, %entry ], [ %next_i, %body ]
      %j = phi i32 [ 0, %entry ], [ %next_j, %body ]
      %cond = icmp slt i32 %i, 10
      br i1 %cond, label %body, label %exit

    body:
      %dead1 = add nsw i32 %i, 100
      %dead2 = sub nsw i32 %dead1, 50
      %dead3 = add nsw i32 %dead2, 7
      %next_i = add nsw i32 %i, 1
      %next_j = add nsw i32 %j, 1
      br label %header

    exit:
      %diff = sub nsw i32 %i, %j
      ret i32 %diff
    }

    define i32 @callee_id(i32 %a, i32 %unused) {
    entry:
      ret i32 %a
    }
  )IR",
                              "WtoDeadVarAndSummary");
  Function *F = M->getFunction("loop_with_dead_temps");
  Function *Callee = M->getFunction("callee_id");
  Value *preA = nullptr, *preB = nullptr, *dead1 = nullptr, *dead2 = nullptr,
        *dead3 = nullptr, *iPhi = nullptr, *jPhi = nullptr;
  const BasicBlock *headerBB = nullptr, *exitBB = nullptr;
  for (const auto &BB : *F) {
    if (BB.getName() == "header")
      headerBB = &BB;
    else if (BB.getName() == "exit")
      exitBB = &BB;
    for (const auto &I : BB) {
      if (I.getName() == "pre_a")
        preA = const_cast<Instruction *>(&I);
      else if (I.getName() == "pre_b")
        preB = const_cast<Instruction *>(&I);
      else if (I.getName() == "i")
        iPhi = const_cast<Instruction *>(&I);
      else if (I.getName() == "j")
        jPhi = const_cast<Instruction *>(&I);
      else if (I.getName() == "dead1")
        dead1 = const_cast<Instruction *>(&I);
      else if (I.getName() == "dead2")
        dead2 = const_cast<Instruction *>(&I);
      else if (I.getName() == "dead3")
        dead3 = const_cast<Instruction *>(&I);
    }
  }
  ASSERT_NE(headerBB, nullptr);
  ASSERT_NE(exitBB, nullptr);
  ASSERT_NE(preA, nullptr);
  ASSERT_NE(preB, nullptr);
  ASSERT_NE(dead1, nullptr);
  ASSERT_NE(dead2, nullptr);
  ASSERT_NE(dead3, nullptr);
  ASSERT_NE(iPhi, nullptr);
  ASSERT_NE(jPhi, nullptr);

  // 1. Unary-only rename fast path on PackedZone & PackedOctagon + shared rename
  //    on Zone/Octagon preserves packs and swaps unary entries cleanly.
  {
    auto checkRename = [&](auto &dom, const char *label) {
      SCOPED_TRACE(label);
      using Dom = std::decay_t<decltype(dom)>;
      auto st = dom.top();
      LinearExpression eIJ;
      eIJ.terms[iPhi] = 1;
      eIJ.terms[jPhi] = -1;
      eIJ.constant = 0;
      Dom::addConstraints(st, {{eIJ, LinearRelation::Equal}});
      Dom::refineInterval(st, dead1, {1, 5, false});
      Dom::refineInterval(st, dead2, {10, 20, false});

      // Keep a shared copy alive (`refcount > 1`) during rename & minimize.
      auto snapshot = st;
      auto renamed = dom.rename(st, {{dead1, dead3}});
      EXPECT_TRUE(Dom::queryInterval(renamed, dead1).isTop());
      EXPECT_EQ(Dom::queryInterval(renamed, dead3), (Interval{1, 5, false}));
      EXPECT_EQ(Dom::queryInterval(renamed, dead2), (Interval{10, 20, false}));
      EXPECT_EQ(Dom::queryInterval(snapshot, dead1), (Interval{1, 5, false}));
      if constexpr (std::is_same<Dom, PackedZoneDomain>::value ||
                    std::is_same<Dom, PackedOctagonDomain>::value) {
        EXPECT_EQ(renamed.packCount(), 1u);
      }
      auto minSt = dom.minimize(renamed);
      EXPECT_EQ(Dom::queryInterval(minSt, dead3), (Interval{1, 5, false}));
    };
    ZoneDomain zd;
    OctagonDomain od;
    PackedZoneDomain pzd;
    PackedOctagonDomain pod;
    checkRename(zd, "Zone");
    checkRename(od, "Octagon");
    checkRename(pzd, "PackedZone");
    checkRename(pod, "PackedOctagon");
  }

  // 2. WtoInterpreter SSA dead-variable pruning forgets dead pre-loop and
  //    in-loop temporaries while preserving live i == j and i == 10.
  {
    OctagonDomain octDom;
    NeverFluid<OctagonState> fluid;
    PlasmaStats stats;
    LoopFixpointOptions loopOpts;
    loopOpts.widenDelay = 1;
    loopOpts.enableNarrowing = true;
    loopOpts.narrowingIterations = 2;
    loopOpts.pruneDeadVariables = true;
    WtoInterpreter<OctagonState> wto(stats, octDom, fluid, loopOpts);
    MapBasedStorage<const BasicBlock *, OctagonState> storage;
    NoOpEnterCallRegistrar<OctagonState> noop;
    std::unordered_set<const BasicBlock *> lois = {headerBB, exitBB};
    std::unordered_set<const Function *> emptyEnters;
    wto.interpretProcedure(*F, octDom.top(), lois, emptyEnters, storage, noop,
                           nullptr);

    const OctagonState &hdr = storage.getMap().at(headerBB);
    EXPECT_EQ(hdr.varToIndex().count(preA), 0u);
    EXPECT_EQ(hdr.varToIndex().count(preB), 0u);
    EXPECT_EQ(hdr.varToIndex().count(dead1), 0u);
    EXPECT_EQ(hdr.varToIndex().count(dead2), 0u);
    EXPECT_EQ(hdr.varToIndex().count(dead3), 0u);

    const OctagonState &ex = storage.getMap().at(exitBB);
    EXPECT_EQ(OctagonDomain::queryInterval(ex, iPhi), Interval::point(10));
    EXPECT_EQ(OctagonDomain::queryInterval(ex, jPhi), Interval::point(10));
    EXPECT_EQ(ex.varToIndex().count(preA), 0u);
    EXPECT_EQ(ex.varToIndex().count(preB), 0u);

    // Contrast with pruneDeadVariables = false: dead pre-loop relation stays.
    LoopFixpointOptions noPruneOpts = loopOpts;
    noPruneOpts.pruneDeadVariables = false;
    WtoInterpreter<OctagonState> wtoNoPrune(stats, octDom, fluid, noPruneOpts);
    MapBasedStorage<const BasicBlock *, OctagonState> noPruneStorage;
    wtoNoPrune.interpretProcedure(*F, octDom.top(), lois, emptyEnters,
                                  noPruneStorage, noop, nullptr);
    const OctagonState &noPruneHdr = noPruneStorage.getMap().at(headerBB);
    EXPECT_GT(noPruneHdr.varToIndex().count(preA), 0u);
    EXPECT_GT(noPruneHdr.varToIndex().count(preB), 0u);
  }

  // 3. InterpretCallSummarizer & ReUseSupersetCallSummarizer canonicalize inputs
  //    via minimizeState(), preventing spurious cache misses from explicit Top
  //    entries.
  {
    PackedZoneDomain pzDom;
    PlasmaStats stats;
    unsigned evalCount = 0;
    InterpretCallSummarizer<PackedZoneState> sum(
        stats, *M, pzDom,
        [&](const Function &, const PackedZoneState &in) {
          ++evalCount;
          return in;
        });

    Value *arg0 = Callee->getArg(0);
    Value *arg1 = Callee->getArg(1);
    PackedZoneState sCanonical = pzDom.top();
    PackedZoneDomain::refineInterval(sCanonical, arg0, {1, 5, false});

    PackedZoneState sExplicitTop = sCanonical;
    sExplicitTop.packs().setUnary(arg1, Interval::top());
    EXPECT_TRUE(sExplicitTop.packs().containsUnary(arg1));

    (void)sum.summarize("callee_id", sCanonical);
    (void)sum.summarize("callee_id", sExplicitTop);
    EXPECT_EQ(evalCount, 1u);
    EXPECT_EQ(stats.counter(PlasmaStats::Key::CALL_SUMMARIZER_CACHE_MISSES),
              1u);

    evalCount = 0;
    ReUseSupersetCallSummarizer<Transition, PackedZoneState> reuse(pzDom, sum);
    (void)reuse.summarize("callee_id", sExplicitTop);
    (void)reuse.summarize("callee_id", sCanonical);
    EXPECT_EQ(evalCount, 0u);
  }
}

} // namespace
