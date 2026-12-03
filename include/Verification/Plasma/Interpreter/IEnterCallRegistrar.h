//===-- Verification/Plasma/Interpreter/IEnterCallRegistrar.h ---------------===//
//
// Registrar for "enter call" events during DAG interpretation.
//
// When the interpreter hits a call edge (enter call) it can register the
// callee and the abstract state at entry for later processing (e.g. by
// IcfgInterpreter). No-op implementation can be used when not doing
// interprocedural analysis.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

namespace lotus {
namespace plasma {

template <typename StateT> class IEnterCallRegistrar {
public:
  virtual ~IEnterCallRegistrar() = default;

  virtual void registerEnterCall(const std::string &calleeName,
                                 const StateT &calleeInput) = 0;
};

} // namespace plasma
} // namespace lotus

