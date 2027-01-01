#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <linux/videodev2.h>
#include "backend/media/capture/video_device_inventory.h"

namespace mmltk::backend::media::live::test_support {
// Acceptance input only. CaptureSession owns the device descriptor, pinned
// USERPTR allocations, queueing, completion-driven recycling, and shutdown.
class LiveCaptureFixture final {
public:
  explicit LiveCaptureFixture(std::filesystem::path, std::uint64_t frame_limit = 0,
                              std::uint32_t pixel_format = V4L2_PIX_FMT_BGR24,
                              bool review_pattern = false, bool bottom_up_bgr = false);
  ~LiveCaptureFixture();
  LiveCaptureFixture(const LiveCaptureFixture&) = delete;
  LiveCaptureFixture& operator=(const LiveCaptureFixture&) = delete;
  [[nodiscard]] mmltk::backend::media::capture::CaptureDeviceApi api() noexcept;
  void set_jpeg(std::vector<std::uint8_t> jpeg);
  // Deliver one additional completed buffer after an initial finite burst.
  void emit() const;

  [[nodiscard]] std::string path() const { return path_.string(); }

private:
  static int Ioctl(void*, int, unsigned long, void*) noexcept;
  int Invoke(int, unsigned long, void*) noexcept;
  int Signal(int) noexcept;
  std::filesystem::path path_;
  std::array<v4l2_buffer, 16> queued_{};
  std::size_t first_ = 0, count_ = 0;
  std::uint32_t width_ = 0, height_ = 0, sequence_ = 0;
  std::uint32_t pixel_format_;
  std::uint32_t stride_ = 0, capacity_ = 0;
  std::vector<std::uint8_t> jpeg_;
  std::uint64_t frame_limit_ = 0, signaled_ = 0;
  bool streaming_ = false;
  bool review_pattern_ = false;
  bool bottom_up_bgr_ = false;
};

// The session borrows this address and the camera through shutdown.
template <class Ioctl, class Release = std::nullptr_t>
class LiveCaptureIntercept final {
  capture::CaptureDeviceApi camera_;
  [[no_unique_address]] Ioctl ioctl_;
  [[no_unique_address]] Release release_;

public:
  LiveCaptureIntercept(LiveCaptureFixture& camera, Ioctl ioctl, Release release = {})
      : camera_(camera.api()), ioctl_(std::move(ioctl)), release_(std::move(release)) {}

  LiveCaptureIntercept(const LiveCaptureIntercept&) = delete;
  LiveCaptureIntercept& operator=(const LiveCaptureIntercept&) = delete;

  [[nodiscard]] capture::CaptureDeviceApi api() & noexcept {
    capture::CaptureDeviceApi result{
      this, [](void* state, int fd, unsigned long op, void* arg) noexcept {
        auto& self = *static_cast<LiveCaptureIntercept*>(state);
        const auto forward = [&]() noexcept {
          return self.camera_.ioctl(self.camera_.context, fd, op, arg);
        };
        static_assert(noexcept(self.ioctl_(forward, fd, op, arg)));
        return self.ioctl_(forward, fd, op, arg);
      }};
    if constexpr (!std::is_same_v<Release, std::nullptr_t>) {
      static_assert(std::is_nothrow_invocable_v<Release&, std::uint32_t>);
      result.host_storage_released = [](void* state, std::uint32_t index) noexcept {
        static_cast<LiveCaptureIntercept*>(state)->release_(index);
      };
    }
    return result;
  }
};
}  // namespace mmltk::backend::media::live::test_support
