#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace mmltk::backend::media::live::detail {
/// Shares two device-atomic words among producer streams without requiring transport events to
/// await the consumer.
struct DeviceFrameAdmission final {
  /// Publishes the currently armed opportunity or zero after claim or withdrawal.
  unsigned long long ticket{};
  /// Tracks the greatest ready source ordinal observed across producers.
  unsigned long long newest{};
};

/// Describes an immutable producer publication after its readiness event.
struct DeviceFrameGeneration final {
  /// Identifies the shared admission words observed by this producer.
  DeviceFrameAdmission* admission{};
  /// Borrows the published clean device pixels.
  const std::uint8_t* source{};
  /// Names the source session responsible for this publication.
  std::uint64_t session{};
  /// Orders this arrival within its source session.
  std::uint64_t ordinal{};
  /// Captures the opportunity visible to the producer when the frame became ready.
  unsigned long long ticket{};
  /// Stores optional device visibility time in nanoseconds.
  std::uint64_t visible{};
};
/// Distinguishes the stages and terminal outcomes of a producer-triggered dispatch.
enum class DeviceFrameDisposition : std::uint8_t {
  /// Awaits a producer publication for an armed continuation.
  Waiting,
  /// Declines an older source or one already covered by the lower ordinal bound.
  Superseded,
  /// Declines a missing, incompatible or withdrawn opportunity before launch.
  Cancelled,
  /// Marks the accepted ordinal before the generated graph may begin executing.
  Issued,
  /// Confirms all child graph branches reached their final completion node.
  Completed,
  /// Preserves a device launch error after issue was recorded.
  Failed
};

/// Belongs to the consumer lane together with its independent source read until generated work
/// retires.
struct DeviceFrameContinuation final {
  /// Identifies the device pixel pointer selected for inference.
  const std::uint8_t* source{};
  /// Requires a publication from the session used to arm dispatch.
  std::uint64_t session{};
  /// Identifies the accepted arrival checked during settlement.
  std::uint64_t ordinal{};
  /// Rejects execution under a different installed model generation.
  std::uint64_t configuration{};
  /// Records the device-issued ordinal or zero for a host launch or unclaimed opportunity.
  std::uint64_t issued{};
  /// Records the ordinal written by the final graph node.
  std::uint64_t completed{};
  /// Reports the child launch's CUDA result for host settlement.
  cudaError_t status{};
  /// Determines whether the source was consumed, declined or failed.
  DeviceFrameDisposition disposition{};
  /// References the exact set of producer words armed by this consumer.
  DeviceFrameAdmission* admission{};
  /// Must match both the publication and the outstanding atomic opportunity.
  unsigned long long ticket{};
  /// Excludes arrivals at or below this previously processed ordinal.
  std::uint64_t after{};
  /// Grants access to an immutable producer record or requests cancellation with a null pointer.
  const DeviceFrameGeneration* publication{};
  /// Enables optional branch timestamps independently of admission decisions.
  bool observe{};
};

// Ingress places its generation array immediately after the admission words.
// Both host and CUDA must agree on this layout and the partial upload boundaries.
static_assert(std::is_standard_layout_v<DeviceFrameAdmission> &&
              std::is_trivially_copyable_v<DeviceFrameAdmission>);
static_assert(std::is_standard_layout_v<DeviceFrameGeneration> &&
              std::is_trivially_copyable_v<DeviceFrameGeneration>);
static_assert(std::is_standard_layout_v<DeviceFrameContinuation> &&
              std::is_trivially_copyable_v<DeviceFrameContinuation>);
static_assert(alignof(DeviceFrameAdmission) >= alignof(DeviceFrameGeneration) &&
              sizeof(DeviceFrameAdmission) % alignof(DeviceFrameGeneration) == 0);
static_assert(offsetof(DeviceFrameGeneration, visible) == 40);
static_assert(offsetof(DeviceFrameContinuation, source) == 0 &&
              offsetof(DeviceFrameContinuation, session) == 8);
static_assert(offsetof(DeviceFrameContinuation, publication) == 80 &&
              offsetof(DeviceFrameContinuation, observe) == 88 &&
              sizeof(DeviceFrameContinuation) == 96);
/// Query the producer kernel attributes before admitting publication support.
cudaError_t prepare_frame_publication();
/// Enqueue a generation on the producer stream, retaining device records and admission words
/// through use and returning launch status without waiting.
cudaError_t produce_frame(DeviceFrameGeneration*, DeviceFrameGeneration, bool, cudaStream_t);
/// Queue consumer initialization and expose a ticket for later generations of the supplied session.
cudaError_t arm_frame(DeviceFrameContinuation*, DeviceFrameAdmission*, unsigned long long,
                      std::uint64_t, std::uint64_t, std::uint64_t, cudaStream_t);
/// Queue conditional withdrawal of a ticket on the analysis stream.
cudaError_t withdraw_frame(DeviceFrameAdmission*, unsigned long long, cudaStream_t);
/// Queue device-side admission checks and conditional launch of the installed graph.
cudaError_t dispatch_frame(DeviceFrameContinuation*, std::uint64_t, cudaGraphExec_t, cudaStream_t);
/// Queue the final completion receipt after graph dependencies have joined.
cudaError_t complete_frame(DeviceFrameContinuation*, cudaStream_t);
/// Queue an optionally gated timer sample with optional transfer of the producer timestamp.
cudaError_t stamp_frame(std::uint64_t*, cudaStream_t, const std::uint64_t* ready = nullptr,
                        std::uint64_t* visible = nullptr, const bool* enabled = nullptr);
/// Queue accumulation of a contiguous device byte range into a stream-ordered qualification value.
cudaError_t fingerprint(const void*, std::size_t, std::uint64_t*, cudaStream_t);
}  // namespace mmltk::backend::media::live::detail
