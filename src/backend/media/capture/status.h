#pragma once
#include <cstdint>
#include <string>
namespace mmltk::backend::media::capture {
enum class StatusCode : std::uint8_t {
 kOk = 0,
 kNotReady,
 kInvalidArgument,
 kAlreadyRunning,
 kNotRunning,
 kNoDevice,
 kCudaError,
 kUnsupported,
 kPermissionCancelled,
 kPermissionDenied,
 kPortalClosed,
 kPortalError,
 kStreamError,
 kInternalError,
 kCapacityRefused,
};
enum class PhysicalAbsence : std::uint8_t { Unknown, Camera, HdmiSignal };
struct Status {
 StatusCode code = StatusCode::kOk;
 std::string message;
 PhysicalAbsence absence{};
 [[nodiscard]] bool ok() const noexcept { return code == StatusCode::kOk; }
 [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
 static Status Ok() { return {}; }
};
}  // namespace mmltk::backend::media::capture
