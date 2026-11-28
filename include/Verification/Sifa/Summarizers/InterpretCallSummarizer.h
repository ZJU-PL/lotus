//===-- Verification/Sifa/Summarizers/InterpretCallSummarizer.h -----------===//
//
// Call summarization operator (ported from Ultimate Library-Sifa).
//
// Paper (TACAS 2020 "Ultimate Taipan..."): the call summarization operator
// computes a summary for a procedure call, either with or without considering
// the context. This implementation interprets the callee (entry->return) to
// compute the summary.
//
// Ultimate-aligned: SifaStats CALL_SUMMARIZER_NEW_COMPUTATION_TIME,
// CACHE_MISSES.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Module.h"

#include "Verification/Sifa/Caches/ProcedureResourceCache.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lotus {
namespace sifa {

template <typename StateT>
class InterpretCallSummarizer final : public ICallSummarizer<StateT> {
public:
  using Domain = AbstractDomain<Transition, StateT>;

  InterpretCallSummarizer(SifaStats &stats, const llvm::Module &M,
                          ProcedureResourceCache &cache,
                          DagInterpreter<Transition, StateT> &dagInterpreter,
                          const Domain &domain)
      : stats_(stats), M_(M), cache_(cache), dagInterpreter_(dagInterpreter),
        domain_(&domain) {}

  /// Legacy constructor without domain (uses default equal() via leq).
  InterpretCallSummarizer(SifaStats &stats, const llvm::Module &M,
                          ProcedureResourceCache &cache,
                          DagInterpreter<Transition, StateT> &dagInterpreter)
      : stats_(stats), M_(M), cache_(cache), dagInterpreter_(dagInterpreter),
        domain_(nullptr) {}

  static constexpr std::size_t kMaxCacheEntriesPerCallee = 8;
  static constexpr unsigned kMaxCallDepth = 16;

  StateT summarize(const std::string &calleeName,
                   const StateT &inputAfterCall) override {
    const llvm::Function *callee = M_.getFunction(calleeName);
    if (!callee || callee->isDeclaration()) {
      // External function: assume identity (conservative).
      return inputAfterCall;
    }

    stats_.increment(SifaStats::Key::CALL_SUMMARIZER_APPLICATIONS);

    // Check exact context-sensitive cache first.
    auto &entries = resultCache_[callee];
    for (auto &e : entries) {
      if (statesEqual(e.first, inputAfterCall)) {
        return e.second;
      }
    }

    // Break direct/mutual recursion and excessive call depth soundly via top().
    if (inProgress_.count(callee) > 0 || callDepth_ >= kMaxCallDepth) {
      return domain_ ? domain_->top() : inputAfterCall;
    }

    // If a callee exceeds the bounded context-sensitive entry budget, compute
    // and reuse one sound context-insensitive top() summary for further calls.
    if (domain_ && entries.size() >= kMaxCacheEntriesPerCallee) {
      auto topIt = topSummaryCache_.find(callee);
      if (topIt != topSummaryCache_.end()) {
        return topIt->second;
      }
      stats_.increment(SifaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
      stats_.start(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      ActiveGuard guard(inProgress_, callDepth_, callee);
      const ProcedureResources &res = cache_.resourcesOf(*callee);
      StateT summary = dagInterpreter_.interpretForSingleMarker(
          res.getRegexDag(), res.getDagOverlayPathToReturn(), domain_->top());
      stats_.stop(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);
      topSummaryCache_.emplace(callee, summary);
      return summary;
    }

    stats_.increment(SifaStats::Key::CALL_SUMMARIZER_CACHE_MISSES);
    stats_.start(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);

    ActiveGuard guard(inProgress_, callDepth_, callee);
    const ProcedureResources &res = cache_.resourcesOf(*callee);
    StateT result = dagInterpreter_.interpretForSingleMarker(
        res.getRegexDag(), res.getDagOverlayPathToReturn(), inputAfterCall);

    stats_.stop(SifaStats::Key::CALL_SUMMARIZER_NEW_COMPUTATION_TIME);

    resultCache_[callee].emplace_back(inputAfterCall, result);
    return result;
  }

private:
  struct ActiveGuard {
    std::unordered_set<const llvm::Function *> &inProgress;
    unsigned &depth;
    const llvm::Function *fn;
    ActiveGuard(std::unordered_set<const llvm::Function *> &s, unsigned &d,
                const llvm::Function *f)
        : inProgress(s), depth(d), fn(f) {
      inProgress.insert(fn);
      ++depth;
    }
    ~ActiveGuard() {
      --depth;
      inProgress.erase(fn);
    }
  };

  bool statesEqual(const StateT &a, const StateT &b) const {
    if (domain_)
      return domain_->equal(a, b);
    // Fallback: use operator== if available (works for bool, etc.).
    return a == b;
  }

  SifaStats &stats_;
  const llvm::Module &M_;
  ProcedureResourceCache &cache_;
  DagInterpreter<Transition, StateT> &dagInterpreter_;
  const Domain *domain_ = nullptr;

  std::unordered_set<const llvm::Function *> inProgress_;
  unsigned callDepth_ = 0;
  std::unordered_map<const llvm::Function *,
                     std::vector<std::pair<StateT, StateT>>>
      resultCache_;
  std::unordered_map<const llvm::Function *, StateT> topSummaryCache_;
};

} // namespace sifa
} // namespace lotus

