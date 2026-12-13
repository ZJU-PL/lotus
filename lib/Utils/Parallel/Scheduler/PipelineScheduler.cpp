#include "Utils/Parallel/Scheduler/PipelineScheduler.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include <llvm/Analysis/CallGraph.h>
#include <llvm/IR/Function.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/Debug.h>
#include <llvm/Support/raw_ostream.h>

#define DEBUG_TYPE "PipelineScheduler"

using namespace llvm;

static cl::opt<int>
    TaskTimeout("scheduler-task-timeout",
                cl::desc("Timeout for avoiding deadlock (in seconds)"),
                cl::ValueOptional, cl::init(60), cl::ReallyHidden);

namespace {

class SchedulerTimeoutError : public std::runtime_error {
public:
  explicit SchedulerTimeoutError(const std::string &Message)
      : std::runtime_error(Message) {}
};

static_assert(sizeof(std::uint32_t) == sizeof(unsigned int),
              "PipelineScheduler::dumpStatus assumes 32-bit unsigned ints");
static_assert(ATOMIC_INT_LOCK_FREE == 2,
              "PipelineScheduler::dumpStatus requires lock-free counters");

char *appendLiteral(char *Out, const char *End, const char *Text) {
  while (Out != End && *Text != '\0')
    *Out++ = *Text++;
  return Out;
}

char *appendUnsigned(char *Out, const char *End, std::uint32_t Value) {
  char Digits[16];
  unsigned Count = 0;
  do {
    Digits[Count++] = static_cast<char>('0' + (Value % 10));
    Value /= 10;
  } while (Value != 0 && Count < sizeof(Digits));

  while (Count != 0 && Out != End)
    *Out++ = Digits[--Count];
  return Out;
}

void writeStatusLine(const char *Buffer, std::size_t Length) {
  while (Length != 0) {
#if defined(_WIN32)
    const unsigned Chunk =
        static_cast<unsigned>(std::min<std::size_t>(Length, INT_MAX));
    const int Written = _write(2, Buffer, Chunk);
#else
    const ssize_t Written = ::write(STDERR_FILENO, Buffer, Length);
#endif
    if (Written <= 0)
      return;
    Buffer += static_cast<std::size_t>(Written);
    Length -= static_cast<std::size_t>(Written);
  }
}

} // namespace

static inline bool shouldAnalyzeFunction(const Function *Func) {
  return Func && !Func->isIntrinsic() && !Func->isDeclaration();
}

PipelineScheduler::PipelineScheduler(Module &M, CallGraph &CG, AnalysisType AT)
    : M(M), CG(CG), AType(AT),
      Prog("[Pipeline Scheduler]", ProgressBar::PBS_CharacterStyle),
      ClientContext(nullptr), TaskTimeout(::TaskTimeout.getValue()),
      EnableGC(true), GCBatchSize(100) {
  const std::size_t NumModFns = M.size();
  Functions.reserve(NumModFns);
  FunctionIndexMap.reserve(NumModFns);
  int FuncIndex = 0;
  for (auto &F : M) {
    if (!shouldAnalyzeFunction(&F))
      continue;
    Functions.push_back(&F);
    FunctionIndexMap.try_emplace(&F, FuncIndex++);
  }

  FunctionCalleeIndexVec.resize(Functions.size());
  FunctionToRelease.reserve(GCBatchSize);

  LLVM_DEBUG(dbgs() << "[PipelineScheduler] Total functions: "
                    << Functions.size() << "\n");

  if (AType != AT_Local) {
    buildFunctionGraph();
    computeSCCs();
    buildSCCDAG();
  }

  SCCCountForDump.store(static_cast<std::uint32_t>(SCCs.size()),
                        std::memory_order_relaxed);
}

PipelineScheduler::~PipelineScheduler() = default;

void PipelineScheduler::finishTask(std::shared_ptr<Task> T) {
  LLVM_DEBUG(dbgs() << "[PipelineScheduler] Task " << T->toString()
                    << " finished\n");
  bool WasEmpty = false;
  {
    std::unique_lock<std::mutex> Lock(FTVecMutex);
    WasEmpty = FinishedTaskVec.empty();
    FinishedTaskVec.push_back(std::move(T));
    FinishedTaskCountForDump.store(
        static_cast<std::uint32_t>(FinishedTaskVec.size()),
        std::memory_order_relaxed);
  }
  OutstandingTaskCount.fetch_sub(1, std::memory_order_relaxed);
  ActiveTaskCount.fetch_sub(1, std::memory_order_relaxed);
  if (WasEmpty)
    FTVecCond.notify_one();
}

void PipelineScheduler::recordTaskFailure(std::exception_ptr Failure) {
  if (!Failure)
    return;

  std::lock_guard<std::mutex> Lock(FailureMutex);
  if (!TaskFailure)
    TaskFailure = std::move(Failure);
  HasTaskFailure.store(true, std::memory_order_release);
}

std::exception_ptr PipelineScheduler::getTaskFailure() {
  if (!HasTaskFailure.load(std::memory_order_acquire))
    return nullptr;
  std::lock_guard<std::mutex> Lock(FailureMutex);
  return TaskFailure;
}

void PipelineScheduler::resetRunState() {
  {
    std::lock_guard<std::mutex> Lock(FTVecMutex);
    FinishedTaskVec.clear();
  }
  FinishedTaskCountForDump.store(0, std::memory_order_relaxed);
  OutstandingTaskCount.store(0, std::memory_order_relaxed);
  ActiveTaskCount.store(0, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> Lock(FailureMutex);
    TaskFailure = nullptr;
    HasTaskFailure.store(false, std::memory_order_release);
  }

  FunctionToRelease.clear();
  PendingReleaseCountForDump.store(0, std::memory_order_relaxed);
  ExecutionGroup.reset();
  ExecutionCancellation = lotus::CancellationSource();
  Prog.reset();

  if (AType != AT_Local)
    resetSCCRunCounters();

  SCCCountForDump.store(static_cast<std::uint32_t>(SCCs.size()),
                        std::memory_order_relaxed);
}

void PipelineScheduler::run() {
  if (!TaskCallback) {
    errs() << "Error: TaskCallback not set! Call setTaskCallback() before "
              "run().\n";
    return;
  }

  llvm::outs() << "Starting pipeline scheduler...\n";
  resetRunState();
  ExecutionGroup = std::make_unique<ThreadPool::TaskGroup>(
      ThreadPool::get()->makeTaskGroup());

  if (AType == AT_Local) {
    for (const auto *F : Functions) {
      executeTask(
          std::make_shared<FunctionTask>(F, TaskCallback, ClientContext));
    }
  } else {
    for (std::size_t SCCIndex = 0; SCCIndex < SCCs.size(); ++SCCIndex) {
      if (SCCs[SCCIndex].RemainingScheduleDeps != 0)
        continue;
      executeTask(std::make_shared<SCCFunctionTask>(
          static_cast<int>(SCCIndex),
          getOrderedSCCFunctions(static_cast<int>(SCCIndex)), TaskCallback,
          ClientContext));
    }
  }

  waitTask();

  if (ExecutionGroup) {
    try {
      ExecutionGroup->wait();
    } catch (...) {
      recordTaskFailure(std::current_exception());
    }
    ExecutionGroup.reset();
  }

  if (std::exception_ptr Failure = getTaskFailure())
    std::rethrow_exception(Failure);

  llvm::outs() << "\nPipeline scheduler completed!\n";
}

void PipelineScheduler::executeTask(std::shared_ptr<Task> T) {
  assert(ExecutionGroup && "scheduler execution group must be initialized");
  const lotus::CancellationToken Token = ExecutionCancellation.token();
  OutstandingTaskCount.fetch_add(1, std::memory_order_relaxed);
  try {
    ExecutionGroup->run(Token, [T = std::move(T), this, Token]() mutable {
      ActiveTaskCount.fetch_add(1, std::memory_order_relaxed);
      if (Token.isCancelled()) {
        finishTask(std::move(T));
        return;
      }

      try {
        T->run();
      } catch (...) {
        recordTaskFailure(std::current_exception());
        ExecutionCancellation.cancel();
        ThreadPool::get()->cancelPendingTasks();
        finishTask(std::move(T));
        throw;
      }
      finishTask(std::move(T));
    });
  } catch (...) {
    OutstandingTaskCount.fetch_sub(1, std::memory_order_relaxed);
    throw;
  }
}

void PipelineScheduler::waitTask() {
  const std::size_t NumAllTasks =
      (AType == AT_Local) ? Functions.size() : SCCs.size();
  std::size_t NumUnfinishedTasks = NumAllTasks;
  std::size_t NumGCTasks = 0;
  const auto WaitTimeout = std::chrono::milliseconds(
      TaskTimeout <= 0 ? 1LL : static_cast<long long>(TaskTimeout) * 1000LL);
  std::chrono::steady_clock::time_point QueuedIdleSince;
  bool TrackingQueuedIdle = false;
  auto CancelOutstandingWork = [this]() {
    ExecutionCancellation.cancel();
    ThreadPool::get()->cancelPendingTasks();
  };

  std::vector<std::shared_ptr<Task>> LocalBatch;
  LocalBatch.reserve(64);
  bool Aborted = false;

  while ((NumUnfinishedTasks || NumGCTasks) && !Aborted) {
    LLVM_DEBUG(dbgs() << "[PipelineScheduler] Unfinished tasks: "
                      << NumUnfinishedTasks << "\n");

    LocalBatch.clear();
    {
      std::unique_lock<std::mutex> Lock(FTVecMutex);
      auto RemainingWait = WaitTimeout;
      if (FinishedTaskVec.empty()) {
        const auto Active = ActiveTaskCount.load(std::memory_order_relaxed);
        const auto Outstanding =
            OutstandingTaskCount.load(std::memory_order_relaxed);
        if (Outstanding != 0 && Active == 0) {
          const auto Now = std::chrono::steady_clock::now();
          if (!TrackingQueuedIdle) {
            QueuedIdleSince = Now;
            TrackingQueuedIdle = true;
          } else {
            const auto Elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    Now - QueuedIdleSince);
            if (Elapsed >= WaitTimeout) {
              Prog.showProgress(1);
              CancelOutstandingWork();
              recordTaskFailure(std::make_exception_ptr(SchedulerTimeoutError(
                  "PipelineScheduler timed out waiting for queued tasks to "
                  "start")));
              errs() << "\nError: Timeout waiting for queued tasks to start; "
                        "cancelling outstanding work.\n";
              break;
            }
            RemainingWait = WaitTimeout - Elapsed;
          }
        } else if (Active != 0) {
          TrackingQueuedIdle = false;
        }
      }

      FTVecCond.wait_for(Lock, RemainingWait,
                         [this] { return !FinishedTaskVec.empty(); });

      if (FinishedTaskVec.empty()) {
        const auto Active = ActiveTaskCount.load(std::memory_order_relaxed);
        const auto Outstanding =
            OutstandingTaskCount.load(std::memory_order_relaxed);
        if (Active != 0) {
          TrackingQueuedIdle = false;
          continue;
        }
        if (Outstanding != 0)
          continue;
        Prog.showProgress(1);
        CancelOutstandingWork();
        recordTaskFailure(std::make_exception_ptr(SchedulerTimeoutError(
            "PipelineScheduler timed out waiting for tasks")));
        errs() << "\nError: Timeout waiting for tasks; cancelling "
                  "outstanding work.\n";
        break;
      }

      LocalBatch.swap(FinishedTaskVec);
      FinishedTaskCountForDump.store(0, std::memory_order_relaxed);
      TrackingQueuedIdle = false;
    }

    bool CompletedAnalysisTask = false;
    for (auto &T : LocalBatch) {
      if (isa<GCTask>(T.get())) {
        assert(NumGCTasks != 0 && "GC task accounting underflow");
        --NumGCTasks;
        if (HasTaskFailure.load(std::memory_order_acquire)) {
          CancelOutstandingWork();
          Aborted = true;
          break;
        }
        continue;
      }

      assert(NumUnfinishedTasks != 0 && "task accounting underflow");
      --NumUnfinishedTasks;
      CompletedAnalysisTask = true;

      if (HasTaskFailure.load(std::memory_order_acquire)) {
        CancelOutstandingWork();
        Aborted = true;
        break;
      }

      if (AType == AT_Local) {
        if (auto *FTask = dyn_cast<FunctionTask>(T.get()))
          maybeReleaseFunction(FTask->getFunction(), NumGCTasks);
      } else if (auto *SCCTask = dyn_cast<SCCFunctionTask>(T.get())) {
        NumGCTasks += postProcessSCCFunctionTask(SCCTask->getSCCIndex());
      }

      if (HasTaskFailure.load(std::memory_order_acquire)) {
        CancelOutstandingWork();
        Aborted = true;
        break;
      }
    }

    if (!Aborted && CompletedAnalysisTask) {
      if (NumAllTasks != 0)
        Prog.showProgress(static_cast<float>(NumAllTasks - NumUnfinishedTasks) /
                          static_cast<float>(NumAllTasks));
      else
        Prog.showProgress(1);
    }
  }

  if (HasTaskFailure.load(std::memory_order_acquire))
    CancelOutstandingWork();

  if (!HasTaskFailure.load(std::memory_order_acquire) && EnableGC &&
      GCCallback && !FunctionToRelease.empty()) {
    GCTask TrailingGC(std::move(FunctionToRelease), GCCallback, ClientContext);
    TrailingGC.run();
    FunctionToRelease.clear();
    PendingReleaseCountForDump.store(0, std::memory_order_relaxed);
  }

  llvm::outs() << "\n";
}

std::size_t PipelineScheduler::postProcessSCCFunctionTask(int SCCIndex) {
  auto &Current = SCCs[static_cast<std::size_t>(SCCIndex)];
  std::size_t NumGCTasksAdded = 0;

  Current.Executed = true;

  if (AType == AT_BottomUp) {
    for (int CallerSCC : Current.Callers) {
      auto &Caller = SCCs[CallerSCC];
      assert(Caller.RemainingScheduleDeps != 0 &&
             "bottom-up dependency underflow");
      --Caller.RemainingScheduleDeps;
      if (Caller.RemainingScheduleDeps == 0) {
        executeTask(std::make_shared<SCCFunctionTask>(
            CallerSCC, getOrderedSCCFunctions(CallerSCC), TaskCallback,
            ClientContext));
      }
    }
  } else if (AType == AT_TopDown) {
    for (int CalleeSCC : Current.Callees) {
      auto &Callee = SCCs[CalleeSCC];
      assert(Callee.RemainingScheduleDeps != 0 &&
             "top-down dependency underflow");
      --Callee.RemainingScheduleDeps;
      if (Callee.RemainingScheduleDeps == 0) {
        executeTask(std::make_shared<SCCFunctionTask>(
            CalleeSCC, getOrderedSCCFunctions(CalleeSCC), TaskCallback,
            ClientContext));
      }
    }
  }

  if (EnableGC && GCCallback) {
    if (Current.RemainingGCDeps == 0)
      maybeReleaseSCC(SCCIndex, NumGCTasksAdded);

    if (AType == AT_BottomUp) {
      for (int CalleeSCC : Current.Callees) {
        auto &Callee = SCCs[CalleeSCC];
        assert(Callee.RemainingGCDeps != 0 && "GC dependency underflow");
        --Callee.RemainingGCDeps;
        if (Callee.RemainingGCDeps == 0 && Callee.Executed)
          maybeReleaseSCC(CalleeSCC, NumGCTasksAdded);
      }
    } else if (AType == AT_TopDown) {
      for (int CallerSCC : Current.Callers) {
        auto &Caller = SCCs[CallerSCC];
        assert(Caller.RemainingGCDeps != 0 && "GC dependency underflow");
        --Caller.RemainingGCDeps;
        if (Caller.RemainingGCDeps == 0 && Caller.Executed)
          maybeReleaseSCC(CallerSCC, NumGCTasksAdded);
      }
    }
  }

  return NumGCTasksAdded;
}

void PipelineScheduler::buildFunctionGraph() {
  for (std::size_t CallerIndex = 0; CallerIndex < Functions.size();
       ++CallerIndex) {
    const Function *Caller = Functions[CallerIndex];
    CallGraphNode *CallerNode = CG[const_cast<Function *>(Caller)];
    if (!CallerNode)
      continue;

    auto &Callees = FunctionCalleeIndexVec[CallerIndex];
    for (auto &CallRecord : *CallerNode) {
      Function *Callee = CallRecord.second->getFunction();
      if (!shouldAnalyzeFunction(Callee))
        continue;

      auto CalleeIt = FunctionIndexMap.find(Callee);
      if (CalleeIt == FunctionIndexMap.end())
        continue;

      Callees.push_back(CalleeIt->second);
    }
    if (Callees.size() > 1) {
      std::sort(Callees.begin(), Callees.end());
      Callees.erase(std::unique(Callees.begin(), Callees.end()), Callees.end());
    }
  }
}

void PipelineScheduler::computeSCCs() {
  const std::size_t NumFns = Functions.size();
  SCCs.clear();
  SCCs.reserve(NumFns);
  FunctionToSCC.assign(NumFns, -1);

  std::vector<int> Indices(NumFns, -1);
  std::vector<int> LowLinks(NumFns, -1);
  std::vector<int> Stack;
  Stack.reserve(NumFns);
  std::vector<std::uint8_t> OnStack(NumFns, 0);
  int NextIndex = 0;

  auto FunctionOrder = [this](int LHS, int RHS) {
    const Function *LF = Functions[static_cast<std::size_t>(LHS)];
    const Function *RF = Functions[static_cast<std::size_t>(RHS)];
    if (LF->hasName() != RF->hasName())
      return LF->hasName() && !RF->hasName();
    if (LF->hasName() && RF->hasName() && LF->getName() != RF->getName()) {
      return LF->getName() < RF->getName();
    }
    return LHS < RHS;
  };

  // Iterative Tarjan avoids std::function overhead and stack overflow on deep
  // call graphs.
  struct Frame {
    int Node;
    std::size_t EdgeIdx;
  };
  std::vector<Frame> DFSStack;
  DFSStack.reserve(NumFns);

  for (std::size_t FunctionIndex = 0; FunctionIndex < NumFns; ++FunctionIndex) {
    const int Start = static_cast<int>(FunctionIndex);
    if (Indices[FunctionIndex] != -1)
      continue;

    Indices[FunctionIndex] = NextIndex;
    LowLinks[FunctionIndex] = NextIndex;
    ++NextIndex;
    Stack.push_back(Start);
    OnStack[FunctionIndex] = 1;
    DFSStack.push_back(Frame{Start, 0});

    while (!DFSStack.empty()) {
      auto &F = DFSStack.back();
      const int V = F.Node;
      const auto &Callees = FunctionCalleeIndexVec[static_cast<std::size_t>(V)];
      if (F.EdgeIdx < Callees.size()) {
        const int W = Callees[F.EdgeIdx++];
        if (Indices[W] == -1) {
          Indices[W] = NextIndex;
          LowLinks[W] = NextIndex;
          ++NextIndex;
          Stack.push_back(W);
          OnStack[W] = 1;
          DFSStack.push_back(Frame{W, 0});
        } else if (OnStack[W]) {
          if (Indices[W] < LowLinks[V])
            LowLinks[V] = Indices[W];
        }
      } else {
        DFSStack.pop_back();
        if (LowLinks[V] == Indices[V]) {
          SCCNode Node;
          const int SCCIndex = static_cast<int>(SCCs.size());
          while (true) {
            const int W = Stack.back();
            Stack.pop_back();
            OnStack[W] = 0;
            Node.Members.push_back(W);
            FunctionToSCC[static_cast<std::size_t>(W)] = SCCIndex;
            if (W == V)
              break;
          }
          if (Node.Members.size() > 1)
            std::sort(Node.Members.begin(), Node.Members.end(), FunctionOrder);
          SCCs.push_back(std::move(Node));
        }
        if (!DFSStack.empty()) {
          const int Parent = DFSStack.back().Node;
          if (LowLinks[V] < LowLinks[Parent])
            LowLinks[Parent] = LowLinks[V];
        }
      }
    }
  }
}

void PipelineScheduler::buildSCCDAG() {
  const std::size_t NumSCCs = SCCs.size();
  std::vector<int> LastSeen(NumSCCs, -1);
  std::vector<std::size_t> CallerCounts(NumSCCs, 0);

  for (std::size_t SCCIndex = 0; SCCIndex < NumSCCs; ++SCCIndex) {
    auto &Node = SCCs[SCCIndex];
    Node.Callees.clear();
    Node.Callers.clear();
    const int CallerSCC = static_cast<int>(SCCIndex);
    for (int FnIdx : Node.Members) {
      for (int CalleeIndex :
           FunctionCalleeIndexVec[static_cast<std::size_t>(FnIdx)]) {
        const int CalleeSCC =
            FunctionToSCC[static_cast<std::size_t>(CalleeIndex)];
        if (CallerSCC == CalleeSCC)
          continue;
        if (LastSeen[static_cast<std::size_t>(CalleeSCC)] != CallerSCC) {
          LastSeen[static_cast<std::size_t>(CalleeSCC)] = CallerSCC;
          Node.Callees.push_back(CalleeSCC);
          ++CallerCounts[static_cast<std::size_t>(CalleeSCC)];
        }
      }
    }
    if (Node.Callees.size() > 1)
      std::sort(Node.Callees.begin(), Node.Callees.end());
  }

  for (std::size_t SCCIndex = 0; SCCIndex < NumSCCs; ++SCCIndex)
    SCCs[SCCIndex].Callers.reserve(CallerCounts[SCCIndex]);
  for (std::size_t SCCIndex = 0; SCCIndex < NumSCCs; ++SCCIndex) {
    const int CallerSCC = static_cast<int>(SCCIndex);
    for (int CalleeSCC : SCCs[SCCIndex].Callees)
      SCCs[static_cast<std::size_t>(CalleeSCC)].Callers.push_back(CallerSCC);
  }

  resetSCCRunCounters();
}

void PipelineScheduler::resetSCCRunCounters() {
  for (auto &Node : SCCs) {
    Node.RemainingGCDeps = static_cast<unsigned>(
        (AType == AT_BottomUp) ? Node.Callers.size() : Node.Callees.size());
    Node.RemainingScheduleDeps = static_cast<unsigned>(
        (AType == AT_BottomUp) ? Node.Callees.size() : Node.Callers.size());
    Node.Executed = false;
  }
}

std::vector<const Function *>
PipelineScheduler::getOrderedSCCFunctions(int SCCIndex) const {
  const auto &Members = SCCs[static_cast<std::size_t>(SCCIndex)].Members;
  std::vector<const Function *> OrderedFunctions;
  OrderedFunctions.reserve(Members.size());
  for (int FunctionIndex : Members)
    OrderedFunctions.push_back(
        Functions[static_cast<std::size_t>(FunctionIndex)]);
  return OrderedFunctions;
}

void PipelineScheduler::maybeReleaseSCC(int SCCIndex,
                                        std::size_t &NumGCTasksAdded) {
  for (int FunctionIndex : SCCs[static_cast<std::size_t>(SCCIndex)].Members)
    FunctionToRelease.push_back(
        Functions[static_cast<std::size_t>(FunctionIndex)]);

  PendingReleaseCountForDump.store(
      static_cast<std::uint32_t>(FunctionToRelease.size()),
      std::memory_order_relaxed);
  if (FunctionToRelease.size() >= GCBatchSize)
    scheduleGCBatch(NumGCTasksAdded);
}

void PipelineScheduler::maybeReleaseFunction(
    const Function *F, std::size_t &NumGCTasksAdded) {
  FunctionToRelease.push_back(F);
  PendingReleaseCountForDump.store(
      static_cast<std::uint32_t>(FunctionToRelease.size()),
      std::memory_order_relaxed);
  if (FunctionToRelease.size() >= GCBatchSize)
    scheduleGCBatch(NumGCTasksAdded);
}

void PipelineScheduler::scheduleGCBatch(std::size_t &NumGCTasksAdded) {
  if (FunctionToRelease.empty())
    return;

  std::vector<const Function *> Batch;
  Batch.swap(FunctionToRelease);
  FunctionToRelease.reserve(GCBatchSize);
  executeTask(
      std::make_shared<GCTask>(std::move(Batch), GCCallback, ClientContext));
  PendingReleaseCountForDump.store(0, std::memory_order_relaxed);
  ++NumGCTasksAdded;
}

void PipelineScheduler::dumpStatus() {
  char Buffer[192];
  char *Out = Buffer;
  const char *End = Buffer + sizeof(Buffer);

  Out = appendLiteral(Out, End, "\n[PipelineScheduler Status]\n");
  Out = appendLiteral(Out, End, "  Finished tasks in queue: ");
  Out = appendUnsigned(
      Out, End,
      FinishedTaskCountForDump.load(std::memory_order_relaxed));
  Out = appendLiteral(Out, End, "\n  Functions to release: ");
  Out = appendUnsigned(
      Out, End,
      PendingReleaseCountForDump.load(std::memory_order_relaxed));
  Out = appendLiteral(Out, End, "\n  SCCs tracked: ");
  Out = appendUnsigned(Out, End,
                       SCCCountForDump.load(std::memory_order_relaxed));
  Out = appendLiteral(Out, End, "\n");

  writeStatusLine(Buffer, static_cast<std::size_t>(Out - Buffer));
}
