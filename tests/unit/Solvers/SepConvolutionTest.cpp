#include "HeapConvolution.h"
#include "Solvers/SeparationLogic/SepZ3Bridge.h"
#include "Solvers/SeparationLogic/SeparationLogic.h"
#include "SparseConvolution.h"

#include <random>
#include <sstream>

#include <gtest/gtest.h>

namespace {
using namespace lotus::sep;

TEST(SepConvolution, ForwardAndTransposedMatchExplicitHeapPairs) {
  // Each pair of digits refers to a different address. Values are
  // mutually exclusive even if two heaps store the same value there.
  std::mt19937 rng(81);
  for (bool infinite : {false, true}) {
    detail::HeapConvolution kernel({3, 4, 2}, 3, infinite);
    constexpr size_t named = 24;
    const size_t n = kernel.size();
    for (int trial = 0; trial < 32; ++trial) {
      detail::Table p(n), q(n), star(n), wand(n, 1);
      for (size_t i = 0; i < n; ++i) {
        p[i] = rng() % 4 == 0;
        q[i] = rng() % 4 != 0;
      }
      for (size_t a = 0; a < n; ++a) {
        if (!p[a])
          continue;
        for (size_t b = 0; b < n; ++b) {
          if ((a % 3 && b % 3) || (a / 3 % 4 && b / 3 % 4) ||
              (a / 12 % 2 && b / 12 % 2))
            continue;
          size_t count = a / named + b / named;
          if (!infinite && count > 3)
            continue;
          size_t joined =
              std::min<size_t>(count, 3) * named + a % named + b % named;
          star[joined] |= q[b];
          wand[b] &= q[joined];
        }
      }
      EXPECT_EQ(kernel.star(p, q), star);
      EXPECT_EQ(kernel.wand(p, q), wand);
    }
  }
}

TEST(SepConvolution, SparseProductsAgainstExplicitHeapPairs) {
  // Exhaust all predicates on a small domain, including arbitrary
  // complements. Last-count saturation has multiple inverse images.
  for (bool infinite : {true, false}) {
    detail::SparseConvolution kernel({3}, 1, infinite, 64);
    auto predicate = [&](unsigned mask) {
      detail::Support s;
      s.negated = mask & 1;
      for (unsigned h = 0; h < 6; ++h)
        if (bool(mask & (1u << h)) != s.negated)
          s.boxes.push_back(kernel.unit({{h % 3}, h / 3}).boxes.front());
      return s;
    };
    auto maskOf = [&](const detail::Support &s) {
      unsigned mask = 0;
      for (unsigned h = 0; h < 6; ++h)
        if (kernel.witness(kernel.intersect(s, kernel.unit({{h % 3}, h / 3}))))
          mask |= 1u << h;
      return mask;
    };
    for (unsigned a = 0; a < 64; ++a)
      for (unsigned b = 0; b < 64; ++b) {
        unsigned star = 0, wand = 63;
        for (unsigned x = 0; x < 6; ++x)
          for (unsigned y = 0; y < 6; ++y) {
            if (!(a & (1u << x)) || (x % 3 && y % 3) ||
                (!infinite && x / 3 && y / 3))
              continue;
            unsigned z = std::min(1u, x / 3 + y / 3) * 3 + x % 3 + y % 3;
            if (b & (1u << y))
              star |= 1u << z;
            if (!(b & (1u << z)))
              wand &= ~(1u << y);
          }
        auto p = predicate(a), q = predicate(b);
        ASSERT_EQ(maskOf(kernel.star(p, q)), star);
        ASSERT_EQ(maskOf(kernel.wand(p, q)), wand);
      }
  }
}

std::string run(const std::string &script,
                const std::string &engine = "convolution") {
  TermManager tm;
  Solver s(tm);
  s.setOption("sep-engine", engine);
  std::ostringstream out, err;
  Smt2Runner runner(tm, s, out, err);
  EXPECT_EQ(runner.runString("(set-logic QF_ALL) " + script), 0) << err.str();
  return out.str();
}

TEST(SepConvolution, NilVacuity) {
  const std::string formula = R"(
    (declare-heap (Int Int))
    (declare-const x Int)
    (assert sep.emp)
    (assert (wand (pto x 1) (pto x 3)))
  )";
  EXPECT_EQ(run(formula + "(check-sat)"), "sat\n");
  EXPECT_EQ(run(formula + "(assert (distinct x (as sep.nil Int))) (check-sat)"),
            "unsat\n");
}

TEST(SepConvolution, ExtensibleAndExhaustibleDomains) {
  const std::string full = "(assert (wand (not sep.emp) false)) (check-sat)";
  EXPECT_EQ(run("(declare-heap (Int Int)) " + full), "unsat\n");
  EXPECT_EQ(run("(declare-heap ((_ BitVec 36) Bool)) " + full), "sat\n");
  EXPECT_EQ(run("(declare-heap (Bool Int)) (assert sep.emp) " + full),
            "unsat\n");
  EXPECT_EQ(run("(declare-heap (Bool Int)) (assert (sep (not sep.emp) (not "
                "sep.emp))) (check-sat)"),
            "unsat\n");
}

TEST(SepConvolution, OtherRequiresAnActualDataValue) {
  const std::string tail = R"(
    (assert (= (as sep.nil Bool) false))
    (assert (not sep.emp))
    (assert (not (pto true true)))
    (assert (not (pto true false)))
    (check-sat)
  )";
  EXPECT_EQ(run("(declare-heap (Bool Bool))" + tail), "unsat\n");
  auto out = run(R"(
    (set-option :produce-models true)
    (declare-heap (Bool Int))
    (assert (= (as sep.nil Bool) false))
    (assert (not sep.emp))
    (assert (not (pto true 0)))
    (check-sat)
    (get-model)
  )");
  EXPECT_NE(out.find("(pto true "), std::string::npos);
  EXPECT_EQ(out.find("(pto true 0)"), std::string::npos);
}

TEST(SepConvolution, ReconstructExhaustedAddressSpace) {
  z3::context ctx;
  Z3SepSolver s(ctx);
  s.setOption("sep-engine", "convolution");
  s.setOption("produce-models", "true");
  s.declareHeap(ctx.bv_sort(3), ctx.bool_sort());
  s.add(s.nil() == ctx.bv_val(0, 3));
  s.add(s.wand(!s.emp(), ctx.bool_val(false)));
  ASSERT_EQ(s.check(), z3::sat);
  // The abstract capacity is only two, but the model needs all seven
  // non-nil addresses of this sort.
  auto entries = s.getHeapEntries();
  ASSERT_EQ(entries.size(), 7u);
  unsigned mask = 0;
  for (const auto &entry : entries)
    mask |= 1u << entry.first.get_numeral_uint();
  EXPECT_EQ(mask, 0xfeu);
}

TEST(SepConvolution, OptionsAndFallback) {
  TermManager tm;
  Solver s(tm);
  EXPECT_EQ(s.getOption("sep-engine"), "cegar");
  EXPECT_EQ(s.getOption("sep-convolution-method"), "dense");
  EXPECT_EQ(s.getOption("sep-convolution-singleton"), "true");
  EXPECT_THROW(s.setOption("sep-convolution-method", "hybrid"), SepException);
  EXPECT_THROW(s.setOption("sep-convolution-singleton", "maybe"), SepException);
  EXPECT_THROW(s.setOption("sep-engine", "invalid"), SepException);
  EXPECT_THROW(s.setOption("sep-convolution-max-states", "0"), SepException);
  s.setOption(":sep-engine", "convolution");
  EXPECT_EQ(s.getOption("sep-engine"), "convolution");
  s.setOption("sep-convolution-max-states", "1");
  s.setOption("sep-convolution-singleton", "false");
  s.setLogic("QF_ALL");
  s.declareSepHeap(tm.getIntegerSort(), tm.getIntegerSort());
  s.assertFormula(tm.mkSepEmp());
  auto result = s.checkSat();
  ASSERT_TRUE(result.isUnknown());
  EXPECT_NE(result.getUnknownExplanation().find("state limit"),
            std::string::npos);
  std::string budget = "(set-option :sep-convolution-max-states 1) "
                       "(declare-heap (Int Int)) (assert sep.emp) (check-sat)";
  EXPECT_EQ(run("(set-option :sep-engine convolution)" + budget, "cegar"),
            "sat\n");
  budget = "(set-option :sep-convolution-singleton false)" + budget;
  EXPECT_EQ(run("(set-option :sep-engine convolution)" + budget, "cegar"),
            "unknown\n");
  EXPECT_EQ(run(budget, "auto"), "sat\n");
  const std::string quantified = R"(
    (declare-sort U 0)
    (declare-heap (U Int))
    (assert (forall ((x U) (y U)) (= x y)))
    (assert (not sep.emp))
    (check-sat)
  )";
  EXPECT_EQ(run(quantified), "unknown\n");
  EXPECT_EQ(run(quantified, "auto"), "unsat\n");
}

TEST(SepConvolution, NestedWandsAndNegativeSplits) {
  // Adjunction: A -* (B -* C) and (A * B) -* C agree on every heap.
  EXPECT_EQ(run(R"(
    (declare-heap (Int Bool))
    (assert (distinct 0 1 (as sep.nil Int)))
    (assert
      (let ((a (or (pto 0 true) (pto 0 false))) (b (not sep.emp))
            (c (not (sep (pto 1 true) true))))
        (xor (wand a (wand b c)) (wand (sep a b) c))))
    (check-sat)
  )"),
            "unsat\n");
  EXPECT_EQ(run(R"(
    (declare-heap (Int Bool))
    (assert (distinct 0 (as sep.nil Int)))
    (assert sep.emp)
    (assert (wand (not sep.emp) (not (sep (pto 0 false) true))))
    (check-sat)
  )"),
            "unsat\n");
}

TEST(SepConvolution, LargeProductsDoNotNeedAMixedRadixIndex) {
  std::string query = "(declare-heap (Int Int)) (assert (sep ";
  for (int i = 0; i < 48; ++i)
    query += "(pto " + std::to_string(i) + " 10) ";
  query += ")) (check-sat)";
  EXPECT_EQ(run(query), "sat\n");
  const std::string off = "(set-option :sep-convolution-singleton false)";
  EXPECT_EQ(run(off + query), "unknown\n");
  EXPECT_EQ(run("(set-option :sep-convolution-method sparse)" + off + query),
            "sat\n");
}

TEST(SepConvolution, SparseFramedOwnershipAndTransposedComplement) {
  // Each framed cell admits arbitrary other cells. The separating product
  // still has just one Cartesian support box despite the huge universe.
  std::string query = "(set-option :sep-convolution-method sparse)"
                      "(set-option :produce-models true)"
                      "(declare-heap (Int Int)) (assert (sep ";
  for (int i = 0; i < 20; ++i)
    query += "(sep (pto " + std::to_string(i) + " 42) true) ";
  query += ")) (assert (wand (pto 0 7) false))";
  auto out = run(query + "(check-sat)(get-model)");
  EXPECT_EQ(out.find("sat\n"), 0u);
  EXPECT_NE(out.find("(pto 19 42)"), std::string::npos);
  EXPECT_EQ(run(query + "(assert (not (sep (pto 2 42) true))) (check-sat)"),
            "unsat\n");
}

TEST(SepConvolution, AliasAndDataRefinementThroughZ3Bridge) {
  z3::context ctx;
  Z3SepSolver s(ctx);
  s.setOption("sep-engine", "convolution");
  s.setOption("produce-models", "true");
  s.declareHeap(ctx.int_sort(), ctx.int_sort());
  auto x = ctx.int_const("x"), y = ctx.int_const("y");
  auto v = ctx.int_const("v");
  s.add(s.sep(s.pto(x, v), ctx.bool_val(true)));
  s.add(s.sep(s.pto(y, ctx.int_val(7)), ctx.bool_val(true)));
  s.add(!s.sep(!s.emp(), !s.emp()));
  ASSERT_EQ(s.check(), z3::sat);
  EXPECT_TRUE(z3::eq(s.eval(x), s.eval(y)));
  EXPECT_TRUE(z3::eq(s.eval(v), ctx.int_val(7)));
  auto entries = s.getHeapEntries();
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_TRUE(z3::eq(entries[0].first, s.eval(x)));
  EXPECT_TRUE(z3::eq(entries[0].second, ctx.int_val(7)));
  s.push();
  s.add(v != 7);
  EXPECT_EQ(s.check(), z3::unsat);
}

} // namespace
