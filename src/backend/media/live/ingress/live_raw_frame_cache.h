#pragma once
#include "backend/media/live/gpu/live_device_types.h"
#include "backend/media/live/live_frame_id.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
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
/// Requests packed clean pixels from an exact retained input or rolling frame history.
struct LiveRawFrameReadbackWork final {
  /// Identifies the frame sought in history when no direct input is supplied.
  LiveFrameId frame{};
  /// Sets the maximum number of bytes the caller can receive.
  std::size_t destination_bytes = 0U;
  /// Optionally provides the matching source lease independently of history.
  DeviceFrameLease input;

  /// Require a valid frame identity and a nonzero destination capacity.
  [[nodiscard]] inline bool valid() const noexcept {
    return frame.valid() && destination_bytes != 0U;
  }
};

/// Reports a borrowed packed host image or an explicit failure for a requested frame.
struct LiveRawFrameReadbackResult final {
  /// Identifies the source associated with this completion.
  LiveFrameId frame{};
  /// Borrows packed host pixels until the next read reuses storage or the cache closes.
  const std::uint8_t* pixels = nullptr;
  /// Counts valid output bytes or zero on failure.
  std::size_t bytes = 0U;
  /// Distinguishes available pixels from an unsuccessful read.
  bool completed = false;

  /// Require a frame and either nonempty completed pixels or a failed result with no payload.
  [[nodiscard]] inline bool valid() const noexcept {
    return frame.valid() && ((completed && pixels != nullptr && bytes != 0U) ||
                             (!completed && pixels == nullptr && bytes == 0U));
  }
};

/// Retains rolling immutable ingress frames while an active historical read keeps independent
/// source custody.
class LiveRawFrameCache final {
public:
  /// Reserve the requested number of history entries and install a completion wake callback.
  LiveRawFrameCache(std::uint32_t history, LivePhysicalCudaContext, std::function<void()> ready);
  /// Detach notifications, settle the stream and retain the readback resources if cleanup fails.
  ~LiveRawFrameCache();
  /// Replace the oldest history entry, doing nothing when configured without history.
  void store(DeviceFrameLease);
  /// Obtain an independent pool read when needed, returning empty on refusal and reusing already
  /// independent leases.
  [[nodiscard]] static DeviceFrameLease retain(DeviceFrameLease);
  /// Queue one packed BGR read, returning false for invalid, busy, missing or undersized requests
  /// and CUDA preparation or submission failures.
  [[nodiscard]] bool begin_raw_readback(LiveRawFrameReadbackWork);
  /// Take a completed result without waiting or return empty while no completion is signaled.
  [[nodiscard]] std::optional<LiveRawFrameReadbackResult> take_raw_readback_result() noexcept;
  /// Wait for the active transfer and report failure without releasing its source if
  /// synchronization fails.
  [[nodiscard]] std::optional<LiveRawFrameReadbackResult> settle_raw_readback() noexcept;
  /// Drop historical leases while leaving any independent read in progress.
  void clear() noexcept;

private:
  /// Signal transfer completion and invoke the installed wake listener from the stream callback.
  static void CUDART_CB ReadbackComplete(void*) noexcept;
  /// Describe the active result and release the input only after successful transfer.
  std::optional<LiveRawFrameReadbackResult> finish(bool) noexcept;
  /// Carries command authority and cleanup status into raw readback work.
  LivePhysicalCudaContext cuda_;
  /// Keeps a fixed ring of source leases for recent frame requests.
  std::vector<DeviceFrameLease> history_;
  /// Indexes the next history entry to replace.
  std::size_t next_{};
  struct Readback;
  /// Reserves terminal ownership before allocating readback resources.
  std::optional<gpu::ReservedCudaRetirement> retirement_;
  /// Retains the active transfer and reusable conversion and host buffers.
  std::shared_ptr<Readback> readback_;
  /// Supplies the resource worker notification when readback storage is first allocated.
  std::function<void()> listener_;
};
}  // namespace mmltk::backend::media::live
