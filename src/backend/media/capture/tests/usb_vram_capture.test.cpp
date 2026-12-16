#include "src/backend/media/live/tests/support/live_usb_overlap.h"
#include "src/backend/media/capture/detail/usb_vram_session.h"
#include "src/backend/media/capture/capture_session.h"
#include <cstdint>
#include "src/backend/media/capture/capture_transport.h"
#include "src/backend/media/capture/source_rate.h"
#include "src/common/system/capture_worker_placement.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/test_support/cuda_test_utils.hpp"
#include "src/test_support/async_test_utils.hpp"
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
#include <cstdlib>
#include <latch>
#include <semaphore>
#include <string_view>
#include <utility>
#include <vector>
namespace {
namespace camera = mmltk::backend::media::capture;
namespace gpu = mmltk::frameworks::gpu;
namespace support = mmltk::testsupport;
using namespace camera::capture_internal;
TEST_CASE("UVC complete frames compact ascending device ranges and preserve both guards", "[dma_capture][usb][cuda]") {
 REQUIRE(support::checked_cuda_device_count());
 support::ScopedTestStream stream(0);
 auto device = support::allocate_cuda_test_object<UsbFrameLedger>();
 auto slots = support::allocate_cuda_test_object<std::array<std::uint8_t, USB_VRAM_SLOT_BYTES + 2>>();
 auto* base = reinterpret_cast<std::uint8_t*>(slots.get());
 const unsigned payload = GENERATE(1920U * 1080U * 3U, 1920U * 1080U * 3U / 2U, 1920U * 1080U * 3U + 1080U * 16U);
 UsbFrameLedger ledger{.expected = payload, .maximum = 4 * USB_VRAM_CHUNK};
 std::vector<std::uint8_t> pixels(ledger.expected), wire(USB_VRAM_SLOT_BYTES + 2, 0x5a);
 for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = static_cast<std::uint8_t>(i * 29 + 7);
 std::size_t position{};
 while (position < pixels.size()) {
  auto* chunk = wire.data() + 1 + ledger.count * USB_VRAM_CHUNK;
  const unsigned header = ledger.count % 4 ? 0 : 12;
  const auto length = std::min<std::size_t>(USB_VRAM_CHUNK - header, pixels.size() - position);
  if (header) {
   chunk[0] = static_cast<std::uint8_t>(header);
   chunk[1] = UVC_STREAM_FID | UVC_STREAM_PTS | UVC_STREAM_SCR;
   if (pixels.size() - position <= ledger.maximum - header) chunk[1] |= UVC_STREAM_EOF;
  }
  std::copy_n(pixels.data() + position, length, chunk + header);
  ledger.actual[ledger.count++] = static_cast<unsigned>(header + length);
  position += length;
 }
 REQUIRE(ledger.count <= UsbFrameLedger::capacity);
 REQUIRE(cudaMemcpy(base, wire.data(), wire.size(), cudaMemcpyHostToDevice) == cudaSuccess);
 const auto total = std::exchange(ledger.count, ledger.count - 1);
 auto assemble = [&] {
  REQUIRE(compact_usb_frame(base + 1, device.get(), &ledger, stream.get()) == cudaSuccess);
  REQUIRE(cudaStreamSynchronize(stream.get()) == cudaSuccess);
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
 CHECK(ledger.pts == 0x5a5a5a5a);
 REQUIRE(cudaMemcpy(wire.data(), base, wire.size(), cudaMemcpyDeviceToHost) == cudaSuccess);
 CHECK(wire.front() == 0x5a);
 CHECK(wire.back() == 0x5a);
 CHECK(std::equal(pixels.begin(), pixels.end(), wire.begin() + 1));
}
TEST_CASE("UVC late corruption never satisfies the completed-frame contract", "[dma_capture][dma_fault][usb]") {
 REQUIRE(support::checked_cuda_device_count());
 enum class Damage { Header, Error, Fid, TooLong, EarlyEof, MissingEof, Clock, Extra, Overflow };
 const auto damage = GENERATE(Damage::Header, Damage::Error, Damage::Fid, Damage::TooLong, Damage::EarlyEof, Damage::MissingEof, Damage::Clock, Damage::Extra, Damage::Overflow);
 support::ScopedTestStream stream(0);
 auto frame = support::allocate_cuda_test_object<UsbFrameLedger>();
 auto storage = support::allocate_cuda_test_object<std::array<std::uint8_t, USB_VRAM_CHUNK * 2>>();
 auto* data = reinterpret_cast<std::uint8_t*>(storage.get());
 UsbFrameLedger ledger{.actual = {9, 9}, .count = 2, .expected = 6, .maximum = USB_VRAM_CHUNK};
 std::array<std::uint8_t, 9> head{6, UVC_STREAM_PTS, 73, 0, 0, 0, 22, 77, 99}, tail = head;
 tail[1] |= UVC_STREAM_EOF;
 switch (damage) {
  case Damage::Header: tail[0] = 5; break;
  case Damage::Error: tail[1] |= UVC_STREAM_ERR; break;
  case Damage::Fid: tail[1] |= UVC_STREAM_FID; break;
  case Damage::TooLong: ledger.actual[1] = USB_VRAM_CHUNK + 1; break;
  case Damage::EarlyEof: head[1] |= UVC_STREAM_EOF; break;
  case Damage::MissingEof: tail[1] = UVC_STREAM_PTS; break;
  case Damage::Clock: tail[2]++; break;
  case Damage::Extra: ledger.expected--; break;
  case Damage::Overflow: ledger.expected = USB_VRAM_SLOT_BYTES + 1; break;
 }
 REQUIRE(cudaMemcpy(data, head.data(), head.size(), cudaMemcpyHostToDevice) == cudaSuccess);
 REQUIRE(cudaMemcpy(data + USB_VRAM_CHUNK, tail.data(), tail.size(), cudaMemcpyHostToDevice) == cudaSuccess);
 const auto result = compact_usb_frame(data, frame.get(), &ledger, stream.get());
 if (damage == Damage::Overflow)
  CHECK(result == cudaErrorInvalidValue);
 else {
  REQUIRE(result == cudaSuccess);
  REQUIRE(cudaStreamSynchronize(stream.get()) == cudaSuccess);
  CHECK_FALSE(ledger.complete(1));
 }
}
TEST_CASE("USB original completion binds the exact grant independently of optional timing", "[dma_capture][usb]") {
 usb_vram_batch batch{.sequence = 51, .offset = USB_VRAM_CHUNK, .count = 2, .flags = USB_VRAM_OBSERVE, .reserved = 0};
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
TEST_CASE("UVC damaged predecessors preserve the next complete FID and its exact bytes", "[dma_capture][usb][cuda]") {
 REQUIRE(support::checked_cuda_device_count());
 support::ScopedTestStream stream(0);
 auto device = support::allocate_cuda_test_object<UsbFrameLedger>();
 using Input = std::array<std::uint8_t, USB_VRAM_CHUNK * 3 + 2>;
 auto slot = support::allocate_cuda_test_object<Input>();
 Input bytes{};
 bytes.fill(0x54);
 auto* p = bytes.data() + 1;
 p[0] = 2;
 p[1] = static_cast<std::uint8_t>(GENERATE(UVC_STREAM_EOF, UVC_STREAM_ERR, 0));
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
 REQUIRE(cudaMemcpy(slot.get(), bytes.data(), bytes.size(), cudaMemcpyHostToDevice) == cudaSuccess);
 UsbFrameLedger ledger{.actual = {4, 5, 5}, .count = 2, .expected = 6, .maximum = USB_VRAM_CHUNK};
 for (unsigned count : {2U, 3U}) {
  ledger.count = count;
  REQUIRE(compact_usb_frame(reinterpret_cast<std::uint8_t*>(slot.get()) + 1, device.get(), &ledger, stream.get()) == cudaSuccess);
  REQUIRE(cudaStreamSynchronize(stream.get()) == cudaSuccess);
  CHECK(ledger.processed == count);
  CHECK(ledger.complete(0) == (count == 3));
 }
 CHECK(ledger.discarded == 1);
 REQUIRE(cudaMemcpy(bytes.data(), slot.get(), bytes.size(), cudaMemcpyDeviceToHost) == cudaSuccess);
 CHECK(bytes.front() == 0x54);
 CHECK(bytes.back() == 0x54);
 const std::array<std::uint8_t, 6> expected{1, 2, 3, 4, 5, 6};
 CHECK(std::equal(expected.begin(), expected.end(), bytes.begin() + 1));
}
TEST_CASE("USB DMA requires a verified selection and physical camera custody", "[dma_capture][usb][hardware][usb_vram_physical]") {
 const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
 const auto* route = std::getenv("MMLTK_CAPTURE_TRANSPORT");
 if (!route || std::string_view(route) != mmltk::frameworks::reflection::enum_name(camera::CaptureTransport::UsbVramDma))
  SKIP("Active external HDMI and the supervisor's scoped USB DMA session are required");
 REQUIRE((path && *path));
 REQUIRE(mmltk::common::system::capture_partition_requested());
 camera::CaptureConfig config;
 // Hold the original wire image across restarts alongside an installed
 // result, an active inference source and a later witness publication.
 config.width = 1920;
 config.height = 1080;
 config.rate_cap = {120, 1};
 config.capture_windows = gpu::kDmaSlots - 1;
 config.independent_windows = 4;
 config.usb_observing = []() noexcept { return true; };
 struct Observations {
  std::atomic_uint64_t frames{}, rounds{}, reaped{}, uploaded{}, read_back{}, compacted{}, invalid{};
 } observed;
 config.observe_usb = [&](const camera::UsbFrameObservation& frame) {
  if (!frame.arrival.ordinal) return;
  if (!frame.batches || !frame.rounds || !frame.peak_queued || frame.peak_queued > USB_VRAM_DEPTH || !frame.dispatched_bytes || !frame.first_chunk_ns ||
      frame.arrival.ingress_ns != frame.first_chunk_ns || frame.first_chunk_ns > frame.last_request_ns || frame.ready_ns < frame.last_request_ns)
   ++observed.invalid;
  observed.rounds += frame.rounds;
  ++observed.frames;
 };
 config.observe_usb_work = [&](camera::UsbWork work, std::uint64_t, std::size_t bytes, unsigned) {
  using enum camera::UsbWork;
  if (work == Reaped) observed.reaped += bytes;
  if (work == LedgerUpload) observed.uploaded += bytes;
  if (work == LedgerReadback) observed.read_back += bytes;
  if (work == PixelCompaction) observed.compacted += bytes;
 };
 config.device_path = path;
 config.selection.camera = camera::CaptureTransport::UsbVramDma;
 std::counting_semaphore<> ready(0);
 camera::CaptureSession session(config);
 session.set_filled_frame_listener([&] { ready.release(); });
 gpu::DmaImageRead held;
 std::vector<unsigned char> first;
 const auto mode = [](const camera::CaptureFormatInfo& format) {
  return std::tuple{
   format.width, format.height, format.bytes_per_line, format.pixel_format, format.colorspace, format.quantization, format.ycbcr_encoding, format.transfer_function,
   format.cadence.negotiated.numerator, format.cadence.negotiated.denominator
  };
 };
 std::optional<decltype(mode(camera::CaptureFormatInfo{}))> admitted;
 for (int run = 0; run != 2; ++run) {
  const auto before = observed.frames.load();
  const auto start = session.start();
  INFO(start.status.message);
  bool settled = !start.has_custody();
  const auto finish = [&] {
   if (settled) return false;
   static_cast<void>(session.request_stop(start.identity));
   pollfd terminal{session.stop_terminal_event_fd(), POLLIN, 0};
   if (::poll(&terminal, 1, 15000) <= 0) return false;
   const auto end = session.try_take_stop_terminal();
   if (!end) return false;
   settled = session.finalize_stop(end).ok();
   return settled && end->status.ok();
  };
  const support::ScopedTestCleanup cleanup([&] {
   if (!settled) static_cast<void>(finish());
  });
  REQUIRE(start.running());
  REQUIRE(ready.try_acquire_for(std::chrono::seconds(15)));
  ready.release();
  auto format = session.snapshot_format();
  REQUIRE(format.qualification_run);
  REQUIRE(format.active_hdmi);
  if (!admitted) admitted = mode(format);
  CHECK(mode(format) == *admitted);
  REQUIRE((format.pixel_format == V4L2_PIX_FMT_BGR24 || format.pixel_format == V4L2_PIX_FMT_NV12));
  REQUIRE(format.bytes_per_line > 0);
  REQUIRE(format.cadence.negotiated.denominator > 0);
  REQUIRE(format.transport == camera::CaptureTransport::UsbVramDma);
  REQUIRE(format.usb_dma_mapping);
  CHECK(format.host_slots == 0);
  CHECK(format.lease_slots > 0);
  CHECK(format.registered_bytes_per_slot == 0);
  CHECK(format.usb_request_bytes == USB_VRAM_CHUNK);
  CHECK(format.usb_request_depth == USB_VRAM_DEPTH);
  CHECK(format.width == config.width);
  CHECK(format.height == config.height);
  // The nearest whole UVC interval for 120/1 fps is 83,333 ticks of 100 ns.
  CHECK(format.cadence.negotiated == camera::SourceRate::from(10'000'000, 83'333));
  const auto receive = [&] { REQUIRE(ready.try_acquire_for(std::chrono::seconds(5))); };
  std::uint64_t prior{};
  for (unsigned i = 0; i < 16;) {
   receive();
   camera::FilledCaptureSlotLease lease;
   if (!session.try_take_filled(&lease).ok()) continue;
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
   CHECK(shape.channels == (format.pixel_format == V4L2_PIX_FMT_NV12 ? gpu::SourceChannels::Yuv : gpu::SourceChannels::Bgr));
   CHECK(grant.request.producer == gpu::DmaProducer::Capture);
   CHECK(grant.request.padded_bytes == gpu::kDmaSlotBytes);
   if (!held) {
    first.resize(bytes);
    REQUIRE(cudaMemcpy(first.data(), reinterpret_cast<void*>(image.address), first.size(), cudaMemcpyDeviceToHost) == cudaSuccess);
    held = std::move(image);
   } else
    CHECK(held.lease.grant().ticket.slot != grant.ticket.slot);
   REQUIRE(first.size() == bytes);
   ++i;
  }
  // Keep the original wire-image grant across both runs while the Live
  // owner independently acquires and retires the current analysis read.
  mmltk::backend::media::live::test_support::verify_generated_usb_overlap(
   session, start.identity, receive, [&] { return std::array{observed.frames.load(), observed.rounds.load(), observed.reaped.load()}; });
  REQUIRE(finish());
  CHECK(observed.invalid.load() == 0);
  CHECK(observed.frames.load() >= before + 16);
  CHECK(observed.reaped.load() >= observed.compacted.load());
  CHECK(observed.compacted.load() >= observed.frames.load() * format.size_image);
  CHECK(observed.uploaded.load() == observed.read_back.load());
  CHECK(observed.uploaded.load() >= observed.rounds.load() * sizeof(UsbFrameLedger));
  while (ready.try_acquire()) {}
  std::vector<unsigned char> check(first.size());
  REQUIRE(cudaMemcpy(check.data(), reinterpret_cast<void*>(held.address), check.size(), cudaMemcpyDeviceToHost) == cudaSuccess);
  CHECK(first == check);
 }
}
}  // namespace
