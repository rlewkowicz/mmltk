#pragma once
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include "video_device_link.h"
#include "capture_types.h"
#include <stop_token>
#include <string>
#include <vector>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::media::capture {
/// Optional camera operation hooks shared by device inspection and acquisition.
struct CaptureDeviceApi final {
  /// Caller state borrowed by device hooks until capture teardown.
  void* context = nullptr;
  /// Override ioctl requests on the caller’s open descriptor without throwing.
  int (*ioctl)(void*, int, unsigned long, void*) noexcept = nullptr;
  /// Receive the slot index after its pinned host allocation has been released successfully.
  void (*host_storage_released)(void*, std::uint32_t) noexcept = nullptr;
};
/// Explains whether a video node meets the camera capture requirements.
enum class VideoDeviceAvailability : std::uint8_t {
  /// Advertises single-plane streaming and at least one supported image format.
  Available,
  /// Lacks a video capture interface and is omitted from discovery results.
  NotCapture,
  /// Offers only the multiplanar capture interface.
  MultiplanarOnly,
  /// Cannot provide streaming capture buffers.
  NoStreaming,
  /// Enumerates no supported camera pixel format.
  NoSupportedFormat,
  /// Opening or probing the node was refused by the operating system.
  PermissionDenied,
  /// Availability could not be established, including after an interrupted scan.
  Unavailable,
};
MMLTK_REFLECT_ENUM(VideoDeviceAvailability)

/// Identifies one probed video device and its capture eligibility.
struct VideoDeviceFact final {
  /// Filesystem path of the video node used for selection.
  MMLTK_MAX_PATH_BYTES std::string path{};
  /// Driver card label when available as valid UTF-8.
  MMLTK_MAX_NAME_BYTES std::string name{};
  /// Result of capability, access and format checks for this node.
  VideoDeviceAvailability availability = VideoDeviceAvailability::Unavailable;
  /// Best available USB topology and speed observations.
  VideoDeviceLink link{};
};
MMLTK_REFLECT_FIELDS(VideoDeviceFact)
/// Limits discovery to 64 retained video device descriptions.
inline constexpr std::size_t kVideoDeviceCapacity = 64;

/// Bounded camera discovery result that can include unusable devices and partial scan diagnostics.
struct VideoDeviceInventory final {
  /// Device facts ordered by path length and then lexical path order.
  MMLTK_MAX_ITEMS(kVideoDeviceCapacity) std::vector<VideoDeviceFact> devices {};
  /// Directory enumeration error, empty when traversal reports no error.
  MMLTK_MAX_NAME_BYTES std::string error{};
  /// Indicates that a further candidate exceeded the inventory capacity.
  bool truncated{};
};
MMLTK_REFLECT_FIELDS(VideoDeviceInventory)
/// Inspect an already open descriptor without taking ownership, honoring cancellation during format
/// enumeration.
[[nodiscard]] VideoDeviceFact inspect_video_device(int fd, std::string path, CaptureDeviceApi,
                                                   std::stop_token = {});
/// Scans numbered video nodes until cancellation or truncation, probing an omitted selection
/// separately to replace the last retained candidate when eligible.
[[nodiscard]] VideoDeviceInventory discover_video_devices(
    const std::filesystem::path& directory, CaptureDeviceApi, std::stop_token,
    const std::filesystem::path& selected = {});
/// Recognize a direct child named video followed solely by decimal digits.
[[nodiscard]] bool video_device_node(const std::filesystem::path& path,
                                     const std::filesystem::path& directory);
/// Query stable USB input timing during setup and return an errno for unsupported, missing,
/// unlocked or failed input.
[[nodiscard]] int read_video_usb_input_timing(int fd, CaptureDeviceApi, CaptureInputTiming&);
}  // namespace mmltk::backend::media::capture
