/*
 * This file implements two containers, PushPopVector
 * and PushPopCache, which support push/pop operations.
 *
 * Whenever a pop operation is called, the elements
 * added to the structure after last push operation.
 *
 * PushPopCache guarantees the uniqueness of the elements
 * in the container, while PushPopVector does not have the
 * guarantee.
 *
 * Usage senecrios: ?
 */

#pragma once

#include <cassert>
#include <cstddef>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

template <typename T> class PushPopVector {
protected:
  std::vector<size_t> CacheStack;
  std::vector<T> CacheVector;

  size_t LastSz = 0;

public:
  virtual ~PushPopVector() {}

  virtual void add(T N) { CacheVector.push_back(std::move(N)); }

  void push_back(T N) { add(std::move(N)); }

  template <typename VecTy> void addAll(const VecTy &Vec) {
    CacheVector.reserve(CacheVector.size() + Vec.size());
    for (size_t I = 0, E = Vec.size(); I < E; ++I) {
      push_back(Vec[I]);
    }
  }

  T &operator[](size_t Index) {
    assert(Index < size());
    return CacheVector[Index];
  }

  virtual void push() { CacheStack.push_back(CacheVector.size()); }

  virtual void pop(unsigned N = 1) {
    if (N == 0)
      return;
    assert(CacheStack.size() >= N);
    const size_t OrigSz = size();
    const size_t TargetIdx = CacheStack.size() - N;
    const size_t TargetSz = CacheStack[TargetIdx];
    CacheStack.resize(TargetIdx);

    if (TargetSz != OrigSz) {
      assert(TargetSz < OrigSz);
      CacheVector.erase(CacheVector.begin() + TargetSz, CacheVector.end());
    }

    if (LastSz > CacheVector.size()) {
      LastSz = CacheVector.size();
    }
  }

  virtual void reset() {
    CacheStack.clear();
    CacheVector.clear();
    LastSz = 0;
  }

  size_t size() const { return CacheVector.size(); }

  bool empty() const { return CacheVector.empty(); }

  const std::vector<T> &getCacheVector() const { return CacheVector; }

  /// This function only gets the elements you have
  /// not got using this function.
  ///
  /// The first call of this function returns the all
  /// the elements. A second call of the function
  /// with an argument \c false will return elements
  /// newly added. A second call of the function with
  /// an argument \c true will return all the elements.
  std::pair<typename std::vector<T>::iterator,
            typename std::vector<T>::iterator>
  getCacheVector(bool Restart) {
    if (Restart) {
      LastSz = 0;
    }

    size_t Start = LastSz;
    size_t End = CacheVector.size();

    LastSz = End;
    return std::make_pair(CacheVector.begin() + Start, CacheVector.end());
  }
};

template <typename T> class PushPopCache : public PushPopVector<T> {
protected:
  std::unordered_set<T> CacheSet;

public:
  virtual ~PushPopCache() {}

  bool contains(const T &N) const { return CacheSet.find(N) != CacheSet.end(); }

  virtual void add(T N) {
    if (CacheSet.insert(N).second) {
      PushPopVector<T>::add(std::move(N));
    }

    // CacheSet.insert guarantees CacheVector.size() == CacheSet.size(),
    // which means that every element in the vector is unique.
    assert(PushPopVector<T>::CacheVector.size() == CacheSet.size());
  }

  virtual void pop(unsigned N = 1) {
    if (N == 0)
      return;
    auto &Stack = PushPopVector<T>::CacheStack;
    auto &Vec = PushPopVector<T>::CacheVector;
    assert(Stack.size() >= N);
    const size_t TargetIdx = Stack.size() - N;
    const size_t P = Stack[TargetIdx];
    Stack.resize(TargetIdx);

    if (P == 0) {
      Vec.clear();
      CacheSet.clear();
    } else {
      while (Vec.size() > P) {
        CacheSet.erase(Vec.back());
        Vec.pop_back();
      }
    }

    if (PushPopVector<T>::LastSz > Vec.size()) {
      PushPopVector<T>::LastSz = Vec.size();
    }
  }

  virtual void reset() {
    PushPopVector<T>::reset();
    CacheSet.clear();
  }

  const std::unordered_set<T> &getCacheSet() const { return CacheSet; }
};
