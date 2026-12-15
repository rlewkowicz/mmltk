#include "src/backend/media/live/detail/screen_frame_transfer.h"
#include "src/backend/media/live/detail/live_video_ingress.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/backend/media/live/tests/support/live_release_fault.h"
#include "src/backend/media/live/live_session_controller.h"
#include <cuda_gl_interop.h>
#include <cuda.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <atomic>
#include <chrono>
#include <poll.h>
#include <sys/eventfd.h>
#include <cerrno>
#include <stdexcept>
#include "src/common/io/event_fd.h"
#include "src/common/io/scoped_fd.h"
#include <tuple>
#include <map>
#include <iostream>
#include <nlohmann/json.hpp>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include "src/backend/media/capture/tests/support/observed_screen.h"
#include "src/test_support/cuda_test_utils.hpp"
#include "src/test_support/async_test_utils.hpp"
#include "src/test_support/sample_quantiles.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <drm_fourcc.h>
#include <spa/param/video/format-utils.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/backend/media/live/detail/live_device_types.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
extern "C" __eglMustCastToProperFunctionPointerType __real_eglGetProcAddress(const char*);
namespace {
enum class TransferFault { None, Completion, Release, Framebuffer, Authority, Registration, Unregister, Restore, RegistrationAndRestore };
thread_local TransferFault fault = TransferFault::None;
thread_local bool refuse_import{};
thread_local EGLint import_error = EGL_SUCCESS;
thread_local std::stop_source* cancel_import{};
std::atomic_bool incompatible_next_import{};
std::atomic_uint64_t dma_imports{};
EGLImageKHR test_import(EGLDisplay display, EGLContext context, EGLenum target, EGLClientBuffer buffer, const EGLint* attrs) {
 static const auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(__real_eglGetProcAddress("eglCreateImageKHR"));
 // EGL_EXT_image_dma_buf_import requires EGL_NO_CONTEXT. Ask the actual
 // driver to reject one input, then allow normal replacement transfers.
 if (target == EGL_LINUX_DMA_BUF_EXT) {
  ++dma_imports;
  if (std::exchange(refuse_import, false)) {
   import_error = EGL_BAD_ALLOC;
   if (cancel_import) cancel_import->request_stop();
   return EGL_NO_IMAGE_KHR;
  }
  if (incompatible_next_import.exchange(false)) context = eglGetCurrentContext();
 }
 return create_image(display, context, target, buffer, attrs);
}
bool consume_fault(TransferFault operation) {
 if (fault != operation) return false;
 fault = TransferFault::None;
 return true;
}
}  // namespace
extern "C" EGLint __real_eglGetError();
extern "C" EGLint __wrap_eglGetError() { return import_error != EGL_SUCCESS ? std::exchange(import_error, EGL_SUCCESS) : __real_eglGetError(); }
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
extern "C" GLenum __real_glCheckFramebufferStatus(GLenum);
extern "C" cudaError_t __wrap_cudaEventSynchronize(cudaEvent_t event) { return consume_fault(TransferFault::Completion) ? cudaErrorUnknown : __real_cudaEventSynchronize(event); }
extern "C" GLenum __wrap_glCheckFramebufferStatus(GLenum target) { return consume_fault(TransferFault::Framebuffer) ? GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT : __real_glCheckFramebufferStatus(target); }
namespace mmltk::backend::media::live {
namespace {
using namespace capture::test_support;
using imaging::VisualRegion;
constexpr unsigned pitch = 400, slot_width = 128, slot_height = 64;
using Rows = std::array<std::uint8_t, pitch * slot_height>;
using Allocation = std::shared_ptr<const ScreenCopyTarget::Allocation>;
struct MonitorLayoutCase {
 bool rgb;
 FourthChannel fourth;
 unsigned spa_format;
 std::uint32_t fourcc;
 unsigned bytes;
};
MonitorLayoutCase monitor_layout_case() {
 return GENERATE(MonitorLayoutCase{false, FourthChannel::Padding, SPA_VIDEO_FORMAT_BGRx, DRM_FORMAT_XRGB8888, 4},
  MonitorLayoutCase{true, FourthChannel::Padding, SPA_VIDEO_FORMAT_RGBx, DRM_FORMAT_XBGR8888, 4}, MonitorLayoutCase{false, FourthChannel::Alpha, SPA_VIDEO_FORMAT_BGRA, DRM_FORMAT_ARGB8888, 4},
  MonitorLayoutCase{true, FourthChannel::Alpha, SPA_VIDEO_FORMAT_RGBA, DRM_FORMAT_ABGR8888, 4}, MonitorLayoutCase{false, FourthChannel::Absent, SPA_VIDEO_FORMAT_BGR, DRM_FORMAT_RGB888, 3},
  MonitorLayoutCase{true, FourthChannel::Absent, SPA_VIDEO_FORMAT_RGB, DRM_FORMAT_BGR888, 3});
}
void verify_negotiation(const ScreenFixtureObservations& facts, const capture::ScreenFrame& frame, const MonitorLayoutCase& expected, capture::SourceRate rate) {
 REQUIRE(facts.active_mode());
 const auto& mode = *facts.active_mode();
 CHECK(mode.format.spa_format == expected.spa_format);
 CHECK(mode.format.width == frame.geometry.buffer_width);
 CHECK(mode.format.height == frame.geometry.buffer_height);
 CHECK(mode.format.rate == rate);
 CHECK(mode.planes == frame.plane_count);
 CHECK(mode.format.modifier == (frame.storage == capture::ScreenStorage::DmaBuf ? std::optional{frame.format.modifier} : std::nullopt));
 CHECK(frame.format.fourcc == expected.fourcc);
 CHECK(frame.bytes_per_pixel == expected.bytes);
 CHECK(frame.bgr == !expected.rgb);
}
struct ScreenTransferFixture final {
 const int device = [] {
  REQUIRE(cudaSetDevice(0) == cudaSuccess);
  return 0;
 }();
 frameworks::gpu::TerminalCudaRetirementOwner retirement{1};
 ScreenFrameTransfer transfer{device, retirement, std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{})};
};
std::unique_ptr<ScreenCaptureFixture> dma_fixture(const MonitorPattern& pattern) {
 try {
  return std::make_unique<ScreenCaptureFixture>(ScreenFixtureOptions{.pattern = pattern});
 } catch (const FixtureDmaUnavailable& unavailable) { SKIP(unavailable.what()); }
}
Allocation make_slot(ScreenFrameTransfer& transfer, unsigned width = slot_width, unsigned height = slot_height, unsigned stride = pitch) { return transfer.allocate({width, height}, stride); }
void verify(
 ScreenFrameTransfer& transfer, const Allocation& slot, capture::ScreenFrameLease input, const MonitorPattern& pattern, VisualRegion crop, unsigned width, unsigned height, bool neutral = false,gpu::SourceChannels order=gpu::SourceChannels::Bgr) {
 CUcontext caller{}, restored{};
 REQUIRE(cuCtxGetCurrent(&caller) == CUDA_SUCCESS);
 gpu::DeviceDmaPool::Lease writer;
 std::uint8_t* direct{};
 if (auto* pool=transfer.direct_pool()) {
  REQUIRE_FALSE(slot->bgr);
  const gpu::DmaRequest request{
   .key={.generation=input.frame().format_epoch,.sample=input.frame().sequence,.useful_bytes=sizeof(Rows)},
   .view={{gpu::SourceLayout::Packed,order,gpu::SourceElement::U8,width,height,pitch},0,sizeof(Rows)},
   .padded_bytes=gpu::kDmaSlotBytes,.producer=gpu::DmaProducer::Desktop,.producer_epoch=transfer.producer_epoch()};
  writer=pool->Reserve(request);
  REQUIRE(writer);
  direct=reinterpret_cast<std::uint8_t*>(writer.Submit().address);
 }
 auto* pixels=direct?direct:slot->bgr;
 REQUIRE(cudaMemsetAsync(pixels, 0xaa, sizeof(Rows), slot->stream) == cudaSuccess);
 const auto status = transfer.submit(std::move(input), crop, {slot, width, height,direct,order});
 INFO(status.message);
 REQUIRE(status.ok());
 REQUIRE(cuCtxGetCurrent(&restored) == CUDA_SUCCESS);
 REQUIRE(restored == caller);
 REQUIRE(transfer.settle().ok());
 REQUIRE(cuCtxGetCurrent(&restored) == CUDA_SUCCESS);
 REQUIRE(restored == caller);
 REQUIRE(slot.use_count() == 1);
 if (writer) {
  writer=writer.PublishAndRead({.original=true,.visible=true,.valid_payload=true});
  REQUIRE(writer);
  auto latest=transfer.direct_pool()->Latest();
  REQUIRE(latest);
  CHECK(latest.grant().ticket==writer.grant().ticket);
 }
 Rows readback{};
 REQUIRE(cudaMemcpy(readback.data(), pixels, readback.size(), cudaMemcpyDeviceToHost) == cudaSuccess);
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
   auto expected = oriented[sy * rotated_width + sx];
   if (order==gpu::SourceChannels::Rgb) std::swap(expected[0],expected[2]);
   REQUIRE(std::equal(expected.begin(), expected.end(), readback.begin() + y * pitch + 3 * x));
  }
  REQUIRE(std::all_of(readback.begin() + y * pitch + width * 3, readback.begin() + (y + 1) * pitch, [](auto byte) { return byte == 0xaa; }));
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
 const auto layout = monitor_layout_case();
 const bool bottom_up = GENERATE(false, true);
 const MonitorPattern pattern{.width = 17, .height = 13, .transform = transform, .rgb = layout.rgb, .bottom_up = bottom_up, .fourth = layout.fourth, .inset = 1};
 CAPTURE(transform, layout.spa_format, bottom_up);
 ScreenTransferFixture graphics;
 auto& transfer = graphics.transfer;
 ScreenCaptureFixture fixture({.pattern = pattern});
 ObservedScreen source(fixture, transfer.dma_formats());
 auto first = source.frame();
 REQUIRE(first.frame().storage == capture::ScreenStorage::SharedMemory);
 verify_negotiation(fixture.observations(), first.frame(), layout, pattern.rate);
 const auto& plane = first.frame().planes[0];
 REQUIRE(plane.first_row);
 REQUIRE((plane.stride < 0) == bottom_up);
 const auto* pixel = plane.first_row + plane.stride + 2 * layout.bytes;
 const auto expected = MonitorPattern::bgr(2, 1);
 CHECK(pixel[0] == expected[layout.rgb ? 2 : 0]);
 CHECK(pixel[1] == expected[1]);
 CHECK(pixel[2] == expected[layout.rgb ? 0 : 2]);
 if (layout.bytes == 4) CHECK(pixel[3] == (layout.fourth == FourthChannel::Alpha ? 3 : 255));
 const auto geometry = first.frame().geometry;
 const auto slot = make_slot(transfer);
 verify(transfer, slot, std::move(first), pattern, {2, 3, 7, 5}, 7, 5);
 verify(transfer,slot,source.source.acquire(),pattern,{2,3,7,5},7,5,false,gpu::SourceChannels::Rgb);
 verify(transfer, slot, source.source.acquire(), pattern, {0, 0, geometry.width(), geometry.height()}, 6, 4);
 for (unsigned width = 4; width <= 6; ++width) verify(transfer, slot, source.source.acquire(), pattern, {geometry.width() - width, 0, width, 2}, width, 2);
}
TEST_CASE("Header GAP and empty chunks publish black crop and preview over a nonblack retained monitor") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for neutral screen transfer");
 const auto signal = GENERATE(NeutralSignal::HeaderGap, NeutralSignal::EmptyChunk);
 ScreenTransferFixture graphics;
 auto& transfer = graphics.transfer;
 const MonitorPattern pattern{.width = 15, .height = 13, .transform = 1, .inset = 1};
 ScreenCaptureFixture fixture({.pattern = pattern});
 ObservedScreen source(fixture);
 auto color = source.frame();
 const auto geometry = color.frame().geometry;
 const auto previous = color.frame().sequence;
 const auto slot = make_slot(transfer);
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
  ScreenFrameTransfer transfer(0, retirement, std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{}));
  auto slot = make_slot(transfer);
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
  std::optional<test_support::LiveReleaseFault> release;
  if (operation != TransferFault::Authority && operation != TransferFault::Release) fault = operation;
  const auto settled = operation == TransferFault::Authority ? transfer.lose_authority(cudaErrorNotPermitted) : transfer.settle();
  CHECK(settled.ok() == (operation != TransferFault::Completion && operation != TransferFault::Authority));
  CHECK(issued.expired() == settled.ok());
  // SHM sampling is complete even with no proof of the destination write.
  REQUIRE(source.terminal().ok());
  if (operation == TransferFault::Release) release.emplace(test_support::LiveReleaseFault::Operation::Event);
  const auto closed = transfer.close();
  CHECK(closed.ok() == (operation == TransferFault::None));
  CHECK(fault == TransferFault::None);
  CHECK(transfer.close().message == closed.message);
  CHECK(transfer.settle().code == closed.code);
  CHECK(transfer.submit({}, crop, {}).code == (closed.ok() ? capture::StatusCode::kNotRunning : closed.code));
  if (release) CHECK(release->attempts() == 1U);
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
TEST_CASE("Continuous DMA monitor transfer preserves sequence-marked full and cropped frames at the negotiated cadence", "[live][screen][cuda]") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA unavailable for continuous DMA capture");
 ScreenTransferFixture graphics;
 auto& transfer = graphics.transfer;
 const auto rate = GENERATE(capture::SourceRate{60000, 1001}, capture::SourceRate{120, 1});
 const bool preview = GENERATE(false, true);
 const MonitorPattern pattern{.width = 2560, .height = 1440, .render_node = render_node(0), .rate = rate, .sequence_marker = true};
 if (pattern.render_node.empty() || transfer.dma_formats().empty()) SKIP("no matching render node or EGL/CUDA DMA-BUF formats");
 auto fixture = dma_fixture(pattern);
 common::io::ScopedFd changed{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
 REQUIRE(changed.get() >= 0);
 capture::ScreenCaptureSession source(
  {.dma_formats = transfer.dma_formats(), .changed = [fd = changed.get()] { static_cast<void>(common::io::signal_event_fd(fd)); }, .bus_address = fixture->bus_address()});
 // Only a completed producer window returns an empty lease. Its event stays
 // readable until finish_measurement consumes it, even when capture goes quiet.
 const auto next_frame = [&](std::uint64_t previous, int measurement_fd) -> capture::ScreenFrameLease {
  std::array descriptors{pollfd{measurement_fd, POLLIN, 0}, pollfd{changed.get(), POLLIN, 0}};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  for (;;) {
   const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
   const int timeout = remaining > 0 ? static_cast<int>(remaining) : 0;
   const auto count = ::poll(descriptors.data(), descriptors.size(), timeout);
   if (count < 0 && errno == EINTR) continue;
   testsupport::require_condition(count >= 0, "screen measurement event wait failed");
   if (descriptors[0].revents & POLLIN) return {};
   constexpr short errors = POLLERR | POLLHUP | POLLNVAL;
   testsupport::require_condition(!((descriptors[0].revents | descriptors[1].revents) & errors), "screen measurement descriptor failed");
   if (descriptors[1].revents & POLLIN) {
    const auto wake = common::io::read_counter_fd(changed.get());
    testsupport::require_condition(wake.bytes == static_cast<ssize_t>(sizeof(wake.count)), "screen change notification read failed");
   }
   if (const auto terminal = source.terminal()) throw std::runtime_error(terminal->message);
   if (auto next = source.acquire(previous)) return next;
   if (remaining <= 0) throw std::runtime_error("screen event timeout");
  }
 };
 auto input = next_frame(0, -1);
 REQUIRE(input.frame().storage == capture::ScreenStorage::DmaBuf);
 const auto now = [] { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); };
 const auto cold_begin = now();
 const auto imports_before = dma_imports.load();
 const VisualRegion crop = preview ? VisualRegion{0, 0, 2560, 1440} : VisualRegion{960, 400, 640, 640};
 const unsigned width = preview ? 1280 : 640, height = preview ? 720 : 640;
 const auto slot = make_slot(transfer, width, height, width * 3);
 const auto marker = pattern.marker_position();
 const auto marker_offset = ((marker[1] - crop.y) * height / crop.height * width + (marker[0] - crop.x) * width / crop.width) * 3;
 struct Received {
  std::uint64_t settled, local_sequence;
  std::array<std::uint8_t, 3> marker;
 };
 std::map<std::uint64_t, Received> seen;
 auto sequence = input.frame().sequence;
 const auto cold_sequence = sequence, cold_produced = input.frame().capture_ns;
 const auto settle_frame = [&](capture::ScreenFrameLease frame) {
  REQUIRE(transfer.submit(std::move(frame), crop, {slot, width, height}).ok());
  const auto status = transfer.settle();
  const auto settled = now();
  REQUIRE(status.ok());
  return settled;
 };
 const auto cold_settled = settle_frame(std::move(input));
 fixture->begin_measurement();
 while ((input = next_frame(sequence, fixture->measurement_fd()))) {
  REQUIRE(input.frame().storage == capture::ScreenStorage::DmaBuf);
  sequence = input.frame().sequence;
  const auto produced = input.frame().capture_ns;
  const auto settled = settle_frame(std::move(input));
  auto& received = seen[produced];
  received = {settled, sequence, {}};
  REQUIRE(cudaMemcpy(received.marker.data(), slot->bgr + marker_offset, 3, cudaMemcpyDeviceToHost) == cudaSuccess);
  REQUIRE(seen.size() <= std::tuple_size_v<decltype(ScreenProductionWindow::frames)> + 3);
 }
 const auto window = fixture->finish_measurement();
 const auto period = window.nominal_period_ns();
 std::uint64_t missed{}, late{}, stalled{}, skipped{}, invalid{}, maximum{};
 std::vector<std::uint64_t> periods, ages;
 periods.reserve(window.frames.size());
 ages.reserve(window.frames.size());
 using Json = nlohmann::json;
 Json violations = Json::array(), maximum_sample;
 for (std::size_t i = 1; i + 1 < window.frames.size(); ++i) {
  const auto interval = window.interval(i);
  const auto& frame = interval.frame;
  periods.push_back(interval.period_ns());
  const auto gaps = interval.missed_ticks();
  skipped += gaps;
  const auto found = seen.find(frame.produced_ns);
  const auto* sample = found == seen.end() ? nullptr : &found->second;
  const bool observed = sample && sample->settled >= frame.produced_ns;
  const auto age = observed ? sample->settled - frame.produced_ns : 0;
  const bool over_period = observed && age > period;
  const bool stale = observed && sample->settled > interval.next.produced_ns;
  const bool bad_sample = !interval.ordered() || (sample && (!observed || sample->marker != MonitorPattern::marker_color(frame.sequence)));
  missed += !sample;
  late += over_period;
  stalled += stale;
  invalid += bad_sample;
  if (observed) ages.push_back(age);
  const bool peak = observed && (maximum_sample.is_null() || age > maximum);
  const bool violation = !sample || over_period || stale || gaps || bad_sample;
  if (peak || violation) {
   Json row{
    {"producer_sequence", frame.sequence}, {"tick", frame.tick}, {"producer_pts", frame.produced_ns}, {"next_tick", interval.next.tick}, {"next_produced_ns", interval.next.produced_ns},
    {"local_sequence", sample ? Json(sample->local_sequence) : Json(nullptr)}, {"settled_ns", sample ? Json(sample->settled) : Json(nullptr)}, {"settlement_ns", observed ? Json(age) : Json(nullptr)},
    {"marker", sample ? Json(sample->marker) : Json(nullptr)}, {"missing", !sample}, {"late", over_period}, {"stale_at_tick", stale}, {"missed_source_ticks", gaps}, {"invalid", bad_sample}
   };
   if (peak) {
    maximum = age;
    maximum_sample = row;
   }
   if (violation) violations.push_back(std::move(row));
  }
 }
 std::ranges::sort(periods);
 std::ranges::sort(ages);
 const auto percentile = [](const auto& values, unsigned percent) -> Json { return values.empty() ? Json(nullptr) : Json(values[(values.size() - 1) * percent / 100]); };
 REQUIRE(window.mode.format.modifier);
 Json evidence{
  {"event", "test.screen.dma_synchronous_settlement"}, {"preview", preview}, {"rate", {window.mode.format.rate.numerator, window.mode.format.rate.denominator}}, {"nominal_period_ns", period},
  {"cold_ns", cold_settled - cold_begin}, {"cold_begin_ns", cold_begin}, {"cold_producer_pts", cold_produced}, {"cold_local_sequence", cold_sequence}, {"cold_settled_ns", cold_settled},
  {"cold_production_to_settlement_ns", cold_produced && cold_settled >= cold_produced ? Json(cold_settled - cold_produced) : Json(nullptr)}, {"source_period_p50_ns", percentile(periods, 50)},
  {"source_period_max_ns", percentile(periods, 100)}, {"settlement_p50_ns", percentile(ages, 50)}, {"settlement_p95_ns", percentile(ages, 95)}, {"maximum_ns", percentile(ages, 100)},
  {"maximum_settlement", maximum_sample}, {"violations", violations}, {"periods", periods.size()}, {"missed", missed}, {"late", late}, {"stale_at_tick", stalled}, {"missed_source_ticks", skipped},
  {"invalid", invalid}, {"modifier", *window.mode.format.modifier}, {"planes", window.mode.planes}, {"imports", dma_imports.load() - imports_before}, {"producer_allocations", window.allocations_after}
 };
 for (const auto& [p, value] : testsupport::sample_quantiles(ages)) evidence["usable_input_age"]["p" + std::to_string(p) + "_ns"] = value;
 evidence["usable_input_age"]["count"] = ages.size();
 evidence["usable_input_age"]["older_than_period"] = late;
 std::cout << evidence.dump() << std::endl;
 CHECK(window.mode.format.rate == rate);
 CHECK(window.mode_changes_before == window.mode_changes_after);
 CHECK(period > 0);
 CHECK(window.allocations_before == window.allocations_after);
 CHECK(dma_imports.load() - imports_before <= window.allocations_after);
 CHECK(cold_produced > 0);
 CHECK(cold_settled >= cold_produced);
 CHECK_FALSE(ages.empty());
 CHECK(invalid == 0);
 CHECK(missed == 0);
 CHECK(late == 0);
 CHECK(stalled == 0);
 CHECK(skipped == 0);
}
TEST_CASE("Strict desktop uses one local grant and refuses host remapping","[live][screen][cuda][dma_capture]") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA unavailable for desktop capture");
 auto* pool=gpu::DeviceDmaSession::Application().Find(0);
 REQUIRE(pool);
 pool->context().Bind();
 gpu::TerminalCudaRetirementOwner retirement(1);
 const auto open=[&]{
  return ScreenFrameTransfer(0,retirement,std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{}),capture::DesktopTransport::DesktopVramDma);
 };
 if (pool->Recheck().state!=gpu::DmaState::CheckPending || pool->backing().kind!=gpu::SourceBacking::ExporterDmaBuf) {
  CHECK_THROWS(open());
  return;
 }
 SECTION("non-DMA backing and an unnegotiated modifier are independently refused") {
  auto transfer=open();
  ScreenCaptureFixture fixture({.pattern={.width=16,.height=12,.offers=FixtureFormats::NegotiationOnly,.select_modifier=true}});
  ObservedScreen source(fixture,{{DRM_FORMAT_XRGB8888,DRM_FORMAT_MOD_INVALID},{DRM_FORMAT_XBGR8888,DRM_FORMAT_MOD_INVALID}});
  auto frame=source.frame();
  REQUIRE(frame.frame().format.modifier==DRM_FORMAT_MOD_INVALID);
  REQUIRE_THROWS(gpu::require_local_dma_buffer(pool->capability().identity.pci,frame.frame().planes[0].fd));
  auto slot=make_slot(transfer);
  const gpu::DmaRequest request{.key={.generation=frame.frame().format_epoch,.sample=frame.frame().sequence,.useful_bytes=sizeof(Rows)},
   .view={{gpu::SourceLayout::Packed,gpu::SourceChannels::Bgr,gpu::SourceElement::U8,7,6,pitch},0,sizeof(Rows)},
   .padded_bytes=gpu::kDmaSlotBytes,.producer=gpu::DmaProducer::Desktop,.producer_epoch=transfer.producer_epoch()};
  auto writer=pool->Reserve(request);
  REQUIRE(writer);
  auto* destination=reinterpret_cast<std::uint8_t*>(writer.Submit().address);
  const auto refusal=transfer.submit(std::move(frame),{2,1,7,6},{slot,7,6,destination});
  CHECK(refusal.code==capture::StatusCode::kUnsupported);
  CHECK(refusal.message.find("modifier")!=std::string::npos);
  writer.Complete({.original=true});
  REQUIRE(transfer.close().ok());
  return;
 }
 SECTION("restart after withdrawal with an outstanding producer read") {
 const auto layout=monitor_layout_case();
 if (layout.bytes!=4) return;
 MonitorPattern pattern{.width=17,.height=15,.rgb=layout.rgb,.fourth=layout.fourth,.stationary=true,.inset=1,
                        .select_modifier=true,.render_node=render_node(0)};
 if (pattern.render_node.empty()) SKIP("Missing matching DRM render node");
 for (unsigned run=0;run!=4;++run) {
  if (run>=2 && !std::filesystem::exists("/host/run/mmltk-dma/desktop.json"))
   SKIP("Desktop receipt watch unavailable for graphics withdrawal");
  auto transfer=open();
  REQUIRE(transfer.direct_pool()==pool);
  CHECK_FALSE(transfer.prepare(capture::ScreenStorage::SharedMemory,{5,5}).ok());
  CHECK_FALSE(transfer.prepare(capture::ScreenStorage::DmaBuf,{2560,1441}).ok());
  REQUIRE(transfer.prepare(capture::ScreenStorage::DmaBuf,{2560,1440}).ok());
  if (std::ranges::find(transfer.dma_formats(),layout.fourcc,&capture::ScreenDmaFormat::fourcc)==transfer.dma_formats().end())
   SKIP("No matching four-channel DMA-BUF modifier");
  auto fixture=dma_fixture(pattern);
  testsupport::TestNotification changed;
  std::stop_source graphics;
  std::optional<gpu::CaptureDmaProof> proof;
  if (run>=2) proof.emplace(gpu::DmaRoute::Desktop,gpu::CaptureGraphics{"withdrawal",graphics.get_token()},pool->revocation_fd());
  capture::ScreenCaptureSession source({.dma_formats=transfer.dma_formats(),.changed=[&]{testsupport::TestNotification::Notify(&changed);},
    .bus_address=fixture->bus_address(),.require_dma=true,.proof=proof});
  capture::ScreenFrameLease input;
  REQUIRE(changed.Wait([&] {input=source.acquire();return bool(input);},std::chrono::seconds(8)));
  REQUIRE(input.frame().storage==capture::ScreenStorage::DmaBuf);
  verify_negotiation(fixture->observations(),input.frame(),layout,pattern.rate);
  if (proof) {
   // No watcher is installed. Loss must be visible on the retained proof
   // even while the notification token still reports a live route.
   REQUIRE(input.frame().proof);
   const auto retained=*input.frame().proof;
   const auto notified=input.frame().route_withdrawn;
   const auto id=input.frame().geometry.identity;
   const auto& geometry=input.frame().geometry;
   const LiveOutputGeometry output{{7,6},{LiveSource::Screen,{id.session,id.generation},{geometry.width(),geometry.height()},{2,1,7,6},true}};
   cudaError_t failure=cudaSuccess;
   gpu::ResourceOwnerCommandAuthority commands{gpu::ResourceOwnerWorkerCapability{&failure,1,
    [](const void*,std::uintptr_t) noexcept {return true;},[](const void*,std::uintptr_t) noexcept {return true;}}};
   LivePhysicalCudaContext context(commands.binding(),{0,&failure,[](void* p,cudaError_t s) noexcept {*static_cast<cudaError_t*>(p)=s;}},gpu::cuda_runtime_device_api());
   std::atomic<bool> ready{};
   unsigned failures{};
   LiveVideoIngress ingress(nullptr,{7,6},1,context,&transfer);
   ingress.set_ready_listener([&]{ready=true;testsupport::TestNotification::Notify(&changed);});
   ingress.set_failure_listener([&](capture::Status status){if (status.code==capture::StatusCode::kStreamError) ++failures;});
   ingress.start();
   if (run==2) graphics.request_stop();
   REQUIRE(ingress.ingest_screen(std::move(input),transfer,output,{id.session,1}));
   if (run==3) {
    graphics.request_stop();
    REQUIRE(changed.Wait([&]{return ready.load();},std::chrono::seconds(8)));
    ingress.complete_screen(transfer);
   }
   CHECK_FALSE(retained.current());
   CHECK_FALSE(notified.stop_requested());
   CHECK(failures==1);
   CHECK_FALSE(ingress.take_latest());
   CHECK_FALSE(pool->Latest());
   ingress.settle();
   CHECK(failure==cudaSuccess);
   continue;
  }
  auto slot=make_slot(transfer);
  verify(transfer,slot,std::move(input),pattern,{2,1,7,6},7,6);
  verify(transfer,slot,source.acquire(),pattern,{2,1,7,6},5,5);
  verify(transfer,slot,source.acquire(),pattern,{2,1,7,6},5,5,false,gpu::SourceChannels::Rgb);
  auto delayed=source.acquire();
  REQUIRE(delayed);
  const auto epoch=delayed.frame().format_epoch;
  const auto withdrawn=delayed.frame().withdrawn;
  REQUIRE_FALSE(withdrawn.stop_requested());
  std::stop_source cancelled;
  cancelled.request_stop();
  CHECK(transfer.submit(source.acquire(),{2,1,7,6},{slot,7,6},cancelled.get_token()).code==capture::StatusCode::kPermissionCancelled);
  if (run==0) source.set_rate_cap(capture::SourceRate::from(1,1));
  else fixture->remove_source();
  REQUIRE(changed.Wait([&]{return !source.operation_status().ok();},std::chrono::seconds(8)));
  CHECK_FALSE(source.terminal());
  CHECK(delayed.frame().format_epoch==epoch);
  CHECK(withdrawn.stop_requested());
  delayed={};
  REQUIRE(changed.Wait([&]{return source.terminal().has_value();},std::chrono::seconds(8)));
  CHECK_FALSE(source.terminal()->ok());
  REQUIRE(transfer.close().ok());
  CHECK_FALSE(pool->Latest());
 }
 }
}
TEST_CASE("DMA packing preserves oriented source channels and the last partial texel", "[live][screen][cuda]") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA unavailable for screen packing");
 ScreenTransferFixture graphics;
 const auto layout = monitor_layout_case();
 const bool non_linear = layout.fourcc == DRM_FORMAT_XRGB8888 ? GENERATE(false, true) : false;
 MonitorPattern pattern{
  .width = 17,
  .height = 15,
  .rgb = layout.rgb,
  .fourth = layout.fourth,
  .stationary = true,
  .inset = 1,
  .select_modifier = true,
  .require_non_linear_modifier = non_linear,
  .render_node = render_node(0)
 };
 CAPTURE(layout.spa_format, non_linear);
 if (pattern.render_node.empty()) SKIP("CUDA device has no matching DRM render node");
 if (std::ranges::find(graphics.transfer.dma_formats(), layout.fourcc, &capture::ScreenDmaFormat::fourcc) == graphics.transfer.dma_formats().end())
  SKIP("EGL/CUDA has no sampled modifiers for the requested channel layout");
 auto fixture = dma_fixture(pattern);
 ObservedScreen source(*fixture, graphics.transfer.dma_formats());
 const auto slot = make_slot(graphics.transfer);
 std::uint64_t generation{};
 for (unsigned transform = 0; transform < 8; ++transform) {
  CAPTURE(transform);
  if (transform) {
   pattern.transform = transform;
   fixture->change(pattern);
  }
  auto input = source.frame(generation);
  if (!transform && input.frame().storage != capture::ScreenStorage::DmaBuf) SKIP("No common DMA-BUF modifier for this channel layout");
  REQUIRE(input.frame().storage == capture::ScreenStorage::DmaBuf);
  verify_negotiation(fixture->observations(), input.frame(), layout, pattern.rate);
  if (non_linear) REQUIRE((input.frame().format.modifier != DRM_FORMAT_MOD_LINEAR && input.frame().format.modifier != DRM_FORMAT_MOD_INVALID));
  REQUIRE(input.frame().geometry.transform == transform);
  generation = input.frame().geometry.identity.generation;
  // Four widths exercise each output-byte remainder; resizing requests
  // neighboring output pixels which can map to the same or distant source texels.
  for (unsigned width = 5; width <= 8; ++width) verify(graphics.transfer, slot, width == 5 ? std::move(input) : source.source.acquire(), pattern, {2, 1, 7, 6}, width, 5);
 }
}
TEST_CASE("Device-compatible modifier-backed DMA-BUF traverses EGL and CUDA then renegotiates SHM on its existing remote") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for actual DMA-BUF transfer");
 ScreenTransferFixture graphics;
 auto& transfer = graphics.transfer;
 auto& retirement = graphics.retirement;
 if (std::ranges::find(transfer.dma_formats(), DRM_FORMAT_XRGB8888, &capture::ScreenDmaFormat::fourcc) == transfer.dma_formats().end()) SKIP("CUDA-matched EGL context has no XRGB8888 modifiers");
 MonitorPattern pattern{.width = 16, .height = 12, .transform = 5, .stationary = true, .render_node = render_node(0)};
 if (pattern.render_node.empty() || !std::filesystem::exists(pattern.render_node)) SKIP("CUDA device has no accessible matching DRM render node");
 auto producer = dma_fixture(pattern);
 auto& fixture = *producer;
 SECTION("A drawable stationary fallback confirms its input before the monitor disappears") {
  REQUIRE(transfer.close().ok());
  testsupport::TestNotification wake;
  LiveDataPlaneConfig config;
  config.capture.cuda_device_index = 0;
  config.output_capacity = {32, 32};
  config.screen_bus_address = fixture.bus_address();
  config.resource_worker = {&wake, 1, [](const void*, std::uintptr_t) noexcept { return true; }, [](const void*, std::uintptr_t) noexcept { return true; }};
  LiveMediaDataPlane plane(config);
  plane.set_revision_listener({&wake, &testsupport::TestNotification::Notify});
  plane.set_admitted_run_terminal_listener({&wake, [](void* state, const LivePhysicalTerminal&) noexcept { testsupport::TestNotification::Notify(state); }});
  incompatible_next_import = true;
  const testsupport::ScopedTestCleanup stop([&] {
   incompatible_next_import = false;
   static_cast<void>(plane.stop());
  });
  REQUIRE(plane.start().running());
  LiveCompositeOutputLease output;
  {
   REQUIRE(wake.Wait([&] {
    const auto revision = plane.newest_revision();
    return revision && plane.try_acquire_output(*revision, &output);
   }, std::chrono::seconds(12)));
  }
  REQUIRE_FALSE(incompatible_next_import.load());
  const auto facts = fixture.observations();
  REQUIRE(facts.active_mode());
  CHECK_FALSE(facts.active_mode()->format.modifier);
  REQUIRE(output.view().capture.preview);
  std::array<std::uint8_t, 4> pixel{};
  REQUIRE(cudaMemcpy(pixel.data(), reinterpret_cast<const void*>(output.view().clean + 4), 4, cudaMemcpyDeviceToHost) == cudaSuccess);
  // Transform 5 transposes the monitor axes.
  CHECK(pixel == MonitorPattern::rgba(0, 1));
  std::move(output).Complete();
  fixture.remove_source();
  {
   REQUIRE(wake.Wait([&] { return bool(plane.admitted_run_terminal()); }, std::chrono::seconds(8)));
  }
  const auto terminal = plane.admitted_run_terminal();
  CHECK(terminal->status().code == capture::StatusCode::kStreamError);
  CHECK_FALSE(terminal->status().message.empty());
  CHECK(terminal->status().message.find("import screen DMA-BUF") == std::string::npos);
  CHECK(terminal->cleanup_status().ok());
  CHECK(fixture.observations().monitor_selections == 1);
 }
 SECTION("Negotiated DMA input and transfer ownership") {
  ObservedScreen source(fixture, transfer.dma_formats());
  auto first = source.frame();
  REQUIRE(first.frame().storage == capture::ScreenStorage::DmaBuf);
  const auto geometry = first.frame().geometry;
  const auto pair = first.frame().format;
  auto slot = make_slot(transfer);
  SECTION("Cancellation settles an interrupted input import without hiding physical failures") {
   enum class StopAt { Before, Import, None, RestoreFailure };
   const auto stage = GENERATE(StopAt::Before, StopAt::Import, StopAt::None, StopAt::RestoreFailure);
   CAPTURE(stage);
   std::stop_source stop;
   const testsupport::ScopedTestCleanup reset_fault([] {
    refuse_import = false;
    import_error = EGL_SUCCESS;
    cancel_import = nullptr;
    fault = TransferFault::None;
   });
   REQUIRE(transfer.prepare(capture::ScreenStorage::DmaBuf, {7, 6}).ok());
   const auto imports = dma_imports.load();
   refuse_import = true;
   if (stage == StopAt::Before) stop.request_stop();
   if (stage == StopAt::Import || stage == StopAt::RestoreFailure) cancel_import = &stop;
   if (stage == StopAt::RestoreFailure) fault = TransferFault::Restore;
   const auto result = transfer.submit(std::move(first), {1, 2, 7, 6}, {slot, 7, 6}, stop.get_token());
   CHECK(dma_imports.load() == imports + (stage != StopAt::Before));
   if (stage == StopAt::Before || stage == StopAt::Import) {
    CHECK(result.code == capture::StatusCode::kPermissionCancelled);
    CHECK(transfer.close().ok());
    CHECK(retirement.fact().occupancy == 0);
   } else {
    CHECK(result.code == capture::StatusCode::kCudaError);
    if (stage == StopAt::None) {
     CHECK(result.message.find(std::to_string(EGL_BAD_ALLOC)) != std::string::npos);
     CHECK(transfer.close().ok());
    } else {
     CHECK(retirement.fact().occupancy == 1);
     CHECK(transfer.close().message == result.message);
     REQUIRE(eglReleaseThread());
    }
   }
   CHECK(slot.use_count() == 1);
   source.source.request_stop();
   CHECK(source.terminal().ok());
  }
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
  const auto check_quarantine = [&](const capture::Status& failure) {
   REQUIRE(failure.code == capture::StatusCode::kCudaError);
   CHECK(transfer.close().message == failure.message);
   CHECK(retirement.fact().occupancy == 1);
  };
  SECTION("Unsafe registration retirement or EGL restoration retains physical custody") {
   const auto operation = GENERATE(TransferFault::Unregister, TransferFault::RegistrationAndRestore);
   const testsupport::ScopedTestCleanup reset_fault([] { fault = TransferFault::None; });
   verify(transfer, slot, std::move(first), pattern, {2, 3, 5, 4}, 5, 4);
   fault = operation;
   const auto failed = transfer.prepare(capture::ScreenStorage::DmaBuf, {8, 7});
   REQUIRE(fault == TransferFault::None);
   check_quarantine(failed);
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
  SECTION("DMA destination custody survives completion or retirement-authority failure") {
   const auto operation = GENERATE(TransferFault::Completion, TransferFault::Authority);
   CAPTURE(operation);
   const testsupport::ScopedTestCleanup reset_fault([] { fault = TransferFault::None; });
   std::weak_ptr<const ScreenCopyTarget::Allocation> issued = slot;
   REQUIRE(transfer.submit(std::move(first), {1, 2, 7, 6}, {std::move(slot), 7, 6}).ok());
   source.source.request_stop();
   capture::Status failed;
   if (operation == TransferFault::Completion) {
    fault = operation;
    failed = transfer.close();
   } else {
    failed = transfer.lose_authority(cudaErrorNotPermitted);
   }
   check_quarantine(failed);
   CHECK_FALSE(issued.expired());
   if (operation == TransferFault::Completion) {
    REQUIRE(source.terminal().ok());
   } else {
    CHECK(retirement.fact().first_failure == cudaErrorNotPermitted);
    CHECK(source.terminal().message == failed.message);
   }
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
  SECTION("A replaced DMA allocation refreshes the imported texture while retaining the session") {
   verify(transfer, slot, std::move(first), pattern, {1, 2, 7, 6}, 7, 6);
   const auto imports = dma_imports.load();
   verify(transfer, slot, source.source.acquire(), pattern, {2, 3, 5, 4}, 5, 4);
   CHECK(dma_imports.load() == imports);
   pattern.width = 20;
   pattern.height = 18;
   fixture.change(pattern);
   auto replacement = source.frame(geometry.identity.generation);
   REQUIRE(replacement.frame().storage == capture::ScreenStorage::DmaBuf);
   REQUIRE(replacement.frame().geometry.identity.session == geometry.identity.session);
   verify(transfer, slot, std::move(replacement), pattern, {1, 2, 7, 6}, 7, 6);
   CHECK(dma_imports.load() > imports);
   CHECK(fixture.observations().monitor_selections == 1);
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
