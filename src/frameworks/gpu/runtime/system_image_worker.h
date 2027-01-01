#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

namespace mmltk::frameworks::gpu {
/// Run wake-driven image cycles and final cleanup on one owned thread.
class SystemImageWorker final {
public:
  /// Process pending work with a token for cooperative shutdown.
  using Cycle = std::function<void(std::stop_token)>;
  /// Receive exceptions from a cycle or final cleanup on the worker thread.
  using FailureSink = std::function<void(std::exception_ptr)>;
  /// Optional final action executed before publishing stopped state.
  using Cleanup = std::function<void()>;
  /// Require a cycle callback and start the worker waiting for notification.
  SystemImageWorker(Cycle, FailureSink, Cleanup = {});
  /// Request cooperative shutdown and let the owned thread join before callback destruction.
  ~SystemImageWorker();
  /// Keep cycle execution assigned to a single worker.
  SystemImageWorker(const SystemImageWorker&) = delete;
  /// Prevent replacement of an active thread and its synchronization state.
  SystemImageWorker& operator=(const SystemImageWorker&) = delete;
  /// Schedule another cycle, coalescing multiple notifications into one pending signal.
  void Wake() noexcept;
  /// Request shutdown once and wake the worker even when idle.
  void RequestStop() noexcept;
  /// Wait from another thread for cleanup to finish. This call does not request shutdown.
  void WaitStopped() noexcept;
  /// Check whether shutdown and cleanup have finished.
  [[nodiscard]] bool stopped() const noexcept;

private:
  /// Consume wakeups until stopped, reporting callback exceptions and running cleanup before
  /// notifying waiters.
  void Run(std::stop_token);
  /// Required work callback invoked for each consumed pending signal.
  Cycle cycle_;
  /// Optional exception recipient disabled if it throws while handling a cycle failure.
  FailureSink failures_;
  /// Final worker-thread callback, skipped when unset.
  Cleanup cleanup_;
  /// Bit indicating at least one unconsumed wakeup.
  static constexpr std::uint8_t kPending = 1U;
  /// Persistent shutdown bit taking precedence over pending work.
  static constexpr std::uint8_t kStopping = 2U;
  /// Atomic pending and shutdown flags shared with notifying threads.
  std::atomic<std::uint8_t> signals_{0U};
  /// Completion flag published after final cleanup.
  std::atomic_bool stopped_{false};
  /// Coordinate wake publication with entry into the condition wait.
  std::mutex wait_mutex_;
  /// Wake the idle worker on pending work or shutdown.
  std::condition_variable wait_ready_;
  /// Joining thread retained until its callbacks and synchronization state are no longer needed.
  std::jthread worker_;
};
}  // namespace mmltk::frameworks::gpu
