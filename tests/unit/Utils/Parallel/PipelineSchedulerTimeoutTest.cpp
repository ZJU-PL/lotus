#include "Utils/Parallel/Cancellation.h"
#include "Utils/Parallel/Scheduler/Task.h"
#include "Utils/Parallel/ThreadPool.h"
#include "Utils/Platform/ProgressBar.h"

#include "TestUtils/LLVMHelpers.h"

#include <memory>
#include <string>

#include <llvm/IR/LLVMContext.h>

#define private public
#include "Utils/Parallel/Scheduler/PipelineScheduler.h"
#undef private

#include <gtest/gtest.h>

namespace {

TEST(PipelineSchedulerTimeoutTest, WaitTaskReportsTimeout) {
  static constexpr const char *IR = R"IR(
    define void @root() {
    entry:
      ret void
    }
  )IR";

  llvm::LLVMContext Ctx;
  auto M =
      lotus::unittest::parseAssembly(Ctx, IR, "PipelineSchedulerTimeoutTest");
  ASSERT_TRUE(M);

  llvm::CallGraph CG(*M);
  PipelineScheduler Scheduler(*M, CG, PipelineScheduler::AT_Local);
  Scheduler.setTaskTimeout(0);

  Scheduler.waitTask();
  ASSERT_TRUE(Scheduler.getTaskFailure());

  try {
    std::rethrow_exception(Scheduler.getTaskFailure());
    FAIL() << "waitTask() should report a timeout";
  } catch (const std::runtime_error &Err) {
    EXPECT_NE(std::string(Err.what()).find("timed out"), std::string::npos);
  }
}

} // namespace
