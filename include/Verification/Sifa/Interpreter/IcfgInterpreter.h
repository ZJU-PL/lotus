//===-- Verification/Sifa/Interpreter/IcfgInterpreter.h ------------------===//
//
// ICFG interpreter (ported from Ultimate Library-Sifa).
//
// Paper (TACAS 2020 "Ultimate Taipan with Symbolic Interpretation and Fluid
// Abstractions"): generates for a (partial) ICFG and LOIs (locations of
// interest) a set of path expressions as RegexDAGs. Coordinates DagInterpreter
// per procedure, enter-call registration, and call summarization.
//
// Interprets from entry procedures, fills storage for LOIs, and uses
// IEnterCallRegistrar + ICallSummarizer for call/return handling.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Module.h"

#include "Verification/Sifa/Caches/ProcedureResourceCache.h"
#include "Verification/Sifa/CallGraph.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Fluid/IFluid.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Storage/MapBasedStorage.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/Summarizers/InterpretCallSummarizer.h"
#include "Verification/Sifa/Summarizers/LoopThresholds.h"
#include "Verification/Sifa/Worklist/PriorityWorklist.h"

#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace symabs_ai {
class HeapRegionOracle;
} // namespace symabs_ai

namespace lotus {
namespace sifa {

/// Interprocedural Sifa interpreter: worklist of (procedure, input state),
/// DagInterpreter per procedure, enter-call registration and call
/// summarization. Ultimate-aligned: optional logging hooks (logStartingSifa,
/// logEnterProcedure, etc.).
template <typename StateT> class IcfgInterpreter {
public:
  using LOI = CallGraph::LOI;
  using Domain = AbstractDomain<Transition, StateT>;
  using DagIpr = DagInterpreter<Transition, StateT>;
  using LoopSummarizer = ILoopSummarizer<Transition, StateT>;
  using CallSummarizer = ICallSummarizer<StateT>;
  using LoopSummarizerFactory =
      std::function<std::unique_ptr<LoopSummarizer>(DagIpr &)>;
  using CallSummarizerFactory =
      std::function<std::unique_ptr<CallSummarizer>(DagIpr &)>;

  /// Ultimate-aligned: allErrorLocations(icfg). Returns LOIs for all blocks
  /// that call error-like functions (e.g. __VERIFIER_error, abort). Use as LOI
  /// set for interpret() when targeting error locations.
  static std::vector<LOI> allErrorLocations(const llvm::Module &M) {
    return CallGraph::gatherErrorLocations(M);
  }

  IcfgInterpreter(const llvm::Module &M, const llvm::Function *entry,
                  const std::vector<LOI> &locationsOfInterest, SifaStats &stats,
                  const Domain &domain, const IFluid<StateT> &fluid,
                  const StateT &initialState,
                  const symabs_ai::HeapRegionOracle *oracle = nullptr)
      : IcfgInterpreter(M,
                        entry ? llvm::ArrayRef<const llvm::Function *>{entry}
                              : llvm::ArrayRef<const llvm::Function *>{},
                        locationsOfInterest, stats, domain, fluid,
                        initialState, oracle) {}

  IcfgInterpreter(const llvm::Module &M,
                  llvm::ArrayRef<const llvm::Function *> initialProcedures,
                  const std::vector<LOI> &locationsOfInterest, SifaStats &stats,
                  const Domain &domain, const IFluid<StateT> &fluid,
                  const StateT &initialState,
                  const symabs_ai::HeapRegionOracle *oracle = nullptr)
      : M_(M), lois_(locationsOfInterest), stats_(stats), domain_(domain),
        fluid_(fluid), initialState_(initialState),
        cg_(M, initialProcedures, locationsOfInterest, oracle),
        procResCache_(stats_, cg_, M) {
    resetSummarizerFactories();
  }

  /// Ultimate-aligned: optional logging. No-op if not set.
  void setOnStartingInterpretation(std::function<void()> f) {
    onStartingInterpretation_ = std::move(f);
  }
  void setOnEnterProcedure(
      std::function<void(const llvm::Function *, const StateT &)> f) {
    onEnterProcedure_ = std::move(f);
  }
  void setOnInterpretationFinished(
      std::function<
          void(const MapBasedStorage<const llvm::BasicBlock *, StateT> &)>
          f) {
    onInterpretationFinished_ = std::move(f);
  }
  void setLoopSummarizerFactory(LoopSummarizerFactory factory) {
    loopSummarizerFactory_ = std::move(factory);
  }
  void setCallSummarizerFactory(CallSummarizerFactory factory) {
    callSummarizerFactory_ = std::move(factory);
  }
  void setLoopFixpointOptions(LoopFixpointOptions opts) {
    loopFixpointOptions_ = std::move(opts);
    resetSummarizerFactories();
  }
  void setCallSummarizerOptions(CallSummarizerOptions opts) {
    callSummarizerOptions_ = std::move(opts);
    resetSummarizerFactories();
  }

  /// Ultimate-aligned: callGraph(), procedureResourceCache().
  const CallGraph &callGraph() const { return cg_; }
  const ProcedureResourceCache &procedureResourceCache() const {
    return procResCache_;
  }
  ProcedureResourceCache &procedureResourceCache() { return procResCache_; }

  /// Run interprocedural interpretation; fill \p storage with states at LOIs.
  /// Ultimate-aligned: OVERALL_TIME start/stop,
  /// ICFG_INTERPRETER_ENTERED_PROCEDURES.
  void interpret(MapBasedStorage<const llvm::BasicBlock *, StateT> &storage) {
    interpret(storage,
              [](const ProcedureResourceCache &, DagIpr &, CallSummarizer *,
                 const MapBasedStorage<const llvm::BasicBlock *, StateT> &) {});
  }

  /// Overload invoking \p onFinishedWithSummarizer after interprocedural
  /// interpretation finishes while ProcedureResourceCache, DagIpr, and the
  /// warm CallSummarizer remain alive (used by Route-B post-interpretation
  /// block-step checking across interprocedural calls).
  template <typename PostFn>
  void interpret(MapBasedStorage<const llvm::BasicBlock *, StateT> &storage,
                 PostFn &&onFinishedWithSummarizer) {
    stats_.start(SifaStats::Key::OVERALL_TIME);
    if (onStartingInterpretation_)
      onStartingInterpretation_();

    DagIpr dagInterpreter(stats_, domain_, fluid_);
    std::unique_ptr<LoopSummarizer> loopSum =
        loopSummarizerFactory_ ? loopSummarizerFactory_(dagInterpreter)
                               : nullptr;
    if (!loopSum) {
      throw std::logic_error("IcfgInterpreter missing loop summarizer");
    }
    dagInterpreter.setLoopSummarizer(*loopSum);

    std::unique_ptr<CallSummarizer> callSum =
        callSummarizerFactory_ ? callSummarizerFactory_(dagInterpreter)
                               : nullptr;
    if (callSum) {
      dagInterpreter.setCallSummarizer(callSum.get());
    }

    const auto &procs = cg_.relevantProceduresTopsorted();
    std::vector<const llvm::Function *> order(procs.begin(), procs.end());
    PriorityWorklist<const llvm::Function *, StateT> worklist(
        order,
        [&](const StateT &a, const StateT &b) { return domain_.join(a, b); });
    std::unordered_map<const llvm::Function *, StateT> committedInput;
    std::unordered_map<const llvm::Function *, unsigned> visitCount;
    std::unordered_map<const llvm::BasicBlock *, StateT> accumulatedStorage;
    IcfgEnterCallRegistrar enterCallRegistrar(&M_, &worklist, &domain_,
                                              &committedInput, &visitCount);
    dagInterpreter.setEnterCallRegistrar(&enterCallRegistrar);

    for (const llvm::Function *proc : cg_.initialProceduresOfInterest()) {
      worklist.add(proc, initialState_);
    }

    constexpr unsigned kMaxProcVisits = std::numeric_limits<unsigned>::max();
    while (worklist.advance()) {
      const llvm::Function *F = worklist.getWork();
      StateT input = worklist.getInput();
      if (domain_.isBottom(input)) {
        continue;
      }

      auto cIt = committedInput.find(F);
      if (cIt != committedInput.end()) {
        if (domain_.leq(input, cIt->second)) {
          continue;
        }
        unsigned &visits = visitCount[F];
        if (visits >= kMaxProcVisits) {
          continue;
        }
        ++visits;
        const StateT joined = domain_.join(cIt->second, input);
        input = (visits >= 2) ? domain_.widen(cIt->second, joined) : joined;
        if (domain_.leq(input, cIt->second)) {
          continue;
        }
        cIt->second = input;
      } else {
        committedInput.emplace(F, input);
        visitCount.emplace(F, 1u);
      }

      stats_.increment(SifaStats::Key::ICFG_INTERPRETER_ENTERED_PROCEDURES);
      if (onEnterProcedure_)
        onEnterProcedure_(F, input);

      const ProcedureResources &res = procResCache_.resourcesOf(*F);
      MapBasedStorage<const llvm::BasicBlock *, StateT> procStorage;
      dagInterpreter.interpretWithCalls(
          res.getRegexDag(), res.getDagOverlayPathToLoisAndEnterCalls(), input,
          procStorage, enterCallRegistrar);
      for (const auto &kv : procStorage.getMap()) {
        auto accIt = accumulatedStorage.find(kv.first);
        if (accIt == accumulatedStorage.end()) {
          accumulatedStorage.emplace(kv.first, kv.second);
        } else {
          accIt->second = domain_.join(accIt->second, kv.second);
        }
      }
    }

    for (const auto &kv : accumulatedStorage) {
      storage.store(kv.first, kv.second);
    }

    std::vector<const llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(lois_.size());
    for (const LOI &loi : lois_) {
      if (loi.second) {
        loiBlocks.push_back(loi.second);
      }
    }
    storage.addDefaultsAndGetMap(loiBlocks, domain_.bottom());

    stats_.stop(SifaStats::Key::OVERALL_TIME);
    onFinishedWithSummarizer(procResCache_, dagInterpreter, callSum.get(),
                             storage);
    if (onInterpretationFinished_)
      onInterpretationFinished_(storage);
  }

private:
  void resetSummarizerFactories() {
    loopSummarizerFactory_ = [this](DagIpr &dagInterpreter) {
      return std::unique_ptr<LoopSummarizer>(
          new FixpointLoopSummarizer<Transition, StateT>(
              stats_, domain_, fluid_, dagInterpreter, nullptr,
              loopFixpointOptions_));
    };
    callSummarizerFactory_ = [this](DagIpr &dagInterpreter) {
      return std::unique_ptr<CallSummarizer>(
          new InterpretCallSummarizer<StateT>(stats_, M_, procResCache_,
                                              dagInterpreter, domain_,
                                              callSummarizerOptions_));
    };
  }

  std::function<void()> onStartingInterpretation_;
  std::function<void(const llvm::Function *, const StateT &)> onEnterProcedure_;
  std::function<void(const MapBasedStorage<const llvm::BasicBlock *, StateT> &)>
      onInterpretationFinished_;
  /// Worklist registrar: adds (callee, state) to the procedure worklist.
  class IcfgEnterCallRegistrar final : public IEnterCallRegistrar<StateT> {
  public:
    static constexpr unsigned kMaxQueuedProcVisits =
        std::numeric_limits<unsigned>::max();

    IcfgEnterCallRegistrar(
        const llvm::Module *M,
        PriorityWorklist<const llvm::Function *, StateT> *wl,
        const Domain *domain,
        const std::unordered_map<const llvm::Function *, StateT>
            *committedInput,
        const std::unordered_map<const llvm::Function *, unsigned> *visitCount)
        : M_(M), worklist_(wl), domain_(domain),
          committedInput_(committedInput), visitCount_(visitCount) {}

    void registerEnterCall(const std::string &calleeName,
                           const StateT &calleeInput) override {
      if (!worklist_ || !M_)
        return;
      if (domain_ && domain_->isBottom(calleeInput))
        return;
      const llvm::Function *callee = M_->getFunction(calleeName);
      if (callee && !callee->isDeclaration()) {
        if (committedInput_ && domain_) {
          auto cIt = committedInput_->find(callee);
          if (cIt != committedInput_->end()) {
            if (domain_->leq(calleeInput, cIt->second))
              return;
            if (visitCount_) {
              auto vIt = visitCount_->find(callee);
              if (vIt != visitCount_->end() &&
                  vIt->second >= kMaxQueuedProcVisits)
                return;
            }
          }
        }
        worklist_->add(callee, calleeInput);
      }
    }

  private:
    const llvm::Module *M_ = nullptr;
    PriorityWorklist<const llvm::Function *, StateT> *worklist_ = nullptr;
    const Domain *domain_ = nullptr;
    const std::unordered_map<const llvm::Function *, StateT>
        *committedInput_ = nullptr;
    const std::unordered_map<const llvm::Function *, unsigned> *visitCount_ =
        nullptr;
  };

  const llvm::Module &M_;
  std::vector<LOI> lois_;
  SifaStats &stats_;
  const Domain &domain_;
  const IFluid<StateT> &fluid_;
  StateT initialState_;
  LoopSummarizerFactory loopSummarizerFactory_;
  CallSummarizerFactory callSummarizerFactory_;
  LoopFixpointOptions loopFixpointOptions_;
  CallSummarizerOptions callSummarizerOptions_;
  CallGraph cg_;
  ProcedureResourceCache procResCache_;
};

} // namespace sifa
} // namespace lotus

#include "Verification/Sifa/Cfg/Transition.h"
extern template class lotus::sifa::IcfgInterpreter<bool>;

