#include "HeapConvolution.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <utility>

namespace lotus::sep::detail {

HeapConvolution::HeapConvolution(std::vector<size_t> bases,
                                 size_t anonymousLimit, bool infinite)
    : radices(std::move(bases)), limit(anonymousLimit), infinite(infinite) {
  if (limit > MaxAnonymous)
    throw std::length_error("anonymous convolution limit exceeded");
  rank.push_back(0);
  for (size_t base : radices) {
    if (base < 2 || named > MaxHeapStates / (limit + 1) / base)
      throw std::length_error("invalid dense heap domain");
    rank.resize(named * base);
    for (size_t i = named; i < rank.size(); ++i)
      rank[i] = 1 + rank[i % named];
    named *= base;
  }
}

// Each local poset has bottom (absent) below every data value. Thus a
// zeta step is a broadcast from digit 0, and its transpose a reduction
// into digit 0. Steps on different coordinates commute. Counts are in
// Z/(2^32): cancellation is exact modulo 2^32. A wand counts at most N
// extensions. A fixed union has <= 2^r named splits and <= b(b+1)/2
// anonymous splits (including saturation), with 2^r b <= N, b=limit+1.
static_assert(uint64_t(MaxHeapStates) * (MaxAnonymous + 2) / 2 <= UINT32_MAX);
void HeapConvolution::transform(Counts &a, bool inverse, bool transpose) const {
  size_t stride = 1;
  for (size_t base : radices) {
    size_t block = stride * base;
    for (size_t start = 0; start < a.size(); start += block) {
      for (size_t digit = 1; digit < base; ++digit) {
        for (size_t j = start; j < start + stride; ++j) {
          auto &x = a[j], &y = a[j + digit * stride];
          auto &dst = transpose ? x : y;
          auto src = transpose ? y : x;
          dst += inverse ? -src : src;
        }
      }
    }
    stride = block;
  }
}

HeapConvolution::Counts HeapConvolution::lift(const Table &p,
                                              bool adjoint) const {
  assert(p.size() == size());
  Counts a((radices.size() + 1) * size());
  for (size_t h = 0; h < size(); ++h)
    a[rank[h % named] * size() + h] = adjoint ? !p[h] : p[h];
  // For wand we start at the output of star, with the complement of Q.
  transform(a, adjoint, adjoint);
  return a;
}

Table HeapConvolution::combine(const Table &p, const Table &q,
                               bool adjoint) const {
  auto a = lift(p, false);
  auto b = lift(q, adjoint);
  Counts c(a.size());
  // The product combines ranks and anonymous counts. For a finite
  // universe, overflow means disjoint union is impossible. For infinite
  // locations the last count represents all sufficiently large heaps.
  for (size_t i = 0; i <= radices.size(); ++i) {
    for (size_t j = 0; i + j <= radices.size(); ++j) {
      for (size_t u = 0; u <= limit; ++u) {
        for (size_t v = 0; v <= (infinite ? limit : limit - u); ++v) {
          const size_t x = i * size() + u * named;
          const size_t y = j * size() + v * named;
          const size_t z = (i + j) * size() + std::min(u + v, limit) * named;
          const size_t src = adjoint ? z : y;
          const size_t dst = adjoint ? y : z;
          for (size_t k = 0; k < named; ++k)
            c[dst + k] += a[x + k] * b[src + k];
        }
      }
    }
  }
  // Inversion removes pairs whose union is a strict subheap. Selecting
  // the union's rank removes overlaps. In reverse, transpose the zeta
  // lift instead, obtaining counts of extensions violating Q.
  transform(c, !adjoint, adjoint);
  Table result(size());
  for (size_t h = 0; h < size(); ++h)
    result[h] = (c[rank[h % named] * size() + h] == 0) == adjoint;
  return result;
}

Table HeapConvolution::star(const Table &p, const Table &q) const {
  return combine(p, q, false);
}

Table HeapConvolution::wand(const Table &p, const Table &q) const {
  return combine(p, q, true);
}

} // namespace lotus::sep::detail
