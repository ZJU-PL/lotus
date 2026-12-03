//===-- Verification/Plasma/Engine/EnterCallRegistrar.h ---------------------===//
//
// Registrar interfaces for "enter call" events during DAG/WTO interpretation.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <stdexcept>
#include <string>

namespace lotus {
namespace plasma {

template <typename StateT> class IEnterCallRegistrar {
public:
  virtual ~IEnterCallRegistrar() = default;

  virtual void registerEnterCall(const std::string &calleeName,
                                 const StateT &calleeInput) = 0;
};

template <typename StateT>
class NoOpEnterCallRegistrar final : public IEnterCallRegistrar<StateT> {
public:
  void registerEnterCall(const std::string &calleeName,
                         const StateT &calleeInput) override {
    (void)calleeName;
    (void)calleeInput;
  }
};

template <typename StateT>
class ErrorOnEnterCall final : public IEnterCallRegistrar<StateT> {
public:
  static ErrorOnEnterCall &instance() {
    static ErrorOnEnterCall inst;
    return inst;
  }

  void registerEnterCall(const std::string &calleeName,
                         const StateT &calleeInput) override {
    (void)calleeInput;
    throw std::logic_error(
        "Did not expect any enter calls but received enter call " + calleeName +
        ".");
  }
};

} // namespace plasma
} // namespace lotus
