#pragma once
#include "src/backend/media/capture/screen_capture_session.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <array>
#include <cstddef>
#include <vector>
namespace mmltk::backend::media::screen_egl {
// EGL consumes an FD, byte offset, pitch and optional modifier for each plane.
template <class Attribute = EGLint>
auto dma_attributes(const capture::ScreenFrame& frame) {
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

inline std::vector<EGLuint64KHR> texture_modifiers(PFNEGLQUERYDMABUFMODIFIERSEXTPROC query, EGLDisplay display, EGLint fourcc) {
 EGLint count{};
 if (!query(display, fourcc, 0, nullptr, nullptr, &count) || count <= 0) return {};
 std::vector<EGLuint64KHR> values(count);
 std::vector<EGLBoolean> external(count);
 if (!query(display, fourcc, count, values.data(), external.data(), &count)) return {};
 std::size_t retained{};
 for (EGLint i = 0; i < count; ++i) {
  if (!external[i]) values[retained++] = values[i];
 }
 values.resize(retained);
 return values;
}

struct Failure {
 const char* operation{};
 EGLint error{};
 explicit operator bool() const noexcept { return operation != nullptr; }
};

[[nodiscard]] inline Failure select_gl() noexcept {
 if (!eglBindAPI(EGL_OPENGL_API)) return {"select screen EGL API", eglGetError()};
 return {};
}

enum class AfterApiFailure { Stop, AttemptContextRestore };

// Capture the calling thread before selecting GL, including the surfaces for its
// previous API. The caller owns unwind and any retry after a failed restoration.
class ThreadBinding final {
public:
 explicit ThreadBinding(EGLDisplay display) noexcept : display_(display) {}
 ThreadBinding(const ThreadBinding&) = delete;
 ThreadBinding& operator=(const ThreadBinding&) = delete;

 [[nodiscard]] Failure bind(EGLContext context) noexcept {
  bound_ = eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
  if (!bound_) return {"bind screen GL context", eglGetError()};
  return {};
 }
 [[nodiscard]] Failure restore_api() const noexcept {
  if (!eglBindAPI(previous_api_)) return {"restore previous EGL API", eglGetError()};
  return {};
 }
 [[nodiscard]] Failure restore(AfterApiFailure after_api_failure) const noexcept {
  Failure detach;
  if (bound_ && !eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) detach = {"unbind screen GL context", eglGetError()};
  const auto api = restore_api();
  if (api && after_api_failure == AfterApiFailure::Stop) return api;
  if (previous_context_ != EGL_NO_CONTEXT && !eglMakeCurrent(previous_display_, previous_draw_, previous_read_, previous_context_))
   return {"restore previous EGL context and surfaces", eglGetError()};
  return api ? api : detach;
 }

private:
 EGLDisplay display_;
 EGLDisplay previous_display_ = eglGetCurrentDisplay();
 EGLenum previous_api_ = eglQueryAPI();
 EGLContext previous_context_ = eglGetCurrentContext();
 EGLSurface previous_draw_ = eglGetCurrentSurface(EGL_DRAW);
 EGLSurface previous_read_ = eglGetCurrentSurface(EGL_READ);
 bool bound_{};
};
}  // namespace mmltk::backend::media::screen_egl
