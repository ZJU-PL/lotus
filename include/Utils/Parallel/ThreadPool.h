/**
 * \file ThreadPool.h
 * \brief Multi-threaded task scheduling utility
 * \author Lotus Team
 *
 * This file provides a thread pool implementation for parallel task execution.
 * The thread pool manages a set of worker threads that process tasks from
 * a shared queue, enabling efficient parallelization of work items.
 *
 * Features:
 * - Dynamic task enqueueing
 * - Thread-local storage support
 * - Wait synchronization for task completion
 * - Configurable number of worker threads
 */
#pragma once

#include "Utils/ADT/MapIterators.h"
#include "Utils/Parallel/Cancellation.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/ManagedStatic.h>

namespace lotus {
namespace detail {

template <class ReturnTy>
inline typename std::enable_if<std::is_void<ReturnTy>::value, void>::type
cancelledReturnValue() {}

template <class ReturnTy>
inline typename std::enable_if<!std::is_void<ReturnTy>::value, ReturnTy>::type
cancelledReturnValue() {
  throw TaskCancelledError();
}

} // namespace detail
} // namespace lotus

class ThreadPool {
private:
  friend struct llvm::object_creator<ThreadPool>;
  friend struct llvm::object_deleter<ThreadPool>;

  struct WorkerThreadContext {
    const ThreadPool *Pool = nullptr;
    unsigned Index = 0;
  };

  static WorkerThreadContext &currentWorkerContext() noexcept {
    thread_local WorkerThreadContext Ctx;
    return Ctx;
  }

  ThreadPool();
  void initWorkers(unsigned numWorkers);
  bool tryRunOnePendingTask();

public:
  explicit ThreadPool(unsigned numWorkers);
  ~ThreadPool();
  class TaskGroup {
  private:
    struct SharedState {
      alignas(64) std::atomic<std::size_t> PendingTasks{0};
      std::atomic<bool> HasFailure{false};
      std::mutex Mutex;
      std::condition_variable Condition;
      std::exception_ptr Failure;
      bool FailureObserved = false;

      void recordFailure(std::exception_ptr Ex) {
        if (!Ex)
          return;
        std::lock_guard<std::mutex> Lock(Mutex);
        if (!Failure)
          Failure = std::move(Ex);
        HasFailure.store(true, std::memory_order_release);
      }

      void finishOne() {
        const std::size_t Prev =
            PendingTasks.fetch_sub(1, std::memory_order_acq_rel);
        assert(Prev != 0 && "TaskGroup pending count underflow");
        if (Prev == 1) {
          {
            std::lock_guard<std::mutex> Lock(Mutex);
          }
          Condition.notify_all();
        }
      }
    };

    ThreadPool *Owner;
    std::shared_ptr<SharedState> GroupState;

    explicit TaskGroup(ThreadPool *Pool)
        : Owner(Pool), GroupState(std::make_shared<SharedState>()) {}

    friend class ThreadPool;

  public:
    TaskGroup() : Owner(nullptr), GroupState(nullptr) {}
    TaskGroup(const TaskGroup &) = delete;
    TaskGroup &operator=(const TaskGroup &) = delete;
    TaskGroup(TaskGroup &&) = default;
    TaskGroup &operator=(TaskGroup &&) = default;

    ~TaskGroup() {
      if (!GroupState)
        return;

      assert(GroupState->PendingTasks.load(std::memory_order_acquire) == 0 &&
             "TaskGroup destroyed with pending tasks; call wait()");
      if (GroupState->HasFailure.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> Lock(GroupState->Mutex);
        assert((!GroupState->Failure || GroupState->FailureObserved) &&
               "TaskGroup destroyed with unobserved task failure; call wait()");
      }
    }

    /// Fire-and-forget task submission (avoids packaged_task/future overhead).
    template <class F, class... Args>
    void run(F &&Func, Args &&...Arguments);

    template <class F, class... Args>
    void run(const lotus::CancellationToken &Token, F &&Func,
             Args &&...Arguments);

    template <class F, class... Args>
    auto async(F &&Func, Args &&...Arguments)
        -> std::future<decltype(std::declval<F>()(std::declval<Args>()...))>;

    template <class F, class... Args>
    auto async(const lotus::CancellationToken &Token, F &&Func,
               Args &&...Arguments)
        -> std::future<decltype(std::declval<F>()(std::declval<Args>()...))>;

    void wait() {
      assert(GroupState && "waiting on a moved-from TaskGroup");

      while (true) {
        if (GroupState->PendingTasks.load(std::memory_order_acquire) == 0) {
          if (!GroupState->HasFailure.load(std::memory_order_acquire))
            return;
          std::exception_ptr Failure;
          {
            std::unique_lock<std::mutex> Lock(GroupState->Mutex);
            Failure = GroupState->Failure;
            GroupState->FailureObserved = true;
          }
          if (Failure)
            std::rethrow_exception(Failure);
          return;
        }

        if (Owner && Owner->hasWorkers() && Owner->isWorkerThread()) {
          if (Owner->tryRunOnePendingTask())
            continue;
          std::unique_lock<std::mutex> Lock(GroupState->Mutex);
          GroupState->Condition.wait_for(
              Lock, std::chrono::milliseconds(1), [this] {
                return GroupState->PendingTasks.load(
                           std::memory_order_acquire) == 0;
              });
          continue;
        }

        std::unique_lock<std::mutex> Lock(GroupState->Mutex);
        GroupState->Condition.wait(Lock, [this] {
          return GroupState->PendingTasks.load(std::memory_order_acquire) == 0;
        });
        std::exception_ptr Failure = GroupState->Failure;
        GroupState->FailureObserved = true;
        Lock.unlock();
        if (Failure)
          std::rethrow_exception(Failure);
        return;
      }
    }
  };

  template <class T> class ThreadLocalSlot {
  private:
    struct alignas(64) PaddedSlot {
      std::atomic<T *> Ptr{nullptr};
      std::unique_ptr<T> Owned;
    };

    struct SharedState {
      const ThreadPool *Owner;
      std::function<T()> Factory;
      std::size_t NumWorkerSlots;
      std::unique_ptr<PaddedSlot[]> WorkerSlots;
      mutable std::mutex Mutex;
      std::map<std::thread::id, std::unique_ptr<T>> Values;

      SharedState(const ThreadPool *Pool, std::size_t WorkerCount,
                  std::function<T()> F)
          : Owner(Pool), Factory(std::move(F)), NumWorkerSlots(WorkerCount),
            WorkerSlots(WorkerCount ? std::make_unique<PaddedSlot[]>(WorkerCount)
                                    : nullptr) {}

      T &getForCurrentThread() {
        const auto &Ctx = ThreadPool::currentWorkerContext();
        if (Ctx.Pool == Owner && Ctx.Index < NumWorkerSlots) {
          PaddedSlot &Slot = WorkerSlots[Ctx.Index];
          if (T *P = Slot.Ptr.load(std::memory_order_acquire))
            return *P;
          std::lock_guard<std::mutex> Lock(Mutex);
          if (T *P = Slot.Ptr.load(std::memory_order_relaxed))
            return *P;
          auto Created = std::make_unique<T>(Factory());
          T *Raw = Created.get();
          Slot.Owned = std::move(Created);
          Slot.Ptr.store(Raw, std::memory_order_release);
          return *Raw;
        }

        std::lock_guard<std::mutex> Lock(Mutex);
        auto Id = std::this_thread::get_id();
        auto &Value = Values[Id];
        if (!Value)
          Value = std::make_unique<T>(Factory());
        return *Value;
      }
    };

    std::shared_ptr<SharedState> SlotState;

    explicit ThreadLocalSlot(std::shared_ptr<SharedState> State)
        : SlotState(std::move(State)) {}

    friend class ThreadPool;

  public:
    ThreadLocalSlot() = default;

    T &get() const {
      assert(SlotState && "accessing a moved-from ThreadLocalSlot");
      return SlotState->getForCurrentThread();
    }

    template <class Visitor> void forEachValue(Visitor &&Visit) const {
      assert(SlotState && "accessing a moved-from ThreadLocalSlot");
      std::vector<const T *> Snapshot;
      {
        std::lock_guard<std::mutex> Lock(SlotState->Mutex);
        Snapshot.reserve(SlotState->NumWorkerSlots + SlotState->Values.size());
        for (std::size_t I = 0; I < SlotState->NumWorkerSlots; ++I) {
          if (const T *P =
                  SlotState->WorkerSlots[I].Ptr.load(std::memory_order_relaxed))
            Snapshot.push_back(P);
        }
        for (const auto &Entry : SlotState->Values) {
          if (Entry.second)
            Snapshot.push_back(Entry.second.get());
        }
      }
      for (const T *Value : Snapshot)
        Visit(*Value);
    }
  };

  template <class T, class MergeFn> class ThreadLocalReducer {
  private:
    ThreadLocalSlot<T> Slot;
    MergeFn Merge;

  public:
    ThreadLocalReducer(ThreadLocalSlot<T> ReducerSlot, MergeFn MergeFnValue)
        : Slot(std::move(ReducerSlot)), Merge(std::move(MergeFnValue)) {}

    T &local() { return Slot.get(); }

    const T &local() const { return Slot.get(); }

    T reduce(T Init) const {
      Slot.forEachValue(
          [&](const T &Value) { Init = Merge(std::move(Init), Value); });
      return Init;
    }
  };

  unsigned workerCount() const { return static_cast<unsigned>(Workers.size()); }

  bool hasWorkers() const { return !Workers.empty(); }

  bool isWorkerThread() const noexcept {
    return currentWorkerContext().Pool == this;
  }

  TaskGroup makeTaskGroup() { return TaskGroup(this); }

  /// add new work item to the pool
  template <class F, class... Args>
  auto enqueue(F &&, Args &&...)
      -> std::future<decltype(std::declval<F>()(std::declval<Args>()...))>;

  template <class T, class Factory>
  ThreadLocalSlot<T> makeThreadLocal(Factory &&FactoryFn);

  template <class T> ThreadLocalSlot<T> makeThreadLocal();

  template <class T, class Factory, class MergeFn>
  ThreadLocalReducer<T, typename std::decay<MergeFn>::type>
  makeThreadLocalReducer(Factory &&FactoryFn, MergeFn &&MergeFnValue);

  template <class T, class MergeFn>
  ThreadLocalReducer<T, typename std::decay<MergeFn>::type>
  makeThreadLocalReducer(MergeFn &&MergeFnValue);

  template <class Index, class Body>
  void parallelFor(Index Begin, Index End, std::size_t GrainSize, Body &&Fn);

  template <class Index, class Body>
  void parallelFor(Index Begin, Index End, std::size_t GrainSize,
                   const lotus::CancellationToken &Token, Body &&Fn);

  template <class Range, class Body>
  void parallelForEach(Range &&R, std::size_t GrainSize, Body &&Fn);

  template <class Range, class Body>
  void parallelForEach(Range &&R, std::size_t GrainSize,
                       const lotus::CancellationToken &Token, Body &&Fn);

  template <class Index, class Accumulator, class MapFn, class ReduceFn>
  Accumulator parallelReduce(Index Begin, Index End, std::size_t GrainSize,
                             Accumulator Init, MapFn &&Map, ReduceFn &&Reduce);

  /// Wait until no tasks remain
  void wait();

  /// Execute and remove any queued tasks whose cancellation tokens now report
  /// cancellation without waiting for a worker thread.
  void cancelPendingTasks();

  /// Legacy raw thread-local support. New code should prefer makeThreadLocal()
  /// and makeThreadLocalReducer().
  template <class LocalTy> void initThreadLocal() {
    // Add main thread id
    std::lock_guard<std::mutex> Lock(WorkerStateMutex);
    auto Id = std::this_thread::get_id();
    if (ThreadLocals.find(Id) == ThreadLocals.end()) {
      ThreadLocals[Id] = new LocalTy;
    }

    for (auto &Worker : Workers) {
      if (ThreadLocals[Worker.get_id()]) {
        llvm_unreachable("thread local already declared");
      }
      ThreadLocals[Worker.get_id()] = new LocalTy;
    }
  }

  template <class LocalTy> void deinitThreadLocal() {
    std::lock_guard<std::mutex> Lock(WorkerStateMutex);
    for (auto &It : ThreadLocals) {
      delete (LocalTy *)It.second;
      It.second = nullptr;
    }
  }

  template <class LocalTy> LocalTy *getThreadLocal() const {
    std::lock_guard<std::mutex> Lock(WorkerStateMutex);
    auto It = ThreadLocals.find(std::this_thread::get_id());
    assert(It != ThreadLocals.end());
    return (LocalTy *)It->second;
  }

  value_iterator<std::map<std::thread::id, void *>::iterator>
  threadLocalsBegin() {
    return {ThreadLocals.begin()};
  }

  value_iterator<std::map<std::thread::id, void *>::iterator>
  threadLocalsEnd() {
    return {ThreadLocals.end()};
  }

private:
  struct PendingTask {
    std::function<void()> Run;
    lotus::CancellationToken CancelToken;
  };

  void enqueuePendingTask(PendingTask Task);
  void registerCurrentWorkerThread();

  /// We need to keep track of threads so we can join them recording the
  /// workers of the thread pool.
  std::vector<std::thread> Workers;

  /// The task queue containing tasks.
  std::deque<PendingTask> TaskQueue;

  std::mutex QueueMutex;                     ///< The lock
  std::condition_variable WorkAvailableCond; ///< Wakes idle workers
  std::condition_variable IdleCond;          ///< Wakes ThreadPool::wait()

  bool IsStop;        ///< identifying if the thread pool is running
  int NumRunningTask; ///< number of running tasks

  mutable std::mutex WorkerStateMutex;
  std::map<std::thread::id, void *> ThreadLocals;
  std::set<std::thread::id> WorkerIds;

public:
  static ThreadPool *get();
};

template <class F, class... Args>
auto ThreadPool::enqueue(F &&Func, Args &&...Arguments)
    -> std::future<decltype(std::declval<F>()(std::declval<Args>()...))> {
  using return_type = decltype(std::declval<F>()(std::declval<Args>()...));

  if (!hasWorkers()) {
    std::packaged_task<return_type()> LocalTask(
        std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...));
    std::future<return_type> Res = LocalTask.get_future();
    LocalTask();
    return Res;
  }

  auto Task = std::make_shared<std::packaged_task<return_type()>>(
      std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...));
  std::future<return_type> Res = Task->get_future();

  enqueuePendingTask(PendingTask{[Task = std::move(Task)]() { (*Task)(); }, {}});
  return Res;
}

template <class F, class... Args>
void ThreadPool::TaskGroup::run(F &&Func, Args &&...Arguments) {
  assert(Owner && GroupState && "scheduling work on a moved-from TaskGroup");

  if (!Owner->hasWorkers()) {
    try {
      if constexpr (sizeof...(Args) == 0) {
        auto LocalFunc = std::forward<F>(Func);
        LocalFunc();
      } else {
        auto BoundTask =
            std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...);
        BoundTask();
      }
    } catch (...) {
      GroupState->recordFailure(std::current_exception());
    }
    return;
  }

  auto State = GroupState;
  std::function<void()> Work;
  if constexpr (sizeof...(Args) == 0) {
    auto LocalFunc = std::forward<F>(Func);
    Work = [State, LocalFunc = std::move(LocalFunc)]() mutable {
      try {
        LocalFunc();
      } catch (...) {
        State->recordFailure(std::current_exception());
      }
      State->finishOne();
    };
  } else {
    auto BoundTask =
        std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...);
    Work = [State, BoundTask = std::move(BoundTask)]() mutable {
      try {
        BoundTask();
      } catch (...) {
        State->recordFailure(std::current_exception());
      }
      State->finishOne();
    };
  }

  State->PendingTasks.fetch_add(1, std::memory_order_relaxed);
  try {
    Owner->enqueuePendingTask(PendingTask{std::move(Work), {}});
  } catch (...) {
    State->finishOne();
    throw;
  }
}

template <class F, class... Args>
void ThreadPool::TaskGroup::run(const lotus::CancellationToken &Token, F &&Func,
                                Args &&...Arguments) {
  assert(Owner && GroupState && "scheduling work on a moved-from TaskGroup");

  if (!Owner->hasWorkers()) {
    if (Token.isCancelled())
      return;
    try {
      if constexpr (sizeof...(Args) == 0) {
        auto LocalFunc = std::forward<F>(Func);
        LocalFunc();
      } else {
        auto BoundTask =
            std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...);
        BoundTask();
      }
    } catch (...) {
      GroupState->recordFailure(std::current_exception());
    }
    return;
  }

  if (Token.isCancelled())
    return;

  auto State = GroupState;
  std::function<void()> Work;
  if constexpr (sizeof...(Args) == 0) {
    auto LocalFunc = std::forward<F>(Func);
    Work = [State, LocalFunc = std::move(LocalFunc), Token]() mutable {
      if (!Token.isCancelled()) {
        try {
          LocalFunc();
        } catch (...) {
          State->recordFailure(std::current_exception());
        }
      }
      State->finishOne();
    };
  } else {
    auto BoundTask =
        std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...);
    Work = [State, BoundTask = std::move(BoundTask), Token]() mutable {
      if (!Token.isCancelled()) {
        try {
          BoundTask();
        } catch (...) {
          State->recordFailure(std::current_exception());
        }
      }
      State->finishOne();
    };
  }

  State->PendingTasks.fetch_add(1, std::memory_order_relaxed);
  try {
    Owner->enqueuePendingTask(PendingTask{std::move(Work), Token});
  } catch (...) {
    State->finishOne();
    throw;
  }
}

template <class F, class... Args>
auto ThreadPool::TaskGroup::async(F &&Func, Args &&...Arguments)
    -> std::future<decltype(std::declval<F>()(std::declval<Args>()...))> {
  using return_type = decltype(std::declval<F>()(std::declval<Args>()...));

  assert(Owner && GroupState && "scheduling work on a moved-from TaskGroup");

  auto State = GroupState;
  auto BoundTask =
      std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...);

  if (!Owner->hasWorkers()) {
    std::packaged_task<return_type()> LocalTask(
        [State, BoundTask = std::move(BoundTask)]() mutable -> return_type {
          try {
            return BoundTask();
          } catch (...) {
            State->recordFailure(std::current_exception());
            throw;
          }
        });
    std::future<return_type> Res = LocalTask.get_future();
    LocalTask();
    return Res;
  }

  auto Task = std::make_shared<std::packaged_task<return_type()>>(
      [State, BoundTask = std::move(BoundTask)]() mutable -> return_type {
        try {
          return BoundTask();
        } catch (...) {
          State->recordFailure(std::current_exception());
          throw;
        }
      });

  std::future<return_type> Res = Task->get_future();
  State->PendingTasks.fetch_add(1, std::memory_order_relaxed);

  try {
    auto CompleteTask = [State, Task = std::move(Task)]() mutable {
      try {
        (*Task)();
      } catch (...) {
        State->finishOne();
        throw;
      }
      State->finishOne();
    };
    Owner->enqueuePendingTask(PendingTask{std::move(CompleteTask), {}});
  } catch (...) {
    State->finishOne();
    throw;
  }
  return Res;
}

template <class F, class... Args>
auto ThreadPool::TaskGroup::async(const lotus::CancellationToken &Token,
                                  F &&Func, Args &&...Arguments)
    -> std::future<decltype(std::declval<F>()(std::declval<Args>()...))> {
  using return_type = decltype(std::declval<F>()(std::declval<Args>()...));

  assert(Owner && GroupState && "scheduling work on a moved-from TaskGroup");

  auto State = GroupState;
  auto BoundTask =
      std::bind(std::forward<F>(Func), std::forward<Args>(Arguments)...);

  if (!Owner->hasWorkers()) {
    std::packaged_task<return_type()> LocalTask(
        [State, BoundTask = std::move(BoundTask),
         Token]() mutable -> return_type {
          try {
            if (Token.isCancelled())
              return lotus::detail::cancelledReturnValue<return_type>();
            return BoundTask();
          } catch (...) {
            State->recordFailure(std::current_exception());
            throw;
          }
        });
    std::future<return_type> Res = LocalTask.get_future();
    LocalTask();
    return Res;
  }

  auto Task = std::make_shared<std::packaged_task<return_type()>>(
      [State, BoundTask = std::move(BoundTask),
       Token]() mutable -> return_type {
        try {
          if (Token.isCancelled())
            return lotus::detail::cancelledReturnValue<return_type>();
          return BoundTask();
        } catch (...) {
          State->recordFailure(std::current_exception());
          throw;
        }
      });

  std::future<return_type> Res = Task->get_future();
  State->PendingTasks.fetch_add(1, std::memory_order_relaxed);

  try {
    auto CompleteTask = [State, Task = std::move(Task)]() mutable {
      try {
        (*Task)();
      } catch (...) {
        State->finishOne();
        throw;
      }
      State->finishOne();
    };
    Owner->enqueuePendingTask(PendingTask{std::move(CompleteTask), Token});
  } catch (...) {
    State->finishOne();
    throw;
  }
  return Res;
}

template <class T, class Factory>
auto ThreadPool::makeThreadLocal(Factory &&FactoryFn) -> ThreadLocalSlot<T> {
  using SlotState = typename ThreadPool::ThreadLocalSlot<T>::SharedState;
  auto State = std::make_shared<SlotState>(
      this, Workers.size(), std::function<T()>(std::forward<Factory>(FactoryFn)));
  ThreadLocalSlot<T> Slot(std::move(State));
  (void)Slot.get();
  return Slot;
}

template <class T> auto ThreadPool::makeThreadLocal() -> ThreadLocalSlot<T> {
  return makeThreadLocal<T>([]() { return T(); });
}

template <class T, class Factory, class MergeFn>
auto ThreadPool::makeThreadLocalReducer(Factory &&FactoryFn,
                                        MergeFn &&MergeFnValue)
    -> ThreadLocalReducer<T, typename std::decay<MergeFn>::type> {
  using ReducerTy = ThreadLocalReducer<T, typename std::decay<MergeFn>::type>;
  return ReducerTy(makeThreadLocal<T>(std::forward<Factory>(FactoryFn)),
                   std::forward<MergeFn>(MergeFnValue));
}

template <class T, class MergeFn>
auto ThreadPool::makeThreadLocalReducer(MergeFn &&MergeFnValue)
    -> ThreadLocalReducer<T, typename std::decay<MergeFn>::type> {
  return makeThreadLocalReducer<T>([]() { return T(); },
                                   std::forward<MergeFn>(MergeFnValue));
}

template <class Index, class Body>
void ThreadPool::parallelFor(Index Begin, Index End, std::size_t GrainSize,
                             Body &&Fn) {
  parallelFor(Begin, End, GrainSize, lotus::CancellationToken(),
              std::forward<Body>(Fn));
}

template <class Index, class Body>
void ThreadPool::parallelFor(Index Begin, Index End, std::size_t GrainSize,
                             const lotus::CancellationToken &Token, Body &&Fn) {
  static_assert(std::is_integral<Index>::value,
                "parallelFor requires an integral index type");

  const bool HasToken = static_cast<bool>(Token);
  if (End <= Begin || (HasToken && Token.isCancelled()))
    return;

  const std::size_t Total = static_cast<std::size_t>(
      static_cast<long long>(End) - static_cast<long long>(Begin));
  if (GrainSize == 0)
    GrainSize = 1;

  if (!hasWorkers() || Total <= GrainSize) {
    if (!HasToken) {
      for (Index I = Begin; I < End; ++I)
        Fn(I);
    } else {
      for (Index I = Begin; I < End && !Token.isCancelled(); ++I)
        Fn(I);
    }
    return;
  }

  const std::size_t ChunkCount = (Total + GrainSize - 1) / GrainSize;
  const std::size_t NumTasks =
      std::min<std::size_t>(ChunkCount, Workers.size());
  std::atomic<std::size_t> NextChunk{0};
  std::atomic<bool> Failed{false};

  TaskGroup Group = makeTaskGroup();
  for (std::size_t Worker = 0; Worker < NumTasks; ++Worker) {
    Group.run(Token, [Begin, Total, GrainSize, ChunkCount, HasToken, &NextChunk,
                      &Failed, &Fn, Token]() {
      while (!Failed.load(std::memory_order_relaxed)) {
        if (HasToken && Token.isCancelled())
          return;
        const std::size_t ChunkIdx =
            NextChunk.fetch_add(1, std::memory_order_relaxed);
        if (ChunkIdx >= ChunkCount)
          return;
        const std::size_t Offset = ChunkIdx * GrainSize;
        const std::size_t ChunkSize = std::min(GrainSize, Total - Offset);
        const Index ChunkBegin = static_cast<Index>(
            static_cast<long long>(Begin) + static_cast<long long>(Offset));
        const Index ChunkEnd = static_cast<Index>(
            static_cast<long long>(ChunkBegin) +
            static_cast<long long>(ChunkSize));
        try {
          if (!HasToken) {
            for (Index I = ChunkBegin; I < ChunkEnd; ++I)
              Fn(I);
          } else {
            for (Index I = ChunkBegin; I < ChunkEnd && !Token.isCancelled();
                 ++I)
              Fn(I);
          }
        } catch (...) {
          Failed.store(true, std::memory_order_relaxed);
          throw;
        }
      }
    });
  }

  Group.wait();
}

template <class Range, class Body>
void ThreadPool::parallelForEach(Range &&R, std::size_t GrainSize, Body &&Fn) {
  parallelForEach(std::forward<Range>(R), GrainSize, lotus::CancellationToken(),
                  std::forward<Body>(Fn));
}

template <class Range, class Body>
void ThreadPool::parallelForEach(Range &&R, std::size_t GrainSize,
                                 const lotus::CancellationToken &Token,
                                 Body &&Fn) {
  if (Token.isCancelled())
    return;

  auto Begin = std::begin(R);
  auto End = std::end(R);
  using Iterator = decltype(Begin);
  using IteratorCategory =
      typename std::iterator_traits<Iterator>::iterator_category;
  using RefType = typename std::iterator_traits<Iterator>::reference;

  static_assert(
      std::is_base_of<std::forward_iterator_tag, IteratorCategory>::value,
      "parallelForEach requires at least forward iterators");

  // Proxy-reference containers (such as std::vector<bool>) pack multiple
  // elements into a single machine word; align grain size to at least 64
  // elements so distinct chunks never race on the same word.
  if constexpr (!std::is_reference_v<RefType>) {
    GrainSize = std::max<std::size_t>(GrainSize, 64);
  }

  if constexpr (std::is_base_of_v<std::random_access_iterator_tag,
                                  IteratorCategory>) {
    const std::size_t Count = static_cast<std::size_t>(End - Begin);
    parallelFor<std::size_t>(0, Count, GrainSize, Token,
                             [&](std::size_t Index) { Fn(*(Begin + Index)); });
    return;
  }

  if (!hasWorkers()) {
    for (auto It = Begin; It != End && !Token.isCancelled(); ++It)
      Fn(*It);
    return;
  }

  std::vector<Iterator> Elements;
  for (auto It = Begin; It != End; ++It)
    Elements.push_back(It);

  parallelFor<std::size_t>(0, Elements.size(), GrainSize, Token,
                           [&](std::size_t Index) { Fn(*Elements[Index]); });
}

template <class Index, class Accumulator, class MapFn, class ReduceFn>
Accumulator ThreadPool::parallelReduce(Index Begin, Index End,
                                       std::size_t GrainSize, Accumulator Init,
                                       MapFn &&Map, ReduceFn &&Reduce) {
  static_assert(std::is_integral<Index>::value,
                "parallelReduce requires an integral index type");
  using MappedTy = typename std::decay<
      decltype(std::declval<MapFn &>()(std::declval<Index>()))>::type;

  if (End <= Begin)
    return Init;

  const std::size_t Total = static_cast<std::size_t>(
      static_cast<long long>(End) - static_cast<long long>(Begin));
  if (GrainSize == 0)
    GrainSize = 1;

  if (!hasWorkers() || Total <= GrainSize) {
    for (Index I = Begin; I < End; ++I)
      Init = Reduce(std::move(Init), Map(I));
    return Init;
  }

  const std::size_t ChunkCount = (Total + GrainSize - 1) / GrainSize;
  const std::size_t NumTasks =
      std::min<std::size_t>(ChunkCount, Workers.size());

  using SlotTy = std::conditional_t<std::is_default_constructible_v<MappedTy>,
                                    MappedTy, std::optional<MappedTy>>;
  std::vector<SlotTy> Results(Total);
  std::atomic<std::size_t> NextChunk{0};
  std::atomic<bool> Failed{false};

  TaskGroup Group = makeTaskGroup();
  for (std::size_t Worker = 0; Worker < NumTasks; ++Worker) {
    Group.run([Begin, Total, GrainSize, ChunkCount, &Results, &NextChunk,
               &Failed, &Map]() {
      const bool UseLocalBuf = (GrainSize * sizeof(SlotTy) < 64);
      std::vector<MappedTy> LocalChunk;
      if (UseLocalBuf)
        LocalChunk.reserve(GrainSize);

      while (!Failed.load(std::memory_order_relaxed)) {
        const std::size_t ChunkIdx =
            NextChunk.fetch_add(1, std::memory_order_relaxed);
        if (ChunkIdx >= ChunkCount)
          return;
        const std::size_t Offset = ChunkIdx * GrainSize;
        const std::size_t ChunkSize = std::min(GrainSize, Total - Offset);
        const Index ChunkBegin = static_cast<Index>(
            static_cast<long long>(Begin) + static_cast<long long>(Offset));
        try {
          if (UseLocalBuf) {
            LocalChunk.clear();
            for (std::size_t K = 0; K < ChunkSize; ++K)
              LocalChunk.emplace_back(Map(static_cast<Index>(
                  static_cast<long long>(ChunkBegin) +
                  static_cast<long long>(K))));
            for (std::size_t K = 0; K < ChunkSize; ++K)
              Results[Offset + K] = std::move(LocalChunk[K]);
          } else {
            for (std::size_t K = 0; K < ChunkSize; ++K)
              Results[Offset + K] = Map(static_cast<Index>(
                  static_cast<long long>(ChunkBegin) +
                  static_cast<long long>(K)));
          }
        } catch (...) {
          Failed.store(true, std::memory_order_relaxed);
          throw;
        }
      }
    });
  }

  Group.wait();

  for (std::size_t I = 0; I < Total; ++I) {
    if constexpr (std::is_default_constructible_v<MappedTy>) {
      Init = Reduce(std::move(Init), std::move(Results[I]));
    } else {
      assert(Results[I].has_value() && "parallelReduce element missing");
      Init = Reduce(std::move(Init), std::move(*Results[I]));
    }
  }
  return Init;
}

