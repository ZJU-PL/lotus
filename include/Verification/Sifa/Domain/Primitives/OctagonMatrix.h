//===-- Verification/Sifa/Domain/Primitives/OctagonMatrix.h ---------------===//
//
// Octagon matrix. Miné's octagon domain:
// 2n×2n matrix for constraints ±vi ± vj ≤ c; indices 2i = +vi, 2i+1 = -vi.
// nullopt = +∞ (no constraint). strongClosure, max (join), widenSimple.
//
// Sparse row storage with implicit cross-component unary strengthening keeps
// memory O(n + nnz) instead of O(n^2) while preserving exact tight-closed
// query semantics. Extreme int64 coefficients are closed in temporary __int128
// arithmetic so overflowing intermediate sums never miss valid constraints or
// negative cycles.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace lotus {
namespace sifa {

/// Octagon matrix: 2n×2n, entry (i,j) = c means constraint term(j) - term(i) ≤
/// c where term(2k) = +v_k and term(2k+1) = -v_k; absent entries denote +∞.
class OctagonMatrix {
public:
  struct Entry {
    std::size_t col;
    int64_t val;
  };

  explicit OctagonMatrix(std::size_t nVars = 0)
      : n_(nVars), dim_(2 * nVars), stride_(2 * nVars), rows_(2 * nVars),
        unaryVal_(2 * nVars, 0), unaryFinite_(2 * nVars, 0) {}

  std::size_t numVars() const { return n_; }
  std::size_t dim() const { return dim_; }
  std::size_t stride() const { return stride_; }
  bool isImplicitUnaryStrengthened() const { return implicitUnaryStrengthened_; }

  std::size_t explicitEntryCount() const;
  std::size_t estimatedMemoryBytes() const;

  /// Visit all explicitly stored finite entries as fn(row, col, val).
  template <typename Fn> void forEachExplicitEntry(Fn &&fn) const {
    for (std::size_t i = 0; i < dim_; ++i) {
      for (const Entry &e : rows_[i])
        fn(i, e.col, e.val);
    }
  }

  /// Visit all explicitly stored finite entries in \p row as fn(col, val).
  template <typename Fn>
  void forEachRowEntry(std::size_t row, Fn &&fn) const {
    if (row >= dim_)
      return;
    for (const Entry &e : rows_[row])
      fn(e.col, e.val);
  }

  std::optional<int64_t> getExplicit(std::size_t i, std::size_t j) const;
  std::optional<int64_t> get(std::size_t i, std::size_t j) const;
  void set(std::size_t i, std::size_t j, int64_t c);
  void setMin(std::size_t i, std::size_t j, int64_t c);

  enum class ClosureUpdate { Unchanged, Incremental, FullClosure, Bottom };

  ClosureUpdate tightenAndClose(std::size_t i, std::size_t j, int64_t c);
  OctagonMatrix max(const OctagonMatrix &other) const;
  OctagonMatrix widenSimple(const OctagonMatrix &other) const;
  void strongClosureInPlace();
  std::vector<std::vector<std::size_t>> connectedComponents() const;
  bool hasBinaryConstraintOnVar(std::size_t varIdx) const;
  OctagonMatrix strongClosure() const;
  bool hasAnyConstraintOnVar(std::size_t varIdx) const;
  bool hasAnyNegativeEntry() const;
  void assignAffineFromClosed(std::size_t dst, std::size_t src, int sign,
                              int64_t offset);
  void appendVarInPlace();
  void shrinkToFit();
  OctagonMatrix withAddedVar() const;
  bool hasNegativeSelfLoop() const;
  void relaxVarInPlace(std::size_t varIdx);
  OctagonMatrix relaxVar(std::size_t varIdx) const;
  OctagonMatrix
  rearrange(const std::vector<std::size_t> &copyInstructions) const;

  static OctagonMatrix
  fusedJoin(const OctagonMatrix &c1, const OctagonMatrix &c2,
            const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
            std::vector<std::size_t> &keptPositions);
  static OctagonMatrix fusedWiden(
      const OctagonMatrix &lhs, const OctagonMatrix &rhsClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
      std::vector<std::size_t> &keptPositions);
  static OctagonMatrix fusedWidenWithThresholds(
      const OctagonMatrix &lhs, const OctagonMatrix &rhsClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
      std::vector<std::size_t> &keptPositions,
      const std::vector<int64_t> &thresholds);
  static OctagonMatrix fusedNarrow(
      const OctagonMatrix &aClosed, const OctagonMatrix &bClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
      std::vector<std::size_t> &keptPositions);
  static OctagonMatrix fusedNarrowWithThresholds(
      const OctagonMatrix &aClosed, const OctagonMatrix &bClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
      std::vector<std::size_t> &keptPositions,
      const std::vector<int64_t> &thresholds);

private:
  static int64_t floorHalf64(int64_t x) {
    return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
  }
  static __int128 floorHalf128(__int128 x) {
    return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
  }

  void setExplicit(std::size_t i, std::size_t j, int64_t c);
  void setMinExplicit(std::size_t i, std::size_t j, int64_t c);
  void eraseExplicit(std::size_t i, std::size_t j);
  void materializeImplicitUnary();
  bool closeUnaryPair(std::size_t a, std::size_t b);
  bool closeComponentInt64(const std::vector<std::size_t> &nodes,
                           const std::vector<std::size_t> &nodeToLocal);
  bool closeComponentWide128(const std::vector<std::size_t> &nodes,
                             const std::vector<std::size_t> &nodeToLocal);
  bool tightenUnaryAndLocalStrengthen(std::size_t edgeI, std::size_t edgeJ);

  std::size_t n_ = 0;
  std::size_t dim_ = 0;
  std::size_t stride_ = 0;
  bool implicitUnaryStrengthened_ = false;
  std::vector<std::vector<Entry>> rows_;
  std::vector<int64_t> unaryVal_;
  std::vector<std::uint8_t> unaryFinite_;
};

} // namespace sifa
} // namespace lotus
