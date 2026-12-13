#include "Utils/LLVM/RecursiveTimer.h"

// Current depth of nested timers for indentation.
static unsigned DepthOfTimeRecorder = 0;
bool RecursiveTimer::Enabled = true;

// Constructs a timer with a C-string prefix.
RecursiveTimer::RecursiveTimer(const char *PrefixStr) {
  if (!Enabled)
    return;
  Begin = std::chrono::steady_clock::now();
  Prefix = PrefixStr;
  Active = true;
  outs().indent(DepthOfTimeRecorder++ * 4) << Prefix << "...\n";
}

// Constructs a timer with a string prefix.
RecursiveTimer::RecursiveTimer(const std::string &PrefixStr) {
  if (!Enabled)
    return;
  Begin = std::chrono::steady_clock::now();
  Prefix = PrefixStr;
  Active = true;
  outs().indent(DepthOfTimeRecorder++ * 4) << Prefix << "...\n";
}

// Constructs a timer moving from an rvalue string prefix.
RecursiveTimer::RecursiveTimer(std::string &&PrefixStr) {
  if (!Enabled)
    return;
  Begin = std::chrono::steady_clock::now();
  Prefix = std::move(PrefixStr);
  Active = true;
  outs().indent(DepthOfTimeRecorder++ * 4) << Prefix << "...\n";
}

// Destructor prints the elapsed time.
RecursiveTimer::~RecursiveTimer() {
  if (!Active)
    return;
  std::chrono::steady_clock::time_point End = std::chrono::steady_clock::now();
  auto Milli =
      std::chrono::duration_cast<std::chrono::milliseconds>(End - Begin)
          .count();
  auto Time = Milli > 1000 ? Milli / 1000 : Milli;
  const auto *Unit = Milli > 1000 ? "s" : "ms";
  outs().indent(--DepthOfTimeRecorder * 4)
      << Prefix << " takes " << Time << Unit << "!\n";
}

// LLVM pass ID for RecursiveTimerPass.
char RecursiveTimerPass::ID = 0;
