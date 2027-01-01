#include "visual_control_delivery.h"
#include <array>
#include <chrono>
#include <cstddef>
#include <utility>

namespace mmltk::controller::browser {
/// Bound outstanding logical work to one browser generation with a single consumer and concurrent
/// producers.
struct VisualControlDelivery::Queue final {
  /// Keep one reserved work item together with its loss policy and publication flag.
  struct Entry {
    /// Move-only callable transferred from the producer to the delivery thread.
    Work work;
    /// Policy deciding whether work failure invalidates the generation.
    contracts::reflection::EventDelivery delivery{};
    /// Release a fully written slot to the consumer through this atomic flag.
    std::atomic<bool> ready{};
  };

  /// Bind the new empty ring to its peer identity.
  explicit Queue(std::uint64_t owner) : generation(owner) {}

  /// Immutable peer identity used to reject work from replaced queues.
  const std::uint64_t generation;
  /// Reusable slots holding pending control events independently of graphics buffers.
  std::array<Entry, 64> entries{};
  /// Next consumer position, advanced after a slot is released for reuse.
  std::atomic<std::size_t> head{};
  /// Next producer reservation. A reserved slot may still be waiting for its work to become ready.
  std::atomic<std::size_t> tail{};
};

VisualControlDelivery::VisualControlDelivery(Publish publish, Close continuity)
    : publish_(std::move(publish)),
      continuity_(std::move(continuity)),
      worker_([this](std::stop_token stop) { Run(stop); }) {
}

VisualControlDelivery::~VisualControlDelivery() {
  worker_.request_stop();
  Wake();
}

std::uint64_t VisualControlDelivery::peer() const noexcept {
  const auto queue = queue_.load(std::memory_order_acquire);
  return queue ? queue->generation : 0U;
}

void VisualControlDelivery::BeginPeer(std::uint64_t generation) {
  queue_.store(std::make_shared<Queue>(generation), std::memory_order_release);
  Wake();
}

void VisualControlDelivery::EndPeer() noexcept {
  queue_.store({}, std::memory_order_release);
  Wake();
}

void VisualControlDelivery::PublishEvent(std::uint64_t generation, SystemEvent event) {
  publish_(generation, std::move(event));
}

bool VisualControlDelivery::ObserveTelemetry(std::uint64_t interval) noexcept {
  const auto now =
      static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
  auto previous = last_telemetry_.load(std::memory_order_relaxed);
  return now >= previous && now - previous >= interval &&
         last_telemetry_.compare_exchange_strong(previous, now, std::memory_order_relaxed);
}

void VisualControlDelivery::LoseContinuity(std::uint64_t generation) noexcept {
  if (!generation)
    return;
  auto previous = lost_.load(std::memory_order_relaxed);
  while (previous < generation &&
         !lost_.compare_exchange_weak(previous, generation, std::memory_order_release,
                                      std::memory_order_relaxed)) {
  }
  Wake();
}

void VisualControlDelivery::Submit(std::uint64_t generation,
                                   contracts::reflection::EventDelivery delivery,
                                   Work work) noexcept {
  const auto queue = queue_.load(std::memory_order_acquire);
  if (!queue || queue->generation != generation)
    return;
  auto position = queue->tail.load(std::memory_order_relaxed);
  for (;;) {
    const auto head = queue->head.load(std::memory_order_acquire);
    if (position < head) {
      position = queue->tail.load(std::memory_order_relaxed);
      continue;
    }
    if (position - head >= queue->entries.size()) {
      if (event_is_essential(delivery))
        LoseContinuity(generation);
      return;
    }
    if (queue->tail.compare_exchange_weak(position, position + 1, std::memory_order_relaxed))
      break;
  }
  auto& slot = queue->entries[position % queue->entries.size()];
  slot.work = std::move(work);
  slot.delivery = delivery;
  slot.ready.store(true, std::memory_order_release);
  Wake();
}

void VisualControlDelivery::Wake() noexcept {
  wake_.fetch_add(1, std::memory_order_release);
  wake_.notify_one();
}

void VisualControlDelivery::Run(std::stop_token stop) noexcept {
  std::uint64_t invalidated = 0U;
  for (;;) {
    const auto epoch = wake_.load(std::memory_order_acquire);
    const auto queue = queue_.load(std::memory_order_acquire);
    Work next;
    contracts::reflection::EventDelivery delivery{};
    if (queue) {
      const auto position = queue->head.load(std::memory_order_relaxed);
      auto& slot = queue->entries[position % queue->entries.size()];
      if (slot.ready.load(std::memory_order_acquire)) {
        next = std::move(slot.work);
        delivery = slot.delivery;
        slot.ready.store(false, std::memory_order_relaxed);
        queue->head.store(position + 1, std::memory_order_release);
      }
    }
    if (auto lost = lost_.exchange(0U, std::memory_order_acq_rel)) {
      if (lost > invalidated)
        invalidated = lost;
      try {
        continuity_(lost);
      } catch (...) {
      }
    }
    if (next) {
      if (queue->generation > invalidated && queue->generation == peer()) {
        try {
          next();
        } catch (...) {
          if (event_is_essential(delivery))
            LoseContinuity(queue->generation);
        }
      }
    } else if (stop.stop_requested())
      return;
    else
      wake_.wait(epoch, std::memory_order_acquire);
  }
}
}  // namespace mmltk::controller::browser
