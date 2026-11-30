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

/// Octagon matrix: 2n×2n, entry (i,j) = c means constraint term(j) - term(i) ≤
/// c where term(2k) = +v_k and term(2k+1) = -v_k; finite_ == 0 denotes +∞.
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

  enum class ClosureUpdate { Unchanged, Incremental, FullClosure, Bottom };

  /// Add term(j) - term(i) <= c, including its coherent counterpart, to an
  /// integer tight-closed matrix. Except for an already inconsistent matrix,
  /// the input must be consistent and closed; absent diagonal zeros are
  /// allowed. A consistent fast-path result remains tight-closed. Bottom is
  /// represented by a negative diagonal, as in strongClosureInPlace().
  ///
  /// Two directed-edge shortest-path updates followed by integer tightening
  /// cost O(dim()^2), with O(dim()) temporary storage. At extreme bounds the
  /// existing full closure's overflow-skipping policy is not equivalent to
  /// mathematical shortest paths. In that case use full closure unchanged,
  /// rather than silently changing its arithmetic semantics or promising
  /// canonical closure at those bounds. FullClosure can also produce bottom;
  /// callers can use hasNegativeSelfLoop() in every case.
  ClosureUpdate tightenAndClose(std::size_t i, std::size_t j, int64_t c) {
    if (i >= dim_ || j >= dim_)
      return ClosureUpdate::Unchanged;
    if (hasNegativeSelfLoop())
      return ClosureUpdate::Bottom;

    // With edge magnitudes bounded by B, a simple path has at most d-1
    // edges, and Floyd's sums use at most 2(d-1) edges. The two incremental
    // updates use at most three and then seven original bounds. This guard
    // certifies that both algorithms can use exact int64 arithmetic. It also
    // avoids relying on an overflow-skipping full closure being canonical.
    const __int128 divisor =
        std::max<__int128>(7, 2 * static_cast<__int128>(dim_));
    const int64_t safeMagnitude =
        static_cast<int64_t>(std::numeric_limits<int64_t>::max() / divisor);
    bool safe = c >= -safeMagnitude && c <= safeMagnitude;
    for (std::size_t row = 0; row < dim_ && safe; ++row)
      for (std::size_t col = 0; col < dim_; ++col) {
        const std::size_t at = row * stride_ + col;
        if (finite_[at] &&
            (data_[at] < -safeMagnitude || data_[at] > safeMagnitude)) {
          safe = false;
          break;
        }
      }
    if (!safe) {
      setMin(i, j, c);
      setMin(j ^ 1, i ^ 1, c);
      strongClosureInPlace();
      return ClosureUpdate::FullClosure;
    }

    for (std::size_t node = 0; node < dim_; ++node)
      setMin(node, node, 0);
    const auto old = get(i, j), coherent = get(j ^ 1, i ^ 1);
    if (old && *old <= c && coherent && *coherent <= c)
      return ClosureUpdate::Unchanged;

    std::vector<std::optional<int64_t>> incoming(dim_), outgoing(dim_);
    auto addDirectedEdge = [&](std::size_t from, std::size_t to) {
      if (auto previous = get(from, to))
        if (*previous <= c)
          return true;
      if (auto reverse = get(to, from))
        if (static_cast<__int128>(*reverse) + c < 0) {
          set(from, from, -1);
          return false;
        }
      // Snapshot both sides: each shortest path uses the new edge at most
      // once when no negative cycle exists. Reading updated rows here would
      // instead combine paths that already contain the newly added edge.
      for (std::size_t node = 0; node < dim_; ++node) {
        incoming[node] = get(node, from);
        outgoing[node] = get(to, node);
      }
      for (std::size_t row = 0; row < dim_; ++row) {
        if (!incoming[row])
          continue;
        for (std::size_t col = 0; col < dim_; ++col) {
          if (!outgoing[col])
            continue;
          // The headroom certificate guarantees representability. Keep the
          // intermediate wide so neither evaluation order can overflow.
          const __int128 bound =
              static_cast<__int128>(*incoming[row]) + c + *outgoing[col];
          setMin(row, col, static_cast<int64_t>(bound));
        }
      }
      return true;
    };
    if (!addDirectedEdge(i, j) || !addDirectedEdge(j ^ 1, i ^ 1))
      return ClosureUpdate::Bottom;
    tightenUnaryAndStrengthen();
    return hasNegativeSelfLoop() ? ClosureUpdate::Bottom
                                 : ClosureUpdate::Incremental;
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

  /// In-place strong closure partitioned by connected components (variable
  /// packing): unary-only variables close in O(1), and Floyd-Warshall runs
  /// independently inside each connected variable component.
  void strongClosureInPlace() {
    const std::size_t d = dim_;
    const std::size_t s = stride_;
    if (d == 0)
      return;

    // Coherence identifies the two graph encodings of each octagonal
    // constraint. It is required by both strong and integer tight closure.
    for (std::size_t i = 0; i < d; ++i) {
      setMin(i, i, 0);
      for (std::size_t j = 0; j < d; ++j)
        if (auto c = get(i, j))
          setMin(j ^ 1, i ^ 1, *c);
    }

    if (n_ == 1) {
      auto relaxSelf = [&](std::size_t a, std::size_t b) {
        if (finite_[a * s + b] && finite_[b * s + a]) {
          int64_t sum;
          if (!__builtin_add_overflow(data_[a * s + b], data_[b * s + a],
                                      &sum)) {
            const std::size_t diag = a * s + a;
            if (!finite_[diag] || sum < data_[diag]) {
              data_[diag] = sum;
              finite_[diag] = 1;
            }
          }
        }
      };
      relaxSelf(0, 1);
      relaxSelf(1, 0);
      tightenUnaryAndStrengthen();
      return;
    }

    std::vector<std::size_t> parent(n_);
    for (std::size_t v = 0; v < n_; ++v)
      parent[v] = v;
    auto findRoot = [&](std::size_t x) -> std::size_t {
      while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
      }
      return x;
    };
    auto uniteVars = [&](std::size_t a, std::size_t b) {
      a = findRoot(a);
      b = findRoot(b);
      if (a != b) {
        if (a < b)
          parent[b] = a;
        else
          parent[a] = b;
      }
    };

    for (std::size_t u = 0; u < n_; ++u) {
      const std::size_t r0 = (2 * u) * s;
      const std::size_t r1 = (2 * u + 1) * s;
      for (std::size_t v = u + 1; v < n_; ++v) {
        if (findRoot(u) == findRoot(v))
          continue;
        const std::size_t vr0 = (2 * v) * s;
        const std::size_t vr1 = (2 * v + 1) * s;
        if (finite_[r0 + 2 * v] || finite_[r0 + 2 * v + 1] ||
            finite_[r1 + 2 * v] || finite_[r1 + 2 * v + 1] ||
            finite_[vr0 + 2 * u] || finite_[vr0 + 2 * u + 1] ||
            finite_[vr1 + 2 * u] || finite_[vr1 + 2 * u + 1]) {
          uniteVars(u, v);
        }
      }
    }

    std::vector<std::vector<std::size_t>> compNodes(n_);
    for (std::size_t v = 0; v < n_; ++v) {
      const std::size_t r = findRoot(v);
      compNodes[r].push_back(2 * v);
      compNodes[r].push_back(2 * v + 1);
    }

    std::vector<std::size_t> inRows;
    std::vector<std::size_t> outCols;
    for (std::size_t root = 0; root < n_; ++root) {
      const auto &nodes = compNodes[root];
      if (nodes.empty())
        continue;
      if (nodes.size() == 2) {
        const std::size_t a = nodes[0], b = nodes[1];
        if (finite_[a * s + b] && finite_[b * s + a]) {
          int64_t sum;
          if (!__builtin_add_overflow(data_[a * s + b], data_[b * s + a],
                                      &sum)) {
            if (!finite_[a * s + a] || sum < data_[a * s + a]) {
              data_[a * s + a] = sum;
              finite_[a * s + a] = 1;
            }
            if (!finite_[b * s + b] || sum < data_[b * s + b]) {
              data_[b * s + b] = sum;
              finite_[b * s + b] = 1;
            }
          }
        }
        continue;
      }

      inRows.reserve(nodes.size());
      outCols.reserve(nodes.size());
      for (std::size_t k : nodes) {
        const std::size_t kRow = k * s;
        outCols.clear();
        for (std::size_t j : nodes) {
          if (finite_[kRow + j])
            outCols.push_back(j);
        }
        if (outCols.empty())
          continue;
        inRows.clear();
        for (std::size_t i : nodes) {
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
    tightenUnaryAndStrengthen();
  }

  /// Return connected variable packs (each vector lists variable indices 0..n-1
  /// connected by any binary constraint entry).
  std::vector<std::vector<std::size_t>> connectedComponents() const {
    std::vector<std::vector<std::size_t>> result;
    if (n_ == 0)
      return result;
    std::vector<std::size_t> parent(n_);
    for (std::size_t v = 0; v < n_; ++v)
      parent[v] = v;
    auto findRoot = [&](std::size_t x) -> std::size_t {
      while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
      }
      return x;
    };
    auto uniteVars = [&](std::size_t a, std::size_t b) {
      a = findRoot(a);
      b = findRoot(b);
      if (a != b) {
        if (a < b)
          parent[b] = a;
        else
          parent[a] = b;
      }
    };
    const std::size_t s = stride_;
    for (std::size_t u = 0; u < n_; ++u) {
      const std::size_t r0 = (2 * u) * s;
      const std::size_t r1 = (2 * u + 1) * s;
      for (std::size_t v = u + 1; v < n_; ++v) {
        if (findRoot(u) == findRoot(v))
          continue;
        const std::size_t vr0 = (2 * v) * s;
        const std::size_t vr1 = (2 * v + 1) * s;
        if (finite_[r0 + 2 * v] || finite_[r0 + 2 * v + 1] ||
            finite_[r1 + 2 * v] || finite_[r1 + 2 * v + 1] ||
            finite_[vr0 + 2 * u] || finite_[vr0 + 2 * u + 1] ||
            finite_[vr1 + 2 * u] || finite_[vr1 + 2 * u + 1]) {
          uniteVars(u, v);
        }
      }
    }
    std::vector<std::size_t> rootToOut(n_, n_);
    for (std::size_t v = 0; v < n_; ++v) {
      const std::size_t r = findRoot(v);
      if (rootToOut[r] == n_) {
        rootToOut[r] = result.size();
        result.emplace_back();
      }
      result[rootToOut[r]].push_back(v);
    }
    return result;
  }

  /// True iff \p varIdx participates in any finite binary constraint with
  /// another variable j != varIdx.
  bool hasBinaryConstraintOnVar(std::size_t varIdx) const {
    if (varIdx >= n_)
      return false;
    const std::size_t lo = 2 * varIdx, hi = 2 * varIdx + 1;
    const std::size_t loRow = lo * stride_, hiRow = hi * stride_;
    for (std::size_t j = 0; j < dim_; ++j) {
      if (j == lo || j == hi)
        continue;
      if (finite_[loRow + j] || finite_[hiRow + j])
        return true;
    }
    for (std::size_t i = 0; i < dim_; ++i) {
      if (i == lo || i == hi)
        continue;
      const std::size_t iRow = i * stride_;
      if (finite_[iRow + lo] || finite_[iRow + hi])
        return true;
    }
    return false;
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

  /// Exact image of a closed matrix under dst = sign * src + offset.
  /// Includes self assignments. Bounds outside int64_t are rounded outward;
  /// unrepresentable unary bounds remain an independent precision limit of
  /// the dense matrix representation. Node substitution preserves relations.
  void assignAffineFromClosed(std::size_t dst, std::size_t src, int sign,
                              int64_t offset) {
    if (dst >= n_ || src >= n_ || (sign != 1 && sign != -1))
      return;
    const OctagonMatrix before = *this;
    for (std::size_t i = 0; i < dim_; ++i)
      for (std::size_t j = 0; j < dim_; ++j) {
        if (i / 2 != dst && j / 2 != dst)
          continue;
        const bool replaceI = i / 2 == dst, replaceJ = j / 2 == dst;
        const std::size_t oldI =
            replaceI ? 2 * src + ((i & 1) ^ (sign < 0)) : i;
        const std::size_t oldJ =
            replaceJ ? 2 * src + ((j & 1) ^ (sign < 0)) : j;
        auto old =
            oldI == oldJ ? std::optional<int64_t>(0) : before.get(oldI, oldJ);
        const std::size_t at = i * stride_ + j;
        if (!old) {
          finite_[at] = 0;
          continue;
        }
        const __int128 deltaI =
            replaceI ? ((i & 1) ? -static_cast<__int128>(offset) : offset) : 0;
        const __int128 deltaJ =
            replaceJ ? ((j & 1) ? -static_cast<__int128>(offset) : offset) : 0;
        const __int128 value = static_cast<__int128>(*old) + deltaJ - deltaI;
        if (value > std::numeric_limits<int64_t>::max()) {
          finite_[at] = 0;
          continue;
        }
        data_[at] = value < std::numeric_limits<int64_t>::min()
                        ? std::numeric_limits<int64_t>::min()
                        : static_cast<int64_t>(value);
        finite_[at] = 1;
      }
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
                survives(col1 * lhs.stride_, d1, col2 * rhsClosed.stride_,
                         d2)) {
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

  /// Threshold widening: unary diagonal bounds that grew jump to the next
  /// threshold (2*T or -2*T) instead of immediately hitting +inf.
  static OctagonMatrix fusedWidenWithThresholds(
      const OctagonMatrix &lhs, const OctagonMatrix &rhsClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
      std::vector<std::size_t> &keptPositions,
      const std::vector<int64_t> &thresholds) {
    if (thresholds.empty())
      return fusedWiden(lhs, rhsClosed, sharedPairs, keptPositions);
    keptPositions.clear();
    const std::size_t M = sharedPairs.size();
    if (M == 0)
      return OctagonMatrix(0);

    auto floorDiv2 = [](int64_t num) -> int64_t {
      int64_t q = num / 2;
      int64_t r = num % 2;
      if (r != 0 && num < 0)
        --q;
      return q;
    };

    auto widenedEntry = [&](std::size_t u, int su, std::size_t v, int sv,
                            int64_t &outVal) -> bool {
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      const std::size_t j1 = sharedPairs[v].first;
      const std::size_t j2 = sharedPairs[v].second;
      const std::size_t r1 = (2 * i1 + su) * lhs.stride_;
      const std::size_t r2 = (2 * i2 + su) * rhsClosed.stride_;
      const std::size_t col1 = 2 * j1 + sv;
      const std::size_t col2 = 2 * j2 + sv;
      if (!lhs.finite_[r1 + col1] || !rhsClosed.finite_[r2 + col2])
        return false;
      const int64_t lVal = lhs.data_[r1 + col1];
      const int64_t rVal = rhsClosed.data_[r2 + col2];
      if (rVal <= lVal) {
        outVal = lVal;
        return true;
      }
      if (u == v && su != sv) {
        if (su == 1 && sv == 0) {
          // +2v <= rVal => v <= floor(rVal / 2). Jump to smallest T >=
          // ceil(rVal / 2).
          const int64_t needed =
              (rVal >= 0) ? (rVal / 2 + rVal % 2) : (rVal / 2);
          auto it =
              std::lower_bound(thresholds.begin(), thresholds.end(), needed);
          if (it != thresholds.end()) {
            int64_t twoT;
            if (!__builtin_mul_overflow(*it, int64_t{2}, &twoT) &&
                twoT >= rVal) {
              outVal = twoT;
              return true;
            }
          }
        } else {
          // -2v <= rVal => 2v >= -rVal => v >= ceil(-rVal / 2).
          // Largest T such that -2T >= rVal => 2T <= -rVal.
          int64_t negR;
          if (!__builtin_sub_overflow(int64_t{0}, rVal, &negR)) {
            const int64_t maxT = floorDiv2(negR);
            auto it =
                std::upper_bound(thresholds.begin(), thresholds.end(), maxT);
            if (it != thresholds.begin()) {
              const int64_t T = *std::prev(it);
              int64_t twoT, negTwoT;
              if (!__builtin_mul_overflow(T, int64_t{2}, &twoT) &&
                  !__builtin_sub_overflow(int64_t{0}, twoT, &negTwoT) &&
                  negTwoT >= rVal) {
                outVal = negTwoT;
                return true;
              }
            }
          }
        }
      }
      return false;
    };

    for (std::size_t u = 0; u < M; ++u) {
      bool constrained = false;
      int64_t dummy = 0;
      for (int su = 0; su < 2 && !constrained; ++su) {
        if (widenedEntry(u, su, u, su, dummy) && dummy < 0) {
          constrained = true;
          break;
        }
        for (std::size_t v = 0; v < M && !constrained; ++v) {
          for (int sv = 0; sv < 2; ++sv) {
            if (v == u && sv == su)
              continue;
            if (widenedEntry(u, su, v, sv, dummy) ||
                widenedEntry(v, sv, u, su, dummy)) {
              constrained = true;
              break;
            }
          }
        }
      }
      if (constrained)
        keptPositions.push_back(u);
    }

    const std::size_t K = keptPositions.size();
    if (K == 0)
      return OctagonMatrix(0);

    OctagonMatrix out(K);
    for (std::size_t a = 0; a < K; ++a) {
      const std::size_t u = keptPositions[a];
      for (int su = 0; su < 2; ++su) {
        const std::size_t rOut = (2 * a + su) * out.stride_;
        for (std::size_t b = 0; b < K; ++b) {
          const std::size_t v = keptPositions[b];
          for (int sv = 0; sv < 2; ++sv) {
            int64_t val = 0;
            if (widenedEntry(u, su, v, sv, val)) {
              out.data_[rOut + 2 * b + sv] = val;
              out.finite_[rOut + 2 * b + sv] = 1;
            }
          }
        }
      }
    }
    return out;
  }

  /// Narrowing over union of variables: \p pairs lists (optIdxA, optIdxB),
  /// using SIZE_MAX for absent variables. Keeps min(a, b) where finite.
  static OctagonMatrix fusedNarrow(
      const OctagonMatrix &aClosed, const OctagonMatrix &bClosed,
      const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
      std::vector<std::size_t> &keptPositions) {
    keptPositions.clear();
    const std::size_t M = unionPairs.size();
    if (M == 0)
      return OctagonMatrix(0);
    constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();

    auto narrowEntry = [&](std::size_t u, int su, std::size_t v, int sv,
                           int64_t &outVal) -> bool {
      const std::size_t i1 = unionPairs[u].first;
      const std::size_t i2 = unionPairs[u].second;
      const std::size_t j1 = unionPairs[v].first;
      const std::size_t j2 = unionPairs[v].second;
      bool has1 = (i1 != kNone && j1 != kNone);
      int64_t v1 = 0;
      if (has1) {
        const std::size_t idx1 =
            (2 * i1 + su) * aClosed.stride_ + (2 * j1 + sv);
        has1 = aClosed.finite_[idx1] != 0;
        v1 = aClosed.data_[idx1];
      }
      bool has2 = (i2 != kNone && j2 != kNone);
      int64_t v2 = 0;
      if (has2) {
        const std::size_t idx2 =
            (2 * i2 + su) * bClosed.stride_ + (2 * j2 + sv);
        has2 = bClosed.finite_[idx2] != 0;
        v2 = bClosed.data_[idx2];
      }
      if (has1 && has2) {
        outVal = std::min(v1, v2);
        return true;
      }
      if (has1) {
        outVal = v1;
        return true;
      }
      if (has2) {
        outVal = v2;
        return true;
      }
      return false;
    };

    for (std::size_t u = 0; u < M; ++u) {
      bool constrained = false;
      int64_t dummy = 0;
      for (int su = 0; su < 2 && !constrained; ++su) {
        if (narrowEntry(u, su, u, su, dummy) && dummy < 0) {
          constrained = true;
          break;
        }
        for (std::size_t v = 0; v < M && !constrained; ++v) {
          for (int sv = 0; sv < 2; ++sv) {
            if (v == u && sv == su)
              continue;
            if (narrowEntry(u, su, v, sv, dummy) ||
                narrowEntry(v, sv, u, su, dummy)) {
              constrained = true;
              break;
            }
          }
        }
      }
      if (constrained)
        keptPositions.push_back(u);
    }

    const std::size_t K = keptPositions.size();
    if (K == 0)
      return OctagonMatrix(0);
    OctagonMatrix out(K);
    for (std::size_t a = 0; a < K; ++a) {
      const std::size_t u = keptPositions[a];
      for (int su = 0; su < 2; ++su) {
        const std::size_t rOut = (2 * a + su) * out.stride_;
        for (std::size_t b = 0; b < K; ++b) {
          const std::size_t v = keptPositions[b];
          for (int sv = 0; sv < 2; ++sv) {
            int64_t val = 0;
            if (narrowEntry(u, su, v, sv, val)) {
              out.data_[rOut + 2 * b + sv] = val;
              out.finite_[rOut + 2 * b + sv] = 1;
            }
          }
        }
      }
    }
    return out;
  }

private:
  void tightenUnaryAndStrengthen() {
    auto floorHalf = [](int64_t x) {
      return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
    };
    for (std::size_t i = 0; i < dim_; ++i)
      if (auto c = get(i, i ^ 1))
        set(i, i ^ 1, 2 * floorHalf(*c));
    for (std::size_t i = 0; i < dim_; ++i) {
      auto a = get(i, i ^ 1), b = get(i ^ 1, i);
      if (a && b && static_cast<__int128>(*a) + *b < 0) {
        set(i, i, -1);
        return;
      }
    }
    // Includes pairs in different graph components: independent unary
    // bounds still imply binary octagonal constraints.
    for (std::size_t i = 0; i < dim_; ++i) {
      auto a = get(i, i ^ 1);
      if (!a)
        continue;
      for (std::size_t j = 0; j < dim_; ++j) {
        auto b = get(j ^ 1, j);
        if (!b)
          continue;
        const __int128 bound =
            static_cast<__int128>(floorHalf(*a)) + floorHalf(*b);
        if (bound >= std::numeric_limits<int64_t>::min() &&
            bound <= std::numeric_limits<int64_t>::max())
          setMin(i, j, static_cast<int64_t>(bound));
      }
    }
  }

  std::size_t n_ = 0;
  std::size_t dim_ = 0;
  std::size_t stride_ = 0;
  std::vector<int64_t> data_;
  std::vector<std::uint8_t> finite_;
};

} // namespace sifa
} // namespace lotus
