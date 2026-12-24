#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <type_traits>
namespace mmltk::backend::media::live::detail {
// Producer streams share only these two device-scope atomic words. No
// transport event waits for the stream that consumes the opportunity.
struct DeviceFrameAdmission final {
 unsigned long long ticket{}, newest{};
};
struct DeviceFrameGeneration final {
 DeviceFrameAdmission* admission{};
 const std::uint8_t* source{};
 std::uint64_t session{}, ordinal{};
 unsigned long long ticket{};
 std::uint64_t visible{};
};
enum class DeviceFrameDisposition : std::uint8_t { Waiting, Superseded, Cancelled, Issued, Completed, Failed };
// A publication is immutable after its producer event. The consuming lane
// owns this receipt and the independent read until generated work retires.
struct DeviceFrameContinuation final {
 const std::uint8_t* source{};
 std::uint64_t session{}, ordinal{}, configuration{};
 std::uint64_t issued{}, completed{};
 cudaError_t status{};
 DeviceFrameDisposition disposition{};
 DeviceFrameAdmission* admission{};
 unsigned long long ticket{};
 std::uint64_t after{};
 const DeviceFrameGeneration* publication{};
 bool observe{};
};
// Ingress places its generation array immediately after the admission words.
// Both host and CUDA must agree on this layout and the partial upload boundaries.
static_assert(std::is_standard_layout_v<DeviceFrameAdmission> && std::is_trivially_copyable_v<DeviceFrameAdmission>);
static_assert(std::is_standard_layout_v<DeviceFrameGeneration> && std::is_trivially_copyable_v<DeviceFrameGeneration>);
static_assert(std::is_standard_layout_v<DeviceFrameContinuation> && std::is_trivially_copyable_v<DeviceFrameContinuation>);
static_assert(alignof(DeviceFrameAdmission) >= alignof(DeviceFrameGeneration) && sizeof(DeviceFrameAdmission) % alignof(DeviceFrameGeneration) == 0);
static_assert(offsetof(DeviceFrameGeneration, visible) == 40);
static_assert(offsetof(DeviceFrameContinuation, source) == 0 && offsetof(DeviceFrameContinuation, session) == 8);
static_assert(offsetof(DeviceFrameContinuation, publication) == 80 && offsetof(DeviceFrameContinuation, observe) == 88 && sizeof(DeviceFrameContinuation) == 96);
cudaError_t prepare_frame_publication();
cudaError_t produce_frame(DeviceFrameGeneration*, DeviceFrameGeneration, bool, cudaStream_t);
cudaError_t arm_frame(DeviceFrameContinuation*, DeviceFrameAdmission*, unsigned long long, std::uint64_t, std::uint64_t, std::uint64_t, cudaStream_t);
cudaError_t withdraw_frame(DeviceFrameAdmission*, unsigned long long, cudaStream_t);
cudaError_t dispatch_frame(DeviceFrameContinuation*, std::uint64_t, cudaGraphExec_t, cudaStream_t);
cudaError_t complete_frame(DeviceFrameContinuation*, cudaStream_t);
cudaError_t stamp_frame(std::uint64_t*, cudaStream_t, const std::uint64_t* ready = nullptr, std::uint64_t* visible = nullptr, const bool* enabled = nullptr);
cudaError_t fingerprint(const void*, std::size_t, std::uint64_t*, cudaStream_t);
}  // namespace mmltk::backend::media::live::detail
