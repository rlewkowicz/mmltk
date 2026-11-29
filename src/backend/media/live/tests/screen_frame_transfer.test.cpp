#include "src/backend/media/live/detail/screen_frame_transfer.h"
#include "src/backend/media/live/live_session_controller.h"
#include <cuda_gl_interop.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include "src/backend/media/capture/tests/support/observed_screen.h"
#include "src/test_support/cuda_test_utils.hpp"
#include "src/test_support/async_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <drm_fourcc.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>
extern "C" __eglMustCastToProperFunctionPointerType __real_eglGetProcAddress(const char*);
namespace {
enum class TransferFault { None, Completion, Release, Framebuffer, Authority, Registration, Unregister, Restore, RegistrationAndRestore };
std::atomic_bool incompatible_next_import{};
EGLImageKHR test_import(EGLDisplay display, EGLContext context, EGLenum target, EGLClientBuffer buffer, const EGLint* attrs) {
 static const auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(__real_eglGetProcAddress("eglCreateImageKHR"));
 // EGL_EXT_image_dma_buf_import requires EGL_NO_CONTEXT. Ask the actual
 // driver to reject one input, then allow normal replacement transfers.
 if (target == EGL_LINUX_DMA_BUF_EXT && incompatible_next_import.exchange(false)) context = eglGetCurrentContext();
 return create_image(display, context, target, buffer, attrs);
}
thread_local TransferFault fault = TransferFault::None;
bool consume_fault(TransferFault operation) {
 if (fault != operation) return false;
 fault = TransferFault::None;
 return true;
}
}  // namespace
extern "C" __eglMustCastToProperFunctionPointerType __wrap_eglGetProcAddress(const char* name) {
 const auto function = __real_eglGetProcAddress(name);
 return function && std::strcmp(name, "eglCreateImageKHR") == 0 ? reinterpret_cast<__eglMustCastToProperFunctionPointerType>(&test_import) : function;
}
extern "C" cudaError_t __real_cudaGraphicsGLRegisterImage(cudaGraphicsResource_t*, GLuint, GLenum, unsigned);
extern "C" cudaError_t __wrap_cudaGraphicsGLRegisterImage(cudaGraphicsResource_t* out, GLuint texture, GLenum target, unsigned flags) {
 if (consume_fault(TransferFault::RegistrationAndRestore)) {
  fault = TransferFault::Restore;
  return cudaErrorMemoryAllocation;
 }
 return consume_fault(TransferFault::Registration) ? cudaErrorMemoryAllocation : __real_cudaGraphicsGLRegisterImage(out, texture, target, flags);
}
extern "C" cudaError_t __real_cudaGraphicsUnregisterResource(cudaGraphicsResource_t);
extern "C" cudaError_t __wrap_cudaGraphicsUnregisterResource(cudaGraphicsResource_t resource) {
 return consume_fault(TransferFault::Unregister) ? cudaErrorInvalidResourceHandle : __real_cudaGraphicsUnregisterResource(resource);
}
extern "C" EGLBoolean __real_eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
extern "C" EGLBoolean __wrap_eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context) {
 if (context == EGL_NO_CONTEXT && consume_fault(TransferFault::Restore)) display = EGL_NO_DISPLAY;
 return __real_eglMakeCurrent(display, draw, read, context);
}
extern "C" cudaError_t __real_cudaEventSynchronize(cudaEvent_t);
extern "C" cudaError_t __real_cudaEventDestroy(cudaEvent_t);
extern "C" GLenum __real_glCheckFramebufferStatus(GLenum);
extern "C" cudaError_t __wrap_cudaEventSynchronize(cudaEvent_t event) { return consume_fault(TransferFault::Completion) ? cudaErrorUnknown : __real_cudaEventSynchronize(event); }
extern "C" cudaError_t __wrap_cudaEventDestroy(cudaEvent_t event) { return consume_fault(TransferFault::Release) ? cudaErrorInvalidResourceHandle : __real_cudaEventDestroy(event); }
extern "C" GLenum __wrap_glCheckFramebufferStatus(GLenum target) { return consume_fault(TransferFault::Framebuffer) ? GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT : __real_glCheckFramebufferStatus(target); }
namespace mmltk::backend::media::live {
namespace {
using namespace capture::test_support;
using imaging::VisualRegion;
constexpr unsigned pitch = 400, slot_width = 128, slot_height = 64;
using Rows = std::array<std::uint8_t, pitch * slot_height>;
using Allocation = std::shared_ptr<const ScreenCopyTarget::Allocation>;
Allocation make_slot() {
 struct Slot {
  testsupport::ScopedTestStream stream;
  decltype(testsupport::allocate_cuda_test_object<Rows>()) pixels = testsupport::allocate_cuda_test_object<Rows>();
  ScreenCopyTarget::Allocation view{reinterpret_cast<std::uint8_t*>(pixels.get()), pitch, slot_width, slot_height, stream.get()};
 };
 auto slot = std::make_shared<Slot>();
 return {slot, &slot->view};
}
void verify(
 ScreenFrameTransfer& transfer, const Allocation& slot, capture::ScreenFrameLease input, const MonitorPattern& pattern, VisualRegion crop, unsigned width, unsigned height, bool neutral = false) {
 REQUIRE(cudaMemsetAsync(slot->bgr, 0xaa, sizeof(Rows), slot->stream) == cudaSuccess);
 const auto status = transfer.submit(std::move(input), crop, {slot, width, height});
 INFO(status.message);
 REQUIRE(status.ok());
 REQUIRE(transfer.settle().ok());
 REQUIRE(slot.use_count() == 1);
 Rows readback{};
 REQUIRE(cudaMemcpy(readback.data(), slot->bgr, readback.size(), cudaMemcpyDeviceToHost) == cudaSuccess);
 const unsigned w = pattern.width - 2 * pattern.inset, h = pattern.height - 2 * pattern.inset;
 // Forward-transform the producer grid to independently establish the expected
 // oriented pixels, then sample the requested crop at the destination extent.
 std::vector<std::array<std::uint8_t, 3>> oriented(w * h);
 const auto rotated_width = (pattern.transform & 1) ? h : w;
 for (unsigned y = 0; y < h; ++y)
  for (unsigned x = 0; x < w; ++x) {
   unsigned u = (pattern.transform & 4) ? w - 1 - x : x, v = y, rw = w, rh = h;
   for (unsigned turn = 0; turn < (pattern.transform & 3); ++turn) {
    const auto previous = u;
    u = v;
    v = rw - 1 - previous;
    std::swap(rw, rh);
   }
   if (!neutral) oriented[v * rotated_width + u] = MonitorPattern::bgr(x + pattern.inset, y + pattern.inset);
  }
 for (unsigned y = 0; y < height; ++y) {
  for (unsigned x = 0; x < width; ++x) {
   const auto sx = crop.x + x * crop.width / width, sy = crop.y + y * crop.height / height;
   const auto& expected = oriented[sy * rotated_width + sx];
   REQUIRE(std::equal(expected.begin(), expected.end(), readback.begin() + y * pitch + 3 * x));
  }
  REQUIRE(readback[y * pitch + width * 3] == 0xaa);
 }
}
std::string render_node(int device) {
 char pci[32]{};
 REQUIRE(cudaDeviceGetPCIBusId(pci, sizeof(pci), device) == cudaSuccess);
 return mmltk::backend::media::capture::test_support::monitor_render_node(pci);
}
}  // namespace
TEST_CASE("Pinned screen transfer samples exact pitched BGR crops and previews for every orientation") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for pinned screen transfer");
 const unsigned transform = GENERATE(0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U);
 const bool reverse = GENERATE(false, true);
 const MonitorPattern pattern{.width = 17, .height = 13, .transform = transform, .rgb = reverse, .bottom_up = reverse, .inset = 1};
 CAPTURE(transform, reverse);
 REQUIRE(cudaSetDevice(0) == cudaSuccess);
 frameworks::gpu::TerminalCudaRetirementOwner retirement(1);
 ScreenFrameTransfer transfer(0, retirement);
 ScreenCaptureFixture fixture({.pattern = pattern});
 ObservedScreen source(fixture, transfer.dma_formats());
 auto first = source.frame();
 REQUIRE(first.frame().storage == capture::ScreenStorage::SharedMemory);
 const auto geometry = first.frame().geometry;
 const auto slot = make_slot();
 verify(transfer, slot, std::move(first), pattern, {2, 3, 7, 5}, 7, 5);
 verify(transfer, slot, source.source.acquire(), pattern, {0, 0, geometry.width(), geometry.height()}, 6, 4);
 REQUIRE_FALSE(fixture.observations().dma);
}
TEST_CASE("Header GAP and empty chunks publish black crop and preview over a nonblack retained monitor") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for neutral screen transfer");
 const auto signal = GENERATE(NeutralSignal::HeaderGap, NeutralSignal::EmptyChunk);
 REQUIRE(cudaSetDevice(0) == cudaSuccess);
 frameworks::gpu::TerminalCudaRetirementOwner retirement(1);
 ScreenFrameTransfer transfer(0, retirement);
 const MonitorPattern pattern{.width = 15, .height = 13, .transform = 1, .inset = 1};
 ScreenCaptureFixture fixture({.pattern = pattern});
 ObservedScreen source(fixture);
 auto color = source.frame();
 const auto geometry = color.frame().geometry;
 const auto previous = color.frame().sequence;
 const auto slot = make_slot();
 verify(transfer, slot, std::move(color), pattern, {1, 2, 5, 4}, 5, 4);
 fixture.set_neutral(signal);
 capture::ScreenFrameLease neutral;
 source.wait([&] {
  auto next = source.source.acquire(previous);
  if (!next || !next.frame().neutral) return false;
  neutral = std::move(next);
  return true;
 });
 REQUIRE(neutral.frame().geometry.identity == geometry.identity);
 verify(transfer, slot, std::move(neutral), pattern, {1, 2, 5, 4}, 5, 4, true);
 verify(transfer, slot, source.source.acquire(), pattern, {0, 0, geometry.width(), geometry.height()}, 5, 4, true);
}
TEST_CASE("Screen destination and issuing stream survive the caller through physical retirement") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for screen transfer retirement");
 REQUIRE(cudaSetDevice(0) == cudaSuccess);
 const auto operation = GENERATE(TransferFault::None, TransferFault::Completion, TransferFault::Release, TransferFault::Authority);
 const testsupport::ScopedTestCleanup reset_fault([] { fault = TransferFault::None; });
 frameworks::gpu::TerminalCudaRetirementOwner retirement(1);
 const MonitorPattern pattern{.width = 112, .height = 63};
 ScreenCaptureFixture fixture({.pattern = pattern});
 ObservedScreen source(fixture);
 std::weak_ptr<const ScreenCopyTarget::Allocation> issued;
 {
  ScreenFrameTransfer transfer(0, retirement);
  auto slot = make_slot();
  issued = slot;
  auto ready = source.frame();
  const VisualRegion crop{2, 3, 100, 52};
  REQUIRE(transfer.submit(std::move(ready), crop, {slot, slot_width + 1, 1}).code == capture::StatusCode::kInvalidArgument);
  // Exercise high-water growth past a page and subsequent smaller reuse
  // against the same slot, with independently computed pixels and padding.
  verify(transfer, slot, source.source.acquire(), pattern, crop, 5, 4);
  verify(transfer, slot, source.source.acquire(), pattern, crop, 96, 48);
  const auto submitted = transfer.submit(source.source.acquire(), crop, {std::move(slot), 6, 4});
  INFO(submitted.message);
  REQUIRE(submitted.ok());
  REQUIRE_FALSE(slot);
  REQUIRE_FALSE(issued.expired());
  source.source.request_stop();
  if (operation != TransferFault::Authority) fault = operation;
  const auto settled = operation == TransferFault::Authority ? transfer.lose_authority(cudaErrorNotPermitted) : transfer.settle();
  CHECK(settled.ok() == (operation != TransferFault::Completion && operation != TransferFault::Authority));
  CHECK(issued.expired() == settled.ok());
  // SHM sampling is complete even with no proof of the destination write.
  REQUIRE(source.terminal().ok());
  const auto closed = transfer.close();
  CHECK(closed.ok() == (operation == TransferFault::None));
  CHECK(fault == TransferFault::None);
  CHECK(transfer.close().message == closed.message);
  CHECK(transfer.settle().code == closed.code);
  CHECK(transfer.submit({}, crop, {}).code == (closed.ok() ? capture::StatusCode::kNotRunning : closed.code));
  CHECK(retirement.fact().reservations == 0);
  if (operation == TransferFault::Completion) CHECK(closed.message == settled.message);
  if (operation == TransferFault::Release) CHECK(closed.message.find("release screen completion event") != std::string::npos);
 }
 CHECK(issued.expired() == (operation != TransferFault::Completion && operation != TransferFault::Authority));
 CHECK(retirement.fact().occupancy == (operation == TransferFault::None ? 0U : 1U));
 const auto cause = operation == TransferFault::Completion   ? cudaErrorUnknown
                    : operation == TransferFault::Release    ? cudaErrorInvalidResourceHandle
                     : operation == TransferFault::Authority ? cudaErrorNotPermitted
                                                             : cudaSuccess;
 CHECK(retirement.fact().first_failure == cause);
}
TEST_CASE("Device-compatible linear DMA-BUF traverses EGL and CUDA then renegotiates SHM on its existing remote") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for actual DMA-BUF transfer");
 REQUIRE(cudaSetDevice(0) == cudaSuccess);
 frameworks::gpu::TerminalCudaRetirementOwner retirement(1);
 ScreenFrameTransfer transfer(0, retirement);
 const capture::ScreenDmaFormat pair{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR};
 if (std::ranges::find(transfer.dma_formats(), pair) == transfer.dma_formats().end()) SKIP("CUDA-matched EGL context does not admit linear XRGB8888");
 MonitorPattern pattern{.width = 16, .height = 12, .transform = 5, .stationary = true, .render_node = render_node(0)};
 if (pattern.render_node.empty() || !std::filesystem::exists(pattern.render_node)) SKIP("CUDA device has no accessible matching DRM render node");
 std::unique_ptr<ScreenCaptureFixture> producer;
 try {
  producer = std::make_unique<ScreenCaptureFixture>(ScreenFixtureOptions{.pattern = pattern});
 } catch (const FixtureDmaUnavailable& unavailable) { SKIP(unavailable.what()); }
 auto& fixture = *producer;
 SECTION("A drawable stationary fallback confirms its input before the monitor disappears") {
  REQUIRE(transfer.close().ok());
  struct Wake {
   std::mutex mutex;
   std::condition_variable changed;
   static void notify(void* context) noexcept {
    auto& self = *static_cast<Wake*>(context);
    std::lock_guard lock(self.mutex);
    self.changed.notify_all();
   }
  } wake;
  LiveDataPlaneConfig config;
  config.capture.cuda_device_index = 0;
  config.output_capacity = {32, 32};
  config.screen_bus_address = fixture.bus_address();
  config.resource_worker = {&wake, 1, [](const void*, std::uintptr_t) noexcept { return true; }, [](const void*, std::uintptr_t) noexcept { return true; }};
  LiveMediaDataPlane plane(config);
  plane.set_revision_listener({&wake, &Wake::notify});
  plane.set_admitted_run_terminal_listener({&wake, [](void* state, const LivePhysicalTerminal&) noexcept { Wake::notify(state); }});
  incompatible_next_import = true;
  const testsupport::ScopedTestCleanup stop([&] {
   incompatible_next_import = false;
   static_cast<void>(plane.stop());
  });
  REQUIRE(plane.start().running());
  LiveCompositeOutputLease output;
  {
   std::unique_lock lock(wake.mutex);
   REQUIRE(wake.changed.wait_for(lock, std::chrono::seconds(12), [&] {
    const auto revision = plane.newest_revision();
    return revision && plane.try_acquire_output(*revision, &output);
   }));
  }
  REQUIRE_FALSE(incompatible_next_import.load());
  CHECK_FALSE(fixture.observations().dma);
  REQUIRE(output.view().capture.preview);
  std::array<std::uint8_t, 4> pixel{};
  REQUIRE(cudaMemcpy(pixel.data(), reinterpret_cast<const void*>(output.view().clean + 4), 4, cudaMemcpyDeviceToHost) == cudaSuccess);
  const auto color = MonitorPattern::bgr(0, 1);  // Transform 5 transposes the monitor axes.
  CHECK(pixel == std::array<std::uint8_t, 4>{color[2], color[1], color[0], 255});
  std::move(output).Complete();
  fixture.remove_source();
  {
   std::unique_lock lock(wake.mutex);
   REQUIRE(wake.changed.wait_for(lock, std::chrono::seconds(8), [&] { return bool(plane.admitted_run_terminal()); }));
  }
  const auto terminal = plane.admitted_run_terminal();
  CHECK(terminal->status().code == capture::StatusCode::kStreamError);
  CHECK_FALSE(terminal->status().message.empty());
  CHECK(terminal->status().message.find("import screen DMA-BUF") == std::string::npos);
  CHECK(terminal->cleanup_status().ok());
  CHECK(fixture.observations().monitor_selections == 1);
 }
 SECTION("Negotiated DMA input and transfer ownership") {
  ObservedScreen source(fixture, {pair});
  auto first = source.frame();
  REQUIRE(first.frame().storage == capture::ScreenStorage::DmaBuf);
  const auto geometry = first.frame().geometry;
  auto slot = make_slot();
  SECTION("Refused crop registration retains the previous texture, pixels and permission") {
   const testsupport::ScopedTestCleanup reset_fault([] { fault = TransferFault::None; });
   verify(transfer, slot, std::move(first), pattern, {0, 0, geometry.width(), geometry.height()}, 5, 4);
   fault = TransferFault::Registration;
   const auto refused = transfer.prepare(capture::ScreenStorage::DmaBuf, {8, 7});
   REQUIRE(refused.code == capture::StatusCode::kCapacityRefused);
   CHECK(refused.message.find(cudaGetErrorString(cudaErrorMemoryAllocation)) != std::string::npos);
   // A second registration would fail. The incumbent supplies both outputs.
   fault = TransferFault::Registration;
   verify(transfer, slot, source.source.acquire(), pattern, {0, 0, geometry.width(), geometry.height()}, 5, 4);
   verify(transfer, slot, source.source.acquire(), pattern, {2, 3, 4, 3}, 4, 3);
   CHECK(fault == TransferFault::Registration);
   CHECK(retirement.admission_open());
   REQUIRE(transfer.close().ok());
   CHECK(fixture.observations().monitor_selections == 1);
  }
  SECTION("Unsafe registration retirement or EGL restoration retains physical custody") {
   const auto operation = GENERATE(TransferFault::Unregister, TransferFault::RegistrationAndRestore);
   const testsupport::ScopedTestCleanup reset_fault([] { fault = TransferFault::None; });
   verify(transfer, slot, std::move(first), pattern, {2, 3, 5, 4}, 5, 4);
   fault = operation;
   const auto failed = transfer.prepare(capture::ScreenStorage::DmaBuf, {8, 7});
   REQUIRE(fault == TransferFault::None);
   REQUIRE(failed.code == capture::StatusCode::kCudaError);
   CHECK(transfer.close().message == failed.message);
   CHECK(retirement.fact().occupancy == 1);
   if (operation == TransferFault::Unregister) {
    CHECK(failed.message.find(cudaGetErrorString(cudaErrorInvalidResourceHandle)) != std::string::npos);
    CHECK(retirement.fact().first_failure == cudaErrorInvalidResourceHandle);
   } else {
    CHECK(failed.message.find(std::to_string(EGL_BAD_DISPLAY)) != std::string::npos);
    CHECK(retirement.fact().first_failure == cudaErrorUnknown);
    CHECK(failed.message.find(cudaGetErrorString(cudaErrorMemoryAllocation)) != std::string::npos);
    REQUIRE(eglReleaseThread());  // The injected restore failure left this calling thread bound.
   }
   source.source.request_stop();
   REQUIRE(source.terminal().ok());
  }
  SECTION("Settled GL input can stop while the CUDA destination remains in terminal custody") {
   const testsupport::ScopedTestCleanup reset_fault([] { fault = TransferFault::None; });
   std::weak_ptr<const ScreenCopyTarget::Allocation> issued = slot;
   REQUIRE(transfer.submit(std::move(first), {1, 2, 7, 6}, {std::move(slot), 7, 6}).ok());
   source.source.request_stop();
   fault = TransferFault::Completion;
   const auto closed = transfer.close();
   REQUIRE(closed.code == capture::StatusCode::kCudaError);
   CHECK(transfer.close().message == closed.message);
   CHECK(retirement.fact().occupancy == 1);
   CHECK_FALSE(issued.expired());
   REQUIRE(source.terminal().ok());
  }
  SECTION("Lost retirement authority retains the DMA read and its exact destination") {
   std::weak_ptr<const ScreenCopyTarget::Allocation> issued = slot;
   REQUIRE(transfer.submit(std::move(first), {1, 2, 7, 6}, {std::move(slot), 7, 6}).ok());
   source.source.request_stop();
   const auto failed = transfer.lose_authority(cudaErrorNotPermitted);
   CHECK(failed.code == capture::StatusCode::kCudaError);
   CHECK(transfer.close().message == failed.message);
   CHECK(retirement.fact().occupancy == 1);
   CHECK(retirement.fact().first_failure == cudaErrorNotPermitted);
   CHECK_FALSE(issued.expired());
   CHECK(source.terminal().message == failed.message);
  }
  SECTION("A failed output framebuffer preserves the negotiated input offer") {
   const testsupport::ScopedTestCleanup reset_fault([] { fault = TransferFault::None; });
   fault = TransferFault::Framebuffer;
   const auto failed = transfer.submit(std::move(first), {1, 2, 7, 6}, {slot, 7, 6});
   CHECK(fault == TransferFault::None);
   REQUIRE(failed.code == capture::StatusCode::kCudaError);
   REQUIRE(failed.message.find("output framebuffer") != std::string::npos);
   REQUIRE(transfer.close().ok());
   auto retained = source.source.acquire();
   REQUIRE(retained);
   REQUIRE(retained.frame().format == pair);
   REQUIRE(retained.frame().geometry.identity == geometry.identity);
  }
  SECTION("Completed input and a negotiated shared-memory replacement retain their pixels") {
   verify(transfer, slot, std::move(first), pattern, {1, 2, 7, 6}, 7, 6);
   verify(transfer, slot, source.source.acquire(), pattern, {0, 0, geometry.width(), geometry.height()}, 5, 4);
   auto rejected = source.source.acquire();
   REQUIRE(rejected);
   REQUIRE(rejected.reject_dma({capture::StatusCode::kUnsupported, "fixture requests removal of the negotiated modifier"}));
   rejected = {};
   auto fallback = source.frame(geometry.identity.generation);
   REQUIRE(fallback.frame().storage == capture::ScreenStorage::SharedMemory);
   REQUIRE(fallback.frame().geometry.identity.session == geometry.identity.session);
   verify(transfer, slot, std::move(fallback), pattern, {2, 3, 5, 4}, 5, 4);
   REQUIRE(fixture.observations().monitor_selections == 1);
   fixture.remove_source();
   const auto subsequent = source.terminal();
   REQUIRE(subsequent.code == capture::StatusCode::kStreamError);
   REQUIRE(subsequent.message.find("fixture requests removal") == std::string::npos);
  }
 }
}
}  // namespace mmltk::backend::media::live
