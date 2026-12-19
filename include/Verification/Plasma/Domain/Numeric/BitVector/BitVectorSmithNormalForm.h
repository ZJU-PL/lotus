//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorSmithNormalForm.h -----===//
//
// Modular linear algebra over the finite chain ring Z/(2^w):
//   - Smith Normal Form (U * A * V = D, checking 2^v | c_i consistency)
//   - Canonical Howell Normal Form (Elder et al., SAS 2011 / TOPLAS 2014) for
//     exact polynomial-time meet, join (affine hull), entailment, and
//     existential projection in the bit-vector equality domain E.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

struct ModularEquationSystem {
  unsigned width = 0;
  std::vector<std::vector<uint64_t>> coefficients;
  std::vector<uint64_t> constants; // A*x + constants = 0 (mod 2^width)
};

struct ModularSmithResult {
  ModularEquationSystem diagonal;
  ModularEquationSystem rowNormalForm;
  std::vector<unsigned> invariantValuations;
  std::vector<std::vector<uint64_t>> rowTransform;
  std::vector<std::vector<uint64_t>> columnTransform; // satisfies U * A * V = D
  std::vector<uint64_t> invariantFactors;
  bool consistent = true;
};

struct MixedModularSmithResult {
  std::map<unsigned, ModularSmithResult> perWidth;
  bool consistent = true;
};

/// Canonical Howell Normal Form of an affine equation system
///   A * x + b = 0 (mod 2^width)
/// represented as augmented rows [a_0, ..., a_{n-1}, b] with the constant
/// column placed last (index `numVars`).
struct ModularHowellResult {
  unsigned width = 0;
  std::size_t numVars = 0;
  ModularEquationSystem normalForm;
  std::vector<std::size_t> leadingColumns;
  std::vector<unsigned> leadingValuations;
  bool consistent = true;
};

class ModularSmithNormalForm final {
public:
  static MixedModularSmithResult
  computeMixed(const std::vector<ModularEquationSystem> &systems);
  static uint64_t mask(unsigned width);
  static unsigned valuation(uint64_t value, unsigned width);
  static uint64_t inverseOdd(uint64_t value, unsigned width);
  static ModularSmithResult compute(const ModularEquationSystem &input);
};

class ModularHowellForm final {
public:
  /// Reduce an arbitrary raw matrix (each row of equal length) over Z/(2^width)
  /// to canonical Howell Normal Form (no zero rows, strictly increasing
  /// leading columns, power-of-two leading entries, reduced above pivots,
  /// closed under Howell zero-annihilator consequences).
  static std::vector<std::vector<uint64_t>>
  howellizeMatrix(unsigned width, std::vector<std::vector<uint64_t>> rows);

  /// Compute canonical Howell form of A*x + b = 0 (mod 2^width).
  /// Sets `consistent = false` iff the system has no solution in (Z/(2^width))^n.
  static ModularHowellResult compute(const ModularEquationSystem &input);

  /// Exact entailment test: returns true iff every solution of `system`
  /// (assumed already in Howell form) satisfies `coeffs * x + constant = 0`.
  static bool implies(const ModularHowellResult &system,
                      const std::vector<uint64_t> &coeffs, uint64_t constant);

  /// Exact modular affine hull (join) of two satisfiable Howell systems over
  /// the same `numVars` and `width`, computed via Howell form of the block
  /// matrix [H1 H1; H2 0] (Elder et al.).
  static ModularHowellResult join(const ModularHowellResult &lhs,
                                  const ModularHowellResult &rhs);

  /// Exact projection eliminating the first `numEliminate` variables (columns
  /// 0 .. numEliminate - 1) from `input`, returning a canonical Howell form
  /// over the remaining `numVars - numEliminate` variables.
  static ModularHowellResult projectPrefix(const ModularEquationSystem &input,
                                           std::size_t numEliminate);
};

} // namespace plasma
} // namespace lotus
