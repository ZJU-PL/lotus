#include "Solvers/SeparationLogic/SeparationLogic.h"
#include "Solvers/SeparationLogic/SMTSepBridge.h"

#include <gtest/gtest.h>

#include <sstream>
#include <string>

namespace {

std::string runSmt2(const std::string &script, int expectedExit = 0,
                    bool preSkolemEmp = false, bool minRefine = false) {
  lotus::sep::TermManager tm;
  lotus::sep::Solver slv(tm);
  if (preSkolemEmp)
    slv.setOption("sep-pre-skolem-emp", "true");
  if (minRefine)
    slv.setOption("sep-min-refine", "true");
  std::ostringstream out, err;
  lotus::sep::Smt2Runner runner(tm, slv, out, err);
  int rc = runner.runString(script);
  EXPECT_EQ(rc, expectedExit) << "stderr: " << err.str();
  return expectedExit == 0 ? out.str() : err.str();
}

// ---------------------------------------------------------------------------
// Backwards-compatible lotus::sl tests
// ---------------------------------------------------------------------------

TEST(SeparationLogicTest, LegacySlApiBasic) {
  using namespace lotus::sl;
  Solver solver;

  auto fSat = Formula::star({Formula::pto("x", "a"), Formula::pto("y", "b")});
  Result rSat = solver.check(fSat);
  EXPECT_TRUE(rSat.sat);
  EXPECT_EQ(rSat.heap.size(), 2u);
  EXPECT_TRUE(Solver::satisfies(*fSat, rSat.heap));

  auto fUnsat = Formula::all({
      Formula::star({Formula::pto("x", "a"), Formula::pto("y", "b")}),
      Formula::equal("x", "y"),
  });
  EXPECT_FALSE(solver.check(fUnsat).sat);

  auto fEmp = Formula::all({
      Formula::emp(),
      Formula::neg(Formula::pto("x", "a")),
  });
  Result rEmp = solver.check(fEmp);
  EXPECT_TRUE(rEmp.sat);
  EXPECT_TRUE(rEmp.heap.empty());

  auto fNil = Formula::pto("nil", "a");
  EXPECT_FALSE(solver.check(fNil).sat);
}

// ---------------------------------------------------------------------------
// Port of cvc5 test/api/cpp/sep_log_api.cpp
// ---------------------------------------------------------------------------

TEST(SeparationLogicTest, Cvc5ApiValidateException) {
  using namespace lotus::sep;
  TermManager tm;
  Solver slv(tm);

  slv.setLogic("QF_IDL");
  slv.setOption("produce-models", "true");
  slv.setOption("incremental", "false");

  Sort integer = tm.getIntegerSort();
  Term x = tm.mkConst(integer, "x");
  Term y = tm.mkConst(integer, "y");
  slv.assertFormula(tm.mkTerm(Kind::GT, {y, x}));

  Result r = slv.checkSat();
  ASSERT_TRUE(r.isSat());

  const std::string expected =
      "cannot obtain separation logic expressions if not using the separation "
      "logic theory.";

  bool caughtHeap = false;
  try {
    (void)slv.getValueSepHeap();
  } catch (const SepException &e) {
    caughtHeap = true;
    EXPECT_EQ(std::string(e.what()), expected);
  }
  EXPECT_TRUE(caughtHeap);

  bool caughtNil = false;
  try {
    (void)slv.getValueSepNil();
  } catch (const SepException &e) {
    caughtNil = true;
    EXPECT_EQ(std::string(e.what()), expected);
  }
  EXPECT_TRUE(caughtNil);
}

TEST(SeparationLogicTest, Cvc5ApiValidateGetters) {
  using namespace lotus::sep;
  TermManager tm;
  Solver slv(tm);

  slv.setLogic("QF_ALL");
  slv.setOption("produce-models", "true");
  slv.setOption("incremental", "false");

  Sort integer = tm.getIntegerSort();
  slv.declareSepHeap(integer, integer);

  Term randomConst = tm.mkInteger(0xDEADBEEF);
  Term exprNilVal = tm.mkInteger(0xFBADBEEF);
  Term nil = tm.mkSepNil(integer);

  Term x = tm.mkConst(integer, "x");
  Term y = tm.mkConst(integer, "y");
  Term p1 = tm.mkConst(integer, "p1");
  Term p2 = tm.mkConst(integer, "p2");

  slv.assertFormula(tm.mkTerm(Kind::EQUAL, {x, randomConst}));
  slv.assertFormula(tm.mkTerm(Kind::GT, {y, x}));
  slv.assertFormula(tm.mkTerm(
      Kind::SEP_STAR,
      {tm.mkTerm(Kind::SEP_PTO, {p1, x}), tm.mkTerm(Kind::SEP_PTO, {p2, y})}));
  slv.assertFormula(tm.mkTerm(Kind::EQUAL, {nil, exprNilVal}));

  Result r = slv.checkSat();
  ASSERT_TRUE(r.isSat());

  Term heapExpr = slv.getValueSepHeap();
  Term nilExpr = slv.getValueSepNil();
  ASSERT_EQ(heapExpr.getKind(), Kind::SEP_STAR);
  ASSERT_EQ(nilExpr.getKind(), Kind::EQUAL);

  Term valP1 = slv.getValue(p1);
  Term valP2 = slv.getValue(p2);
  bool checkedP1 = false;
  bool checkedP2 = false;

  for (const Term &child : heapExpr) {
    ASSERT_EQ(child.getKind(), Kind::SEP_PTO);
    Term addr = slv.getValue(child[0]);
    Term value = slv.getValue(child[1]);
    if (addr == valP1) {
      checkedP1 = true;
      EXPECT_EQ(value, randomConst);
    } else if (addr == valP2) {
      checkedP2 = true;
      EXPECT_GT(value.getInt64Value(), randomConst.getInt64Value());
    } else {
      FAIL() << "Unexpected address in heap model: " << addr;
    }
  }
  EXPECT_TRUE(checkedP1);
  EXPECT_TRUE(checkedP2);
  EXPECT_EQ(slv.getValue(nilExpr[1]), exprNilVal);
}

TEST(SeparationLogicTest, Cvc5ApiErrorsAndRestrictions) {
  using namespace lotus::sep;
  TermManager tm;
  Solver slv(tm);
  Sort integer = tm.getIntegerSort();
  Sort u = tm.mkUninterpretedSort("U");

  // Cannot declare heap without logic
  EXPECT_THROW(slv.declareSepHeap(integer, integer), SepException);

  slv.setLogic("QF_ALL");
  slv.declareSepHeap(u, integer);
  // Cannot declare heap twice
  EXPECT_THROW(slv.declareSepHeap(u, integer), SepException);
  // Cannot enable incremental with heap
  EXPECT_THROW(slv.setOption("incremental", "true"), SepException);
  // Mismatched heap types
  Term x = tm.mkConst(integer, "x");
  slv.assertFormula(tm.mkTerm(Kind::SEP_PTO, {x, tm.mkInteger(2)}));
  EXPECT_THROW((void)slv.checkSat(), SepException);
}

// ---------------------------------------------------------------------------
// cvc5 regress0/sep suite compatibility
// ---------------------------------------------------------------------------

TEST(SeparationLogicTest, Regress0Dispose1) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const w Int)
    (declare-const w1 Int)
    (declare-const w2 Int)
    (assert (= w1 (as sep.nil Int)))
    (assert (= w2 (as sep.nil Int)))
    (assert (pto w (as sep.nil Int)))
    (assert (not (and (sep (and sep.emp (= w2 (as sep.nil Int))) (pto w w1)) (sep (pto w w2) true))))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "unsat\n");
}

TEST(SeparationLogicTest, Regress0DupNemp) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort Loc 0)
    (declare-const l Loc)
    (declare-heap (Loc Loc))
    (assert (sep (not sep.emp) (not sep.emp)))
    (assert (pto l l))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "unsat\n");
}

TEST(SeparationLogicTest, Regress0Issue10213EmptyModel) {
  std::string out = runSmt2(R"smt2(
    (set-logic ALL)
    (set-option :produce-models true)
    (declare-heap (Int Int))
    (declare-fun x () Int)
    (assert (= x (as sep.nil Int)))
    (check-sat)
    (get-model)
  )smt2");
  EXPECT_NE(out.find("sat\n"), std::string::npos);
  EXPECT_NE(out.find("(define-fun x () Int "), std::string::npos);
  EXPECT_NE(out.find("(heap\nsep.emp\n(= (as sep.nil Int) "), std::string::npos);
}

TEST(SeparationLogicTest, Regress0Issue12870EmpCachePolarity) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (assert (not (and sep.emp (pto 1 1))))
    (assert (or sep.emp (pto 3 3)))
    (assert (sep (pto 1 1) (pto 2 2)))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "unsat\n");
}

TEST(SeparationLogicTest, Regress0Issue12871LearnedRewriteSep) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (assert (sep (pto 1 2) (pto 1 2) (pto 1 2)))
    (assert (pto 1 2))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "unsat\n");
}

TEST(SeparationLogicTest, Regress0Issue12915BvSepNil) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap ((_ BitVec 4) (_ BitVec 4)))
    (assert (= (as sep.nil (_ BitVec 4)) (_ bv0 4)))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "sat\n");
}

TEST(SeparationLogicTest, Regress0Issue12916WandNotEmpNoPto) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Bool Bool))
    (declare-const b Bool)
    (assert (wand (not sep.emp) b))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "sat\n");
}

TEST(SeparationLogicTest, Regress0Issue12917WandStarConsequent) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (assert (sep true (wand sep.emp (sep sep.emp sep.emp))))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "sat\n");
}

TEST(SeparationLogicTest, Regress0Issue12918Bv36PtoData) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (set-option :produce-models true)
    (declare-heap ((_ BitVec 36) (_ BitVec 36)))
    (declare-fun f ((_ BitVec 36)) (_ BitVec 36))
    (declare-const a (_ BitVec 36))
    (assert (sep (pto a (f a)) (bvslt a #xbeae7625a)))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "sat\n");
}

TEST(SeparationLogicTest, Regress0Issue3720CheckModel) {
  std::string out = runSmt2(R"smt2(
    (set-logic ALL)
    (declare-heap (Int Int))
    (assert sep.emp)
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "sat\n");
}

TEST(SeparationLogicTest, Regress0Issue5343MissingDeclareHeapErr) {
  std::string err = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (assert (wand true true))
    (check-sat)
  )smt2",
                            1);
  EXPECT_NE(err.find("ERROR: the type of the separation logic heap has not "
                     "been declared (e.g. via a declare-heap command), and we "
                     "have a separation logic constraint (wand true true)"),
            std::string::npos);
}

TEST(SeparationLogicTest, Regress0Issue8659WandDiffHeaps) {
  std::string out = runSmt2(R"smt2(
    (set-logic ALL)
    (declare-sort Loc 0)
    (declare-heap (Loc Loc))
    (declare-const x Loc)
    (declare-const y Loc)
    (assert (distinct x y))
    (assert (sep (not (wand (pto x x) (not (pto x x)))) (pto x y)))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "sat\n");
}

TEST(SeparationLogicTest, Regress0Issue8841NegProp) {
  std::string out = runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort Loc 0)
    (declare-heap (Loc Loc))
    (declare-const x1 Loc)
    (declare-const x2 Loc)
    (assert (pto x1 x2))
    (assert (not (pto x2 x2)))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "sat\n");
}

TEST(SeparationLogicTest, Regress0Issue8863DownwardsPto) {
  std::string out = runSmt2(R"smt2(
    (set-logic ALL)
    (declare-sort Loc 0)
    (declare-heap (Loc Loc))
    (declare-const z Loc)
    (declare-const y Loc)
    (declare-const x Loc)
    (assert (sep (not (wand sep.emp (not (pto x z)))) (distinct y z) (distinct y x) (distinct z x)))
    (assert (pto x y))
    (check-sat)
  )smt2");
  EXPECT_EQ(out, "unsat\n");
}

TEST(SeparationLogicTest, Regress0NempNilNspatialPtoSepTrees) {
  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_SEP_LIA)
    (declare-heap (Int Int))
    (assert (not sep.emp))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic ALL)
    (declare-sort U 0)
    (declare-fun f (U) U)
    (declare-fun a () U)
    (declare-heap (U Int))
    (assert (= (as sep.nil U) (f a)))
    (assert (pto (f a) 0))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-fun x () Int)
    (declare-heap (Int Int))
    (assert (sep (= x 0) (not (= x 5))))
    (declare-fun y () Int)
    (assert (pto y 0))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int)
    (declare-const a Int)
    (declare-const b Int)
    (assert (and (pto x a) (pto x b)))
    (assert (not (= a b)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int)
    (declare-const a1 Int) (declare-const a2 Int) (declare-const a3 Int)
    (declare-const a4 Int) (declare-const a5 Int) (declare-const a6 Int)
    (declare-const a7 Int) (declare-const a8 Int) (declare-const a9 Int)
    (assert (and (pto x a1) (pto x a2) (pto x a3)
                 (pto x a4) (pto x a5) (pto x a6)
                 (pto x a7) (pto x a8) (pto x a9)))
    (assert (not (= a1 a2 a3 a4 a5 a6 a7 a8 a9)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (sep (pto x a) (pto y b)))
    (assert (= x y))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int)
    (assert (and (sep (pto x a) true) (sep (pto y (+ a 1)) true)))
    (assert (= x y))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort U 0)
    (declare-heap (U U))
    (declare-fun x () U) (declare-fun y () U)
    (declare-fun a () U) (declare-fun b () U)
    (assert sep.emp)
    (assert (sep (pto x a) (pto y b)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (set-option :produce-models true)
    (declare-heap (Int Int))
    (assert (sep (pto 1 2) (pto 5 6) (pto 7 8)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (assert (not sep.emp))
    (check-sat)
  )smt2",
                    0, /*preSkolemEmp=*/true),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort Loc 0)
    (declare-datatypes ((Node 0)) (((node (data Int) (left Loc) (right Loc)))))
    (declare-heap (Loc Node))
    (declare-const dv Int) (declare-const v Loc)
    (declare-const dl Int) (declare-const l Loc)
    (declare-const dr Int) (declare-const r Loc)
    (define-fun ten-tree0 ((x Loc) (d Int)) Bool
      (or (and sep.emp (= x (as sep.nil Loc)))
          (and (sep (pto x (node d l r))
                    (and sep.emp (= l (as sep.nil Loc)))
                    (and sep.emp (= r (as sep.nil Loc))))
               (= dl (- d 10)) (= dr (+ d 10)))))
    (declare-const dy Int) (declare-const y Loc)
    (declare-const dz Int) (declare-const z Loc)
    (define-fun ord-tree0 ((x Loc) (d Int)) Bool
      (or (and sep.emp (= x (as sep.nil Loc)))
          (and (sep (pto x (node d y z))
                    (and sep.emp (= y (as sep.nil Loc)))
                    (and sep.emp (= z (as sep.nil Loc))))
               (<= dy d) (<= d dz))))
    (assert (= y (as sep.nil Loc)))
    (assert (= z (as sep.nil Loc)))
    (assert (= dy dv))
    (assert (= dz (+ dv 10)))
    (assert (not (= v (as sep.nil Loc))))
    (assert (ten-tree0 v dv))
    (assert (not (ord-tree0 v dv)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (assert (wand sep.emp sep.emp))
    (check-sat)
  )smt2"),
            "sat\n");
}

// ---------------------------------------------------------------------------
// cvc5 regress1/sep suite compatibility
// ---------------------------------------------------------------------------

TEST(SeparationLogicTest, Regress1ChainCrashDisposeLoopPto04) {
  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int) (declare-const z Int)
    (assert (sep (pto x y) (pto y z)))
    (assert (and (> x 3) (< x 5)))
    (assert (and (> y 3) (< y 5)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const a Int)
    (declare-const y Int) (declare-const b Int)
    (assert (or (pto x a) (sep (pto x a) (pto y b))))
    (assert (or (not (pto x a)) (sep (not (pto x a)) (not (pto y b)))))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort Loc 0)
    (declare-heap (Loc Loc))
    (declare-const w Loc) (declare-const u1 Loc) (declare-const u2 Loc)
    (declare-const u3 Loc) (declare-const nil Loc)
    (declare-const w1 Loc) (declare-const w2 Loc)
    (declare-const w3 Loc) (declare-const w4 Loc)
    (assert (not (= w nil)))
    (assert (not (= u1 nil)))
    (assert (not (= u2 nil)))
    (assert (not (= u3 nil)))
    (assert (not (= w1 nil)))
    (assert (not (= w2 nil)))
    (assert (not (= w4 nil)))
    (assert (sep (pto w u1) (pto u1 u2) (pto u2 u3) (pto u3 nil)))
    (assert (and (sep (sep (pto w4 w1) (pto w1 w2) (pto w2 nil)) (pto w w3)) (sep (pto w w4) true)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const a Int)
    (declare-const y Int) (declare-const b Int)
    (declare-const y0 Int) (declare-const b0 Int)
    (declare-const y00 Int) (declare-const b00 Int)
    (assert (or false (sep (pto x a) (or false (sep (pto y b) (or false (sep (pto y0 b0) (pto y00 b00))))))))
    (assert (not (or false (sep (pto x a) (not (or false (sep (pto y b) (not (or false (sep (pto y0 b0) (not (pto y00 b00))))))))))))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x1 Int) (declare-const x2 Int) (declare-const x3 Int)
    (declare-const x4 Int) (declare-const x5 Int) (declare-const x6 Int)
    (declare-const x7 Int) (declare-const x8 Int) (declare-const x9 Int)
    (declare-const a1 Int) (declare-const a2 Int) (declare-const a3 Int)
    (declare-const a4 Int) (declare-const a5 Int) (declare-const a6 Int)
    (declare-const a7 Int) (declare-const a8 Int) (declare-const a9 Int)
    (assert (and (pto x1 a1) (pto x2 a2) (pto x3 a3)
                 (pto x4 a4) (pto x5 a5) (pto x6 a6)
                 (pto x7 a7) (pto x8 a8) (pto x9 a9)))
    (assert (not (and (= x1 x2 x3 x4 x5 x6 x7 x8 x9)
                      (= a1 a2 a3 a4 a5 a6 a7 a8 a9))))
    (check-sat)
  )smt2"),
            "unsat\n");
}

TEST(SeparationLogicTest, Regress1Quantified) {
  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic ALL)
    (declare-sort U 0)
    (declare-fun u () U)
    (declare-heap (U U))
    (assert (sep (not sep.emp) (not sep.emp)))
    (assert (forall ((x U) (y U)) (= x y)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic ALL)
    (declare-sort Loc 0)
    (declare-const l Loc)
    (declare-heap (Loc Loc))
    (assert (not sep.emp))
    (assert (forall ((x Loc) (y Loc)) (not (pto x y))))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic ALL)
    (declare-sort U 0)
    (declare-heap (U Int))
    (declare-fun u1 () U)
    (declare-fun u2 () U)
    (assert (not (= u1 u2)))
    (assert (forall ((x U)) (=> (not (= x (as sep.nil U))) (sep (not sep.emp) (pto x 0)))))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic ALL)
    (declare-heap (Int Int))
    (declare-const u Int)
    (assert sep.emp)
    (assert (forall ((y Int)) (not (wand (pto u 5) (and (= y 42) (pto u 5))))))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic ALL)
    (declare-sort Loc 0)
    (declare-const l Loc)
    (declare-const x Loc)
    (declare-heap (Loc Loc))
    (assert (wand (pto x x) false))
    (assert (forall ((x Loc) (y Loc)) (not (pto x y))))
    (check-sat)
  )smt2"),
            "sat\n");
}

TEST(SeparationLogicTest, Regress1SepNegAndRefinement) {
  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int) (declare-const z Int)
    (declare-const a Int) (declare-const b Int) (declare-const c Int)
    (assert (sep (pto x a) (pto y b) (pto z c)))
    (assert (or (= x y) (= y z) (= x z)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (and (sep (pto x a) (or (pto x a) (pto y b)))
                 (sep (pto y b) (or (pto x a) (pto y b)))))
    (assert (not (sep (pto x a) (pto y b))))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_SEP_LIA)
    (declare-heap (Int Int))
    (declare-const x1 Int) (declare-const x2 Int) (declare-const x3 Int)
    (declare-const x4 Int) (declare-const x5 Int) (declare-const x6 Int)
    (declare-const x7 Int) (declare-const a1 Int) (declare-const a2 Int)
    (assert (and
      (sep (pto x1 a1) (pto x2 a2) (pto x4 a2) (pto x5 a2) (pto x6 a2) (pto x7 a2))
      (sep (pto x1 a1) (pto x3 a2))))
    (assert (distinct x3 x2 x4 x5 x6 x7))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int) (declare-const z Int)
    (declare-const a Int) (declare-const b Int)
    (assert (not (sep (pto x a) (pto y b))))
    (assert (sep (pto x a) (pto z b)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const z Int)
    (declare-const a Int) (declare-const b Int)
    (assert (not (sep true (pto x a))))
    (assert (sep (pto x a) (pto z b)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const z Int)
    (declare-const a Int) (declare-const b Int)
    (assert (not (= a b)))
    (assert (not (sep true (pto x b))))
    (assert (sep (pto x a) (pto z b)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const z Int)
    (declare-const a Int) (declare-const b Int)
    (assert (not (pto x a)))
    (assert (sep (pto x a) (pto z b)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (not (sep (pto y a) (pto x b))))
    (assert (sep (pto x a) (pto y b)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (and
      (not (sep (not (sep (not (pto x a)) (not (pto y b)))) (pto x a)))
      (sep (pto x a) (pto y b))))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (and
      (not (sep (not (pto x a)) (not (pto y b))))
      (sep (pto x (+ a 1)) (pto y (+ b 1)))))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort U 0)
    (declare-heap (U U))
    (declare-fun x () U) (declare-fun y () U)
    (declare-fun a () U) (declare-fun b () U)
    (assert (not (sep (not (pto x a)) (pto y b))))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (and (not (sep (not (pto x a)) (pto y b))) (sep (pto x a) (pto y b))))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort Loc 0)
    (declare-heap (Loc Loc))
    (declare-const u Loc) (declare-const v Loc)
    (declare-const y Loc) (declare-const y0 Loc) (declare-const y00 Loc)
    (declare-const t Loc) (declare-const t0 Loc) (declare-const t00 Loc)
    (define-fun pos2 ((x Loc) (a Loc) (i Int)) Bool
      (or (and (pto x a) (= i 0))
          (sep (pto x a) (or (and (pto a y) (= (- i 1) 0))
                             (sep (pto a y) (or (and (pto y y0) (= (- (- i 1) 1) 0))
                                                (sep (pto y y0) (and (pto y0 y00) (= (- (- (- i 1) 1) 1) 0)))))))))
    (define-fun neg2 ((z Loc) (b Loc) (j Int)) Bool
      (or (and (not (pto z b)) (= j 0))
          (sep (pto z b) (or (and (not (pto b t)) (= (- j 1) 0))
                             (sep (pto b t) (or (and (not (pto t t0)) (= (- (- j 1) 1) 0))
                                                (sep (pto t t0) (and (not (pto t0 t00)) (= (- (- (- j 1) 1) 1) 0)))))))))
    (assert (= t y))
    (assert (= t0 y0))
    (assert (not (= t00 y00)))
    (assert (pos2 u v 3))
    (assert (not (neg2 u v 3)))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (and
      (not (sep (not (pto x a)) (not (pto y b)) (not (sep (pto x a) (pto y b))) (not sep.emp)))
      (sep (pto x a) (pto y b))))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const x Int) (declare-const y Int)
    (declare-const a Int) (declare-const b Int)
    (assert (and
      (not (sep (not (pto x a)) (not (pto y b)) (not (sep (pto x a) (pto y b)))))
      (sep (pto x a) (pto y b))))
    (check-sat)
  )smt2"),
            "unsat\n");
}

TEST(SeparationLogicTest, Regress1WandSuite) {
  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-fun x () Int) (declare-fun y () Int)
    (declare-fun u () Int) (declare-fun v () Int)
    (assert (wand (pto x u) (pto y v)))
    (assert sep.emp)
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-fun x () Int)
    (assert (wand (pto x x) false))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-fun x () Int)
    (assert (wand sep.emp (pto x 3)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-fun x () Int)
    (assert (wand (pto x 1) sep.emp))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-fun x () Int)
    (assert (wand (pto x 1) (pto x 1)))
    (check-sat)
  )smt2"),
            "sat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-fun x () Int)
    (assert (wand (pto x 1) (pto x 3)))
    (check-sat)
  )smt2"),
            "sat\n");

  // Sound SL semantics: (wand (pto x 1) (pto x 3)) /\ sep.emp is SAT via x = sep.nil,
  // and UNSAT once x != sep.nil is asserted.
  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-fun x () Int)
    (declare-heap (Int Int))
    (assert (not (= x (as sep.nil Int))))
    (assert (wand (pto x 1) (pto x 3)))
    (assert sep.emp)
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (assert (wand (not sep.emp) false))
    (check-sat)
  )smt2"),
            "unsat\n");

  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-heap (Bool Bool))
    (assert (wand (not sep.emp) false))
    (check-sat)
  )smt2"),
            "sat\n");
}

// ---------------------------------------------------------------------------
// Z3 & LIBSMT (SMTExpr / SMTSolver / Z3Expr) Bridge Tests
// ---------------------------------------------------------------------------

TEST(SeparationLogicTest, Z3ExprDslAndSolverPushPopEval) {
  using namespace lotus::sep;
  using namespace lotus::sep::dsl;

  z3::context ctx;
  Z3SepSolver slv(ctx);
  slv.declareHeap(ctx.int_sort(), ctx.int_sort());

  z3::expr p1 = ctx.int_const("p1");
  z3::expr p2 = ctx.int_const("p2");
  z3::expr x = ctx.int_const("x");
  z3::expr y = ctx.int_const("y");
  z3::expr n = nil(ctx.int_sort());

  slv.add(x == 10);
  slv.add(y > x && y < 13);
  slv.add(n == 0);
  slv.add(sep(pto(p1, x), pto(p2, y + 1)));

  ASSERT_EQ(slv.check(), z3::sat);
  EXPECT_EQ(slv.eval(x).get_numeral_int(), 10);
  z3::expr yVal = slv.eval(y);
  EXPECT_TRUE(yVal.get_numeral_int() == 11 || yVal.get_numeral_int() == 12);
  EXPECT_NE(slv.eval(p1).get_numeral_int(), 0);
  EXPECT_NE(slv.eval(p2).get_numeral_int(), 0);
  EXPECT_NE(slv.eval(p1).get_numeral_int(), slv.eval(p2).get_numeral_int());

  z3::expr heap = slv.getHeap();
  EXPECT_EQ(heap.decl().name().str(), "sep");
  auto entries = slv.getHeapEntries();
  EXPECT_EQ(entries.size(), 2u);
  z3::expr nilEq = slv.getNilValue();
  EXPECT_EQ(nilEq.arg(1).get_numeral_int(), 0);

  // Incremental push/pop at Z3SepSolver level
  slv.push();
  slv.add(p1 == p2);
  EXPECT_EQ(slv.check(), z3::unsat);
  slv.pop();
  EXPECT_EQ(slv.check(), z3::sat);

  // Importing assertions from an existing z3::solver
  z3::solver pureSlv(ctx);
  pureSlv.add(p1 == 1);
  pureSlv.add(p2 == 2);
  slv.push();
  slv.addFrom(pureSlv);
  EXPECT_EQ(slv.check(), z3::sat);
  EXPECT_EQ(slv.eval(p1).get_numeral_int(), 1);
  EXPECT_EQ(slv.eval(p2).get_numeral_int(), 2);
  slv.pop();
}

TEST(SeparationLogicTest, Z3BridgeRoundTripTheoriesDatatypesSetsQuantifiers) {
  using namespace lotus::sep;
  using namespace lotus::sep::dsl;

  z3::context ctx;
  TermManager tm;
  Z3Bridge bridge(tm, ctx);

  // Bit-vectors, Arrays, Sets, UF, and Quantifiers
  z3::expr b1 = ctx.bv_const("b1", 16);
  z3::expr b2 = ctx.bv_const("b2", 16);
  z3::expr arr = ctx.constant("arr", ctx.array_sort(ctx.int_sort(), ctx.int_sort()));
  z3::expr s = ctx.constant("s", z3::sort(ctx, Z3_mk_set_sort(ctx, ctx.int_sort())));
  z3::expr i = ctx.int_const("i");
  z3::func_decl uf = ctx.function("f", ctx.int_sort(), ctx.int_sort());

  z3::expr complexExpr =
      (b1.extract(7, 0) + b2.extract(7, 0) == ctx.bv_val(5, 8)) &&
      (z3::select(z3::store(arr, i, uf(i)), i) == i + 1) &&
      z3::select(z3::set_union(s, z3::store(z3::empty_set(ctx.int_sort()), i,
                                            ctx.bool_val(true))),
                 i);

  Term sepComplex = bridge.toSepTerm(complexExpr);
  z3::expr rtExpr = bridge.toZ3Expr(sepComplex);
  z3::solver verify(ctx);
  verify.add(complexExpr != rtExpr);
  EXPECT_EQ(verify.check(), z3::unsat);

  // Quantified de Bruijn indices + nested quantifiers
  z3::expr qx = ctx.int_const("qx");
  z3::expr qy = ctx.int_const("qy");
  z3::expr qf = z3::forall(qx, z3::exists(qy, qx + qy == 0));
  Term sepQ = bridge.toSepTerm(qf);
  EXPECT_EQ(sepQ.getKind(), Kind::FORALL);
  z3::expr rtQ = bridge.toZ3Expr(sepQ);
  z3::solver verifyQ(ctx);
  verifyQ.add(qf != rtQ);
  EXPECT_EQ(verifyQ.check(), z3::unsat);

  // Datatype (recursive IntList) inside Z3SepSolver + heap
  const char *ctorNames[] = {"lnil", "lcons"};
  const char *recNames[] = {"is-lnil", "is-lcons"};
  z3::sort listSort(ctx);
  Z3_symbol dtSym = Z3_mk_string_symbol(ctx, "IntList");
  Z3_constructor cNil = Z3_mk_constructor(
      ctx, Z3_mk_string_symbol(ctx, ctorNames[0]),
      Z3_mk_string_symbol(ctx, recNames[0]), 0, nullptr, nullptr, nullptr);
  Z3_symbol fNames[] = {Z3_mk_string_symbol(ctx, "head"),
                        Z3_mk_string_symbol(ctx, "tail")};
  Z3_sort fSorts[] = {ctx.int_sort(), nullptr};
  unsigned fRefs[] = {0, 0};
  Z3_constructor cCons = Z3_mk_constructor(
      ctx, Z3_mk_string_symbol(ctx, ctorNames[1]),
      Z3_mk_string_symbol(ctx, recNames[1]), 2, fNames, fSorts, fRefs);
  Z3_constructor ctors[] = {cNil, cCons};
  Z3_constructor_list clist = Z3_mk_constructor_list(ctx, 2, ctors);
  Z3_sort outSorts[1] = {nullptr};
  Z3_mk_datatypes(ctx, 1, &dtSym, outSorts, &clist);
  listSort = z3::sort(ctx, outSorts[0]);
  Z3_func_decl zCons = nullptr, zTest = nullptr;
  Z3_func_decl zAccs[2] = {nullptr, nullptr};
  Z3_query_constructor(ctx, cCons, 2, &zCons, &zTest, zAccs);
  z3::func_decl cons(ctx, zCons);
  z3::func_decl isCons(ctx, zTest);
  z3::func_decl head(ctx, zAccs[0]);
  Z3_del_constructor_list(ctx, clist);
  Z3_del_constructor(ctx, cNil);
  Z3_del_constructor(ctx, cCons);

  z3::sort locSort = ctx.uninterpreted_sort("Addr");
  Z3SepSolver dtSlv(ctx);
  dtSlv.declareHeap(locSort, listSort);
  z3::expr a = ctx.constant("a", locSort);
  z3::expr node = ctx.constant("node", listSort);
  dtSlv.add(isCons(node));
  dtSlv.add(head(node) > 40);
  dtSlv.add(pto(a, node));
  dtSlv.add(wand(emp(ctx), pto(a, node)));
  ASSERT_EQ(dtSlv.check(), z3::sat);
  EXPECT_GT(dtSlv.eval(head(node)).get_numeral_int(), 40);
}

TEST(SeparationLogicTest, LibSmtExprAndSmtSolverBridge) {
  using namespace lotus::sep;
  using namespace lotus::sep::dsl;

  SMTFactory factory;
  SMTSolver pureSolver = factory.createSMTSolver();

  SMTExpr x = factory.createIntConst("x");
  SMTExpr y = factory.createIntConst("y");
  SMTExpr p1 = factory.createIntConst("p1");
  SMTExpr p2 = factory.createIntConst("p2");

  // Pure constraints built with standard LIBSMT SMTExpr & SMTSolver
  pureSolver.add(x == 10);
  pureSolver.add(y > x && y <= 15);
  pureSolver.add(p1 > 0 && p2 > 0);

  SMTSepSolver sepSolver(factory);
  sepSolver.declareIntHeap();
  sepSolver.addAssertionsFrom(pureSolver);

  SMTExpr n = sepSolver.nil();
  sepSolver.add(n == 0);
  sepSolver.add(sep(pto(p1, x + 1), pto(p2, y)));

  ASSERT_EQ(sepSolver.check(), SMTSolver::SMTRT_Sat);
  SMTExpr xVal = sepSolver.eval(x);
  SMTExpr yVal = sepSolver.eval(y);
  EXPECT_EQ(xVal.getZ3Expr().get_numeral_int(), 10);
  EXPECT_GT(yVal.getZ3Expr().get_numeral_int(), 10);
  EXPECT_LE(yVal.getZ3Expr().get_numeral_int(), 15);

  SMTExpr heap = sepSolver.getHeapExpr();
  EXPECT_EQ(heap.getZ3Expr().decl().name().str(), "sep");
  auto entries = sepSolver.getHeapEntries();
  EXPECT_EQ(entries.size(), 2u);

  // Push/pop on SMTSepSolver and export pure heap facts back to SMTSolver
  sepSolver.push();
  sepSolver.add(p1 == p2);
  EXPECT_EQ(sepSolver.check(), SMTSolver::SMTRT_Unsat);
  sepSolver.pop();
  ASSERT_EQ(sepSolver.check(), SMTSolver::SMTRT_Sat);

  SMTSolver sinkSolver = factory.createSMTSolver();
  sinkSolver.addAll(pureSolver.assertions());
  sepSolver.exportHeapFactsTo(sinkSolver);
  EXPECT_EQ(sinkSolver.check(), SMTSolver::SMTRT_Sat);
  sinkSolver.push();
  sinkSolver.add(entries[0].first == entries[1].first);
  EXPECT_EQ(sinkSolver.check(), SMTSolver::SMTRT_Unsat);
  sinkSolver.pop();
  EXPECT_TRUE(sepSolver.getPureHeapConstraints().size() >= 4u);

  // Cross-factory SMTExpr translation into SMTSepSolver
  SMTFactory otherFactory;
  SMTExpr zOther = otherFactory.createIntConst("z_other");
  sepSolver.push();
  sepSolver.add(zOther == 99);
  EXPECT_EQ(sepSolver.check(), SMTSolver::SMTRT_Sat);
  EXPECT_EQ(sepSolver.eval(zOther).getZ3Expr().get_numeral_int(), 99);
  sepSolver.pop();

  // Direct BV SMTSepSolver check + magic wand
  SMTSepSolver bvSlv(factory);
  bvSlv.declareBitVecHeap(32);
  SMTExpr bLoc = factory.createBitVecConst("bl", 32);
  SMTExpr bVal = factory.createBitVecConst("bv", 32);
  bvSlv.add(bLoc != bvSlv.nil());
  bvSlv.add(pto(bLoc, bVal));
  bvSlv.add(wand(emp(factory), pto(bLoc, bVal)));
  EXPECT_EQ(bvSlv.check(), SMTSolver::SMTRT_Sat);

  // Direct Term <-> SMTExpr conversion and Z3Expr wrapper conversion
  TermManager tm;
  SMTExpr raw = (x + 2 == y) && pto(p1, y);
  Term asSep = toSepTerm(tm, raw);
  EXPECT_EQ(asSep.getKind(), Kind::AND);
  SMTExpr backToSmt = toSMTExpr(factory, asSep);
  EXPECT_TRUE(backToSmt.isBool());

  Z3Expr z3wLoc = Z3Expr::getContext().int_const("zl");
  Z3Expr z3wData = Z3Expr::getContext().int_const("zd");
  Z3Expr z3wFormula = pto(z3wLoc, z3wData + Z3Expr(1));
  Term sepFromWrap = toSepTerm(tm, z3wFormula);
  EXPECT_EQ(sepFromWrap.getKind(), Kind::SEP_PTO);
  Z3Expr wrapBack = toZ3ExprWrap(Z3Expr::getContext(), sepFromWrap);
  EXPECT_EQ(wrapBack.getExpr().decl().name().str(), "pto");
}

TEST(SeparationLogicTest, RegressDifftestBugsFixed) {
  // 1. Wand with NEG_STAR antecedent over uninterpreted heap (previously looped 2000 iters)
  EXPECT_EQ(runSmt2(R"smt2(
    (set-logic QF_ALL)
    (declare-sort U 0)
    (declare-heap (U U))
    (declare-fun next (U) U)
    (declare-const u0 U)
    (declare-const u1 U)
    (declare-const u2 U)
    (declare-const u3 U)
    (declare-const w0 U)
    (assert (wand (sep (not (pto u1 u1)) (not (pto u3 u1))) sep.emp))
    (assert (pto (next u0) w0))
    (assert (not (sep sep.emp (pto (next u2) u3))))
    (assert (distinct u0 u1 (as sep.nil U)))
    (check-sat)
  )smt2"),
            "unsat\n");

  // 2. Real model values inside (heap ...) must emit decimal `.0` literals
  std::string realModelOut = runSmt2(R"smt2(
    (set-option :produce-models true)
    (set-logic QF_ALL)
    (declare-heap (Int Real))
    (declare-const x0 Int)
    (declare-const r0 Real)
    (assert (pto x0 r0))
    (assert (= x0 2))
    (assert (= r0 0.0))
    (check-sat)
    (get-model)
  )smt2");
  EXPECT_NE(realModelOut.find("(define-fun r0 () Real 0.0)"), std::string::npos);
  EXPECT_NE(realModelOut.find("(pto 2 0.0)"), std::string::npos);

  // 3. Array & Set model reconstruction produces structured SMT-LIB2 terms
  std::string arrSetOut = runSmt2(R"smt2(
    (set-option :produce-models true)
    (set-logic QF_ALL)
    (declare-heap (Int Int))
    (declare-const arr (Array Int Int))
    (declare-const s (Set Int))
    (assert (= (select arr 0) 5))
    (assert (set.member 1 s))
    (assert sep.emp)
    (check-sat)
    (get-model)
  )smt2");
  EXPECT_EQ(arrSetOut.find("|("), std::string::npos);
}

} // namespace
