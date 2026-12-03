//===-- Verification/Plasma/Engine/Worklist.h -------------------------------===//
//
// Worklist interfaces and implementations (FIFO and priority order).
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <functional>
#include <list>
#include <queue>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

template <typename W, typename I> class IWorklistWithInputs {
public:
  virtual ~IWorklistWithInputs() = default;

  virtual void add(W work, I input) = 0;
  virtual bool advance() = 0;
  virtual W getWork() const = 0;
  virtual I getInput() const = 0;
};

template <typename W, typename I>
class FifoWorklist final : public IWorklistWithInputs<W, I> {
public:
  using MergeFn = std::function<I(const I &, const I &)>;

  explicit FifoWorklist(MergeFn merge) : merge_(std::move(merge)) {}

  void add(W work, I addInput) override {
    auto it = items_.find(work);
    if (it != items_.end()) {
      it->second.input = merge_(it->second.input, addInput);
      return;
    }
    order_.push_back(work);
    items_.emplace(work, Item{std::move(addInput)});
  }

  bool advance() override {
    if (order_.empty()) {
      hasCurrent_ = false;
      return false;
    }
    currentWork_ = order_.front();
    order_.pop_front();
    auto it = items_.find(currentWork_);
    currentInput_ = it->second.input;
    items_.erase(it);
    hasCurrent_ = true;
    return true;
  }

  W getWork() const override {
    ensureAdvanced();
    return currentWork_;
  }

  I getInput() const override {
    ensureAdvanced();
    return currentInput_;
  }

  std::string toString() const {
    std::size_t n = order_.size() + (hasCurrent_ ? 1u : 0u);
    return "FifoWorklist(size=" + std::to_string(n) + ")";
  }

private:
  struct Item {
    I input;
  };

  void ensureAdvanced() const {
    if (!hasCurrent_) {
      throw std::logic_error("Never called advance() on this worklist.");
    }
  }

  MergeFn merge_;
  std::list<W> order_;
  std::unordered_map<W, Item> items_;

  bool hasCurrent_ = false;
  W currentWork_{};
  I currentInput_{};
};

template <typename W, typename I>
class PriorityWorklist final : public IWorklistWithInputs<W, I> {
public:
  using MergeFn = std::function<I(const I &, const I &)>;

  PriorityWorklist(std::vector<W> order, MergeFn merge)
      : idxToWork_(std::move(order)), merge_(std::move(merge)) {
    for (std::size_t i = 0; i < idxToWork_.size(); ++i) {
      workToIdx_.emplace(idxToWork_[i], static_cast<int>(i));
    }
  }

  void add(W work, I newInput) override {
    const auto it = workToIdx_.find(work);
    if (it == workToIdx_.end()) {
      throw std::invalid_argument(
          "Tried to insert element unknown in custom order");
    }
    const int idx = it->second;

    auto inIt = inputs_.find(idx);
    if (inIt != inputs_.end()) {
      inIt->second = merge_(inIt->second, newInput);
      return;
    }
    pq_.push(idx);
    inputs_.emplace(idx, std::move(newInput));
  }

  bool advance() override {
    if (pq_.empty()) {
      hasCurrent_ = false;
      return false;
    }
    const int idx = pq_.top();
    pq_.pop();
    currentWork_ = idxToWork_.at(static_cast<std::size_t>(idx));
    auto it = inputs_.find(idx);
    currentInput_ = it->second;
    inputs_.erase(it);
    hasCurrent_ = true;
    return true;
  }

  W getWork() const override {
    ensureAdvanced();
    return currentWork_;
  }

  I getInput() const override {
    ensureAdvanced();
    return currentInput_;
  }

  std::string toString() const {
    return "PriorityWorklist(size=" +
           std::to_string(pq_.size() + (hasCurrent_ ? 1u : 0u)) + ")";
  }

private:
  void ensureAdvanced() const {
    if (!hasCurrent_) {
      throw std::logic_error("Never called advance() on this worklist.");
    }
  }

  std::vector<W> idxToWork_;
  std::unordered_map<W, int> workToIdx_;

  std::priority_queue<int, std::vector<int>, std::greater<int>> pq_;
  std::unordered_map<int, I> inputs_;

  MergeFn merge_;

  bool hasCurrent_ = false;
  W currentWork_{};
  I currentInput_{};
};

} // namespace plasma
} // namespace lotus

#include "llvm/IR/Function.h"

#include "Verification/Plasma/Graphs/RegexDag/RegexDagNode.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/Support/Transition.h"
extern template class lotus::plasma::PriorityWorklist<
    lotus::plasma::RegexDagNode<lotus::plasma::Transition> *, bool>;
extern template class lotus::plasma::PriorityWorklist<
    lotus::plasma::RegexDagNode<lotus::plasma::Transition> *,
    lotus::plasma::SymAbsState>;
extern template class lotus::plasma::PriorityWorklist<const llvm::Function *,
                                                    bool>;
