#pragma once

#include <vector>

class UnionFind final {
  std::vector<unsigned> id;
  std::vector<unsigned> rank;

public:
  UnionFind(unsigned n = 0);

  unsigned mk() {
    unsigned n = static_cast<unsigned>(id.size());
    id.push_back(n);
    rank.push_back(0);
    return n;
  }

  unsigned find(unsigned i) {
    while (id[i] != i) {
      id[i] = id[id[i]];
      i = id[i];
    }
    return i;
  }

  unsigned merge(unsigned p, unsigned q) {
    unsigned i = find(p);
    unsigned j = find(q);
    if (i == j)
      return i;
    if (rank[i] < rank[j]) {
      id[i] = j;
      return j;
    }
    if (rank[i] > rank[j]) {
      id[j] = i;
      return i;
    }
    id[i] = j;
    ++rank[j];
    return j;
  }

  void join(unsigned p, unsigned q) { merge(p, q); }
  bool connected(unsigned p, unsigned q) { return find(p) == find(q); }
};
