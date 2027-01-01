#include "capture_session_impl.hpp"
#include <sys/ioctl.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <utility>

namespace mmltk::backend::media::capture::capture_internal {
std::uint64_t NowNs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
          .count());
}

Status MakeStatus(StatusCode code, std::string message) {
  return Status{code, std::move(message)};
}

void RetainFirstError(Status& target, Status candidate) {
  if (target.ok() && !candidate.ok())
    target = std::move(candidate);
}

Status FinishCaptureFailure(Status first, const Status& retirement, CaptureTransport route,
                            bool admitted, const CaptureConfig& config) {
  if (first.ok())
    first = retirement;
  else if (!retirement.ok() && route != CaptureTransport::V4l2 &&
           first.message != retirement.message)
    first.message += "; capture retirement: " + retirement.message;
  if (!first.ok() && config.observe_failure)
    config.observe_failure(first, admitted, retirement.ok());
  return first;
}

Status MakeErrnoStatus(StatusCode code, const char* label) {
  return MakeErrnoStatus(code, label, errno);
}

Status MakeErrnoStatus(StatusCode code, const char* label, const int error_number) {
  std::ostringstream oss;
  oss << label << " failed: " << std::strerror(error_number);
  return {code, oss.str()};
}

Status MakeCudaStatus(cudaError_t code, const char* label) {
  std::ostringstream oss;
  oss << label << " failed: " << cudaGetErrorString(code);
  return {StatusCode::kCudaError, oss.str()};
}

int Xioctl(int fd, unsigned long request, void* arg) noexcept {
  int rc = 0;
  do {
    rc = ioctl(fd, request, arg);
  } while (rc == -1 && errno == EINTR);
  return rc;
}

std::uint64_t PackRegion(const CaptureRegion& region) {
  return static_cast<std::uint64_t>(region.x) | (static_cast<std::uint64_t>(region.y) << 16U) |
         (static_cast<std::uint64_t>(region.width) << 32U) |
         (static_cast<std::uint64_t>(region.height) << 48U);
}

CaptureRegion UnpackRegion(std::uint64_t packed) {
  return CaptureRegion{
    .x = static_cast<std::uint32_t>(packed & 0xFFFFU),
    .y = static_cast<std::uint32_t>((packed >> 16U) & 0xFFFFU),
    .width = static_cast<std::uint32_t>((packed >> 32U) & 0xFFFFU),
    .height = static_cast<std::uint32_t>((packed >> 48U) & 0xFFFFU),
  };
}
}  // namespace mmltk::backend::media::capture::capture_internal
