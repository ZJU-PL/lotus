//===-- Verification/Plasma/Engine/IcfgInterpreter.h ------------------===//
//
// ICFG interpreter.
//
// Interprets from entry procedures, fills storage for LOIs, and uses
// IEnterCallRegistrar + ICallSummarizer for call/return handling.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Module.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/IcfgWorklist.h"
#include "Verification/Plasma/Engine/LoiStorage.h"
#include "Verification/Plasma/Engine/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/InterpretCallSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/LoopThresholds.h"
#include "Verification/Plasma/Graphs/CallGraph.h"
#include "Verification/Plasma/Graphs/ProcedureResourceCache.h"
#include "Verification/Plasma/Support/Transition.h"

#include <functional>
#include <memory>
#include <stdexcept>
#include <vector>

namespace symabs_ai {
class HeapRegionOracle;
} // namespace symabs_ai

namespace lotus {
namespace plasma {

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

  /// Returns LOIs for all blocks that call error-like functions (e.g. __VERIFIER_error, abort). Use as LOI
  /// set for interpret() when targeting error locations.
  static std::vector<LOI> allErrorLocations(const llvm::Module &M) {
    return CallGraph::gatherErrorLocations(M);
  }

  IcfgInterpreter(const llvm::Module &M, const llvm::Function *entry,
                  const std::vector<LOI> &locationsOfInterest, PlasmaStats &stats,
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
                  const std::vector<LOI> &locationsOfInterest, PlasmaStats &stats,
                  const Domain &domain, const IFluid<StateT> &fluid,
                  const StateT &initialState,
                  const symabs_ai::HeapRegionOracle *oracle = nullptr)
      : M_(M), lois_(locationsOfInterest), stats_(stats), domain_(domain),
        fluid_(fluid), initialState_(initialState),
        cg_(M, initialProcedures, locationsOfInterest, oracle),
        procResCache_(stats_, cg_, M) {
    resetSummarizerFactories();
  }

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
  void setProgramEntry(const llvm::Function *entry) { programEntry_ = entry; }
  void setLoopFixpointOptions(LoopFixpointOptions opts) {
    loopFixpointOptions_ = std::move(opts);
    resetSummarizerFactories();
  }
  void setCallSummarizerOptions(CallSummarizerOptions opts) {
    callSummarizerOptions_ = std::move(opts);
    resetSummarizerFactories();
  }
  const CallGraph &callGraph() const { return cg_; }
  const ProcedureResourceCache &procedureResourceCache() const {
    return procResCache_;
  }
  ProcedureResourceCache &procedureResourceCache() { return procResCache_; }

  void interpret(MapBasedStorage<const llvm::BasicBlock *, StateT> &storage) {
    interpret(storage,
              [](const ProcedureResourceCache &, DagIpr &, CallSummarizer *,
                 const MapBasedStorage<const llvm::BasicBlock *, StateT> &) {});
  }

  /// Overload invoking \p onFinishedWithSummarizer after interprocedural
  /// interpretation finishes while ProcedureResourceCache, DagIpr, and the
  /// warm CallSummarizer remain alive (used by  post-interpretation
  /// block-step checking across interprocedural calls).
  template <typename PostFn>
  void interpret(MapBasedStorage<const llvm::BasicBlock *, StateT> &storage,
                 PostFn &&onFinishedWithSummarizer) {
    stats_.start(PlasmaStats::Key::OVERALL_TIME);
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

    detail::IcfgWorklist<StateT> worklist(M_, cg_, domain_, initialState_,
                                          programEntry_);
    dagInterpreter.setEnterCallRegistrar(&worklist);
    while (const StateT *input = worklist.advance()) {
      const llvm::Function *F = worklist.procedure();
      stats_.increment(PlasmaStats::Key::ICFG_INTERPRETER_ENTERED_PROCEDURES);
      if (onEnterProcedure_)
        onEnterProcedure_(F, *input);

      const ProcedureResources &res = procResCache_.resourcesOf(*F);
      MapBasedStorage<const llvm::BasicBlock *, StateT> procStorage;
      dagInterpreter.interpretWithCalls(
          res.getRegexDag(), res.getDagOverlayPathToLoisAndEnterCalls(), *input,
          procStorage, worklist);
      worklist.accumulate(procStorage);
    }
    worklist.finish(storage, lois_);

    stats_.stop(PlasmaStats::Key::OVERALL_TIME);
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
  const llvm::Module &M_;
  std::vector<LOI> lois_;
  PlasmaStats &stats_;
  const Domain &domain_;
  const IFluid<StateT> &fluid_;
  StateT initialState_;
  const llvm::Function *programEntry_ = nullptr;
  LoopSummarizerFactory loopSummarizerFactory_;
  CallSummarizerFactory callSummarizerFactory_;
  LoopFixpointOptions loopFixpointOptions_;
  CallSummarizerOptions callSummarizerOptions_;
  CallGraph cg_;
  ProcedureResourceCache procResCache_;
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/Support/Transition.h"
extern template class lotus::plasma::IcfgInterpreter<bool>;

