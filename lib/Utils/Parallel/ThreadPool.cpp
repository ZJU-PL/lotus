//===- ThreadPool.cpp - Multi-threaded task scheduling
//---------------------===//
//
// This file is distributed under the MIT License. See LICENSE for details.
//
//===----------------------------------------------------------------------===//
/// \file
/// \brief Thread pool implementation for parallel task execution
///
/// This file implements the ThreadPool class which manages worker threads
/// for parallel task execution. Tasks are enqueued and processed by available
/// workers.
///
/// Features:
/// - Dynamic task enqueueing
/// - Thread-local storage support
/// - Wait synchronization for task completion
///===----------------------------------------------------------------------===//

#include "Utils/Parallel/ThreadPool.h"

#include <chrono>
#include <mutex>

#include <llvm/Support/CommandLine.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

// Command line option for specifying the number of worker threads.tr
static cl::opt<unsigned>
    NumWorkers("nworkers",
               cl::desc("Specify the number of workers to perform analysis. "
                        "Default is 0, which runs tasks on the main thread "
                        "without launching worker threads."),
               cl::value_desc("num of workers"), cl::init(0));

// Global thread pool instance with managed shutdown via llvm_shutdown().
static llvm::ManagedStatic<ThreadPool> Threads;

/// Hook functions to run at the beginning and end of a thread
/// @{
void (*before_thread_start_hook)() = nullptr;
void (*after_thread_complete_hook)() = nullptr;
/// @}

// Returns the global thread pool instance, creating it if necessary.
ThreadPool *ThreadPool::get() { return &*Threads; }

void ThreadPool::registerCurrentWorkerThread() {
  std::lock_guard<std::mutex> Lock(WorkerStateMutex);
  const std::thread::id Id = std::this_thread::get_id();
  WorkerIds.insert(Id);
  ThreadLocals.try_emplace(Id, nullptr);
}

// Constructs the thread pool and launches worker threads.
ThreadPool::ThreadPool() : IsStop(false), NumRunningTask(0) {
  initWorkers(NumWorkers.getValue());
}

ThreadPool::ThreadPool(unsigned numWorkers) : IsStop(false), NumRunningTask(0) {
  initWorkers(numWorkers);
}

void ThreadPool::initWorkers(unsigned numWorkers) {
  unsigned NCores = std::thread::hardware_concurrency();
  if (numWorkers == 0) {
    // We do not fork any threads, just use the main thread
  } else if (NCores > 0 && numWorkers > NCores) {
    errs() << "Warning: requested " << numWorkers
           << " workers but only detected " << NCores
           << " hardware threads; oversubscription may degrade performance.\n";
  }

  Workers.reserve(numWorkers);
  for (unsigned I = 0; I < numWorkers; ++I) {
    Workers.emplace_back([this, I] {
      auto &Ctx = currentWorkerContext();
      Ctx.Pool = this;
      Ctx.Index = I;
      registerCurrentWorkerThread();

      if (before_thread_start_hook)
        before_thread_start_hook();

      bool CompletedOne = false;
      for (;;) {
        PendingTask Task;
        bool BecameIdle = false;

        {
          std::unique_lock<std::mutex> Lock(this->QueueMutex);
          if (CompletedOne) {
            CompletedOne = false;
            if (!this->TaskQueue.empty() && !this->IsStop) {
              // Fast path: keep NumRunningTask unchanged and immediately pop
              // the next task within the same lock acquisition.
              Task = std::move(this->TaskQueue.front());
              this->TaskQueue.pop_front();
            } else {
              --this->NumRunningTask;
              if (this->TaskQueue.empty() && this->NumRunningTask == 0)
                BecameIdle = true;
            }
          }

          if (!Task.Run) {
            if (BecameIdle) {
              Lock.unlock();
              this->IdleCond.notify_all();
              Lock.lock();
            }
            this->WorkAvailableCond.wait(Lock, [this] {
              return this->IsStop || !this->TaskQueue.empty();
            });
            if (this->IsStop) {
              if (after_thread_complete_hook)
                after_thread_complete_hook();
              Ctx.Pool = nullptr;
              Ctx.Index = 0;
              return;
            }
            Task = std::move(this->TaskQueue.front());
            this->TaskQueue.pop_front();
            ++this->NumRunningTask;
          }
        }

        Task.Run();
        CompletedOne = true;
      }
    });
  }
}

bool ThreadPool::tryRunOnePendingTask() {
  PendingTask Task;
  {
    std::unique_lock<std::mutex> Lock(QueueMutex);
    if (TaskQueue.empty() || IsStop)
      return false;
    Task = std::move(TaskQueue.front());
    TaskQueue.pop_front();
    ++NumRunningTask;
  }

  Task.Run();

  bool BecameIdle = false;
  {
    std::unique_lock<std::mutex> Lock(QueueMutex);
    --NumRunningTask;
    BecameIdle = TaskQueue.empty() && NumRunningTask == 0;
  }
  if (BecameIdle)
    IdleCond.notify_all();

  return true;
}

void ThreadPool::enqueuePendingTask(PendingTask Task) {
  if (!hasWorkers()) {
    Task.Run();
    return;
  }

  {
    std::unique_lock<std::mutex> Lock(QueueMutex);
    if (IsStop)
      llvm_unreachable("enqueue on stopped ThreadPool");
    TaskQueue.push_back(std::move(Task));
  }
  WorkAvailableCond.notify_one();
}

void ThreadPool::cancelPendingTasks() {
  std::vector<PendingTask> CancelledTasks;
  bool BecameIdle = false;
  {
    std::unique_lock<std::mutex> Lock(QueueMutex);
    auto WriteIt = TaskQueue.begin();
    for (auto ReadIt = TaskQueue.begin(); ReadIt != TaskQueue.end(); ++ReadIt) {
      if (ReadIt->CancelToken.isCancelled()) {
        CancelledTasks.push_back(std::move(*ReadIt));
      } else {
        if (WriteIt != ReadIt)
          *WriteIt = std::move(*ReadIt);
        ++WriteIt;
      }
    }
    if (WriteIt != TaskQueue.end()) {
      TaskQueue.erase(WriteIt, TaskQueue.end());
      BecameIdle = TaskQueue.empty() && NumRunningTask == 0;
    }
  }

  for (auto &Task : CancelledTasks) {
    if (Task.Run)
      Task.Run();
  }

  if (BecameIdle)
    IdleCond.notify_all();
}

// Waits for all tasks to complete.
void ThreadPool::wait() {
  if (!hasWorkers())
    return;

  if (!isWorkerThread()) {
    std::unique_lock<std::mutex> Lock(this->QueueMutex);
    IdleCond.wait(Lock,
                  [this] { return TaskQueue.empty() && NumRunningTask == 0; });
    return;
  }

  while (true) {
    {
      std::unique_lock<std::mutex> Lock(this->QueueMutex);
      if (TaskQueue.empty() && NumRunningTask == 0)
        return;
    }

    if (!tryRunOnePendingTask()) {
      std::unique_lock<std::mutex> Lock(this->QueueMutex);
      if (TaskQueue.empty() && NumRunningTask == 0)
        return;
      IdleCond.wait_for(Lock, std::chrono::milliseconds(1), [this] {
        return TaskQueue.empty() && NumRunningTask == 0;
      });
    }
  }
}

// Destructor joins all worker threads.
ThreadPool::~ThreadPool() {
  wait();
  {
    std::unique_lock<std::mutex> Lock(QueueMutex);
    IsStop = true;
  }
  WorkAvailableCond.notify_all();
  for (std::thread &Worker : Workers) {
    Worker.join();
  }
}
