#include "Utils/ADT/UnionFind.h"

#include <numeric>

// Constructs a Union-Find data structure with n elements.
UnionFind::UnionFind(unsigned n) : id(n), rank(n, 0) {
  std::iota(id.begin(), id.end(), 0u);
}
