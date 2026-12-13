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
class ForwardInterProceduralAnalysis : public InterProceduralAnalysis<M, N, A> {
public:
  using Base = InterProceduralAnalysis<M, N, A>;
  using typename Base::CallSiteType;
  using typename Base::ContextPtr;

  ForwardInterProceduralAnalysis() : Base(false) {}

  void doAnalysis() override {
    for (const auto &Method : this->programRepresentation().getEntryPoints()) {
      if (this->programRepresentation().isPhantomMethod(Method)) {
        initContextForPhantomMethod(Method, this->boundaryValue(Method));
      } else {
        initContext(Method, this->boundaryValue(Method));
      }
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
              ? CurrentContext->publishSummary(CurrentContext->getExitValue())
              : CurrentContext->publishSummarySequential(
                    CurrentContext->getExitValue());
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

      const auto Predecessors = Layout->predsOf(PoppedId);
      if (Predecessors.size() == 1) {
        const A &PredOut = CurrentContext->getValueAfterById(Predecessors[0]);
        if (WasEvaluated && !IsCall &&
            PredOut == CurrentContext->getValueBeforeById(PoppedId)) {
          return std::nullopt;
        }
        CurrentContext->setValueBeforeById(PoppedId, PredOut);
      } else if (Predecessors.size() > 1) {
        A In = CurrentContext->getValueAfterById(Predecessors[0]);
        for (std::size_t I = 1; I < Predecessors.size(); ++I) {
          In = this->meet(In, CurrentContext->getValueAfterById(Predecessors[I]));
        }
        if (WasEvaluated && !IsCall &&
            In == CurrentContext->getValueBeforeById(PoppedId)) {
          return std::nullopt;
        }
        CurrentContext->setValueBeforeById(PoppedId, std::move(In));
      }

      const A &PrevOut = CurrentContext->getValueAfterById(PoppedId);
      const A &In = CurrentContext->getValueBeforeById(PoppedId);
      CurrentContext->markNodeEvaluated(PoppedId);

      A Out = evaluateNode(CurrentContext, Node, In, IsCall, ParallelMode,
                           MayChangeTopContext);

      bool OutChanged = false;
      if (!(Out == PrevOut)) {
        Out = this->meet(Out, PrevOut);
        if (!(Out == PrevOut)) {
          CurrentContext->setValueAfterById(PoppedId, std::move(Out));
          OutChanged = true;
        }
      }

      if (OutChanged) {
        for (const std::size_t SuccId : Layout->succsOf(PoppedId)) {
          LocalWorkList.insertId(SuccId);
        }
      }

      if (Layout->isTail(PoppedId) &&
          (OutChanged || !CurrentContext->hasPublishedSummary())) {
        LocalWorkList.insertSentinel();
      }
      return std::nullopt;
    }

    // Synthetic finalization work item (sentinel).
    MayChangeTopContext = true;
    const auto &Tails = Layout->tails();
    const bool HadSummary = CurrentContext->hasPublishedSummary();
    const A &PreviousExitValue = CurrentContext->getExitValue();

    if (Tails.size() == 1) {
      const A &ExitValue = CurrentContext->getValueAfterById(Tails[0]);
      const bool SummaryChanged = !(ExitValue == PreviousExitValue);
      if (SummaryChanged) {
        CurrentContext->setExitValue(ExitValue);
      }
      if (!HadSummary || SummaryChanged) {
        const std::size_t PublishedVersion =
            ParallelMode
                ? CurrentContext->publishSummary(CurrentContext->getExitValue())
                : CurrentContext->publishSummarySequential(
                      CurrentContext->getExitValue());
        this->recordSummaryPublication();
        this->freeReachableContextsIfDead(CurrentContext);
        return PublishedVersion;
      }
      CurrentContext->markAnalysed();
      this->recordSuppressedUnchangedWakeup();
      this->freeReachableContextsIfDead(CurrentContext);
      return std::nullopt;
    }

    A ExitValue = Tails.empty() ? this->topValue()
                                : CurrentContext->getValueAfterById(Tails[0]);
    for (std::size_t I = 1; I < Tails.size(); ++I) {
      ExitValue =
          this->meet(ExitValue, CurrentContext->getValueAfterById(Tails[I]));
    }

    const bool SummaryChanged = !(ExitValue == PreviousExitValue);
    if (SummaryChanged) {
      CurrentContext->setExitValue(std::move(ExitValue));
    }
    if (!HadSummary || SummaryChanged) {
      const std::size_t PublishedVersion =
          ParallelMode
              ? CurrentContext->publishSummary(CurrentContext->getExitValue())
              : CurrentContext->publishSummarySequential(
                    CurrentContext->getExitValue());
      this->recordSummaryPublication();
      this->freeReachableContextsIfDead(CurrentContext);
      return PublishedVersion;
    }

    CurrentContext->markAnalysed();
    this->recordSuppressedUnchangedWakeup();
    this->freeReachableContextsIfDead(CurrentContext);
    return std::nullopt;
  }

  A evaluateNode(const ContextPtr &CurrentContext, const N &Node, const A &In,
                 bool IsCall, bool ParallelMode, bool &MayChangeTopContext) {
    if (!IsCall) {
      return normalFlowFunction(CurrentContext, Node, In);
    }

    MayChangeTopContext = true;
    const auto MaybeTargets = resolveCallTargets(CurrentContext, Node, In);
    if (!MaybeTargets.has_value()) {
      this->addTransition(CallSiteType(CurrentContext, Node), nullptr);
      return unknownCallFlowFunction(CurrentContext, Node, In);
    }
    if (MaybeTargets->empty()) {
      return callLocalFlowFunction(CurrentContext, Node, In);
    }

    CallSiteType CallSite(CurrentContext, Node);
    bool Hit = false;
    A Out{};
    for (const auto &TargetMethod : *MaybeTargets) {
      const A EntryValue =
          callEntryFlowFunction(CurrentContext, TargetMethod, Node, In);

      auto TargetContext = getOrInitTargetContext(TargetMethod, EntryValue);
      this->addTransition(CallSite, TargetContext);

      const auto Summary =
          ParallelMode ? TargetContext->getSummarySnapshot()
                       : TargetContext->getSummarySnapshotSequential();
      if (Summary) {
        this->observeSummaryVersion(CallSite, TargetContext, Summary->Version);
        A ReturnedValue = callExitFlowFunction(CurrentContext, TargetMethod,
                                               Node, Summary->Value);
        if (!Hit) {
          Out = std::move(ReturnedValue);
          Hit = true;
        } else {
          Out = this->meet(Out, ReturnedValue);
        }
      }
    }

    if (Hit) {
      return this->meet(Out, callLocalFlowFunction(CurrentContext, Node, In));
    }
    return unresolvedCallFlowFunction(CurrentContext, Node, In);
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
      const auto Predecessors = Graph->predsOf(Node);
      if (Predecessors.size() == 1) {
        CurrentContext->setValueBefore(
            Node, CurrentContext->getValueAfter(Predecessors[0]));
      } else if (Predecessors.size() > 1) {
        A In = CurrentContext->getValueAfter(Predecessors[0]);
        for (std::size_t I = 1; I < Predecessors.size(); ++I) {
          In = this->meet(In, CurrentContext->getValueAfter(Predecessors[I]));
        }
        CurrentContext->setValueBefore(Node, In);
      }

      const A &PrevOut = CurrentContext->getValueAfter(Node);
      const A &In = CurrentContext->getValueBefore(Node);
      const bool IsCall = this->programRepresentation().isCall(Node);
      A Out = evaluateNode(CurrentContext, Node, In, IsCall, ParallelMode,
                           MayChangeTopContext);

      bool OutChanged = false;
      if (!(Out == PrevOut)) {
        Out = this->meet(Out, PrevOut);
        if (!(Out == PrevOut)) {
          CurrentContext->setValueAfter(Node, Out);
          OutChanged = true;
        }
      }

      if (OutChanged) {
        for (const auto &Successor : Graph->succsOf(Node)) {
          LocalWorkList.insert(Successor);
        }
      }
      for (const auto &Tail : Graph->tails()) {
        if (Tail == Node) {
          LocalWorkList.insert(std::nullopt);
          break;
        }
      }
      return std::nullopt;
    }

    MayChangeTopContext = true;
    const auto Graph = CurrentContext->getControlFlowGraph();
    const auto Tails = Graph->tails();
    A ExitValue = Tails.empty() ? this->topValue()
                                : CurrentContext->getValueAfter(Tails[0]);
    for (std::size_t I = 1; I < Tails.size(); ++I) {
      ExitValue = this->meet(ExitValue, CurrentContext->getValueAfter(Tails[I]));
    }

    const bool HadSummary = CurrentContext->hasPublishedSummary();
    const bool SummaryChanged = !(ExitValue == CurrentContext->getExitValue());
    if (SummaryChanged) {
      CurrentContext->setExitValue(std::move(ExitValue));
    }
    if (!HadSummary || SummaryChanged) {
      const std::size_t PublishedVersion =
          ParallelMode
              ? CurrentContext->publishSummary(CurrentContext->getExitValue())
              : CurrentContext->publishSummarySequential(
                    CurrentContext->getExitValue());
      this->recordSummaryPublication();
      this->freeReachableContextsIfDead(CurrentContext);
      return PublishedVersion;
    }

    CurrentContext->markAnalysed();
    this->recordSuppressedUnchangedWakeup();
    this->freeReachableContextsIfDead(CurrentContext);
    return std::nullopt;
  }

  ContextPtr getOrInitTargetContext(const M &Method, const A &EntryValue) {
    auto ResolveUnlocked = [&]() -> ContextPtr {
      auto TargetContext = this->getContextUnlocked(Method, EntryValue);
      if (TargetContext) {
        this->recordContextReuse();
        return TargetContext;
      }
      if (this->programRepresentation().isPhantomMethod(Method)) {
        return initContextForPhantomMethodUnlocked(Method, EntryValue);
      }
      return initContextUnlocked(Method, EntryValue);
    };

    if (this->ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(this->StateMutex);
      return ResolveUnlocked();
    }
    return ResolveUnlocked();
  }

  ContextPtr initContextForPhantomMethodUnlocked(const M &Method,
                                                 const A &EntryValue) {
    auto NewContext = std::make_shared<vasco::Context<M, N, A>>(Method);
    NewContext->setEntryValue(this->copy(EntryValue));
    NewContext->setExitValue(this->copy(EntryValue));
    if (this->ParallelExecutionActive) {
      NewContext->publishSummary(NewContext->getExitValue());
    } else {
      NewContext->publishSummarySequential(NewContext->getExitValue());
    }
    this->registerContextUnlocked(NewContext);
    return NewContext;
  }

  ContextPtr initContextForPhantomMethod(const M &Method, const A &EntryValue) {
    if (this->ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(this->StateMutex);
      return initContextForPhantomMethodUnlocked(Method, EntryValue);
    }
    return initContextForPhantomMethodUnlocked(Method, EntryValue);
  }

  ContextPtr initContextUnlocked(const M &Method, const A &EntryValue) {
    auto Layout = this->getOrBuildGraphLayoutUnlocked(Method);
    auto NewContext = std::make_shared<vasco::Context<M, N, A>>(Method, Layout);

    const A Top = this->topValue();
    NewContext->initializeValues(Top);
    NewContext->getWorkList().insertAllNodes();

    NewContext->setEntryValue(this->copy(EntryValue));
    if (Layout) {
      for (const std::size_t HeadId : Layout->heads()) {
        NewContext->setValueBeforeById(HeadId, this->copy(EntryValue));
      }
    }
    NewContext->setExitValue(Top);

    this->registerContextUnlocked(NewContext);
    this->enqueueContextUnlocked(NewContext);
    return NewContext;
  }

  ContextPtr initContext(const M &Method, const A &EntryValue) {
    if (this->ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(this->StateMutex);
      return initContextUnlocked(Method, EntryValue);
    }
    return initContextUnlocked(Method, EntryValue);
  }

  virtual A normalFlowFunction(ContextPtr Context, const N &Node,
                               const A &InValue) = 0;
  virtual A callEntryFlowFunction(ContextPtr Context, const M &TargetMethod,
                                  const N &Node, const A &InValue) = 0;
  virtual A callExitFlowFunction(ContextPtr Context, const M &TargetMethod,
                                 const N &Node, const A &ExitValue) = 0;
  virtual A callLocalFlowFunction(ContextPtr Context, const N &Node,
                                  const A &InValue) = 0;
  virtual A unknownCallFlowFunction(ContextPtr Context, const N &Node,
                                    const A &InValue) {
    return callLocalFlowFunction(Context, Node, InValue);
  }
  virtual A unresolvedCallFlowFunction(ContextPtr Context, const N &Node,
                                       const A &InValue) {
    return callLocalFlowFunction(Context, Node, InValue);
  }
  virtual std::optional<std::vector<M>>
  resolveCallTargets(ContextPtr Context, const N &Node, const A &) {
    return this->programRepresentation().resolveTargets(Context->getMethod(),
                                                        Node);
  }
};

} // namespace vasco
