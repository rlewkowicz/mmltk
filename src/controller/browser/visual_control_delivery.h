#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <thread>
#include "client_record.h"
#include "controller/contracts/application_boundary.h"

namespace mmltk::controller::browser {
/// Require continuity for every declared delivery policy except transient events.
[[nodiscard]] constexpr bool event_is_essential(
    contracts::reflection::EventDelivery delivery) noexcept {
  return delivery != contracts::reflection::EventDelivery::Transient;
}

/// Move visual control encoding and publication onto one consumer. Frame readiness and graphics
/// ownership stay with the producer.
class VisualControlDelivery final {
public:
  /// Transfer a single potentially throwing operation into a queue slot.
  using Work = std::move_only_function<void()>;
  /// Deliver an owned event for a particular peer generation.
  using Publish = std::function<void(std::uint64_t, SystemEvent)>;
  /// Notify the host that a generation can no longer preserve event continuity.
  using Close = std::function<void(std::uint64_t)>;
  /// Retain the delivery and failure callbacks and start the waiting consumer thread.
  VisualControlDelivery(Publish publish, Close continuity);
  /// Request stop and wake the consumer so the thread joins before its dependencies are destroyed.
  ~VisualControlDelivery();
  /// Snapshot the current queue's generation, returning zero when no peer is installed.
  [[nodiscard]] std::uint64_t peer() const noexcept;
  /// Replace the peer queue with 64 empty slots and wake the worker. Use increasing nonzero
  /// generations so earlier losses cannot invalidate new work.
  void BeginPeer(std::uint64_t generation);
  /// Withdraw the current queue and wake the consumer to observe the change.
  void EndPeer() noexcept;
  /// Pass the owned event and its generation directly to the retained publication callback.
  void PublishEvent(std::uint64_t generation, SystemEvent event);
  /// Admit a telemetry update only after the requested steady-clock interval in nanoseconds. All
  /// peers share the last admission time.
  [[nodiscard]] bool ObserveTelemetry(std::uint64_t interval) noexcept;
  /// Record the highest pending nonzero generation with lost continuity and wake the consumer.
  void LoseContinuity(std::uint64_t generation) noexcept;
  /// Reserve work only for a matching peer. Overflow and execution exceptions invalidate that
  /// generation for essential events and drop transient work.
  void Submit(std::uint64_t generation, contracts::reflection::EventDelivery delivery,
              Work work) noexcept;

private:
  struct Queue;
  /// Advance the wake counter before notifying the sleeping worker.
  void Wake() noexcept;
  /// Consume ready work in order, report lost generations and skip obsolete work. Honor stop when
  /// there is no ready operation.
  void Run(std::stop_token stop) noexcept;
  /// Owned destination for generation-scoped publication.
  Publish publish_;
  /// Owned callback invoked by the worker to handle a break in continuity.
  Close continuity_;
  /// Shared active queue retained by in-flight producers and the consumer across replacement.
  std::atomic<std::shared_ptr<Queue>> queue_;
  /// Highest pending loss notification, reset when consumed by the worker.
  std::atomic_uint64_t lost_{};
  /// Atomic change counter used to sleep without missing intervening notifications.
  std::atomic<std::uint64_t> wake_{};
  /// Steady-clock timestamp in nanoseconds of the last admitted telemetry update.
  std::atomic<std::uint64_t> last_telemetry_{};
  /// Sole consumer, joined before queue and callback storage are released.
  std::jthread worker_;
};
}  // namespace mmltk::controller::browser
