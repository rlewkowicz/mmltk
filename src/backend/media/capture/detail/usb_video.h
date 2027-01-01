#pragma once
#include "backend/media/capture/capture_transport.h"
#include "backend/media/capture/source_rate.h"
#include "usb_capture.h"
#include <cstdint>
#include <filesystem>
#include <span>

namespace mmltk::backend::media::capture {
/// Constrains direct USB mode selection by requested image size, link speed and capture route.
struct UsbVideoLimits {
  /// Largest acceptable output width in pixels.
  unsigned width;
  /// Largest acceptable output height in pixels.
  unsigned height;
  /// Active USB link rate in megabits per second.
  unsigned speed_mbps;
  /// Route used to filter unsupported pixel formats and frame sizes.
  CaptureTransport transport;
};

/// Check that a nonempty frame fits the VRAM chunk budget including worst-case header space.
[[nodiscard]] bool usb_vram_frame_fits(std::uint32_t frame_bytes) noexcept;
/// Round a frame rate to 100 ns ticks per frame, returning zero for missing or unrepresentable
/// periods.
[[nodiscard]] std::uint32_t usb_video_ticks(SourceRate) noexcept;
/// Convert a UVC period in 100 ns ticks to reduced frames per second, returning an unspecified rate
/// at zero.
[[nodiscard]] SourceRate usb_video_rate(std::uint32_t ticks) noexcept;
/// Applies the enumerated rate and link limits to the mode, preferring the exact cap or leaving
/// rate limiting to ingress. Returns no rate when no candidate is feasible.
[[nodiscard]] SourceRate usb_video_request(usb_video_mode&, SourceRate enumerated_maximum,
                                           SourceRate cap) noexcept;
/// Rank feasible descriptor modes by area, speed up to 120 fps and preference for BGR24, returning
/// an errno on failure. The opened device must independently confirm the mode before interface
/// takeover.
[[nodiscard]] int select_usb_video_mode(std::span<const std::uint8_t>, unsigned configuration,
                                        UsbVideoLimits, usb_video_mode&);
/// Select from the active sysfs configuration for later confirmation against the opened USB device.
[[nodiscard]] int select_usb_video_mode(const std::filesystem::path& usb_device, UsbVideoLimits,
                                        usb_video_mode&);
/// Find the signal extension and decode input timing through the bound video driver without taking
/// control.
[[nodiscard]] int read_bound_usb_timing(const std::filesystem::path& usb_device, usb_file,
                                        usb_video_input_timing&);
}  // namespace mmltk::backend::media::capture
