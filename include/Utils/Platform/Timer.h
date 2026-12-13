#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <utility>

class Timer {
private:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  using DurationT = Clock::duration;

  double Duration;
  size_t Steps, StepsCounter;
  DurationT SuspendDuration;
  bool Suspended;
  bool HasFiniteDeadline;
  TimePoint StartTime;
  TimePoint SuspendStartTime;
  TimePoint Deadline;

  std::function<void()> TaskAfterTimeout;

  bool checkTimeOutSlow();

public:
  /// The constructor should set the duration \p D of the timer
  /// and the task \p T that should take after timeout happens.
  /// The last parameter \S is an optimization which controls
  /// the frequency you check timeout. For example, if \p S is
  /// set to 5, you will really check timeout once you call
  /// Timer::check() five times.
  template <typename Task>
  Timer(double D, Task T, unsigned S = 0)
      : Duration(D), Steps(S), StepsCounter(S), SuspendDuration(DurationT::zero()),
        Suspended(false), HasFiniteDeadline(false), StartTime(Clock::now()),
        SuspendStartTime(StartTime), Deadline(StartTime),
        TaskAfterTimeout(std::move(T)) {
    constexpr double kMaxSafeSeconds = 1e9; // ~31.7 years; avoids int64 ns overflow
    if (D >= 0.0 && D <= kMaxSafeSeconds) {
      HasFiniteDeadline = true;
      Deadline = StartTime + std::chrono::duration_cast<DurationT>(
                                 std::chrono::duration<double>(D));
    }
  }

  // Suspend/resume timer, the time consumption between suspend() and resume()
  // shall be ignored
  void suspend();
  void resume();

  // return true if time out exists
  bool isTimeOut() {
    if (StepsCounter != 0) {
      --StepsCounter;
      return false;
    }
    return checkTimeOutSlow();
  }

  // Remaining wall-clock seconds before timeout (0.0 if already expired).
  double remainingSeconds() const;

  // Check timeout and perform the corresponding actions
  void check() {
    if (StepsCounter != 0) {
      --StepsCounter;
      return;
    }
    if (checkTimeOutSlow()) {
      TaskAfterTimeout();
    }
  }

  // Immediately check timeout bypassing step throttling.
  void checkNow();
};
