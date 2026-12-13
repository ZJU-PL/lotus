#pragma once

#include <atomic>
#include <memory>
#include <stdexcept>
#include <utility>

namespace lotus {

class TaskCancelledError : public std::runtime_error {
public:
  TaskCancelledError()
      : std::runtime_error("parallel task was cancelled before execution") {}
};

namespace detail {
struct CancellationState {
  // Isolate the frequently polled atomic flag on its own cache line so
  // shared_ptr refcount updates on task submission/completion never false-share
  // with worker threads polling isCancelled().
  alignas(64) std::atomic<bool> Cancelled{false};
};
} // namespace detail

class CancellationToken {
private:
  std::shared_ptr<detail::CancellationState> m_state;

  explicit CancellationToken(std::shared_ptr<detail::CancellationState> State)
      : m_state(std::move(State)) {}

  friend class CancellationSource;

public:
  CancellationToken() = default;

  bool isCancelled() const noexcept {
    return m_state && m_state->Cancelled.load(std::memory_order_acquire);
  }

  explicit operator bool() const noexcept {
    return static_cast<bool>(m_state);
  }
};

class CancellationSource {
private:
  std::shared_ptr<detail::CancellationState> m_state;

public:
  CancellationSource()
      : m_state(std::make_shared<detail::CancellationState>()) {}

  void cancel() const noexcept {
    if (m_state)
      m_state->Cancelled.store(true, std::memory_order_release);
  }

  bool isCancelled() const noexcept {
    return m_state && m_state->Cancelled.load(std::memory_order_acquire);
  }

  CancellationToken token() const { return CancellationToken(m_state); }
};

} // namespace lotus
