#pragma once

#include "Dataflow/VASCO/Core/ContextTransitionTable.h"
#include "Dataflow/VASCO/Core/DataFlowSolution.h"
#include "Dataflow/VASCO/Core/ProgramRepresentation.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vasco {

namespace detail {

inline std::size_t hashCombine(std::size_t Seed, std::size_t Value) noexcept {
  Seed ^= Value + static_cast<std::size_t>(0x9e3779b97f4a7c15ULL) +
          (Seed << 6) + (Seed >> 2);
  return Seed;
}

template <typename T, typename = void>
struct IsOstreamWritable : std::false_type {};

template <typename T>
struct IsOstreamWritable<T, std::void_t<decltype(std::declval<std::ostream &>()
                                                 << std::declval<const T &>())>>
    : std::true_type {};

template <typename T>
void appendIfStreamable(std::ostream &OS, const T &Value) {
  if constexpr (IsOstreamWritable<T>::value) {
    OS << Value;
  }
}

template <typename T, typename = void>
struct HasHashMethod : std::false_type {};

template <typename T>
struct HasHashMethod<
    T, std::enable_if_t<std::is_convertible_v<
           decltype(std::declval<const T &>().hash()), std::size_t>>>
    : std::true_type {};

template <typename T, typename = void>
struct IsLessComparable : std::false_type {};

template <typename T>
struct IsLessComparable<
    T, std::enable_if_t<std::is_convertible_v<
           decltype(std::declval<const T &>() < std::declval<const T &>()),
           bool>>> : std::true_type {};

} // namespace detail

/// Extensible hash trait for VASCO abstract domain values used to accelerate
/// context interning from O(K) linear scans to O(1) hash lookups.
template <typename T, typename Enable = void> struct ValueHash {
  static constexpr bool Supported = false;
};

template <typename T>
struct ValueHash<T, std::enable_if_t<std::is_arithmetic_v<T> ||
                                     std::is_pointer_v<T>>> {
  static constexpr bool Supported = true;
  static std::size_t apply(const T &Value) noexcept {
    return std::hash<T>{}(Value);
  }
};

template <typename T>
struct ValueHash<T, std::enable_if_t<std::is_enum_v<T>>> {
  static constexpr bool Supported = true;
  static std::size_t apply(const T &Value) noexcept {
    using Underlying = std::underlying_type_t<T>;
    return std::hash<Underlying>{}(static_cast<Underlying>(Value));
  }
};

template <> struct ValueHash<std::string> {
  static constexpr bool Supported = true;
  static std::size_t apply(const std::string &Value) noexcept {
    return std::hash<std::string>{}(Value);
  }
};

template <typename T>
struct ValueHash<T, std::enable_if_t<detail::HasHashMethod<T>::value>> {
  static constexpr bool Supported = true;
  static std::size_t apply(const T &Value) { return Value.hash(); }
};

template <typename T1, typename T2>
struct ValueHash<std::pair<T1, T2>,
                 std::enable_if_t<ValueHash<T1>::Supported &&
                                  ValueHash<T2>::Supported>> {
  static constexpr bool Supported = true;
  static std::size_t apply(const std::pair<T1, T2> &Value) {
    return detail::hashCombine(ValueHash<T1>::apply(Value.first),
                               ValueHash<T2>::apply(Value.second));
  }
};

template <typename T, typename Comp, typename Alloc>
struct ValueHash<std::set<T, Comp, Alloc>,
                 std::enable_if_t<ValueHash<T>::Supported>> {
  static constexpr bool Supported = true;
  static std::size_t apply(const std::set<T, Comp, Alloc> &Values) {
    std::size_t Seed = Values.size();
    for (const auto &Elem : Values) {
      Seed = detail::hashCombine(Seed, ValueHash<T>::apply(Elem));
    }
    return Seed;
  }
};

template <typename K, typename V, typename Comp, typename Alloc>
struct ValueHash<std::map<K, V, Comp, Alloc>,
                 std::enable_if_t<ValueHash<K>::Supported &&
                                  ValueHash<V>::Supported>> {
  static constexpr bool Supported = true;
  static std::size_t apply(const std::map<K, V, Comp, Alloc> &Map) {
    std::size_t Seed = Map.size();
    for (const auto &Entry : Map) {
      Seed = detail::hashCombine(Seed, ValueHash<K>::apply(Entry.first));
      Seed = detail::hashCombine(Seed, ValueHash<V>::apply(Entry.second));
    }
    return Seed;
  }
};

template <typename M, typename N, typename A> struct ContextPtrComparator {
  bool operator()(const std::shared_ptr<Context<M, N, A>> &LHS,
                  const std::shared_ptr<Context<M, N, A>> &RHS) const noexcept {
    return LHS->getId() < RHS->getId();
  }
};

template <typename M, typename N, typename A> class InterProceduralAnalysis {
public:
  using ContextType = Context<M, N, A>;
  using ContextPtr = std::shared_ptr<ContextType>;
  using LayoutPtr = std::shared_ptr<const GraphLayout<N>>;
  using CallSiteType = CallSite<M, N, A>;
  using WorkListType = std::set<ContextPtr, ContextPtrComparator<M, N, A>>;

  struct SchedulerOptions {
    bool EnableParallelContextScheduling = false;
    std::size_t ContextStepBudget = 64;
  };

  struct SchedulerStats {
    std::size_t contexts_created = 0;
    std::size_t contexts_reused = 0;
    std::size_t context_steps = 0;
    std::size_t context_batches = 0;
    std::size_t caller_wakeups = 0;
    std::size_t summary_publications = 0;
    std::size_t suppressed_unchanged_wakeups = 0;
    std::size_t stale_callsite_replays = 0;
    std::size_t current_callsite_replays_skipped = 0;
    std::size_t parallel_worker_tasks = 0;
    std::size_t max_ready_contexts = 0;
  };

  explicit InterProceduralAnalysis(bool Reverse) : Reverse(Reverse) {}
  virtual ~InterProceduralAnalysis() = default;

  virtual A boundaryValue(const M &EntryPoint) = 0;
  virtual A copy(const A &Src) = 0;
  virtual void doAnalysis() = 0;
  virtual A meet(const A &LHS, const A &RHS) = 0;
  virtual const ProgramRepresentation<M, N> &programRepresentation() const = 0;
  virtual A topValue() = 0;

  const std::set<CallSiteType> *getCallers(ContextPtr Target) const {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return ContextTransitions.getCallers(Target);
    }
    return ContextTransitions.getCallers(Target);
  }

  ContextPtr getContext(const M &Method, const A &Value) const {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return getContextUnlocked(Method, Value);
    }
    return getContextUnlocked(Method, Value);
  }

  const std::vector<ContextPtr> &getContexts(const M &Method) const {
    auto Lookup = [&]() -> const std::vector<ContextPtr> & {
      auto It = Contexts.find(Method);
      if (It == Contexts.end()) {
        static const std::vector<ContextPtr> Empty;
        return Empty;
      }
      return It->second;
    };
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return Lookup();
    }
    return Lookup();
  }

  const ContextTransitionTable<M, N, A> &getContextTransitionTable() const {
    return ContextTransitions;
  }

  DataFlowSolution<N, A> getMeetOverValidPathsSolution() const {
    if (FreeResultsOnTheFly) {
      throw std::logic_error(
          "VASCO meet-over-valid-paths solution is unavailable when "
          "FreeResultsOnTheFly is enabled");
    }

    std::map<N, A> InValues;
    std::map<N, A> OutValues;

    for (const auto &MethodEntry : Contexts) {
      const auto &MethodContexts = MethodEntry.second;
      if (MethodContexts.empty()) {
        continue;
      }

      for (const auto &Context : MethodContexts) {
        if (Context->isFreed()) {
          throw std::logic_error("VASCO meet-over-valid-paths solution "
                                 "encountered freed context "
                                 "state");
        }
      }

      const LayoutPtr &FirstLayout = MethodContexts.front()->getGraphLayout();
      bool SharedLayout = static_cast<bool>(FirstLayout);
      if (SharedLayout) {
        for (std::size_t I = 1; I < MethodContexts.size(); ++I) {
          if (MethodContexts[I]->getGraphLayout().get() != FirstLayout.get()) {
            SharedLayout = false;
            break;
          }
        }
      }

      if (SharedLayout) {
        const std::size_t NumNodes = FirstLayout->size();
        for (std::size_t NodeId = 0; NodeId < NumNodes; ++NodeId) {
          A In = MethodContexts.front()->getValueBeforeById(NodeId);
          A Out = MethodContexts.front()->getValueAfterById(NodeId);
          for (std::size_t I = 1; I < MethodContexts.size(); ++I) {
            In = meetConst(In, MethodContexts[I]->getValueBeforeById(NodeId));
            Out = meetConst(Out, MethodContexts[I]->getValueAfterById(NodeId));
          }
          const N &Node = FirstLayout->nodeOf(NodeId);
          InValues.emplace(Node, std::move(In));
          OutValues.emplace(Node, std::move(Out));
        }
        continue;
      }

      const auto Graph =
          programRepresentation().getControlFlowGraph(MethodEntry.first);
      if (!Graph) {
        continue;
      }

      for (const auto &Node : Graph->nodes()) {
        A In = MethodContexts.front()->getValueBefore(Node);
        A Out = MethodContexts.front()->getValueAfter(Node);
        for (std::size_t I = 1; I < MethodContexts.size(); ++I) {
          In = meetConst(In, MethodContexts[I]->getValueBefore(Node));
          Out = meetConst(Out, MethodContexts[I]->getValueAfter(Node));
        }
        InValues.emplace(Node, std::move(In));
        OutValues.emplace(Node, std::move(Out));
      }
    }

    return DataFlowSolution<N, A>(std::move(InValues), std::move(OutValues));
  }

  std::set<M> getMethods() const {
    std::set<M> Methods;
    for (const auto &Entry : Contexts) {
      Methods.insert(Entry.first);
    }
    return Methods;
  }

  const std::map<M, ContextPtr> *
  getTargets(const CallSiteType &CallSite) const {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return ContextTransitions.getTargets(CallSite);
    }
    return ContextTransitions.getTargets(CallSite);
  }

  const SchedulerOptions &getSchedulerOptions() const {
    return SchedulingOptions;
  }

  void setParallelContextScheduling(bool Enable) {
    SchedulingOptions.EnableParallelContextScheduling = Enable;
  }

  void setContextStepBudget(std::size_t Budget) {
    SchedulingOptions.ContextStepBudget = Budget == 0 ? 1 : Budget;
  }

  const SchedulerStats &getSchedulerStats() const {
    syncAtomicStatsToSnapshot();
    return Stats;
  }

  void setFreeResultsOnTheFly(bool Enable) { FreeResultsOnTheFly = Enable; }
  void setVerbose(bool Enable) { Verbose = Enable; }
  bool getFreeResultsOnTheFly() const { return FreeResultsOnTheFly; }
  bool isVerbose() const { return Verbose; }

protected:
  LayoutPtr getOrBuildGraphLayoutUnlocked(const M &Method) {
    auto It = LayoutCache.find(Method);
    if (It != LayoutCache.end()) {
      return It->second;
    }
    auto Graph = programRepresentation().getControlFlowGraph(Method);
    auto Layout =
        Graph ? GraphLayout<N>::build(std::move(Graph), Reverse) : LayoutPtr{};
    LayoutCache.emplace(Method, Layout);
    return Layout;
  }

  LayoutPtr getOrBuildGraphLayout(const M &Method) {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return getOrBuildGraphLayoutUnlocked(Method);
    }
    return getOrBuildGraphLayoutUnlocked(Method);
  }

  ContextPtr registerContextUnlocked(ContextPtr Context) {
    const M &Method = Context->getMethod();
    Contexts[Method].push_back(Context);
    indexContextUnlocked(Method, Context);
    AtomicStats.contexts_created.fetch_add(1, std::memory_order_relaxed);
    return Context;
  }

  ContextPtr registerContext(ContextPtr Context) {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return registerContextUnlocked(std::move(Context));
    }
    return registerContextUnlocked(std::move(Context));
  }

  void enqueueContextUnlocked(ContextPtr Context) {
    WorkList.insert(std::move(Context));
    updateMaxReadyContexts(WorkList.size());
    if (ParallelExecutionActive) {
      WorkCV.notify_one();
    }
  }

  void enqueueContext(ContextPtr Context) {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      enqueueContextUnlocked(std::move(Context));
      return;
    }
    enqueueContextUnlocked(std::move(Context));
  }

  ContextPtr newestContext() const {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      assert(!WorkList.empty() && "newestContext() called with empty worklist");
      return *WorkList.rbegin();
    }
    assert(!WorkList.empty() && "newestContext() called with empty worklist");
    return *WorkList.rbegin();
  }

  bool hasPendingContexts() const {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return !WorkList.empty();
    }
    return !WorkList.empty();
  }

  void removeContextFromWorklist(const ContextPtr &Context) {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      WorkList.erase(Context);
      return;
    }
    WorkList.erase(Context);
  }

  void wakeCallers(const ContextPtr &CurrentContext) {
    if (!ParallelExecutionActive) {
      const auto *Callers = ContextTransitions.getCallers(CurrentContext);
      if (!Callers || Callers->empty()) {
        return;
      }
      for (const auto &CallSite : *Callers) {
        auto CallingContext = CallSite.getCallingContext();
        CallingContext->getWorkList().insert(CallSite.getCallNode());
        enqueueContextUnlocked(std::move(CallingContext));
        recordCallerWakeup();
      }
      return;
    }

    std::vector<CallSiteType> CallersSnapshot;
    {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      const auto *Callers = ContextTransitions.getCallers(CurrentContext);
      if (!Callers || Callers->empty()) {
        return;
      }
      CallersSnapshot.assign(Callers->begin(), Callers->end());
    }

    std::vector<ContextPtr> ToEnqueue;
    ToEnqueue.reserve(CallersSnapshot.size());
    for (const auto &CallSite : CallersSnapshot) {
      auto CallingContext = CallSite.getCallingContext();
      {
        std::lock_guard<std::recursive_mutex> ContextLock(
            CallingContext->mutex());
        CallingContext->getWorkList().insert(CallSite.getCallNode());
      }
      ToEnqueue.push_back(std::move(CallingContext));
      recordCallerWakeup();
    }

    if (!ToEnqueue.empty()) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      for (auto &Ctx : ToEnqueue) {
        WorkList.insert(std::move(Ctx));
      }
      updateMaxReadyContexts(WorkList.size());
      WorkCV.notify_all();
    }
  }

  void wakeStaleCallers(const ContextPtr &CurrentContext,
                        std::size_t PublishedVersion) {
    const std::size_t TargetId = CurrentContext ? CurrentContext->getId() : 0;

    if (!ParallelExecutionActive) {
      const auto *Callers = ContextTransitions.getCallers(CurrentContext);
      if (!Callers || Callers->empty()) {
        return;
      }
      std::size_t Skipped = 0;
      std::size_t Replayed = 0;
      for (const auto &CallSite : *Callers) {
        if (!isCallSiteStaleUnlocked(CallSite, TargetId, PublishedVersion)) {
          ++Skipped;
          continue;
        }
        auto CallingContext = CallSite.getCallingContext();
        CallingContext->getWorkList().insert(CallSite.getCallNode());
        WorkList.insert(std::move(CallingContext));
        ++Replayed;
      }
      if (Replayed != 0) {
        updateMaxReadyContexts(WorkList.size());
        AtomicStats.caller_wakeups.fetch_add(Replayed,
                                             std::memory_order_relaxed);
        AtomicStats.stale_callsite_replays.fetch_add(Replayed,
                                                     std::memory_order_relaxed);
      }
      if (Skipped != 0) {
        AtomicStats.current_callsite_replays_skipped.fetch_add(
            Skipped, std::memory_order_relaxed);
      }
      return;
    }

    // Parallel path: filter stale call sites under a single StateMutex lock,
    // group by calling context to minimize per-context lock acquisitions, and
    // batch-enqueue woken contexts under one final StateMutex lock.
    std::vector<CallSiteType> StaleSites;
    std::size_t Skipped = 0;
    {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      const auto *Callers = ContextTransitions.getCallers(CurrentContext);
      if (!Callers || Callers->empty()) {
        return;
      }
      StaleSites.reserve(Callers->size());
      for (const auto &CallSite : *Callers) {
        if (!isCallSiteStaleUnlocked(CallSite, TargetId, PublishedVersion)) {
          ++Skipped;
          continue;
        }
        StaleSites.push_back(CallSite);
      }
    }

    if (Skipped != 0) {
      AtomicStats.current_callsite_replays_skipped.fetch_add(
          Skipped, std::memory_order_relaxed);
    }
    if (StaleSites.empty()) {
      return;
    }

    // StaleSites comes from std::set<CallSiteType>, already grouped by caller
    // context ID, so consecutive elements share the same CallingContext.
    std::vector<ContextPtr> WokenContexts;
    WokenContexts.reserve(StaleSites.size());
    std::size_t I = 0;
    while (I < StaleSites.size()) {
      auto CallingContext = StaleSites[I].getCallingContext();
      {
        std::lock_guard<std::recursive_mutex> ContextLock(
            CallingContext->mutex());
        while (I < StaleSites.size() &&
               StaleSites[I].getCallingContext().get() ==
                   CallingContext.get()) {
          CallingContext->getWorkList().insert(StaleSites[I].getCallNode());
          ++I;
        }
      }
      WokenContexts.push_back(std::move(CallingContext));
    }

    const std::size_t Replayed = StaleSites.size();
    AtomicStats.caller_wakeups.fetch_add(Replayed, std::memory_order_relaxed);
    AtomicStats.stale_callsite_replays.fetch_add(Replayed,
                                                 std::memory_order_relaxed);

    {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      for (auto &Ctx : WokenContexts) {
        WorkList.insert(std::move(Ctx));
      }
      updateMaxReadyContexts(WorkList.size());
      if (WokenContexts.size() == 1) {
        WorkCV.notify_one();
      } else {
        WorkCV.notify_all();
      }
    }
  }

  void freeReachableContextsIfDead(const ContextPtr &CurrentContext) {
    if (!FreeResultsOnTheFly) {
      return;
    }

    const auto ReachableContexts =
        ContextTransitions.reachableSet(CurrentContext, true);
    bool CanFree = true;
    for (const auto &Reachable : ReachableContexts) {
      if (WorkList.count(Reachable)) {
        CanFree = false;
        break;
      }
    }

    if (!CanFree) {
      return;
    }

    for (const auto &Reachable : ReachableContexts) {
      Reachable->freeMemory();
    }
  }

  void sanityCheckAnalysedContexts() const {
    syncAtomicStatsToSnapshot();
    for (const auto &MethodEntry : Contexts) {
      for (const auto &Context : MethodEntry.second) {
        if (Context->isAnalysed()) {
          continue;
        }

        std::cerr << "*** ATTENTION ***: Only partial analysis of X"
                  << Context->getId();
        if constexpr (detail::IsOstreamWritable<M>::value) {
          std::cerr << ' ';
          detail::appendIfStreamable(std::cerr, Context->getMethod());
        }
        std::cerr << '\n';
      }
    }
  }

  A meetConst(const A &LHS, const A &RHS) const {
    return const_cast<InterProceduralAnalysis *>(this)->meet(LHS, RHS);
  }

  A topValueForConst() const {
    return const_cast<InterProceduralAnalysis *>(this)->topValue();
  }

  const A &contextKeyValue(const ContextType &Ctx) const noexcept {
    return Reverse ? Ctx.getExitValue() : Ctx.getEntryValue();
  }

  ContextPtr getContextUnlocked(const M &Method, const A &Value) const {
    if constexpr (ValueHash<A>::Supported) {
      auto MethodIt = ContextHashIndex.find(Method);
      if (MethodIt == ContextHashIndex.end()) {
        return nullptr;
      }
      const std::size_t Hash = ValueHash<A>::apply(Value);
      auto BucketIt = MethodIt->second.find(Hash);
      if (BucketIt == MethodIt->second.end()) {
        return nullptr;
      }
      for (const auto &Context : BucketIt->second) {
        if (Value == contextKeyValue(*Context)) {
          return Context;
        }
      }
      return nullptr;
    } else if constexpr (detail::IsLessComparable<A>::value) {
      auto MethodIt = ContextOrderedIndex.find(Method);
      if (MethodIt == ContextOrderedIndex.end()) {
        return nullptr;
      }
      auto EntryIt = MethodIt->second.find(&Value);
      return EntryIt == MethodIt->second.end() ? nullptr : EntryIt->second;
    } else {
      auto It = Contexts.find(Method);
      if (It == Contexts.end()) {
        return nullptr;
      }
      for (const auto &Context : It->second) {
        if (Value == contextKeyValue(*Context)) {
          return Context;
        }
      }
      return nullptr;
    }
  }

  void addTransition(const CallSiteType &CallSite, ContextPtr TargetContext) {
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      ContextTransitions.addTransition(CallSite, std::move(TargetContext));
      return;
    }
    ContextTransitions.addTransition(CallSite, std::move(TargetContext));
  }

  void observeSummaryVersion(const CallSiteType &CallSite,
                             const ContextPtr &TargetContext,
                             std::size_t ObservedVersion) {
    const ObservedSummaryKey Key{
        CallSite.getCallingContext() ? CallSite.getCallingContext()->getId()
                                     : 0,
        CallSite.getCallNode(),
        TargetContext ? TargetContext->getId() : 0};
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      ObservedSummaryVersions[Key] = ObservedVersion;
      return;
    }
    ObservedSummaryVersions[Key] = ObservedVersion;
  }

  void recordContextStep(std::size_t Delta = 1) noexcept {
    AtomicStats.context_steps.fetch_add(Delta, std::memory_order_relaxed);
  }

  void recordContextBatch() noexcept {
    AtomicStats.context_batches.fetch_add(1, std::memory_order_relaxed);
  }

  void recordContextReuse() noexcept {
    AtomicStats.contexts_reused.fetch_add(1, std::memory_order_relaxed);
  }

  void recordParallelWorkerTask() noexcept {
    AtomicStats.parallel_worker_tasks.fetch_add(1, std::memory_order_relaxed);
  }

  void recordCallerWakeup() noexcept {
    AtomicStats.caller_wakeups.fetch_add(1, std::memory_order_relaxed);
  }

  void recordSummaryPublication() noexcept {
    AtomicStats.summary_publications.fetch_add(1, std::memory_order_relaxed);
  }

  void recordSuppressedUnchangedWakeup() noexcept {
    AtomicStats.suppressed_unchanged_wakeups.fetch_add(
        1, std::memory_order_relaxed);
  }

  void recordStaleCallsiteReplay() noexcept {
    AtomicStats.stale_callsite_replays.fetch_add(1, std::memory_order_relaxed);
  }

  void recordCurrentCallsiteReplaySkipped() noexcept {
    AtomicStats.current_callsite_replays_skipped.fetch_add(
        1, std::memory_order_relaxed);
  }

  ContextPtr takeRunnableContext(
      std::set<ContextPtr, ContextPtrComparator<M, N, A>> &RunningContexts) {
    std::lock_guard<std::recursive_mutex> Lock(StateMutex);
    return takeRunnableContextUnlocked(RunningContexts);
  }

  ContextPtr waitAndTakeRunnableContext(
      std::set<ContextPtr, ContextPtrComparator<M, N, A>> &RunningContexts) {
    std::unique_lock<std::recursive_mutex> Lock(StateMutex);
    while (true) {
      if (auto Ctx = takeRunnableContextUnlocked(RunningContexts)) {
        return Ctx;
      }
      if (RunningContexts.empty()) {
        return nullptr;
      }
      WorkCV.wait(Lock);
    }
  }

  void finishRunnableContext(
      ContextPtr Context, bool HasMoreLocalWork,
      std::set<ContextPtr, ContextPtrComparator<M, N, A>> &RunningContexts) {
    std::lock_guard<std::recursive_mutex> Lock(StateMutex);
    RunningContexts.erase(Context);
    if (HasMoreLocalWork && !Context->isFreed()) {
      WorkList.insert(std::move(Context));
      updateMaxReadyContexts(WorkList.size());
      WorkCV.notify_one();
    } else if (WorkList.empty() && RunningContexts.empty()) {
      WorkCV.notify_all();
    } else if (!WorkList.empty()) {
      WorkCV.notify_one();
    }
  }

  bool
  parallelWorkComplete(const std::set<ContextPtr, ContextPtrComparator<M, N, A>>
                           &RunningContexts) const {
    std::lock_guard<std::recursive_mutex> Lock(StateMutex);
    return WorkList.empty() && RunningContexts.empty();
  }

  void syncAtomicStatsToSnapshot() const noexcept {
    Stats.contexts_created =
        AtomicStats.contexts_created.load(std::memory_order_relaxed);
    Stats.contexts_reused =
        AtomicStats.contexts_reused.load(std::memory_order_relaxed);
    Stats.context_steps =
        AtomicStats.context_steps.load(std::memory_order_relaxed);
    Stats.context_batches =
        AtomicStats.context_batches.load(std::memory_order_relaxed);
    Stats.caller_wakeups =
        AtomicStats.caller_wakeups.load(std::memory_order_relaxed);
    Stats.summary_publications =
        AtomicStats.summary_publications.load(std::memory_order_relaxed);
    Stats.suppressed_unchanged_wakeups =
        AtomicStats.suppressed_unchanged_wakeups.load(
            std::memory_order_relaxed);
    Stats.stale_callsite_replays =
        AtomicStats.stale_callsite_replays.load(std::memory_order_relaxed);
    Stats.current_callsite_replays_skipped =
        AtomicStats.current_callsite_replays_skipped.load(
            std::memory_order_relaxed);
    Stats.parallel_worker_tasks =
        AtomicStats.parallel_worker_tasks.load(std::memory_order_relaxed);
    Stats.max_ready_contexts =
        AtomicStats.max_ready_contexts.load(std::memory_order_relaxed);
  }

  SchedulerOptions SchedulingOptions;
  mutable SchedulerStats Stats;
  mutable std::recursive_mutex StateMutex;
  mutable std::condition_variable_any WorkCV;
  bool ParallelExecutionActive = false;

  struct AtomicSchedulerStats {
    std::atomic<std::size_t> contexts_created{0};
    std::atomic<std::size_t> contexts_reused{0};
    std::atomic<std::size_t> context_steps{0};
    std::atomic<std::size_t> context_batches{0};
    std::atomic<std::size_t> caller_wakeups{0};
    std::atomic<std::size_t> summary_publications{0};
    std::atomic<std::size_t> suppressed_unchanged_wakeups{0};
    std::atomic<std::size_t> stale_callsite_replays{0};
    std::atomic<std::size_t> current_callsite_replays_skipped{0};
    std::atomic<std::size_t> parallel_worker_tasks{0};
    std::atomic<std::size_t> max_ready_contexts{0};
  };
  AtomicSchedulerStats AtomicStats;

  struct ObservedSummaryKey {
    std::size_t CallerId = 0;
    N CallNode{};
    std::size_t TargetId = 0;

    bool operator<(const ObservedSummaryKey &Other) const {
      if (CallerId != Other.CallerId) {
        return CallerId < Other.CallerId;
      }
      if (TargetId != Other.TargetId) {
        return TargetId < Other.TargetId;
      }
      return std::less<N>()(CallNode, Other.CallNode);
    }

    bool operator==(const ObservedSummaryKey &Other) const {
      return CallerId == Other.CallerId && TargetId == Other.TargetId &&
             CallNode == Other.CallNode;
    }
  };

  struct ObservedSummaryKeyHash {
    std::size_t operator()(const ObservedSummaryKey &Key) const noexcept {
      std::size_t Seed = std::hash<std::size_t>{}(Key.CallerId);
      Seed = detail::hashCombine(Seed, std::hash<std::size_t>{}(Key.TargetId));
      if constexpr (detail::IsStdHashable<N>::value) {
        Seed = detail::hashCombine(Seed, std::hash<N>{}(Key.CallNode));
      }
      return Seed;
    }
  };

  using ObservedSummaryMapType = std::conditional_t<
      detail::IsStdHashable<N>::value,
      std::unordered_map<ObservedSummaryKey, std::size_t,
                         ObservedSummaryKeyHash>,
      std::map<ObservedSummaryKey, std::size_t>>;

  bool isCallSiteStaleUnlocked(const CallSiteType &CallSite,
                               std::size_t TargetId,
                               std::size_t CurrentVersion) const {
    const ObservedSummaryKey Key{
        CallSite.getCallingContext() ? CallSite.getCallingContext()->getId()
                                     : 0,
        CallSite.getCallNode(), TargetId};
    auto It = ObservedSummaryVersions.find(Key);
    if (It == ObservedSummaryVersions.end()) {
      return true;
    }
    return It->second < CurrentVersion;
  }

  bool isCallSiteStale(const CallSiteType &CallSite, ContextPtr TargetContext,
                       std::size_t CurrentVersion) const {
    const std::size_t TargetId = TargetContext ? TargetContext->getId() : 0;
    if (ParallelExecutionActive) {
      std::lock_guard<std::recursive_mutex> Lock(StateMutex);
      return isCallSiteStaleUnlocked(CallSite, TargetId, CurrentVersion);
    }
    return isCallSiteStaleUnlocked(CallSite, TargetId, CurrentVersion);
  }

  ObservedSummaryMapType ObservedSummaryVersions;
  WorkListType WorkList;
  std::map<M, std::vector<ContextPtr>> Contexts;
  ContextTransitionTable<M, N, A> ContextTransitions;
  bool Reverse = false;
  bool FreeResultsOnTheFly = false;
  bool Verbose = false;

private:
  struct DerefLess {
    bool operator()(const A *LHS, const A *RHS) const {
      if constexpr (detail::IsLessComparable<A>::value) {
        return *LHS < *RHS;
      } else {
        return LHS < RHS;
      }
    }
  };

  void indexContextUnlocked(const M &Method, const ContextPtr &Context) {
    if constexpr (ValueHash<A>::Supported) {
      const std::size_t Hash = ValueHash<A>::apply(contextKeyValue(*Context));
      ContextHashIndex[Method][Hash].push_back(Context);
    } else if constexpr (detail::IsLessComparable<A>::value) {
      ContextOrderedIndex[Method].emplace(&contextKeyValue(*Context), Context);
    }
  }

  void updateMaxReadyContexts(std::size_t ReadyCount) noexcept {
    std::size_t Current =
        AtomicStats.max_ready_contexts.load(std::memory_order_relaxed);
    while (ReadyCount > Current &&
           !AtomicStats.max_ready_contexts.compare_exchange_weak(
               Current, ReadyCount, std::memory_order_relaxed)) {
    }
  }

  ContextPtr takeRunnableContextUnlocked(
      std::set<ContextPtr, ContextPtrComparator<M, N, A>> &RunningContexts) {
    for (auto It = WorkList.rbegin(); It != WorkList.rend(); ++It) {
      if (RunningContexts.count(*It) != 0) {
        continue;
      }
      ContextPtr Context = *It;
      WorkList.erase(std::next(It).base());
      RunningContexts.insert(Context);
      return Context;
    }
    return nullptr;
  }

  std::map<M, LayoutPtr> LayoutCache;
  std::map<M, std::unordered_map<std::size_t, std::vector<ContextPtr>>>
      ContextHashIndex;
  std::map<M, std::map<const A *, ContextPtr, DerefLess>> ContextOrderedIndex;
};

} // namespace vasco
