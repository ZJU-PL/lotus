#pragma once

#include <deque>
#include <unordered_map>
#include <utility>

template <typename T> struct Node {
  T _val;
  int _rank;
  Node *_parent;

  Node(const T &val, int rank, Node *parent = nullptr)
      : _val(val), _rank(rank), _parent(parent) {}
  Node(T &&val, int rank, Node *parent = nullptr)
      : _val(std::move(val)), _rank(rank), _parent(parent) {}
};

template <typename T> class DisjointSet {
private:
  std::deque<Node<T>> _nodes;
  std::unordered_map<T, Node<T> *> _map;

public:
  DisjointSet() = default;
  ~DisjointSet() = default;

  void makeSet(const T &data) {
    auto [it, inserted] = _map.try_emplace(data, nullptr);
    if (!inserted)
      return;
    _nodes.emplace_back(data, 0);
    Node<T> *node = &_nodes.back();
    node->_parent = node;
    it->second = node;
  }

  void doUnion(const T &data1, const T &data2) {
    Node<T> *node1 = _map.at(data1);
    Node<T> *node2 = _map.at(data2);

    Node<T> *parent1 = findSet(node1), *parent2 = findSet(node2);
    if (parent1 == parent2)
      return;

    if (parent1->_rank >= parent2->_rank) {
      parent1->_rank += parent1->_rank == parent2->_rank;
      parent2->_parent = parent1;
    } else
      parent1->_parent = parent2;
  }

  T findSet(const T &data) { return findSet(_map.at(data))->_val; }

  size_t size() const { return _map.size(); }

  bool contains(const T &data) const { return _map.find(data) != _map.end(); }

  Node<T> *findSet(Node<T> *node) {
    while (node != node->_parent) {
      node->_parent = node->_parent->_parent;
      node = node->_parent;
    }
    return node;
  }

  typename std::unordered_map<T, Node<T> *>::const_iterator begin() const {
    return _map.begin();
  }

  typename std::unordered_map<T, Node<T> *>::const_iterator end() const {
    return _map.end();
  }
};
