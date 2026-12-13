/*
 * @author: rainoftime
 * @brief: OrderedSet is a set data structure that is ordered.
 * 一个有序集合实现，是其他有序容器的基础。它提供了高效的查找、插入和删除操作，同时保持了集合的顺序性。
 */

#pragma once

#include <vector>

using namespace std;

template <class T> class OrderedSet {
private:
  vector<T> vectors;

public:
  using iterator = typename vector<T>::iterator;
  using const_iterator = typename vector<T>::const_iterator;

  OrderedSet() = default;
  OrderedSet(const OrderedSet &other) = default;
  OrderedSet(OrderedSet &&other) noexcept = default;
  OrderedSet &operator=(const OrderedSet &other) = default;
  OrderedSet &operator=(OrderedSet &&other) noexcept = default;

  void erase(const T &v) {
    for (auto It = vectors.begin(); It != vectors.end(); ++It) {
      if ((*It) == v) {
        vectors.erase(It);
        return;
      }
    }
  }

  const_iterator erase(const_iterator iter) { return vectors.erase(iter); }

  iterator erase(iterator iter) { return vectors.erase(iter); }

  bool insert(const T &v) {
    for (const auto &vec : vectors) {
      if (vec == v) {
        return false;
      }
    }
    vectors.push_back(v);
    return true;
  }

  bool insert(T &&v) {
    for (const auto &vec : vectors) {
      if (vec == v) {
        return false;
      }
    }
    vectors.push_back(std::move(v));
    return true;
  }

  const_iterator find(const T &v) const {
    for (auto It = vectors.begin(); It != vectors.end(); ++It) {
      if ((*It) == v) {
        return It;
      }
    }
    return vectors.end();
  }

  int count(const T &v) const {
    for (const auto &elem : vectors) {
      if (elem == v) {
        return 1;
      }
    }
    return 0;
  }

  void pop_back() { vectors.pop_back(); }

  int size() const { return static_cast<int>(vectors.size()); }

  inline iterator begin() { return vectors.begin(); }

  inline iterator end() { return vectors.end(); }

  inline const_iterator begin() const { return vectors.begin(); }

  inline const_iterator end() const { return vectors.end(); }
};
