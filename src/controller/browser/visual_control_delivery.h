#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <thread>
#include "src/controller/browser/client_record.h"
namespace mmltk::controller::browser {
// Logical events queued by visual workers. Encoding and transport run on the
// consumer; frame readiness and graphics custody never enter this queue.
class VisualControlDelivery final {
public:
 using Work = std::move_only_function<void()>;
 using Publish = std::function<void(std::uint64_t, SystemEvent)>;
 using Close = std::function<void(std::uint64_t)>;
 VisualControlDelivery(Publish publish, Close continuity);
 ~VisualControlDelivery();
 [[nodiscard]] std::uint64_t peer() const noexcept;
 void BeginPeer(std::uint64_t generation);
 void EndPeer() noexcept;
 void PublishEvent(std::uint64_t generation, SystemEvent event);
 [[nodiscard]] bool ObserveTelemetry(std::uint64_t interval) noexcept;
 void LoseContinuity(std::uint64_t generation) noexcept;
 void Submit(std::uint64_t generation, Work work, bool essential) noexcept;

private:
 struct Queue;
 void Wake() noexcept;
 void Run(std::stop_token stop) noexcept;
 Publish publish_;
 Close continuity_;
 std::atomic<std::shared_ptr<Queue>> queue_;
 std::atomic_uint64_t lost_{};
 std::atomic<std::uint64_t> wake_{}, last_telemetry_{};
 std::jthread worker_;
};
}  // namespace mmltk::controller::browser
