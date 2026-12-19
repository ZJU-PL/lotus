#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSmithNormalForm.h"
#include "gtest/gtest.h"

using namespace lotus::plasma;

namespace {

std::vector<std::vector<uint64_t>>
matMulMod(const std::vector<std::vector<uint64_t>> &A,
          const std::vector<std::vector<uint64_t>> &B, unsigned width) {
  const uint64_t m = ModularSmithNormalForm::mask(width);
  const std::size_t r = A.size();
  const std::size_t k = r ? A.front().size() : 0;
  const std::size_t c = B.empty() ? 0 : B.front().size();
  std::vector<std::vector<uint64_t>> out(r, std::vector<uint64_t>(c, 0));
  for (std::size_t i = 0; i < r; ++i)
    for (std::size_t j = 0; j < c; ++j)
      for (std::size_t t = 0; t < k; ++t)
        out[i][j] = (out[i][j] + A[i][t] * B[t][j]) & m;
  return out;
}

TEST(PlasmaBitVectorDomains, SmithResultExposesTransformsAndFactors) {
  ModularEquationSystem system;
  system.width = 8;
  system.coefficients = {{2, 0}, {0, 1}};
  system.constants = {0, 0};
  auto result = ModularSmithNormalForm::compute(system);
  ASSERT_TRUE(result.consistent);
  ASSERT_EQ(result.invariantValuations.size(), 2u);
  EXPECT_EQ(result.invariantValuations[0], 0u);
  EXPECT_EQ(result.invariantValuations[1], 1u);
  EXPECT_EQ(result.rowTransform.size(), 2u);
  EXPECT_EQ(result.columnTransform.size(), 2u);
  EXPECT_EQ(result.invariantFactors[0], 1u);
  EXPECT_EQ(result.invariantFactors[1], 2u);
}

TEST(PlasmaBitVectorDomains, SmithNormalFormSatisfiesUAVEqualsD) {
  ModularEquationSystem system;
  system.width = 8;
  system.coefficients = {{2, 6, 4}, {4, 3, 2}, {6, 1, 8}};
  system.constants = {0, 0, 0};
  auto result = ModularSmithNormalForm::compute(system);
  ASSERT_TRUE(result.consistent);
  auto ua = matMulMod(result.rowTransform, system.coefficients, 8);
  auto uav = matMulMod(ua, result.columnTransform, 8);
  EXPECT_EQ(uav, result.diagonal.coefficients);
}

TEST(PlasmaBitVectorDomains, SmithNormalFormDetectsNonDivisibleDiagonalConstant) {
  // 2*x + 1 = 0 (mod 256) has rank 1, invariant factor 2^1, and 2 !| 1.
  ModularEquationSystem unsat;
  unsat.width = 8;
  unsat.coefficients = {{2}};
  unsat.constants = {1};
  EXPECT_FALSE(ModularSmithNormalForm::compute(unsat).consistent);

  // 2*x + 2 = 0 (mod 256) is satisfiable (x = 255 or x = 127).
  ModularEquationSystem sat;
  sat.width = 8;
  sat.coefficients = {{2}};
  sat.constants = {2};
  EXPECT_TRUE(ModularSmithNormalForm::compute(sat).consistent);
}

TEST(PlasmaBitVectorDomains, HowellFormDetectsZeroDivisorInconsistency) {
  // 2*x + 1 = 0 (mod 256): Howell consequence 128 * [2 | 1] = [0 | 128] != 0.
  ModularEquationSystem unsat;
  unsat.width = 8;
  unsat.coefficients = {{2}};
  unsat.constants = {1};
  EXPECT_FALSE(ModularHowellForm::compute(unsat).consistent);
}

TEST(PlasmaBitVectorDomains, HowellFormExactEntailmentWithZeroDivisors) {
  // {2x + 2y = 0, 4y = 0} (mod 8) implies 4x = 0 (mod 8), does not imply x = 0.
  ModularEquationSystem sys;
  sys.width = 3; // mod 8
  sys.coefficients = {{2, 2}, {0, 4}};
  sys.constants = {0, 0};
  auto h = ModularHowellForm::compute(sys);
  ASSERT_TRUE(h.consistent);
  EXPECT_TRUE(ModularHowellForm::implies(h, {4, 0}, 0));
  EXPECT_TRUE(ModularHowellForm::implies(h, {2, 2}, 0));
  EXPECT_FALSE(ModularHowellForm::implies(h, {1, 0}, 0));
  EXPECT_FALSE(ModularHowellForm::implies(h, {2, 0}, 0));
}

TEST(PlasmaBitVectorDomains, HowellFormExactModularAffineHullJoin) {
  // Join({x = 0, y = 0}, {x = 1, y = 1}) over Z/(2^8) == {x - y = 0}.
  ModularEquationSystem s1;
  s1.width = 8;
  s1.coefficients = {{1, 0}, {0, 1}};
  s1.constants = {0, 0};
  ModularEquationSystem s2;
  s2.width = 8;
  s2.coefficients = {{1, 0}, {0, 1}};
  s2.constants = {255, 255};
  auto h1 = ModularHowellForm::compute(s1);
  auto h2 = ModularHowellForm::compute(s2);
  auto joined = ModularHowellForm::join(h1, h2);
  ASSERT_TRUE(joined.consistent);
  ASSERT_EQ(joined.normalForm.coefficients.size(), 1u);
  EXPECT_TRUE(ModularHowellForm::implies(joined, {1, 255}, 0));
  EXPECT_FALSE(ModularHowellForm::implies(joined, {1, 0}, 0));

  // Join({x = 0}, {x = 4}) over Z/(2^3) == {2*x = 0 (mod 8)}.
  ModularEquationSystem a;
  a.width = 3;
  a.coefficients = {{1}};
  a.constants = {0};
  ModularEquationSystem b;
  b.width = 3;
  b.coefficients = {{1}};
  b.constants = {4};
  auto hj = ModularHowellForm::join(ModularHowellForm::compute(a),
                                    ModularHowellForm::compute(b));
  ASSERT_TRUE(hj.consistent);
  ASSERT_EQ(hj.normalForm.coefficients.size(), 1u);
  EXPECT_TRUE(ModularHowellForm::implies(hj, {2}, 0));
  EXPECT_FALSE(ModularHowellForm::implies(hj, {1}, 0));
}

TEST(PlasmaBitVectorDomains, HowellFormProjectPrefixMatchesTR1789Example7) {
  // Columns: [x, y, s1, s2 | c] mod 16.
  // Equations: s1 - 2x - 2y = 0, s2 - x - y = 0.
  // Projecting out [x, y] yields s1 - 2*s2 = 0 (mod 16).
  ModularEquationSystem sys;
  sys.width = 4;
  sys.coefficients = {{14, 14, 1, 0}, {15, 15, 0, 1}};
  sys.constants = {0, 0};
  auto projected = ModularHowellForm::projectPrefix(sys, /*numEliminate=*/2);
  ASSERT_TRUE(projected.consistent);
  ASSERT_EQ(projected.numVars, 2u);
  ASSERT_EQ(projected.normalForm.coefficients.size(), 1u);
  EXPECT_TRUE(ModularHowellForm::implies(projected, {1, 14}, 0));
}

} // namespace
