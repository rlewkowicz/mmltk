#pragma once
#include "capture/screen_capture_session.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <array>
#include <cstddef>
#include <vector>

/// EGL import and thread binding support for desktop capture.
namespace mmltk::backend::media::screen_egl {
/// Builds a terminated EGL list of borrowed descriptors, byte offsets, pitches and optional
/// modifiers for up to four validated planes.
template <class Attribute = EGLint>
auto dma_attributes(const capture::ScreenFrame& frame) {
  constexpr std::array fd{EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                          EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
  constexpr std::array offset{EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                              EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
  constexpr std::array pitch{EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                             EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
  constexpr std::array low{EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                           EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
  constexpr std::array high{EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                            EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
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

/// Query texture-compatible modifiers, omitting external-only formats and returning empty on query
/// failure.
inline std::vector<EGLuint64KHR> texture_modifiers(PFNEGLQUERYDMABUFMODIFIERSEXTPROC query,
                                                   EGLDisplay display, EGLint fourcc) {
  EGLint count{};
  if (!query(display, fourcc, 0, nullptr, nullptr, &count) || count <= 0)
    return {};
  std::vector<EGLuint64KHR> values(count);
  std::vector<EGLBoolean> external(count);
  if (!query(display, fourcc, count, values.data(), external.data(), &count))
    return {};
  std::size_t retained{};
  for (EGLint i = 0; i < count; ++i) {
    if (!external[i])
      values[retained++] = values[i];
  }
  values.resize(retained);
  return values;
}

/// Pairs the failed EGL operation with the thread’s captured error code.
struct Failure {
  /// Static operation label, null on success.
  const char* operation{};
  /// EGL error observed immediately after the failed call.
  EGLint error{};

  /// Test whether an operation label identifies a failure.
  explicit operator bool() const noexcept { return operation != nullptr; }
};

/// Select the desktop OpenGL API on the calling thread and preserve its error on failure.
[[nodiscard]] inline Failure select_gl() noexcept {
  if (!eglBindAPI(EGL_OPENGL_API))
    return {"select screen EGL API", eglGetError()};
  return {};
}
/// Policy for restoring a prior EGL context if restoring its client API fails.
enum class AfterApiFailure {
  /// Return the API failure without attempting to rebind the prior context.
  Stop,
  /// Attempt the previous context and surface restoration even after an API error.
  AttemptContextRestore
};

/// Captures the current thread’s EGL state before selecting OpenGL. Callers explicitly restore it
/// and handle retries.
class ThreadBinding final {
public:
  /// Save the calling thread’s display, API, context and surfaces for a temporary binding on the
  /// supplied display.
  explicit ThreadBinding(EGLDisplay display) noexcept : display_(display) {}

  /// Prevent copying a thread-specific restoration snapshot.
  ThreadBinding(const ThreadBinding&) = delete;
  /// Disallow replacing saved EGL state by assignment.
  ThreadBinding& operator=(const ThreadBinding&) = delete;

  /// Make the supplied context current without draw or read surfaces and record whether it
  /// succeeded.
  [[nodiscard]] Failure bind(EGLContext context) noexcept {
    bound_ = eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
    if (!bound_)
      return {"bind screen GL context", eglGetError()};
    return {};
  }

  /// Reselect the client API active when this snapshot was taken.
  [[nodiscard]] Failure restore_api() const noexcept {
    if (!eglBindAPI(previous_api_))
      return {"restore previous EGL API", eglGetError()};
    return {};
  }

  /// Detaches the temporary binding and restores the saved API and surfaces, honoring the selected
  /// policy after API failure and returning any restoration error.
  [[nodiscard]] Failure restore(AfterApiFailure after_api_failure) const noexcept {
    Failure detach;
    if (bound_ && !eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
      detach = {"unbind screen GL context", eglGetError()};
    const auto api = restore_api();
    if (api && after_api_failure == AfterApiFailure::Stop)
      return api;
    if (previous_context_ != EGL_NO_CONTEXT &&
        !eglMakeCurrent(previous_display_, previous_draw_, previous_read_, previous_context_))
      return {"restore previous EGL context and surfaces", eglGetError()};
    return api ? api : detach;
  }

private:
  /// Display used to attach and detach the temporary screen context.
  EGLDisplay display_;
  /// Display associated with the thread’s previous EGL context.
  EGLDisplay previous_display_ = eglGetCurrentDisplay();
  /// Client API selected before the temporary binding.
  EGLenum previous_api_ = eglQueryAPI();
  /// Earlier context to rebind if one was current.
  EGLContext previous_context_ = eglGetCurrentContext();
  /// Draw surface saved alongside the original context.
  EGLSurface previous_draw_ = eglGetCurrentSurface(EGL_DRAW);
  /// Read surface restored with the previous context.
  EGLSurface previous_read_ = eglGetCurrentSurface(EGL_READ);
  /// Tracks whether the latest temporary binding succeeded.
  bool bound_{};
};
}  // namespace mmltk::backend::media::screen_egl
