#pragma once
#include "live_device_types.h"
#include "src/backend/media/live/live_frame_id.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
namespace mmltk::backend::media::live {
struct LiveRawFrameReadbackWork final {
 LiveFrameId frame{};
 std::size_t destination_bytes = 0U;
 DeviceFrameLease input;
 [[nodiscard]] inline bool valid() const noexcept { return frame.valid() && destination_bytes != 0U; }
};
struct LiveRawFrameReadbackResult final {
 LiveFrameId frame{};
 const std::uint8_t* pixels = nullptr;
 std::size_t bytes = 0U;
 bool completed = false;
 [[nodiscard]] inline bool valid() const noexcept { return frame.valid() && ((completed && pixels != nullptr && bytes != 0U) || (!completed && pixels == nullptr && bytes == 0U)); }
};
// The capture worker distributes immutable ingress allocations. A requested
// historical read retains its own source even when the cache advances.
class LiveRawFrameCache final {
public:
 LiveRawFrameCache(std::uint32_t history, LivePhysicalCudaContext, std::function<void()> ready);
 ~LiveRawFrameCache();
 void store(DeviceFrameLease);
 [[nodiscard]] static DeviceFrameLease retain(DeviceFrameLease);
 [[nodiscard]] bool begin_raw_readback(LiveRawFrameReadbackWork);
 [[nodiscard]] std::optional<LiveRawFrameReadbackResult> take_raw_readback_result() noexcept;
 [[nodiscard]] std::optional<LiveRawFrameReadbackResult> settle_raw_readback() noexcept;
 void clear() noexcept;

private:
 static void CUDART_CB ReadbackComplete(void*) noexcept;
 std::optional<LiveRawFrameReadbackResult> finish(bool) noexcept;
 LivePhysicalCudaContext cuda_;
 std::vector<DeviceFrameLease> history_;
 std::size_t next_{};
 struct Readback;
 std::unique_ptr<gpu::TerminalCudaRetirementOwner> retirement_;
 std::optional<gpu::TerminalCudaRetirementLease> custody_;
 std::shared_ptr<Readback> readback_;
 std::function<void()> listener_;
};
}  // namespace mmltk::backend::media::live
