//===-- Verification/Plasma/Storage/ILoiStorage.h ---------------------------===//
//
// Storage for predicates/states at "locations of interest".
//
//
//===----------------------------------------------------------------------===//

#pragma once

namespace lotus {
namespace plasma {

template <typename LocationT, typename StateT> class ILoiStorage {
public:
  virtual ~ILoiStorage() = default;
  virtual void store(LocationT location, const StateT &state) = 0;
};

} // namespace plasma
} // namespace lotus

