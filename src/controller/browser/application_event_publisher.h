#pragma once
#include "src/controller/contracts/application_systems.h"
#include <functional>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include "src/controller/browser/application_materializer.h"
#include "src/controller/presentation/visual_system_types.h"
namespace mmltk::controller::browser {
// Logical events queued by visual workers. Encoding and transport run on the
// consumer; frame readiness and graphics custody never enter this queue.
class VisualControlDelivery final {
public:
 using Work = std::move_only_function<void()>;
 using Publish = std::function<void(std::uint64_t, SystemEvent)>;
 using Close = std::function<void(std::uint64_t)>;
 VisualControlDelivery(Publish publish, Close continuity)
     : publish_(std::move(publish)), continuity_(std::move(continuity)), worker_([this](std::stop_token stop) { Run(stop); }) {}
 [[nodiscard]] std::uint64_t peer() const noexcept {
  const auto queue = queue_.load(std::memory_order_acquire);
  return queue ? queue->generation : 0U;
 }
 void EndPeer() noexcept {
  queue_.store({}, std::memory_order_release);
  Wake();
 }
 void BeginPeer(std::uint64_t generation) {
  queue_.store(std::make_shared<Queue>(generation), std::memory_order_release);
  Wake();
 }
 void PublishEvent(std::uint64_t generation, SystemEvent event) { publish_(generation, std::move(event)); }
 ~VisualControlDelivery() {
  worker_.request_stop();
  Wake();
 }
 [[nodiscard]] bool ObserveTelemetry(std::uint64_t interval) noexcept {
  const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
  auto previous = last_telemetry_.load(std::memory_order_relaxed);
  return now >= previous && now - previous >= interval && last_telemetry_.compare_exchange_strong(previous, now, std::memory_order_relaxed);
 }
 void LoseContinuity(std::uint64_t generation) noexcept {
  if (!generation) return;
  auto previous = lost_.load(std::memory_order_relaxed);
  while (previous < generation && !lost_.compare_exchange_weak(previous, generation, std::memory_order_release, std::memory_order_relaxed)) {}
  Wake();
 }
 void Submit(std::uint64_t generation, Work work, bool essential) noexcept {
  const auto queue = queue_.load(std::memory_order_acquire);
  if (!queue || queue->generation != generation) return;
  auto position = queue->tail.load(std::memory_order_relaxed);
  for (;;) {
   const auto head = queue->head.load(std::memory_order_acquire);
   if (position < head) {
    position = queue->tail.load(std::memory_order_relaxed);
    continue;
   }
   if (position - head >= queue->entries.size()) {
    if (essential) LoseContinuity(generation);
    return;
   }
   if (queue->tail.compare_exchange_weak(position, position + 1, std::memory_order_relaxed)) break;
  }
  auto& slot = queue->entries[position % queue->entries.size()];
  slot.work = std::move(work);
  slot.ready.store(true, std::memory_order_release);
  Wake();
 }

private:
 void Wake() noexcept { wake_.fetch_add(1, std::memory_order_release); wake_.notify_one(); }
 void Run(std::stop_token stop) noexcept {
  std::uint64_t invalidated = 0U;
  for (;;) {
   const auto epoch = wake_.load(std::memory_order_acquire);
   const auto queue = queue_.load(std::memory_order_acquire);
   Work next;
   if (queue) {
    const auto position = queue->head.load(std::memory_order_relaxed);
    auto& slot = queue->entries[position % queue->entries.size()];
    if (slot.ready.load(std::memory_order_acquire)) {
     next = std::move(slot.work);
     slot.ready.store(false, std::memory_order_relaxed);
     queue->head.store(position + 1, std::memory_order_release);
    }
   }
   if (auto lost = lost_.exchange(0U, std::memory_order_acq_rel)) {
    if (lost > invalidated) invalidated = lost;
    try { continuity_(lost); } catch (...) {}
   }
   if (next) {
    if (queue->generation > invalidated && queue->generation == peer()) {
     try { next(); } catch (...) { LoseContinuity(queue->generation); }
    }
   } else if (stop.stop_requested()) return;
   else wake_.wait(epoch, std::memory_order_acquire);
  }
 }
 Publish publish_;
 Close continuity_;
 struct Entry { Work work; std::atomic<bool> ready{}; };
 struct Queue final {
  explicit Queue(std::uint64_t owner) : generation(owner) {}
  const std::uint64_t generation;
  std::array<Entry, 64> entries{};
  std::atomic<std::size_t> head{}, tail{};
 };
 std::atomic<std::shared_ptr<Queue>> queue_;
 std::atomic_uint64_t lost_{};
 std::atomic<std::uint64_t> wake_{}, last_telemetry_{};
 std::jthread worker_;
};
template <auto Member, class Composition = ApplicationSystems>
class ApplicationEventPublisher final {
public:
 using Sink = std::function<void(SystemEvent)>;
 using ContinuitySink = std::function<void()>;
 using SourceSink = std::function<void(PresentationSourceIdentity)>;
 ApplicationEventPublisher(Sink& sink, ContinuitySink continuity, SourceSink source = {}, VisualControlDelivery* delivery = nullptr) : sink_(sink), continuity_(std::move(continuity)), source_(std::move(source)), delivery_(delivery) {}
 template <class Variant>
 void operator()(Variant event) const noexcept {
  std::visit([this]<class Event>(Event& value) noexcept {
   const auto generation = [&]() -> std::uint64_t {
    if constexpr (application_schema_detail::annotation_count<^^Event, contracts::reflection::Event>() != 0U)
     if (delivery_) return delivery_->peer();
    return 0U;
   }();
   using System = std::remove_pointer_t<std::remove_cvref_t<decltype(std::declval<Composition>().*Member)>>;
   if constexpr (requires { typename System::visual_source; }) {
    using Projection = typename System::visual_source;
    if constexpr (std::same_as<Event, VisualSourceChanged> || requires { requires std::same_as<std::remove_cvref_t<decltype(value.snapshot)>, ApplicationLogicalResultT<typename Projection::snapshot_type>>; } ||
                  requires { requires std::same_as<std::remove_cvref_t<decltype(value.frame)>, VisualFrame>; }) {
     try { if (source_) source_(Projection::identity); } catch (...) {}
    }
   }
   if constexpr (application_schema_detail::annotation_count<^^Event, contracts::reflection::Event>() != 0U) {
    using Descriptor = ApplicationEventDescriptor<Composition, Member, Event>;
    try {
     if (!sink_) return;
     if (delivery_) {
      if constexpr (requires { Event::control_interval_ns; })
       if (!delivery_->ObserveTelemetry(Event::control_interval_ns)) return;
      if (!generation) return;
      delivery_->Submit(generation, [delivery = delivery_, generation, event = std::move(value)] {
       if constexpr (Descriptor::delivery == contracts::reflection::EventDelivery::Transient) {
        try { delivery->PublishEvent(generation, encode_system_event<Member, Event, Composition>(event)); } catch (...) {}
       } else {
        delivery->PublishEvent(generation, encode_system_event<Member, Event, Composition>(event));
       }
      }, Descriptor::delivery != contracts::reflection::EventDelivery::Transient);
     } else sink_(encode_system_event<Member, Event, Composition>(value));
    } catch (...) {
     if constexpr (Descriptor::delivery != contracts::reflection::EventDelivery::Transient) {
      try {
       if (delivery_) delivery_->LoseContinuity(generation);
       else if (continuity_) continuity_();
      } catch (...) {}
     }
    }
   }
  }, event);
 }

private:
 Sink& sink_;
 ContinuitySink continuity_;
 SourceSink source_;
 VisualControlDelivery* delivery_;
};
}  // namespace mmltk::controller::browser
