//===-- Verification/Plasma/Engine/LoiStorage.h -----------------------------===//
//
// Storage interfaces and map-backed storage for "locations of interest".
//
//===----------------------------------------------------------------------===//

#pragma once

#include <stdexcept>
#include <unordered_map>

namespace lotus {
namespace plasma {

template <typename LocationT, typename StateT> class ILoiStorage {
public:
  virtual ~ILoiStorage() = default;
  virtual void store(LocationT location, const StateT &state) = 0;
};

template <typename LocationT, typename StateT>
class MapBasedStorage final : public ILoiStorage<LocationT, StateT> {
public:
  void store(LocationT location, const StateT &state) override {
    auto res = map_.emplace(location, state);
    if (!res.second) {
      throw std::logic_error(
          "Tried to register predicate/state for LOI which already had one.");
    }
  }

  const std::unordered_map<LocationT, StateT> &getMap() const { return map_; }

  template <typename Container>
  const std::unordered_map<LocationT, StateT> &
  addDefaultsAndGetMap(const Container &locations, const StateT &defaultState) {
    for (const LocationT &loc : locations)
      map_.emplace(loc, defaultState);
    return map_;
  }

  StateT getSingletonOrDefault(const StateT &defaultState) const {
    if (map_.empty()) {
      return defaultState;
    }
    if (map_.size() == 1) {
      return map_.begin()->second;
    }
    throw std::logic_error("Expected single value but found multiple entries");
  }

private:
  std::unordered_map<LocationT, StateT> map_;
};

} // namespace plasma
} // namespace lotus

#include "llvm/IR/BasicBlock.h"

#include "Verification/Plasma/PlasmaSymAbs.h"
extern template class lotus::plasma::MapBasedStorage<const llvm::BasicBlock *,
                                                   bool>;
extern template class lotus::plasma::MapBasedStorage<const llvm::BasicBlock *,
                                                   lotus::plasma::SymAbsState>;
