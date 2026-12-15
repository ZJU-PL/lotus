#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace lotus::sep::detail {

struct Incomplete {
  std::string reason;
};

struct HeapState {
  std::vector<size_t> digits;
  size_t count = 0;
};

// A Cartesian product of allowed named digits and an inclusive interval
// of anonymous counts. Negation applies to the union, not each factor.
struct Box {
  std::vector<uint8_t> allowed;
  size_t lo = 0;
  size_t hi = 0;
};

struct Support {
  std::vector<Box> boxes;
  bool negated = false;
};

class SparseConvolution {
public:
  SparseConvolution(const std::vector<size_t> &bases, size_t limit,
                    bool infinite, size_t maxStates);
  Support unit(const HeapState &h) const;
  std::optional<HeapState> witness(const Support &s) const;
  Support intersect(const Support &a, const Support &b) const;
  Support unite(const Support &a, const Support &b) const;
  Support star(const Support &p, const Support &q) const;
  Support wand(const Support &p, const Support &q) const;

private:
  std::vector<size_t> offsets{0};
  size_t limit;
  bool infinite;
  size_t maxStates;

  void append(Support &out, Box box) const;
  Support positive(const Support &s) const;
  Support subtract(Support a, const Support &b) const;
  std::optional<Box> overlap(const Box &a, const Box &b) const;
  std::optional<Box> product(const Box &a, const Box &b, bool transpose) const;
};

} // namespace lotus::sep::detail
