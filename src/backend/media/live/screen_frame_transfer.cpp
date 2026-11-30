#include "detail/screen_frame_transfer.h"
#include "detail/screen_transfer_cuda.h"
#include "src/common/system/time_utils.h"
#include "src/backend/media/capture/screen_dma_attributes.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cuda_gl_interop.h>
#include <drm_fourcc.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
namespace {
using capture::ScreenFrame;
using capture::Status;
using capture::StatusCode;
template <class Function>
Function egl_function(const char* name) {
 return reinterpret_cast<Function>(eglGetProcAddress(name));
}
Status cuda_status(cudaError_t result, const char* action) {
 return result == cudaSuccess ? Status::Ok()
                              : Status{StatusCode::kCudaError, std::string(action) + ": " + cudaGetErrorString(result) + " (CUDA status " + std::to_string(static_cast<int>(result)) + ")"};
}
Status graphics_error(const char* action, unsigned error, StatusCode code = StatusCode::kCudaError) { return {code, std::string(action) + ": " + std::to_string(error)}; }
Status withdrawn_crop() { return {StatusCode::kNotReady, "Live crop change was superseded"}; }
struct Point {
 int x, y;
};
struct Sampling {
 Point origin, dx, dy;
 Sampling(const capture::ScreenGeometry& g, imaging::VisualRegion crop) {
  const int w = static_cast<int>(g.visible.width), h = static_cast<int>(g.visible.height);
  switch (g.transform % 4U) {
   case 0:
    origin = {0, 0};
    dx = {1, 0};
    dy = {0, 1};
    break;
   case 1:
    origin = {w - 1, 0};
    dx = {0, 1};
    dy = {-1, 0};
    break;
   case 2:
    origin = {w - 1, h - 1};
    dx = {-1, 0};
    dy = {0, -1};
    break;
   default:
    origin = {0, h - 1};
    dx = {0, -1};
    dy = {1, 0};
    break;
  }
  if (g.transform & 4U) {
   origin.x = w - 1 - origin.x;
   dx.x = -dx.x;
   dy.x = -dy.x;
  }
  origin.x += static_cast<int>(g.visible.x) + dx.x * static_cast<int>(crop.x) + dy.x * static_cast<int>(crop.y);
  origin.y += static_cast<int>(g.visible.y) + dx.y * static_cast<int>(crop.x) + dy.y * static_cast<int>(crop.y);
 }
};
constexpr char vertex[] = R"(#version 330 core
void main() {
 vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
 gl_Position = vec4(2.0*p-1.0,0.0,1.0);
})";
constexpr char fragment[] = R"(#version 330 core
uniform sampler2D source;
uniform ivec2 origin, dx, dy, region, extent;
out vec4 pixel;
void main() {
 ivec2 p = ivec2(gl_FragCoord.xy)*region/extent;
 pixel = texelFetch(source, origin+dx*p.x+dy*p.y, 0);
})";
GLuint shader(GLenum type, const char* text) {
 GLuint result = glCreateShader(type);
 glShaderSource(result, 1, &text, nullptr);
 glCompileShader(result);
 GLint ok{};
 glGetShaderiv(result, GL_COMPILE_STATUS, &ok);
 if (!ok) {
  glDeleteShader(result);
  return 0;
 }
 return result;
}
struct Current {
 EGLDisplay display, previous_display = eglGetCurrentDisplay();
 EGLenum api = eglQueryAPI();
 EGLContext previous = eglGetCurrentContext();
 EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
 bool bound{};
 Status bind(EGLContext context) {
  bound = eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
  return bound ? Status{} : graphics_error("bind screen GL context", eglGetError());
 }
 Status restore() const {
  Status failure;
  if (bound && !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) failure = graphics_error("unbind screen GL context", eglGetError());
  if (!eglBindAPI(api)) return graphics_error("restore previous EGL API", eglGetError());
  if (previous != EGL_NO_CONTEXT && !eglMakeCurrent(previous_display, draw, read, previous)) return graphics_error("restore previous EGL context and surfaces", eglGetError());
  return failure;
 }
 template <class Operation>
 Status run(bool& unsafe, Operation operation) {
  if (!eglBindAPI(EGL_OPENGL_API)) return graphics_error("select screen EGL API", eglGetError());
  Status result;
  try {
   result = operation();
  } catch (...) {
   auto restored = restore();
   if (restored.ok()) throw;
   unsafe = true;
   return restored;
  }
  auto restored = restore();
  if (restored.ok()) return result;
  unsafe = true;
  if (!result.ok()) restored.message += " (" + result.message + ")";
  return restored;
 }
};
}  // namespace
struct ScreenFrameTransfer::Impl {
 int device;
 EGLDisplay display = EGL_NO_DISPLAY;
 EGLContext context = EGL_NO_CONTEXT;
 EGLImageKHR imported = EGL_NO_IMAGE_KHR;
 bool initialized{};
 PFNEGLCREATEIMAGEKHRPROC create_image{};
 PFNEGLDESTROYIMAGEKHRPROC destroy_image{};
 using BindImage = void (*)(GLenum, void*);
 BindImage bind_image{};
 GLuint program{}, vao{}, framebuffer{}, input{}, destination{};
 int origin_uniform{}, dx_uniform{}, dy_uniform{}, region_uniform{}, extent_uniform{};
 unsigned width{}, height{};
 cudaGraphicsResource_t graphics{}, candidate_registration{};
 GLuint candidate_texture{};
 cudaTextureObject_t reader{};
 cudaEvent_t done{};
 std::optional<ScreenTransferTiming> timing;
 std::array<cudaEvent_t, 4> timing_events{};
 bool timing_recorded{};
 void stamp(unsigned index, cudaStream_t stream) {
  if (!timing_recorded) return;
  auto& event = timing_events[index];
  if ((!event && cudaEventCreate(&event) != cudaSuccess) || cudaEventRecord(event, stream) != cudaSuccess) timing_recorded = false;
 }
 ScreenCopyTarget target{};
 bool pending{}, recorded{}, mapped{}, drew{};
 bool release_failed{};
 capture::ScreenFrameLease held;
 std::shared_ptr<const void> unsafe_source;
 cudaError_t last_error = cudaSuccess;
 std::unique_ptr<frameworks::gpu::PinnedHostBuffer> pinned;
 std::vector<capture::ScreenDmaFormat> formats;
 Status checked(cudaError_t value, const char* action) {
  if (value != cudaSuccess) last_error = value;
  return cuda_status(value, action);
 }
 explicit Impl(int selected) : device(selected) {
  int active{};
  if (cudaGetDevice(&active) != cudaSuccess || active != selected) throw std::runtime_error("screen transfer requires the active Live CUDA device");
  const auto status = cudaEventCreateWithFlags(&done, cudaEventDisableTiming);
  if (status != cudaSuccess) throw std::runtime_error(cuda_status(status, "create screen completion event").message);
 }
 template <class Operation>
 Status with_context(Operation operation) {
  Current current{display};
  return current.run(release_failed, [&]() -> Status {
   if (auto bound = current.bind(context); !bound.ok()) return bound;
   return operation();
  });
 }
 Status probe() {
  auto devices = egl_function<PFNEGLQUERYDEVICESEXTPROC>("eglQueryDevicesEXT");
  auto attribute = egl_function<PFNEGLQUERYDEVICEATTRIBEXTPROC>("eglQueryDeviceAttribEXT");
  auto platform = egl_function<PFNEGLGETPLATFORMDISPLAYEXTPROC>("eglGetPlatformDisplayEXT");
  auto query_formats = egl_function<PFNEGLQUERYDMABUFFORMATSEXTPROC>("eglQueryDmaBufFormatsEXT");
  auto query_modifiers = egl_function<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>("eglQueryDmaBufModifiersEXT");
  create_image = egl_function<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR");
  destroy_image = egl_function<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR");
  bind_image = egl_function<BindImage>("glEGLImageTargetTexture2DOES");
  if (!devices || !attribute || !platform || !query_formats || !query_modifiers || !create_image || !destroy_image || !bind_image) return {};
  EGLint count{};
  if (!devices(0, nullptr, &count) || !count) return {};
  std::vector<EGLDeviceEXT> inventory(count);
  if (!devices(count, inventory.data(), &count)) return {};
  for (auto d : inventory) {
   EGLAttrib index{};
   if (attribute(d, EGL_CUDA_DEVICE_NV, &index) && index == device) {
    display = platform(EGL_PLATFORM_DEVICE_EXT, d, nullptr);
    break;
   }
  }
  if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) return {};
  initialized = true;
  Current current{display};
  return current.run(release_failed, [&]() -> Status {
   EGLConfig config{};
   const EGLint config_attributes[]{EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   if (!eglChooseConfig(display, config_attributes, &config, 1, &count) || !count) return {};
   const EGLint attributes[]{EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
   context = eglCreateContext(display, config, EGL_NO_CONTEXT, attributes);
   if (context == EGL_NO_CONTEXT || !current.bind(context).ok()) return {};
   std::array<int, 16> linked{};
   unsigned linked_count{};
   if (cudaGLGetDevices(&linked_count, linked.data(), linked.size(), cudaGLDeviceListAll) != cudaSuccess ||
       std::find(linked.begin(), linked.begin() + linked_count, device) == linked.begin() + linked_count)
    return {};
   GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = shader(GL_FRAGMENT_SHADER, fragment);
   if (vs && fs) {
    program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
   }
   glDeleteShader(vs);
   glDeleteShader(fs);
   GLint linked_program{};
   if (program) glGetProgramiv(program, GL_LINK_STATUS, &linked_program);
   if (!linked_program) return {};
   origin_uniform = glGetUniformLocation(program, "origin");
   dx_uniform = glGetUniformLocation(program, "dx");
   dy_uniform = glGetUniformLocation(program, "dy");
   region_uniform = glGetUniformLocation(program, "region");
   extent_uniform = glGetUniformLocation(program, "extent");
   glGenVertexArrays(1, &vao);
   glGenFramebuffers(1, &framebuffer);
   glGenTextures(1, &input);
   // Check actual registration before advertising any producer-side allocation.
   if (auto status = resize(1, 1, {}); !status.ok()) return release_failed ? status : Status{};
   if (!query_formats(display, 0, nullptr, &count) || count <= 0) return {};
   std::vector<EGLint> fourcc(count);
   if (!query_formats(display, count, fourcc.data(), &count)) return {};
   for (const EGLint format : fourcc) {
    EGLint n{};
    if (!query_modifiers(display, format, 0, nullptr, nullptr, &n) || n <= 0) continue;
    std::vector<EGLuint64KHR> values(n);
    std::vector<EGLBoolean> external(n);
    if (!query_modifiers(display, format, n, values.data(), external.data(), &n)) continue;
    for (int i = 0; i < n; ++i)
     if (!external[i]) formats.push_back({static_cast<unsigned>(format), values[i]});
   }
   return {};
  });
 }
 Status resize(unsigned w, unsigned h, std::stop_token withdrawn) {
  if (w <= width && h <= height && graphics) return {};
  const auto allocating = common::logging::enabled(spdlog::level::trace) ? common::system::steady_clock_now_ns() : 0;
  glGenTextures(1, &candidate_texture);
  glBindTexture(GL_TEXTURE_2D, candidate_texture);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, candidate_texture, 0);
  const auto completeness = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  Status status;
  if (auto error = glGetError(); error != GL_NO_ERROR) {
   status = graphics_error("allocate screen GL output", error, error == GL_OUT_OF_MEMORY ? StatusCode::kCapacityRefused : StatusCode::kCudaError);
  } else if (completeness != GL_FRAMEBUFFER_COMPLETE) {
   status = graphics_error("incomplete screen GL output framebuffer", completeness);
  } else {
   const auto result = cudaGraphicsGLRegisterImage(&candidate_registration, candidate_texture, GL_TEXTURE_2D, cudaGraphicsRegisterFlagsReadOnly);
   status = cuda_status(result, "register screen GL output with CUDA");
   if (result == cudaErrorMemoryAllocation)
    status.code = StatusCode::kCapacityRefused;
   else if (result != cudaSuccess)
    last_error = result;
  }
  if (status.ok() && withdrawn.stop_requested()) {
   status = checked(cudaGraphicsUnregisterResource(candidate_registration), "retire superseded screen GL registration");
   if (!status.ok()) {
    release_failed = true;
    return status;
   }
   candidate_registration = nullptr;
   status = withdrawn_crop();
  }
  if (!status.ok()) {
   // The old registration remains usable. Restore its attachment before
   // promising a recoverable refusal, even when allocation failed partway.
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, destination, 0);
   glDeleteTextures(1, &candidate_texture);
   const GLenum restored = graphics ? glCheckFramebufferStatus(GL_FRAMEBUFFER) : GL_FRAMEBUFFER_COMPLETE;
   const auto error = glGetError();
   if (error != GL_NO_ERROR || restored != GL_FRAMEBUFFER_COMPLETE) {
    release_failed = true;
    auto rollback = graphics_error("restore screen output after allocation failure", error != GL_NO_ERROR ? error : restored);
    rollback.message += " (" + status.message + ")";
    last_error = cudaSuccess;  // This physical failure was reported by GL.
    return rollback;
   }
   candidate_texture = 0;
   return status;
  }
  if (graphics) {
   status = checked(cudaGraphicsUnregisterResource(graphics), "retire prior registered screen GL output");
   if (!status.ok()) {
    release_failed = true;  // Both registrations and their textures remain owned.
    return status;
   }
   graphics = nullptr;
  }
  glDeleteTextures(1, &destination);
  if (auto error = glGetError(); error != GL_NO_ERROR) {
   release_failed = true;
   return graphics_error("retire prior screen GL texture", error);
  }
  graphics = std::exchange(candidate_registration, nullptr);
  destination = std::exchange(candidate_texture, 0);
  width = w;
  height = h;
  if (allocating) common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   log.trace(R"({{"event":"live.screen.ingress_allocated","storage":"registered_gl","extent":[{},{}],"slots":1,"started_ns":{},"allocated_ns":{}}})",
    w, h, allocating, common::system::steady_clock_now_ns());
  });
  return {};
 }
 Status prepare_pages(std::size_t required, std::stop_token withdrawn) {
  if (pinned && pinned->capacity_bytes() >= required) return {};
  // The registered-pages owner reserves for both registration and context
  // restoration. Observe a failure there even during partial construction.
  std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner> registration;
  try {
   registration = std::make_shared<frameworks::gpu::TerminalCudaRetirementOwner>(2U);
   auto candidate = frameworks::gpu::PinnedHostBuffer::ForCurrentDevice(false, registration);
   if (!candidate->try_ensure_bytes(required)) return {StatusCode::kCapacityRefused, "Insufficient memory to register screen transfer pages for " + std::to_string(required) + " bytes"};
   if (withdrawn.stop_requested()) {
    const auto rollback = checked(static_cast<cudaError_t>(candidate->ReleaseSettled()), "retire superseded registered screen pages");
    if (rollback.ok()) return withdrawn_crop();
    release_failed = true;
    return rollback;
   }
   if (pinned) {
    auto result = checked(static_cast<cudaError_t>(pinned->ReleaseSettled()), "retire settled screen pages");
    if (!result.ok()) {
     release_failed = true;
     const auto rollback = candidate->ReleaseSettled();
     if (rollback != CUDA_SUCCESS) result.message += " (unused screen pages also failed to retire with CUDA status " + std::to_string(rollback) + ")";
     return result;
    }
   }
   pinned = std::move(candidate);
  } catch (const std::bad_alloc&) {
   if (release_failed) return cuda_status(last_error, "retire screen page allocation");
   if (!registration || registration->admission_open()) return {StatusCode::kCapacityRefused, "Insufficient memory for screen transfer pages"};
   release_failed = true;
   last_error = registration->fact().first_failure;
   return cuda_status(last_error, "restore screen page allocation");
  } catch (const std::exception& error) {
   if (registration && !registration->admission_open()) {
    release_failed = true;
    last_error = registration->fact().first_failure;
   }
   return {StatusCode::kCudaError, std::string("prepare device-local registered screen pages: ") + error.what()};
  }
  return {};
 }
 Status shm(const ScreenFrame& frame, imaging::VisualRegion crop, const Sampling& map) {
  const auto& dst = *target.allocation;
  const std::size_t row = static_cast<std::size_t>(target.width) * 3;
  auto* const staging = static_cast<std::uint8_t*>(pinned->data());
  const auto& plane = frame.planes[0];
  const auto step = [&](Point p) -> std::ptrdiff_t { return static_cast<std::ptrdiff_t>(p.y) * plane.stride + static_cast<std::ptrdiff_t>(p.x) * frame.bytes_per_pixel; };
  const auto dx = step(map.dx), dy = step(map.dy);
  const auto* origin = plane.first_row + step(map.origin);
  for (unsigned y = 0; y < target.height; ++y) {
   const auto* line = origin + dy * static_cast<std::ptrdiff_t>(y * crop.height / target.height);
   auto* output = staging + y * row;
   if (dx == 3 && frame.bgr && crop.width == target.width) {
    std::memcpy(output, line, row);
    continue;
   }
   for (unsigned x = 0; x < target.width; ++x) {
    const auto* pixel = line + dx * static_cast<std::ptrdiff_t>(x * crop.width / target.width);
    output[3 * x] = pixel[frame.bgr ? 0 : 2];
    output[3 * x + 1] = pixel[1];
    output[3 * x + 2] = pixel[frame.bgr ? 2 : 0];
   }
  }
  pending = true;
  return checked(cudaMemcpy2DAsync(dst.bgr, dst.pitch, staging, row, row, target.height, cudaMemcpyHostToDevice, dst.stream), "upload sampled screen");
 }
 Status draw(const ScreenFrame& frame, imaging::VisualRegion crop, const Sampling& map) {
  const auto& dst = *target.allocation;
  if (timing) timing->import_begin = common::system::steady_clock_now_ns();
  const auto attributes = capture::screen_dma_attributes(frame);
  glBindTexture(GL_TEXTURE_2D, input);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("prepare screen input texture", error);
  imported = create_image(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
  if (imported == EGL_NO_IMAGE_KHR) {
   const auto error = eglGetError();
   const bool incompatible = error == EGL_BAD_MATCH || error == EGL_BAD_ATTRIBUTE || error == EGL_BAD_PARAMETER || error == EGL_BAD_ACCESS;
   return graphics_error("import screen DMA-BUF", error, incompatible ? StatusCode::kUnsupported : StatusCode::kCudaError);
  }
  bind_image(GL_TEXTURE_2D, imported);
  const auto binding = glGetError();
  if (!destroy_image(display, imported)) {
   release_failed = true;
   return graphics_error("release imported screen EGL image", eglGetError());
  }
  imported = EGL_NO_IMAGE_KHR;
  if (binding != GL_NO_ERROR) return graphics_error("bind screen DMA-BUF to 2D texture", binding, binding == GL_INVALID_OPERATION ? StatusCode::kUnsupported : StatusCode::kCudaError);
  if (timing) timing->imported = common::system::steady_clock_now_ns();
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glDisable(GL_DITHER);
  glViewport(0, 0, target.width, target.height);
  glUseProgram(program);
  glUniform2i(origin_uniform, map.origin.x, map.origin.y);
  glUniform2i(dx_uniform, map.dx.x, map.dx.y);
  glUniform2i(dy_uniform, map.dy.x, map.dy.y);
  glUniform2i(region_uniform, crop.width, crop.height);
  glUniform2i(extent_uniform, target.width, target.height);
  glBindVertexArray(vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  drew = true;
  if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("draw sampled screen to output framebuffer", error);
  // The producer and EGL use implicit DMA-BUF fences. CUDA mapping orders the
  // consuming stream after the GL draw. No explicit-sync metadata is negotiated.
  if (timing) {
   timing->drawn = common::system::steady_clock_now_ns();
   timing_recorded = true;
   stamp(0, dst.stream);
  }
  pending = true;
  auto s = checked(cudaGraphicsMapResources(1, &graphics, dst.stream), "map screen GL storage");
  if (!s.ok()) return s;
  if (timing) {
   timing->mapped = common::system::steady_clock_now_ns();
   stamp(1, dst.stream);
  }
  mapped = true;
  cudaArray_t array{};
  s = checked(cudaGraphicsSubResourceGetMappedArray(&array, graphics, 0, 0), "access screen array");
  if (!s.ok()) return s;
  cudaResourceDesc resource{};
  resource.resType = cudaResourceTypeArray;
  resource.res.array.array = array;
  cudaTextureDesc sampling{};
  sampling.readMode = cudaReadModeElementType;
  s = checked(cudaCreateTextureObject(&reader, &resource, &sampling, nullptr), "create screen texel reader");
  if (!s.ok()) return s;
  s = checked(pack_screen_bgr(reader, dst.bgr, dst.pitch, target.width, target.height, dst.stream), "pack screen BGR");
  if (!s.ok()) return s;
  if (timing) {
   timing->packed = common::system::steady_clock_now_ns();
   stamp(2, dst.stream);
  }
  s = checked(cudaGraphicsUnmapResources(1, &graphics, dst.stream), "unmap screen GL storage");
  mapped = !s.ok();
  if (timing && s.ok()) {
   timing->unmapped = common::system::steady_clock_now_ns();
   stamp(3, dst.stream);
  }
  return s;
 }
 Status settle(Status* rejected = nullptr, ScreenTransferTiming* observation = nullptr) {
  Status status{};
  if (pending) status = checked(recorded ? cudaEventSynchronize(done) : cudaStreamSynchronize(target.allocation->stream), "settle screen transfer");
  // A remaining unmap uses the issuing stream. Otherwise the destination is
  // independent of all later GL/source or local-handle retirement.
  if (status.ok() && !mapped) target = {};
  if (drew && (!recorded || !status.ok())) {
   const auto source_read = with_context([&]() -> Status {
    glFinish();
    if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("settle screen GL source read", error);
    return {};
   });
   if (!source_read.ok()) {
    if (status.ok()) return source_read;
    status.message += " (" + source_read.message + ")";
    return status;
   }
  }
  // GL has finished with the producer here, even if retirement of a CUDA
  // destination handle subsequently fails. Only an unproved source read above
  // leaves held installed for terminal quarantine.
  auto completed = std::move(held);
  drew = false;
  if (!status.ok()) return status;
  if (reader) {
   status = checked(cudaDestroyTextureObject(reader), "release screen texel reader");
   if (!status.ok()) return status;
   reader = 0;
  }
  if (mapped) {
   status = with_context([&]() -> Status {
    const auto stream = target.allocation->stream;
    auto unmapped = checked(cudaGraphicsUnmapResources(1, &graphics, stream), "retire mapped screen storage");
    if (!unmapped.ok()) return unmapped;
    mapped = false;
    return checked(cudaStreamSynchronize(stream), "settle screen unmap");
   });
   if (!status.ok()) return status;
   target = {};
  }
  if (rejected) {
   if (!completed.reject_dma(*rejected)) *rejected = {StatusCode::kNotRunning, "screen source closed during input rejection: " + rejected->message};
  } else if (recorded)
   completed.confirm_transfer();
  if (timing && observation && recorded) {
   if (timing_recorded) {
    for (unsigned i = 0; i < timing->cuda_ms.size(); ++i) {
     float elapsed{};
     if (cudaEventElapsedTime(&elapsed, timing_events[i], timing_events[i + 1]) == cudaSuccess) timing->cuda_ms[i] = elapsed;
    }
   }
   *observation = *timing;
  }
  timing.reset();
  timing_recorded = false;
  pending = false;
  recorded = false;
  return {};
 }
 Status close() {
  auto status = settle();
  if (!status.ok()) return status;
  if (graphics) {
   status = with_context([&] { return checked(cudaGraphicsUnregisterResource(graphics), "retire registered screen storage"); });
   if (!status.ok()) return status;
   graphics = nullptr;
  }
  // This private, unshared context owns every GL object, including objects
  // from an incomplete interop probe. CUDA registration is retired first.
  if (context != EGL_NO_CONTEXT) {
   if (eglGetCurrentContext() == context && !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) return graphics_error("unbind screen GL context", eglGetError());
   if (!eglDestroyContext(display, context)) return graphics_error("destroy screen GL context", eglGetError());
   context = EGL_NO_CONTEXT;
  }
  if (initialized) {
   if (!eglTerminate(display)) return graphics_error("release screen EGL display", eglGetError());
   initialized = false;
  }
  if (pinned) {
   status = checked(static_cast<cudaError_t>(pinned->ReleaseSettled()), "release settled screen pages");
   if (!status.ok()) return status;
   pinned.reset();
  }
  for (auto& event : timing_events) {
   if (!event) continue;
   status = checked(cudaEventDestroy(event), "release screen timing event");
   if (!status.ok()) return status;
   event = nullptr;
  }
  if (done) {
   status = checked(cudaEventDestroy(done), "release screen completion event");
   if (!status.ok()) return status;
   done = nullptr;
  }
  return {};
 }
};
ScreenFrameTransfer::ScreenFrameTransfer(int device, frameworks::gpu::TerminalCudaRetirementAuthority& retirement)
    : retirement_(frameworks::gpu::ReserveTerminalCudaLease(retirement)), impl_(std::make_shared<Impl>(device)) {
 try {
  const auto status = impl_->probe();
  if (impl_->release_failed) {
   quarantine(status);
   throw std::runtime_error(status.message);
  }
  impl_->last_error = cudaSuccess;
 } catch (...) {
  static_cast<void>(close());
  throw;
 }
}
void ScreenFrameTransfer::quarantine(Status failure) {
 failure_ = std::move(failure);
 if (impl_->held) impl_->unsafe_source = std::move(impl_->held).quarantine(failure_);
 auto cause = impl_->last_error == cudaSuccess ? cudaErrorUnknown : impl_->last_error;
 std::move(retirement_).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), cause);
}
ScreenFrameTransfer::~ScreenFrameTransfer() {
 if (impl_) static_cast<void>(close());
}
capture::Status ScreenFrameTransfer::lose_authority(cudaError_t failure) {
 if (impl_) {
  impl_->last_error = failure;
  // CPU sampling and neutral fills have no outstanding source read.
  if (!impl_->drew) impl_->held = {};
  quarantine({StatusCode::kCudaError, "cannot enter screen transfer retirement scope: " + std::to_string(static_cast<int>(failure))});
 }
 return failure_;
}
capture::Status ScreenFrameTransfer::close() {
 if (!impl_) return failure_;
 impl_->last_error = cudaSuccess;
 auto status = impl_->close();
 if (!status.ok())
  quarantine(status);
 else {
  impl_.reset();
  retirement_ = {};
 }
 return status;
}
const std::vector<capture::ScreenDmaFormat>& ScreenFrameTransfer::dma_formats() const {
 static const std::vector<capture::ScreenDmaFormat> empty;
 return impl_ ? impl_->formats : empty;
}
capture::Status ScreenFrameTransfer::settle(ScreenTransferTiming* timing) {
 if (!impl_) return failure_;
 auto status = impl_->settle(nullptr, timing);
 if (!status.ok()) quarantine(status);
 return status;
}
capture::Status ScreenFrameTransfer::prepare(capture::ScreenStorage storage, imaging::VisualExtent extent, std::stop_token withdrawn) {
 if (auto status = settle(); !status.ok()) return status;
 return reserve(storage, extent, withdrawn);
}
capture::Status ScreenFrameTransfer::reserve(capture::ScreenStorage storage, imaging::VisualExtent extent, std::stop_token withdrawn) {
 if (!impl_) return {StatusCode::kNotRunning, "screen transfer is closed"};
 if (!extent.valid() || extent.width > 32768 || extent.height > 32768) return {StatusCode::kInvalidArgument, "invalid screen transfer extent"};
 if (withdrawn.stop_requested()) return withdrawn_crop();
 impl_->last_error = cudaSuccess;
 Status status;
 if (storage == capture::ScreenStorage::SharedMemory) {
  status = impl_->prepare_pages(static_cast<std::size_t>(extent.width) * extent.height * 3U, withdrawn);
 } else if (!impl_->graphics || extent.width > impl_->width || extent.height > impl_->height) {
  status = impl_->with_context([&] { return impl_->resize(extent.width, extent.height, withdrawn); });
 }
 if (impl_->release_failed) quarantine(status);
 return status;
}
capture::Status ScreenFrameTransfer::submit(capture::ScreenFrameLease lease, imaging::VisualRegion crop, ScreenCopyTarget dst) {
 if (auto status = settle(); !status.ok()) return status;
 if (!impl_) return {StatusCode::kNotRunning, "screen transfer is closed"};
 if (!lease || !dst.allocation || !dst.allocation->bgr || !dst.allocation->stream || !dst.width || !dst.height || dst.width > 32768 || dst.height > 32768 || dst.width > dst.allocation->width ||
     dst.height > dst.allocation->height || dst.allocation->pitch < static_cast<std::size_t>(dst.width) * 3 || dst.allocation->pitch > std::numeric_limits<std::size_t>::max() / dst.height)
  return {StatusCode::kInvalidArgument, "invalid screen transfer destination"};
 const auto& frame = lease.frame();
 const auto& geometry = frame.geometry;
 if (!crop.fits_within({geometry.width(), geometry.height()})) return {StatusCode::kInvalidArgument, "screen crop exceeds source geometry"};
 if (auto status = reserve(frame.storage, {dst.width, dst.height}, {}); !status.ok()) return status;
 Sampling mapping(geometry, crop);
 impl_->target = std::move(dst);
 const auto& target = impl_->target;
 const auto& storage = *target.allocation;
 impl_->last_error = cudaSuccess;
 Status status;
 impl_->held = std::move(lease);
 if (common::logging::enabled(spdlog::level::trace)) impl_->timing.emplace();
 if (frame.neutral) {
  impl_->pending = true;
  status = impl_->checked(cudaMemset2DAsync(storage.bgr, storage.pitch, 0, static_cast<std::size_t>(target.width) * 3, target.height, storage.stream), "publish neutral screen");
 } else if (frame.storage == capture::ScreenStorage::SharedMemory)
  status = impl_->shm(frame, crop, mapping);
 else
  status = impl_->with_context([&] { return impl_->draw(frame, crop, mapping); });
 if (status.ok()) {
  status = impl_->checked(cudaEventRecord(impl_->done, storage.stream), "record screen completion");
  impl_->recorded = status.ok();
 }
 if (!status.ok()) {
  // Keep the issuing lease until the last device read settles. Only then
  // remove its failed combination from the source's future offers.
  if (status.code == StatusCode::kUnsupported)
   common::logging::observe("live", spdlog::level::debug,
    [&](auto& log) { log.debug(R"({{"event":"live.screen.dma_rejected","fourcc":{},"modifier":{},"reason":"{}"}})", frame.format.fourcc, frame.format.modifier, status.message); });
  auto settlement = impl_->settle(status.code == StatusCode::kUnsupported ? &status : nullptr);
  if (!settlement.ok()) {
   quarantine(settlement);
   return settlement;
  } else if (impl_->release_failed)
   quarantine(status);
 }
 return status;
}
}  // namespace mmltk::backend::media::live
