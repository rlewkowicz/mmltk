#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace mmltk::backend::media::capture {
/// Selects the path from camera input to consumer-visible pixels.
enum class CaptureTransport : std::uint8_t {
  /// Use driver-managed streaming into queued host buffers.
  V4l2,
  /// Assemble USB pixels into rows for transfer to device storage.
  UsbDmaRows,
  /// Separate packed USB color channels during assembly for transfer.
  UsbDmaChannels,
  /// Write USB rows through a CPU mapping of GPU memory.
  UsbGdrRows,
  /// Acquire USB payloads directly into VRAM and assemble images on the device.
  UsbVramDma,
  /// Prefer admitted direct USB capture with V4L2 available as fallback.
  Auto
};
/// Chooses how desktop frames reach the GPU.
enum class DesktopTransport : std::uint8_t {
  /// Let admission select a supported desktop transfer route.
  Auto,
  /// Receive compositor buffers through PipeWire.
  PipeWire,
  /// Use a qualified direct desktop write to GPU storage.
  DesktopVramDma
};
/// Describes the backing memory supplied by the screen producer.
enum class ScreenStorage : std::uint8_t {
  /// Expose frame bytes in host-accessible shared memory.
  SharedMemory,
  /// Share device-backed image planes by file descriptor.
  DmaBuf
};
MMLTK_REFLECT_ENUM(ScreenStorage)
MMLTK_REFLECT_ENUM(DesktopTransport)
MMLTK_REFLECT_ENUM(CaptureTransport)

/// Parse a nonempty override as a reflected route name, otherwise keep the saved choice.
template <class Route>
[[nodiscard]] Route selected_transport(Route saved, const char* override_name) {
  return override_name && *override_name
             ? frameworks::reflection::enum_from_name<Route>(override_name)
             : saved;
}

/// Recognize qualification only for an explicit direct route whose reflected name matches the
/// request.
template <class Route>
[[nodiscard]] bool qualification_attempt(Route selected, const char* request) {
  if constexpr (std::is_same_v<Route, CaptureTransport>) {
    if (selected != CaptureTransport::UsbVramDma)
      return false;
  } else if (selected != DesktopTransport::DesktopVramDma)
    return false;
  return request && std::string_view(request) == frameworks::reflection::enum_name(selected);
}
}  // namespace mmltk::backend::media::capture
