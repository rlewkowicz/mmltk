#pragma once
#include "common/types/cancellation_observation.h"
#include <atomic>
#include <exception>
#include <mutex>

namespace mmltk::backend::data::detail {
class CompileExecution;
}

namespace mmltk::backend::data::benchmark_internal {
/// Combines external interruption with asynchronous failure for a session that must outlive
/// progress delivery and execution.
class BenchmarkCompileCancellation final {
public:
  /// Observes the supplied cancellation source without taking ownership.
  explicit BenchmarkCompileCancellation(
      mmltk::common::concurrency::CancellationObservation external = {}) noexcept;
  /// Prevents duplicating the active execution binding and pending failure.
  BenchmarkCompileCancellation(const BenchmarkCompileCancellation&) = delete;
  /// Keeps waiters attached to one stable cancellation owner.
  BenchmarkCompileCancellation& operator=(const BenchmarkCompileCancellation&) = delete;
  /// Requests interruption and wakes the currently bound execution.
  void cancel() noexcept;
  /// Records the first exception and interrupts work even if a previous failure is pending.
  void fail(std::exception_ptr) noexcept;
  /// Rethrows the retained exception outside the binding lock when present.
  void rethrow_failure() const;
  /// Checks either stop source without taking the binding lock during scheduler admission.
  [[nodiscard]] bool cancelled() const noexcept;
  /// Borrows the external cancellation descriptor for readiness waits.
  [[nodiscard]] int descriptor() const noexcept;

  /// Lends one execution target to asynchronous cancellation while the guard lives.
  class ExecutionBinding final {
  public:
    /// Waits for active notifications before detaching the borrowed target without joining worker
    /// threads.
    ~ExecutionBinding();
    /// Prevents two guards from independently detaching the same target.
    ExecutionBinding(const ExecutionBinding&) = delete;
    /// Prevents changing the session responsible for detachment.
    ExecutionBinding& operator=(const ExecutionBinding&) = delete;

  private:
    friend class BenchmarkCompileCancellation;
    /// Rejects a second binding and immediately notifies execution if already cancelled.
    ExecutionBinding(BenchmarkCompileCancellation&, detail::CompileExecution&);
    /// Borrows the session whose lock protects the target through detachment.
    BenchmarkCompileCancellation& owner_;
  };

  /// Binds an existing scheduler until guard destruction, requiring producers to join before
  /// detachment and the scheduler to outlive the guard.
  [[nodiscard]] ExecutionBinding bind_execution(detail::CompileExecution&);

private:
  /// Marks interruption under the binding lock and wakes admission without joining work.
  void cancel_locked() noexcept;
  /// Observes caller cancellation throughout the compile session.
  const mmltk::common::concurrency::CancellationObservation external_;
  /// Latches local interruption for checks made under the scheduler lock.
  std::atomic<bool> internal_{false};
  /// Serializes failure capture and notification with target detachment.
  mutable std::mutex mutex_;
  /// Preserves the first recorded exception across later cancellation requests.
  std::exception_ptr failure_;
  /// Borrows the scheduler only while the scoped binding remains active.
  detail::CompileExecution* execution_ = nullptr;
};
}  // namespace mmltk::backend::data::benchmark_internal
