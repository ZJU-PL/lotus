//===-- Verification/Plasma/Domain/Primitives/ZoneMatrix.h --------*- C++ -*-===//
//
// Sparse Split Difference-Bound Matrix (Split-DBM) representation for Zones:
//   - Binary difference constraints:  v_j - v_i <= c   (sparse graph over n)
//   - Unary interval bounds:          lb_i <= v_i <= ub_i (kept split!)
//
// Based on Gange et al. (SAS'16) "Exploiting Sparsity in Difference-Bound
// Matrices" and Cotton-Maler incremental sparse difference closure.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Primitives/OctagonMatrix.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// Split Difference-Bound Matrix over `n` integer variables `v_0 .. v_{n-1}`.
/// - Binary entry `(i, j) = c` (`i != j`) encodes `v_j - v_i <= c`.
/// - Split unary arrays encode `v_i >= lbVal_[i]` (if `lbFinite_[i]`) and
///   `v_i <= ubVal_[i]` (if `ubFinite_[i]`).
class ZoneMatrix {
public:
  struct Entry {
    std::size_t col;
    int64_t val;
  };

  explicit ZoneMatrix(std::size_t nVars = 0)
      : n_(nVars), sparseClosed_(true), potentialsValid_(true),
        explicitBottom_(false), maybeNegSelfLoop_(false), rows_(nVars),
        preds_(nVars), lbVal_(nVars, 0), lbFinite_(nVars, 0), ubVal_(nVars, 0),
        ubFinite_(nVars, 0), potentials_(nVars, 0) {}

  std::size_t numVars() const noexcept { return n_; }
  bool isSparseClosed() const noexcept { return sparseClosed_; }
  bool hasValidPotentials() const noexcept {
    return potentialsValid_ && potentials_.size() == n_;
  }
  const std::vector<int64_t> &potentials() const noexcept {
    return potentials_;
  }

  std::size_t explicitBinaryEdgeCount() const;
  std::size_t estimatedMemoryBytes() const;

  void clear();
  void resize(std::size_t nVars);
  void initializeEmptyClosed();

  template <typename Fn> void forEachExplicitEdge(Fn &&fn) const {
    for (std::size_t i = 0; i < n_; ++i) {
      for (const Entry &e : rows_[i])
        fn(i, e.col, e.val);
    }
  }

  template <typename Fn> bool forEachExplicitEdgeWhile(Fn &&fn) const {
    for (std::size_t i = 0; i < n_; ++i) {
      for (const Entry &e : rows_[i]) {
        if (!fn(i, e.col, e.val))
          return false;
      }
    }
    return true;
  }

  template <typename Fn> void forEachRowEdge(std::size_t row, Fn &&fn) const {
    if (row >= n_)
      return;
    for (const Entry &e : rows_[row])
      fn(e.col, e.val);
  }

  const llvm::SmallVectorImpl<std::size_t> &preds(std::size_t col) const {
    static const llvm::SmallVector<std::size_t, 4> kEmpty;
    return col < n_ ? preds_[col] : kEmpty;
  }

  std::optional<int64_t> getLo(std::size_t idx) const noexcept {
    if (idx >= n_ || !lbFinite_[idx])
      return std::nullopt;
    return lbVal_[idx];
  }
  std::optional<int64_t> getHi(std::size_t idx) const noexcept {
    if (idx >= n_ || !ubFinite_[idx])
      return std::nullopt;
    return ubVal_[idx];
  }
  std::pair<bool, int64_t> rawLo(std::size_t idx) const noexcept {
    if (idx >= n_ || !lbFinite_[idx])
      return {false, 0};
    return {true, lbVal_[idx]};
  }
  std::pair<bool, int64_t> rawHi(std::size_t idx) const noexcept {
    if (idx >= n_ || !ubFinite_[idx])
      return {false, 0};
    return {true, ubVal_[idx]};
  }

  std::optional<int64_t> getExplicitDiff(std::size_t i, std::size_t j) const;
  /// Sound bound on `v_j - v_i` combining explicit binary graph edge `(i, j)`
  /// and split unary bounds `ub[j] - lb[i]`. Returns `0` for `i == j` when
  /// consistent (or explicit negative value on infeasibility).
  std::optional<int64_t> getDiff(std::size_t i, std::size_t j) const;

  /// Raw mutations (invalidate closure).
  void setDiff(std::size_t i, std::size_t j, int64_t c);
  void setMinDiff(std::size_t i, std::size_t j, int64_t c);
  void setUnary(std::size_t i, std::optional<int64_t> lo,
                std::optional<int64_t> hi);
  void tightenUnaryRaw(std::size_t i, std::optional<int64_t> lo,
                       std::optional<int64_t> hi);

  enum class ClosureUpdate { Unchanged, Incremental, FullClosure, Bottom };

  /// Incremental difference constraint `v_j - v_i <= c` on a closed matrix
  /// (runs full closure first if not closed).
  ClosureUpdate tightenDiffAndClose(std::size_t i, std::size_t j, int64_t c);
  /// Incremental unary tightening `lb <= v_i <= ub` on a closed matrix.
  ClosureUpdate tightenUnaryAndClose(std::size_t i, std::optional<int64_t> lo,
                                     std::optional<int64_t> hi);

  /// Fast unary update for a variable with no binary edges in a closed matrix.
  bool setIsolatedUnaryClosed(std::size_t idx, std::optional<int64_t> lo,
                              std::optional<int64_t> hi);

  /// Incrementally update closed matrix for `dst := src + offset` (`dst != src`).
  bool assignVarOffsetFromClosed(std::size_t dst, std::size_t src,
                                 int64_t offset);
  /// Shift an existing variable in place (`v := v + offset`) preserving closure.
  void shiftVarInPlaceFromClosed(std::size_t idx, int64_t offset);

  void strongClosureInPlace();
  ZoneMatrix strongClosure() const;

  bool isInfeasible() const;
  bool hasAnyConstraintOnVar(std::size_t idx) const noexcept;
  bool hasBinaryConstraintOnVar(std::size_t idx) const noexcept;
  std::vector<std::vector<std::size_t>> connectedComponents() const;

  void appendVarInPlace();
  void appendVarPreservingClosureInPlace();
  void relaxVarInPlace(std::size_t idx);
  void shrinkToFit();

  ZoneMatrix max(const ZoneMatrix &other) const;
  ZoneMatrix widenSimple(const ZoneMatrix &other) const;
  ZoneMatrix rearrange(const std::vector<std::size_t> &copyVarIndices) const;

  static ZoneMatrix mergeDisjoint(
      const ZoneMatrix &a,
      const std::vector<std::pair<std::size_t, std::size_t>> &mapA,
      const ZoneMatrix &b,
      const std::vector<std::pair<std::size_t, std::size_t>> &mapB,
      std::size_t totalVars, bool preserveClosureIfBothClosed);

  static ZoneMatrix fusedJoin(
      const ZoneMatrix &c1, const ZoneMatrix &c2,
      const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
      std::vector<std::size_t> &keptPositions);

  static ZoneMatrix fusedWiden(
      const ZoneMatrix &lhs, const ZoneMatrix &rhsClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
      std::vector<std::size_t> &keptPositions);

  static ZoneMatrix fusedWidenWithThresholds(
      const ZoneMatrix &lhs, const ZoneMatrix &rhsClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
      std::vector<std::size_t> &keptPositions,
      const std::vector<int64_t> &thresholds);

  static ZoneMatrix fusedNarrow(
      const ZoneMatrix &aClosed, const ZoneMatrix &bClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
      std::vector<std::size_t> &keptPositions);

  static ZoneMatrix fusedNarrowWithThresholds(
      const ZoneMatrix &aClosed, const ZoneMatrix &bClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
      std::vector<std::size_t> &keptPositions,
      const std::vector<int64_t> &thresholds);

  static ZoneMatrix fusedNarrowDescending(
      const ZoneMatrix &aClosed, const ZoneMatrix &bClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
      std::vector<std::size_t> &keptPositions);

private:
  void addPred(std::size_t col, std::size_t row);
  void removePred(std::size_t col, std::size_t row);
  void setExplicitDiff(std::size_t i, std::size_t j, int64_t c);
  void setMinExplicitDiff(std::size_t i, std::size_t j, int64_t c);
  void finalizeRowsAndPreds();
  bool closeComponentInt64(const std::size_t *vars, std::size_t m,
                           const std::size_t *varToLocal);
  bool closeComponentWide128(const std::size_t *vars, std::size_t m,
                            const std::size_t *varToLocal);
  bool propagateUnaryAlongBinaryFrom(std::size_t src, std::size_t dst);
  bool propagateUnaryOverVars(const std::size_t *vars, std::size_t count);
  bool relaxDirectedEdgeSparse(std::size_t from, std::size_t to, int64_t c);

  std::size_t n_ = 0;
  bool sparseClosed_ = true;
  bool potentialsValid_ = true;
  bool explicitBottom_ = false;
  mutable bool maybeNegSelfLoop_ = false;
  std::vector<NothrowSmallVector<Entry, 4>> rows_;
  std::vector<NothrowSmallVector<std::size_t, 4>> preds_;
  std::vector<int64_t> lbVal_;
  std::vector<std::uint8_t> lbFinite_;
  std::vector<int64_t> ubVal_;
  std::vector<std::uint8_t> ubFinite_;
  std::vector<int64_t> potentials_;
};

} // namespace plasma
} // namespace lotus
