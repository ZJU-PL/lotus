//===-- Verification/Sifa/Domain/OctagonMatrix.h --------------------------===//
//
// Octagon matrix (Ultimate OctagonMatrix-aligned). Miné's octagon domain:
// 2n×2n matrix for constraints ±vi ± vj ≤ c; indices 2i = +vi, 2i+1 = -vi.
// nullopt = +∞ (no constraint). strongClosure, max (join), widenSimple.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace lotus {
namespace sifa {

/// Octagon matrix: 2n×2n, entry (i,j) = c means constraint term(j) - term(i) ≤ c
/// where term(2k) = +v_k and term(2k+1) = -v_k; finite_ == 0 denotes +∞.
class OctagonMatrix {
public:
  explicit OctagonMatrix(std::size_t nVars = 0)
      : n_(nVars), dim_(2 * nVars), stride_(2 * nVars),
        data_(dim_ * stride_, 0), finite_(dim_ * stride_, 0) {}

  std::size_t numVars() const { return n_; }
  std::size_t dim() const { return dim_; }
  std::size_t stride() const { return stride_; }

  std::optional<int64_t> get(std::size_t i, std::size_t j) const {
    if (i >= dim_ || j >= dim_)
      return std::nullopt;
    const std::size_t idx = i * stride_ + j;
    if (!finite_[idx])
      return std::nullopt;
    return data_[idx];
  }
  void set(std::size_t i, std::size_t j, int64_t c) {
    if (i < dim_ && j < dim_) {
      const std::size_t idx = i * stride_ + j;
      data_[idx] = c;
      finite_[idx] = 1;
    }
  }
  void setMin(std::size_t i, std::size_t j, int64_t c) {
    if (i < dim_ && j < dim_) {
      const std::size_t idx = i * stride_ + j;
      if (!finite_[idx] || c < data_[idx]) {
        data_[idx] = c;
        finite_[idx] = 1;
      }
    }
  }

  /// Element-wise max (join: looser bound). Same size only.
  /// +∞ is identity top: max(c, +∞) = +∞ (non-finite).
  OctagonMatrix max(const OctagonMatrix &other) const {
    if (dim_ != other.dim_)
      return *this;
    OctagonMatrix out(n_);
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t s1 = i * stride_;
      const std::size_t s2 = i * other.stride_;
      const std::size_t d = i * out.stride_;
      for (std::size_t j = 0; j < dim_; ++j) {
        if (finite_[s1 + j] && other.finite_[s2 + j]) {
          out.data_[d + j] = std::max(data_[s1 + j], other.data_[s2 + j]);
          out.finite_[d + j] = 1;
        }
      }
    }
    return out;
  }

  /// Widen: if other[i][j] > this[i][j] (or other is unbounded) then
  /// unbounded (+∞).
  OctagonMatrix widenSimple(const OctagonMatrix &other) const {
    if (dim_ != other.dim_)
      return *this;
    OctagonMatrix out(n_);
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t s1 = i * stride_;
      const std::size_t s2 = i * other.stride_;
      const std::size_t d = i * out.stride_;
      for (std::size_t j = 0; j < dim_; ++j) {
        if (finite_[s1 + j] && other.finite_[s2 + j] &&
            other.data_[s2 + j] <= data_[s1 + j]) {
          out.data_[d + j] = data_[s1 + j];
          out.finite_[d + j] = 1;
        }
      }
    }
    return out;
  }

  /// In-place strong closure (Floyd-Warshall with active sparse row/col
  /// filtering).
  void strongClosureInPlace() {
    const std::size_t d = dim_;
    const std::size_t s = stride_;
    if (d == 0)
      return;
    std::vector<std::size_t> inRows;
    std::vector<std::size_t> outCols;
    inRows.reserve(d);
    outCols.reserve(d);
    for (std::size_t k = 0; k < d; ++k) {
      const std::size_t kRow = k * s;
      outCols.clear();
      for (std::size_t j = 0; j < d; ++j) {
        if (finite_[kRow + j])
          outCols.push_back(j);
      }
      if (outCols.empty())
        continue;
      inRows.clear();
      for (std::size_t i = 0; i < d; ++i) {
        if (finite_[i * s + k])
          inRows.push_back(i);
      }
      if (inRows.empty())
        continue;
      for (std::size_t i : inRows) {
        const std::size_t iRow = i * s;
        const int64_t ik = data_[iRow + k];
        for (std::size_t j : outCols) {
          const int64_t kj = data_[kRow + j];
          int64_t sum;
          if (__builtin_add_overflow(ik, kj, &sum))
            continue;
          const std::size_t ij = iRow + j;
          if (!finite_[ij] || sum < data_[ij]) {
            data_[ij] = sum;
            finite_[ij] = 1;
          }
        }
      }
    }
  }

  /// Return a compact strong-closed copy.
  OctagonMatrix strongClosure() const {
    if (stride_ == dim_) {
      OctagonMatrix out = *this;
      out.strongClosureInPlace();
      return out;
    }
    OctagonMatrix out(n_);
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t src = i * stride_;
      const std::size_t dst = i * out.stride_;
      std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(src), dim_,
                  out.data_.begin() + static_cast<std::ptrdiff_t>(dst));
      std::copy_n(finite_.begin() + static_cast<std::ptrdiff_t>(src), dim_,
                  out.finite_.begin() + static_cast<std::ptrdiff_t>(dst));
    }
    out.strongClosureInPlace();
    return out;
  }

  /// True iff any entry involving \p varIdx carries a non-trivial constraint
  /// (any off-diagonal finite bound, or a negative self-loop).
  bool hasAnyConstraintOnVar(std::size_t varIdx) const {
    if (varIdx >= n_)
      return false;
    const std::size_t lo = 2 * varIdx, hi = 2 * varIdx + 1;
    const std::size_t loRow = lo * stride_, hiRow = hi * stride_;
    for (std::size_t j = 0; j < dim_; ++j) {
      if (j != lo && finite_[loRow + j])
        return true;
      if (j != hi && finite_[hiRow + j])
        return true;
    }
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t iRow = i * stride_;
      if (i != lo && finite_[iRow + lo])
        return true;
      if (i != hi && finite_[iRow + hi])
        return true;
    }
    if (finite_[loRow + lo] && data_[loRow + lo] < 0)
      return true;
    if (finite_[hiRow + hi] && data_[hiRow + hi] < 0)
      return true;
    return false;
  }

  /// True iff any entry in the matrix is strictly negative.
  bool hasAnyNegativeEntry() const {
    if (stride_ == dim_) {
      for (std::size_t idx = 0; idx < data_.size(); ++idx) {
        if (finite_[idx] && data_[idx] < 0)
          return true;
      }
      return false;
    }
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t row = i * stride_;
      for (std::size_t j = 0; j < dim_; ++j) {
        if (finite_[row + j] && data_[row + j] < 0)
          return true;
      }
    }
    return false;
  }

  /// Append one unconstrained variable at the end in place using geometric
  /// stride capacity so repeated additions in a block do not reallocate O(n)
  /// times.
  void appendVarInPlace() {
    if (dim_ + 2 <= stride_) {
      const std::size_t oldDim = dim_;
      const std::size_t newDim = oldDim + 2;
      ++n_;
      dim_ = newDim;
      for (std::size_t j = 0; j < newDim; ++j) {
        finite_[oldDim * stride_ + j] = 0;
        finite_[(oldDim + 1) * stride_ + j] = 0;
      }
      for (std::size_t i = 0; i < oldDim; ++i) {
        finite_[i * stride_ + oldDim] = 0;
        finite_[i * stride_ + oldDim + 1] = 0;
      }
      return;
    }
    const std::size_t capVars = std::max<std::size_t>(n_ + 8, n_ + n_ / 2);
    const std::size_t newStride = 2 * capVars;
    std::vector<int64_t> nextData(newStride * newStride, 0);
    std::vector<std::uint8_t> nextFinite(newStride * newStride, 0);
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t src = i * stride_;
      const std::size_t dst = i * newStride;
      std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(src), dim_,
                  nextData.begin() + static_cast<std::ptrdiff_t>(dst));
      std::copy_n(finite_.begin() + static_cast<std::ptrdiff_t>(src), dim_,
                  nextFinite.begin() + static_cast<std::ptrdiff_t>(dst));
    }
    data_.swap(nextData);
    finite_.swap(nextFinite);
    stride_ = newStride;
    ++n_;
    dim_ += 2;
  }

  /// Compact storage so stride == dim (no extra capacity retained).
  void shrinkToFit() {
    if (stride_ == dim_)
      return;
    OctagonMatrix exact(n_);
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t src = i * stride_;
      const std::size_t dst = i * exact.stride_;
      std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(src), dim_,
                  exact.data_.begin() + static_cast<std::ptrdiff_t>(dst));
      std::copy_n(finite_.begin() + static_cast<std::ptrdiff_t>(src), dim_,
                  exact.finite_.begin() + static_cast<std::ptrdiff_t>(dst));
    }
    *this = std::move(exact);
  }

  /// Return a new matrix with one unconstrained variable appended at the end.
  OctagonMatrix withAddedVar() const {
    OctagonMatrix next(n_ + 1);
    const std::size_t oldDim = dim_;
    const std::size_t newDim = next.dim_;
    for (std::size_t i = 0; i < oldDim; ++i) {
      const std::size_t src = i * stride_;
      const std::size_t dst = i * newDim;
      std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(src), oldDim,
                  next.data_.begin() + static_cast<std::ptrdiff_t>(dst));
      std::copy_n(finite_.begin() + static_cast<std::ptrdiff_t>(src), oldDim,
                  next.finite_.begin() + static_cast<std::ptrdiff_t>(dst));
    }
    return next;
  }

  /// True iff any diagonal entry < 0 (inconsistent).
  bool hasNegativeSelfLoop() const {
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t idx = i * stride_ + i;
      if (finite_[idx] && data_[idx] < 0)
        return true;
    }
    return false;
  }

  /// Relax variable \p varIdx in place: set all constraints involving ±v to +∞.
  void relaxVarInPlace(std::size_t varIdx) {
    if (varIdx >= n_)
      return;
    const std::size_t lo = 2 * varIdx, hi = 2 * varIdx + 1;
    const std::size_t loRow = lo * stride_, hiRow = hi * stride_;
    for (std::size_t j = 0; j < dim_; ++j) {
      finite_[loRow + j] = 0;
      finite_[hiRow + j] = 0;
    }
    for (std::size_t i = 0; i < dim_; ++i) {
      const std::size_t iRow = i * stride_;
      finite_[iRow + lo] = 0;
      finite_[iRow + hi] = 0;
    }
  }

  /// Relax variable \p varIdx: return new matrix with all constraints involving
  /// ±v set to +∞ (sound over-approximation for havoc).
  OctagonMatrix relaxVar(std::size_t varIdx) const {
    if (varIdx >= n_)
      return *this;
    OctagonMatrix out = *this;
    out.relaxVarInPlace(varIdx);
    return out;
  }

  /// Rearrange to new variable order. \p copyInstructions[newIdx] = oldIdx (or
  /// dim() for unbounded).
  OctagonMatrix
  rearrange(const std::vector<std::size_t> &copyInstructions) const {
    const std::size_t d = copyInstructions.size();
    if (d % 2 != 0)
      return *this;
    OctagonMatrix out(d / 2);
    for (std::size_t i = 0; i < d; ++i) {
      const std::size_t si = copyInstructions[i];
      if (si >= dim_)
        continue;
      const std::size_t srcRow = si * stride_;
      const std::size_t dstRow = i * out.stride_;
      for (std::size_t j = 0; j < d; ++j) {
        const std::size_t sj = copyInstructions[j];
        if (sj < dim_ && finite_[srcRow + sj]) {
          out.data_[dstRow + j] = data_[srcRow + sj];
          out.finite_[dstRow + j] = 1;
        }
      }
    }
    return out;
  }

  /// Fused rearrange + element-wise max + unconstrained-var compaction for
  /// OctagonState::join() in a single allocation. \p sharedPairs maps local
  /// position u in [0..M) to (varIdx1, varIdx2). \p keptPositions receives
  /// the surviving local indices u in [0..M).
  static OctagonMatrix
  fusedJoin(const OctagonMatrix &c1, const OctagonMatrix &c2,
            const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
            std::vector<std::size_t> &keptPositions) {
    keptPositions.clear();
    const std::size_t M = sharedPairs.size();
    if (M == 0)
      return OctagonMatrix(0);

    std::vector<std::uint8_t> keep(M, 0);
    for (std::size_t u = 0; u < M; ++u) {
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      bool constrained = false;
      for (int su = 0; su < 2 && !constrained; ++su) {
        const std::size_t r1 = (2 * i1 + su) * c1.stride_;
        const std::size_t r2 = (2 * i2 + su) * c2.stride_;
        const std::size_t d1 = 2 * i1 + su;
        const std::size_t d2 = 2 * i2 + su;
        if (c1.finite_[r1 + d1] && c2.finite_[r2 + d2] &&
            std::max(c1.data_[r1 + d1], c2.data_[r2 + d2]) < 0) {
          constrained = true;
          break;
        }
        for (std::size_t v = 0; v < M && !constrained; ++v) {
          const std::size_t j1 = sharedPairs[v].first;
          const std::size_t j2 = sharedPairs[v].second;
          for (int sv = 0; sv < 2; ++sv) {
            if (v == u && sv == su)
              continue;
            const std::size_t col1 = 2 * j1 + sv;
            const std::size_t col2 = 2 * j2 + sv;
            if ((c1.finite_[r1 + col1] && c2.finite_[r2 + col2]) ||
                (c1.finite_[col1 * c1.stride_ + d1] &&
                 c2.finite_[col2 * c2.stride_ + d2])) {
              constrained = true;
              break;
            }
          }
        }
      }
      if (constrained) {
        keep[u] = 1;
        keptPositions.push_back(u);
      }
    }

    const std::size_t K = keptPositions.size();
    if (K == 0)
      return OctagonMatrix(0);

    OctagonMatrix out(K);
    for (std::size_t a = 0; a < K; ++a) {
      const std::size_t u = keptPositions[a];
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      for (int su = 0; su < 2; ++su) {
        const std::size_t r1 = (2 * i1 + su) * c1.stride_;
        const std::size_t r2 = (2 * i2 + su) * c2.stride_;
        const std::size_t rOut = (2 * a + su) * out.stride_;
        for (std::size_t b = 0; b < K; ++b) {
          const std::size_t v = keptPositions[b];
          const std::size_t j1 = sharedPairs[v].first;
          const std::size_t j2 = sharedPairs[v].second;
          for (int sv = 0; sv < 2; ++sv) {
            const std::size_t col1 = 2 * j1 + sv;
            const std::size_t col2 = 2 * j2 + sv;
            if (c1.finite_[r1 + col1] && c2.finite_[r2 + col2]) {
              out.data_[rOut + 2 * b + sv] =
                  std::max(c1.data_[r1 + col1], c2.data_[r2 + col2]);
              out.finite_[rOut + 2 * b + sv] = 1;
            }
          }
        }
      }
    }
    return out;
  }

  /// Fused rearrange + widenSimple + unconstrained-var compaction for
  /// OctagonState::widen() in a single allocation. \p sharedPairs maps each
  /// shared position u to (lhsVarIdx, rhsVarIdx).
  static OctagonMatrix fusedWiden(
      const OctagonMatrix &lhs, const OctagonMatrix &rhsClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
      std::vector<std::size_t> &keptPositions) {
    keptPositions.clear();
    const std::size_t M = sharedPairs.size();
    if (M == 0)
      return OctagonMatrix(0);

    auto survives = [&](std::size_t r1, std::size_t col1, std::size_t r2,
                        std::size_t col2) -> bool {
      return lhs.finite_[r1 + col1] && rhsClosed.finite_[r2 + col2] &&
             rhsClosed.data_[r2 + col2] <= lhs.data_[r1 + col1];
    };

    for (std::size_t u = 0; u < M; ++u) {
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      bool constrained = false;
      for (int su = 0; su < 2 && !constrained; ++su) {
        const std::size_t r1 = (2 * i1 + su) * lhs.stride_;
        const std::size_t r2 = (2 * i2 + su) * rhsClosed.stride_;
        const std::size_t d1 = 2 * i1 + su;
        const std::size_t d2 = 2 * i2 + su;
        if (survives(r1, d1, r2, d2) && lhs.data_[r1 + d1] < 0) {
          constrained = true;
          break;
        }
        for (std::size_t v = 0; v < M && !constrained; ++v) {
          const std::size_t j1 = sharedPairs[v].first;
          const std::size_t j2 = sharedPairs[v].second;
          for (int sv = 0; sv < 2; ++sv) {
            if (v == u && sv == su)
              continue;
            const std::size_t col1 = 2 * j1 + sv;
            const std::size_t col2 = 2 * j2 + sv;
            if (survives(r1, col1, r2, col2) ||
                survives(col1 * lhs.stride_, d1, col2 * rhsClosed.stride_, d2)) {
              constrained = true;
              break;
            }
          }
        }
      }
      if (constrained) {
        keptPositions.push_back(u);
      }
    }

    const std::size_t K = keptPositions.size();
    if (K == 0)
      return OctagonMatrix(0);

    OctagonMatrix out(K);
    for (std::size_t a = 0; a < K; ++a) {
      const std::size_t u = keptPositions[a];
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      for (int su = 0; su < 2; ++su) {
        const std::size_t r1 = (2 * i1 + su) * lhs.stride_;
        const std::size_t r2 = (2 * i2 + su) * rhsClosed.stride_;
        const std::size_t rOut = (2 * a + su) * out.stride_;
        for (std::size_t b = 0; b < K; ++b) {
          const std::size_t v = keptPositions[b];
          const std::size_t j1 = sharedPairs[v].first;
          const std::size_t j2 = sharedPairs[v].second;
          for (int sv = 0; sv < 2; ++sv) {
            const std::size_t col1 = 2 * j1 + sv;
            const std::size_t col2 = 2 * j2 + sv;
            if (survives(r1, col1, r2, col2)) {
              out.data_[rOut + 2 * b + sv] = lhs.data_[r1 + col1];
              out.finite_[rOut + 2 * b + sv] = 1;
            }
          }
        }
      }
    }
    return out;
  }

private:
  std::size_t n_ = 0;
  std::size_t dim_ = 0;
  std::size_t stride_ = 0;
  std::vector<int64_t> data_;
  std::vector<std::uint8_t> finite_;
};

} // namespace sifa
} // namespace lotus

