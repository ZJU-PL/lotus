#include "Solvers/Bags/BagSmt2.h"

#include <sstream>

#include <gtest/gtest.h>

namespace {
using namespace lotus::bags;
TEST(BagsTest, CancellationForArbitraryBags) {
  z3::context c;
  EXPECT_EQ(
      z3::unsat, solve(c, [](BagTheory &t) {
        auto a = t.variable(t.ctx.int_sort()), b = t.variable(t.ctx.int_sort()),
             d = t.variable(t.ctx.int_sort());
        t.solver.add(a != b);
        t.solver.add(t.combine(Op::Sum, a, d) == t.combine(Op::Sum, b, d));
      }));
}

TEST(BagsTest, InsufficientSupportIsNotARefutation) {
  std::istringstream script(R"(
    (set-logic ALL)
    (declare-const A (Bag Int))
    (assert (bag.member 1 A))
    (assert (bag.member 2 A))
    (check-sat))");
  std::ostringstream out;
  EXPECT_EQ(runSmt2(script, out, {1}), 0);
  EXPECT_EQ(out.str(), "unknown\n");
}

std::string run(const char *input) {
  std::istringstream script(input);
  std::ostringstream output;
  EXPECT_EQ(runSmt2(script, output), 0) << output.str();
  return output.str();
}

TEST(BagsTest, SymbolicCollisionsAndNonpositiveMultiplicity) {
  EXPECT_EQ(run(R"(
    (set-logic ALL)
    (set-option :produce-models true)
    (declare-const x Int)
    (declare-const y Int)
    (declare-const n Int)
    (define-fun A () (Bag Int) (bag.union_disjoint (bag x 2) (bag y 3) (bag 9 n)))
    (assert (= x y))
    (assert (< n 0))
    (check-sat)
    (get-value ((bag.count x A) (bag.card A) (bag.card (bag.setof A))))
  )"),
            "sat\n(((bag.count x A) 5) ((bag.card A) 5) ((bag.card (bag.setof "
            "A)) 1))\n");
}

TEST(BagsTest, AssumptionsScopesAndSubbags) {
  EXPECT_EQ(run(R"(
    (set-logic ALL)
    (set-option :incremental true)
    (declare-const A (Bag String))
    (declare-const B (Bag String))
    (assert (bag.subbag A B))
    (assert (= (bag.count "two words" A) 2))
    (check-sat-assuming ((not (bag.member "two words" B))))
    (push 1)
    (assert (= (bag.count "two words" B) 1))
    (check-sat)
    (pop 1)
    (check-sat)
  )"),
            "unsat\nunsat\nsat\n");
}

TEST(BagsTest, DistinctOperations) {
  EXPECT_EQ(run(R"(
    (set-logic ALL)
    (define-fun A () (Bag Int) (bag 3 7))
    (define-fun B () (Bag Int) (bag 3 2))
    (assert (= (bag.union_max A B) A))
    (assert (= (bag.union_disjoint A B) (bag 3 9)))
    (assert (= (bag.inter_min A B) B))
    (assert (= (bag.difference_subtract A B) (bag 3 5)))
    (assert (= (bag.difference_subtract B A) (as bag.empty (Bag Int))))
    (assert (= (bag.difference_remove A B) (as bag.empty (Bag Int))))
    (check-sat)
  )"),
            "sat\n");
}

TEST(BagsTest, HigherOrderAndNestedBags) {
  EXPECT_EQ(run(R"(
    (set-logic HO_ALL)
    (define-fun A () (Bag Int) (bag.union_disjoint (bag 1 2) (bag 2 3)))
    (define-fun B () (Bag Int) (bag.map (lambda ((x Int)) 9) A))
    (assert (= B (bag 9 5)))
    (assert (= (bag.fold (lambda ((x Int)(y Int)) (+ x y)) 0 A) 8))
    (assert (bag.all (lambda ((x Int)) (> x 0)) A))
    (assert (bag.some (lambda ((x Int)) (= x 2)) A))
    (assert (= (bag.count (bag 9 5) (bag B 4)) 4))
    (check-sat)
  )"),
            "sat\n");
}

TEST(BagsTest, ProjectionAddsMultiplicities) {
  EXPECT_EQ(run(R"(
    (set-logic HO_ALL)
    (define-fun rows () (Table Int Bool)
      (bag.union_disjoint (bag (tuple 2 true) 3) (bag (tuple 2 false) 4)))
    (assert (distinct ((_ table.project 0) rows) (bag (tuple 2) 7)))
    (check-sat)
  )"),
            "unsat\n");
}

TEST(BagsTest, NullableTupleModel) {
  EXPECT_EQ(run(R"(
    (set-logic HO_ALL)
    (set-option :produce-models true)
    (define-fun inc ((x Int)) Int (+ x 1))
    (define-fun row () (Tuple (Nullable Int) (Nullable Int))
      (tuple (nullable.lift inc (nullable.some 4))
             (nullable.lift inc (as nullable.null (Nullable Int)))))
    (assert (nullable.is_null ((_ tuple.select 1) row)))
    (assert (= (nullable.val ((_ tuple.select 0) row)) 5))
    (check-sat)
    (get-value (row))
  )"),
            "sat\n((row (tuple (nullable.some 5) (as nullable.null (Nullable "
            "Int)))))\n");
}

TEST(BagsTest, CardinalityCoversDistinctMembers) {
  EXPECT_EQ(run(R"(
    (set-logic ALL)
    (declare-const X (Bag Int))
    (assert (= (bag.card X) 1))
    (assert (bag.member 1 X))
    (assert (bag.member 2 X))
    (check-sat)
  )"),
            "unsat\n");
}

TEST(BagsTest, ChoiceInQueryOnly) {
  EXPECT_EQ(run(R"(
    (set-logic ALL)
    (set-option :produce-models true)
    (check-sat)
    (get-value ((bag.choose (bag 42 1))))
  )"),
            "sat\n(((bag.choose (bag 42 1)) 42))\n");
}

TEST(BagsTest, LargeMultiplicitiesDoNotRequireLargeSupport) {
  EXPECT_EQ(run(R"(
    (set-logic HO_ALL)
    (define-fun A () (Bag Int) (bag 2 10000000000))
    (assert (= (bag.fold (lambda ((x Int) (s Int)) (+ x s)) 1 A) 20000000001))
    (check-sat)
  )"),
            "sat\n");
}

} // namespace
