//===-- Verification/Plasma/Interpreter/NoOpEnterCallRegistrar.h
//-------------===//
//
// No-op implementation of IEnterCallRegistrar (e.g. intraprocedural only).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Interpreter/IEnterCallRegistrar.h"

#include <string>

namespace lotus {
namespace plasma {

template <typename StateT>
class NoOpEnterCallRegistrar final : public IEnterCallRegistrar<StateT> {
public:
  void registerEnterCall(const std::string &calleeName,
                         const StateT &calleeInput) override {
    (void)calleeName;
    (void)calleeInput;
  }
};

} // namespace plasma
} // namespace lotus

