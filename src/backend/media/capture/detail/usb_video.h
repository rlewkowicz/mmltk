#pragma once
#include "src/backend/media/capture/capture_transport.h"
#include "src/backend/media/capture/source_rate.h"
#include "usb_capture.h"
#include <cstdint>
#include <filesystem>
#include <span>
namespace mmltk::backend::media::capture {
struct UsbVideoLimits {
 unsigned width, height, speed_mbps;
 CaptureTransport transport;
};
[[nodiscard]] bool usb_vram_frame_fits(std::uint32_t frame_bytes) noexcept;
// Zero denotes an absent or unrepresentable interval. UVC uses 100 ns ticks.
[[nodiscard]] std::uint32_t usb_video_ticks(SourceRate) noexcept;
[[nodiscard]] SourceRate usb_video_rate(std::uint32_t ticks) noexcept;
// Bind the enumerated maximum to the link floor for subsequent commitments.
// Return the exact rate to request from V4L2, or no rate if none is feasible.
[[nodiscard]] SourceRate usb_video_request(usb_video_mode&, SourceRate enumerated_maximum, SourceRate cap) noexcept;
// Selection uses the active link's descriptors. The opened usbfs device
// must independently confirm the selected mode before interface takeover.
[[nodiscard]] int select_usb_video_mode(std::span<const std::uint8_t>, unsigned configuration, UsbVideoLimits, usb_video_mode&);
[[nodiscard]] int select_usb_video_mode(const std::filesystem::path& usb_device, UsbVideoLimits, usb_video_mode&);
[[nodiscard]] int read_bound_usb_timing(const std::filesystem::path& usb_device, usb_file, usb_video_input_timing&);
}  // namespace mmltk::backend::media::capture
