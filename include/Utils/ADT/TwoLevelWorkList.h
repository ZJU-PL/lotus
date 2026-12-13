#pragma once

#include <cassert>
#include <cstddef>
#include <unordered_map>
#include <utility>
#include <vector>

namespace util {

// A worklist that contains two levels: each element in the global level has its
// own local-level worklist, and the elements of one local-level worklist will
// not get processed until its corresponding global-level element is dequeued.
// This data structure is typically used in an inter-procedural dataflow
// analysis to ensure that all local states of a function are all properly
// propagated until the next function can be processed.
template <typename GlobalWorkList, typename LocalWorkList>
class TwoLevelWorkList {
public:
  using GlobalElemType = typename GlobalWorkList::ElemType;
  using LocalElemType = typename LocalWorkList::ElemType;
  using ElemType = std::pair<GlobalElemType, LocalElemType>;

private:
  GlobalWorkList globalWorkList;

  using WorkListMap = std::unordered_map<GlobalElemType, LocalWorkList>;
  WorkListMap workListMap;

  // Cached pointer to the active front local worklist (reference-stable in
  // std::unordered_map since entries are never erased). Cleared on copy/move.
  mutable LocalWorkList *activeLocal = nullptr;

  LocalWorkList &getActiveLocal(const GlobalElemType &currGlobalElem) {
    if (!activeLocal)
      activeLocal = &workListMap.find(currGlobalElem)->second;
    return *activeLocal;
  }

public:
  TwoLevelWorkList() = default;

  TwoLevelWorkList(const TwoLevelWorkList &other)
      : globalWorkList(other.globalWorkList), workListMap(other.workListMap),
        activeLocal(nullptr) {}

  TwoLevelWorkList(TwoLevelWorkList &&other) noexcept
      : globalWorkList(std::move(other.globalWorkList)),
        workListMap(std::move(other.workListMap)), activeLocal(nullptr) {
    other.activeLocal = nullptr;
  }

  TwoLevelWorkList &operator=(const TwoLevelWorkList &other) {
    if (this != &other) {
      globalWorkList = other.globalWorkList;
      workListMap = other.workListMap;
      activeLocal = nullptr;
    }
    return *this;
  }

  TwoLevelWorkList &operator=(TwoLevelWorkList &&other) noexcept {
    if (this != &other) {
      globalWorkList = std::move(other.globalWorkList);
      workListMap = std::move(other.workListMap);
      activeLocal = nullptr;
      other.activeLocal = nullptr;
    }
    return *this;
  }

  void enqueue(ElemType elem) {
    auto &local = workListMap[elem.first];
    const bool wasEmpty = local.empty();
    if (local.enqueue(std::move(elem.second)) && wasEmpty)
      globalWorkList.enqueue(std::move(elem.first));
  }

  ElemType dequeue() {
    assert(!empty());
    auto currGlobalElem = globalWorkList.front();
    auto &currLocalWorkList = getActiveLocal(currGlobalElem);

    assert(!currLocalWorkList.empty());
    auto currLocalElem = currLocalWorkList.dequeue();

    if (currLocalWorkList.empty()) {
      globalWorkList.dequeue();
      activeLocal = nullptr;
    }

    return std::make_pair(std::move(currGlobalElem), std::move(currLocalElem));
  }

  ElemType front() {
    assert(!empty());
    auto currGlobalElem = globalWorkList.front();
    auto currLocalElem = getActiveLocal(currGlobalElem).front();
    return std::make_pair(std::move(currGlobalElem), std::move(currLocalElem));
  }

  bool empty() const { return globalWorkList.empty(); }

  // Visit only queued contexts and their needed local prefixes. Completed
  // contexts retained in workListMap and all hash-table nodes stay untouched.
  std::vector<ElemType> peek(std::size_t limit) const {
    std::vector<ElemType> result;
    if (!limit || empty())
      return result;
    result.reserve(limit);
    for (const auto &global : globalWorkList.peek(limit)) {
      for (auto &local : workListMap.at(global).peek(limit - result.size()))
        result.emplace_back(global, std::move(local));
      if (result.size() == limit)
        break;
    }
    return result;
  }
};

} // namespace util
