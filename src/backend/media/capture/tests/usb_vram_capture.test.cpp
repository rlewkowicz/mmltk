#include "frameworks/gpu/tests/dma_test_fixture.h"
#include "backend/media/live/tests/support/live_usb_overlap.h"
#include "backend/media/capture/usb/usb_vram_session.h"
#include "backend/media/capture/detail/usb_video.h"
#include "backend/media/capture/video_device_inventory.h"
#include "common/io/scoped_fd.h"
#include <filesystem>
#include <fcntl.h>
#include "backend/media/capture/capture_session.h"
#include <cstdint>
#include "backend/media/capture/capture_transport.h"
#include "backend/media/capture/source_rate.h"
#include "backend/media/live/analysis_duration.h"
#include "common/system/capture_worker_placement.h"
#include "common/system/time_utils.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/image/device_context.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include "test_support/profile/sample_quantiles.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <linux/usb/video.h>
#include <linux/videodev2.h>
#include <tuple>
#include <atomic>
#include <optional>
#include <poll.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cerrno>
#include <system_error>
#include <climits>
#include <cstdlib>
#include <semaphore>
#include <string_view>
#include <utility>
#include <vector>
#include <iostream>
#include <nlohmann/json.hpp>

namespace {
using std::chrono_literals::operator""s;
namespace camera = mmltk::backend::media::capture;
namespace gpu = mmltk::frameworks::gpu;
namespace support = mmltk::testsupport;
using namespace camera::capture_internal;

struct UsbAssemblyFixture {
  static int selected_device() {
    REQUIRE(support::checked_cuda_device_count());
    return support::configured_cuda_test_device();
  }

  support::ScopedTestStream stream{selected_device()};
  decltype(support::allocate_cuda_test_object<UsbFrameAssembly>()) device =
      support::allocate_cuda_test_object<UsbFrameAssembly>();
  unsigned parallel_blocks{};

  UsbAssemblyFixture() { REQUIRE(usb_frame_compaction_blocks(&parallel_blocks) == cudaSuccess); }
};

class CaptureRetirement final {
public:
  CaptureRetirement(camera::CaptureSession& session, const camera::CaptureSessionStartResult& start)
      : session_(session), identity_(start.identity), settled_(!start.has_custody()) {}

  ~CaptureRetirement() {
    if (!settled_)
      static_cast<void>(finish());
  }

  CaptureRetirement(const CaptureRetirement&) = delete;
  CaptureRetirement& operator=(const CaptureRetirement&) = delete;

  bool settled() const noexcept { return settled_; }

  bool finish() {
    if (settled_)
      return false;
    static_cast<void>(session_.request_stop(identity_));
    pollfd terminal{session_.stop_terminal_event_fd(), POLLIN, 0};
    if (::poll(&terminal, 1, 15000) <= 0)
      return false;
    const auto end = session_.try_take_stop_terminal();
    if (!end)
      return false;
    settled_ = session_.finalize_stop(end).ok();
    return settled_ && end->status.ok();
  }

private:
  camera::CaptureSession& session_;
  camera::CaptureSessionIdentity identity_;
  bool settled_;
};

camera::CaptureConfig physical_camera_config() {
  REQUIRE(mmltk::common::system::capture_partition_requested());
  camera::CaptureConfig config;
  config.cuda_device_index = support::configured_cuda_test_device();
  REQUIRE(support::checked_cuda_device_count() > config.cuda_device_index);
  return config;
}

usb_video_mode physical_mode(const camera::CaptureConfig& config) {
  // Sample the connected card before the supervisor takes the interfaces.
  mmltk::common::io::ScopedFd fd(
      ::open(config.device_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
  const auto error = fd.get() < 0 ? errno : 0;
  INFO("open " << config.device_path << ": " << std::generic_category().message(error));
  REQUIRE(fd.get() >= 0);
  const auto device = camera::inspect_video_device(fd.get(), config.device_path, {});
  REQUIRE(device.availability == camera::VideoDeviceAvailability::Available);
  REQUIRE_FALSE(device.link.usb_path.empty());
  REQUIRE(device.link.speed_mbps.value_or(0) > 0);
  const auto root = std::filesystem::path("/sys/bus/usb/devices") / device.link.usb_path;
  const camera::UsbVideoLimits limits{config.width, config.height,
                                      static_cast<unsigned>(*device.link.speed_mbps),
                                      config.selection.camera};
  usb_video_mode expected{};
  REQUIRE(camera::select_usb_video_mode(root, limits, expected) == 0);
  expected.interval =
      usb_video_interval(&expected, config.rate_cap.numerator, config.rate_cap.denominator);
  REQUIRE(expected.interval > 0);
  return expected;
}

void check_physical_mode(const camera::CaptureFormatInfo& format, const usb_video_mode& expected) {
  REQUIRE(format.width == expected.width);
  REQUIRE(format.height == expected.height);
  REQUIRE(format.pixel_format == expected.fourcc);
  REQUIRE((format.pixel_format == V4L2_PIX_FMT_BGR24 || format.pixel_format == V4L2_PIX_FMT_NV12));
  REQUIRE(format.bytes_per_line ==
          format.width * (format.pixel_format == V4L2_PIX_FMT_BGR24 ? 3 : 1));
  REQUIRE(format.size_image == expected.frame_bytes);
  REQUIRE(format.cadence.negotiated == camera::SourceRate::from(10'000'000, expected.interval));
}

void check_vram_capture(const camera::CaptureFormatInfo& format, const usb_video_mode& expected) {
  check_physical_mode(format, expected);
  REQUIRE(format.active_hdmi);
  REQUIRE(format.transport == camera::CaptureTransport::UsbVramDma);
  REQUIRE(format.usb_dma_mapping);
  CHECK(format.host_slots == 0);
  CHECK(format.lease_slots > 0);
  CHECK(format.registered_bytes_per_slot == 0);
  CHECK(format.usb_request_bytes == USB_VRAM_CHUNK);
  CHECK(format.usb_request_depth == USB_VRAM_DEPTH);
}

TEST_CASE_METHOD(UsbAssemblyFixture,
                 "UVC complete frames compact ascending device ranges and preserve both guards",
                 "[dma_capture][usb][cuda]") {
  const unsigned blocks = GENERATE_REF(1U, parallel_blocks);
  auto slots =
      support::allocate_cuda_test_object<std::array<std::uint8_t, USB_VRAM_SLOT_BYTES + 8>>();
  auto* base = reinterpret_cast<std::uint8_t*>(slots.get());
  const unsigned prefix = GENERATE(1U, 4U);
  const unsigned payload = GENERATE(1920U * 1080U * 3U, 1920U * 1080U * 3U / 2U,
                                    1280U * 720U * 3U / 2U, 1920U * 1080U * 3U + 1080U * 16U);
  UsbFrameLedger ledger{.expected = payload, .maximum = 4 * USB_VRAM_CHUNK};
  std::vector<std::uint8_t> pixels(ledger.expected), wire(USB_VRAM_SLOT_BYTES + 8, 0x5a);
  const bool varying_pts = GENERATE(false, true);
  CAPTURE(prefix, payload, varying_pts, blocks);
  std::uint32_t final_pts = 0x5a5a5a5a;
  for (std::size_t i = 0; i < pixels.size(); ++i)
    pixels[i] = static_cast<std::uint8_t>(i * 29 + 7);
  std::size_t position{};
  while (position < pixels.size()) {
    auto* chunk = wire.data() + prefix + ledger.count * USB_VRAM_CHUNK;
    const unsigned header = ledger.count % 4 ? 0 : 12;
    const auto length = std::min<std::size_t>(USB_VRAM_CHUNK - header, pixels.size() - position);
    if (header) {
      chunk[0] = static_cast<std::uint8_t>(header);
      chunk[1] = UVC_STREAM_FID | UVC_STREAM_PTS | UVC_STREAM_SCR;
      if (varying_pts) {
        final_pts = 0xd91e9713U + ledger.count * 457U;
        for (unsigned byte = 0; byte < 4; ++byte)
          chunk[2 + byte] = static_cast<std::uint8_t>(final_pts >> (8 * byte));
      }
      if (pixels.size() - position <= ledger.maximum - header)
        chunk[1] |= UVC_STREAM_EOF;
    }
    std::copy_n(pixels.data() + position, length, chunk + header);
    ledger.actual[ledger.count++] = static_cast<unsigned>(header + length);
    position += length;
  }
  REQUIRE(ledger.count <= UsbFrameLedger::capacity);
  // Pageable copies may return before their device DMA finishes. Order the
  // fixture upload on the same nonblocking stream as its first reader.
  MMLTK_REQUIRE_CUDA(
      cudaMemcpyAsync(base, wire.data(), wire.size(), cudaMemcpyHostToDevice, stream.get()));
  const auto total = std::exchange(ledger.count, ledger.count - 1);
  auto assemble = [&] {
    REQUIRE(compact_usb_frame(base + prefix, device.get(), &ledger, blocks, stream.get()) ==
            cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
  };
  assemble();
  REQUIRE_FALSE(ledger.complete(0));
  CHECK_FALSE(ledger.bad);
  ledger.count = total;
  assemble();
  REQUIRE(ledger.complete(0));
  CHECK_FALSE(ledger.complete(1));
  CHECK(ledger.has_pts);
  CHECK(ledger.has_scr);
  CHECK(ledger.pts == final_pts);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(wire.data(), base, wire.size(), cudaMemcpyDeviceToHost));
  CHECK(std::ranges::all_of(std::span(wire).first(prefix), [](auto byte) { return byte == 0x5a; }));
  CHECK(std::ranges::all_of(std::span(wire).subspan(prefix + USB_VRAM_SLOT_BYTES),
                            [](auto byte) { return byte == 0x5a; }));
  CHECK(std::equal(pixels.begin(), pixels.end(), wire.begin() + prefix));
}

TEST_CASE_METHOD(UsbAssemblyFixture,
                 "UVC late corruption never satisfies the completed-frame contract",
                 "[dma_capture][dma_fault][usb]") {
  enum class Damage {
    Header,
    Error,
    Fid,
    TooLong,
    EarlyEof,
    MissingEof,
    Extra,
    Overflow
  };
  const auto damage =
      GENERATE(Damage::Header, Damage::Error, Damage::Fid, Damage::TooLong, Damage::EarlyEof,
               Damage::MissingEof, Damage::Extra, Damage::Overflow);
  const unsigned blocks = GENERATE_REF(1U, parallel_blocks);
  auto storage = support::allocate_cuda_test_object<std::array<std::uint8_t, USB_VRAM_CHUNK * 2>>();
  auto* data = reinterpret_cast<std::uint8_t*>(storage.get());
  UsbFrameLedger ledger{.actual = {9, 9}, .count = 2, .expected = 6, .maximum = USB_VRAM_CHUNK};
  ledger.diagnose = GENERATE(false, true);
  std::array<std::uint8_t, 9> head{6, UVC_STREAM_PTS, 73, 0, 0, 0, 22, 77, 99}, tail = head;
  tail[1] |= UVC_STREAM_EOF;
  switch (damage) {
    case Damage::Header:
      tail[0] = 5;
      break;
    case Damage::Error:
      tail[1] |= UVC_STREAM_ERR;
      break;
    case Damage::Fid:
      tail[1] |= UVC_STREAM_FID;
      break;
    case Damage::TooLong:
      ledger.actual[1] = USB_VRAM_CHUNK + 1;
      break;
    case Damage::EarlyEof:
      head[1] |= UVC_STREAM_EOF;
      break;
    case Damage::MissingEof:
      tail[1] = UVC_STREAM_PTS;
      break;
    case Damage::Extra:
      ledger.expected--;
      break;
    case Damage::Overflow:
      ledger.expected = USB_VRAM_SLOT_BYTES + 1;
      break;
  }
  MMLTK_REQUIRE_CUDA(
      cudaMemcpyAsync(data, head.data(), head.size(), cudaMemcpyHostToDevice, stream.get()));
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(data + USB_VRAM_CHUNK, tail.data(), tail.size(),
                                     cudaMemcpyHostToDevice, stream.get()));
  const auto result = compact_usb_frame(data, device.get(), &ledger, blocks, stream.get());
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
  if (damage == Damage::Overflow)
    CHECK(result == cudaErrorInvalidValue);
  else {
    REQUIRE(result == cudaSuccess);
    CHECK_FALSE(ledger.complete(1));
    CHECK(ledger.observed_actual == (ledger.diagnose ? head.size() : 0U));
    CHECK(ledger.observed_chunk == 0U);
    CHECK((ledger.observed_header[0] & 255U) == (ledger.diagnose ? head[0] : 0U));
    CHECK(((ledger.observed_header[0] >> 8) & 255U) == (ledger.diagnose ? head[1] : 0U));
  }
}

TEST_CASE("USB original completion binds the exact grant independently of optional timing",
          "[dma_capture][usb]") {
  usb_vram_batch batch{
    .sequence = 51, .offset = USB_VRAM_CHUNK, .count = 2, .flags = USB_VRAM_OBSERVE, .reserved = 0};
  usb_vram_result result{.batch = batch, .ingress_ns = {}, .actual = {}, .status = {}};
  REQUIRE(matching_usb_completion(batch, result));
  ++result.batch.sequence;
  CHECK_FALSE(matching_usb_completion(batch, result));
  result.batch = batch;
  ++result.batch.offset;
  CHECK_FALSE(matching_usb_completion(batch, result));
  batch.flags = 2;
  result.batch = batch;
  CHECK_FALSE(matching_usb_completion(batch, result));
  batch.flags = 0;
  batch.offset = USB_VRAM_SLOT_BYTES - USB_VRAM_CHUNK;
  result.batch = batch;
  CHECK_FALSE(matching_usb_completion(batch, result));
}

TEST_CASE_METHOD(UsbAssemblyFixture,
                 "UVC damaged predecessors preserve the next complete FID and its exact bytes",
                 "[dma_capture][usb][cuda]") {
  const unsigned blocks = GENERATE_REF(1U, parallel_blocks);
  using Input = std::array<std::uint8_t, USB_VRAM_CHUNK * 3 + 2>;
  auto slot = support::allocate_cuda_test_object<Input>();
  const auto flags = static_cast<std::uint8_t>(GENERATE(UVC_STREAM_EOF, UVC_STREAM_ERR, 0));
  for (unsigned reuse = 0; reuse < 64; ++reuse) {
    CAPTURE(reuse);
    Input bytes{};
    bytes.fill(0x54);
    auto* p = bytes.data() + 1;
    p[0] = 2;
    p[1] = flags;
    p += USB_VRAM_CHUNK;
    p[0] = 2;
    p[1] = UVC_STREAM_FID;
    p[2] = 1;
    p[3] = 2;
    p[4] = 3;
    p += USB_VRAM_CHUNK;
    p[0] = 2;
    p[1] = UVC_STREAM_FID | UVC_STREAM_EOF;
    p[2] = 4;
    p[3] = 5;
    p[4] = 6;
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(slot.get(), bytes.data(), bytes.size(),
                                       cudaMemcpyHostToDevice, stream.get()));
    UsbFrameLedger ledger{
      .actual = {4, 5, 5}, .count = 2, .expected = 6, .maximum = USB_VRAM_CHUNK};
    for (unsigned count : {2U, 3U}) {
      ledger.count = count;
      REQUIRE(compact_usb_frame(reinterpret_cast<std::uint8_t*>(slot.get()) + 1, device.get(),
                                &ledger, blocks, stream.get()) == cudaSuccess);
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
      CAPTURE(count, bytes[2], ledger.processed, ledger.copied, ledger.payload, ledger.fid,
              ledger.previous, ledger.eof, ledger.bad, ledger.boundary_lost);
      CHECK(ledger.processed == count);
      CHECK(ledger.copied == 3 * (count - 1));
      CHECK_FALSE(ledger.bad);
      CHECK(ledger.complete(0) == (count == 3));
    }
    CHECK(ledger.discarded == 1);
    MMLTK_REQUIRE_CUDA(cudaMemcpy(bytes.data(), slot.get(), bytes.size(), cudaMemcpyDeviceToHost));
    CHECK(bytes.front() == 0x54);
    CHECK(bytes.back() == 0x54);
    const std::array<std::uint8_t, 6> expected{1, 2, 3, 4, 5, 6};
    CHECK(std::equal(expected.begin(), expected.end(), bytes.begin() + 1));
  }
}
enum class WireInspection {
  Initialize,
  Report,
  Reacquire
};

void physical_wire_evidence(int device, WireInspection inspection) {
  auto* pool = gpu::DeviceDmaSession::Application().Find(device);
  REQUIRE(pool);
  pool->context().Bind();
  const gpu::DmaRequest request{
    .key = {.object = {0xc7}, .generation = 1, .useful_bytes = gpu::kDmaSlotBytes},
    .view = {{gpu::SourceLayout::Numeric, gpu::SourceChannels::Scalar, gpu::SourceElement::U8,
              gpu::kDmaSlotBytes, 1, gpu::kDmaSlotBytes},
             0,
             gpu::kDmaSlotBytes},
    .padded_bytes = gpu::kDmaSlotBytes,
    .alignment = USB_VRAM_CHUNK,
    .producer = gpu::DmaProducer::Cuda};
  std::array<gpu::DeviceDmaPool::Lease, gpu::kDmaSlots> slots;
  for (auto& slot : slots) {
    slot = pool->Reserve(request);
    REQUIRE(slot);
  }
  if (inspection == WireInspection::Reacquire)
    return;
  for (auto& slot : slots) {
    const auto access = slot.Submit();
    if (inspection == WireInspection::Initialize) {
      REQUIRE(cuMemsetD8(access.address, 0xa5, gpu::kDmaSlotBytes) == CUDA_SUCCESS);
      REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
    } else {
      std::array<std::array<std::uint8_t, 12>, UsbFrameLedger::capacity> headers{};
      MMLTK_REQUIRE_CUDA(cudaMemcpy2D(
          headers.data(), headers.front().size(), reinterpret_cast<void*>(access.address),
          USB_VRAM_CHUNK, headers.front().size(), headers.size(), cudaMemcpyDeviceToHost));
      nlohmann::json samples = nlohmann::json::array();
      unsigned changed{};
      for (unsigned i = 0; i < headers.size(); ++i) {
        if (std::ranges::all_of(headers[i], [](auto value) { return value == 0xa5; }))
          continue;
        ++changed;
        if (samples.size() < 32)
          samples.push_back({{"chunk", i}, {"prefix", headers[i]}});
      }
      std::cout << nlohmann::json{{"event", "test.usb_vram.retired_wire"},
                                  {"device", device},
                                  {"slot", access.grant.ticket.slot},
                                  {"changed_chunks", changed},
                                  {"samples", samples}}
                       .dump()
                << '\n';
    }
    slot.Complete({.original = true, .visible = true});
  }
}

TEST_CASE("Direct USB keeps receiving while display and readers are unavailable",
          "[dma_capture][usb][hardware][usb_vram_physical][usb_independent]") {
  const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
  const auto* route = std::getenv("MMLTK_CAPTURE_TRANSPORT");
  if (!path || !*path ||
      !camera::qualification_attempt(camera::CaptureTransport::UsbVramDma, route))
    SKIP("Requires the supervised USB camera");
  // The supervisor provides device custody. Exercise ordinary Start, without a qualification run.
  const support::ScopedEnvironmentVariable ordinary("MMLTK_QUALIFY_CAPTURE");
  auto config = physical_camera_config();
  INFO(support::select_cuda_test_device(config.cuda_device_index));
  config.device_path = path;
  config.selection.camera = camera::CaptureTransport::UsbVramDma;
  config.width = 1920;
  config.height = 1080;
  config.rate_cap = {120, 1};
  config.capture_windows = 5;
  const auto expected = physical_mode(config);
  config.independent_windows = 1;
  config.reserve_conversion = true;
  std::stop_source display;
  config.graphics_session = [&] {
    return gpu::CaptureGraphics{"display", display.get_token()};
  };
  support::TestNotification changed;
  std::atomic_uint64_t latest{};
  const auto notify = [&] {
    support::TestNotification::Notify(&changed);
  };
  config.arrival = [&](camera::SourceArrival source) {
    latest.store(source.ordinal);
    notify();
  };
  camera::CaptureSession session(config);
  session.set_state_listener(notify);
  session.set_filled_frame_listener(notify);
  const auto start = session.start();
  CaptureRetirement retirement(session, start);
  INFO(start.status.message);
  REQUIRE(start.running());
  const auto wait = [&](auto ready) {
    pollfd terminal{session.stop_terminal_event_fd(), POLLIN, 0};
    const bool woke = changed.Wait([&] { return ready() || ::poll(&terminal, 1, 0) > 0; },
                                   latest.load() ? 3s : 15s);
    INFO(session.last_error());
    INFO("arrivals=" << latest.load()
                     << " published=" << session.snapshot_stats().filled_frames_published);
    REQUIRE(session.running());
    REQUIRE(woke);
  };
  wait([&] { return session.snapshot_stats().filled_frames_published != 0; });
  check_vram_capture(session.snapshot_format(), expected);
  REQUIRE_FALSE(session.snapshot_format().qualification_run);
  SECTION("Rotate the presentation session") {
    const auto before = session.snapshot_stats().filled_frames_published;
    display.request_stop();
    wait([&] { return session.snapshot_stats().filled_frames_published >= before + 4; });
  }
  SECTION("Keep a complete source and its conversion destination in use") {
    camera::FilledCaptureSlotLease lease;
    REQUIRE(session.try_take_filled(&lease).ok());
    auto image = lease.take_source();
    auto destination = lease.take_conversion();
    REQUIRE(session.return_after_h2d(std::move(lease)).ok());
    REQUIRE(bool(image));
    REQUIRE(destination);
    const auto before = latest.load();
    wait([&] { return latest.load() >= before + 6; });
    REQUIRE(session.snapshot_stats().active_occupancy_drops > 0);
    const auto held_through = latest.load();
    image = {};
    destination = {};
    const auto published = session.snapshot_stats().filled_frames_published;
    wait([&] { return session.snapshot_stats().filled_frames_published > published; });
    REQUIRE(session.try_take_filled(&lease).ok());
    const auto resumed = lease.arrival();
    REQUIRE(session.return_after_h2d(std::move(lease)).ok());
    CHECK(resumed.ordinal > held_through);
  }
  REQUIRE(retirement.finish());
}

TEST_CASE("USB DMA requires a verified selection and physical camera custody",
          "[dma_capture][usb][hardware][usb_vram_physical]") {
  const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
  const auto* route = std::getenv("MMLTK_CAPTURE_TRANSPORT");
  if (!route || std::string_view(route) !=
                    mmltk::frameworks::reflection::enum_name(camera::CaptureTransport::UsbVramDma))
    SKIP("Active external HDMI and the supervisor's scoped USB DMA session are required");
  REQUIRE((path && *path));
  auto config = physical_camera_config();
  INFO(support::select_cuda_test_device(config.cuda_device_index));
  const auto* pool = gpu::DeviceDmaSession::Application().Find(config.cuda_device_index);
  REQUIRE(pool);
  gpu::test_support::require_external_dma(*pool);
  const auto identity = pool->capability().identity;
  std::cout << nlohmann::json{{"event", "test.usb_vram.physical_identity"},
                              {"device", config.cuda_device_index},
                              {"gpu_uuid", identity.gpu_uuid},
                              {"gpu_pci", identity.pci},
                              {"boot", identity.boot},
                              {"package", identity.package}}
                   .dump()
            << std::endl;
  physical_wire_evidence(config.cuda_device_index, WireInspection::Initialize);
  // Hold the original wire image across restarts alongside an installed
  // result, an active inference source and a later witness publication.
  config.width = 1920;
  config.height = 1080;
  config.rate_cap = {120, 1};
  config.capture_windows = gpu::kDmaSlots - 1;
  config.independent_windows = 4;
  config.usb_observing = []() noexcept {
    return true;
  };

  struct Observations {
    std::atomic_uint64_t frames{}, rejected{}, rounds{}, reaped{}, uploaded{}, read_back{},
        compacted{}, invalid{};
    unsigned slow{};
  } observed;

  config.observe_usb = [&](const camera::UsbFrameObservation& frame) {
    if ((frame.visibility_ns > 1'000'000 || frame.assembly_ns > 20'000'000) && observed.slow++ < 32)
      std::cout << nlohmann::json{{"event", "test.usb_vram.slow_frame"},
                                  {"ordinal", frame.arrival.ordinal},
                                  {"visibility_ns", frame.visibility_ns},
                                  {"assembly_ns", frame.assembly_ns},
                                  {"assembly_gpu_ns", frame.assembly_gpu_ns},
                                  {"reap_ns", frame.reap_ns},
                                  {"queue_gap_ns", frame.queue_gap_ns}}
                       .dump()
                << '\n';
    observed.rounds += frame.rounds;
    if (!frame.arrival.ordinal) {
      ++observed.rejected;
      return;
    }
    if (!frame.batches || !frame.rounds || !frame.peak_queued ||
        frame.peak_queued > USB_VRAM_DEPTH || !frame.dispatched_bytes || !frame.first_chunk_ns ||
        frame.arrival.ingress_ns != frame.first_chunk_ns ||
        frame.first_chunk_ns > frame.last_request_ns || frame.ready_ns < frame.last_request_ns)
      ++observed.invalid;
    ++observed.frames;
  };
  config.observe_usb_work = [&](camera::UsbWork work, std::uint64_t, std::size_t bytes, unsigned) {
    using enum camera::UsbWork;
    if (work == Reaped)
      observed.reaped += bytes;
    if (work == LedgerUpload)
      observed.uploaded += bytes;
    if (work == LedgerReadback)
      observed.read_back += bytes;
    if (work == PixelCompaction)
      observed.compacted += bytes;
  };
  config.device_path = path;
  config.selection.camera = camera::CaptureTransport::UsbVramDma;
  const auto expected = physical_mode(config);
  std::counting_semaphore<> ready(0);
  camera::CaptureSession session(config);
  session.set_filled_frame_listener([&] { ready.release(); });
  gpu::DmaImageRead held;
  std::vector<unsigned char> first;
  const auto mode = [](const camera::CaptureFormatInfo& format) {
    return std::tuple{format.width,
                      format.height,
                      format.bytes_per_line,
                      format.pixel_format,
                      format.colorspace,
                      format.quantization,
                      format.ycbcr_encoding,
                      format.transfer_function,
                      format.cadence.negotiated.numerator,
                      format.cadence.negotiated.denominator};
  };
  std::optional<decltype(mode(camera::CaptureFormatInfo{}))> admitted;
  for (int run = 0; run != 2; ++run) {
    const auto before = observed.frames.load();
    const auto start = session.start();
    INFO(start.status.message);
    CaptureRetirement retirement(session, start);
    REQUIRE(start.running());
    const bool notified = ready.try_acquire_for(15s);
    INFO(session.last_error());
    INFO("USB frames=" << observed.frames.load() << ", rejected=" << observed.rejected.load()
                       << ", rounds=" << observed.rounds.load()
                       << ", reaped bytes=" << observed.reaped.load()
                       << ", compacted bytes=" << observed.compacted.load());
    if (!notified) {
      REQUIRE(retirement.finish());
      physical_wire_evidence(config.cuda_device_index, WireInspection::Report);
    }
    REQUIRE(notified);
    ready.release();
    auto format = session.snapshot_format();
    INFO(format.transport_refusal);
    REQUIRE(format.qualification_run);
    check_vram_capture(format, expected);
    std::cout << nlohmann::json{{"event", "test.usb_vram.negotiated_mode"},
                                {"device", config.cuda_device_index},
                                {"hdmi_timing_query_confirmed", format.active_hdmi},
                                {"width", format.width},
                                {"height", format.height},
                                {"pixel_format", format.pixel_format},
                                {"row_bytes", format.bytes_per_line},
                                {"frame_bytes", format.size_image},
                                {"rate_numerator", format.cadence.negotiated.numerator},
                                {"rate_denominator", format.cadence.negotiated.denominator}}
                     .dump()
              << '\n';
    if (!admitted)
      admitted = mode(format);
    CHECK(mode(format) == *admitted);
    const auto receive = [&] {
      REQUIRE(ready.try_acquire_for(5s));
    };
    std::uint64_t prior{};
    for (unsigned i = 0; i < 16;) {
      receive();
      camera::FilledCaptureSlotLease lease;
      if (!session.try_take_filled(&lease).ok())
        continue;
      const auto arrival = lease.arrival();
      const auto bytes = lease.bytes();
      auto image = lease.take_source();
      REQUIRE(session.return_after_h2d(std::move(lease)).ok());
      REQUIRE(bool(image));
      CHECK(bytes == format.size_image);
      CHECK(arrival.ingress_ns > 0);
      CHECK(arrival.ingress_ns <= arrival.monotonic_ns);
      CHECK(arrival.ordinal > prior);
      prior = arrival.ordinal;
      const auto& grant = image.lease.grant();
      CHECK(grant.request.view.fits(grant.request.key.useful_bytes));
      CHECK(grant.request.key.useful_bytes == bytes);
      const auto& shape = grant.request.view.shape;
      CHECK(shape.width == format.width);
      CHECK(shape.height == format.height);
      CHECK(shape.row_bytes == format.bytes_per_line);
      CHECK(shape.channels == (format.pixel_format == V4L2_PIX_FMT_NV12
                                   ? gpu::SourceChannels::Yuv
                                   : gpu::SourceChannels::Bgr));
      CHECK(grant.request.producer == gpu::DmaProducer::Capture);
      CHECK(grant.request.padded_bytes == gpu::kDmaSlotBytes);
      if (!i) {
        std::vector<unsigned char> content(bytes);
        MMLTK_REQUIRE_CUDA(cudaMemcpy(content.data(), reinterpret_cast<void*>(image.address), bytes,
                                      cudaMemcpyDeviceToHost));
        const auto written = [](auto pixel) {
          return pixel != 0xa5;
        };
        const auto rows = std::size_t{format.bytes_per_line} * format.height;
        REQUIRE(std::any_of(content.begin(), content.begin() + rows, written));
        if (format.pixel_format == V4L2_PIX_FMT_NV12)
          REQUIRE(std::any_of(content.begin() + rows, content.end(), written));
        if (!held)
          first = std::move(content);
      }
      if (!held)
        held = std::move(image);
      else
        CHECK(held.lease.grant().ticket.slot != grant.ticket.slot);
      REQUIRE(first.size() == bytes);
      ++i;
    }
    // Keep the original wire-image grant across both runs while the Live
    // owner independently acquires and retires the current analysis read.
    mmltk::backend::media::live::test_support::verify_generated_usb_overlap(
        session, start.identity, config.cuda_device_index, receive, [&] {
          return std::array{observed.frames.load(), observed.rounds.load(), observed.reaped.load()};
        });
    REQUIRE(retirement.finish());
    CHECK(observed.invalid.load() == 0);
    CHECK(observed.frames.load() >= before + 16);
    CHECK(observed.reaped.load() >= observed.compacted.load());
    CHECK(observed.compacted.load() >= observed.frames.load() * format.size_image);
    CHECK(observed.uploaded.load() == observed.read_back.load());
    CHECK(observed.uploaded.load() >= observed.rounds.load() * sizeof(UsbFrameLedger));
    while (ready.try_acquire()) {
    }
    std::vector<unsigned char> check(first.size());
    MMLTK_REQUIRE_CUDA(cudaMemcpy(check.data(), reinterpret_cast<void*>(held.address), check.size(),
                                  cudaMemcpyDeviceToHost));
    CHECK(first == check);
  }
  held = {};
  REQUIRE_FALSE(pool->Latest());
  physical_wire_evidence(config.cuda_device_index, WireInspection::Reacquire);
}

TEST_CASE("Physical USB acquisition measures warmed GPU visibility independently of inference",
          "[dma_capture][usb][hardware][usb_acquisition][.benchmark]") {
  namespace perf = mmltk::backend::media::live::performance;
  using mmltk::common::system::steady_clock_now_ns;
  const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
  const auto* name = std::getenv("MMLTK_CAPTURE_TRANSPORT");
  if (!path || !*path || !name)
    SKIP("An explicitly supervised physical USB route and active camera are required");
  const auto route =
      mmltk::frameworks::reflection::try_enum_from_name<camera::CaptureTransport>(name);
  REQUIRE(route);
  REQUIRE((*route == camera::CaptureTransport::UsbVramDma ||
           *route == camera::CaptureTransport::UsbDmaRows ||
           *route == camera::CaptureTransport::UsbDmaChannels ||
           *route == camera::CaptureTransport::UsbGdrRows));
  auto config = physical_camera_config();
  // Match the application lifetime: source pools exist before the capture
  // worker enters its restricted placement and registration policy.
  auto* pool = gpu::DeviceDmaSession::Application().Find(config.cuda_device_index);
  REQUIRE(pool);
  const auto identity = pool->capability().identity;
  INFO(pool->capability().reason);
  if (*route == camera::CaptureTransport::UsbVramDma)
    REQUIRE(pool->backing().kind == gpu::SourceBacking::ExporterDmaBuf);
  pool->context().Bind();
  INFO(support::select_cuda_test_device(config.cuda_device_index));
  config.device_path = path;
  config.selection.camera = *route;
  config.width = 1920;
  config.height = 1080;
  config.rate_cap = {120, 1};
  const auto expected = physical_mode(config);
  config.capture_windows = gpu::kDmaSlots - 1;
  config.independent_windows = 1;
  config.usb_observing = []() noexcept {
    return true;
  };
  // The producer writes each fixed observation once. Aggregate only after
  // physical shutdown, without formatting, allocation or a per-frame mutex.
  constexpr unsigned capacity = 4096;
  auto observations = std::make_unique<camera::UsbFrameObservation[]>(capacity);
  std::atomic_uint count{};
  std::atomic_uint64_t reaped{};

  struct Request {
    std::uint64_t stamp;
    std::size_t bytes;
    unsigned outstanding;
  };

  auto requests = std::make_unique<Request[]>(capacity);
  std::atomic_uint request_count{};
  std::atomic_bool sample_requests{};
  config.observe_usb = [&](const camera::UsbFrameObservation& frame) {
    const auto index = count.fetch_add(1, std::memory_order_relaxed);
    if (index < capacity)
      observations[index] = frame;
  };
  config.observe_usb_work = [&](camera::UsbWork work, std::uint64_t stamp, std::size_t bytes,
                                unsigned outstanding) {
    if (work != camera::UsbWork::Reaped)
      return;
    reaped.fetch_add(bytes, std::memory_order_relaxed);
    if (!sample_requests.load(std::memory_order_relaxed))
      return;
    const auto index = request_count.fetch_add(1, std::memory_order_relaxed);
    if (index < capacity)
      requests[index] = {stamp, bytes, outstanding};
    if (index + 1 >= capacity)
      sample_requests.store(false, std::memory_order_relaxed);
  };
  std::counting_semaphore<> ready(0);
  camera::CaptureSession session(config);
  session.set_filled_frame_listener([&] { ready.release(); });
  const auto start = session.start();
  CaptureRetirement retirement(session, start);
  INFO(start.status.message);
  REQUIRE(start.running());
  unsigned received{};
  const auto receive = [&] {
    if (!ready.try_acquire_for(std::chrono::seconds(received ? 5 : 15)))
      return false;
    camera::FilledCaptureSlotLease lease;
    if (!session.try_take_filled(&lease).ok())
      return true;
    const bool valid = lease.bytes() == expected.frame_bytes &&
                       lease.pixel_format() == expected.fourcc && !lease.short_frame();
    const auto returned = session.return_after_h2d(std::move(lease));
    ++received;
    return valid && returned.ok();
  };
  bool advancing = true;
  while (advancing && received < perf::capture_warmup_operations)
    advancing = receive();
  const auto format = session.snapshot_format();
  const auto beginning = steady_clock_now_ns();
  sample_requests.store(true, std::memory_order_relaxed);
  constexpr std::uint64_t interval = std::uint64_t{perf::capture_analysis_seconds} * 1'000'000'000;
  const auto end = beginning + interval * perf::capture_window_count;
  while (advancing && steady_clock_now_ns() < end)
    advancing = receive();
  const auto before_stop = session.snapshot_stats();
  const auto error = session.last_error();
  const bool stopped = retirement.finish();
  INFO("Acquisition shutdown: " << session.last_error()
                                << ", published=" << before_stop.filled_frames_published
                                << ", observed=" << count.load() << ", reaped=" << reaped.load());
  REQUIRE(retirement.settled());
  const auto summarize = [](std::vector<std::uint64_t> values) {
    // CLEANUP-OFF: Acquisition owns a by-value max_ns report; Wayland owns a mutable-span maximum_observed_ns schema. Both already share sample_quantiles.
    std::ranges::sort(values);
    nlohmann::json result{{"count", values.size()}};
    // CLEANUP-ON
    if (!values.empty())
      result["max_ns"] = values.back();
    for (const auto& [percentile, value] : support::sample_quantiles(values))
      if (value)
        result["p" + std::to_string(percentile) + "_ns"] = *value;
    return result;
  };
  nlohmann::json report{
    {"event", "test.usb.warmed_acquisition"},
    {"route", name},
    {"device", config.cuda_device_index},
    {"gpu_uuid", identity.gpu_uuid},
    {"gpu_pci", identity.pci},
    {"boot", identity.boot},
    {"package", identity.package},
    {"width", format.width},
    {"height", format.height},
    {"pixel_format", format.pixel_format},
    {"frame_bytes", format.size_image},
    {"rate", {format.cadence.negotiated.numerator, format.cadence.negotiated.denominator}},
    {"request_bytes", format.usb_request_bytes},
    {"request_depth", format.usb_request_depth},
    {"active_hdmi_query", format.active_hdmi},
    {"advancing", advancing},
    {"reaped_bytes", reaped.load()},
    {"observations", count.load()},
    {"published", before_stop.filled_frames_published},
    {"dropped", before_stop.frames_dropped},
    {"corrupt", before_stop.usb_corrupt_frames},
    {"error", error},
    {"stop_ok", stopped},
    {"stop_error", session.last_error()},
    {"first_marker", *route == camera::CaptureTransport::UsbVramDma ? "kernel request completion"
                                                                    : "userspace request reap"},
    {"first_wire_byte", nullptr}};
  if (format.input_timing.width && format.input_timing.height)
    report["input_timing"] = {
      {"width", format.input_timing.width},
      {"height", format.input_timing.height},
      {"rate", {format.input_timing.rate.numerator, format.input_timing.rate.denominator}}};
  const auto sampled_requests = std::min(request_count.load(), capacity);
  for (unsigned frame_index = 0; frame_index < std::min(count.load(), capacity); ++frame_index) {
    const auto& frame = observations[frame_index];
    if (!sampled_requests || !frame.arrival.ordinal || frame.first_chunk_ns < requests[0].stamp ||
        frame.last_request_ns > requests[sampled_requests - 1].stamp)
      continue;
    std::vector<std::uint64_t> gaps;
    std::vector<std::uint64_t> offsets;
    std::vector<std::size_t> request_bytes;
    std::uint64_t previous{}, bytes{};
    unsigned chunks{}, minimum_outstanding = UINT_MAX;
    for (unsigned i = 0; i < sampled_requests; ++i) {
      const auto& request = requests[i];
      if (request.stamp < frame.first_chunk_ns || request.stamp > frame.last_request_ns)
        continue;
      if (previous && request.stamp >= previous)
        gaps.push_back(request.stamp - previous);
      if (report["request_samples"].size() < 3) {
        offsets.push_back(request.stamp - frame.first_chunk_ns);
        request_bytes.push_back(request.bytes);
      }
      previous = request.stamp;
      bytes += request.bytes;
      ++chunks;
      minimum_outstanding = std::min(minimum_outstanding, request.outstanding);
    }
    if (chunks)
      report["request_samples"].push_back(
          {{"ordinal", frame.arrival.ordinal},
           {"chunks", chunks},
           {"bytes", bytes},
           {"gaps", summarize(gaps)},
           {"minimum_submitted_unreaped", minimum_outstanding},
           {"span_ns", frame.last_request_ns - frame.first_chunk_ns},
           {"completion_offsets_ns", offsets},
           {"completed_bytes", request_bytes}});
    if (report["request_samples"].size() == 3)
      break;
  }
  bool measured = advancing && count.load() <= capacity;
  for (unsigned window = 0; window < perf::capture_window_count; ++window) {
    std::vector<std::uint64_t> acquisition, arrival, final, assembly, empty_queue;
    std::vector<std::uint64_t> reap, visibility, assembly_wall, first_write, first_settled,
        write_to_ready;
    unsigned dropped{}, corrupt{};
    const auto lower = beginning + window * interval;
    for (unsigned i = 0; i < std::min(count.load(), capacity); ++i) {
      const auto& frame = observations[i];
      const auto stamp = frame.ready_ns ? frame.ready_ns : frame.last_request_ns;
      if (stamp < lower || stamp >= lower + interval)
        continue;
      dropped += frame.dropped;
      corrupt += frame.corrupt;
      if (!frame.arrival.ordinal || !frame.first_chunk_ns ||
          frame.last_request_ns < frame.first_chunk_ns || frame.ready_ns < frame.last_request_ns)
        continue;
      acquisition.push_back(frame.ready_ns - frame.first_chunk_ns);
      arrival.push_back(frame.last_request_ns - frame.first_chunk_ns);
      final.push_back(frame.ready_ns - frame.last_request_ns);
      empty_queue.push_back(frame.queue_gap_ns);
      if (frame.assembly_timed)
        assembly.push_back(frame.assembly_gpu_ns);
      if (frame.reap_ns)
        reap.push_back(frame.reap_ns);
      if (frame.visibility_ns)
        visibility.push_back(frame.visibility_ns);
      if (frame.assembly_ns)
        assembly_wall.push_back(frame.assembly_ns);
      if (frame.first_write_ns >= frame.first_chunk_ns && frame.first_write_ns <= frame.ready_ns) {
        first_write.push_back(frame.first_write_ns - frame.first_chunk_ns);
        write_to_ready.push_back(frame.ready_ns - frame.first_write_ns);
        if (frame.first_settled_ns >= frame.first_write_ns &&
            frame.first_settled_ns <= frame.ready_ns)
          first_settled.push_back(frame.first_settled_ns - frame.first_write_ns);
      }
    }
    measured &= !acquisition.empty() && !dropped && !corrupt;
    report["windows"].push_back(
        {{"index", window},
         {"duration_ns", interval},
         {"frames", acquisition.size()},
         {"fps", double(acquisition.size()) / perf::capture_analysis_seconds},
         {"dropped", dropped},
         {"corrupt", corrupt},
         {"first_request_to_gpu", summarize(acquisition)},
         {"first_to_final_request", summarize(arrival)},
         {"final_request_to_gpu", summarize(final)},
         {"assembly_gpu", summarize(assembly)},
         {"queue_empty_after_reap", summarize(empty_queue)},
         {"reap_calls", summarize(reap)},
         {"visibility_calls", summarize(visibility)},
         {"assembly_wall", summarize(assembly_wall)},
         {"first_request_to_first_gpu_write", summarize(first_write)},
         {"first_write_to_first_settlement", summarize(first_settled)},
         {"first_write_to_frame_ready", summarize(write_to_ready)}});
  }
  // Complete the JSON record before the reporter writes its terminal status
  // on stderr; otherwise a buffered tail can interleave with that status.
  std::cout << report.dump() << std::endl;
  INFO("Warmed acquisition report above; " << error);
  CHECK(stopped);
  CHECK(advancing);
  CHECK(count.load() <= capacity);
  CHECK(measured);
  REQUIRE(format.transport == *route);
  check_physical_mode(format, expected);
}
}  // namespace
