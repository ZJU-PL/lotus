//===-- Verification/Plasma/Engine/Summarizers/ILoopSummarizer.h -------------------===//
//
// Loop summarization interface operator
// computes a summary for the Kleene-star (re)*. DagInterpreter delegates
// Star nodes to the loop summarizer (FixpointLoopSummarizer).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Utils/Algorithms/PathExpressions/Regex.h"

namespace lotus {
namespace plasma {

template <typename L> class RegexDag;

template <typename L, typename StateT> class ILoopSummarizer {
public:
  virtual ~ILoopSummarizer() = default;
  virtual StateT summarize(const lotus::pathexpressions::Star<L> &star,
                           const StateT &input) = 0;

  virtual StateT summarize(const lotus::pathexpressions::Star<L> &star,
                           const RegexDag<L> *prebuiltDag,
                           const StateT &input) {
    (void)prebuiltDag;
    return summarize(star, input);
  }
};

} // namespace plasma
} // namespace lotus

