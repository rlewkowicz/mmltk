#pragma once
#include "src/frameworks/reflection/reflection_metadata.h"
#include <cstdint>
#include "src/frameworks/gpu/image/image_geometry.h"
namespace mmltk::frameworks::gpu {
MMLTK_REFLECT_ENUM(SourceChannels)
}
#include <type_traits>
#include <string_view>
namespace mmltk::backend::media::capture {
enum class CaptureTransport : std::uint8_t { V4l2, UsbDmaRows, UsbDmaChannels, UsbGdrRows, UsbVramDma, Auto };
enum class DesktopTransport : std::uint8_t { Auto, PipeWire, DesktopVramDma };
MMLTK_REFLECT_ENUM(DesktopTransport)
MMLTK_REFLECT_ENUM(CaptureTransport)
struct CaptureSelection final {
 CaptureTransport camera=CaptureTransport::Auto;
 DesktopTransport desktop=DesktopTransport::Auto;
 frameworks::gpu::SourceChannels clean_order=frameworks::gpu::SourceChannels::Bgr;
 [[nodiscard]] constexpr bool valid_order() const noexcept {
  return clean_order==frameworks::gpu::SourceChannels::Rgb || clean_order==frameworks::gpu::SourceChannels::Bgr;
 }
 bool operator==(const CaptureSelection&) const=default;
};
MMLTK_REFLECT_FIELDS(CaptureSelection)
template<class Route>
[[nodiscard]] Route selected_transport(Route saved,const char* override_name) {
 return override_name && *override_name ? frameworks::reflection::enum_from_name<Route>(override_name) : saved;
}
template<class Route>
[[nodiscard]] bool qualification_attempt(Route selected,const char* request) {
 if constexpr (std::is_same_v<Route,CaptureTransport>) {
  if (selected!=CaptureTransport::UsbVramDma) return false;
 } else if (selected!=DesktopTransport::DesktopVramDma) return false;
 return request && std::string_view(request)==frameworks::reflection::enum_name(selected);
}
}  // namespace mmltk::backend::media::capture
