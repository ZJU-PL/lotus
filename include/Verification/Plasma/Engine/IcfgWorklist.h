//===-- Verification/Plasma/Engine/IcfgWorklist.h ------------------------===//
//
// Procedure scheduling shared by the DAG and WTO interprocedural drivers.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Engine/EnterCallRegistrar.h"
#include "Verification/Plasma/Engine/LoiStorage.h"
#include "Verification/Plasma/Engine/Worklist.h"
#include "Verification/Plasma/Graphs/CallGraph.h"
#include "Verification/Plasma/Support/Transition.h"

#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {
namespace detail {

// Keep one instantiation per state, independent of the procedure interpreter
// and its post-analysis callback. The driver still operates on concrete states.
template <typename StateT>
class IcfgWorklist final : public IEnterCallRegistrar<StateT> {
  using Domain = AbstractDomain<Transition, StateT>;
  using Storage = MapBasedStorage<const llvm::BasicBlock *, StateT>;

  struct CommittedInput {
    StateT state;
    unsigned visits;
  };

public:
  IcfgWorklist(const llvm::Module &module, const CallGraph &cg,
               const Domain &domain, const StateT &initial,
               const llvm::Function *programEntry = nullptr)
      : module_(module), domain_(domain),
        pending_(cg.relevantProceduresTopsorted(),
                 [&domain](const StateT &a, const StateT &b) {
                   return domain.join(a, b);
                 }) {
    // Additional roots (e.g. an opaque callback) may run after arbitrary
    // stores. Do not replay the program's global initializers at their entry.
    for (const llvm::Function *proc : cg.initialProceduresOfInterest())
      pending_.add(proc, programEntry && proc != programEntry ? domain.top()
                                                              : initial);
  }

  void registerEnterCall(const std::string &calleeName,
                         const StateT &input) override {
    if (domain_.isBottom(input))
      return;
    const llvm::Function *callee = module_.getFunction(calleeName);
    if (callee && !callee->isDeclaration() && !alreadyCovered(callee, input))
      pending_.add(callee, input);
  }

  // The returned input remains valid until the next advance(). Enter-call
  // callbacks enqueue new inputs but never change a committed state.
  const StateT *advance() {
    while (pending_.advance()) {
      const llvm::Function *proc = pending_.getWork();
      StateT input = pending_.getInput();
      if (domain_.isBottom(input))
        continue;
      auto it = committed_.find(proc);
      if (it == committed_.end()) {
        auto inserted =
            committed_.emplace(proc, CommittedInput{std::move(input), 1});
        return &inserted.first->second.state;
      }
      auto &old = it->second;
      if (alreadyCovered(old, input))
        continue;
      ++old.visits;
      const StateT joined = domain_.join(old.state, input);
      input = old.visits >= 2 ? domain_.widen(old.state, joined) : joined;
      if (domain_.leq(input, old.state))
        continue;
      old.state = std::move(input);
      return &old.state;
    }
    return nullptr;
  }

  const llvm::Function *procedure() const { return pending_.getWork(); }

  void accumulate(const Storage &procedureStorage) {
    for (const auto &kv : procedureStorage.getMap()) {
      auto inserted = accumulated_.try_emplace(kv.first, kv.second);
      if (!inserted.second) {
        auto &state = inserted.first->second;
        state = domain_.join(state, kv.second);
      }
    }
  }

  void finish(Storage &storage, llvm::ArrayRef<CallGraph::LOI> lois) const {
    for (const auto &kv : accumulated_)
      storage.store(kv.first, kv.second);
    std::vector<const llvm::BasicBlock *> blocks;
    blocks.reserve(lois.size());
    for (const auto &loi : lois) {
      if (loi.second)
        blocks.push_back(loi.second);
    }
    storage.addDefaultsAndGetMap(blocks, domain_.bottom());
  }

private:
  bool alreadyCovered(const CommittedInput &old, const StateT &input) const {
    return domain_.leq(input, old.state) ||
           old.visits == std::numeric_limits<unsigned>::max();
  }
  bool alreadyCovered(const llvm::Function *proc, const StateT &input) const {
    auto it = committed_.find(proc);
    return it != committed_.end() && alreadyCovered(it->second, input);
  }

  const llvm::Module &module_;
  const Domain &domain_;
  PriorityWorklist<const llvm::Function *, StateT> pending_;
  std::unordered_map<const llvm::Function *, CommittedInput> committed_;
  std::unordered_map<const llvm::BasicBlock *, StateT> accumulated_;
};

} // namespace detail
} // namespace plasma
} // namespace lotus
