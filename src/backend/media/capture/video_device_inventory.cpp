#include "video_device_inventory.h"
#include "detail/usb_video.h"
#include "detail/v4l2_formats.h"
#include "common/io/scoped_fd.h"
#include "common/types/utf8.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <string_view>
#include <utility>

namespace mmltk::backend::media::capture {
namespace {
/// Query a device through its configured backend, retrying interrupted calls.
int query(int fd, CaptureDeviceApi api, unsigned long operation, void* argument) {
  int result;
  do {
    result = api.ioctl ? api.ioctl(api.context, fd, operation, argument)
                       : ::ioctl(fd, operation, argument);
  } while (result < 0 && errno == EINTR);
  return result;
}

/// Distinguish access denial from other device query failures.
VideoDeviceAvailability failed_query(int error) {
  return error == EACCES || error == EPERM ? VideoDeviceAvailability::PermissionDenied
                                           : VideoDeviceAvailability::Unavailable;
}

/// Find the USB ancestor of an open character device in sysfs, returning an empty path when
/// unresolved.
std::filesystem::path device_usb_path(int fd) {
  struct stat info{};
  if (::fstat(fd, &info) != 0 || !S_ISCHR(info.st_mode))
    return {};
  std::error_code error;
  auto parent = std::filesystem::canonical(
      std::filesystem::path{"/sys/dev/char"} /
          (std::to_string(major(info.st_rdev)) + ":" + std::to_string(minor(info.st_rdev))) /
          "device",
      error);
  if (error)
    return {};
  for (; !parent.empty() && parent != parent.root_path(); parent = parent.parent_path()) {
    if (!std::filesystem::exists(parent / "idVendor", error) || error)
      continue;
    return parent;
  }
  return {};
}

/// Recover the USB port name and any finite positive link speed reported by sysfs.
VideoDeviceLink device_link(int fd) {
  const auto parent = device_usb_path(fd);
  if (!parent.empty()) {
    VideoDeviceLink link{.usb_path = parent.filename().string()};
    std::ifstream input(parent / "speed");
    std::array<char, 32> value{};
    if (input.getline(value.data(), value.size())) {
      const auto length = std::char_traits<char>::length(value.data());
      double speed{};
      const auto parsed = std::from_chars(value.data(), value.data() + length, speed);
      if (parsed.ec == std::errc{} && parsed.ptr == value.data() + length && std::isfinite(speed) &&
          speed > 0)
        link.speed_mbps = speed;
    }
    return link;
  }
  return {};
}
}  // namespace

int read_video_usb_input_timing(int fd, CaptureDeviceApi api, CaptureInputTiming& timing) {
  timing = {};
  const auto root = device_usb_path(fd);
  if (root.empty())
    return ENOTSUP;
  usb_video_input_timing decoded{};
  if (const int error = read_bound_usb_timing(root, {fd, api.context, api.ioctl}, decoded))
    return error;
  timing = {decoded.width, decoded.height,
            SourceRate::from(decoded.rate_numerator, decoded.rate_denominator)};
  return 0;
}

bool video_device_node(const std::filesystem::path& path, const std::filesystem::path& directory) {
  const auto name = path.filename().string();
  return path.parent_path() == directory && name.starts_with("video") && name.size() > 5 &&
         name.find_first_not_of("0123456789", 5) == std::string::npos;
}

VideoDeviceFact inspect_video_device(int fd, std::string path, CaptureDeviceApi api,
                                     std::stop_token stop) {
  VideoDeviceFact fact{.path = std::move(path)};
  fact.link = device_link(fd);
  v4l2_capability capability{};
  if (query(fd, api, VIDIOC_QUERYCAP, &capability) < 0) {
    fact.availability = errno == ENOTTY ? VideoDeviceAvailability::NotCapture : failed_query(errno);
    return fact;
  }
  const auto* card = reinterpret_cast<const char*>(capability.card);
  const std::string_view name{card, strnlen(card, sizeof(capability.card))};
  if (common::types::valid_utf8(name))
    fact.name = name;
  const auto caps = capability.capabilities & V4L2_CAP_DEVICE_CAPS ? capability.device_caps
                                                                   : capability.capabilities;
  if (!(caps & V4L2_CAP_VIDEO_CAPTURE)) {
    fact.availability = caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE
                            ? VideoDeviceAvailability::MultiplanarOnly
                            : VideoDeviceAvailability::NotCapture;
  } else if (!(caps & V4L2_CAP_STREAMING)) {
    fact.availability = VideoDeviceAvailability::NoStreaming;
  } else {
    v4l2_fmtdesc format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (; !stop.stop_requested(); ++format.index) {
      if (query(fd, api, VIDIOC_ENUM_FMT, &format) < 0) {
        fact.availability =
            errno == EINVAL ? VideoDeviceAvailability::NoSupportedFormat : failed_query(errno);
        break;
      }
      if (std::ranges::contains(capture_internal::v4l2_formats, format.pixelformat)) {
        fact.availability = VideoDeviceAvailability::Available;
        break;
      }
    }
  }
  return fact;
}

namespace {
/// Open a candidate node nonblocking for inspection and retain an availability reason on failure.
VideoDeviceFact probe(const std::filesystem::path& path, CaptureDeviceApi api,
                      std::stop_token stop) {
  common::io::ScopedFd fd(::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
  if (fd.get() >= 0)
    return inspect_video_device(fd.get(), path.string(), api, stop);
  const auto unavailable = failed_query(errno);
  return {.path = path.string(), .availability = unavailable};
}
}  // namespace

VideoDeviceInventory discover_video_devices(const std::filesystem::path& directory,
                                            CaptureDeviceApi api, std::stop_token stop,
                                            const std::filesystem::path& selected) {
  VideoDeviceInventory inventory;
  std::error_code error;
  for (std::filesystem::directory_iterator it(directory, error), end;
       !error && it != end && !stop.stop_requested(); it.increment(error)) {
    const auto& path = it->path();
    if (!video_device_node(path, directory))
      continue;
    auto fact = probe(path, api, stop);
    if (fact.availability == VideoDeviceAvailability::NotCapture)
      continue;
    if (inventory.devices.size() == kVideoDeviceCapacity) {
      inventory.truncated = true;
      break;
    }
    inventory.devices.push_back(std::move(fact));
  }
  if (inventory.truncated && !stop.stop_requested() && video_device_node(selected, directory) &&
      std::ranges::none_of(inventory.devices,
                           [&](const auto& device) { return device.path == selected.native(); })) {
    auto saved = probe(selected, api, stop);
    if (saved.availability != VideoDeviceAvailability::NotCapture)
      inventory.devices.back() = std::move(saved);
  }
  if (error)
    inventory.error = error.message();
  std::ranges::sort(inventory.devices, [](const auto& a, const auto& b) {
    return a.path.size() != b.path.size() ? a.path.size() < b.path.size() : a.path < b.path;
  });
  return inventory;
}
}  // namespace mmltk::backend::media::capture
