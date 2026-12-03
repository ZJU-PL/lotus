//===-- Verification/Plasma/Domain/Primitives/OctagonMatrix.h ---------------===//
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

#include "llvm/ADT/SmallVector.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// SmallVector wrapper with `noexcept` move operations so `std::vector`
/// reallocation moves buffers cleanly instead of deep-copying every row.
template <typename T, unsigned N>
struct NothrowSmallVector : public llvm::SmallVector<T, N> {
  using Base = llvm::SmallVector<T, N>;
  using Base::Base;
  NothrowSmallVector() noexcept = default;
  NothrowSmallVector(const NothrowSmallVector &) = default;
  NothrowSmallVector &operator=(const NothrowSmallVector &) = default;
  NothrowSmallVector(NothrowSmallVector &&rhs) noexcept
      : Base(static_cast<Base &&>(rhs)) {}
  NothrowSmallVector &operator=(NothrowSmallVector &&rhs) noexcept {
    Base::operator=(static_cast<Base &&>(rhs));
    return *this;
  }
};

/// Octagon matrix: 2n×2n, entry (i,j) = c means constraint term(j) - term(i) ≤
/// c where term(2k) = +v_k and term(2k+1) = -v_k; absent entries denote +∞.
class OctagonMatrix {
public:
  struct Entry {
    std::size_t col;
    int64_t val;
  };

  explicit OctagonMatrix(std::size_t nVars = 0)
      : n_(nVars), dim_(2 * nVars), stride_(2 * nVars),
        sparseClosed_(nVars == 0), potentialsValid_(nVars == 0),
        rows_(2 * nVars), preds_(2 * nVars), unaryVal_(2 * nVars, 0),
        unaryFinite_(2 * nVars, 0) {}

  std::size_t numVars() const { return n_; }
  std::size_t dim() const { return dim_; }
  std::size_t stride() const { return stride_; }
  bool isImplicitUnaryStrengthened() const { return implicitUnaryStrengthened_; }
  bool isSparseClosed() const { return sparseClosed_; }
  bool hasValidPotentials() const {
    return potentialsValid_ && potentials_.size() == dim_;
  }
  const std::vector<int64_t> &potentials() const { return potentials_; }

  std::size_t explicitEntryCount() const;
  std::size_t estimatedMemoryBytes() const;

  void clear();
  void resize(std::size_t nVars);
  void initializeEmptyClosed();

  /// Visit all explicitly stored finite entries as fn(row, col, val).
  template <typename Fn> void forEachExplicitEntry(Fn &&fn) const {
    for (std::size_t i = 0; i < dim_; ++i) {
      for (const Entry &e : rows_[i])
        fn(i, e.col, e.val);
    }
  }

  /// Early-exit traversal over explicitly stored finite entries; stops when fn
  /// returns false.
  template <typename Fn> bool forEachExplicitEntryWhile(Fn &&fn) const {
    for (std::size_t i = 0; i < dim_; ++i) {
      for (const Entry &e : rows_[i]) {
        if (!fn(i, e.col, e.val))
          return false;
      }
    }
    return true;
  }

  /// Visit all explicitly stored finite entries in \p row as fn(col, val).
  template <typename Fn>
  void forEachRowEntry(std::size_t row, Fn &&fn) const {
    if (row >= dim_)
      return;
    for (const Entry &e : rows_[row])
      fn(e.col, e.val);
  }

  /// Reverse adjacency: rows `i` that have an explicit finite entry `(i, col)`.
  const llvm::SmallVectorImpl<std::size_t> &preds(std::size_t col) const {
    static const llvm::SmallVector<std::size_t, 4> kEmpty;
    return col < dim_ ? preds_[col] : kEmpty;
  }

  std::pair<bool, int64_t> rawUnary(std::size_t node) const noexcept {
    if (node >= dim_ || !unaryFinite_[node])
      return {false, 0};
    return {true, unaryVal_[node]};
  }

  /// Visit all predecessor rows `row` that have an explicit entry `(row, col)`.
  template <typename Fn>
  void forEachPred(std::size_t col, Fn &&fn) const {
    if (col >= dim_)
      return;
    for (std::size_t row : preds_[col])
      fn(row);
  }

  std::optional<int64_t> getExplicit(std::size_t i, std::size_t j) const;
  std::optional<int64_t> get(std::size_t i, std::size_t j) const;
  void set(std::size_t i, std::size_t j, int64_t c);
  void setMin(std::size_t i, std::size_t j, int64_t c);

  enum class ClosureUpdate { Unchanged, Incremental, FullClosure, Bottom };

  /// Compute Johnson-style feasible potentials `potentials_` satisfying
  /// `potentials_[i] + w(i, j) - potentials_[j] >= 0` for every explicit edge.
  /// Returns false iff a negative cycle (infeasibility) is detected.
  bool computeFeasiblePotentials();

  /// Incrementally close after edge `(u, v)` was added/tightened in `rows_`.
  ClosureUpdate closeAfterEdge(std::size_t u, std::size_t v);

  ClosureUpdate tightenAndClose(std::size_t i, std::size_t j, int64_t c);
  bool setIsolatedUnaryClosed(std::size_t varIdx, std::optional<int64_t> lower,
                              std::optional<int64_t> upper);
  bool assignVarOffsetFromClosed(std::size_t dst, std::size_t src,
                                 int64_t offset);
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
  void appendVarPreservingClosureInPlace();
  void shrinkToFit();
  OctagonMatrix withAddedVar() const;
  bool hasNegativeSelfLoop() const;
  void relaxVarInPlace(std::size_t varIdx);
  OctagonMatrix relaxVar(std::size_t varIdx) const;
  OctagonMatrix
  rearrange(const std::vector<std::size_t> &copyInstructions) const;
  static OctagonMatrix mergeDisjoint(
      const OctagonMatrix &a,
      const std::vector<std::pair<std::size_t, std::size_t>> &mapA,
      const OctagonMatrix &b,
      const std::vector<std::pair<std::size_t, std::size_t>> &mapB,
      std::size_t totalVars, bool preserveClosureIfBothClosed);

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
  /// Classical terminating narrowing: only tightens +inf entries in `a` to
  /// finite entries in `b`.
  static OctagonMatrix fusedNarrowDescending(const OctagonMatrix &a,
                                             const OctagonMatrix &b);
  static OctagonMatrix fusedNarrowDescending(
      const OctagonMatrix &aClosed, const OctagonMatrix &bClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
      std::vector<std::size_t> &keptPositions);

private:
  static int64_t floorHalf64(int64_t x) {
    return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
  }
  static __int128 floorHalf128(__int128 x) {
    return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
  }

  void addPred(std::size_t col, std::size_t row);
  void removePred(std::size_t col, std::size_t row);
  void setExplicit(std::size_t i, std::size_t j, int64_t c);
  void setMinExplicit(std::size_t i, std::size_t j, int64_t c);
  void eraseExplicit(std::size_t i, std::size_t j);
  void finalizeRowsAndPreds();
  void materializeImplicitUnary();
  bool closeUnaryPair(std::size_t a, std::size_t b);
  bool closeComponentInt64(const std::size_t *nodes, std::size_t m,
                           const std::size_t *nodeToLocal);
  bool closeComponentWide128(const std::size_t *nodes, std::size_t m,
                             const std::size_t *nodeToLocal);
  bool tightenUnaryAndLocalStrengthen(std::size_t edgeI, std::size_t edgeJ);
  bool tightenUnaryAndLocalStrengthenVars(const std::size_t *compVars,
                                          std::size_t count);
  bool repairPotentialsForEdge(std::size_t u, std::size_t v, int64_t w);
  bool relaxDirectedEdgeSparse(std::size_t from, std::size_t to, int64_t c);

  std::size_t n_ = 0;
  std::size_t dim_ = 0;
  std::size_t stride_ = 0;
  bool implicitUnaryStrengthened_ = false;
  bool sparseClosed_ = true;
  bool potentialsValid_ = true;
  mutable bool maybeNegSelfLoop_ = false;
  std::vector<NothrowSmallVector<Entry, 4>> rows_;
  std::vector<NothrowSmallVector<std::size_t, 4>> preds_;
  std::vector<int64_t> unaryVal_;
  std::vector<std::uint8_t> unaryFinite_;
  std::vector<int64_t> potentials_;
};

} // namespace plasma
} // namespace lotus
