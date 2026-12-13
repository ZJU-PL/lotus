#pragma once

#include "Dataflow/VASCO/Core/InterProceduralAnalysis.h"
#include "Utils/Parallel/ThreadPool.h"

#include <algorithm>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace vasco {

template <typename M, typename N, typename A>
class BackwardInterProceduralAnalysis
    : public InterProceduralAnalysis<M, N, A> {
public:
  using Base = InterProceduralAnalysis<M, N, A>;
  using typename Base::CallSiteType;
  using typename Base::ContextPtr;

  BackwardInterProceduralAnalysis() : Base(true) {}

  void doAnalysis() override {
    for (const auto &Method : this->programRepresentation().getEntryPoints()) {
      initContext(Method, this->boundaryValue(Method));
    }

    if (this->SchedulingOptions.EnableParallelContextScheduling &&
        !this->FreeResultsOnTheFly && ThreadPool::get()->hasWorkers()) {
      runParallelAnalysis();
    } else {
      runSequentialAnalysis();
    }

    this->sanityCheckAnalysedContexts();
  }

protected:
  void runSequentialAnalysis() {
    this->ParallelExecutionActive = false;
    std::size_t LocalSteps = 0;

    while (!this->WorkList.empty()) {
      ContextPtr CurrentContext = *this->WorkList.rbegin();
      while (true) {
        bool MayChangeTopContext = false;
        const auto PublishedVersion =
            processContextStep(CurrentContext, false, LocalSteps,
                               MayChangeTopContext);
        if (PublishedVersion.has_value()) {
          this->wakeStaleCallers(CurrentContext, *PublishedVersion);
          MayChangeTopContext = true;
        }
        if (MayChangeTopContext || CurrentContext->getWorkList().empty()) {
          break;
        }
      }
    }

    if (LocalSteps != 0) {
      this->recordContextStep(LocalSteps);
    }
    this->syncAtomicStatsToSnapshot();
  }

  void runParallelAnalysis() {
    struct ParallelScopeGuard {
      bool &Flag;
      explicit ParallelScopeGuard(bool &Flag) : Flag(Flag) { Flag = true; }
      ~ParallelScopeGuard() { Flag = false; }
    } Guard(this->ParallelExecutionActive);

    ThreadPool *Pool = ThreadPool::get();
    ThreadPool::TaskGroup Group = Pool->makeTaskGroup();
    std::set<ContextPtr, ContextPtrComparator<M, N, A>> RunningContexts;
    const unsigned Workers = std::max<unsigned>(1, Pool->workerCount());

    for (unsigned I = 0; I < Workers; ++I) {
      Group.async([this, &RunningContexts] {
        this->recordParallelWorkerTask();
        while (true) {
          auto CurrentContext =
              this->waitAndTakeRunnableContext(RunningContexts);
          if (!CurrentContext) {
            break;
          }

          BatchResult Result;
          {
            std::lock_guard<std::recursive_mutex> Lock(CurrentContext->mutex());
            Result = processContextBatch(CurrentContext);
          }
          // Caller replay may lock other contexts, so it must happen after the
          // publishing context lock has been released.
          if (Result.LatestPublishedVersion.has_value()) {
            this->wakeStaleCallers(CurrentContext,
                                   *Result.LatestPublishedVersion);
          }
          this->finishRunnableContext(CurrentContext, Result.HasMoreLocalWork,
                                      RunningContexts);
        }
      });
    }

    Group.wait();
    this->syncAtomicStatsToSnapshot();
  }

  struct BatchResult {
    bool HasMoreLocalWork = false;
    std::optional<std::size_t> LatestPublishedVersion;
  };

  BatchResult processContextBatch(const ContextPtr &CurrentContext) {
    const std::size_t Budget = this->SchedulingOptions.ContextStepBudget == 0
                                   ? 1
                                   : this->SchedulingOptions.ContextStepBudget;
    std::size_t Steps = 0;
    std::size_t ExecutedNodes = 0;
    BatchResult Result;
    do {
      bool Unused = false;
      const auto PublishedVersion =
          processContextStep(CurrentContext, true, ExecutedNodes, Unused);
      if (PublishedVersion.has_value()) {
        Result.LatestPublishedVersion = PublishedVersion;
      }
      ++Steps;
    } while (Steps < Budget && !CurrentContext->getWorkList().empty());

    if (ExecutedNodes != 0) {
      this->recordContextStep(ExecutedNodes);
    }
    this->recordContextBatch();
    Result.HasMoreLocalWork = !CurrentContext->getWorkList().empty();
    return Result;
  }

  std::optional<std::size_t> processContextStep(const ContextPtr &CurrentContext) {
    std::size_t ExecutedNodes = 0;
    bool Unused = false;
    auto Published = processContextStep(
        CurrentContext, this->ParallelExecutionActive, ExecutedNodes, Unused);
    if (ExecutedNodes != 0) {
      this->recordContextStep(ExecutedNodes);
    }
    return Published;
  }

  std::optional<std::size_t>
  processContextStep(const ContextPtr &CurrentContext, bool ParallelMode,
                     std::size_t &ExecutedNodes, bool &MayChangeTopContext) {
    auto &LocalWorkList = CurrentContext->getWorkList();
    if (LocalWorkList.empty()) {
      this->removeContextFromWorklist(CurrentContext);
      MayChangeTopContext = true;
      if (CurrentContext->hasPublishedSummary()) {
        CurrentContext->markAnalysed();
        return std::nullopt;
      }
      const std::size_t PublishedVersion =
          ParallelMode
              ? CurrentContext->publishSummary(CurrentContext->getEntryValue())
              : CurrentContext->publishSummarySequential(
                    CurrentContext->getEntryValue());
      this->recordSummaryPublication();
      return PublishedVersion;
    }

    ++ExecutedNodes;

    const auto &Layout = CurrentContext->getGraphLayout();
    if (!Layout || LocalWorkList.hasExtraNodes()) {
      return processContextStepSlow(CurrentContext, ParallelMode,
                                    MayChangeTopContext);
    }

    const std::size_t PoppedId = LocalWorkList.popMinIndexed();
    if (PoppedId < Layout->size()) {
      const N &Node = Layout->nodeOf(PoppedId);
      const bool IsCall = this->programRepresentation().isCall(Node);
      const bool WasEvaluated = CurrentContext->isNodeEvaluated(PoppedId);

      const auto Successors = Layout->succsOf(PoppedId);
      if (Successors.size() == 1) {
        const A &SuccIn = CurrentContext->getValueBeforeById(Successors[0]);
        if (WasEvaluated && !IsCall &&
            SuccIn == CurrentContext->getValueAfterById(PoppedId)) {
          return std::nullopt;
        }
        CurrentContext->setValueAfterById(PoppedId, SuccIn);
      } else if (Successors.size() > 1) {
        A Out = CurrentContext->getValueBeforeById(Successors[0]);
        for (std::size_t I = 1; I < Successors.size(); ++I) {
          Out =
              this->meet(Out, CurrentContext->getValueBeforeById(Successors[I]));
        }
        if (WasEvaluated && !IsCall &&
            Out == CurrentContext->getValueAfterById(PoppedId)) {
          return std::nullopt;
        }
        CurrentContext->setValueAfterById(PoppedId, std::move(Out));
      }

      const A &PrevIn = CurrentContext->getValueBeforeById(PoppedId);
      const A &Out = CurrentContext->getValueAfterById(PoppedId);
      CurrentContext->markNodeEvaluated(PoppedId);

      A In = evaluateNode(CurrentContext, Node, Out, IsCall, ParallelMode,
                          MayChangeTopContext);

      bool InChanged = false;
      if (!(In == PrevIn)) {
        In = this->meet(In, PrevIn);
        if (!(In == PrevIn)) {
          CurrentContext->setValueBeforeById(PoppedId, std::move(In));
          InChanged = true;
        }
      }

      if (InChanged) {
        for (const std::size_t PredId : Layout->predsOf(PoppedId)) {
          LocalWorkList.insertId(PredId);
        }
      }

      if (Layout->isHead(PoppedId) &&
          (InChanged || !CurrentContext->hasPublishedSummary())) {
        LocalWorkList.insertSentinel();
      }
      return std::nullopt;
    }

    // Synthetic finalization work item (sentinel).
    MayChangeTopContext = true;
    const auto &Heads = Layout->heads();
    const bool HadSummary = CurrentContext->hasPublishedSummary();
    const A &PreviousEntryValue = CurrentContext->getEntryValue();

    if (Heads.size() == 1) {
      const A &EntryValue = CurrentContext->getValueBeforeById(Heads[0]);
      const bool SummaryChanged = !(EntryValue == PreviousEntryValue);
      if (SummaryChanged) {
        CurrentContext->setEntryValue(EntryValue);
      }
      if (!HadSummary || SummaryChanged) {
        const std::size_t PublishedVersion =
            ParallelMode
                ? CurrentContext->publishSummary(
                      CurrentContext->getEntryValue())
                : CurrentContext->publishSummarySequential(
                      CurrentContext->getEntryValue());
        this->recordSummaryPublication();
        this->freeReachableContextsIfDead(CurrentContext);
        return PublishedVersion;
      }
      CurrentContext->markAnalysed();
      this->recordSuppressedUnchangedWakeup();
      this->freeReachableContextsIfDead(CurrentContext);
      return std::nullopt;
    }

    A EntryValue = Heads.empty() ? this->topValue()
                                 : CurrentContext->getValueBeforeById(Heads[0]);
    for (std::size_t I = 1; I < Heads.size(); ++I) {
      EntryValue =
          this->meet(EntryValue, CurrentContext->getValueBeforeById(Heads[I]));
    }

    const bool SummaryChanged = !(EntryValue == PreviousEntryValue);
    if (SummaryChanged) {
      CurrentContext->setEntryValue(std::move(EntryValue));
    }
    if (!HadSummary || SummaryChanged) {
      const std::size_t PublishedVersion =
          ParallelMode
              ? CurrentContext->publishSummary(CurrentContext->getEntryValue())
              : CurrentContext->publishSummarySequential(
                    CurrentContext->getEntryValue());
      this->recordSummaryPublication();
      this->freeReachableContextsIfDead(CurrentContext);
      return PublishedVersion;
    }

    CurrentContext->markAnalysed();
    this->recordSuppressedUnchangedWakeup();
    this->freeReachableContextsIfDead(CurrentContext);
    return std::nullopt;
  }

  A evaluateNode(const ContextPtr &CurrentContext, const N &Node, const A &Out,
                 bool IsCall, bool ParallelMode, bool &MayChangeTopContext) {
    if (!IsCall) {
      return normalFlowFunction(CurrentContext, Node, Out);
    }
    if (!shouldAnalyzeCall(CurrentContext, Node, Out)) {
      return this->topValue();
    }

    MayChangeTopContext = true;
    const auto MaybeTargets = this->programRepresentation().resolveTargets(
        CurrentContext->getMethod(), Node);
    if (!MaybeTargets.has_value()) {
      this->addTransition(CallSiteType(CurrentContext, Node), nullptr);
      return unknownCallFlowFunction(CurrentContext, Node, Out);
    }
    if (MaybeTargets->empty()) {
      return callLocalFlowFunction(CurrentContext, Node, Out);
    }

    CallSiteType CallSite(CurrentContext, Node);
    bool Hit = false;
    A In{};
    for (const auto &TargetMethod : *MaybeTargets) {
      const A ExitValue =
          callExitFlowFunction(CurrentContext, TargetMethod, Node, Out);

      auto TargetContext = getOrInitTargetContext(TargetMethod, ExitValue);
      this->addTransition(CallSite, TargetContext);

      const auto Summary =
          ParallelMode ? TargetContext->getSummarySnapshot()
                       : TargetContext->getSummarySnapshotSequential();
      if (Summary) {
        this->observeSummaryVersion(CallSite, TargetContext, Summary->Version);
        A CallValue = callEntryFlowFunction(CurrentContext, TargetMethod, Node,
                                            Summary->Value);
        if (!Hit) {
          In = std::move(CallValue);
          Hit = true;
        } else {
          In = this->meet(In, CallValue);
        }
      }
    }

    if (Hit) {
      return combineCallFlow(CurrentContext, Node, In,
                             callLocalFlowFunction(CurrentContext, Node, Out));
    }
    return this->topValue();
  }

  std::optional<std::size_t>
  processContextStepSlow(const ContextPtr &CurrentContext, bool ParallelMode,
                         bool &MayChangeTopContext) {
    auto &LocalWorkList = CurrentContext->getWorkList();
    auto ItemIt = LocalWorkList.begin();
    const auto Item = *ItemIt;
    LocalWorkList.erase(ItemIt);

    if (Item.has_value()) {
      const auto &Node = *Item;
      const auto Graph = CurrentContext->getControlFlowGraph();
      const auto Successors = Graph->succsOf(Node);
      if (Successors.size() == 1) {
        CurrentContext->setValueAfter(
            Node, CurrentContext->getValueBefore(Successors[0]));
      } else if (Successors.size() > 1) {
        A Out = CurrentContext->getValueBefore(Successors[0]);
        for (std::size_t I = 1; I < Successors.size(); ++I) {
          Out = this->meet(Out, CurrentContext->getValueBefore(Successors[I]));
        }
        CurrentContext->setValueAfter(Node, Out);
      }

      const A &PrevIn = CurrentContext->getValueBefore(Node);
      const A &Out = CurrentContext->getValueAfter(Node);
      const bool IsCall = this->programRepresentation().isCall(Node);
      A In = evaluateNode(CurrentContext, Node, Out, IsCall, ParallelMode,
                          MayChangeTopContext);

      bool InChanged = false;
      if (!(In == PrevIn)) {
        In = this->meet(In, PrevIn);
        if (!(In == PrevIn)) {
          CurrentContext->setValueBefore(Node, In);
          InChanged = true;
        }
      }

      if (InChanged) {
        for (const auto &Predecessor : Graph->predsOf(Node)) {
          LocalWorkList.insert(Predecessor);
        }
      }
      for (const auto &Head : Graph->heads()) {
        if (Head == Node) {
          LocalWorkList.insert(std::nullopt);
          break;
        }
      }
      return std::nullopt;
    }

    MayChangeTopContext = true;
    const auto Graph = CurrentContext->getControlFlowGraph();
    const auto Heads = Graph->heads();
    A EntryValue = Heads.empty() ? this->topValue()
                                 : CurrentContext->getValueBefore(Heads[0]);
    for (std::size_t I = 1; I < Heads.size(); ++I) {
      EntryValue =
          this->meet(EntryValue, CurrentContext->getValueBefore(Heads[I]));
    }

    const bool HadSummary = CurrentContext->hasPublishedSummary();
    const bool SummaryChanged = !(EntryValue == CurrentContext->getEntryValue());
    if (SummaryChanged) {
      CurrentContext->setEntryValue(std::move(EntryValue));
    }
    if (!HadSummary || SummaryChanged) {
      const std::size_t PublishedVersion =
          ParallelMode
              ? CurrentContext->publishSummary(CurrentContext->getEntryValue())
              : CurrentContext->publishSummarySequential(
                    CurrentContext->getEntryValue());
      this->recordSummaryPublication();
      this->freeReachableContextsIfDead(CurrentContext);
      return PublishedVersion;
    }

    CurrentContext->markAnalysed();
    this->recordSuppressedUnchangedWakeup();
    this->freeReachableContextsIfDead(CurrentContext);
    return std::nullopt;
  }

  ContextPtr getOrInitTargetContext(const M &Method, const A &ExitValue) {
    auto ResolveUnlocked = [&]() -> ContextPtr {
      auto TargetContext = this->getContextUnlocked(Method, ExitValue);
      if (TargetContext) {
        this->recordContextReuse();
        return TargetContext;
      }
      return initContextUnlocked(Method, ExitValue);
    };

    if (this->ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(this->StateMutex);
      return ResolveUnlocked();
    }
    return ResolveUnlocked();
  }

  ContextPtr initContextUnlocked(const M &Method, const A &ExitValue) {
    auto Layout = this->getOrBuildGraphLayoutUnlocked(Method);
    auto NewContext = std::make_shared<vasco::Context<M, N, A>>(Method, Layout);

    const A Top = this->topValue();
    NewContext->initializeValues(Top);
    NewContext->getWorkList().insertAllNodes();

    NewContext->setExitValue(this->copy(ExitValue));
    if (Layout) {
      for (const std::size_t TailId : Layout->tails()) {
        NewContext->setValueAfterById(TailId, this->copy(ExitValue));
      }
    }
    NewContext->setEntryValue(Top);

    this->registerContextUnlocked(NewContext);
    this->enqueueContextUnlocked(NewContext);
    return NewContext;
  }

  ContextPtr initContext(const M &Method, const A &ExitValue) {
    if (this->ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(this->StateMutex);
      return initContextUnlocked(Method, ExitValue);
    }
    return initContextUnlocked(Method, ExitValue);
  }

  virtual A normalFlowFunction(ContextPtr Context, const N &Node,
                               const A &OutValue) = 0;
  virtual A callEntryFlowFunction(ContextPtr Context, const M &TargetMethod,
                                  const N &Node, const A &EntryValue) = 0;
  virtual A callExitFlowFunction(ContextPtr Context, const M &TargetMethod,
                                 const N &Node, const A &OutValue) = 0;
  virtual A callLocalFlowFunction(ContextPtr Context, const N &Node,
                                  const A &OutValue) = 0;
  virtual A unknownCallFlowFunction(ContextPtr Context, const N &Node,
                                    const A &OutValue) {
    return callLocalFlowFunction(Context, Node, OutValue);
  }
  virtual A combineCallFlow(ContextPtr, const N &, const A &CallFlow,
                            const A &LocalFlow) {
    return this->meet(CallFlow, LocalFlow);
  }
  virtual bool shouldAnalyzeCall(ContextPtr, const N &, const A &) const {
    return true;
  }
};

} // namespace vasco
