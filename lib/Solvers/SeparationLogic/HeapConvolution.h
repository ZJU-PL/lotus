#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lotus::sep::detail {

inline constexpr size_t MaxHeapStates = 1u << 20;
inline constexpr size_t MaxAnonymous = 4096;

// Mixed-radix heap tables: digit zero means absent, other digits select
// a data class at that address. The outer index counts anonymous cells.
using Table = std::vector<uint8_t>;

class HeapConvolution {
public:
  HeapConvolution(std::vector<size_t> radices, size_t anonymousLimit,
                  bool infinite);
  size_t size() const { return named * (limit + 1); }
  size_t namedSize() const { return named; }

  Table star(const Table &p, const Table &q) const;
  Table wand(const Table &p, const Table &q) const;

private:
  using Counts = std::vector<uint32_t>;
  void transform(Counts &a, bool inverse, bool transpose) const;
  Counts lift(const Table &p, bool adjoint) const;
  Table combine(const Table &p, const Table &q, bool adjoint) const;

  std::vector<size_t> radices;
  size_t named = 1;
  size_t limit;
  bool infinite;
  Table rank;
};

} // namespace lotus::sep::detail
