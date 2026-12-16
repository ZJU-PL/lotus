#include "Utils/Parallel/Scheduler/PipelineScheduler.h"

#include "TestUtils/LLVMHelpers.h"

#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <llvm/IR/LLVMContext.h>
#include <llvm/Support/CommandLine.h>
#include <gtest/gtest.h>

namespace {

TEST(PipelineSchedulerHarnessTest, BottomUpStillSchedulesAllFunctions) {
  static constexpr const char *IR = R"IR(
    define void @leaf() {
    entry:
      ret void
    }

    define void @mid() {
    entry:
      call void @leaf()
      ret void
    }

    define void @root() {
    entry:
      call void @mid()
      ret void
    }
  )IR";

  llvm::LLVMContext Ctx;
  auto M =
      lotus::unittest::parseAssembly(Ctx, IR, "PipelineSchedulerHarnessTest");
  ASSERT_TRUE(M);

  llvm::CallGraph CG(*M);
  PipelineScheduler Scheduler(*M, CG, PipelineScheduler::AT_BottomUp);

  std::vector<std::string> visited;
  Scheduler.setTaskCallback([&](const llvm::Function *F) {
    visited.push_back(F->getName().str());
  });

  Scheduler.run();

  ASSERT_EQ(visited.size(), 3u);
  EXPECT_EQ(visited[0], "leaf");
  EXPECT_EQ(visited[1], "mid");
  EXPECT_EQ(visited[2], "root");
}

TEST(PipelineSchedulerHarnessTest,
     TopDownGarbageCollectionWaitsForCalleeExecution) {
  ThreadPool *pool = ThreadPool::get();
  if (!pool->hasWorkers())
    GTEST_SKIP() << "This regression requires worker threads.";

  static constexpr const char *IR = R"IR(
    define void @root() {
    entry:
      call void @mid()
      ret void
    }

    define void @mid() {
    entry:
      call void @leaf()
      ret void
    }

    define void @leaf() {
    entry:
      ret void
    }
  )IR";

  llvm::LLVMContext Ctx;
  auto M =
      lotus::unittest::parseAssembly(Ctx, IR, "PipelineSchedulerHarnessTest");
  ASSERT_TRUE(M);

  llvm::CallGraph CG(*M);
  PipelineScheduler Scheduler(*M, CG, PipelineScheduler::AT_TopDown);
  Scheduler.setGCBatchSize(1);

  std::mutex StateMutex;
  std::set<std::string> Executed;
  std::set<std::string> Released;

  Scheduler.setTaskCallback([&](const llvm::Function *F) {
    std::lock_guard<std::mutex> Lock(StateMutex);
    Executed.insert(F->getName().str());
  });
  Scheduler.setGCCallback([&](const llvm::Function *F) {
    std::lock_guard<std::mutex> Lock(StateMutex);
    const std::string Name = F->getName().str();
    EXPECT_TRUE(Executed.count(Name));
    if (Name == "root")
      EXPECT_TRUE(Executed.count("mid"));
    if (Name == "mid")
      EXPECT_TRUE(Executed.count("leaf"));
    Released.insert(Name);
  });

  Scheduler.run();
  EXPECT_EQ(Released, (std::set<std::string>{"root", "mid", "leaf"}));
}

TEST(PipelineSchedulerHarnessTest, QueuedTasksTimeoutWhenWorkersNeverFreeUp) {
  ThreadPool *pool = ThreadPool::get();
  if (pool->workerCount() < 2)
    GTEST_SKIP() << "This regression requires at least two worker threads.";

  static constexpr const char *IR = R"IR(
    define void @leaf() {
    entry:
      ret void
    }

    define void @mid() {
    entry:
      call void @leaf()
      ret void
    }

    define void @root() {
    entry:
      call void @mid()
      ret void
    }
  )IR";

  llvm::LLVMContext Ctx;
  auto M =
      lotus::unittest::parseAssembly(Ctx, IR, "PipelineSchedulerHarnessTest");
  ASSERT_TRUE(M);

  llvm::CallGraph CG(*M);
  PipelineScheduler Scheduler(*M, CG, PipelineScheduler::AT_Local);
  Scheduler.setTaskTimeout(0);
  Scheduler.setTaskCallback([](const llvm::Function *) {});

  std::promise<void> ReleaseWorkers;
  auto ReleaseFuture = ReleaseWorkers.get_future().share();
  std::promise<void> AllBlocked;
  std::atomic<unsigned> BlockedWorkers(0);
  auto blocker_group = pool->makeTaskGroup();
  for (unsigned i = 0; i < pool->workerCount(); ++i) {
    blocker_group.run([&]() {
      if (++BlockedWorkers == pool->workerCount())
        AllBlocked.set_value();
      ReleaseFuture.wait();
    });
  }
  AllBlocked.get_future().wait();

  try {
    Scheduler.run();
    ADD_FAILURE() << "scheduler should time out when queued tasks never start";
  } catch (const std::runtime_error &Err) {
    EXPECT_NE(std::string(Err.what()).find("timed out"), std::string::npos);
  }

  ReleaseWorkers.set_value();
  blocker_group.wait();
}

} // namespace
