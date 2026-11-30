//===-- Verification/Sifa/Storage/ILoiStorage.h ---------------------------===//
//
// Storage for predicates/states at "locations of interest".
//
//
//===----------------------------------------------------------------------===//

#pragma once

namespace lotus {
namespace sifa {

template <typename LocationT, typename StateT> class ILoiStorage {
public:
  virtual ~ILoiStorage() = default;
  virtual void store(LocationT location, const StateT &state) = 0;
};

} // namespace sifa
} // namespace lotus

