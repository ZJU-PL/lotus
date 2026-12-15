#include "SparseConvolution.h"

#include <algorithm>
#include <utility>

namespace lotus::sep::detail {

SparseConvolution::SparseConvolution(const std::vector<size_t> &bases,
                                     size_t limit, bool infinite,
                                     size_t maxStates)
    : limit(limit), infinite(infinite), maxStates(maxStates) {
  for (auto b : bases)
    offsets.push_back(offsets.back() + b);
}

Support SparseConvolution::unit(const HeapState &h) const {
  Box box{std::vector<uint8_t>(offsets.back()), h.count, h.count};
  for (size_t i = 0; i < h.digits.size(); ++i)
    box.allowed[offsets[i] + h.digits[i]] = 1;
  Support result;
  result.boxes.push_back(std::move(box));
  return result;
}

void SparseConvolution::append(Support &out, Box box) const {
  if (out.boxes.size() >= maxStates)
    throw Incomplete{"sparse support limit exceeded"};
  out.boxes.push_back(std::move(box));
}

std::optional<Box> SparseConvolution::overlap(const Box &a,
                                              const Box &b) const {
  Box c = a;
  c.lo = std::max(a.lo, b.lo);
  c.hi = std::min(a.hi, b.hi);
  if (c.lo > c.hi)
    return std::nullopt;
  for (size_t i = 1; i < offsets.size(); ++i) {
    bool any = false;
    for (size_t j = offsets[i - 1]; j < offsets[i]; ++j) {
      c.allowed[j] &= b.allowed[j];
      any |= c.allowed[j];
    }
    if (!any)
      return std::nullopt;
  }
  return c;
}

// Split A around A intersect B. Each surviving piece differs from the
// intersection in its first mismatching coordinate, so no enumeration
// of the Cartesian product is needed.
Support SparseConvolution::subtract(Support a, const Support &b) const {
  for (const auto &exclude : b.boxes) {
    Support next;
    for (auto &box : a.boxes) {
      auto common = overlap(box, exclude);
      if (!common) {
        append(next, std::move(box));
        continue;
      }
      if (box.lo < common->lo) {
        Box low = box;
        low.hi = common->lo - 1;
        append(next, std::move(low));
      }
      if (box.hi > common->hi) {
        Box high = box;
        high.lo = common->hi + 1;
        append(next, std::move(high));
      }
      box.lo = common->lo;
      box.hi = common->hi;
      for (size_t i = 1; i < offsets.size(); ++i) {
        const auto begin = offsets[i - 1], end = offsets[i];
        if (std::equal(box.allowed.begin() + begin, box.allowed.begin() + end,
                       common->allowed.begin() + begin))
          continue;
        Box outside = box;
        for (size_t j = begin; j < end; ++j) {
          outside.allowed[j] &= !common->allowed[j];
          box.allowed[j] = common->allowed[j];
        }
        append(next, std::move(outside));
      }
    }
    a = std::move(next);
    if (a.boxes.empty())
      break;
  }
  return a;
}

Support SparseConvolution::positive(const Support &s) const {
  if (!s.negated)
    return s;
  Box all{std::vector<uint8_t>(offsets.back(), 1), 0, limit};
  return subtract(Support{{std::move(all)}}, s);
}

std::optional<HeapState> SparseConvolution::witness(const Support &s) const {
  if (s.negated)
    return witness(positive(s));
  if (s.boxes.empty())
    return std::nullopt;
  auto &box = s.boxes.front();
  HeapState h;
  h.count = box.lo;
  for (size_t i = 1; i < offsets.size(); ++i) {
    auto start = box.allowed.begin() + offsets[i - 1];
    h.digits.push_back(std::find(start, box.allowed.begin() + offsets[i], 1) -
                       start);
  }
  return h;
}

Support SparseConvolution::intersect(const Support &a, const Support &b) const {
  if (a.negated && b.negated) {
    Support out = a;
    for (auto &box : b.boxes)
      append(out, box);
    return out;
  }
  if (a.negated)
    return subtract(b, a);
  if (b.negated)
    return subtract(a, b);
  Support out;
  for (auto &x : a.boxes)
    for (auto &y : b.boxes)
      if (auto c = overlap(x, y))
        append(out, std::move(*c));
  return out;
}

Support SparseConvolution::unite(const Support &a, const Support &b) const {
  if (a.negated || b.negated) {
    auto x = a, y = b;
    x.negated = !x.negated;
    y.negated = !y.negated;
    auto out = intersect(x, y);
    out.negated = !out.negated;
    return out;
  }
  Support out = a;
  for (auto &box : b.boxes)
    append(out, box);
  return out;
}

// Direct image of disjoint union, or inverse image under extension by A.
// Anonymous counts use interval addition / subtraction. A saturated final
// count at limit admits any larger sum, not just a sum equal to limit.
std::optional<Box> SparseConvolution::product(const Box &a, const Box &b,
                                              bool transpose) const {
  Box out;
  if (transpose) {
    if (a.lo > b.hi)
      return std::nullopt;
    out.lo = b.lo > a.hi ? b.lo - a.hi : 0;
    out.hi = infinite && b.hi == limit ? limit : b.hi - a.lo;
  } else {
    if (!infinite && a.lo + b.lo > limit)
      return std::nullopt;
    out.lo = std::min(limit, a.lo + b.lo);
    out.hi = std::min(limit, a.hi + b.hi);
  }
  out.allowed.resize(offsets.back());
  for (size_t i = 1; i < offsets.size(); ++i) {
    size_t z = offsets[i - 1];
    bool any = false;
    for (size_t j = z; j < offsets[i]; ++j) {
      // Extension absent: input and output agree. Otherwise the other
      // operand must be absent and the union has the extension's digit.
      if (a.allowed[z] && b.allowed[j])
        out.allowed[j] = 1;
      if (a.allowed[j] && b.allowed[transpose ? j : z])
        out.allowed[transpose ? z : j] = 1;
      any |= out.allowed[j];
    }
    if (!any && !out.allowed[z])
      return std::nullopt;
  }
  return out;
}

Support SparseConvolution::star(const Support &p, const Support &q) const {
  auto a = positive(p), b = positive(q);
  Support out;
  for (const auto &x : a.boxes)
    for (const auto &y : b.boxes)
      if (auto c = product(x, y, false))
        append(out, std::move(*c));
  return out;
}

Support SparseConvolution::wand(const Support &p, const Support &q) const {
  auto a = positive(p), bad = q;
  bad.negated = !bad.negated;
  bad = positive(bad);
  Support out;
  out.negated = true;
  for (const auto &x : a.boxes)
    for (const auto &y : bad.boxes)
      if (auto c = product(x, y, true))
        append(out, std::move(*c));
  return out;
}

} // namespace lotus::sep::detail
