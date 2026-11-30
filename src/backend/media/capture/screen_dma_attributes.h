#pragma once
#include "src/backend/media/capture/screen_capture_session.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <array>
namespace mmltk::backend::media::capture {
// EGL consumes an FD, byte offset, pitch and optional modifier for each plane.
template <class Attribute = EGLint>
inline auto screen_dma_attributes(const ScreenFrame& frame) {
 constexpr std::array fd{EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
 constexpr std::array offset{EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
 constexpr std::array pitch{EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
 constexpr std::array low{EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
 constexpr std::array high{EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
 std::array<Attribute, 48> attributes{};
 std::size_t n{};
 auto add = [&](int key, int value) {
  attributes[n++] = key;
  attributes[n++] = value;
 };
 add(EGL_WIDTH, frame.geometry.buffer_width);
 add(EGL_HEIGHT, frame.geometry.buffer_height);
 add(EGL_LINUX_DRM_FOURCC_EXT, frame.format.fourcc);
 for (unsigned i = 0; i < frame.plane_count; ++i) {
  const auto& p = frame.planes[i];
  add(fd[i], p.fd);
  add(offset[i], p.offset);
  add(pitch[i], p.stride);
  if (frame.format.modifier != DRM_FORMAT_MOD_INVALID) {
   add(low[i], static_cast<int>(frame.format.modifier));
   add(high[i], static_cast<int>(frame.format.modifier >> 32));
  }
 }
 attributes[n] = EGL_NONE;
 return attributes;
}
}  // namespace mmltk::backend::media::capture
