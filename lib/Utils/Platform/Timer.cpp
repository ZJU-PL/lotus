#include "Utils/Platform/Timer.h"

// Suspends the timer, recording the suspend time.
void Timer::suspend() {
  if (!Suspended) {
    SuspendStartTime = Clock::now();
    Suspended = true;
  }
}

// Resumes the timer, adding suspend time to total.
void Timer::resume() {
  if (Suspended) {
    const TimePoint CurrTime = Clock::now();
    const DurationT Delta = CurrTime - SuspendStartTime;
    SuspendDuration += Delta;
    if (HasFiniteDeadline) {
      Deadline += Delta;
    }
    Suspended = false;
  }
}

// Slow path invoked once every (Steps + 1) calls when StepsCounter reaches 0.
bool Timer::checkTimeOutSlow() {
  StepsCounter = Steps;

  if (!Suspended && HasFiniteDeadline) {
    return Clock::now() > Deadline;
  }

  const TimePoint Ref = Suspended ? SuspendStartTime : Clock::now();
  const double ActiveElapsed =
      std::chrono::duration<double>(Ref - StartTime - SuspendDuration).count();
  return ActiveElapsed > Duration;
}

double Timer::remainingSeconds() const {
  const TimePoint Ref = Suspended ? SuspendStartTime : Clock::now();
  const double ActiveElapsed =
      std::chrono::duration<double>(Ref - StartTime - SuspendDuration).count();
  const double Remaining = Duration - ActiveElapsed;
  return Remaining > 0.0 ? Remaining : 0.0;
}

void Timer::checkNow() {
  if (remainingSeconds() <= 0.0) {
    TaskAfterTimeout();
  }
}