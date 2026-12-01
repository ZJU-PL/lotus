//===-- Verification/Sifa/Domain/Primitives/OctagonMatrix.cpp -------------===//
//
// Out-of-line implementations for OctagonMatrix sparse storage & wide closure.
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/Primitives/OctagonMatrix.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <limits>
#include <queue>
#include <tuple>

namespace lotus {
namespace sifa {

std::size_t OctagonMatrix::explicitEntryCount() const {
  std::size_t total = 0;
  for (const auto &row : rows_)
    total += row.size();
  return total;
}

std::size_t OctagonMatrix::estimatedMemoryBytes() const {
  std::size_t bytes = rows_.capacity() * sizeof(std::vector<Entry>) +
                      preds_.capacity() * sizeof(std::vector<std::size_t>) +
                      unaryVal_.capacity() * sizeof(int64_t) +
                      unaryFinite_.capacity() * sizeof(std::uint8_t) +
                      potentials_.capacity() * sizeof(int64_t);
  for (const auto &row : rows_)
    bytes += row.capacity() * sizeof(Entry);
  for (const auto &pred : preds_)
    bytes += pred.capacity() * sizeof(std::size_t);
  return bytes;
}

void OctagonMatrix::clear() {
  for (auto &row : rows_)
    row.clear();
  for (auto &pred : preds_)
    pred.clear();
  std::fill(unaryVal_.begin(), unaryVal_.end(), 0);
  std::fill(unaryFinite_.begin(), unaryFinite_.end(), 0);
  implicitUnaryStrengthened_ = false;
  sparseClosed_ = (dim_ == 0);
  potentials_.clear();
  potentialsValid_ = (dim_ == 0);
}

void OctagonMatrix::resize(std::size_t nVars) {
  if (nVars == n_)
    return;
  const std::size_t newDim = 2 * nVars;
  if (nVars > n_) {
    if (newDim > stride_) {
      stride_ = newDim;
      rows_.reserve(stride_);
      preds_.reserve(stride_);
      unaryVal_.reserve(stride_);
      unaryFinite_.reserve(stride_);
    }
    rows_.resize(newDim);
    preds_.resize(newDim);
    unaryVal_.resize(newDim, 0);
    unaryFinite_.resize(newDim, 0);
    if (potentialsValid_ && potentials_.size() == dim_) {
      potentials_.resize(newDim, 0);
    } else {
      potentialsValid_ = false;
    }
    n_ = nVars;
    dim_ = newDim;
    sparseClosed_ = false;
    return;
  }
  // Shrinking: remove any explicit edges touching dropped nodes [newDim, dim_).
  for (std::size_t u = newDim; u < dim_; ++u) {
    for (const Entry &e : rows_[u]) {
      if (e.col < newDim)
        removePred(e.col, u);
    }
    for (std::size_t r : preds_[u]) {
      if (r < newDim) {
        auto &row = rows_[r];
        auto it = std::lower_bound(
            row.begin(), row.end(), u,
            [](const Entry &e, std::size_t target) { return e.col < target; });
        if (it != row.end() && it->col == u)
          row.erase(it);
      }
    }
  }
  rows_.resize(newDim);
  preds_.resize(newDim);
  unaryVal_.resize(newDim);
  unaryFinite_.resize(newDim);
  if (potentialsValid_ && potentials_.size() == dim_) {
    potentials_.resize(newDim);
  } else {
    potentialsValid_ = (newDim == 0);
    if (newDim == 0)
      potentials_.clear();
  }
  n_ = nVars;
  dim_ = newDim;
  stride_ = std::max(stride_, dim_);
  if (dim_ == 0) {
    implicitUnaryStrengthened_ = false;
    sparseClosed_ = true;
  }
}

std::optional<int64_t> OctagonMatrix::getExplicit(std::size_t i, std::size_t j) const {
  if (i >= dim_ || j >= dim_)
    return std::nullopt;
  if (j == (i ^ 1)) {
    if (!unaryFinite_[i])
      return std::nullopt;
    return unaryVal_[i];
  }
  const auto &row = rows_[i];
  auto it = std::lower_bound(
      row.begin(), row.end(), j,
      [](const Entry &e, std::size_t target) { return e.col < target; });
  if (it == row.end() || it->col != j)
    return std::nullopt;
  return it->val;
}

std::optional<int64_t> OctagonMatrix::get(std::size_t i, std::size_t j) const {
  if (i >= dim_ || j >= dim_)
    return std::nullopt;
  auto res = getExplicit(i, j);
  if (implicitUnaryStrengthened_ && i != j && j != (i ^ 1) &&
      unaryFinite_[i] && unaryFinite_[j ^ 1]) {
    const __int128 bound =
        static_cast<__int128>(floorHalf64(unaryVal_[i])) +
        static_cast<__int128>(floorHalf64(unaryVal_[j ^ 1]));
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

void OctagonMatrix::set(std::size_t i, std::size_t j, int64_t c) {
  if (i >= dim_ || j >= dim_)
    return;
  if (implicitUnaryStrengthened_ && j == (i ^ 1) &&
      (!unaryFinite_[i] || c > unaryVal_[i])) {
    materializeImplicitUnary();
  }
  setExplicit(i, j, c);
  sparseClosed_ = false;
  if (potentialsValid_ && potentials_.size() == dim_ &&
      static_cast<__int128>(potentials_[i]) + c < potentials_[j]) {
    potentialsValid_ = false;
  }
}

void OctagonMatrix::setMin(std::size_t i, std::size_t j, int64_t c) {
  if (i >= dim_ || j >= dim_)
    return;
  setMinExplicit(i, j, c);
  sparseClosed_ = false;
  if (potentialsValid_ && potentials_.size() == dim_ &&
      static_cast<__int128>(potentials_[i]) + c < potentials_[j]) {
    potentialsValid_ = false;
  }
}

bool OctagonMatrix::computeFeasiblePotentials() {
  if (dim_ == 0) {
    potentials_.clear();
    potentialsValid_ = true;
    return true;
  }
  if (hasNegativeSelfLoop()) {
    potentialsValid_ = false;
    return false;
  }
  // If existing potentials are already valid, verify in O(nnz) and reuse.
  if (potentialsValid_ && potentials_.size() == dim_) {
    bool ok = true;
    for (std::size_t u = 0; u < dim_ && ok; ++u) {
      for (const Entry &e : rows_[u]) {
        if (static_cast<__int128>(potentials_[u]) + e.val <
            potentials_[e.col]) {
          ok = false;
          break;
        }
      }
    }
    if (ok)
      return true;
  }

  // SPFA in __int128 to find feasible potentials pot[v] - pot[u] <= w(u, v)
  // (i.e. pot[u] + w(u, v) - pot[v] >= 0) or detect a negative cycle.
  std::vector<__int128> pot(dim_, 0);
  std::vector<std::uint8_t> inQueue(dim_, 0);
  std::vector<std::size_t> relaxCount(dim_, 0);
  std::deque<std::size_t> queue;
  for (std::size_t u = 0; u < dim_; ++u) {
    if (!rows_[u].empty()) {
      queue.push_back(u);
      inQueue[u] = 1;
    }
  }
  while (!queue.empty()) {
    const std::size_t u = queue.front();
    queue.pop_front();
    inQueue[u] = 0;
    const __int128 pu = pot[u];
    for (const Entry &e : rows_[u]) {
      const __int128 cand = pu + static_cast<__int128>(e.val);
      if (cand < pot[e.col]) {
        pot[e.col] = cand;
        if (++relaxCount[e.col] >= dim_) {
          potentialsValid_ = false;
          return false;
        }
        if (!inQueue[e.col]) {
          inQueue[e.col] = 1;
          // Small-label-first heuristic speeds up SPFA convergence.
          if (!queue.empty() && cand < pot[queue.front()])
            queue.push_front(e.col);
          else
            queue.push_back(e.col);
        }
      }
    }
  }

  // Re-center potentials per weak connected component if any drift outside
  // int64_t, preserving all pairwise differences pot[v] - pot[u].
  constexpr __int128 kI64Min = std::numeric_limits<int64_t>::min();
  constexpr __int128 kI64Max = std::numeric_limits<int64_t>::max();
  bool fits = true;
  for (std::size_t u = 0; u < dim_; ++u) {
    if (pot[u] < kI64Min || pot[u] > kI64Max) {
      fits = false;
      break;
    }
  }
  if (!fits) {
    std::vector<std::uint8_t> visited(dim_, 0);
    std::vector<std::size_t> comp;
    fits = true;
    for (std::size_t start = 0; start < dim_ && fits; ++start) {
      if (visited[start])
        continue;
      comp.clear();
      visited[start] = 1;
      comp.push_back(start);
      __int128 minP = pot[start];
      __int128 maxP = pot[start];
      for (std::size_t h = 0; h < comp.size(); ++h) {
        const std::size_t u = comp[h];
        if (pot[u] < minP)
          minP = pot[u];
        if (pot[u] > maxP)
          maxP = pot[u];
        for (const Entry &e : rows_[u]) {
          if (!visited[e.col]) {
            visited[e.col] = 1;
            comp.push_back(e.col);
          }
        }
        for (std::size_t r : preds_[u]) {
          if (!visited[r]) {
            visited[r] = 1;
            comp.push_back(r);
          }
        }
      }
      if (maxP - minP > kI64Max) {
        fits = false;
        break;
      }
      for (std::size_t u : comp)
        pot[u] -= minP;
    }
  }
  if (fits) {
    potentials_.resize(dim_);
    for (std::size_t u = 0; u < dim_; ++u)
      potentials_[u] = static_cast<int64_t>(pot[u]);
    potentialsValid_ = true;
  } else {
    potentialsValid_ = false;
  }
  return true;
}

bool OctagonMatrix::repairPotentialsForEdge(std::size_t u, std::size_t v,
                                            int64_t w) {
  if (!potentialsValid_ || potentials_.size() != dim_)
    return true;
  const __int128 newPotV = static_cast<__int128>(potentials_[u]) + w;
  if (newPotV >= potentials_[v])
    return true;
  if (u == v) {
    potentialsValid_ = false;
    return false;
  }
  const __int128 delta = static_cast<__int128>(potentials_[v]) - newPotV;
  // Johnson-reweighted Dijkstra from v over non-negative reduced weights
  // w'(x, y) = w(x, y) + pot[x] - pot[y] >= 0, bounded by delta.
  struct HeapEntry {
    __int128 dist;
    std::size_t node;
    bool operator>(const HeapEntry &o) const { return dist > o.dist; }
  };
  std::priority_queue<HeapEntry, std::vector<HeapEntry>,
                      std::greater<HeapEntry>>
      pq;
  std::vector<__int128> dist(dim_, delta);
  std::vector<std::size_t> touched;
  dist[v] = 0;
  pq.push(HeapEntry{0, v});
  while (!pq.empty()) {
    const auto cur = pq.top();
    pq.pop();
    if (cur.dist > dist[cur.node])
      continue;
    if (cur.node == u) {
      potentialsValid_ = false;
      return false;
    }
    touched.push_back(cur.node);
    const __int128 px = potentials_[cur.node];
    for (const Entry &e : rows_[cur.node]) {
      const __int128 reduced =
          static_cast<__int128>(e.val) + px - potentials_[e.col];
      if (reduced < 0) {
        // Pre-existing un-repaired edge violated potentials; drop cache safely.
        potentialsValid_ = false;
        return true;
      }
      const __int128 cand = cur.dist + reduced;
      if (cand < dist[e.col]) {
        if (e.col == u) {
          potentialsValid_ = false;
          return false;
        }
        dist[e.col] = cand;
        pq.push(HeapEntry{cand, e.col});
      }
    }
  }
  constexpr __int128 kI64Min = std::numeric_limits<int64_t>::min();
  constexpr __int128 kI64Max = std::numeric_limits<int64_t>::max();
  for (std::size_t node : touched) {
    const __int128 updated =
        static_cast<__int128>(potentials_[node]) - (delta - dist[node]);
    if (updated < kI64Min || updated > kI64Max) {
      potentialsValid_ = false;
      return true;
    }
  }
  for (std::size_t node : touched) {
    potentials_[node] = static_cast<int64_t>(
        static_cast<__int128>(potentials_[node]) - (delta - dist[node]));
  }
  return true;
}

bool OctagonMatrix::relaxDirectedEdgeSparse(std::size_t from, std::size_t to,
                                            int64_t c) {
  if (auto reverse = get(to, from)) {
    if (static_cast<__int128>(*reverse) + c < 0) {
      setExplicit(from, from, -1);
      sparseClosed_ = false;
      potentialsValid_ = false;
      return false;
    }
  }
  // Collect sparse incoming edges directly from reverse adjacency preds_[from]
  // and sparse outgoing edges from rows_[to] in O(deg_in + deg_out).
  std::vector<std::pair<std::size_t, int64_t>> incoming;
  incoming.reserve(preds_[from].size() + 1);
  bool hasSelfIn = false;
  for (std::size_t src : preds_[from]) {
    auto w = getExplicit(src, from);
    if (!w)
      continue;
    if (src == from)
      hasSelfIn = true;
    incoming.emplace_back(src, *w);
  }
  if (!hasSelfIn)
    incoming.emplace_back(from, 0);

  std::vector<std::pair<std::size_t, int64_t>> outgoing;
  outgoing.reserve(rows_[to].size() + 1);
  bool hasSelfOut = false;
  for (const Entry &e : rows_[to]) {
    if (e.col == to)
      hasSelfOut = true;
    outgoing.emplace_back(e.col, e.val);
  }
  if (!hasSelfOut)
    outgoing.emplace_back(to, 0);

  // Relax all paths row -> from -> to -> col in O(deg_in(from) * deg_out(to)).
  for (const auto &in : incoming) {
    const std::size_t row = in.first;
    const __int128 inVal = static_cast<__int128>(in.second) + c;
    for (const auto &out : outgoing) {
      const std::size_t col = out.first;
      const __int128 bound = inVal + out.second;
      if (row == col && bound < 0) {
        setExplicit(row, row, -1);
        sparseClosed_ = false;
        potentialsValid_ = false;
        return false;
      }
      setMinExplicit(row, col, static_cast<int64_t>(bound));
    }
  }
  return true;
}

OctagonMatrix::ClosureUpdate OctagonMatrix::closeAfterEdge(std::size_t u,
                                                           std::size_t v) {
  if (u >= dim_ || v >= dim_)
    return ClosureUpdate::Unchanged;
  if (hasNegativeSelfLoop()) {
    sparseClosed_ = false;
    potentialsValid_ = false;
    return ClosureUpdate::Bottom;
  }
  auto wOpt = getExplicit(u, v);
  auto cwOpt = getExplicit(v ^ 1, u ^ 1);
  if (!wOpt && !cwOpt)
    return ClosureUpdate::Unchanged;
  int64_t c = wOpt ? *wOpt : *cwOpt;
  if (cwOpt && *cwOpt < c)
    c = *cwOpt;

  const __int128 divisor =
      std::max<__int128>(7, 2 * static_cast<__int128>(dim_));
  const int64_t safeMagnitude =
      static_cast<int64_t>(std::numeric_limits<int64_t>::max() / divisor);
  bool safe = c >= -safeMagnitude && c <= safeMagnitude;
  for (std::size_t row = 0; row < dim_ && safe; ++row) {
    for (const Entry &e : rows_[row]) {
      if (e.val < -safeMagnitude || e.val > safeMagnitude) {
        safe = false;
        break;
      }
    }
  }
  if (!safe) {
    setMinExplicit(u, v, c);
    setMinExplicit(v ^ 1, u ^ 1, c);
    strongClosureInPlace();
    return hasNegativeSelfLoop() ? ClosureUpdate::Bottom
                                 : ClosureUpdate::FullClosure;
  }

  for (std::size_t node = 0; node < dim_; ++node)
    setMinExplicit(node, node, 0);

  if (!relaxDirectedEdgeSparse(u, v, c) ||
      !relaxDirectedEdgeSparse(v ^ 1, u ^ 1, c))
    return ClosureUpdate::Bottom;

  if (!tightenUnaryAndLocalStrengthen(u, v))
    return ClosureUpdate::Bottom;

  if (hasNegativeSelfLoop()) {
    sparseClosed_ = false;
    potentialsValid_ = false;
    return ClosureUpdate::Bottom;
  }
  sparseClosed_ = true;
  return ClosureUpdate::Incremental;
}

OctagonMatrix::ClosureUpdate OctagonMatrix::tightenAndClose(std::size_t i,
                                                            std::size_t j,
                                                            int64_t c) {
  if (i >= dim_ || j >= dim_)
    return ClosureUpdate::Unchanged;
  if (hasNegativeSelfLoop()) {
    sparseClosed_ = false;
    potentialsValid_ = false;
    return ClosureUpdate::Bottom;
  }

  // With edge magnitudes bounded by B, a simple path has at most d-1
  // edges, and Floyd's sums use at most 2(d-1) edges. The two incremental
  // updates use at most three and then seven original bounds. This guard
  // certifies that the incremental fast path can use exact int64 arithmetic.
  const __int128 divisor =
      std::max<__int128>(7, 2 * static_cast<__int128>(dim_));
  const int64_t safeMagnitude =
      static_cast<int64_t>(std::numeric_limits<int64_t>::max() / divisor);
  bool safe = c >= -safeMagnitude && c <= safeMagnitude;
  for (std::size_t row = 0; row < dim_ && safe; ++row) {
    for (const Entry &e : rows_[row]) {
      if (e.val < -safeMagnitude || e.val > safeMagnitude) {
        safe = false;
        break;
      }
    }
  }
  if (!safe) {
    setMinExplicit(i, j, c);
    setMinExplicit(j ^ 1, i ^ 1, c);
    strongClosureInPlace();
    return ClosureUpdate::FullClosure;
  }

  for (std::size_t node = 0; node < dim_; ++node)
    setMinExplicit(node, node, 0);
  const auto old = get(i, j), coherent = get(j ^ 1, i ^ 1);
  if (old && *old <= c && coherent && *coherent <= c)
    return ClosureUpdate::Unchanged;

  // Step 1: tighten (i, j) <= c using sparse preds_[i] x rows_[j].
  if (!old || *old > c) {
    if (!repairPotentialsForEdge(i, j, c)) {
      setExplicit(i, i, -1);
      sparseClosed_ = false;
      return ClosureUpdate::Bottom;
    }
    if (!relaxDirectedEdgeSparse(i, j, c))
      return ClosureUpdate::Bottom;
  }

  // Step 2: tighten coherent edge (j^1, i^1) <= c using updated preds_[j^1] x
  // rows_[i^1].
  const auto prevCoh = get(j ^ 1, i ^ 1);
  if (!prevCoh || *prevCoh > c) {
    if (!repairPotentialsForEdge(j ^ 1, i ^ 1, c)) {
      setExplicit(j ^ 1, j ^ 1, -1);
      sparseClosed_ = false;
      return ClosureUpdate::Bottom;
    }
    if (!relaxDirectedEdgeSparse(j ^ 1, i ^ 1, c))
      return ClosureUpdate::Bottom;
  }

  // Tighten unary bounds and propagate any tightened unary bounds within
  // affected explicit components, then re-enable implicit unary strengthening.
  if (!tightenUnaryAndLocalStrengthen(i, j))
    return ClosureUpdate::Bottom;
  if (hasNegativeSelfLoop()) {
    sparseClosed_ = false;
    potentialsValid_ = false;
    return ClosureUpdate::Bottom;
  }
  sparseClosed_ = true;
  return ClosureUpdate::Incremental;
}

OctagonMatrix OctagonMatrix::max(const OctagonMatrix &other) const {
  if (dim_ != other.dim_)
    return *this;
  OctagonMatrix out(n_);
  if (!implicitUnaryStrengthened_ && !other.implicitUnaryStrengthened_) {
    for (std::size_t i = 0; i < dim_; ++i) {
      const auto &r1 = rows_[i];
      const auto &r2 = other.rows_[i];
      std::size_t p1 = 0, p2 = 0;
      while (p1 < r1.size() && p2 < r2.size()) {
        if (r1[p1].col < r2[p2].col) {
          ++p1;
        } else if (r2[p2].col < r1[p1].col) {
          ++p2;
        } else {
          out.setExplicit(i, r1[p1].col, std::max(r1[p1].val, r2[p2].val));
          ++p1;
          ++p2;
        }
      }
    }
    return out;
  }
  for (std::size_t i = 0; i < dim_; ++i) {
    for (std::size_t j = 0; j < dim_; ++j) {
      auto v1 = get(i, j);
      if (!v1)
        continue;
      auto v2 = other.get(i, j);
      if (v2)
        out.setExplicit(i, j, std::max(*v1, *v2));
    }
  }
  return out;
}

OctagonMatrix OctagonMatrix::widenSimple(const OctagonMatrix &other) const {
  if (dim_ != other.dim_)
    return *this;
  OctagonMatrix out(n_);
  if (!implicitUnaryStrengthened_) {
    for (std::size_t i = 0; i < dim_; ++i) {
      for (const Entry &e : rows_[i]) {
        auto v2 = other.get(i, e.col);
        if (v2 && *v2 <= e.val)
          out.setExplicit(i, e.col, e.val);
      }
    }
    return out;
  }
  for (std::size_t i = 0; i < dim_; ++i) {
    for (std::size_t j = 0; j < dim_; ++j) {
      auto v1 = get(i, j);
      if (!v1)
        continue;
      auto v2 = other.get(i, j);
      if (v2 && *v2 <= *v1)
        out.setExplicit(i, j, *v1);
    }
  }
  return out;
}

void OctagonMatrix::strongClosureInPlace() {
  const std::size_t d = dim_;
  if (d == 0) {
    sparseClosed_ = true;
    potentialsValid_ = true;
    return;
  }

  // Coherence identifies the two graph encodings of each octagonal
  // constraint. It is required by both strong and integer tight closure.
  std::vector<std::tuple<std::size_t, std::size_t, int64_t>> coherentAdds;
  for (std::size_t i = 0; i < d; ++i) {
    setMinExplicit(i, i, 0);
    for (const Entry &e : rows_[i]) {
      if (e.col == i && e.val < 0) {
        implicitUnaryStrengthened_ = false;
        sparseClosed_ = false;
        potentialsValid_ = false;
        return;
      }
      coherentAdds.emplace_back(e.col ^ 1, i ^ 1, e.val);
    }
  }
  for (const auto &t : coherentAdds)
    setMinExplicit(std::get<0>(t), std::get<1>(t), std::get<2>(t));

  if (n_ == 1) {
    if (!closeUnaryPair(0, 1)) {
      sparseClosed_ = false;
      potentialsValid_ = false;
      return;
    }
    implicitUnaryStrengthened_ = true;
    sparseClosed_ = true;
    potentialsValid_ = false;
    return;
  }

  // Partition variables into connected components over explicit binary edges
  // in O(n + nnz) time.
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

  for (std::size_t i = 0; i < d; ++i) {
    const std::size_t u = i / 2;
    for (const Entry &e : rows_[i]) {
      const std::size_t v = e.col / 2;
      if (u != v)
        uniteVars(u, v);
    }
  }

  std::vector<std::vector<std::size_t>> compNodes(n_);
  for (std::size_t v = 0; v < n_; ++v) {
    const std::size_t r = findRoot(v);
    compNodes[r].push_back(2 * v);
    compNodes[r].push_back(2 * v + 1);
  }

  std::vector<std::size_t> nodeToLocal(d, d);
  for (std::size_t root = 0; root < n_; ++root) {
    const auto &nodes = compNodes[root];
    if (nodes.empty())
      continue;
    if (nodes.size() == 2) {
      if (!closeUnaryPair(nodes[0], nodes[1])) {
        sparseClosed_ = false;
        potentialsValid_ = false;
        return;
      }
      continue;
    }

    const std::size_t m = nodes.size();
    for (std::size_t p = 0; p < m; ++p)
      nodeToLocal[nodes[p]] = p;

    const __int128 divisor =
        std::max<__int128>(7, 2 * static_cast<__int128>(m));
    const int64_t safeMag =
        static_cast<int64_t>(std::numeric_limits<int64_t>::max() / divisor);
    bool safe = true;
    for (std::size_t p = 0; p < m && safe; ++p) {
      for (const Entry &e : rows_[nodes[p]]) {
        if (e.val < -safeMag || e.val > safeMag) {
          safe = false;
          break;
        }
      }
    }

    bool ok = safe ? closeComponentInt64(nodes, nodeToLocal)
                   : closeComponentWide128(nodes, nodeToLocal);
    for (std::size_t p = 0; p < m; ++p)
      nodeToLocal[nodes[p]] = d;
    if (!ok) {
      implicitUnaryStrengthened_ = false;
      sparseClosed_ = false;
      potentialsValid_ = false;
      return;
    }
  }

  implicitUnaryStrengthened_ = true;
  sparseClosed_ = true;
  potentialsValid_ = false;
}

std::vector<std::vector<std::size_t>> OctagonMatrix::connectedComponents() const {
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
  for (std::size_t i = 0; i < dim_; ++i) {
    const std::size_t u = i / 2;
    for (const Entry &e : rows_[i]) {
      const std::size_t v = e.col / 2;
      if (u != v)
        uniteVars(u, v);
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

bool OctagonMatrix::hasBinaryConstraintOnVar(std::size_t varIdx) const {
  if (varIdx >= n_)
    return false;
  const std::size_t lo = 2 * varIdx, hi = 2 * varIdx + 1;
  for (const Entry &e : rows_[lo])
    if (e.col != lo && e.col != hi)
      return true;
  for (const Entry &e : rows_[hi])
    if (e.col != lo && e.col != hi)
      return true;
  for (std::size_t r : preds_[lo])
    if (r != lo && r != hi)
      return true;
  for (std::size_t r : preds_[hi])
    if (r != lo && r != hi)
      return true;
  return false;
}

OctagonMatrix OctagonMatrix::strongClosure() const {
  OctagonMatrix out = *this;
  out.strongClosureInPlace();
  out.shrinkToFit();
  return out;
}

bool OctagonMatrix::hasAnyConstraintOnVar(std::size_t varIdx) const {
  if (varIdx >= n_)
    return false;
  const std::size_t lo = 2 * varIdx, hi = 2 * varIdx + 1;
  for (const Entry &e : rows_[lo])
    if (e.col != lo || e.val < 0)
      return true;
  for (const Entry &e : rows_[hi])
    if (e.col != hi || e.val < 0)
      return true;
  for (std::size_t r : preds_[lo])
    if (r != lo && r != hi)
      return true;
  for (std::size_t r : preds_[hi])
    if (r != lo && r != hi)
      return true;
  return false;
}

bool OctagonMatrix::hasAnyNegativeEntry() const {
  for (std::size_t i = 0; i < dim_; ++i) {
    for (const Entry &e : rows_[i]) {
      if (e.val < 0)
        return true;
    }
  }
  return false;
}

void OctagonMatrix::assignAffineFromClosed(std::size_t dst, std::size_t src, int sign,
                            int64_t offset) {
  if (dst >= n_ || src >= n_ || (sign != 1 && sign != -1))
    return;
  const OctagonMatrix before = *this;
  const std::size_t dstLo = 2 * dst, dstHi = 2 * dst + 1;

  // Clear existing constraints on dst.
  relaxVarInPlace(dst);

  constexpr int64_t kQuarterMax = std::numeric_limits<int64_t>::max() / 4;
  const bool canUseSparsePath =
      before.implicitUnaryStrengthened_ && offset >= -kQuarterMax &&
      offset <= kQuarterMax;

  auto assignEntry = [&](std::size_t i, std::size_t j,
                         std::optional<int64_t> old, bool replaceI,
                         bool replaceJ) {
    if (!old)
      return;
    const __int128 deltaI =
        replaceI ? ((i & 1) ? -static_cast<__int128>(offset) : offset) : 0;
    const __int128 deltaJ =
        replaceJ ? ((j & 1) ? -static_cast<__int128>(offset) : offset) : 0;
    const __int128 value = static_cast<__int128>(*old) + deltaJ - deltaI;
    if (value > std::numeric_limits<int64_t>::max())
      return;
    const int64_t clamped = value < std::numeric_limits<int64_t>::min()
                                ? std::numeric_limits<int64_t>::min()
                                : static_cast<int64_t>(value);
    setExplicit(i, j, clamped);
  };

  if (canUseSparsePath) {
    // 1) dst with dst (2x2 block: diagonals and unary bounds).
    for (std::size_t i = dstLo; i <= dstHi; ++i) {
      const std::size_t oldI = 2 * src + ((i & 1) ^ (sign < 0));
      for (std::size_t j = dstLo; j <= dstHi; ++j) {
        const std::size_t oldJ = 2 * src + ((j & 1) ^ (sign < 0));
        auto old = oldI == oldJ ? std::optional<int64_t>(0)
                                : before.getExplicit(oldI, oldJ);
        assignEntry(i, j, old, true, true);
      }
    }
    // 2) dst with src (when dst != src) and explicit neighbors of src.
    const std::size_t srcLo = 2 * src, srcHi = 2 * src + 1;
    std::vector<std::size_t> neighbors;
    if (dst != src)
      neighbors.push_back(src);
    auto addNeighborRow = [&](std::size_t r) {
      for (const Entry &e : before.rows_[r]) {
        const std::size_t v = e.col / 2;
        if (v != dst && v != src)
          neighbors.push_back(v);
      }
    };
    addNeighborRow(srcLo);
    addNeighborRow(srcHi);
    std::sort(neighbors.begin(), neighbors.end());
    neighbors.erase(std::unique(neighbors.begin(), neighbors.end()),
                    neighbors.end());

    for (std::size_t v : neighbors) {
      for (std::size_t dNode = dstLo; dNode <= dstHi; ++dNode) {
        const std::size_t oldD = 2 * src + ((dNode & 1) ^ (sign < 0));
        for (int sv = 0; sv < 2; ++sv) {
          const std::size_t vNode = 2 * v + sv;
          // (dNode, vNode)
          auto oldOut = oldD == vNode ? std::optional<int64_t>(0)
                                      : before.get(oldD, vNode);
          assignEntry(dNode, vNode, oldOut, true, false);
          // (vNode, dNode)
          auto oldIn = vNode == oldD ? std::optional<int64_t>(0)
                                     : before.get(vNode, oldD);
          assignEntry(vNode, dNode, oldIn, false, true);
        }
      }
    }
    implicitUnaryStrengthened_ = true;
    return;
  }

  // General path (handles extreme offsets or non-implicit matrices).
  implicitUnaryStrengthened_ = false;
  if (before.implicitUnaryStrengthened_) {
    // Preserve implicit unary bounds for non-dst pairs if we had to drop
    // the implicit flag due to extreme offset overflow.
    for (std::size_t i = 0; i < dim_; ++i) {
      if (i / 2 == dst)
        continue;
      for (std::size_t j = 0; j < dim_; ++j) {
        if (j / 2 == dst)
          continue;
        if (auto v = before.get(i, j))
          setMinExplicit(i, j, *v);
      }
    }
  }
  for (std::size_t i = 0; i < dim_; ++i) {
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
      assignEntry(i, j, old, replaceI, replaceJ);
    }
  }
}

void OctagonMatrix::appendVarInPlace() {
  if (dim_ + 2 > stride_) {
    const std::size_t capVars = std::max<std::size_t>(n_ + 8, n_ + n_ / 2);
    stride_ = 2 * capVars;
    rows_.reserve(stride_);
    preds_.reserve(stride_);
    unaryVal_.reserve(stride_);
    unaryFinite_.reserve(stride_);
  }
  ++n_;
  dim_ += 2;
  rows_.emplace_back();
  rows_.emplace_back();
  preds_.emplace_back();
  preds_.emplace_back();
  unaryVal_.push_back(0);
  unaryVal_.push_back(0);
  unaryFinite_.push_back(0);
  unaryFinite_.push_back(0);
  if (potentialsValid_ && potentials_.size() + 2 == dim_) {
    potentials_.push_back(0);
    potentials_.push_back(0);
  } else {
    potentialsValid_ = false;
  }
  sparseClosed_ = false;
}

void OctagonMatrix::shrinkToFit() {
  stride_ = dim_;
  rows_.shrink_to_fit();
  for (auto &row : rows_)
    row.shrink_to_fit();
  preds_.shrink_to_fit();
  for (auto &pred : preds_)
    pred.shrink_to_fit();
  unaryVal_.shrink_to_fit();
  unaryFinite_.shrink_to_fit();
  potentials_.shrink_to_fit();
}

OctagonMatrix OctagonMatrix::withAddedVar() const {
  OctagonMatrix next = *this;
  next.appendVarInPlace();
  next.shrinkToFit();
  return next;
}

bool OctagonMatrix::hasNegativeSelfLoop() const {
  for (std::size_t i = 0; i < dim_; ++i) {
    auto d = getExplicit(i, i);
    if (d && *d < 0)
      return true;
  }
  return false;
}

void OctagonMatrix::relaxVarInPlace(std::size_t varIdx) {
  if (varIdx >= n_)
    return;
  const std::size_t lo = 2 * varIdx, hi = 2 * varIdx + 1;
  // Remove outgoing edges of lo and hi from reverse adjacency in O(deg_out).
  for (const Entry &e : rows_[lo]) {
    if (e.col != lo && e.col != hi)
      removePred(e.col, lo);
  }
  for (const Entry &e : rows_[hi]) {
    if (e.col != lo && e.col != hi)
      removePred(e.col, hi);
  }
  rows_[lo].clear();
  rows_[hi].clear();
  unaryFinite_[lo] = 0;
  unaryFinite_[hi] = 0;

  // Remove incoming edges to lo and hi from forward adjacency in O(deg_in).
  auto eraseColFromRow = [&](std::size_t r, std::size_t col) {
    auto &row = rows_[r];
    auto it = std::lower_bound(
        row.begin(), row.end(), col,
        [](const Entry &e, std::size_t target) { return e.col < target; });
    if (it != row.end() && it->col == col)
      row.erase(it);
  };
  for (std::size_t r : preds_[lo]) {
    if (r != lo && r != hi)
      eraseColFromRow(r, lo);
  }
  for (std::size_t r : preds_[hi]) {
    if (r != lo && r != hi)
      eraseColFromRow(r, hi);
  }
  preds_[lo].clear();
  preds_[hi].clear();
}

OctagonMatrix OctagonMatrix::relaxVar(std::size_t varIdx) const {
  if (varIdx >= n_)
    return *this;
  OctagonMatrix out = *this;
  out.relaxVarInPlace(varIdx);
  return out;
}

OctagonMatrix OctagonMatrix::rearrange(const std::vector<std::size_t> &copyInstructions) const {
  const std::size_t d = copyInstructions.size();
  if (d % 2 != 0)
    return *this;
  OctagonMatrix out(d / 2);
  // Build reverse map oldNode -> list of newNodes (usually at most 1).
  std::vector<std::size_t> oldToNew(dim_, d);
  bool injective = true;
  bool preservesPairs = true;
  for (std::size_t i = 0; i < d; ++i) {
    const std::size_t si = copyInstructions[i];
    if (si >= dim_)
      continue;
    if (oldToNew[si] != d)
      injective = false;
    oldToNew[si] = i;
    if ((i & 1) == 0 && i + 1 < d) {
      if (copyInstructions[i + 1] != (si ^ 1))
        preservesPairs = false;
    }
  }
  if (injective) {
    for (std::size_t i = 0; i < d; ++i) {
      const std::size_t si = copyInstructions[i];
      if (si >= dim_)
        continue;
      for (const Entry &e : rows_[si]) {
        const std::size_t newCol = oldToNew[e.col];
        if (newCol < d)
          out.setExplicit(i, newCol, e.val);
      }
    }
    if (implicitUnaryStrengthened_ && preservesPairs) {
      out.implicitUnaryStrengthened_ = true;
    } else if (implicitUnaryStrengthened_) {
      for (std::size_t i = 0; i < d; ++i) {
        const std::size_t si = copyInstructions[i];
        if (si >= dim_)
          continue;
        for (std::size_t j = 0; j < d; ++j) {
          const std::size_t sj = copyInstructions[j];
          if (sj < dim_) {
            if (auto v = get(si, sj))
              out.setMinExplicit(i, j, *v);
          }
        }
      }
    }
    return out;
  }
  for (std::size_t i = 0; i < d; ++i) {
    const std::size_t si = copyInstructions[i];
    if (si >= dim_)
      continue;
    for (std::size_t j = 0; j < d; ++j) {
      const std::size_t sj = copyInstructions[j];
      if (sj < dim_) {
        if (auto v = get(si, sj))
          out.setExplicit(i, j, *v);
      }
    }
  }
  return out;
}

OctagonMatrix OctagonMatrix::fusedJoin(const OctagonMatrix &c1, const OctagonMatrix &c2,
          const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
          std::vector<std::size_t> &keptPositions) {
  keptPositions.clear();
  const std::size_t M = sharedPairs.size();
  if (M == 0)
    return OctagonMatrix(0);

  // Map c1 node -> local node (2*u + su) for O(nnz) sparse scanning.
  const std::size_t kNone = std::numeric_limits<std::size_t>::max();
  std::vector<std::size_t> c1NodeToLocal(c1.dim_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    if (2 * i1 + 1 < c1.dim_) {
      c1NodeToLocal[2 * i1] = 2 * u;
      c1NodeToLocal[2 * i1 + 1] = 2 * u + 1;
    }
  }

  auto hasSharedBound = [&](std::size_t u, int su, std::size_t v, int sv,
                            int64_t &joinedVal) -> bool {
    const std::size_t n1i = 2 * sharedPairs[u].first + su;
    const std::size_t n1j = 2 * sharedPairs[v].first + sv;
    auto v1 = c1.get(n1i, n1j);
    if (!v1)
      return false;
    const std::size_t n2i = 2 * sharedPairs[u].second + su;
    const std::size_t n2j = 2 * sharedPairs[v].second + sv;
    auto v2 = c2.get(n2i, n2j);
    if (!v2)
      return false;
    joinedVal = std::max(*v1, *v2);
    return true;
  };

  std::vector<std::uint8_t> keep(M, 0);
  // 1) Check explicit entries in c1 (and unary bounds).
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    for (int su = 0; su < 2; ++su) {
      const std::size_t r1 = 2 * i1 + su;
      const std::size_t r2 = 2 * i2 + su;
      if (r1 >= c1.dim_ || r2 >= c2.dim_)
        continue;
      for (const Entry &e : c1.rows_[r1]) {
        const std::size_t localJ = c1NodeToLocal[e.col];
        if (localJ == kNone)
          continue;
        const std::size_t v = localJ / 2;
        const int sv = static_cast<int>(localJ & 1);
        auto v2 = c2.get(r2, 2 * sharedPairs[v].second + sv);
        if (!v2)
          continue;
        if (v == u && sv == su) {
          if (std::max(e.val, *v2) < 0)
            keep[u] = 1;
        } else {
          keep[u] = 1;
          keep[v] = 1;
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
    return OctagonMatrix(0);

  std::vector<std::size_t> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  OctagonMatrix out(K);
  // First populate joined unary bounds so we know which implicit cross-var
  // bounds are strictly tighter than joined unary bounds.
  std::vector<std::optional<int64_t>> outUnary(2 * K);
  for (std::size_t a = 0; a < K; ++a) {
    const std::size_t u = keptPositions[a];
    for (int su = 0; su < 2; ++su) {
      int64_t val = 0;
      if (hasSharedBound(u, su, u, su ^ 1, val)) {
        out.setExplicit(2 * a + su, 2 * a + (su ^ 1), val);
        outUnary[2 * a + su] = val;
      }
      if (hasSharedBound(u, su, u, su, val)) {
        out.setExplicit(2 * a + su, 2 * a + su, val);
      }
    }
  }

  // Populate explicit joined binary edges from c1's explicit edges.
  for (std::size_t a = 0; a < K; ++a) {
    const std::size_t u = keptPositions[a];
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    for (int su = 0; su < 2; ++su) {
      const std::size_t r1 = 2 * i1 + su;
      const std::size_t r2 = 2 * i2 + su;
      for (const Entry &e : c1.rows_[r1]) {
        const std::size_t localJ = c1NodeToLocal[e.col];
        if (localJ == kNone)
          continue;
        const std::size_t v = localJ / 2;
        const std::size_t b = localToOut[v];
        if (b == kNone || (b == a))
          continue;
        const int sv = static_cast<int>(localJ & 1);
        auto v2 = c2.get(r2, 2 * sharedPairs[v].second + sv);
        if (v2)
          out.setMinExplicit(2 * a + su, 2 * b + sv, std::max(e.val, *v2));
      }
    }
  }

  // Also check c2's explicit binary edges (in case c1 had an implicit unary
  // bound that joins with an explicit binary edge in c2).
  if (c1.implicitUnaryStrengthened_) {
    std::vector<std::size_t> c2NodeToOut(c2.dim_, kNone);
    for (std::size_t a = 0; a < K; ++a) {
      const std::size_t i2 = sharedPairs[keptPositions[a]].second;
      if (2 * i2 + 1 < c2.dim_) {
        c2NodeToOut[2 * i2] = 2 * a;
        c2NodeToOut[2 * i2 + 1] = 2 * a + 1;
      }
    }
    for (std::size_t a = 0; a < K; ++a) {
      const std::size_t u = keptPositions[a];
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      for (int su = 0; su < 2; ++su) {
        const std::size_t r2 = 2 * i2 + su;
        for (const Entry &e : c2.rows_[r2]) {
          const std::size_t outJ = c2NodeToOut[e.col];
          if (outJ == kNone || outJ / 2 == a)
            continue;
          const std::size_t b = outJ / 2;
          const int sv = static_cast<int>(outJ & 1);
          const std::size_t v = keptPositions[b];
          auto v1 = c1.get(2 * i1 + su, 2 * sharedPairs[v].first + sv);
          if (v1)
            out.setMinExplicit(2 * a + su, outJ, std::max(*v1, e.val));
        }
      }
    }
  }

  // Handle cross-component anti-correlated unary pairs:
  // max(u1(i)+u1(j^1), u2(i)+u2(j^1)) < max(u1(i),u2(i)) + max(u1(j^1),u2(j^1))
  // iff (u1(i) < u2(i) && u1(j^1) > u2(j^1)) or vice versa.
  if (c1.implicitUnaryStrengthened_ && c2.implicitUnaryStrengthened_) {
    std::vector<std::size_t> incNodes, decNodes;
    for (std::size_t a = 0; a < K; ++a) {
      const std::size_t u = keptPositions[a];
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      for (int su = 0; su < 2; ++su) {
        const std::size_t n1 = 2 * i1 + su;
        const std::size_t n2 = 2 * i2 + su;
        if (!c1.unaryFinite_[n1] || !c2.unaryFinite_[n2])
          continue;
        const int64_t h1 = floorHalf64(c1.unaryVal_[n1]);
        const int64_t h2 = floorHalf64(c2.unaryVal_[n2]);
        if (h1 < h2)
          incNodes.push_back(2 * a + su);
        else if (h1 > h2)
          decNodes.push_back(2 * a + su);
      }
    }
    auto addAntiCorrelated = [&](const std::vector<std::size_t> &left,
                                 const std::vector<std::size_t> &right) {
      for (std::size_t rowOut : left) {
        const std::size_t a = rowOut / 2;
        const int su = static_cast<int>(rowOut & 1);
        const std::size_t u = keptPositions[a];
        const int64_t h1i = floorHalf64(c1.unaryVal_[2 * sharedPairs[u].first + su]);
        const int64_t h2i = floorHalf64(c2.unaryVal_[2 * sharedPairs[u].second + su]);
        for (std::size_t colDualOut : right) {
          const std::size_t colOut = colDualOut ^ 1;
          const std::size_t b = colOut / 2;
          if (b == a)
            continue;
          const int svDual = static_cast<int>(colDualOut & 1);
          const std::size_t v = keptPositions[b];
          const int64_t h1j = floorHalf64(c1.unaryVal_[2 * sharedPairs[v].first + svDual]);
          const int64_t h2j = floorHalf64(c2.unaryVal_[2 * sharedPairs[v].second + svDual]);
          const __int128 s1 = static_cast<__int128>(h1i) + h1j;
          const __int128 s2 = static_cast<__int128>(h2i) + h2j;
          const __int128 m = std::max(s1, s2);
          if (m <= std::numeric_limits<int64_t>::max()) {
            const int64_t clamped = m < std::numeric_limits<int64_t>::min()
                                        ? std::numeric_limits<int64_t>::min()
                                        : static_cast<int64_t>(m);
            out.setMinExplicit(rowOut, colOut, clamped);
          }
        }
      }
    };
    addAntiCorrelated(incNodes, decNodes);
    addAntiCorrelated(decNodes, incNodes);
  }

  return out;
}

OctagonMatrix OctagonMatrix::fusedWiden(
    const OctagonMatrix &lhs, const OctagonMatrix &rhsClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &sharedPairs,
    std::vector<std::size_t> &keptPositions) {
  keptPositions.clear();
  const std::size_t M = sharedPairs.size();
  if (M == 0)
    return OctagonMatrix(0);

  const std::size_t kNone = std::numeric_limits<std::size_t>::max();
  std::vector<std::size_t> lhsNodeToLocal(lhs.dim_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    if (2 * i1 + 1 < lhs.dim_) {
      lhsNodeToLocal[2 * i1] = 2 * u;
      lhsNodeToLocal[2 * i1 + 1] = 2 * u + 1;
    }
  }

  std::vector<std::uint8_t> keep(M, 0);
  struct SurvivingEdge {
    std::size_t localI;
    std::size_t localJ;
    int64_t val;
  };
  std::vector<SurvivingEdge> surviving;

  auto recordEdge = [&](std::size_t localI, std::size_t localJ, int64_t val) {
    surviving.push_back({localI, localJ, val});
    const std::size_t u = localI / 2;
    const std::size_t v = localJ / 2;
    if (localI == localJ) {
      if (val < 0)
        keep[u] = 1;
    } else {
      keep[u] = 1;
      keep[v] = 1;
    }
  };

  // Pass 1: Explicit edges in lhs.
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    for (int su = 0; su < 2; ++su) {
      const std::size_t r1 = 2 * i1 + su;
      const std::size_t r2 = 2 * i2 + su;
      if (r1 >= lhs.dim_ || r2 >= rhsClosed.dim_)
        continue;
      for (const Entry &e : lhs.rows_[r1]) {
        const std::size_t localJ = lhsNodeToLocal[e.col];
        if (localJ == kNone)
          continue;
        const std::size_t v = localJ / 2;
        const int sv = static_cast<int>(localJ & 1);
        auto rVal = rhsClosed.get(r2, 2 * sharedPairs[v].second + sv);
        if (!rVal || *rVal > e.val)
          continue;
        recordEdge(2 * u + su, localJ, e.val);
      }
    }
  }

  // Pass 2 & 3: When lhs is closed with implicit cross-component unary
  // strengthening (e.g. loop entry x = 0, y = 0), recover surviving implicit
  // binary bounds against rhsClosed. Because the returned matrix always has
  // implicitUnaryStrengthened_ == false, subsequent widening iterations only
  // widen explicit edges and strictly drop any growing bound, guaranteeing
  // termination.
  if (lhs.implicitUnaryStrengthened_) {
    std::vector<std::size_t> rhsNodeToLocal(rhsClosed.dim_, kNone);
    for (std::size_t u = 0; u < M; ++u) {
      const std::size_t i2 = sharedPairs[u].second;
      if (2 * i2 + 1 < rhsClosed.dim_) {
        rhsNodeToLocal[2 * i2] = 2 * u;
        rhsNodeToLocal[2 * i2 + 1] = 2 * u + 1;
      }
    }
    for (std::size_t u = 0; u < M; ++u) {
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      for (int su = 0; su < 2; ++su) {
        const std::size_t r1 = 2 * i1 + su;
        const std::size_t r2 = 2 * i2 + su;
        if (r1 >= lhs.dim_ || r2 >= rhsClosed.dim_ || !lhs.unaryFinite_[r1])
          continue;
        for (const Entry &e : rhsClosed.rows_[r2]) {
          const std::size_t localJ = rhsNodeToLocal[e.col];
          if (localJ == kNone)
            continue;
          const std::size_t v = localJ / 2;
          if (v == u)
            continue;
          const int sv = static_cast<int>(localJ & 1);
          const std::size_t c1 = 2 * sharedPairs[v].first + sv;
          if (c1 >= lhs.dim_ || !lhs.unaryFinite_[c1 ^ 1])
            continue;
          if (lhs.getExplicit(r1, c1).has_value())
            continue;
          auto implicitLhs = lhs.get(r1, c1);
          if (!implicitLhs)
            continue;
          auto rVal = rhsClosed.get(r2, e.col);
          if (!rVal || *rVal > *implicitLhs)
            continue;
          recordEdge(2 * u + su, localJ, *implicitLhs);
        }
      }
    }

    // Anti-correlated cross-component unary pairs when rhsClosed also uses
    // implicit unary strengthening (e.g. x=0,y=0 widened against x=1,y=1).
    if (rhsClosed.implicitUnaryStrengthened_) {
      std::vector<std::size_t> incNodes, decNodes;
      for (std::size_t u = 0; u < M; ++u) {
        const std::size_t i1 = sharedPairs[u].first;
        const std::size_t i2 = sharedPairs[u].second;
        for (int su = 0; su < 2; ++su) {
          const std::size_t n1 = 2 * i1 + su;
          const std::size_t n2 = 2 * i2 + su;
          if (n1 >= lhs.dim_ || n2 >= rhsClosed.dim_ || !lhs.unaryFinite_[n1] ||
              !rhsClosed.unaryFinite_[n2])
            continue;
          const int64_t h1 = floorHalf64(lhs.unaryVal_[n1]);
          const int64_t h2 = floorHalf64(rhsClosed.unaryVal_[n2]);
          if (h1 < h2)
            incNodes.push_back(2 * u + su);
          else if (h1 > h2)
            decNodes.push_back(2 * u + su);
        }
      }
      auto addAntiCorrelated = [&](const std::vector<std::size_t> &left,
                                   const std::vector<std::size_t> &right) {
        for (std::size_t rowLocal : left) {
          const std::size_t u = rowLocal / 2;
          const int su = static_cast<int>(rowLocal & 1);
          const std::size_t r1 = 2 * sharedPairs[u].first + su;
          const std::size_t r2 = 2 * sharedPairs[u].second + su;
          const int64_t h1i = floorHalf64(lhs.unaryVal_[r1]);
          const int64_t h2i = floorHalf64(rhsClosed.unaryVal_[r2]);
          for (std::size_t colDualLocal : right) {
            const std::size_t colLocal = colDualLocal ^ 1;
            const std::size_t v = colLocal / 2;
            if (v == u)
              continue;
            const int sv = static_cast<int>(colLocal & 1);
            const std::size_t c1 = 2 * sharedPairs[v].first + sv;
            const std::size_t c2 = 2 * sharedPairs[v].second + sv;
            if (lhs.getExplicit(r1, c1).has_value() ||
                rhsClosed.getExplicit(r2, c2).has_value())
              continue;
            const int64_t h1j = floorHalf64(lhs.unaryVal_[c1 ^ 1]);
            const int64_t h2j = floorHalf64(rhsClosed.unaryVal_[c2 ^ 1]);
            const __int128 s1 = static_cast<__int128>(h1i) + h1j;
            const __int128 s2 = static_cast<__int128>(h2i) + h2j;
            if (s2 <= s1 && s1 <= std::numeric_limits<int64_t>::max()) {
              const int64_t clamped =
                  s1 < std::numeric_limits<int64_t>::min()
                      ? std::numeric_limits<int64_t>::min()
                      : static_cast<int64_t>(s1);
              recordEdge(rowLocal, colLocal, clamped);
            }
          }
        }
      };
      addAntiCorrelated(incNodes, decNodes);
      addAntiCorrelated(decNodes, incNodes);
    }
  }

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return OctagonMatrix(0);

  std::vector<std::size_t> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  OctagonMatrix out(K);
  for (const auto &edge : surviving) {
    const std::size_t a = localToOut[edge.localI / 2];
    const std::size_t b = localToOut[edge.localJ / 2];
    if (a != kNone && b != kNone) {
      out.setMinExplicit(2 * a + (edge.localI & 1), 2 * b + (edge.localJ & 1),
                         edge.val);
    }
  }
  return out;
}

OctagonMatrix OctagonMatrix::fusedWidenWithThresholds(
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

  auto widenBound = [&](std::size_t u, int su, std::size_t v, int sv,
                        int64_t lVal, int64_t rVal, int64_t &outVal) -> bool {
    if (rVal <= lVal) {
      outVal = lVal;
      return true;
    }
    if (u == v && su != sv) {
      if (su == 1 && sv == 0) {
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
      return false;
    }
    if (u != v) {
      // Binary relational threshold snapping: snap ±v_u ± v_v <= rVal to the
      // smallest threshold T >= rVal (strictly > lVal, finite chain).
      auto it = std::lower_bound(thresholds.begin(), thresholds.end(), rVal);
      if (it != thresholds.end()) {
        outVal = *it;
        return true;
      }
    }
    return false;
  };

  const std::size_t kNone = std::numeric_limits<std::size_t>::max();
  std::vector<std::size_t> lhsNodeToLocal(lhs.dim_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    if (2 * i1 + 1 < lhs.dim_) {
      lhsNodeToLocal[2 * i1] = 2 * u;
      lhsNodeToLocal[2 * i1 + 1] = 2 * u + 1;
    }
  }

  std::vector<std::uint8_t> keep(M, 0);
  struct SurvivingEdge {
    std::size_t localI;
    std::size_t localJ;
    int64_t val;
  };
  std::vector<SurvivingEdge> surviving;

  auto recordEdge = [&](std::size_t localI, std::size_t localJ, int64_t val) {
    surviving.push_back({localI, localJ, val});
    const std::size_t u = localI / 2;
    const std::size_t v = localJ / 2;
    if (localI == localJ) {
      if (val < 0)
        keep[u] = 1;
    } else {
      keep[u] = 1;
      keep[v] = 1;
    }
  };

  // Pass 1: Explicit edges in lhs.
  for (std::size_t u = 0; u < M; ++u) {
    const std::size_t i1 = sharedPairs[u].first;
    const std::size_t i2 = sharedPairs[u].second;
    for (int su = 0; su < 2; ++su) {
      const std::size_t r1 = 2 * i1 + su;
      const std::size_t r2 = 2 * i2 + su;
      if (r1 >= lhs.dim_ || r2 >= rhsClosed.dim_)
        continue;
      for (const Entry &e : lhs.rows_[r1]) {
        const std::size_t localJ = lhsNodeToLocal[e.col];
        if (localJ == kNone)
          continue;
        const std::size_t v = localJ / 2;
        const int sv = static_cast<int>(localJ & 1);
        auto rValOpt = rhsClosed.get(r2, 2 * sharedPairs[v].second + sv);
        if (!rValOpt)
          continue;
        int64_t outVal = 0;
        if (!widenBound(u, su, v, sv, e.val, *rValOpt, outVal))
          continue;
        recordEdge(2 * u + su, localJ, outVal);
      }
    }
  }

  // Pass 2 & 3: Implicit cross-component unary bounds when lhs is closed.
  if (lhs.implicitUnaryStrengthened_) {
    std::vector<std::size_t> rhsNodeToLocal(rhsClosed.dim_, kNone);
    for (std::size_t u = 0; u < M; ++u) {
      const std::size_t i2 = sharedPairs[u].second;
      if (2 * i2 + 1 < rhsClosed.dim_) {
        rhsNodeToLocal[2 * i2] = 2 * u;
        rhsNodeToLocal[2 * i2 + 1] = 2 * u + 1;
      }
    }
    for (std::size_t u = 0; u < M; ++u) {
      const std::size_t i1 = sharedPairs[u].first;
      const std::size_t i2 = sharedPairs[u].second;
      for (int su = 0; su < 2; ++su) {
        const std::size_t r1 = 2 * i1 + su;
        const std::size_t r2 = 2 * i2 + su;
        if (r1 >= lhs.dim_ || r2 >= rhsClosed.dim_ || !lhs.unaryFinite_[r1])
          continue;
        for (const Entry &e : rhsClosed.rows_[r2]) {
          const std::size_t localJ = rhsNodeToLocal[e.col];
          if (localJ == kNone)
            continue;
          const std::size_t v = localJ / 2;
          if (v == u)
            continue;
          const int sv = static_cast<int>(localJ & 1);
          const std::size_t c1 = 2 * sharedPairs[v].first + sv;
          if (c1 >= lhs.dim_ || !lhs.unaryFinite_[c1 ^ 1])
            continue;
          if (lhs.getExplicit(r1, c1).has_value())
            continue;
          auto implicitLhs = lhs.get(r1, c1);
          if (!implicitLhs)
            continue;
          auto rValOpt = rhsClosed.get(r2, e.col);
          if (!rValOpt)
            continue;
          int64_t outVal = 0;
          if (!widenBound(u, su, v, sv, *implicitLhs, *rValOpt, outVal))
            continue;
          recordEdge(2 * u + su, localJ, outVal);
        }
      }
    }

    if (rhsClosed.implicitUnaryStrengthened_) {
      std::vector<std::size_t> incNodes, decNodes;
      for (std::size_t u = 0; u < M; ++u) {
        const std::size_t i1 = sharedPairs[u].first;
        const std::size_t i2 = sharedPairs[u].second;
        for (int su = 0; su < 2; ++su) {
          const std::size_t n1 = 2 * i1 + su;
          const std::size_t n2 = 2 * i2 + su;
          if (n1 >= lhs.dim_ || n2 >= rhsClosed.dim_ || !lhs.unaryFinite_[n1] ||
              !rhsClosed.unaryFinite_[n2])
            continue;
          const int64_t h1 = floorHalf64(lhs.unaryVal_[n1]);
          const int64_t h2 = floorHalf64(rhsClosed.unaryVal_[n2]);
          if (h1 < h2)
            incNodes.push_back(2 * u + su);
          else if (h1 > h2)
            decNodes.push_back(2 * u + su);
        }
      }
      auto addAntiCorrelated = [&](const std::vector<std::size_t> &left,
                                   const std::vector<std::size_t> &right) {
        for (std::size_t rowLocal : left) {
          const std::size_t u = rowLocal / 2;
          const int su = static_cast<int>(rowLocal & 1);
          const std::size_t r1 = 2 * sharedPairs[u].first + su;
          const std::size_t r2 = 2 * sharedPairs[u].second + su;
          const int64_t h1i = floorHalf64(lhs.unaryVal_[r1]);
          const int64_t h2i = floorHalf64(rhsClosed.unaryVal_[r2]);
          for (std::size_t colDualLocal : right) {
            const std::size_t colLocal = colDualLocal ^ 1;
            const std::size_t v = colLocal / 2;
            if (v == u)
              continue;
            const int sv = static_cast<int>(colLocal & 1);
            const std::size_t c1 = 2 * sharedPairs[v].first + sv;
            const std::size_t c2 = 2 * sharedPairs[v].second + sv;
            if (lhs.getExplicit(r1, c1).has_value() ||
                rhsClosed.getExplicit(r2, c2).has_value())
              continue;
            const int64_t h1j = floorHalf64(lhs.unaryVal_[c1 ^ 1]);
            const int64_t h2j = floorHalf64(rhsClosed.unaryVal_[c2 ^ 1]);
            const __int128 s1 = static_cast<__int128>(h1i) + h1j;
            const __int128 s2 = static_cast<__int128>(h2i) + h2j;
            if (s2 <= s1 && s1 <= std::numeric_limits<int64_t>::max()) {
              const int64_t clamped =
                  s1 < std::numeric_limits<int64_t>::min()
                      ? std::numeric_limits<int64_t>::min()
                      : static_cast<int64_t>(s1);
              recordEdge(rowLocal, colLocal, clamped);
            }
          }
        }
      };
      addAntiCorrelated(incNodes, decNodes);
      addAntiCorrelated(decNodes, incNodes);
    }
  }

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return OctagonMatrix(0);

  std::vector<std::size_t> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  OctagonMatrix out(K);
  for (const auto &edge : surviving) {
    const std::size_t a = localToOut[edge.localI / 2];
    const std::size_t b = localToOut[edge.localJ / 2];
    if (a != kNone && b != kNone) {
      out.setMinExplicit(2 * a + (edge.localI & 1), 2 * b + (edge.localJ & 1),
                         edge.val);
    }
  }
  return out;
}

OctagonMatrix OctagonMatrix::fusedNarrow(
    const OctagonMatrix &aClosed, const OctagonMatrix &bClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
    std::vector<std::size_t> &keptPositions) {
  keptPositions.clear();
  const std::size_t M = unionPairs.size();
  if (M == 0)
    return OctagonMatrix(0);
  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();

  std::vector<std::size_t> aNodeToLocal(aClosed.dim_, kNone);
  std::vector<std::size_t> bNodeToLocal(bClosed.dim_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    if (unionPairs[u].first != kNone && 2 * unionPairs[u].first + 1 < aClosed.dim_) {
      aNodeToLocal[2 * unionPairs[u].first] = 2 * u;
      aNodeToLocal[2 * unionPairs[u].first + 1] = 2 * u + 1;
    }
    if (unionPairs[u].second != kNone && 2 * unionPairs[u].second + 1 < bClosed.dim_) {
      bNodeToLocal[2 * unionPairs[u].second] = 2 * u;
      bNodeToLocal[2 * unionPairs[u].second + 1] = 2 * u + 1;
    }
  }

  std::vector<std::uint8_t> keep(M, 0);
  auto markFrom = [&](const OctagonMatrix &m,
                      const std::vector<std::size_t> &nodeToLocal) {
    for (std::size_t i = 0; i < m.dim_; ++i) {
      const std::size_t li = nodeToLocal[i];
      if (li == kNone)
        continue;
      for (const Entry &e : m.rows_[i]) {
        const std::size_t lj = nodeToLocal[e.col];
        if (lj == kNone)
          continue;
        if (li == lj) {
          if (e.val < 0)
            keep[li / 2] = 1;
        } else {
          keep[li / 2] = 1;
          keep[lj / 2] = 1;
        }
      }
    }
  };
  markFrom(aClosed, aNodeToLocal);
  markFrom(bClosed, bNodeToLocal);

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return OctagonMatrix(0);

  std::vector<std::size_t> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  OctagonMatrix out(K);
  auto copyMinFrom = [&](const OctagonMatrix &m,
                         const std::vector<std::size_t> &nodeToLocal) {
    for (std::size_t i = 0; i < m.dim_; ++i) {
      const std::size_t li = nodeToLocal[i];
      if (li == kNone)
        continue;
      const std::size_t outU = localToOut[li / 2];
      if (outU == kNone)
        continue;
      const std::size_t outRow = 2 * outU + (li & 1);
      for (const Entry &e : m.rows_[i]) {
        const std::size_t lj = nodeToLocal[e.col];
        if (lj == kNone)
          continue;
        const std::size_t outV = localToOut[lj / 2];
        if (outV == kNone)
          continue;
        out.setMinExplicit(outRow, 2 * outV + (lj & 1), e.val);
      }
    }
  };
  copyMinFrom(aClosed, aNodeToLocal);
  copyMinFrom(bClosed, bNodeToLocal);
  return out;
}

OctagonMatrix OctagonMatrix::fusedNarrowWithThresholds(
    const OctagonMatrix &aClosed, const OctagonMatrix &bClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
    std::vector<std::size_t> &keptPositions,
    const std::vector<int64_t> &thresholds) {
  keptPositions.clear();
  const std::size_t M = unionPairs.size();
  if (M == 0)
    return OctagonMatrix(0);
  constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();

  std::vector<std::size_t> aNodeToLocal(aClosed.dim_, kNone);
  std::vector<std::size_t> bNodeToLocal(bClosed.dim_, kNone);
  for (std::size_t u = 0; u < M; ++u) {
    if (unionPairs[u].first != kNone &&
        2 * unionPairs[u].first + 1 < aClosed.dim_) {
      aNodeToLocal[2 * unionPairs[u].first] = 2 * u;
      aNodeToLocal[2 * unionPairs[u].first + 1] = 2 * u + 1;
    }
    if (unionPairs[u].second != kNone &&
        2 * unionPairs[u].second + 1 < bClosed.dim_) {
      bNodeToLocal[2 * unionPairs[u].second] = 2 * u;
      bNodeToLocal[2 * unionPairs[u].second + 1] = 2 * u + 1;
    }
  }

  auto matchesThreshold = [&](std::size_t u, int su, std::size_t v, int sv,
                              int64_t val) -> bool {
    if (thresholds.empty())
      return false;
    if (u == v && su == sv)
      return false;
    if (u == v && su != sv) {
      if ((val & 1) != 0)
        return false;
      if (su == 1 && sv == 0) {
        return std::binary_search(thresholds.begin(), thresholds.end(),
                                  val / 2);
      }
      int64_t half = val / 2;
      int64_t t;
      if (__builtin_sub_overflow(int64_t{0}, half, &t))
        return false;
      return std::binary_search(thresholds.begin(), thresholds.end(), t);
    }
    return std::binary_search(thresholds.begin(), thresholds.end(), val);
  };

  std::vector<std::uint8_t> keep(M, 0);
  struct NarrowEdge {
    std::size_t localI;
    std::size_t localJ;
    int64_t val;
  };
  std::vector<NarrowEdge> edges;

  auto recordEdge = [&](std::size_t localI, std::size_t localJ, int64_t val) {
    edges.push_back({localI, localJ, val});
    const std::size_t u = localI / 2;
    const std::size_t v = localJ / 2;
    if (localI == localJ) {
      if (val < 0)
        keep[u] = 1;
    } else {
      keep[u] = 1;
      keep[v] = 1;
    }
  };

  // Pass 1: Explicit entries in aClosed; tighten if matching a threshold.
  for (std::size_t i = 0; i < aClosed.dim_; ++i) {
    const std::size_t li = aNodeToLocal[i];
    if (li == kNone)
      continue;
    const std::size_t u = li / 2;
    const int su = static_cast<int>(li & 1);
    const std::size_t bIdxU = unionPairs[u].second;
    for (const Entry &e : aClosed.rows_[i]) {
      const std::size_t lj = aNodeToLocal[e.col];
      if (lj == kNone)
        continue;
      const std::size_t v = lj / 2;
      const int sv = static_cast<int>(lj & 1);
      const std::size_t bIdxV = unionPairs[v].second;
      int64_t outVal = e.val;
      if (bIdxU != kNone && bIdxV != kNone) {
        auto bVal = bClosed.get(2 * bIdxU + su, 2 * bIdxV + sv);
        if (bVal && *bVal < e.val && matchesThreshold(u, su, v, sv, e.val))
          outVal = *bVal;
      }
      recordEdge(li, lj, outVal);
    }
  }

  // Pass 2: Explicit entries in bClosed where aClosed is +inf or matches a
  // threshold via implicit unary strengthening.
  for (std::size_t i = 0; i < bClosed.dim_; ++i) {
    const std::size_t li = bNodeToLocal[i];
    if (li == kNone)
      continue;
    const std::size_t u = li / 2;
    const int su = static_cast<int>(li & 1);
    const std::size_t aIdxU = unionPairs[u].first;
    for (const Entry &e : bClosed.rows_[i]) {
      const std::size_t lj = bNodeToLocal[e.col];
      if (lj == kNone)
        continue;
      const std::size_t v = lj / 2;
      const int sv = static_cast<int>(lj & 1);
      const std::size_t aIdxV = unionPairs[v].first;
      if (aIdxU != kNone && aIdxV != kNone) {
        const std::size_t rA = 2 * aIdxU + su;
        const std::size_t cA = 2 * aIdxV + sv;
        if (aClosed.getExplicit(rA, cA).has_value())
          continue;
        auto aVal = aClosed.get(rA, cA);
        if (!aVal) {
          recordEdge(li, lj, e.val);
        } else if (e.val < *aVal && matchesThreshold(u, su, v, sv, *aVal)) {
          recordEdge(li, lj, e.val);
        }
      } else {
        recordEdge(li, lj, e.val);
      }
    }
  }

  for (std::size_t u = 0; u < M; ++u) {
    if (keep[u])
      keptPositions.push_back(u);
  }
  const std::size_t K = keptPositions.size();
  if (K == 0)
    return OctagonMatrix(0);

  std::vector<std::size_t> localToOut(M, kNone);
  for (std::size_t a = 0; a < K; ++a)
    localToOut[keptPositions[a]] = a;

  OctagonMatrix out(K);
  for (const auto &edge : edges) {
    const std::size_t a = localToOut[edge.localI / 2];
    const std::size_t b = localToOut[edge.localJ / 2];
    if (a != kNone && b != kNone) {
      out.setMinExplicit(2 * a + (edge.localI & 1), 2 * b + (edge.localJ & 1),
                         edge.val);
    }
  }
  return out;
}

OctagonMatrix OctagonMatrix::fusedNarrowDescending(const OctagonMatrix &a,
                                                   const OctagonMatrix &b) {
  if (a.dim_ == 0)
    return b;
  if (b.dim_ == 0 || a.dim_ != b.dim_)
    return a;
  OctagonMatrix out(a.n_);
  for (std::size_t i = 0; i < a.dim_; ++i) {
    for (const Entry &e : a.rows_[i])
      out.setExplicit(i, e.col, e.val);
  }
  for (std::size_t i = 0; i < b.dim_; ++i) {
    for (const Entry &e : b.rows_[i]) {
      if (!a.get(i, e.col).has_value())
        out.setMinExplicit(i, e.col, e.val);
    }
  }
  return out;
}

OctagonMatrix OctagonMatrix::fusedNarrowDescending(
    const OctagonMatrix &aClosed, const OctagonMatrix &bClosed,
    const std::vector<std::pair<std::size_t, std::size_t>> &unionPairs,
    std::vector<std::size_t> &keptPositions) {
  // Classical terminating narrowing coincides with threshold narrowing using an
  // empty threshold set: finite entries in `aClosed` are preserved unchanged,
  // and only +inf entries in `aClosed` are tightened to finite entries in
  // `bClosed`.
  static const std::vector<int64_t> kNoThresholds;
  return fusedNarrowWithThresholds(aClosed, bClosed, unionPairs, keptPositions,
                                   kNoThresholds);
}

void OctagonMatrix::addPred(std::size_t col, std::size_t row) {
  auto &pred = preds_[col];
  auto it = std::lower_bound(pred.begin(), pred.end(), row);
  if (it == pred.end() || *it != row)
    pred.insert(it, row);
}

void OctagonMatrix::removePred(std::size_t col, std::size_t row) {
  auto &pred = preds_[col];
  auto it = std::lower_bound(pred.begin(), pred.end(), row);
  if (it != pred.end() && *it == row)
    pred.erase(it);
}

void OctagonMatrix::setExplicit(std::size_t i, std::size_t j, int64_t c) {
  if (j == (i ^ 1)) {
    unaryVal_[i] = c;
    unaryFinite_[i] = 1;
  }
  auto &row = rows_[i];
  auto it = std::lower_bound(
      row.begin(), row.end(), j,
      [](const Entry &e, std::size_t target) { return e.col < target; });
  if (it != row.end() && it->col == j) {
    it->val = c;
  } else {
    row.insert(it, Entry{j, c});
    addPred(j, i);
  }
}

void OctagonMatrix::setMinExplicit(std::size_t i, std::size_t j, int64_t c) {
  if (j == (i ^ 1)) {
    if (!unaryFinite_[i] || c < unaryVal_[i]) {
      unaryVal_[i] = c;
      unaryFinite_[i] = 1;
    }
  }
  auto &row = rows_[i];
  auto it = std::lower_bound(
      row.begin(), row.end(), j,
      [](const Entry &e, std::size_t target) { return e.col < target; });
  if (it != row.end() && it->col == j) {
    if (c < it->val)
      it->val = c;
  } else {
    row.insert(it, Entry{j, c});
    addPred(j, i);
  }
}

void OctagonMatrix::eraseExplicit(std::size_t i, std::size_t j) {
  if (j == (i ^ 1))
    unaryFinite_[i] = 0;
  auto &row = rows_[i];
  auto it = std::lower_bound(
      row.begin(), row.end(), j,
      [](const Entry &e, std::size_t target) { return e.col < target; });
  if (it != row.end() && it->col == j) {
    row.erase(it);
    removePred(j, i);
  }
}

void OctagonMatrix::materializeImplicitUnary() {
  if (!implicitUnaryStrengthened_)
    return;
  implicitUnaryStrengthened_ = false;
  for (std::size_t i = 0; i < dim_; ++i) {
    if (!unaryFinite_[i])
      continue;
    const __int128 hi = floorHalf64(unaryVal_[i]);
    for (std::size_t j = 0; j < dim_; ++j) {
      if (i == j || j == (i ^ 1) || !unaryFinite_[j ^ 1])
        continue;
      const __int128 bound = hi + floorHalf64(unaryVal_[j ^ 1]);
      if (bound <= std::numeric_limits<int64_t>::max()) {
        const int64_t clamped =
            bound < std::numeric_limits<int64_t>::min()
                ? std::numeric_limits<int64_t>::min()
                : static_cast<int64_t>(bound);
        setMinExplicit(i, j, clamped);
      }
    }
  }
}

bool OctagonMatrix::closeUnaryPair(std::size_t a, std::size_t b) {
  if (unaryFinite_[a]) {
    const __int128 tightened =
        static_cast<__int128>(2) * floorHalf64(unaryVal_[a]);
    const int64_t v = tightened < std::numeric_limits<int64_t>::min()
                          ? std::numeric_limits<int64_t>::min()
                          : static_cast<int64_t>(tightened);
    setExplicit(a, b, v);
  }
  if (unaryFinite_[b]) {
    const __int128 tightened =
        static_cast<__int128>(2) * floorHalf64(unaryVal_[b]);
    const int64_t v = tightened < std::numeric_limits<int64_t>::min()
                          ? std::numeric_limits<int64_t>::min()
                          : static_cast<int64_t>(tightened);
    setExplicit(b, a, v);
  }
  if (unaryFinite_[a] && unaryFinite_[b]) {
    const __int128 sum =
        static_cast<__int128>(unaryVal_[a]) + unaryVal_[b];
    if (sum < 0) {
      setExplicit(a, a, -1);
      implicitUnaryStrengthened_ = false;
      return false;
    }
  }
  return true;
}

bool OctagonMatrix::closeComponentInt64(const std::vector<std::size_t> &nodes,
                         const std::vector<std::size_t> &nodeToLocal) {
  const std::size_t m = nodes.size();
  std::vector<int64_t> dist(m * m, 0);
  std::vector<std::uint8_t> fin(m * m, 0);

  for (std::size_t p = 0; p < m; ++p) {
    dist[p * m + p] = 0;
    fin[p * m + p] = 1;
    for (const Entry &e : rows_[nodes[p]]) {
      const std::size_t q = nodeToLocal[e.col];
      if (q < m) {
        if (!fin[p * m + q] || e.val < dist[p * m + q]) {
          dist[p * m + q] = e.val;
          fin[p * m + q] = 1;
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
      const int64_t ik = dist[iRow + k];
      for (std::size_t j : outCols) {
        const int64_t sum = ik + dist[kRow + j];
        const std::size_t ij = iRow + j;
        if (!fin[ij] || sum < dist[ij]) {
          dist[ij] = sum;
          fin[ij] = 1;
          if (i == j && sum < 0) {
            setExplicit(nodes[i], nodes[i], -1);
            return false;
          }
        }
      }
    }
  }

  // Unary tightening & contradiction check.
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t dual = p ^ 1;
    if (fin[p * m + dual])
      dist[p * m + dual] = 2 * floorHalf64(dist[p * m + dual]);
  }
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t dual = p ^ 1;
    if (fin[p * m + dual] && fin[dual * m + p] &&
        static_cast<__int128>(dist[p * m + dual]) + dist[dual * m + p] < 0) {
      setExplicit(nodes[p], nodes[p], -1);
      return false;
    }
  }

  // Intra-component unary strengthening.
  for (std::size_t p = 0; p < m; ++p) {
    if (!fin[p * m + (p ^ 1)])
      continue;
    const int64_t hp = floorHalf64(dist[p * m + (p ^ 1)]);
    for (std::size_t q = 0; q < m; ++q) {
      if (!fin[(q ^ 1) * m + q])
        continue;
      const int64_t bound = hp + floorHalf64(dist[(q ^ 1) * m + q]);
      if (!fin[p * m + q] || bound < dist[p * m + q]) {
        dist[p * m + q] = bound;
        fin[p * m + q] = 1;
      }
    }
  }

  // Write back to sparse rows and reverse adjacency preds_.
  for (std::size_t p = 0; p < m; ++p)
    preds_[nodes[p]].clear();
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t globalI = nodes[p];
    auto &row = rows_[globalI];
    row.clear();
    unaryFinite_[globalI] = 0;
    for (std::size_t q = 0; q < m; ++q) {
      if (!fin[p * m + q])
        continue;
      const std::size_t globalJ = nodes[q];
      const int64_t val = dist[p * m + q];
      if (q == (p ^ 1)) {
        unaryVal_[globalI] = val;
        unaryFinite_[globalI] = 1;
      }
      row.push_back(Entry{globalJ, val});
      preds_[globalJ].push_back(globalI);
    }
    std::sort(row.begin(), row.end(),
              [](const Entry &a, const Entry &b) { return a.col < b.col; });
  }
  for (std::size_t p = 0; p < m; ++p) {
    auto &pred = preds_[nodes[p]];
    std::sort(pred.begin(), pred.end());
  }
  return true;
}

bool OctagonMatrix::closeComponentWide128(const std::vector<std::size_t> &nodes,
                           const std::vector<std::size_t> &nodeToLocal) {
  const std::size_t m = nodes.size();
  std::vector<__int128> dist(m * m, 0);
  std::vector<std::uint8_t> fin(m * m, 0);
  // Any simple path of length <= m over int64 edges has magnitude <= m * 2^63,
  // vastly below 2^120. Clamping at +/- 2^120 prevents __int128 wraparound
  // only if a negative cycle is already forming.
  const __int128 kWideLimit = static_cast<__int128>(1) << 120;

  for (std::size_t p = 0; p < m; ++p) {
    dist[p * m + p] = 0;
    fin[p * m + p] = 1;
    for (const Entry &e : rows_[nodes[p]]) {
      const std::size_t q = nodeToLocal[e.col];
      if (q < m) {
        const __int128 w = static_cast<__int128>(e.val);
        if (!fin[p * m + q] || w < dist[p * m + q]) {
          dist[p * m + q] = w;
          fin[p * m + q] = 1;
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
            setExplicit(nodes[i], nodes[i], -1);
            return false;
          }
        }
      }
    }
  }

  // Unary tightening in __int128.
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t dual = p ^ 1;
    if (fin[p * m + dual])
      dist[p * m + dual] =
          static_cast<__int128>(2) * floorHalf128(dist[p * m + dual]);
  }

  // Unary contradiction check in __int128 (catches e.g. MIN + (-1) < 0).
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t dual = p ^ 1;
    if (fin[p * m + dual] && fin[dual * m + p] &&
        dist[p * m + dual] + dist[dual * m + p] < 0) {
      setExplicit(nodes[p], nodes[p], -1);
      return false;
    }
  }

  // Intra-component unary strengthening in __int128.
  for (std::size_t p = 0; p < m; ++p) {
    if (!fin[p * m + (p ^ 1)])
      continue;
    const __int128 hp = floorHalf128(dist[p * m + (p ^ 1)]);
    for (std::size_t q = 0; q < m; ++q) {
      if (!fin[(q ^ 1) * m + q])
        continue;
      const __int128 bound = hp + floorHalf128(dist[(q ^ 1) * m + q]);
      if (!fin[p * m + q] || bound < dist[p * m + q]) {
        dist[p * m + q] = bound;
        fin[p * m + q] = 1;
        if (p == q && bound < 0) {
          setExplicit(nodes[p], nodes[p], -1);
          return false;
        }
      }
    }
  }

  // Sound outward projection back to int64_t:
  // - values > INT64_MAX become +inf (omitted);
  // - values < INT64_MIN round outward (upward) to INT64_MIN (still even).
  constexpr __int128 kI64Min = std::numeric_limits<int64_t>::min();
  constexpr __int128 kI64Max = std::numeric_limits<int64_t>::max();
  for (std::size_t p = 0; p < m; ++p)
    preds_[nodes[p]].clear();
  for (std::size_t p = 0; p < m; ++p) {
    const std::size_t globalI = nodes[p];
    auto &row = rows_[globalI];
    row.clear();
    unaryFinite_[globalI] = 0;
    for (std::size_t q = 0; q < m; ++q) {
      if (!fin[p * m + q])
        continue;
      const __int128 w = dist[p * m + q];
      if (w > kI64Max)
        continue;
      const int64_t val =
          w < kI64Min ? std::numeric_limits<int64_t>::min()
                      : static_cast<int64_t>(w);
      const std::size_t globalJ = nodes[q];
      if (q == (p ^ 1)) {
        unaryVal_[globalI] = val;
        unaryFinite_[globalI] = 1;
      }
      row.push_back(Entry{globalJ, val});
      preds_[globalJ].push_back(globalI);
    }
    std::sort(row.begin(), row.end(),
              [](const Entry &a, const Entry &b) { return a.col < b.col; });
  }
  for (std::size_t p = 0; p < m; ++p) {
    auto &pred = preds_[nodes[p]];
    std::sort(pred.begin(), pred.end());
  }
  return true;
}

bool OctagonMatrix::tightenUnaryAndLocalStrengthen(std::size_t edgeI, std::size_t edgeJ) {
  // Collect all nodes touched in the connected component of edgeI / edgeJ.
  std::vector<std::size_t> comp;
  std::vector<std::uint8_t> visited(dim_, 0);
  auto pushNode = [&](std::size_t node) {
    if (node < dim_ && !visited[node]) {
      visited[node] = 1;
      comp.push_back(node);
    }
  };
  pushNode(edgeI);
  pushNode(edgeI ^ 1);
  pushNode(edgeJ);
  pushNode(edgeJ ^ 1);
  for (std::size_t head = 0; head < comp.size(); ++head) {
    const std::size_t u = comp[head];
    pushNode(u ^ 1);
    for (const Entry &e : rows_[u])
      pushNode(e.col);
    for (std::size_t r : preds_[u])
      pushNode(r);
  }

  for (std::size_t node : comp) {
    if (unaryFinite_[node]) {
      const int64_t tightened = 2 * floorHalf64(unaryVal_[node]);
      if (tightened < unaryVal_[node] && potentialsValid_ &&
          potentials_.size() == dim_ &&
          static_cast<__int128>(potentials_[node]) + tightened <
              potentials_[node ^ 1]) {
        potentialsValid_ = false;
      }
      setExplicit(node, node ^ 1, tightened);
    }
  }
  for (std::size_t node : comp) {
    if (unaryFinite_[node] && unaryFinite_[node ^ 1] &&
        static_cast<__int128>(unaryVal_[node]) + unaryVal_[node ^ 1] < 0) {
      setExplicit(node, node, -1);
      implicitUnaryStrengthened_ = false;
      sparseClosed_ = false;
      potentialsValid_ = false;
      return false;
    }
  }
  // Strengthen within this connected component so future incremental
  // shortest-path lookups see tight explicit bounds on all component pairs.
  for (std::size_t u : comp) {
    if (!unaryFinite_[u])
      continue;
    const __int128 hu = floorHalf64(unaryVal_[u]);
    for (std::size_t v : comp) {
      if (!unaryFinite_[v ^ 1])
        continue;
      const __int128 bound = hu + floorHalf64(unaryVal_[v ^ 1]);
      if (bound >= std::numeric_limits<int64_t>::min() &&
          bound <= std::numeric_limits<int64_t>::max()) {
        const int64_t b64 = static_cast<int64_t>(bound);
        if (potentialsValid_ && potentials_.size() == dim_ &&
            static_cast<__int128>(potentials_[u]) + b64 < potentials_[v]) {
          potentialsValid_ = false;
        }
        setMinExplicit(u, v, b64);
      }
    }
  }
  implicitUnaryStrengthened_ = true;
  return true;
}

} // namespace sifa
} // namespace lotus
