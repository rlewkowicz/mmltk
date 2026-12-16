#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
namespace mmltk::frameworks::gpu {
// Producer streams share only these two device-scope atomic words. No
// transport event waits for the stream that consumes the opportunity.
struct DeviceFrameAdmission final {
 unsigned long long ticket{}, newest{};
};
struct DeviceFrameGeneration final {
 DeviceFrameAdmission* admission{};
 const std::uint8_t* source{};
 std::uint64_t session{},ordinal{};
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
}  // namespace mmltk::frameworks::gpu
