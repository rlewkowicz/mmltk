#include "detail/screen_frame_transfer.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include <cstdlib>
#include <drm_fourcc.h>
#include "detail/live_device_types.h"
#include "detail/live_physical_retirement.h"
#include "src/common/system/time_utils.h"
#include "src/backend/media/screen_egl.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_priority.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/frameworks/gpu/memory/virtual_device_allocation.h"
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cuda_gl_interop.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <cstring>
#ifdef __SSSE3__
#include <tmmintrin.h>
#endif
#include <cstdio>
#include "live_measurement.h"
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
Status cancelled_transfer() { return {StatusCode::kPermissionCancelled, "Live screen transfer cancelled"}; }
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
uniform bool rgbOrder;
uniform ivec2 origin, dx, dy, region, extent;
out vec4 pixel;
void main() {
 ivec2 cell = ivec2(gl_FragCoord.xy);
 int byteOffset = 4 * cell.x;
 int x = byteOffset / 3;
 ivec2 rowOrigin = origin + dy * (cell.y * region.y / extent.y);
 int sourceX = x * region.x / extent.x;
 vec3 first = texelFetch(source, rowOrigin + dx * sourceX, 0).bgr;
 vec3 second = vec3(0);
 if (x + 1 < extent.x) {
  int nextX = (x + 1) * region.x / extent.x;
  second = nextX == sourceX ? first : texelFetch(source, rowOrigin + dx * nextX, 0).bgr;
 }
 if (rgbOrder) { first=first.bgr; second=second.bgr; }
 int channel = byteOffset % 3;
 if (channel == 0) pixel = vec4(first, second.x);
 else if (channel == 1) pixel = vec4(first.yz, second.xy);
 else pixel = vec4(first.z, second);
})";
constexpr char direct_sample[] = R"(#version 430 core
layout(local_size_x=32, local_size_y=8) in;
layout(r8ui, binding=0) uniform writeonly uimageBuffer destinationBytes;
uniform sampler2D source;
uniform bool rgbOrder;
uniform ivec2 origin, dx, dy, region, extent;
uniform int base, pitch;
void main() {
 ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
 if (any(greaterThanEqual(cell, extent))) return;
 ivec2 point = origin + dx * (cell.x * region.x / extent.x) + dy * (cell.y * region.y / extent.y);
 uvec3 pixel = uvec3(round(texelFetch(source, point, 0).rgb * 255.0));
 if (!rgbOrder) pixel = pixel.bgr;
 int offset = base + cell.y * pitch + cell.x * 3;
 imageStore(destinationBytes, offset, uvec4(pixel.x));
 imageStore(destinationBytes, offset + 1, uvec4(pixel.y));
 imageStore(destinationBytes, offset + 2, uvec4(pixel.z));
})";
// Four RGBA lanes carry four consecutive BGR bytes, including a padded final
// texel. This keeps the packed row within the original texture-width limit.
constexpr unsigned packed_width(unsigned width) { return (width * 3U + 3U) / 4U; }
template <bool Bgr>
void pack_four_byte_row(const std::uint8_t* source, std::uint8_t* output, unsigned pixels) {
#ifdef __SSSE3__
 constexpr int b = Bgr ? 0 : 2, r = 2 - b;
 const auto channels = _mm_setr_epi8(b, 1, r, b + 4, 5, r + 4, b + 8, 9, r + 8, b + 12, 13, r + 12, -1, -1, -1, -1);
 for (; pixels >= 4; pixels -= 4, source += 16, output += 12) {
  const auto block = _mm_loadu_si128(reinterpret_cast<const __m128i*>(source));
  const auto packed = _mm_shuffle_epi8(block, channels);
  std::memcpy(output, &packed, 12);
 }
#endif
 for (; pixels; --pixels, source += 4, output += 3) {
  output[0] = source[Bgr ? 0 : 2];
  output[1] = source[1];
  output[2] = source[Bgr ? 2 : 0];
 }
}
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
// One private GL context and one outstanding draw. Read an earlier query only
// when the driver already has its result. The context owns the query name.
class PackDrawTimer final {
 GLuint query_{};
 bool probed_{};
 performance::LiveMeasurement::Samples* previous_{};

public:
 bool begin() {
  if (!probed_) {
   probed_ = true;
   GLint bits{};
   glGetQueryiv(GL_TIME_ELAPSED, GL_QUERY_COUNTER_BITS, &bits);
   if (glGetError() != GL_NO_ERROR || bits <= 0) return false;
   glGenQueries(1, &query_);
   if (glGetError() != GL_NO_ERROR) query_ = 0;
  }
  if (!query_) return false;
  if (previous_) {
   GLint ready{};
   glGetQueryObjectiv(query_, GL_QUERY_RESULT_AVAILABLE, &ready);
   if (glGetError() != GL_NO_ERROR) query_ = 0;
   if (!query_ || !ready) return false;
   GLuint64 ns{};
   glGetQueryObjectui64v(query_, GL_QUERY_RESULT, &ns);
   if (glGetError() == GL_NO_ERROR) previous_->add(ns);
   previous_ = nullptr;
  }
  glBeginQuery(GL_TIME_ELAPSED, query_);
  if (glGetError() != GL_NO_ERROR) query_ = 0;
  return query_ != 0;
 }
 void end(performance::LiveMeasurement::Samples* samples) {
  glEndQuery(GL_TIME_ELAPSED);
  if (glGetError() == GL_NO_ERROR) previous_ = samples;
 }
};
class ScreenCopyContext final {
public:
 explicit ScreenCopyContext(std::shared_ptr<LiveCudaReleaseStatus> release) : release_(std::move(release)) {
  if (!release_) throw std::invalid_argument("screen execution requires a release authority");
 }
 void initialize(int device, bool primary) {
  if (primary) {
   frameworks::gpu::ensure_cuda_driver_ok(cuCtxGetCurrent(context_.get()), "select shared desktop pool context");
   borrowed_ = true;
   return;
  }
  frameworks::gpu::CudaContextScope current({this, [](void* owner) noexcept { static_cast<ScreenCopyContext*>(owner)->unproved_ = true; }});
  current.Run([&] {
   frameworks::gpu::ensure_cuda_driver_ok(cuCtxCreate(context_.get(), nullptr, CU_CTX_SCHED_AUTO, device), "create screen execution context");
   CUcontext created{};
   const auto detached = cuCtxPopCurrent(&created);
   if (detached != CUDA_SUCCESS) unproved_ = true;
   frameworks::gpu::ensure_cuda_driver_ok(detached, "detach screen execution context");
  });
 }
 ~ScreenCopyContext() {
  const auto failure = unproved_ ? cudaErrorUnknown : !borrowed_ && context_ && *context_ ? static_cast<cudaError_t>(cuCtxDestroy(*context_)) : cudaSuccess;
  if (failure != cudaSuccess) {
   release_->record(failure);
   std::move(custody_).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(context_)), failure);
  }
 }
 [[nodiscard]] CUcontext handle() const noexcept { return *context_; }
 [[nodiscard]] bool valid() const noexcept { return !unproved_; }
 void abandon() noexcept { unproved_ = true; }
 void record(cudaError_t failure) const noexcept { release_->record(failure); }

private:
 std::shared_ptr<LiveCudaReleaseStatus> release_;
 frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 frameworks::gpu::TerminalCudaRetirementLease custody_ = frameworks::gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<CUcontext> context_ = std::make_shared<CUcontext>();
 bool borrowed_{};
 std::atomic_bool unproved_{};
};
class ScreenAllocation final {
public:
 struct Handles {
  std::shared_ptr<ScreenCopyContext> context;
  frameworks::gpu::VirtualDeviceAllocation pixels;
  cudaStream_t stream{};
  cudaEvent_t ready{};
 };
 explicit ScreenAllocation(std::shared_ptr<ScreenCopyContext> context) { handles_->context = std::move(context); }
 ~ScreenAllocation() {
  auto& h = *handles_;
  cudaError_t failure = cudaSuccess;
  const auto remember = [&](cudaError_t status) {
   if (failure == cudaSuccess) failure = status;
  };
  frameworks::gpu::CudaContextScope current({&failure, [](void* value) noexcept { *static_cast<cudaError_t*>(value) = cudaErrorUnknown; }});
  try {
   current.Run([&] {
    if (!h.context->valid()) throw frameworks::gpu::CudaContextFailure(true);
    current.Select(h.context->handle());
    remember(release_live_cuda_handle(h.ready, cudaEventDestroy));
    remember(release_live_cuda_handle(h.stream, cudaStreamDestroy));
    remember(static_cast<cudaError_t>(h.pixels.Release()));
   });
  } catch (...) { remember(current.status() == CUDA_SUCCESS ? cudaErrorUnknown : static_cast<cudaError_t>(current.status())); }
  if (failure != cudaSuccess) {
   h.context->record(failure);
   std::move(custody_).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(handles_)), failure);
  }
 }
 void initialize(int device, imaging::VisualExtent extent, std::size_t pitch, bool direct) {
  auto& h = *handles_;
  frameworks::gpu::ensure_cuda_ok(frameworks::gpu::cuda_stream_create_with_highest_priority(&h.stream, cudaStreamNonBlocking), "create screen slot stream");
  frameworks::gpu::ensure_cuda_ok(cudaEventCreateWithFlags(&h.ready, cudaEventDisableTiming), "create screen slot event");
  if (!direct) frameworks::gpu::ensure_cuda_ok(static_cast<cudaError_t>(h.pixels.Allocate(device, pitch * extent.height)), "allocate screen slot virtual memory");
  view.emplace(reinterpret_cast<std::uint8_t*>(h.pixels.data()), pitch, extent.width, extent.height, h.stream, h.ready);
 }
 std::optional<ScreenCopyTarget::Allocation> view;

private:
 frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 frameworks::gpu::TerminalCudaRetirementLease custody_ = frameworks::gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<Handles> handles_ = std::make_shared<Handles>();
};
}  // namespace
struct ScreenFrameTransfer::Impl {
 int device;
 gpu::DeviceDmaPool* direct{};
 std::shared_ptr<LiveCudaReleaseStatus> release_status;
 std::shared_ptr<Impl> foreign;
 std::unique_ptr<gpu::DeviceDmaPool::PeerWriter> publisher;
 bool foreign_active{};
 std::optional<gpu::DeviceDmaPool::CaptureReservation> reservation;
 std::uint64_t epoch{};
 std::string pci;
 EGLDisplay display = EGL_NO_DISPLAY;
 EGLContext context = EGL_NO_CONTEXT;
 EGLImageKHR imported = EGL_NO_IMAGE_KHR;
 bool initialized{};
 PFNEGLCREATEIMAGEKHRPROC create_image{};
 PFNEGLDESTROYIMAGEKHRPROC destroy_image{};
 using BindImage = void (*)(GLenum, void*);
 BindImage bind_image{};
 GLuint program{}, vao{}, framebuffer{}, destination{};
 GLuint output_memory{}, output_buffer{}, output_image{};
 bool gate_mapped{};
 std::uint32_t output_offset{};
 int base_uniform{}, pitch_uniform{};
 PackDrawTimer pack_timer;
 struct ImportedTexture {
  std::weak_ptr<const void> storage;
  std::uint64_t epoch{};
  decltype(screen_egl::dma_attributes(ScreenFrame{})) attributes{};
  GLuint texture{};
  bool ready{};
 };
 // Bounded by the source buffer pool. Weak identities survive descriptor/address
 // reuse without holding a PipeWire borrow or delaying producer recycling.
 std::vector<ImportedTexture> inputs;
 int order_uniform{}, origin_uniform{}, dx_uniform{}, dy_uniform{}, region_uniform{}, extent_uniform{};
 unsigned width{}, height{};
 cudaGraphicsResource_t graphics{}, candidate_registration{};
 GLuint candidate_texture{};
 std::shared_ptr<ScreenCopyContext> copy_context;
 cudaStream_t copy_stream{};
 cudaEvent_t done{}, destination_available{}, copy_done{};
 bool copy_pending{};
 std::optional<ScreenTransferTiming> timing;
 std::array<cudaEvent_t, 4> timing_events{};
 bool timing_recorded{};
 void stamp(unsigned index, cudaStream_t stream) {
  if (!timing_recorded) return;
  auto& event = timing_events[index];
  if ((!event && cudaEventCreate(&event) != cudaSuccess) || cudaEventRecord(event, stream) != cudaSuccess) timing_recorded = false;
 }
 ScreenCopyTarget target{};
 // For a peer, pending spans Begin through physical source return. A
 // generation acknowledgment clears the writer turn before this can clear.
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
 Status checked(CUresult value, const char* action) {
  if (value == CUDA_SUCCESS) return {};
  last_error = static_cast<cudaError_t>(value);
  const char* message{};
  cuGetErrorString(value, &message);
  return {StatusCode::kCudaError, std::string(action) + ": " + (message ? message : "unknown CUDA driver error") + " (CUDA status " + std::to_string(static_cast<int>(value)) + ")"};
 }
 explicit Impl(int selected, std::shared_ptr<LiveCudaReleaseStatus> release, capture::DesktopTransport route, std::uint32_t windows, std::uint32_t independent, gpu::DeviceDmaPool* origin = nullptr)
     : device(origin ? origin->context().device() : selected), release_status(release), copy_context(std::make_shared<ScreenCopyContext>(std::move(release))) {
  int active{};
  if (cudaGetDevice(&active) != cudaSuccess || active != selected) throw std::runtime_error("screen transfer requires the active Live CUDA device");
  if (route == capture::DesktopTransport::DesktopVramDma) {
   direct = gpu::DeviceDmaSession::Application().Find(selected);
   if (!direct) throw std::runtime_error("strict desktop DMA has no source pool for the selected GPU");
   if (!direct->current_context()) throw std::runtime_error("strict desktop DMA source pool does not match the current CUDA context");
   const auto capability = direct->Recheck();
   if (capability.state != gpu::DmaState::CheckPending || direct->backing().kind != gpu::SourceBacking::ExporterDmaBuf)
    throw std::runtime_error("strict desktop DMA exporter unavailable: " + capability.reason);
   pci = (origin ? origin : direct)->capability().identity.pci;
   if (origin) {
    publisher = std::make_unique<gpu::DeviceDmaPool::PeerWriter>(*origin, *direct);
    gpu::CudaContextScope current({nullptr, nullptr});
    current.Run([&] {
     origin->context().Bind();
     copy_context->initialize(device, true);
    });
    return;
   }
   reservation.emplace(direct->ReserveCapture(windows, independent, 1));
  }
  copy_context->initialize(device, direct != nullptr);
  if (direct) epoch = direct->BeginProducer();
 }
 template <class Operation>
 Status with_copy_context(Operation operation) {
  frameworks::gpu::CudaContextScope current({this, [](void* owner) noexcept {
   auto& self = *static_cast<Impl*>(owner);
   self.release_failed = true;
   self.copy_context->abandon();
  }});
  try {
   return current.Run([&]() -> Status {
    if (copy_context) {
     try {
      current.Select(copy_context->handle());
     } catch (const std::runtime_error&) { return checked(current.status(), "select screen copy context"); }
    }
    return operation();
   });
  } catch (const frameworks::gpu::CudaContextFailure&) {
   release_failed = true;
   return checked(current.status() == CUDA_SUCCESS ? CUDA_ERROR_UNKNOWN : current.status(), "restore screen CUDA context");
  }
 }
 Status initialize_copy_context() {
  // Completion belongs to the receiving device, even for foreign draws.
  const auto initialize_receiver = [&]() -> Status {
   auto result = checked(cudaEventCreateWithFlags(&done, cudaEventDisableTiming), "create screen completion event");
   if (!result.ok()) return result;
   result = checked(cudaEventCreateWithFlags(&destination_available, cudaEventDisableTiming), "create screen destination ordering event");
   if (!result.ok()) return result;
   return result;
  };
  const auto receiver = publisher ? initialize_receiver() : with_copy_context(initialize_receiver);
  if (!receiver.ok()) return receiver;
  return with_copy_context([&]() -> Status {
   auto result = checked(frameworks::gpu::cuda_stream_create_with_highest_priority(&copy_stream, cudaStreamNonBlocking), "create screen copy stream");
   if (!result.ok()) return result;
   if (publisher) return {};
   return checked(cudaEventCreateWithFlags(&copy_done, cudaEventDisableTiming), "create screen copy event");
  });
 }
 template <class Operation>
 Status with_gl_api(Operation operation) {
  screen_egl::ThreadBinding current(display);
  if (const auto error = screen_egl::select_gl()) return graphics_error(error.operation, error.error);
  const auto restore = [&]() -> Status {
   if (const auto error = current.restore(screen_egl::AfterApiFailure::Stop)) {
    release_failed = true;
    return graphics_error(error.operation, error.error);
   }
   return {};
  };
  Status result;
  try {
   result = operation(current);
  } catch (...) {
   auto restored = restore();
   if (restored.ok()) throw;
   return restored;
  }
  auto restored = restore();
  if (restored.ok()) return result;
  if (!result.ok()) restored.message += " (" + result.message + ")";
  return restored;
 }
 template <class Operation>
 Status with_context(Operation operation) {
  return with_copy_context([&] {
   return with_gl_api([&](screen_egl::ThreadBinding& current) -> Status {
    if (const auto error = current.bind(context)) return graphics_error(error.operation, error.error);
    return operation();
   });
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
  return with_copy_context([&] {
   return with_gl_api([&](screen_egl::ThreadBinding& current) -> Status {
    EGLConfig config{};
    const EGLint config_attributes[]{EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    if (!eglChooseConfig(display, config_attributes, &config, 1, &count) || !count) return {};
    const EGLint attributes[]{EGL_CONTEXT_MAJOR_VERSION, direct ? 4 : 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, attributes);
    if (context == EGL_NO_CONTEXT || current.bind(context)) return {};
    std::array<int, 16> linked{};
    unsigned linked_count{};
    if (cudaGLGetDevices(&linked_count, linked.data(), linked.size(), cudaGLDeviceListAll) != cudaSuccess ||
        std::find(linked.begin(), linked.begin() + linked_count, device) == linked.begin() + linked_count)
     return {};
    GLuint vs = direct ? 0 : shader(GL_VERTEX_SHADER, vertex), fs = shader(direct ? GL_COMPUTE_SHADER : GL_FRAGMENT_SHADER, direct ? direct_sample : fragment);
    if (fs && (direct || vs)) {
     program = glCreateProgram();
     if (vs) glAttachShader(program, vs);
     glAttachShader(program, fs);
     glLinkProgram(program);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked_program{};
    if (program) glGetProgramiv(program, GL_LINK_STATUS, &linked_program);
    if (!linked_program) return {};
    order_uniform = glGetUniformLocation(program, "rgbOrder");
    origin_uniform = glGetUniformLocation(program, "origin");
    dx_uniform = glGetUniformLocation(program, "dx");
    dy_uniform = glGetUniformLocation(program, "dy");
    region_uniform = glGetUniformLocation(program, "region");
    extent_uniform = glGetUniformLocation(program, "extent");
    base_uniform = glGetUniformLocation(program, "base");
    pitch_uniform = glGetUniformLocation(program, "pitch");
    glGenVertexArrays(1, &vao);
    glGenFramebuffers(1, &framebuffer);
    // Check actual registration before advertising any producer-side allocation.
    if (auto status = resize(1, 1, {}); !status.ok()) return release_failed || direct ? status : Status{};
    if (direct) {
     if (auto status = prepare_direct(); !status.ok()) return status;
    }
    if (!query_formats(display, 0, nullptr, &count) || count <= 0) return {};
    std::vector<EGLint> fourcc(count);
    if (!query_formats(display, count, fourcc.data(), &count)) return {};
    for (const EGLint format : fourcc) {
     if (direct && format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888 && format != DRM_FORMAT_XBGR8888 && format != DRM_FORMAT_ABGR8888) continue;
     for (const auto modifier : screen_egl::texture_modifiers(query_modifiers, display, format)) formats.push_back({static_cast<unsigned>(format), modifier});
    }
    return {};
   });
  });
 }
 Status prepare_direct() {
  const auto create_memory = egl_function<PFNGLCREATEMEMORYOBJECTSEXTPROC>("glCreateMemoryObjectsEXT");
  const auto import_memory = egl_function<PFNGLIMPORTMEMORYFDEXTPROC>("glImportMemoryFdEXT");
  const auto storage = egl_function<PFNGLBUFFERSTORAGEMEMEXTPROC>("glBufferStorageMemEXT");
  if (!create_memory || !import_memory || !storage) return {StatusCode::kUnsupported, "desktop external-memory functions unavailable"};
  GLint capacity{};
  glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &capacity);
  if (capacity < static_cast<GLint>(gpu::kDmaSourceBytes)) return {StatusCode::kCapacityRefused, "desktop byte view cannot address the fixed source pool"};
  try {
   auto handle = gpu::export_dma_memory(pci, direct->registration_fd(), publisher != nullptr);
   create_memory(1, &output_memory);
   if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("create desktop source memory view", error);
   import_memory(output_memory, direct->backing().resident_bytes, GL_HANDLE_TYPE_OPAQUE_FD_EXT, handle.get());
   if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("import desktop destination backing", error);
   static_cast<void>(handle.release());
  } catch (const std::exception& error) { return {StatusCode::kCudaError, error.what()}; }
  glGenBuffers(1, &output_buffer);
  glBindBuffer(GL_TEXTURE_BUFFER, output_buffer);
  storage(GL_TEXTURE_BUFFER, gpu::kDmaSourceBytes, output_memory, 0);
  glGenTextures(1, &output_image);
  glBindTexture(GL_TEXTURE_BUFFER, output_image);
  glTexBuffer(GL_TEXTURE_BUFFER, GL_R8UI, output_buffer);
  glBindImageTexture(0, output_image, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8UI);
  if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("bind desktop source byte view", error);
  // One four-byte GL-owned control image orders the APIs. Payload storage is
  // the existing source pool; the control image is never sampled or copied.
  auto status = checked(cudaGraphicsMapResources(1, &graphics, copy_stream), "initialize desktop ordering gate");
  gate_mapped = status.ok();
  return status;
 }
 Status resize(unsigned w, unsigned h, std::stop_token withdrawn) {
  if (w <= width && h <= height && graphics) return {};
  const auto allocating = common::logging::enabled(spdlog::level::trace) ? common::system::steady_clock_now_ns() : 0;
  glGenTextures(1, &candidate_texture);
  glBindTexture(GL_TEXTURE_2D, candidate_texture);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, packed_width(w), h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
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
  if (direct)
   if (auto* window = performance::LiveMeasurement::active()) ++window->counters[performance::CounterMetric::desktop_registrations];
  width = w;
  height = h;
  if (allocating)
   common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    log.trace(
     R"({{"event":"live.screen.ingress_allocated","storage":"registered_gl","extent":[{},{}],"slots":1,"started_ns":{},"allocated_ns":{}}})", w, h, allocating, common::system::steady_clock_now_ns());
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
  const bool same_order = frame.bgr == (target.order == gpu::SourceChannels::Bgr);
  const auto* origin = plane.first_row + step(map.origin);
  auto* pack_samples = performance::ScreenPackMeasurement::active();
  const auto pack_begin = pack_samples ? common::system::steady_clock_now_ns() : 0;
  for (unsigned y = 0; y < target.height; ++y) {
   const auto* line = origin + dy * static_cast<std::ptrdiff_t>(y * crop.height / target.height);
   auto* output = staging + y * row;
   if (dx == 3 && same_order && crop.width == target.width) {
    std::memcpy(output, line, row);
    continue;
   }
   if (frame.bytes_per_pixel == 4 && dx == 4 && crop.width == target.width && crop.height == target.height) {
    if (same_order)
     pack_four_byte_row<true>(line, output, target.width);
    else
     pack_four_byte_row<false>(line, output, target.width);
    continue;
   }
   for (unsigned x = 0; x < target.width; ++x) {
    const auto* pixel = line + dx * static_cast<std::ptrdiff_t>(x * crop.width / target.width);
    output[3 * x] = pixel[same_order ? 0 : 2];
    output[3 * x + 1] = pixel[1];
    output[3 * x + 2] = pixel[same_order ? 2 : 0];
   }
  }
  if (pack_samples) pack_samples->add(common::system::steady_clock_now_ns() - pack_begin);
  pending = true;
  const auto uploaded = checked(cudaMemcpy2DAsync(dst.bgr, dst.pitch, staging, row, row, target.height, cudaMemcpyHostToDevice, dst.stream), "upload sampled screen");
  if (uploaded.ok()) {
   if (auto* window = performance::LiveMeasurement::active()) window->copies[performance::CopyMetric::screen_shm_h2d].add(row, target.height);
  }
  return uploaded;
 }
 bool recognized(const capture::ScreenFrameLease& lease) const {
  const auto identity = lease.storage_identity();
  const auto& frame = lease.frame();
  const auto attributes = screen_egl::dma_attributes(frame);
  return std::ranges::any_of(inputs, [&](const auto& input) {
   return input.ready && input.epoch == frame.format_epoch && !input.storage.expired() && !input.storage.owner_before(identity) && !identity.owner_before(input.storage) &&
          input.attributes == attributes;
  });
 }
 Status select_producer(const capture::ScreenFrameLease& lease) {
  const auto& frame = lease.frame();
  foreign_active = false;
  if (frame.neutral) return {};
  if (!frame.plane_count || frame.plane_count > frame.planes.size()) return {StatusCode::kInternalError, "invalid desktop plane count"};
  if (recognized(lease)) return {};
  if (foreign && foreign->recognized(lease)) {
   if (!foreign->publisher->current()) return {StatusCode::kInternalError, "desktop peer proof withdrawn"};
   foreign_active = true;
   return {};
  }
  // A PRIME failure on the receiver is insufficient evidence of a foreign
  // producer. Require one unique native NVIDIA owner for every plane.
  auto& session = gpu::DeviceDmaSession::Application();
  gpu::DeviceDmaPool* origin = nullptr;
  const auto facts = session.devices();
  for (std::size_t i = 0; i < facts.size(); ++i) {
   auto* candidate = session.Find(static_cast<int>(i));
   if (!candidate || facts[i].state != gpu::DmaState::CheckPending) continue;
   try {
    for (unsigned plane = 0; plane < frame.plane_count; ++plane) gpu::require_local_dma_buffer(facts[i].identity.pci, frame.planes[plane].fd);
   } catch (const std::exception&) { continue; }
   if (origin) return {StatusCode::kInternalError, "ambiguous desktop DMA producer"};
   origin = candidate;
  }
  if (!origin) return {StatusCode::kInternalError, "unknown or mixed desktop DMA plane ownership"};
  if (origin == direct) return {};
  if (!foreign) {
   foreign = std::make_shared<Impl>(device, release_status, capture::DesktopTransport::DesktopVramDma, 0, 0, origin);
   auto status = foreign->initialize_copy_context();
   if (status.ok()) status = foreign->probe();
   if (!status.ok()) return status;
  }
  if (foreign->device != origin->context().device() || !foreign->publisher->current() || std::ranges::find(foreign->formats, frame.format) == foreign->formats.end())
   return {StatusCode::kInternalError, "unqualified desktop peer or incompatible exporter format"};
  foreign_active = true;
  return {};
 }
 Status bind_input(const ScreenFrame& frame, std::stop_token stop) {
  if (stop.stop_requested()) return cancelled_transfer();
  const auto attributes = screen_egl::dma_attributes(frame);
  const auto identity = held.storage_identity();
  const auto same_storage = [&](const auto& entry) { return !entry.storage.owner_before(identity) && !identity.owner_before(entry.storage); };
  if (const auto found = std::ranges::find_if(inputs, same_storage); found != inputs.end() && found->epoch == frame.format_epoch && found->attributes == attributes && found->ready) {
   glBindTexture(GL_TEXTURE_2D, found->texture);
   if (timing) timing->image_begin = timing->image_created = timing->image_bound = common::system::steady_clock_now_ns();
   if (const auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("bind retained screen input texture", error);
   return {};
  }
  for (auto it = inputs.begin(); it != inputs.end();) {
   if (it->storage.expired() || it->epoch != frame.format_epoch || same_storage(*it)) {
    glDeleteTextures(1, &it->texture);
    if (const auto error = glGetError(); error != GL_NO_ERROR) {
     release_failed = true;
     return graphics_error("retire screen input texture", error);
    }
    it = inputs.erase(it);
   } else
    ++it;
  }
  if (direct) {
   if (!frame.format_epoch || !frame.plane_count || frame.plane_count > frame.planes.size() || frame.format.modifier == DRM_FORMAT_MOD_INVALID)
    return {StatusCode::kInternalError, "strict desktop DMA missing format epoch or modifier"};
   try {
    for (unsigned i = 0; i < frame.plane_count; ++i) gpu::require_local_dma_buffer(pci, frame.planes[i].fd);
   } catch (const std::exception& error) { return {StatusCode::kInternalError, std::string("desktop DMA owner changed before texture import: ") + error.what()}; }
  }
  auto& input = inputs.emplace_back(identity, frame.format_epoch, attributes);
  glGenTextures(1, &input.texture);
  glBindTexture(GL_TEXTURE_2D, input.texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("prepare screen input texture", error);
  if (timing) timing->image_begin = common::system::steady_clock_now_ns();
  imported = create_image(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
  if (timing) timing->image_created = common::system::steady_clock_now_ns();
  if (imported == EGL_NO_IMAGE_KHR) {
   const auto error = eglGetError();
   // No source read was issued. A source withdrawn by Stop can no longer be
   // imported; context restoration and settlement below must still succeed.
   if (stop.stop_requested()) return cancelled_transfer();
   const bool incompatible = error == EGL_BAD_MATCH || error == EGL_BAD_ATTRIBUTE || error == EGL_BAD_PARAMETER || error == EGL_BAD_ACCESS;
   return graphics_error("import screen DMA-BUF", error, incompatible ? StatusCode::kUnsupported : StatusCode::kCudaError);
  }
  bind_image(GL_TEXTURE_2D, imported);
  const auto binding = glGetError();
  if (timing) timing->image_bound = common::system::steady_clock_now_ns();
  if (!destroy_image(display, imported)) {
   release_failed = true;
   return graphics_error("release imported screen EGL image", eglGetError());
  }
  imported = EGL_NO_IMAGE_KHR;
  if (binding != GL_NO_ERROR) return graphics_error("bind screen DMA-BUF to 2D texture", binding, binding == GL_INVALID_OPERATION ? StatusCode::kUnsupported : StatusCode::kCudaError);
  input.ready = true;
  return {};
 }
 void sampling_uniforms(imaging::VisualRegion crop, const Sampling& map) const {
  glUseProgram(program);
  glUniform1i(order_uniform, target.order == gpu::SourceChannels::Rgb);
  glUniform2i(origin_uniform, map.origin.x, map.origin.y);
  glUniform2i(dx_uniform, map.dx.x, map.dx.y);
  glUniform2i(dy_uniform, map.dy.x, map.dy.y);
  glUniform2i(region_uniform, crop.width, crop.height);
  glUniform2i(extent_uniform, target.width, target.height);
 }
 Status sample(imaging::VisualRegion crop, const Sampling& map) {
  if (!gate_mapped || !target.direct) return {StatusCode::kInternalError, "missing scoped desktop ordering gate or destination"};
  pending = copy_pending = true;
  auto status = checked(cudaStreamWaitEvent(copy_stream, destination_available, 0), "order desktop slot");
  if (!status.ok()) return status;
  if (timing) {
   timing->direct_pool = true;
   timing_recorded = true;
   stamp(0, copy_stream);
  }
  // Unmap orders this GL write after the destination stream. Mapping the
  // control image afterward orders CUDA after every preceding GL operation.
  status = checked(cudaGraphicsUnmapResources(1, &graphics, copy_stream), "release desktop ordering gate");
  if (!status.ok()) return status;
  gate_mapped = false;
  sampling_uniforms(crop, map);
  glUniform1i(base_uniform, static_cast<int>(output_offset));
  glUniform1i(pitch_uniform, static_cast<int>(target.allocation->pitch));
  if (auto error = glGetError(); error != GL_NO_ERROR) return graphics_error("prepare direct desktop sampling", error);
  auto* pack_samples = performance::ScreenPackMeasurement::active();
  const bool measuring = pack_samples && pack_timer.begin();
  glDispatchCompute((target.width + 31U) / 32U, (target.height + 7U) / 8U, 1);
  drew = true;
  glMemoryBarrier(GL_ALL_BARRIER_BITS);
  const auto drawn = glGetError();
  if (measuring) pack_timer.end(drawn == GL_NO_ERROR ? pack_samples : nullptr);
  if (drawn != GL_NO_ERROR) return graphics_error("sample desktop into source backing", drawn);
  if (timing) timing->drawn = common::system::steady_clock_now_ns();
  status = checked(cudaGraphicsMapResources(1, &graphics, copy_stream), "acquire completed desktop write");
  gate_mapped = status.ok();
  if (!status.ok()) return status;
  if (timing) timing->mapped = common::system::steady_clock_now_ns();
  stamp(1, copy_stream);
  if (auto* window = performance::LiveMeasurement::active()) window->copies[performance::CopyMetric::desktop_conversion].add(target.width * 3UL, target.height);
  if (publisher) {
   try {
    publisher->Publish(copy_stream);
    return {};
   } catch (const std::exception& error) { return {StatusCode::kCudaError, error.what()}; }
  }
  return checked(cudaEventRecord(copy_done, copy_stream), "record desktop source write");
 }
 Status draw(const ScreenFrame& frame, imaging::VisualRegion crop, const Sampling& map, std::stop_token stop) {
  const auto& dst = *target.allocation;
  if (timing) timing->import_begin = common::system::steady_clock_now_ns();
  if (auto status = bind_input(frame, stop); !status.ok()) return status;
  if (timing) timing->imported = common::system::steady_clock_now_ns();
  if (direct) return sample(crop, map);
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glDisable(GL_DITHER);
  glViewport(0, 0, packed_width(target.width), target.height);
  sampling_uniforms(crop, map);
  glBindVertexArray(vao);
  auto* pack_samples = performance::ScreenPackMeasurement::active();
  const auto setup_error = pack_samples ? glGetError() : GL_NO_ERROR;
  const bool measuring = pack_samples && setup_error == GL_NO_ERROR && pack_timer.begin();
  glDrawArrays(GL_TRIANGLES, 0, 3);
  drew = true;
  const auto draw_error = glGetError();
  if (measuring) pack_timer.end(draw_error == GL_NO_ERROR ? pack_samples : nullptr);
  if (const auto error = setup_error != GL_NO_ERROR ? setup_error : draw_error; error != GL_NO_ERROR) return graphics_error("draw sampled screen to output framebuffer", error);
  // The producer and EGL use implicit DMA-BUF fences. CUDA mapping orders the
  // consuming stream after the GL draw. No explicit-sync metadata is negotiated.
  if (timing) {
   timing->drawn = common::system::steady_clock_now_ns();
   timing_recorded = true;
   stamp(0, copy_stream);
  }
  pending = true;
  copy_pending = true;
  auto s = checked(cudaStreamWaitEvent(copy_stream, destination_available, 0), "wait for screen destination use");
  if (!s.ok()) return s;
  s = checked(cudaGraphicsMapResources(1, &graphics, copy_stream), "map screen GL storage");
  if (!s.ok()) return s;
  if (timing) {
   timing->mapped = common::system::steady_clock_now_ns();
   stamp(1, copy_stream);
  }
  mapped = true;
  cudaArray_t array{};
  s = checked(cudaGraphicsSubResourceGetMappedArray(&array, graphics, 0, 0), "access screen array");
  if (!s.ok()) return s;
  if (timing) timing->arrayed = common::system::steady_clock_now_ns();
  CUDA_MEMCPY2D copy{};
  copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
  copy.srcArray = reinterpret_cast<CUarray>(array);
  copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
  copy.dstDevice = reinterpret_cast<CUdeviceptr>(dst.bgr);
  copy.dstPitch = dst.pitch;
  copy.WidthInBytes = static_cast<std::size_t>(target.width) * 3;
  copy.Height = target.height;
  s = checked(cuMemcpy2DAsync(&copy, copy_stream), "copy packed screen BGR to shared storage");
  if (!s.ok()) return s;
  if (auto* window = performance::LiveMeasurement::active()) window->copies[performance::CopyMetric::screen_dma_d2d].add(copy.WidthInBytes, copy.Height);
  if (timing) {
   timing->copied = common::system::steady_clock_now_ns();
   stamp(2, copy_stream);
  }
  s = checked(cudaGraphicsUnmapResources(1, &graphics, copy_stream), "unmap screen GL storage");
  mapped = !s.ok();
  if (timing && s.ok()) {
   timing->unmapped = common::system::steady_clock_now_ns();
   stamp(3, copy_stream);
  }
  if (!s.ok()) return s;
  return checked(cudaEventRecord(copy_done, copy_stream), "record screen GPU handoff");
 }
 Status settle(Status* rejected = nullptr, ScreenTransferTiming* observation = nullptr) {
  Status status{};
  // A failed submission may precede the receiver's wait. Settle the private
  // issuing stream before releasing either the producer or destination lease.
  if (copy_pending && !recorded) status = with_copy_context([&] { return checked(cudaStreamSynchronize(copy_stream), "settle rejected screen copy"); });
  if (pending && status.ok()) status = checked(recorded ? cudaEventSynchronize(done) : cudaStreamSynchronize(target.allocation->stream), "settle screen transfer");
  if (publisher && pending && status.ok()) {
   if (recorded) {
    try {
     publisher->Acknowledge();
    } catch (const std::exception& error) { return {StatusCode::kCudaError, error.what()}; }
   } else
    publisher->DiscardSettled();
  }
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
  if (mapped) {
   status = with_context([&]() -> Status {
    auto unmapped = checked(cudaGraphicsUnmapResources(1, &graphics, copy_stream), "retire mapped screen storage");
    if (!unmapped.ok()) return unmapped;
    mapped = false;
    return checked(cudaStreamSynchronize(copy_stream), "settle screen unmap");
   });
   if (!status.ok()) return status;
   target = {};
  }
  if (rejected) {
   if (!completed.reject_dma(*rejected)) *rejected = {StatusCode::kNotRunning, "screen source closed during input rejection: " + rejected->message};
  } else if (recorded)
   completed.confirm_transfer();
  // Timing reads cannot extend a completed physical handoff.
  pending = false;
  copy_pending = false;
  const bool observed = std::exchange(recorded, false);
  if (timing && observation && observed) {
   if (timing_recorded) {
    status = with_copy_context([&]() -> Status {
     for (unsigned i = 0; i < (timing->direct_pool ? 1U : timing->cuda_ms.size()); ++i) {
      float elapsed{};
      if (cudaEventElapsedTime(&elapsed, timing_events[i], timing_events[i + 1]) == cudaSuccess) timing->cuda_ms[timing->direct_pool ? 1U : i] = elapsed;
     }
     return {};
    });
    if (!status.ok()) return status;
   }
   *observation = *timing;
  }
  timing.reset();
  timing_recorded = false;
  return {};
 }
 Status close() {
  auto status = settle();
  if (!status.ok()) return status;
  if (gate_mapped) {
   status = with_context([&]() -> Status {
    auto result = checked(cudaGraphicsUnmapResources(1, &graphics, copy_stream), "retire desktop ordering gate");
    if (!result.ok()) return result;
    gate_mapped = false;
    return checked(cudaStreamSynchronize(copy_stream), "settle desktop ordering gate");
   });
   if (!status.ok()) return status;
  }
  if (graphics) {
   status = with_context([&] { return checked(cudaGraphicsUnregisterResource(graphics), "retire registered screen storage"); });
   if (!status.ok()) return status;
   graphics = nullptr;
  }
  if (publisher) {
   if (!publisher->Close()) return {StatusCode::kCudaError, "failed to retire peer desktop import"};
   // Input registration and the foreign mapping have both retired. A
   // subsequent event or context error cannot invalidate that release.
   publisher.reset();
  }
  if (direct && epoch && !direct->WithdrawProducer(std::exchange(epoch, 0))) return {StatusCode::kInternalError, "desktop producer epoch changed"};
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
  if (done) {
   status = checked(cudaEventDestroy(done), "release screen completion event");
   if (!status.ok()) return status;
   done = nullptr;
  }
  if (copy_context) {
   status = with_copy_context([&]() -> Status {
    for (auto& event : timing_events) {
     if (!event) continue;
     const auto released = checked(cudaEventDestroy(event), "release screen timing event");
     if (!released.ok()) return released;
     event = nullptr;
    }
    if (copy_done && !publisher) {
     const auto released = checked(cudaEventDestroy(copy_done), "release screen copy event");
     if (!released.ok()) return released;
     copy_done = nullptr;
    }
    if (copy_stream) {
     const auto released = checked(cudaStreamDestroy(copy_stream), "release screen copy stream");
     if (!released.ok()) return released;
     copy_stream = nullptr;
    }
    return {};
   });
   if (!status.ok()) return status;
  }
  if (destination_available) {
   status = checked(cudaEventDestroy(destination_available), "release screen destination ordering event");
   if (!status.ok()) return status;
   destination_available = nullptr;
  }
  return {};
 }
 Status retire_foreign() {
  if (!foreign) return {};
  auto status = foreign->close();
  if (!status.ok()) {
   foreign->release_failed = true;
   return status;
  }
  foreign_active = false;
  foreign.reset();
  return {};
 }
};
ScreenFrameTransfer::ScreenFrameTransfer(int device, frameworks::gpu::TerminalCudaRetirementAuthority& retirement, std::shared_ptr<LiveCudaReleaseStatus> release, capture::DesktopTransport route,
 std::uint32_t windows, std::uint32_t independent)
    : retirement_(frameworks::gpu::ReserveTerminalCudaLease(retirement)), impl_(std::make_shared<Impl>(device, std::move(release), route, windows, independent)) {
 try {
  if (const auto status = impl_->initialize_copy_context(); !status.ok()) {
   if (impl_->release_failed) quarantine(status);
   throw std::runtime_error(status.message);
  }
  const auto status = impl_->probe();
  if (impl_->release_failed) {
   quarantine(status);
   throw std::runtime_error(status.message);
  }
  if (impl_->direct && (impl_->formats.empty() || !status.ok())) throw std::runtime_error("strict desktop DMA has no matching EGL format");
  impl_->last_error = cudaSuccess;
 } catch (...) {
  static_cast<void>(close());
  throw;
 }
}
void ScreenFrameTransfer::quarantine(Status failure) {
 failure_ = std::move(failure);
 auto cause = impl_->last_error;
 auto& peer = impl_->foreign;
 if (peer && (peer->pending || peer->release_failed)) {
  if (cause == cudaSuccess) cause = peer->last_error;
 } else if (peer && !impl_->release_failed) {
  // A receiver-only fault can leave a settled issuer cached. Release it
  // while command authority is intact, preserving the original failure.
  static_cast<void>(impl_->retire_foreign());
 }
 if (peer) {
  if (peer->publisher && (peer->pending || peer->release_failed)) peer->publisher->Quarantine();
  if (peer->held) peer->unsafe_source = std::move(peer->held).quarantine(failure_);
 }
 if (impl_->held) impl_->unsafe_source = std::move(impl_->held).quarantine(failure_);
 if (cause == cudaSuccess) cause = cudaErrorUnknown;
 std::move(retirement_).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), cause);
}
ScreenFrameTransfer::~ScreenFrameTransfer() {
 if (impl_) static_cast<void>(close());
}
capture::Status ScreenFrameTransfer::lose_authority(cudaError_t failure) {
 if (impl_) {
  impl_->last_error = failure;
  // No driver entry, even to close a dormant import. Retain that mapping
  // with this owner without revoking a sender with no outstanding read.
  impl_->release_failed = true;
  // CPU sampling and neutral fills have no outstanding source read.
  if (!impl_->drew) impl_->held = {};
  if (impl_->foreign && !impl_->foreign->drew) impl_->foreign->held = {};
  if (impl_->foreign) impl_->foreign->last_error = failure;
  quarantine({StatusCode::kCudaError, "cannot enter screen transfer retirement scope: " + std::to_string(static_cast<int>(failure))});
 }
 return failure_;
}
capture::Status ScreenFrameTransfer::close() {
 if (!impl_) return failure_;
 impl_->last_error = cudaSuccess;
 auto status = impl_->retire_foreign();
 if (status.ok()) status = impl_->close();
 if (!status.ok())
  quarantine(status);
 else {
  impl_.reset();
  retirement_ = {};
 }
 return status;
}
gpu::DeviceDmaPool* ScreenFrameTransfer::direct_pool() const noexcept { return impl_ ? impl_->direct : nullptr; }
bool ScreenFrameTransfer::publication_current() const noexcept { return impl_ && impl_->direct && impl_->direct->available() && (!impl_->foreign_active || impl_->foreign->publisher->current()); }
std::uint64_t ScreenFrameTransfer::producer_epoch() const noexcept { return impl_ ? impl_->epoch : 0; }
const std::vector<capture::ScreenDmaFormat>& ScreenFrameTransfer::dma_formats() const {
 static const std::vector<capture::ScreenDmaFormat> empty;
 return impl_ ? impl_->formats : empty;
}
std::shared_ptr<const ScreenCopyTarget::Allocation> ScreenFrameTransfer::allocate(imaging::VisualExtent extent, std::size_t pitch) {
 if (!impl_ || !extent.valid() || pitch < std::size_t(extent.width) * 3 || pitch > std::numeric_limits<std::size_t>::max() / extent.height)
  throw std::invalid_argument("invalid screen slot allocation");
 auto storage = std::make_shared<ScreenAllocation>(impl_->copy_context);
 const auto status = impl_->with_copy_context([&]() -> Status {
  storage->initialize(impl_->device, extent, pitch, impl_->direct != nullptr);
  return {};
 });
 if (!status.ok()) {
  if (impl_->release_failed) quarantine(status);
  throw std::runtime_error(status.message);
 }
 const auto* view = &*storage->view;
 return {std::move(storage), view};
}
capture::Status ScreenFrameTransfer::settle(ScreenTransferTiming* timing) {
 if (!impl_) return failure_;
 auto status = (impl_->foreign_active ? impl_->foreign : impl_)->settle(nullptr, timing);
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
 if (impl_->direct) {
  if (storage != capture::ScreenStorage::DmaBuf || !impl_->direct->available()) return {StatusCode::kInternalError, "strict desktop DMA unavailable or revoked"};
  if (std::uint64_t{extent.width} * extent.height * 3 > gpu::kDmaSlotBytes) return {StatusCode::kCapacityRefused, "desktop BGR source exceeds fixed grant"};
  return {};
 }
 if (storage == capture::ScreenStorage::SharedMemory) {
  status = impl_->with_copy_context([&] { return impl_->prepare_pages(static_cast<std::size_t>(extent.width) * extent.height * 3U, withdrawn); });
 } else if (!impl_->graphics || extent.width > impl_->width || extent.height > impl_->height) {
  status = impl_->with_context([&] { return impl_->resize(extent.width, extent.height, withdrawn); });
 }
 if (impl_->release_failed) quarantine(status);
 return status;
}
ScreenSubmission ScreenFrameTransfer::submit(capture::ScreenFrameLease lease, imaging::VisualRegion crop, ScreenCopyTarget dst, std::stop_token stop) {
 if (auto status = settle(); !status.ok()) return {status};
 if (!impl_) return {{StatusCode::kNotRunning, "screen transfer is closed"}};
 if (stop.stop_requested()) return {cancelled_transfer()};
 if ((dst.order != gpu::SourceChannels::Bgr && dst.order != gpu::SourceChannels::Rgb) || !lease || !dst.allocation || (bool(dst.direct) != (impl_->direct != nullptr)) ||
     !(impl_->direct ? dst.direct : dst.allocation->bgr) || !dst.allocation->stream || !dst.width || !dst.height || dst.width > 32768 || dst.height > 32768 || dst.width > dst.allocation->width ||
     dst.height > dst.allocation->height || dst.allocation->pitch < static_cast<std::size_t>(dst.width) * 3 || dst.allocation->pitch > std::numeric_limits<std::size_t>::max() / dst.height)
  return {{StatusCode::kInvalidArgument, "invalid screen transfer destination"}};
 if (impl_->direct && (dst.allocation->pitch > gpu::kDmaSlotBytes || (dst.height - 1U) * dst.allocation->pitch + std::size_t{dst.width} * 3 > gpu::kDmaSlotBytes))
  return {{StatusCode::kCapacityRefused, "pitched desktop conversion exceeds one source slot"}};
 const auto& frame = lease.frame();
 if (impl_->direct) {
  if (frame.withdrawn.stop_requested() || frame.route_withdrawn.stop_requested()) return {cancelled_transfer()};
  if (frame.storage != capture::ScreenStorage::DmaBuf || !frame.format_epoch || std::ranges::find(impl_->formats, frame.format) == impl_->formats.end() ||
      frame.format.modifier == DRM_FORMAT_MOD_INVALID)
   return {{StatusCode::kUnsupported, "desktop frame does not match an admitted local DMA modifier"}};
 }
 const auto& geometry = frame.geometry;
 if (!crop.fits_within({geometry.width(), geometry.height()})) return {{StatusCode::kInvalidArgument, "screen crop exceeds source geometry"}};
 if (auto status = reserve(frame.storage, {dst.width, dst.height}, {}); !status.ok()) return {status};
 if (impl_->direct && frame.proof && !frame.proof->current()) return {{StatusCode::kPermissionCancelled, "desktop DMA admission withdrawn"}};
 if (stop.stop_requested() || frame.withdrawn.stop_requested() || frame.route_withdrawn.stop_requested()) return {cancelled_transfer()};
 Sampling mapping(geometry, crop);
 Impl* issuer = impl_.get();
 if (impl_->direct) {
  try {
   if (!dst.writer) return {{StatusCode::kInvalidArgument, "desktop write lacks its capture grant"}};
   const auto extent = (dst.height - 1U) * dst.allocation->pitch + std::size_t{dst.width} * 3;
   const auto offset = impl_->direct->WriteOffset(*dst.writer, reinterpret_cast<CUdeviceptr>(dst.direct), static_cast<std::uint32_t>(extent));
   if (auto selected = impl_->select_producer(lease); !selected.ok()) return {std::move(selected), impl_->direct->available() ? ScreenDisposition::Untouched : ScreenDisposition::Uncertain};
   if (impl_->foreign_active) {
    issuer = impl_->foreign.get();
    if (!dst.writer || dst.writer->grant().request.producer_epoch != impl_->epoch || dst.writer->grant().request.key.generation != frame.format_epoch ||
        dst.writer->grant().request.key.sample != frame.sequence)
     return {{StatusCode::kInvalidArgument, "foreign desktop write lacks its exact capture grant"}};
    if (stop.stop_requested() || frame.withdrawn.stop_requested() || frame.route_withdrawn.stop_requested() || (frame.proof && !frame.proof->current())) return {cancelled_transfer()};
    dst.direct = reinterpret_cast<std::uint8_t*>(issuer->publisher->Begin(*dst.writer, reinterpret_cast<CUdeviceptr>(dst.direct), static_cast<std::uint32_t>(extent), dst.allocation->stream));
    issuer->pending = true;
   }
   issuer->output_offset = offset;
  } catch (const std::exception& error) { return {{StatusCode::kInternalError, error.what()}, impl_->direct->available() ? ScreenDisposition::Untouched : ScreenDisposition::Uncertain}; }
 }
 issuer->target = std::move(dst);
 const auto& target = issuer->target;
 const auto& storage = *target.allocation;
 issuer->last_error = cudaSuccess;
 Status status;
 issuer->held = std::move(lease);
 if (common::logging::enabled(spdlog::level::trace) || performance::LiveMeasurement::active()) issuer->timing.emplace();
 if (frame.neutral) {
  issuer->pending = true;
  if (target.direct)
   if (auto* window = performance::LiveMeasurement::active()) window->copies[performance::CopyMetric::desktop_conversion].add(target.width * 3UL, target.height);
  status = issuer->checked(
   cudaMemset2DAsync(target.direct ? target.direct : storage.bgr, storage.pitch, 0, static_cast<std::size_t>(target.width) * 3, target.height, storage.stream), "publish neutral screen");
 } else if (frame.storage == capture::ScreenStorage::SharedMemory)
  status = issuer->shm(frame, crop, mapping);
 else {
  status = issuer->checked(cudaEventRecord(issuer->destination_available, storage.stream), "record screen destination availability");
  if (status.ok()) status = issuer->with_context([&] { return issuer->draw(frame, crop, mapping, stop); });
  if (issuer->timing) issuer->timing->restored = common::system::steady_clock_now_ns();
  if (status.ok() && issuer->publisher) {
   try {
    issuer->publisher->Observe(storage.stream, issuer->done);
   } catch (const std::exception& error) { status = {StatusCode::kCudaError, error.what()}; }
  } else if (status.ok())
   status = issuer->checked(cudaStreamWaitEvent(storage.stream, issuer->copy_done, 0), "receive screen GPU copy");
  if (issuer->timing) issuer->timing->joined = common::system::steady_clock_now_ns();
 }
 if (status.ok()) {
  if (!issuer->publisher) status = issuer->checked(cudaEventRecord(issuer->done, storage.stream), "record screen completion");
  issuer->recorded = status.ok();
  if (issuer->timing) issuer->timing->recorded = common::system::steady_clock_now_ns();
 }
 if (!status.ok()) {
  // Keep the issuing lease until the last device read settles. Only then
  // remove its failed combination from the source's future offers.
  if (status.code == StatusCode::kUnsupported)
   common::logging::observe("live", spdlog::level::debug,
    [&](auto& log) { log.debug(R"({{"event":"live.screen.dma_rejected","fourcc":{},"modifier":{},"reason":"{}"}})", frame.format.fourcc, frame.format.modifier, status.message); });
  if (issuer->direct && status.code == StatusCode::kUnsupported) status.code = StatusCode::kInternalError;
  auto settlement = issuer->settle(status.code == StatusCode::kUnsupported ? &status : nullptr);
  if (!settlement.ok()) {
   quarantine(settlement);
   return {std::move(settlement), ScreenDisposition::Uncertain};
  }
  if (issuer->release_failed) {
   quarantine(status);
   return {std::move(status), ScreenDisposition::Uncertain};
  }
  return {std::move(status), ScreenDisposition::Settled};
 }
 return {std::move(status), ScreenDisposition::Pending};
}
}  // namespace mmltk::backend::media::live
