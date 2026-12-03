//===-- Verification/Plasma/Domain/Primitives/ZoneMatrix.cpp ----------------===//
//
// Out-of-line implementations for Split Difference-Bound Matrix (ZoneMatrix).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Primitives/ZoneMatrix.h"

#include "llvm/ADT/SmallVector.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>
#include <queue>
#include <tuple>

namespace lotus {
namespace plasma {

namespace {

int64_t clampI128ToI64(__int128 v) {
  constexpr __int128 kMin = std::numeric_limits<int64_t>::min();
  constexpr __int128 kMax = std::numeric_limits<int64_t>::max();
  if (v < kMin)
    return std::numeric_limits<int64_t>::min();
  if (v > kMax)
    return std::numeric_limits<int64_t>::max();
  return static_cast<int64_t>(v);
}

std::optional<int64_t> outwardSumBound(__int128 a, int64_t b) {
  const __int128 s = a + b;
  if (s > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return s < std::numeric_limits<int64_t>::min()
             ? std::numeric_limits<int64_t>::min()
             : static_cast<int64_t>(s);
}

std::optional<int64_t> outwardSubBound(__int128 a, int64_t b) {
  const __int128 s = a - b;
  if (s < std::numeric_limits<int64_t>::min())
    return std::nullopt;
  return s > std::numeric_limits<int64_t>::max()
             ? std::numeric_limits<int64_t>::max()
             : static_cast<int64_t>(s);
}

std::optional<int64_t>
widenUpperBound(int64_t prev, int64_t next,
                const std::vector<int64_t> &thresholds) {
  if (next <= prev)
    return prev;
  if (thresholds.empty())
    return std::nullopt;
  auto it = std::lower_bound(thresholds.begin(), thresholds.end(), next);
  if (it != thresholds.end())
    return *it;
  return std::nullopt;
}

std::optional<int64_t>
widenLowerBound(int64_t prev, int64_t next,
                const std::vector<int64_t> &thresholds) {
  if (next >= prev)
    return prev;
  if (thresholds.empty())
    return std::nullopt;
  // Largest threshold t <= next.
  auto it = std::upper_bound(thresholds.begin(), thresholds.end(), next);
  if (it != thresholds.begin())
    return *std::prev(it);
  return std::nullopt;
}

} // namespace

std::size_t ZoneMatrix::explicitBinaryEdgeCount() const {
  std::size_t total = 0;
  for (const auto &row : rows_)
    total += row.size();
  return total;
}

std::size_t ZoneMatrix::estimatedMemoryBytes() const {
  std::size_t bytes = rows_.capacity() * sizeof(rows_[0]) +
                      preds_.capacity() * sizeof(preds_[0]) +
                      lbVal_.capacity() * sizeof(int64_t) +
                      lbFinite_.capacity() * sizeof(std::uint8_t) +
                      ubVal_.capacity() * sizeof(int64_t) +
                      ubFinite_.capacity() * sizeof(std::uint8_t) +
                      potentials_.capacity() * sizeof(int64_t);
  for (const auto &row : rows_) {
    if (row.capacity() > 4)
      bytes += row.capacity() * sizeof(Entry);
  }
  for (const auto &pred : preds_) {
    if (pred.capacity() > 4)
      bytes += pred.capacity() * sizeof(std::size_t);
  }
  return bytes;
}

void ZoneMatrix::clear() {
  for (auto &row : rows_)
    row.clear();
  for (auto &pred : preds_)
    pred.clear();
  std::fill(lbVal_.begin(), lbVal_.end(), 0);
  std::fill(lbFinite_.begin(), lbFinite_.end(), 0);
  std::fill(ubVal_.begin(), ubVal_.end(), 0);
  std::fill(ubFinite_.begin(), ubFinite_.end(), 0);
  std::fill(potentials_.begin(), potentials_.end(), 0);
  explicitBottom_ = false;
  maybeNegSelfLoop_ = false;
  sparseClosed_ = true;
  potentialsValid_ = true;
}

void ZoneMatrix::initializeEmptyClosed() {
  clear();
}

void ZoneMatrix::resize(std::size_t nVars) {
  if (nVars == n_)
    return;
  if (nVars > n_) {
    rows_.resize(nVars);
    preds_.resize(nVars);
    lbVal_.resize(nVars, 0);
    lbFinite_.resize(nVars, 0);
    ubVal_.resize(nVars, 0);
    ubFinite_.resize(nVars, 0);
    if (potentialsValid_ && potentials_.size() == n_) {
      potentials_.resize(nVars, 0);
    } else {
      potentialsValid_ = false;
    }
    n_ = nVars;
    return;
  }
  for (std::size_t u = nVars; u < n_; ++u) {
    for (const Entry &e : rows_[u]) {
      if (e.col < nVars)
        removePred(e.col, u);
    }
    for (std::size_t r : preds_[u]) {
      if (r < nVars) {
        auto &row = rows_[r];
        auto *it = std::lower_bound(
            row.begin(), row.end(), u,
            [](const Entry &e, std::size_t t) { return e.col < t; });
        if (it != row.end() && it->col == u)
          row.erase(it);
      }
    }
  }
  rows_.resize(nVars);
  preds_.resize(nVars);
  lbVal_.resize(nVars);
  lbFinite_.resize(nVars);
  ubVal_.resize(nVars);
  ubFinite_.resize(nVars);
  if (potentials_.size() > nVars)
    potentials_.resize(nVars);
  n_ = nVars;
  sparseClosed_ = false;
}

void ZoneMatrix::appendVarInPlace() {
  ++n_;
  rows_.emplace_back();
  preds_.emplace_back();
  lbVal_.push_back(0);
  lbFinite_.push_back(0);
  ubVal_.push_back(0);
  ubFinite_.push_back(0);
  if (potentialsValid_ && potentials_.size() + 1 == n_) {
    potentials_.push_back(0);
  } else {
    potentialsValid_ = false;
  }
}

void ZoneMatrix::appendVarPreservingClosureInPlace() {
  appendVarInPlace();
  // An isolated unconstrained variable with no binary edges or unary bounds
  // preserves closure invariants immediately.
}

void ZoneMatrix::shrinkToFit() {
  rows_.shrink_to_fit();
  preds_.shrink_to_fit();
  lbVal_.shrink_to_fit();
  lbFinite_.shrink_to_fit();
  ubVal_.shrink_to_fit();
  ubFinite_.shrink_to_fit();
  potentials_.shrink_to_fit();
}

std::optional<int64_t> ZoneMatrix::getExplicitDiff(std::size_t i,
                                                   std::size_t j) const {
  if (i >= n_ || j >= n_)
    return std::nullopt;
  const auto &row = rows_[i];
  const auto *it = std::lower_bound(
      row.begin(), row.end(), j,
      [](const Entry &e, std::size_t t) { return e.col < t; });
  if (it != row.end() && it->col == j)
    return it->val;
  return std::nullopt;
}

std::optional<int64_t> ZoneMatrix::getDiff(std::size_t i,
                                           std::size_t j) const {
  if (i >= n_ || j >= n_)
    return std::nullopt;
  if (i == j) {
    if (explicitBottom_)
      return int64_t{-1};
    auto d = getExplicitDiff(i, i);
    if (d && *d < 0)
      return *d;
    return int64_t{0};
  }
  auto res = getExplicitDiff(i, j);
  if (ubFinite_[j] && lbFinite_[i]) {
    const __int128 bound =
        static_cast<__int128>(ubVal_[j]) - static_cast<__int128>(lbVal_[i]);
    if (bound <= std::numeric_limits<int64_t>::max()) {
      const int64_t clamped =
          bound < std::numeric_limits<int64_t>::min()
              ? std::numeric_limits<int64_t>::min()
              : static_cast<int64_t>(bound);
      if (!res || clamped < *res)
        res = clamped;
    }
  }
  return res;
}

void ZoneMatrix::addPred(std::size_t col, std::size_t row) {
  auto &pred = preds_[col];
  auto *it = std::lower_bound(pred.begin(), pred.end(), row);
  if (it == pred.end() || *it != row)
    pred.insert(it, row);
}

void ZoneMatrix::removePred(std::size_t col, std::size_t row) {
  auto &pred = preds_[col];
  auto *it = std::lower_bound(pred.begin(), pred.end(), row);
  if (it != pred.end() && *it == row)
    pred.erase(it);
}

void ZoneMatrix::setExplicitDiff(std::size_t i, std::size_t j, int64_t c) {
  if (i == j) {
    if (c < 0) {
      explicitBottom_ = true;
      maybeNegSelfLoop_ = true;
    }
    return;
  }
  auto &row = rows_[i];
  auto *it = std::lower_bound(
      row.begin(), row.end(), j,
      [](const Entry &e, std::size_t t) { return e.col < t; });
  if (it != row.end() && it->col == j) {
    it->val = c;
  } else {
    row.insert(it, Entry{j, c});
    addPred(j, i);
  }
}

void ZoneMatrix::setMinExplicitDiff(std::size_t i, std::size_t j, int64_t c) {
  if (i == j) {
    if (c < 0) {
      explicitBottom_ = true;
      maybeNegSelfLoop_ = true;
    }
    return;
  }
  auto &row = rows_[i];
  auto *it = std::lower_bound(
      row.begin(), row.end(), j,
      [](const Entry &e, std::size_t t) { return e.col < t; });
  if (it != row.end() && it->col == j) {
    if (c < it->val)
      it->val = c;
  } else {
    row.insert(it, Entry{j, c});
    addPred(j, i);
  }
}

void ZoneMatrix::setDiff(std::size_t i, std::size_t j, int64_t c) {
  if (i >= n_ || j >= n_)
    return;
  setExplicitDiff(i, j, c);
  sparseClosed_ = false;
  potentialsValid_ = false;
}

void ZoneMatrix::setMinDiff(std::size_t i, std::size_t j, int64_t c) {
  if (i >= n_ || j >= n_)
    return;
  setMinExplicitDiff(i, j, c);
  sparseClosed_ = false;
  potentialsValid_ = false;
}

void ZoneMatrix::setUnary(std::size_t i, std::optional<int64_t> lo,
                          std::optional<int64_t> hi) {
  if (i >= n_)
    return;
  if (lo) {
    lbVal_[i] = *lo;
    lbFinite_[i] = 1;
  } else {
    lbFinite_[i] = 0;
  }
  if (hi) {
    ubVal_[i] = *hi;
    ubFinite_[i] = 1;
  } else {
    ubFinite_[i] = 0;
  }
  sparseClosed_ = false;
}

void ZoneMatrix::tightenUnaryRaw(std::size_t i, std::optional<int64_t> lo,
                                 std::optional<int64_t> hi) {
  if (i >= n_)
    return;
  if (lo && (!lbFinite_[i] || *lo > lbVal_[i])) {
    lbVal_[i] = *lo;
    lbFinite_[i] = 1;
    sparseClosed_ = false;
  }
  if (hi && (!ubFinite_[i] || *hi < ubVal_[i])) {
    ubVal_[i] = *hi;
    ubFinite_[i] = 1;
    sparseClosed_ = false;
  }
}

bool ZoneMatrix::isInfeasible() const {
  if (explicitBottom_)
    return true;
  if (maybeNegSelfLoop_) {
    for (std::size_t i = 0; i < n_; ++i) {
      auto d = getExplicitDiff(i, i);
      if (d && *d < 0)
        return true;
    }
    maybeNegSelfLoop_ = false;
  }
  for (std::size_t i = 0; i < n_; ++i) {
    if (lbFinite_[i] && ubFinite_[i] && lbVal_[i] > ubVal_[i])
      return true;
  }
  return false;
}

bool ZoneMatrix::hasAnyConstraintOnVar(std::size_t idx) const noexcept {
  if (idx >= n_)
    return false;
  return lbFinite_[idx] || ubFinite_[idx] || !rows_[idx].empty() ||
         !preds_[idx].empty();
}

bool ZoneMatrix::hasBinaryConstraintOnVar(std::size_t idx) const noexcept {
  if (idx >= n_)
    return false;
  return !rows_[idx].empty() || !preds_[idx].empty();
}

void ZoneMatrix::finalizeRowsAndPreds() {
  maybeNegSelfLoop_ = false;
  for (std::size_t col = 0; col < n_; ++col)
    preds_[col].clear();
  for (std::size_t r = 0; r < n_; ++r) {
    auto &row = rows_[r];
    if (row.empty())
      continue;
    if (row.size() > 1) {
      bool sortedUnique = true;
      for (std::size_t idx = 1; idx < row.size(); ++idx) {
        if (row[idx].col <= row[idx - 1].col || row[idx].col == r ||
            row[idx - 1].col == r) {
          sortedUnique = false;
          break;
        }
      }
      if (!sortedUnique) {
        std::sort(row.begin(), row.end(),
                  [](const Entry &a, const Entry &b) { return a.col < b.col; });
        std::size_t write = 0;
        bool hasWrite = false;
        for (std::size_t read = 0; read < row.size(); ++read) {
          if (row[read].col == r) {
            if (row[read].val < 0) {
              explicitBottom_ = true;
              maybeNegSelfLoop_ = true;
            }
            continue;
          }
          if (!hasWrite) {
            row[0] = row[read];
            write = 0;
            hasWrite = true;
          } else if (row[read].col == row[write].col) {
            if (row[read].val < row[write].val)
              row[write].val = row[read].val;
          } else {
            row[++write] = row[read];
          }
        }
        row.resize(hasWrite ? write + 1 : 0);
      }
    } else if (row[0].col == r) {
      if (row[0].val < 0) {
        explicitBottom_ = true;
        maybeNegSelfLoop_ = true;
      }
      row.clear();
    }
    for (const Entry &e : row)
      preds_[e.col].push_back(r);
  }
}

bool ZoneMatrix::setIsolatedUnaryClosed(std::size_t idx,
                                        std::optional<int64_t> lo,
                                        std::optional<int64_t> hi) {
  if (idx >= n_)
    return true;
  if (explicitBottom_)
    return false;
  if (lo && (!lbFinite_[idx] || *lo > lbVal_[idx])) {
    lbVal_[idx] = *lo;
    lbFinite_[idx] = 1;
  }
  if (hi && (!ubFinite_[idx] || *hi < ubVal_[idx])) {
    ubVal_[idx] = *hi;
    ubFinite_[idx] = 1;
  }
  if (lbFinite_[idx] && ubFinite_[idx] && lbVal_[idx] > ubVal_[idx]) {
    explicitBottom_ = true;
    sparseClosed_ = false;
    return false;
  }
  return true;
}

bool ZoneMatrix::propagateUnaryOverVars(const std::size_t *vars,
                                        std::size_t count) {
  if (explicitBottom_)
    return false;
  for (std::size_t p = 0; p < count; ++p) {
    const std::size_t v = vars[p];
    if (lbFinite_[v] && ubFinite_[v] && lbVal_[v] > ubVal_[v]) {
      explicitBottom_ = true;
      return false;
    }
  }
  // Propagate ub_q <= ub_p + d(p, q) and lb_p >= lb_q - d(p, q) along closed
  // explicit binary edges via an in-component SPFA queue.
  llvm::SmallVector<std::uint8_t, 64> inComp(n_, 0);
  llvm::SmallVector<std::uint8_t, 64> inQueue(n_, 0);
  llvm::SmallVector<std::size_t, 32> queue;
  for (std::size_t p = 0; p < count; ++p) {
    const std::size_t v = vars[p];
    inComp[v] = 1;
    if (lbFinite_[v] || ubFinite_[v]) {
      queue.push_back(v);
      inQueue[v] = 1;
    }
  }
  for (std::size_t head = 0; head < queue.size(); ++head) {
    const std::size_t u = queue[head];
    inQueue[u] = 0;
    if (ubFinite_[u]) {
      for (const Entry &e : rows_[u]) {
        const std::size_t w = e.col;
        if (!inComp[w])
          continue;
        if (auto cand = outwardSumBound(static_cast<__int128>(ubVal_[u]), e.val)) {
          if (!ubFinite_[w] || *cand < ubVal_[w]) {
            ubVal_[w] = *cand;
            ubFinite_[w] = 1;
            if (lbFinite_[w] && lbVal_[w] > ubVal_[w]) {
              explicitBottom_ = true;
              return false;
            }
            if (!inQueue[w]) {
              inQueue[w] = 1;
              queue.push_back(w);
            }
          }
        }
      }
    }
    if (lbFinite_[u]) {
      for (std::size_t r : preds_[u]) {
        if (!inComp[r])
          continue;
        auto wOpt = getExplicitDiff(r, u);
        if (!wOpt)
          continue;
        if (auto cand = outwardSubBound(static_cast<__int128>(lbVal_[u]), *wOpt)) {
          if (!lbFinite_[r] || *cand > lbVal_[r]) {
            lbVal_[r] = *cand;
            lbFinite_[r] = 1;
            if (ubFinite_[r] && lbVal_[r] > ubVal_[r]) {
              explicitBottom_ = true;
              return false;
            }
            if (!inQueue[r]) {
              inQueue[r] = 1;
              queue.push_back(r);
            }
          }
        }
      }
    }
  }
  return true;
}

bool ZoneMatrix::propagateUnaryAlongBinaryFrom(std::size_t src,
                                               std::size_t dst) {
  llvm::SmallVector<std::size_t, 32> compVars;
  llvm::SmallVector<std::uint8_t, 64> visited(n_, 0);
  auto push = [&](std::size_t v) {
    if (v < n_ && !visited[v]) {
      visited[v] = 1;
      compVars.push_back(v);
    }
  };
  push(src);
  push(dst);
  for (std::size_t head = 0; head < compVars.size(); ++head) {
    const std::size_t v = compVars[head];
    for (const Entry &e : rows_[v])
      push(e.col);
    for (std::size_t r : preds_[v])
      push(r);
  }
  return propagateUnaryOverVars(compVars.data(), compVars.size());
}

ZoneMatrix::ClosureUpdate ZoneMatrix::tightenUnaryAndClose(
    std::size_t i, std::optional<int64_t> lo, std::optional<int64_t> hi) {
  if (i >= n_)
    return ClosureUpdate::Unchanged;
  if (isInfeasible()) {
    explicitBottom_ = true;
    sparseClosed_ = false;
    return ClosureUpdate::Bottom;
  }
  const bool tightenLo = lo && (!lbFinite_[i] || *lo > lbVal_[i]);
  const bool tightenHi = hi && (!ubFinite_[i] || *hi < ubVal_[i]);
  if (!tightenLo && !tightenHi)
    return ClosureUpdate::Unchanged;

  if (tightenLo) {
    lbVal_[i] = *lo;
    lbFinite_[i] = 1;
  }
  if (tightenHi) {
    ubVal_[i] = *hi;
    ubFinite_[i] = 1;
  }
  if (lbFinite_[i] && ubFinite_[i] && lbVal_[i] > ubVal_[i]) {
    explicitBottom_ = true;
    sparseClosed_ = false;
    return ClosureUpdate::Bottom;
  }
  if (!sparseClosed_) {
    strongClosureInPlace();
    return isInfeasible() ? ClosureUpdate::Bottom : ClosureUpdate::FullClosure;
  }
  if (!hasBinaryConstraintOnVar(i))
    return ClosureUpdate::Incremental;

  // Since binary edges are closed, single-pass propagation from i's edges
  // reaches every reachable node; use SPFA queue inside component to also handle
  // saturated edges cleanly.
  if (!propagateUnaryAlongBinaryFrom(i, i)) {
    sparseClosed_ = false;
    return ClosureUpdate::Bottom;
  }
  return ClosureUpdate::Incremental;
}

bool ZoneMatrix::relaxDirectedEdgeSparse(std::size_t from, std::size_t to,
                                         int64_t c) {
  if (from == to) {
    if (c < 0) {
      explicitBottom_ = true;
      maybeNegSelfLoop_ = true;
      sparseClosed_ = false;
      potentialsValid_ = false;
      return false;
    }
    return true;
  }
  if (auto rev = getExplicitDiff(to, from)) {
    if (static_cast<__int128>(*rev) + c < 0) {
      explicitBottom_ = true;
      maybeNegSelfLoop_ = true;
      sparseClosed_ = false;
      potentialsValid_ = false;
      return false;
    }
  }

  llvm::SmallVector<std::pair<std::size_t, int64_t>, 32> incoming;
  incoming.reserve(preds_[from].size() + 1);
  incoming.emplace_back(from, 0);
  for (std::size_t src : preds_[from]) {
    if (src == from)
      continue;
    if (auto w = getExplicitDiff(src, from))
      incoming.emplace_back(src, *w);
  }

  llvm::SmallVector<std::pair<std::size_t, int64_t>, 32> outgoing;
  outgoing.reserve(rows_[to].size() + 1);
  outgoing.emplace_back(to, 0);
  for (const Entry &e : rows_[to]) {
    if (e.col == to)
      continue;
    outgoing.emplace_back(e.col, e.val);
  }

  for (const auto &in : incoming) {
    const std::size_t row = in.first;
    const __int128 inVal = static_cast<__int128>(in.second) + c;
    for (const auto &out : outgoing) {
      const std::size_t col = out.first;
      const __int128 bound = inVal + out.second;
      if (row == col) {
        if (bound < 0) {
          explicitBottom_ = true;
          maybeNegSelfLoop_ = true;
          sparseClosed_ = false;
          potentialsValid_ = false;
          return false;
        }
        continue;
      }
      if (bound <= std::numeric_limits<int64_t>::max()) {
        setMinExplicitDiff(row, col, clampI128ToI64(bound));
      }
    }
  }
  return true;
}

ZoneMatrix::ClosureUpdate ZoneMatrix::tightenDiffAndClose(std::size_t i,
                                                          std::size_t j,
                                                          int64_t c) {
  if (i >= n_ || j >= n_)
    return ClosureUpdate::Unchanged;
  if (isInfeasible()) {
    explicitBottom_ = true;
    sparseClosed_ = false;
    return ClosureUpdate::Bottom;
  }
  if (i == j) {
    if (c < 0) {
      explicitBottom_ = true;
      maybeNegSelfLoop_ = true;
      sparseClosed_ = false;
      return ClosureUpdate::Bottom;
    }
    return ClosureUpdate::Unchanged;
  }
  if (sparseClosed_) {
    if (auto old = getDiff(i, j)) {
      if (*old <= c)
        return ClosureUpdate::Unchanged;
    }
  }

  // Collect connected component of {i, j}.
  llvm::SmallVector<std::uint8_t, 64> visited(n_, 0);
  llvm::SmallVector<std::size_t, 32> compVars;
  auto push = [&](std::size_t v) {
    if (v < n_ && !visited[v]) {
      visited[v] = 1;
      compVars.push_back(v);
    }
  };
  push(i);
  push(j);
  for (std::size_t head = 0; head < compVars.size(); ++head) {
    const std::size_t v = compVars[head];
    for (const Entry &e : rows_[v])
      push(e.col);
    for (std::size_t r : preds_[v])
      push(r);
  }

  const std::size_t m = compVars.size();
  const __int128 divisor =
      std::max<__int128>(5, 2 * static_cast<__int128>(m));
  const int64_t safeMag =
      static_cast<int64_t>(std::numeric_limits<int64_t>::max() / divisor);
  bool safe = c >= -safeMag && c <= safeMag;
  for (std::size_t idx = 0; idx < m && safe; ++idx) {
    const std::size_t v = compVars[idx];
    if ((lbFinite_[v] && (lbVal_[v] < -safeMag || lbVal_[v] > safeMag)) ||
        (ubFinite_[v] && (ubVal_[v] < -safeMag || ubVal_[v] > safeMag))) {
      safe = false;
      break;
    }
    for (const Entry &e : rows_[v]) {
      if (e.val < -safeMag || e.val > safeMag) {
        safe = false;
        break;
      }
    }
  }

  if (!safe || !sparseClosed_) {
    setMinExplicitDiff(i, j, c);
    if (!sparseClosed_) {
      strongClosureInPlace();
    } else {
      std::sort(compVars.begin(), compVars.end());
      llvm::SmallVector<std::size_t, 64> varToLocal(n_, n_);
      for (std::size_t idx = 0; idx < m; ++idx)
        varToLocal[compVars[idx]] = idx;
      if (!closeComponentWide128(compVars.data(), m, varToLocal.data()) ||
          !propagateUnaryOverVars(compVars.data(), m)) {
        explicitBottom_ = true;
        sparseClosed_ = false;
        potentialsValid_ = false;
        return ClosureUpdate::Bottom;
      }
      potentialsValid_ = false;
    }
    return isInfeasible() ? ClosureUpdate::Bottom : ClosureUpdate::FullClosure;
  }

  if (!relaxDirectedEdgeSparse(i, j, c)) {
    explicitBottom_ = true;
    sparseClosed_ = false;
    return ClosureUpdate::Bottom;
  }
  if (!propagateUnaryOverVars(compVars.data(), m)) {
    explicitBottom_ = true;
    sparseClosed_ = false;
    return ClosureUpdate::Bottom;
  }
  potentialsValid_ = false;
  return ClosureUpdate::Incremental;
}

bool ZoneMatrix::assignVarOffsetFromClosed(std::size_t dst, std::size_t src,
                                           int64_t offset) {
  if (dst >= n_ || src >= n_ || dst == src || !sparseClosed_)
    return false;
  if (isInfeasible())
    return false;

  int64_t negOffset = 0;
  if (__builtin_sub_overflow(int64_t{0}, offset, &negOffset))
    return false;

  const auto srcLo = getLo(src);
  const auto srcHi = getHi(src);
  const std::optional<int64_t> dstLo =
      srcLo ? outwardSumBound(static_cast<__int128>(*srcLo), offset)
            : std::nullopt;
  const std::optional<int64_t> dstHi =
      srcHi ? outwardSumBound(static_cast<__int128>(*srcHi), offset)
            : std::nullopt;

  // Save src's incident binary edges before relaxing dst.
  llvm::SmallVector<std::pair<std::size_t, int64_t>, 16> outEdges;
  for (const Entry &e : rows_[src]) {
    if (e.col != src && e.col != dst) {
      const __int128 w = static_cast<__int128>(e.val) - offset;
      if (w >= std::numeric_limits<int64_t>::min() &&
          w <= std::numeric_limits<int64_t>::max())
        outEdges.emplace_back(e.col, static_cast<int64_t>(w));
    }
  }
  llvm::SmallVector<std::pair<std::size_t, int64_t>, 16> inEdges;
  for (std::size_t p : preds_[src]) {
    if (p != src && p != dst) {
      if (auto wOpt = getExplicitDiff(p, src)) {
        const __int128 w = static_cast<__int128>(*wOpt) + offset;
        if (w >= std::numeric_limits<int64_t>::min() &&
            w <= std::numeric_limits<int64_t>::max())
          inEdges.emplace_back(p, static_cast<int64_t>(w));
      }
    }
  }

  relaxVarInPlace(dst);
  if (dstLo) {
    lbVal_[dst] = *dstLo;
    lbFinite_[dst] = 1;
  }
  if (dstHi) {
    ubVal_[dst] = *dstHi;
    ubFinite_[dst] = 1;
  }
  // dst - src <= offset  ==> row = src, col = dst
  setExplicitDiff(src, dst, offset);
  // src - dst <= -offset ==> row = dst, col = src
  setExplicitDiff(dst, src, negOffset);
  for (const auto &e : outEdges)
    setExplicitDiff(dst, e.first, e.second);
  for (const auto &e : inEdges)
    setExplicitDiff(e.first, dst, e.second);
  potentialsValid_ = false;
  return true;
}

void ZoneMatrix::shiftVarInPlaceFromClosed(std::size_t idx, int64_t offset) {
  if (idx >= n_ || offset == 0)
    return;
  const bool wasClosed = sparseClosed_;
  if (lbFinite_[idx]) {
    const __int128 shifted = static_cast<__int128>(lbVal_[idx]) + offset;
    if (shifted < std::numeric_limits<int64_t>::min() ||
        shifted > std::numeric_limits<int64_t>::max()) {
      lbFinite_[idx] = 0;
    } else {
      lbVal_[idx] = static_cast<int64_t>(shifted);
    }
  }
  if (ubFinite_[idx]) {
    const __int128 shifted = static_cast<__int128>(ubVal_[idx]) + offset;
    if (shifted < std::numeric_limits<int64_t>::min() ||
        shifted > std::numeric_limits<int64_t>::max()) {
      ubFinite_[idx] = 0;
    } else {
      ubVal_[idx] = static_cast<int64_t>(shifted);
    }
  }
  // v' - p = (v - p) + offset; q - v' = (q - v) - offset
  auto &outRow = rows_[idx];
  for (std::size_t k = 0; k < outRow.size();) {
    const __int128 w = static_cast<__int128>(outRow[k].val) - offset;
    if (w > std::numeric_limits<int64_t>::max() ||
        w < std::numeric_limits<int64_t>::min()) {
      removePred(outRow[k].col, idx);
      outRow.erase(outRow.begin() + k);
    } else {
      outRow[k].val = static_cast<int64_t>(w);
      ++k;
    }
  }
  llvm::SmallVector<std::size_t, 16> ps(preds_[idx].begin(), preds_[idx].end());
  for (std::size_t p : ps) {
    auto &prow = rows_[p];
    auto *it = std::lower_bound(
        prow.begin(), prow.end(), idx,
        [](const Entry &e, std::size_t t) { return e.col < t; });
    if (it != prow.end() && it->col == idx) {
      const __int128 w = static_cast<__int128>(it->val) + offset;
      if (w > std::numeric_limits<int64_t>::max() ||
          w < std::numeric_limits<int64_t>::min()) {
        prow.erase(it);
        removePred(idx, p);
      } else {
        it->val = static_cast<int64_t>(w);
      }
    }
  }
  potentialsValid_ = false;
  sparseClosed_ = wasClosed;
}

void ZoneMatrix::relaxVarInPlace(std::size_t idx) {
  if (idx >= n_)
    return;
  for (const Entry &e : rows_[idx])
    removePred(e.col, idx);
  rows_[idx].clear();

  llvm::SmallVector<std::size_t, 16> ps(preds_[idx].begin(), preds_[idx].end());
  for (std::size_t r : ps) {
    auto &row = rows_[r];
    auto *it = std::lower_bound(
        row.begin(), row.end(), idx,
        [](const Entry &e, std::size_t t) { return e.col < t; });
    if (it != row.end() && it->col == idx)
      row.erase(it);
  }
  preds_[idx].clear();
  lbFinite_[idx] = 0;
  ubFinite_[idx] = 0;
  if (potentialsValid_ && idx < potentials_.size())
    potentials_[idx] = 0;
}

bool ZoneMatrix::closeComponentInt64(const std::size_t *vars, std::size_t m,
                                     const std::size_t *varToLocal) {
  constexpr std::size_t kStackMaxM = 48;
  int64_t stackDist[kStackMaxM * kStackMaxM];
  std::uint8_t stackFin[kStackMaxM * kStackMaxM];
  std::vector<int64_t> heapDist;
  std::vector<std::uint8_t> heapFin;
  int64_t *dist = stackDist;
  std::uint8_t *fin = stackFin;
  const std::size_t m2 = m * m;
  if (m > kStackMaxM) {
    heapDist.resize(m2);
    heapFin.resize(m2, 0);
    dist = heapDist.data();
    fin = heapFin.data();
  } else {
    std::memset(fin, 0, m2);
  }

  for (std::size_t p = 0; p < m; ++p) {
    dist[p * m + p] = 0;
    fin[p * m + p] = 1;
  }
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t pRow = p * m;
    for (const Entry &e : rows_[vars[p]]) {
      const std::size_t q = varToLocal[e.col];
      if (q < m) {
        if (!fin[pRow + q] || e.val < dist[pRow + q]) {
          dist[pRow + q] = e.val;
          fin[pRow + q] = 1;
          if (p == q && e.val < 0) {
            explicitBottom_ = true;
            return false;
          }
        }
      }
    }
  }

  llvm::SmallVector<std::size_t, 48> inRows, outCols;
  for (std::size_t k = 0; k < m; ++k) {
    const std::size_t kRow = k * m;
    outCols.clear();
    for (std::size_t j = 0; j < m; ++j)
      if (fin[kRow + j])
        outCols.push_back(j);
    if (outCols.empty())
      continue;
    inRows.clear();
    for (std::size_t i = 0; i < m; ++i)
      if (fin[i * m + k])
        inRows.push_back(i);
    if (inRows.empty())
      continue;
    bool negCycle = false;
    for (std::size_t i : inRows) {
      const std::size_t iRow = i * m;
      const int64_t ik = dist[iRow + k];
      for (std::size_t j : outCols) {
        const int64_t sum = ik + dist[kRow + j];
        const std::size_t ij = iRow + j;
        if (!fin[ij] || sum < dist[ij]) {
          dist[ij] = sum;
          fin[ij] = 1;
          if (i == j && sum < 0)
            negCycle = true;
        }
      }
    }
    if (negCycle) {
      explicitBottom_ = true;
      return false;
    }
  }

  bool sorted = true;
  for (std::size_t p = 1; p < m; ++p) {
    if (vars[p] < vars[p - 1]) {
      sorted = false;
      break;
    }
  }
  for (std::size_t p = 0; p < m; ++p)
    preds_[vars[p]].clear();
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t globalI = vars[p];
    auto &row = rows_[globalI];
    row.clear();
    for (std::size_t q = 0; q < m; ++q) {
      if (p == q || !fin[p * m + q])
        continue;
      const std::size_t globalJ = vars[q];
      row.push_back(Entry{globalJ, dist[p * m + q]});
      preds_[globalJ].push_back(globalI);
    }
    if (!sorted) {
      std::sort(row.begin(), row.end(),
                [](const Entry &a, const Entry &b) { return a.col < b.col; });
    }
  }
  if (!sorted) {
    for (std::size_t p = 0; p < m; ++p) {
      auto &pred = preds_[vars[p]];
      std::sort(pred.begin(), pred.end());
    }
  }
  return true;
}

bool ZoneMatrix::closeComponentWide128(const std::size_t *vars, std::size_t m,
                                       const std::size_t *varToLocal) {
  std::vector<__int128> dist(m * m, 0);
  std::vector<std::uint8_t> fin(m * m, 0);
  const __int128 kWideLimit = static_cast<__int128>(1) << 120;

  for (std::size_t p = 0; p < m; ++p) {
    dist[p * m + p] = 0;
    fin[p * m + p] = 1;
  }
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t pRow = p * m;
    for (const Entry &e : rows_[vars[p]]) {
      const std::size_t q = varToLocal[e.col];
      if (q < m) {
        const __int128 w = static_cast<__int128>(e.val);
        if (!fin[pRow + q] || w < dist[pRow + q]) {
          dist[pRow + q] = w;
          fin[pRow + q] = 1;
          if (p == q && w < 0) {
            explicitBottom_ = true;
            return false;
          }
        }
      }
    }
  }

  std::vector<std::size_t> inRows, outCols;
  inRows.reserve(m);
  outCols.reserve(m);
  for (std::size_t k = 0; k < m; ++k) {
    const std::size_t kRow = k * m;
    outCols.clear();
    for (std::size_t j = 0; j < m; ++j)
      if (fin[kRow + j])
        outCols.push_back(j);
    if (outCols.empty())
      continue;
    inRows.clear();
    for (std::size_t i = 0; i < m; ++i)
      if (fin[i * m + k])
        inRows.push_back(i);
    if (inRows.empty())
      continue;
    for (std::size_t i : inRows) {
      const std::size_t iRow = i * m;
      const __int128 ik = dist[iRow + k];
      for (std::size_t j : outCols) {
        __int128 sum = ik + dist[kRow + j];
        if (sum < -kWideLimit)
          sum = -kWideLimit;
        else if (sum > kWideLimit)
          sum = kWideLimit;
        const std::size_t ij = iRow + j;
        if (!fin[ij] || sum < dist[ij]) {
          dist[ij] = sum;
          fin[ij] = 1;
          if (i == j && sum < 0) {
            explicitBottom_ = true;
            return false;
          }
        }
      }
    }
  }

  constexpr __int128 kI64Max = std::numeric_limits<int64_t>::max();
  for (std::size_t p = 0; p < m; ++p)
    preds_[vars[p]].clear();
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t globalI = vars[p];
    auto &row = rows_[globalI];
    row.clear();
    for (std::size_t q = 0; q < m; ++q) {
      if (p == q || !fin[p * m + q])
        continue;
      const __int128 w = dist[p * m + q];
      if (w > kI64Max)
        continue;
      const int64_t val = clampI128ToI64(w);
      const std::size_t globalJ = vars[q];
      row.push_back(Entry{globalJ, val});
      preds_[globalJ].push_back(globalI);
    }
    std::sort(row.begin(), row.end(),
              [](const Entry &a, const Entry &b) { return a.col < b.col; });
  }
  for (std::size_t p = 0; p < m; ++p) {
    auto &pred = preds_[vars[p]];
    std::sort(pred.begin(), pred.end());
  }
  return true;
}

void ZoneMatrix::strongClosureInPlace() {
  if (sparseClosed_)
    return;
  if (isInfeasible()) {
    explicitBottom_ = true;
    sparseClosed_ = false;
    potentialsValid_ = false;
    return;
  }
  if (n_ == 0) {
    sparseClosed_ = true;
    potentialsValid_ = true;
    return;
  }

  llvm::SmallVector<std::size_t, 64> parent(n_);
  for (std::size_t v = 0; v < n_; ++v)
    parent[v] = v;
  auto findRoot = [&](std::size_t x) -> std::size_t {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  };
  for (std::size_t i = 0; i < n_; ++i) {
    for (const Entry &e : rows_[i]) {
      const std::size_t ri = findRoot(i);
      const std::size_t rj = findRoot(e.col);
      if (ri != rj) {
        if (ri < rj)
          parent[rj] = ri;
        else
          parent[ri] = rj;
      }
    }
  }

  llvm::SmallVector<std::size_t, 64> compHead(n_, n_);
  llvm::SmallVector<std::size_t, 64> nextVar(n_, n_);
  llvm::SmallVector<std::size_t, 64> compCount(n_, 0);
  for (std::size_t v = n_; v-- > 0;) {
    const std::size_t r = findRoot(v);
    nextVar[v] = compHead[r];
    compHead[r] = v;
    ++compCount[r];
  }

  llvm::SmallVector<std::size_t, 64> compVars;
  llvm::SmallVector<std::size_t, 64> varToLocal(n_, n_);
  for (std::size_t r = 0; r < n_; ++r) {
    if (compCount[r] == 0)
      continue;
    if (compCount[r] == 1) {
      if (lbFinite_[r] && ubFinite_[r] && lbVal_[r] > ubVal_[r]) {
        explicitBottom_ = true;
        sparseClosed_ = false;
        return;
      }
      continue;
    }
    compVars.clear();
    std::size_t localIdx = 0;
    for (std::size_t v = compHead[r]; v != n_; v = nextVar[v]) {
      compVars.push_back(v);
      varToLocal[v] = localIdx++;
    }
    const std::size_t m = compVars.size();
    const __int128 divisor =
        std::max<__int128>(5, 2 * static_cast<__int128>(m));
    const int64_t safeMag =
        static_cast<int64_t>(std::numeric_limits<int64_t>::max() / divisor);
    bool safe = true;
    for (std::size_t p = 0; p < m && safe; ++p) {
      const std::size_t v = compVars[p];
      for (const Entry &e : rows_[v]) {
        if (e.val < -safeMag || e.val > safeMag) {
          safe = false;
          break;
        }
      }
    }
    const bool closedOk =
        safe ? closeComponentInt64(compVars.data(), m, varToLocal.data())
             : closeComponentWide128(compVars.data(), m, varToLocal.data());
    if (!closedOk || !propagateUnaryOverVars(compVars.data(), m)) {
      explicitBottom_ = true;
      sparseClosed_ = false;
      potentialsValid_ = false;
      return;
    }
  }
  maybeNegSelfLoop_ = false;
  sparseClosed_ = true;
  potentialsValid_ = false;
}

ZoneMatrix ZoneMatrix::strongClosure() const {
  ZoneMatrix copy(*this);
  copy.strongClosureInPlace();
  return copy;
}

std::vector<std::vector<std::size_t>>
ZoneMatrix::connectedComponents() const {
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
  for (std::size_t i = 0; i < n_; ++i) {
    for (const Entry &e : rows_[i]) {
      const std::size_t ri = findRoot(i);
      const std::size_t rj = findRoot(e.col);
      if (ri != rj) {
        if (ri < rj)
          parent[rj] = ri;
        else
          parent[ri] = rj;
      }
    }
  }
  std::vector<std::vector<std::size_t>> byRoot(n_);
  for (std::size_t v = 0; v < n_; ++v) {
    if (hasAnyConstraintOnVar(v))
      byRoot[findRoot(v)].push_back(v);
  }
  std::vector<std::vector<std::size_t>> comps;
  for (auto &c : byRoot) {
    if (!c.empty())
      comps.push_back(std::move(c));
  }
  return comps;
}

ZoneMatrix ZoneMatrix::rearrange(
    const std::vector<std::size_t> &copyVarIndices) const {
  const std::size_t newN = copyVarIndices.size();
  ZoneMatrix out(newN);
  out.sparseClosed_ = false;
  out.explicitBottom_ = explicitBottom_;
  out.maybeNegSelfLoop_ = maybeNegSelfLoop_;
  out.potentialsValid_ = false;
  const std::size_t kNone = std::numeric_limits<std::size_t>::max();
  llvm::SmallVector<std::size_t, 64> oldToNew(n_, kNone);
  bool injective = true;
  for (std::size_t a = 0; a < newN; ++a) {
    const std::size_t src = copyVarIndices[a];
    if (src >= n_)
      continue;
    if (oldToNew[src] != kNone)
      injective = false;
    oldToNew[src] = a;
    if (lbFinite_[src]) {
      out.lbVal_[a] = lbVal_[src];
      out.lbFinite_[a] = 1;
    }
    if (ubFinite_[src]) {
      out.ubVal_[a] = ubVal_[src];
      out.ubFinite_[a] = 1;
    }
  }
  out.sparseClosed_ =
      sparseClosed_ && injective && !explicitBottom_ && !maybeNegSelfLoop_;
  if (injective) {
    for (std::size_t a = 0; a < newN; ++a) {
      const std::size_t src = copyVarIndices[a];
      if (src >= n_)
        continue;
      auto &outRow = out.rows_[a];
      outRow.reserve(rows_[src].size());
      for (const Entry &e : rows_[src]) {
        const std::size_t nb = oldToNew[e.col];
        if (nb < newN && nb != a)
          outRow.push_back(Entry{nb, e.val});
      }
      if (outRow.size() > 1) {
        std::sort(outRow.begin(), outRow.end(),
                  [](const Entry &x, const Entry &y) { return x.col < y.col; });
      }
      for (const Entry &e : outRow)
        out.preds_[e.col].push_back(a);
    }
    return out;
  }
  for (std::size_t a = 0; a < newN; ++a) {
    const std::size_t sa = copyVarIndices[a];
    if (sa >= n_)
      continue;
    for (std::size_t b = 0; b < newN; ++b) {
      if (a == b)
        continue;
      const std::size_t sb = copyVarIndices[b];
      if (sb >= n_)
        continue;
      if (auto d = getExplicitDiff(sa, sb))
        out.setExplicitDiff(a, b, *d);
    }
  }
  return out;
}

ZoneMatrix ZoneMatrix::mergeDisjoint(
    const ZoneMatrix &a,
    const std::vector<std::pair<std::size_t, std::size_t>> &mapA,
    const ZoneMatrix &b,
    const std::vector<std::pair<std::size_t, std::size_t>> &mapB,
    std::size_t totalVars, bool preserveClosureIfBothClosed) {
  ZoneMatrix out(totalVars);
  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
  auto copyBlock = [&](const ZoneMatrix &src,
                       const std::vector<std::pair<std::size_t, std::size_t>>
                           &mapping) {
    llvm::SmallVector<std::size_t, 64> oldToNew(src.n_, kNone);
    for (const auto &p : mapping) {
      if (p.first < src.n_ && p.second < out.n_) {
        oldToNew[p.first] = p.second;
        if (src.lbFinite_[p.first]) {
          out.lbVal_[p.second] = src.lbVal_[p.first];
          out.lbFinite_[p.second] = 1;
        }
        if (src.ubFinite_[p.first]) {
          out.ubVal_[p.second] = src.ubVal_[p.first];
          out.ubFinite_[p.second] = 1;
        }
      }
    }
    for (std::size_t r = 0; r < src.n_; ++r) {
      const std::size_t nr = oldToNew[r];
      if (nr == kNone || src.rows_[r].empty())
        continue;
      auto &dstRow = out.rows_[nr];
      dstRow.reserve(src.rows_[r].size());
      for (const Entry &e : src.rows_[r]) {
        const std::size_t nc = oldToNew[e.col];
        if (nc != kNone && nc != nr)
          dstRow.push_back(Entry{nc, e.val});
      }
    }
  };
  copyBlock(a, mapA);
  copyBlock(b, mapB);
  out.finalizeRowsAndPreds();
  if (preserveClosureIfBothClosed && a.sparseClosed_ && b.sparseClosed_ &&
      !a.isInfeasible() && !b.isInfeasible()) {
    out.sparseClosed_ = true;
    out.potentialsValid_ = false;
  } else {
    out.sparseClosed_ = false;
    out.potentialsValid_ = false;
  }
  return out;
}

ZoneMatrix ZoneMatrix::max(const ZoneMatrix &other) const {
  if (n_ != other.n_)
    return *this;
  ZoneMatrix out(n_);
  for (std::size_t i = 0; i < n_; ++i) {
    if (lbFinite_[i] && other.lbFinite_[i]) {
      out.lbVal_[i] = std::min(lbVal_[i], other.lbVal_[i]);
      out.lbFinite_[i] = 1;
    }
    if (ubFinite_[i] && other.ubFinite_[i]) {
      out.ubVal_[i] = std::max(ubVal_[i], other.ubVal_[i]);
      out.ubFinite_[i] = 1;
    }
    for (std::size_t j = 0; j < n_; ++j) {
      if (i == j)
        continue;
      auto d1 = getDiff(i, j);
      if (!d1)
        continue;
      auto d2 = other.getDiff(i, j);
      if (d2)
        out.setExplicitDiff(i, j, std::max(*d1, *d2));
    }
  }
  return out;
}

ZoneMatrix ZoneMatrix::widenSimple(const ZoneMatrix &other) const {
  if (n_ != other.n_)
    return *this;
  ZoneMatrix out(n_);
  for (std::size_t i = 0; i < n_; ++i) {
    if (lbFinite_[i] && other.lbFinite_[i] && other.lbVal_[i] >= lbVal_[i]) {
      out.lbVal_[i] = lbVal_[i];
      out.lbFinite_[i] = 1;
    }
    if (ubFinite_[i] && other.ubFinite_[i] && other.ubVal_[i] <= ubVal_[i]) {
      out.ubVal_[i] = ubVal_[i];
      out.ubFinite_[i] = 1;
    }
    for (const Entry &e : rows_[i]) {
      auto d2 = other.getDiff(i, e.col);
      if (d2 && *d2 <= e.val)
        out.setExplicitDiff(i, e.col, e.val);
    }
  }
  return out;
}

ZoneMatrix ZoneMatrix::fusedJoin(
    const ZoneMatrix &c1, const ZoneMatrix &c2,
    const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
    std::vector<std::size_t> &keptPositions) {
  keptPositions.clear();
  const std::size_t M = sharedPairs.size();
  if (M == 0)
    return ZoneMatrix(0);

  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
  llvm::SmallVector<std::size_t, 64> c2VarToLocal(c2.n_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    if (sharedPairs[u].second < c2.n_)
      c2VarToLocal[sharedPairs[u].second] = u;
  }

  llvm::SmallVector<std::uint8_t, 64> keep(M, 0);
  struct SharedEdge {
    std::size_t localRow;
    std::size_t localCol;
    int64_t val;
  };
  llvm::SmallVector<SharedEdge, 64> c1Edges, c2ImpEdges;

  // Unary bounds check.
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    if (i1 < c1.n_ && i2 < c2.n_) {
      if ((c1.lbFinite_[i1] && c2.lbFinite_[i2]) ||
          (c1.ubFinite_[i1] && c2.ubFinite_[i2]))
        keep[u] = 1;
    }
  }

  // Anti-correlated unary bounds:
  // If (lb1[u] < lb2[u] && ub1[v] < ub2[v]) or (lb1[u] > lb2[u] && ub1[v] > ub2[v]),
  // then max(ub1[v]-lb1[u], ub2[v]-lb2[u]) < max(ub1[v],ub2[v]) - min(lb1[u],lb2[u]).
  llvm::SmallVector<std::size_t, 16> lbInc, lbDec, ubInc, ubDec;
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    if (i1 >= c1.n_ || i2 >= c2.n_)
      continue;
    if (c1.lbFinite_[i1] && c2.lbFinite_[i2]) {
      if (c1.lbVal_[i1] < c2.lbVal_[i2])
        lbInc.push_back(u);
      else if (c1.lbVal_[i1] > c2.lbVal_[i2])
        lbDec.push_back(u);
    }
    if (c1.ubFinite_[i1] && c2.ubFinite_[i2]) {
      if (c1.ubVal_[i1] < c2.ubVal_[i2])
        ubInc.push_back(u);
      else if (c1.ubVal_[i1] > c2.ubVal_[i2])
        ubDec.push_back(u);
    }
  }
  const bool hasAntiCorr =
      (!lbInc.empty() && !ubInc.empty()) || (!lbDec.empty() && !ubDec.empty());
  if (hasAntiCorr) {
    auto markGroup = [&](const llvm::SmallVectorImpl<std::size_t> &ls,
                         const llvm::SmallVectorImpl<std::size_t> &rs) {
      if (ls.empty() || rs.empty())
        return;
      for (std::size_t u : ls)
        keep[u] = 1;
      for (std::size_t v : rs)
        keep[v] = 1;
    };
    markGroup(lbInc, ubInc);
    markGroup(lbDec, ubDec);
  }

  // Scatter c2 row into stamp buffer for O(1) lookup, mirroring OctagonMatrix.
  llvm::SmallVector<std::uint32_t, 64> c2Stamp(M, 0);
  llvm::SmallVector<int64_t, 64> c2Val(M, 0);
  llvm::SmallVector<std::uint32_t, 64> c1Stamp(M, 0);
  std::uint32_t stamp = 0;

  llvm::SmallVector<std::size_t, 64> c1VarToLocal(c1.n_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    if (sharedPairs[u].first < c1.n_)
      c1VarToLocal[sharedPairs[u].first] = u;
  }

  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    if (i1 >= c1.n_ || i2 >= c2.n_)
      continue;
    ++stamp;
    for (const Entry &e2 : c2.rows_[i2]) {
      const std::size_t v = c2VarToLocal[e2.col];
      if (v < M && v != u) {
        c2Stamp[v] = stamp;
        c2Val[v] = e2.val;
      }
    }
    const bool c1HasLo = c1.lbFinite_[i1] != 0;
    const bool c2HasLo = c2.lbFinite_[i2] != 0;
    for (const Entry &e1 : c1.rows_[i1]) {
      const std::size_t v = c1VarToLocal[e1.col];
      if (v >= M || v == u)
        continue;
      c1Stamp[v] = stamp;
      int64_t eff1 = e1.val;
      const std::size_t j1 = e1.col;
      if (c1HasLo && c1.ubFinite_[j1]) {
        const __int128 imp1 =
            static_cast<__int128>(c1.ubVal_[j1]) - c1.lbVal_[i1];
        if (imp1 <= std::numeric_limits<int64_t>::max()) {
          const int64_t cl1 = clampI128ToI64(imp1);
          if (cl1 < eff1)
            eff1 = cl1;
        }
      }
      std::optional<int64_t> d2;
      if (c2Stamp[v] == stamp)
        d2 = c2Val[v];
      const std::size_t j2 = sharedPairs[v].second;
      if (c2HasLo && c2.ubFinite_[j2]) {
        const __int128 imp =
            static_cast<__int128>(c2.ubVal_[j2]) - c2.lbVal_[i2];
        if (imp <= std::numeric_limits<int64_t>::max()) {
          const int64_t cl = clampI128ToI64(imp);
          if (!d2 || cl < *d2)
            d2 = cl;
        }
      }
      if (d2) {
        const int64_t w = std::max(eff1, *d2);
        keep[u] = 1;
        keep[v] = 1;
        c1Edges.push_back(SharedEdge{u, v, w});
      }
    }
    if (c1HasLo) {
      for (const Entry &e2 : c2.rows_[i2]) {
        const std::size_t v = c2VarToLocal[e2.col];
        if (v >= M || v == u || c1Stamp[v] == stamp)
          continue;
        const std::size_t j1 = sharedPairs[v].first;
        if (!c1.ubFinite_[j1])
          continue;
        const __int128 imp1 =
            static_cast<__int128>(c1.ubVal_[j1]) - c1.lbVal_[i1];
        if (imp1 > std::numeric_limits<int64_t>::max())
          continue;
        int64_t eff2 = e2.val;
        const std::size_t j2 = e2.col;
        if (c2HasLo && c2.ubFinite_[j2]) {
          const __int128 imp2 =
              static_cast<__int128>(c2.ubVal_[j2]) - c2.lbVal_[i2];
          if (imp2 <= std::numeric_limits<int64_t>::max()) {
            const int64_t cl2 = clampI128ToI64(imp2);
            if (cl2 < eff2)
              eff2 = cl2;
          }
        }
        const int64_t w = std::max(clampI128ToI64(imp1), eff2);
        keep[u] = 1;
        keep[v] = 1;
        c2ImpEdges.push_back(SharedEdge{u, v, w});
      }
    }
  }

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return ZoneMatrix(0);

  llvm::SmallVector<std::size_t, 64> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  ZoneMatrix out(K);
  for (std::size_t a = 0; a < K; ++a) {
    const std::size_t u = keptPositions[a];
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    if (c1.lbFinite_[i1] && c2.lbFinite_[i2]) {
      out.lbVal_[a] = std::min(c1.lbVal_[i1], c2.lbVal_[i2]);
      out.lbFinite_[a] = 1;
    }
    if (c1.ubFinite_[i1] && c2.ubFinite_[i2]) {
      out.ubVal_[a] = std::max(c1.ubVal_[i1], c2.ubVal_[i2]);
      out.ubFinite_[a] = 1;
    }
  }

  auto pushEdge = [&](std::size_t a, std::size_t b, int64_t val) {
    // Only materialize explicit binary edges when strictly tighter than
    // unary implied ub[b] - lb[a] (SAS'16 Split-DBM compactness!).
    if (out.ubFinite_[b] && out.lbFinite_[a]) {
      const __int128 imp =
          static_cast<__int128>(out.ubVal_[b]) - out.lbVal_[a];
      if (imp <= val)
        return;
    }
    out.rows_[a].push_back(Entry{b, val});
  };
  for (const auto &e : c1Edges) {
    const std::size_t a = localToOut[e.localRow];
    const std::size_t b = localToOut[e.localCol];
    if (a != kNone && b != kNone && a != b)
      pushEdge(a, b, e.val);
  }
  for (const auto &e : c2ImpEdges) {
    const std::size_t a = localToOut[e.localRow];
    const std::size_t b = localToOut[e.localCol];
    if (a != kNone && b != kNone && a != b)
      pushEdge(a, b, e.val);
  }
  if (hasAntiCorr) {
    auto emitAnti = [&](const llvm::SmallVectorImpl<std::size_t> &ls,
                        const llvm::SmallVectorImpl<std::size_t> &rs) {
      for (std::size_t u : ls) {
        const std::size_t a = localToOut[u];
        if (a == kNone)
          continue;
        const std::size_t i1 = sharedPairs[u].first;
        const std::size_t i2 = sharedPairs[u].second;
        for (std::size_t v : rs) {
          if (u == v)
            continue;
          const std::size_t b = localToOut[v];
          if (b == kNone)
            continue;
          const std::size_t j1 = sharedPairs[v].first;
          const std::size_t j2 = sharedPairs[v].second;
          const __int128 s1 =
              static_cast<__int128>(c1.ubVal_[j1]) - c1.lbVal_[i1];
          const __int128 s2 =
              static_cast<__int128>(c2.ubVal_[j2]) - c2.lbVal_[i2];
          const __int128 m = std::max(s1, s2);
          if (m <= std::numeric_limits<int64_t>::max())
            out.rows_[a].push_back(Entry{b, clampI128ToI64(m)});
        }
      }
    };
    emitAnti(lbInc, ubInc);
    emitAnti(lbDec, ubDec);
  }

  out.finalizeRowsAndPreds();
  // By SAS'16 Theorem 2 (closed normalized Split-DBM join), when both inputs
  // are sparse-closed and consistent, pairwise max over unary + binary bounds
  // preserves closure immediately.
  if (c1.sparseClosed_ && c2.sparseClosed_ && !c1.isInfeasible() &&
      !c2.isInfeasible()) {
    out.sparseClosed_ = true;
    out.potentialsValid_ = false;
  } else {
    out.sparseClosed_ = false;
    out.potentialsValid_ = false;
  }
  return out;
}

ZoneMatrix ZoneMatrix::fusedWidenWithThresholds(
    const ZoneMatrix &lhs, const ZoneMatrix &rhsClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
    std::vector<std::size_t> &keptPositions,
    const std::vector<int64_t> &thresholds) {
  keptPositions.clear();
  const std::size_t M = sharedPairs.size();
  if (M == 0)
    return ZoneMatrix(0);

  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
  llvm::SmallVector<std::size_t, 64> lhsVarToLocal(lhs.n_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    if (sharedPairs[u].first < lhs.n_)
      lhsVarToLocal[sharedPairs[u].first] = u;
  }

  llvm::SmallVector<std::uint8_t, 64> keep(M, 0);
  llvm::SmallVector<std::optional<int64_t>, 64> wLo(M), wHi(M);
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    if (i1 >= lhs.n_ || i2 >= rhsClosed.n_)
      continue;
    if (lhs.lbFinite_[i1] && rhsClosed.lbFinite_[i2]) {
      wLo[u] =
          widenLowerBound(lhs.lbVal_[i1], rhsClosed.lbVal_[i2], thresholds);
      if (wLo[u])
        keep[u] = 1;
    }
    if (lhs.ubFinite_[i1] && rhsClosed.ubFinite_[i2]) {
      wHi[u] =
          widenUpperBound(lhs.ubVal_[i1], rhsClosed.ubVal_[i2], thresholds);
      if (wHi[u])
        keep[u] = 1;
    }
  }

  struct Edge {
    std::size_t u;
    std::size_t v;
    int64_t val;
  };
  llvm::SmallVector<Edge, 64> keptEdges;
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    if (i1 >= lhs.n_ || i2 >= rhsClosed.n_)
      continue;
    for (const Entry &e1 : lhs.rows_[i1]) {
      const std::size_t v = lhsVarToLocal[e1.col];
      if (v >= M || v == u)
        continue;
      const std::size_t j2 = sharedPairs[v].second;
      if (auto d2 = rhsClosed.getDiff(i2, j2)) {
        if (*d2 <= e1.val) {
          keep[u] = 1;
          keep[v] = 1;
          keptEdges.push_back(Edge{u, v, e1.val});
        } else if (!thresholds.empty()) {
          // Only widen up if threshold exists >= *d2
          auto it = std::lower_bound(thresholds.begin(), thresholds.end(), *d2);
          if (it != thresholds.end() && *it >= e1.val) {
            keep[u] = 1;
            keep[v] = 1;
            keptEdges.push_back(Edge{u, v, *it});
          }
        }
      }
    }
  }

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return ZoneMatrix(0);

  llvm::SmallVector<std::size_t, 64> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  ZoneMatrix out(K);
  for (std::size_t a = 0; a < K; ++a) {
    const std::size_t u = keptPositions[a];
    if (wLo[u]) {
      out.lbVal_[a] = *wLo[u];
      out.lbFinite_[a] = 1;
    }
    if (wHi[u]) {
      out.ubVal_[a] = *wHi[u];
      out.ubFinite_[a] = 1;
    }
  }
  for (const auto &e : keptEdges) {
    const std::size_t a = localToOut[e.u];
    const std::size_t b = localToOut[e.v];
    if (a != kNone && b != kNone && a != b)
      out.rows_[a].push_back(Entry{b, e.val});
  }
  out.finalizeRowsAndPreds();
  out.sparseClosed_ = false;
  out.potentialsValid_ = false;
  return out;
}

ZoneMatrix ZoneMatrix::fusedWiden(
    const ZoneMatrix &lhs, const ZoneMatrix &rhsClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
    std::vector<std::size_t> &keptPositions) {
  static const std::vector<int64_t> kNoThresholds;
  return fusedWidenWithThresholds(lhs, rhsClosed, sharedPairs, keptPositions,
                                  kNoThresholds);
}

ZoneMatrix ZoneMatrix::fusedNarrowWithThresholds(
    const ZoneMatrix &aClosed, const ZoneMatrix &bClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
    std::vector<std::size_t> &keptPositions,
    const std::vector<int64_t> &thresholds) {
  keptPositions.clear();
  const std::size_t M = unionPairs.size();
  if (M == 0)
    return ZoneMatrix(0);

  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
  llvm::SmallVector<std::size_t, 64> aVarToLocal(aClosed.n_, kNone);
  llvm::SmallVector<std::size_t, 64> bVarToLocal(bClosed.n_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    if (unionPairs[u].first < aClosed.n_)
      aVarToLocal[unionPairs[u].first] = u;
    if (unionPairs[u].second < bClosed.n_)
      bVarToLocal[unionPairs[u].second] = u;
  }

  auto narrowLo = [&](std::optional<int64_t> la,
                      std::optional<int64_t> lb) -> std::optional<int64_t> {
    if (la && lb)
      return std::max(*la, *lb);
    if (la)
      return la;
    if (!lb)
      return std::nullopt;
    if (thresholds.empty())
      return lb;
    auto it = std::upper_bound(thresholds.begin(), thresholds.end(), *lb);
    if (it != thresholds.begin())
      return *std::prev(it);
    return std::nullopt;
  };
  auto narrowHi = [&](std::optional<int64_t> ha,
                      std::optional<int64_t> hb) -> std::optional<int64_t> {
    if (ha && hb)
      return std::min(*ha, *hb);
    if (ha)
      return ha;
    if (!hb)
      return std::nullopt;
    if (thresholds.empty())
      return hb;
    auto it = std::lower_bound(thresholds.begin(), thresholds.end(), *hb);
    if (it != thresholds.end())
      return *it;
    return std::nullopt;
  };

  llvm::SmallVector<std::uint8_t, 64> keep(M, 0);
  llvm::SmallVector<std::optional<int64_t>, 64> nLo(M), nHi(M);
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = unionPairs[u].first;
    const std::size_t i2 = unionPairs[u].second;
    const auto la = (i1 < aClosed.n_ && aClosed.lbFinite_[i1])
                        ? std::optional<int64_t>(aClosed.lbVal_[i1])
                        : std::nullopt;
    const auto lb = (i2 < bClosed.n_ && bClosed.lbFinite_[i2])
                        ? std::optional<int64_t>(bClosed.lbVal_[i2])
                        : std::nullopt;
    const auto ha = (i1 < aClosed.n_ && aClosed.ubFinite_[i1])
                        ? std::optional<int64_t>(aClosed.ubVal_[i1])
                        : std::nullopt;
    const auto hb = (i2 < bClosed.n_ && bClosed.ubFinite_[i2])
                        ? std::optional<int64_t>(bClosed.ubVal_[i2])
                        : std::nullopt;
    nLo[u] = narrowLo(la, lb);
    nHi[u] = narrowHi(ha, hb);
    if (nLo[u] || nHi[u])
      keep[u] = 1;
  }

  struct Edge {
    std::size_t u;
    std::size_t v;
    int64_t val;
  };
  llvm::SmallVector<Edge, 64> edges;
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = unionPairs[u].first;
    const std::size_t i2 = unionPairs[u].second;
    if (i1 < aClosed.n_) {
      for (const Entry &e : aClosed.rows_[i1]) {
        const std::size_t v = aVarToLocal[e.col];
        if (v >= M || v == u)
          continue;
        int64_t val = e.val;
        const std::size_t j2 = unionPairs[v].second;
        if (i2 < bClosed.n_ && j2 < bClosed.n_) {
          if (auto db = bClosed.getDiff(i2, j2))
            val = std::min(val, *db);
        }
        keep[u] = 1;
        keep[v] = 1;
        edges.push_back(Edge{u, v, val});
      }
    }
    if (i2 < bClosed.n_) {
      for (const Entry &e : bClosed.rows_[i2]) {
        const std::size_t v = bVarToLocal[e.col];
        if (v >= M || v == u)
          continue;
        const std::size_t j1 = unionPairs[v].first;
        if (i1 < aClosed.n_ && j1 < aClosed.n_ &&
            aClosed.getDiff(i1, j1).has_value())
          continue; // handled above (min)
        std::optional<int64_t> narrowed;
        if (thresholds.empty()) {
          narrowed = e.val;
        } else {
          auto it =
              std::lower_bound(thresholds.begin(), thresholds.end(), e.val);
          if (it != thresholds.end())
            narrowed = *it;
        }
        if (narrowed) {
          keep[u] = 1;
          keep[v] = 1;
          edges.push_back(Edge{u, v, *narrowed});
        }
      }
    }
  }

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return ZoneMatrix(0);

  llvm::SmallVector<std::size_t, 64> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  ZoneMatrix out(K);
  for (std::size_t a = 0; a < K; ++a) {
    const std::size_t u = keptPositions[a];
    if (nLo[u]) {
      out.lbVal_[a] = *nLo[u];
      out.lbFinite_[a] = 1;
    }
    if (nHi[u]) {
      out.ubVal_[a] = *nHi[u];
      out.ubFinite_[a] = 1;
    }
  }
  for (const auto &e : edges) {
    const std::size_t a = localToOut[e.u];
    const std::size_t b = localToOut[e.v];
    if (a != kNone && b != kNone && a != b)
      out.rows_[a].push_back(Entry{b, e.val});
  }
  out.finalizeRowsAndPreds();
  out.sparseClosed_ = false;
  out.potentialsValid_ = false;
  return out;
}

ZoneMatrix ZoneMatrix::fusedNarrow(
    const ZoneMatrix &aClosed, const ZoneMatrix &bClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
    std::vector<std::size_t> &keptPositions) {
  static const std::vector<int64_t> kNoThresholds;
  return fusedNarrowWithThresholds(aClosed, bClosed, unionPairs, keptPositions,
                                   kNoThresholds);
}

ZoneMatrix ZoneMatrix::fusedNarrowDescending(
    const ZoneMatrix &aClosed, const ZoneMatrix &bClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
    std::vector<std::size_t> &keptPositions) {
  keptPositions.clear();
  const std::size_t M = unionPairs.size();
  if (M == 0)
    return ZoneMatrix(0);

  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
  llvm::SmallVector<std::size_t, 64> aVarToLocal(aClosed.n_, kNone);
  llvm::SmallVector<std::size_t, 64> bVarToLocal(bClosed.n_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    if (unionPairs[u].first < aClosed.n_)
      aVarToLocal[unionPairs[u].first] = u;
    if (unionPairs[u].second < bClosed.n_)
      bVarToLocal[unionPairs[u].second] = u;
  }

  llvm::SmallVector<std::uint8_t, 64> keep(M, 0);
  llvm::SmallVector<std::optional<int64_t>, 64> nLo(M), nHi(M);
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = unionPairs[u].first;
    const std::size_t i2 = unionPairs[u].second;
    if (i1 < aClosed.n_ && aClosed.lbFinite_[i1])
      nLo[u] = aClosed.lbVal_[i1];
    else if (i2 < bClosed.n_ && bClosed.lbFinite_[i2])
      nLo[u] = bClosed.lbVal_[i2];
    if (i1 < aClosed.n_ && aClosed.ubFinite_[i1])
      nHi[u] = aClosed.ubVal_[i1];
    else if (i2 < bClosed.n_ && bClosed.ubFinite_[i2])
      nHi[u] = bClosed.ubVal_[i2];
    if (nLo[u] || nHi[u])
      keep[u] = 1;
  }

  struct Edge {
    std::size_t u;
    std::size_t v;
    int64_t val;
  };
  llvm::SmallVector<Edge, 64> edges;
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = unionPairs[u].first;
    const std::size_t i2 = unionPairs[u].second;
    if (i1 < aClosed.n_) {
      for (const Entry &e : aClosed.rows_[i1]) {
        const std::size_t v = aVarToLocal[e.col];
        if (v >= M || v == u)
          continue;
        keep[u] = 1;
        keep[v] = 1;
        edges.push_back(Edge{u, v, e.val});
      }
    }
    if (i2 < bClosed.n_) {
      for (const Entry &e : bClosed.rows_[i2]) {
        const std::size_t v = bVarToLocal[e.col];
        if (v >= M || v == u)
          continue;
        const std::size_t j1 = unionPairs[v].first;
        if (i1 < aClosed.n_ && j1 < aClosed.n_ &&
            aClosed.getDiff(i1, j1).has_value())
          continue;
        keep[u] = 1;
        keep[v] = 1;
        edges.push_back(Edge{u, v, e.val});
      }
    }
  }

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return ZoneMatrix(0);

  llvm::SmallVector<std::size_t, 64> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  ZoneMatrix out(K);
  for (std::size_t a = 0; a < K; ++a) {
    const std::size_t u = keptPositions[a];
    if (nLo[u]) {
      out.lbVal_[a] = *nLo[u];
      out.lbFinite_[a] = 1;
    }
    if (nHi[u]) {
      out.ubVal_[a] = *nHi[u];
      out.ubFinite_[a] = 1;
    }
  }
  for (const auto &e : edges) {
    const std::size_t a = localToOut[e.u];
    const std::size_t b = localToOut[e.v];
    if (a != kNone && b != kNone && a != b)
      out.rows_[a].push_back(Entry{b, e.val});
  }
  out.finalizeRowsAndPreds();
  out.sparseClosed_ = false;
  out.potentialsValid_ = false;
  return out;
}

} // namespace plasma
} // namespace lotus
