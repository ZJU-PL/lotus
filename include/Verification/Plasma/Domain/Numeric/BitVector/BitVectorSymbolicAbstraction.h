//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorSymbolicAbstraction.h -===//
//
// Symbolic concretization (gamma-hat) and exact best symbolic abstraction
// (alpha-hat) for TR-1789 domains M, E, I, BVME, BVI, BVMI using Z3
// (TR-1789 Sections 3 & 6; Elder et al.; Thakur-Elder-Reps).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorInequalityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryInequalityDomain.h"

#include <z3++.h>

#include <map>
#include <string>
#include <vector>

namespace lotus {
namespace plasma {

/// Z3 encoding environment for TR-1789 bit-vector domains over flat
/// byte-addressed memory `mm : BV(addrWidth) -> BV(8)`.
class BitVectorSymbolicContext {
public:
  explicit BitVectorSymbolicContext(z3::context &ctx,
                                    unsigned addressBitWidth = 32,
                                    const std::string &memName = "mm");

  z3::context &z3() const { return ctx_; }
  unsigned addressBitWidth() const { return addressBitWidth_; }
  const z3::expr &memoryArray() const { return memory_; }

  /// Bind an explicit Z3 bit-vector variable for `v`.
  void bind(const llvm::Value *v, const z3::expr &expr);

  /// Look up or lazily create a Z3 bit-vector symbol for `v` (handling
  /// `ConstantInt` directly).
  z3::expr exprFor(const llvm::Value *v, unsigned fallbackWidth = 0);

  /// Encode a modular affine expression `sum_j a_j * v_j + c` in BV(width).
  z3::expr encodeLinear(const LinearExpression &expr, unsigned width);

  /// Encode a `bitWidth`-bit load from `memoryArray()` at `addrExpr` using
  /// little- or big-endian byte concatenation (TR-1789 Ex. 1 & Ex. 6).
  z3::expr readMemory(const z3::expr &mem, const z3::expr &addrExpr,
                      unsigned bitWidth,
                      BitVectorMemoryEndianness endianness) const;

  /// Encode a `bitWidth`-bit store of `valExpr` into `mem` at `addrExpr`.
  z3::expr writeMemory(const z3::expr &mem, const z3::expr &addrExpr,
                       const z3::expr &valExpr, unsigned bitWidth,
                       BitVectorMemoryEndianness endianness) const;

private:
  z3::context &ctx_;
  unsigned addressBitWidth_;
  z3::expr memory_;
  std::map<const llvm::Value *, z3::expr> vars_;
  unsigned nextFreshId_ = 0;
};

/// Symbolic concretization `gamma-hat` and exact symbolic abstraction
/// `alpha-hat` for TR-1789 base and view-product domains (Section 6).
class BitVectorSymbolicAbstraction final {
public:
  //--- Symbolic concretization (gamma-hat) -----------------------------------
  static z3::expr gammaHatE(BitVectorSymbolicContext &sctx,
                            const BitVectorEqualityState &state);
  static z3::expr gammaHatI(BitVectorSymbolicContext &sctx,
                            const BitVectorIntervalState &state);
  static z3::expr gammaHatM(
      BitVectorSymbolicContext &sctx, const BitVectorMemoryState &state,
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);

  static z3::expr gammaHatBVME(
      BitVectorSymbolicContext &sctx,
      const BitVectorMemoryEqualityDomain::State &state,
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);
  static z3::expr gammaHatBVI(BitVectorSymbolicContext &sctx,
                              const BitVectorInequalityDomain::State &state);
  static z3::expr gammaHatBVMI(
      BitVectorSymbolicContext &sctx,
      const BitVectorMemoryInequalityDomain::State &state,
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);

  //--- Best symbolic abstraction (alpha-hat) ---------------------------------

  /// Exact RSY / Elder et al. ascending-chain symbolic abstraction in E[vocab]
  /// modulo `2^width`. Terminates in at most `width * (|vocab| + 1) + 1` steps.
  static BitVectorEqualityState
  alphaHatE(BitVectorSymbolicContext &sctx, const z3::expr &formula,
            const std::vector<const llvm::Value *> &vocab, unsigned width);

  /// Exact unsigned bit-vector interval abstraction in I[vocab] via Z3 binary
  /// search per variable.
  static BitVectorIntervalState
  alphaHatI(BitVectorSymbolicContext &sctx, const z3::expr &formula,
            const std::vector<const llvm::Value *> &vocab);

  /// Best abstraction in M over candidate memory view constraints `candidates`:
  /// retains every view `v = mm[e]` entailed by `formula`.
  static BitVectorMemoryState alphaHatM(
      BitVectorSymbolicContext &sctx, const z3::expr &formula,
      const std::vector<BitVectorMemoryConstraint> &candidates,
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);

  /// Synthesize best abstract element / transformer in BVME = V[M, U, C_m, C_E]
  /// (TR-1789 Section 6: alpha_3(phi) = <alpha_1(phi'); alpha_2(phi')>).
  static BitVectorMemoryEqualityDomain::State alphaHatBVME(
      BitVectorSymbolicContext &sctx, const z3::expr &formula,
      const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
      const std::vector<BitVectorMemoryConstraint> &viewConstraints,
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);

  /// Synthesize best abstract element / transformer in BVI = V[E, S, C_s, C_I].
  static BitVectorInequalityDomain::State
  alphaHatBVI(BitVectorSymbolicContext &sctx, const z3::expr &formula,
              const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
              const std::vector<const llvm::Value *> &intervalVocab,
              const BitVectorEqualityState &viewConstraints = {});

  /// Synthesize best abstract element / transformer in BVMI = V[BVME, S, C_s, C_I].
  static BitVectorMemoryInequalityDomain::State alphaHatBVMI(
      BitVectorSymbolicContext &sctx, const z3::expr &formula,
      const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
      const std::vector<const llvm::Value *> &intervalVocab,
      const std::vector<BitVectorMemoryConstraint> &memoryViews,
      const BitVectorEqualityState &affineViews = {},
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);

  //--- Exact semantic reduction: alpha_3(gamma_1(A1) /\ gamma_2(A2)) ---------
  static BitVectorMemoryEqualityDomain::State semanticReduceBVME(
      BitVectorSymbolicContext &sctx,
      const BitVectorMemoryEqualityDomain::State &state,
      const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);

  static BitVectorInequalityDomain::State semanticReduceBVI(
      BitVectorSymbolicContext &sctx,
      const BitVectorInequalityDomain::State &state,
      const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
      const std::vector<const llvm::Value *> &intervalVocab);

  static BitVectorMemoryInequalityDomain::State semanticReduceBVMI(
      BitVectorSymbolicContext &sctx,
      const BitVectorMemoryInequalityDomain::State &state,
      const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
      const std::vector<const llvm::Value *> &intervalVocab,
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little);
};

} // namespace plasma
} // namespace lotus
