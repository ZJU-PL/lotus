//===-- Verification/Sifa/Summarizers/ICallSummarizer.h -------------------===//
//
// Call summarization interface (ported from Ultimate Library-Sifa).
//
// Paper (TACAS 2020 "Ultimate Taipan..."): the call summarization operator
// computes a summary for a procedure call. IcfgInterpreter uses this when
// interpreting ReturnSummary transitions.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

namespace lotus {
namespace sifa {

struct Transition;

template <typename StateT> class ICallSummarizer {
public:
  virtual ~ICallSummarizer() = default;
  virtual StateT summarize(const std::string &calleeName,
                           const StateT &inputAfterCall) = 0;

  /// Call-site aware summarization entrypoint (allows call-string context
  /// tracking). Defaults to context-free `summarize` for existing subclasses.
  virtual StateT summarizeCall(const Transition &t,
                               const std::string &calleeName,
                               const StateT &inputAfterCall) {
    (void)t;
    return summarize(calleeName, inputAfterCall);
  }
};

} // namespace sifa
} // namespace lotus

