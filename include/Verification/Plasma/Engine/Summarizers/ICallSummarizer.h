//===-- Verification/Plasma/Engine/Summarizers/ICallSummarizer.h -------------------===//
//
// Call summarization interface
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

namespace lotus {
namespace plasma {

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

} // namespace plasma
} // namespace lotus

