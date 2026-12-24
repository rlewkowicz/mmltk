#pragma once
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include "video_device_link.h"
#include "capture_types.h"
#include <stop_token>
#include <string>
#include <vector>
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::media::capture {
struct CaptureDeviceApi final {
 void* context = nullptr;
 int (*ioctl)(void*, int, unsigned long, void*) noexcept = nullptr;
 void (*host_storage_released)(void*, std::uint32_t) noexcept = nullptr;
};
enum class VideoDeviceAvailability : std::uint8_t {
 Available,
 NotCapture,
 MultiplanarOnly,
 NoStreaming,
 NoSupportedFormat,
 PermissionDenied,
 Unavailable,
};
MMLTK_REFLECT_ENUM(VideoDeviceAvailability)
struct VideoDeviceFact final {
 MMLTK_MAX_PATH_BYTES std::string path{};
 MMLTK_MAX_NAME_BYTES std::string name{};
 VideoDeviceAvailability availability = VideoDeviceAvailability::Unavailable;
 VideoDeviceLink link{};
};
MMLTK_REFLECT_FIELDS(VideoDeviceFact)
inline constexpr std::size_t kVideoDeviceCapacity = 64;
struct VideoDeviceInventory final {
 MMLTK_MAX_ITEMS(kVideoDeviceCapacity) std::vector<VideoDeviceFact> devices {};
 MMLTK_MAX_NAME_BYTES std::string error{};
 bool truncated{};
};
MMLTK_REFLECT_FIELDS(VideoDeviceInventory)
[[nodiscard]] VideoDeviceFact inspect_video_device(int fd, std::string path, CaptureDeviceApi, std::stop_token = {});
[[nodiscard]] VideoDeviceInventory discover_video_devices(const std::filesystem::path& directory, CaptureDeviceApi, std::stop_token, const std::filesystem::path& selected = {});
[[nodiscard]] bool video_device_node(const std::filesystem::path& path, const std::filesystem::path& directory);
// Explicit setup/inspection query, never part of the frame loop. Returns errno
// on unsupported, disconnected, unstable or failed input observations.
[[nodiscard]] int read_video_usb_input_timing(int fd, CaptureDeviceApi, CaptureInputTiming&);
}  // namespace mmltk::backend::media::capture
