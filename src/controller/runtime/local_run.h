#pragma once
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include "common/system/execution_policy.h"
#include <semaphore>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include "controller/contracts/application_boundary.h"

/// Support direct controller operations that run asynchronously under a system owner.
namespace mmltk::controller::direct {
/// Own one cancellable operation at a time, releasing its active slot before delivering its final
/// notification.
class LocalRun final {
public:
  /// Deferred observer action executed on the worker after the operation releases its slot.
  using Notification = std::move_only_function<void()>;
  /// Optional synchronous admission step after worker policy setup and before launch.
  using Prepare = std::move_only_function<void()>;
  /// Perform the job with a stop token and return any deferred completion action.
  using Work = std::move_only_function<Notification(std::stop_token)>;
  /// Handle a work exception while the slot is active and return an optional notification to
  /// deliver after release.
  using Failure = std::move_only_function<Notification(std::exception_ptr)>;

  /// Move the callbacks and optional thread placement into a single launch request.
  struct Job final {
    /// Optional worker execution policy applied before preparation. Setup failures propagate to the
    /// starter.
    std::optional<mmltk::common::system::ExecutionPolicyRequest> policy{};
    /// Owner-side callback that can reject admission by throwing before work begins.
    Prepare prepare{};
    /// Required operation executed by the admitted worker.
    Work work{};
    /// Optional error handler for work exceptions. Exceptions in this handler are contained.
    Failure failure{};
  };

  /// Create an idle owner without a worker or stop state.
  LocalRun() = default;
  /// Request cancellation and join the worker before releasing callback dependencies.
  ~LocalRun() noexcept;
  /// Keep the worker and its current stop state under one owner.
  LocalRun(const LocalRun&) = delete;
  /// Prevent assigning over a live operation.
  LocalRun& operator=(const LocalRun&) = delete;
  /// Join the prior observer and admit one job. Missing work, an active job or a start from the
  /// retained observer throws. Preparation holds the worker mutex and must not reenter it.
  void Start(Job);
  /// Snapshot the published stop source without taking the worker mutex. An idle owner returns a
  /// source without stop state.
  [[nodiscard]] std::stop_source CurrentStopSource() const noexcept;

  /// Apply the transition under the owner lock and request stop outside both locks. An optional
  /// generation key permits reporting same-run settlement. Capture the published stop source
  /// atomically because Start can already hold the worker mutex.
  template <class Transition, class Observe, class Generation = std::nullptr_t>
  [[nodiscard]] auto Cancel(std::mutex& owner, Transition transition, Observe observe,
                            Generation generation = nullptr) const {
    std::unique_lock lock(owner);
    auto source = CurrentStopSource();
    if (!transition(source.stop_possible()))
      return observe();
    auto reply = observe();
    lock.unlock();
    static_cast<void>(source.request_stop());
    if constexpr (!std::is_same_v<Generation, std::nullptr_t>) {
      lock.lock();
      auto current = observe();
      if (std::invoke(generation, current) == std::invoke(generation, reply))
        return current;
    }
    return reply;
  }

  /// Request cooperative cancellation and return true only for the first successful request.
  [[nodiscard]] bool Stop() noexcept;
  /// Sample whether work remains active. A completion observer may still be running afterward.
  [[nodiscard]] bool active() const noexcept;
  /// Request cancellation and join outside the mutex. Calls from the worker skip the self-join.
  void StopAndJoin() noexcept;

private:
  /// Coordinate a single launch attempt, its worker policy and published cancellation state.
  struct RunControl final {
    /// Signal completion of requested worker placement to the launching thread.
    std::binary_semaphore initialized{0};
    /// Capture placement failure for propagation before the job can start.
    std::exception_ptr startup_failure;
    /// Release the candidate worker after admission succeeds or is abandoned.
    std::binary_semaphore ready{0};
    /// Distinguish an admitted operation from an unlaunched worker released for cleanup.
    std::atomic_bool launch = false;
    /// Cancellation handle published before the caller's preparation callback runs.
    std::stop_source stop{std::nostopstate};
  };

  /// Clear the active slot only if it still belongs to the completing operation.
  void Finish(const std::shared_ptr<RunControl>&) noexcept;
  /// Atomically published launch state used to signal stop without entering the worker mutex.
  std::atomic<std::shared_ptr<RunControl>> current_;
  /// Serialize worker replacement and active-state transitions.
  mutable std::mutex mutex_;
  /// Joinable execution thread retained through deferred observer delivery.
  std::jthread worker_;
  /// Protected indication that a job has started and has yet to release its slot.
  bool active_ = false;
};

/// Build an event only for a bound sink and contain exceptions from construction or delivery.
template <class Sink, class Factory>
void PublishLazyNoexcept(const Sink& sink, Factory factory) noexcept {
  if (!sink)
    return;
  try {
    sink(factory());
  } catch (...) {
  }
}

/// Accumulate validation failures from concurrent progress reporters for inspection after they
/// join.
class ProgressValidation final {
public:
  /// Return whether this update is valid and remember any rejection across later successful
  /// reports.
  [[nodiscard]] bool Accept(const auto& update) noexcept {
    if (update.valid())
      return true;
    invalid_.store(true, std::memory_order_relaxed);
    return false;
  }

  /// Read the sticky rejection flag after all reporters have finished.
  [[nodiscard]] bool invalid() const noexcept { return invalid_.load(std::memory_order_relaxed); }

private:
  /// Relaxed atomic flag that records at least one malformed report.
  std::atomic_bool invalid_{};
};

/// Capture an event by value for delivery after operation release. Keep the borrowed sink alive
/// until the worker joins.
template <class Event>
[[nodiscard]] LocalRun::Notification DeferredEvent(SystemEventSink<Event>& sink,
                                                   std::type_identity_t<Event> event) {
  if (!sink)
    return {};
  return [&sink, event = std::move(event)]() mutable noexcept {
    PublishLazyNoexcept(sink, [&] { return std::move(event); });
  };
}
}  // namespace mmltk::controller::direct
