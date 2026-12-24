#pragma once
#include "src/frameworks/reflection/reflection_metadata.h"
#include <cstdint>
#include <string_view>
#include <type_traits>
namespace mmltk::backend::media::capture {
enum class CaptureTransport : std::uint8_t { V4l2, UsbDmaRows, UsbDmaChannels, UsbGdrRows, UsbVramDma, Auto };
enum class DesktopTransport : std::uint8_t { Auto, PipeWire, DesktopVramDma };
MMLTK_REFLECT_ENUM(DesktopTransport)
MMLTK_REFLECT_ENUM(CaptureTransport)
template <class Route>
[[nodiscard]] Route selected_transport(Route saved, const char* override_name) {
 return override_name && *override_name ? frameworks::reflection::enum_from_name<Route>(override_name) : saved;
}
template <class Route>
[[nodiscard]] bool qualification_attempt(Route selected, const char* request) {
 if constexpr (std::is_same_v<Route, CaptureTransport>) {
  if (selected != CaptureTransport::UsbVramDma) return false;
 } else if (selected != DesktopTransport::DesktopVramDma)
  return false;
 return request && std::string_view(request) == frameworks::reflection::enum_name(selected);
}
}  // namespace mmltk::backend::media::capture
