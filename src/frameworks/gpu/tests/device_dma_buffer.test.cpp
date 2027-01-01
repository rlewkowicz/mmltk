#include "dma_test_fixture.h"
#include "common/io/scoped_fd.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/detail/dma_receipt_watch.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/memory/virtual_device_allocation.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <future>
#include <limits>
#include <memory>
#include <set>
#include <spawn.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace mmltk::frameworks::gpu {
namespace {
using Lease = DeviceDmaPool::Lease;
constexpr DmaCompletion visible{.original = true, .visible = true, .valid_payload = true};

DmaRequest image(std::uint32_t width, std::uint32_t height, bool planar = false) {
  const auto pixels = width * height;
  const auto bytes = pixels * (planar ? 12U : 3U);
  return {.key = {.object = {1}, .generation = 1, .useful_bytes = bytes},
          .view = {{planar ? SourceLayout::Planar : SourceLayout::Packed, SourceChannels::Rgb,
                    planar ? SourceElement::F32 : SourceElement::U8, width, height,
                    width * (planar ? 4U : 3U), planar ? pixels * 4U : 0U},
                   0,
                   bytes},
          .padded_bytes = (bytes + 4095U) & ~4095U,
          .producer = DmaProducer::File,
          .cache = true};
}

DmaRequest capture_image() {
  auto frame = image(432, 432);
  frame.producer = DmaProducer::Capture;
  frame.cache = false;
  return frame;
}

CUdeviceptr zeroed_reader_scratch() {
  CUdeviceptr scratch{};
  REQUIRE(cuMemAlloc(&scratch, 8) == CUDA_SUCCESS);
  try {
    REQUIRE(cuMemsetD32(scratch, 0, 2) == CUDA_SUCCESS);
    REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
  } catch (...) {
    static_cast<void>(cuMemFree(scratch));
    throw;
  }
  return scratch;
}

TEST_CASE(
    "device source views include pitch, plane spacing, nested origins and alignment in a single "
    "grant",
    "[dma_slots]") {
  auto full = image(2560, 1440);
  REQUIRE(full.valid());
  CHECK(full.padded_bytes == 11059200);
  ++full.padded_bytes;
  CHECK_FALSE(full.valid());
  auto packed = image(432, 432);
  REQUIRE(packed.valid());
  CHECK(packed.key.useful_bytes == 559872);
  packed.view.shape.channels = SourceChannels::Bgr;
  auto cropped = packed.view.crop({16, 8, 400, 400}, packed.padded_bytes);
  REQUIRE(cropped);
  const auto nested = cropped->crop({16, 16, 320, 320}, packed.padded_bytes);
  REQUIRE(nested);
  CHECK(nested->offset == 24 * 432 * 3 + 32 * 3);
  CHECK(nested->shape.origin_x == 32);
  CHECK_FALSE(cropped->crop({399, 1, 2, 2}, packed.padded_bytes));
  auto planar = image(432, 432, true);
  REQUIRE(planar.valid());
  CHECK(planar.padded_bytes == 2240512);
  CHECK(kDmaSlotBytes - 4 * planar.padded_bytes == 2097152);
  --planar.view.shape.plane_bytes;
  CHECK_FALSE(planar.valid());
  SourceImageView yuv{
    {SourceLayout::Nv12, SourceChannels::Yuv, SourceElement::U8, 1920, 1080, 2048, 2048 * 1080},
    0,
    2048 * 1620};
  REQUIRE(yuv.fits(yuv.bytes));
  CHECK(yuv.crop({12, 18, 320, 320}, yuv.bytes));
  CHECK_FALSE(yuv.crop({1, 1, 320, 320}, yuv.bytes));
  packed.alignment = 65536;
  CHECK_FALSE(packed.valid());
  CHECK_FALSE(VirtualDeviceAllocation::CheckedAddress(std::numeric_limits<CUdeviceptr>::max() - 1,
                                                      16, 3, 1, 1));
  CHECK_FALSE(
      VirtualDeviceAllocation::CheckedAddress(4096, kDmaSourceBytes, kDmaSourceBytes, 1, 1));
  CHECK_THROWS(DeviceDmaSession("3,0"));
}

TEST_CASE("removing or replacing a verified DMA receipt latches revocation",
          "[dma_slots][dma_fault]") {
  char path[] = "/tmp/mmltk-dma-receipt-XXXXXX";
  common::io::ScopedFd file(::mkstemp(path));
  REQUIRE(file.get() >= 0);
  detail::DmaReceiptWatch watch(path);
  REQUIRE_FALSE(watch.changed());
  char next[] = "/tmp/mmltk-dma-receipt-XXXXXX";
  common::io::ScopedFd replacement(::mkstemp(next));
  REQUIRE(replacement.get() >= 0);
  REQUIRE(::rename(next, path) == 0);
  REQUIRE(watch.changed());
  detail::DmaReceiptWatch current(path);
  REQUIRE_FALSE(current.changed());
  REQUIRE(::unlink(path) == 0);
  CHECK(current.changed());
  CHECK(watch.changed());
}

DmaCapability verified_exporter() {
  return {.identity = {.package = std::string(64, '1'),
                       .application = std::string(64, '2'),
                       .runtime = std::string(64, '3'),
                       .trial = "trial",
                       .boot = "boot",
                       .gpu_uuid = "gpu",
                       .pci = "pci",
                       .producer = "driver",
                       .topology = "path"},
          .state = DmaState::CheckPending,
          .resident_bytes = kDmaSourceBytes};
}

TEST_CASE("DMA admission requires current full-route evidence and distinguishes active loss",
          "[dma_slots][dma_fault]") {
  auto live = verified_exporter();
  live.identity.route = DmaRoute::File;
  live.identity.producer = "nvme";
  live.identity.filesystem = "fs";
  live.identity.mount = "mount";
  live.identity.object = "split";
  live.identity.generation = 1;
  live.identity.consumers = "cuda";
  DmaEvidence receipt{.identity = live.identity,
                      .installed = true,
                      .fixture_only = true,
                      .physical_transfer = true,
                      .visible = true,
                      .final_release = true,
                      .exact_result = true,
                      .all_consumers = true};
  CHECK_FALSE(evaluate_dma(live, receipt, true, false).admitted);
  CHECK(evaluate_dma(live, {}, false, false).legacy_permitted);
  receipt.fixture_only = false;
  REQUIRE(evaluate_dma(live, receipt, true, false).admitted);
  for (auto member : {&DmaIdentity::runtime, &DmaIdentity::trial, &DmaIdentity::package}) {
    auto changed = live;
    (changed.identity.*member)[0] = 'z';
    CHECK_FALSE(evaluate_dma(changed, receipt, false, true).admitted);
    CHECK_FALSE(evaluate_dma(changed, receipt, false, true).legacy_permitted);
  }
  auto unlocked = live;
  unlocked.identity.unlock = true;
  CHECK_FALSE(evaluate_dma(unlocked, receipt, true, false).admitted);
  ++live.identity.generation;
  auto lost = evaluate_dma(live, receipt, false, true);
  CHECK(lost.capability.state == DmaState::Revoked);
  CHECK_FALSE(lost.legacy_permitted);
  receipt.identity = live.identity;
  receipt.final_release = false;
  CHECK_FALSE(evaluate_dma(live, receipt, true, false).admitted);
  receipt.final_release = true;
  live.identity.route = receipt.identity.route = DmaRoute::RawRegion;
  CHECK_FALSE(evaluate_dma(live, receipt, true, false).admitted);
}

TEST_CASE(
    "Capture confirmation matches the cached exporter independently of live producer admission",
    "[dma_slots][dma_settings][dma_fault]") {
  static_assert(!std::is_default_constructible_v<CaptureRead>);
  const auto exporter = verified_exporter();
  for (const auto route : {DmaRoute::Usb, DmaRoute::Desktop}) {
    CAPTURE(static_cast<unsigned>(route));
    CaptureReceipt receipt{.evidence = {.identity = exporter.identity,
                                        .installed = true,
                                        .physical_transfer = true,
                                        .visible = true,
                                        .final_release = true,
                                        .exact_result = true,
                                        .all_consumers = true}};
    auto& id = receipt.evidence.identity;
    id.route = route;
    if (route == DmaRoute::Usb)
      id.producer = "usb";
    id.graphics_session = "display";
    id.consumers = "live";
    id.negotiated_format = "1920x1080 60/1";
    REQUIRE(receipt.matches_exporter(exporter));
    auto live = exporter;
    live.identity = id;
    REQUIRE(evaluate_dma(live, receipt.evidence, true, false).admitted);
    for (auto member : {&DmaIdentity::producer, &DmaIdentity::negotiated_format,
                        &DmaIdentity::graphics_session, &DmaIdentity::consumers}) {
      auto changed = live;
      (changed.identity.*member) += "-changed";
      const auto lost = evaluate_dma(changed, receipt.evidence, false, true);
      CHECK_FALSE(lost.admitted);
      CHECK_FALSE(lost.legacy_permitted);
    }
    const auto matches_after = [&](auto alter) {
      auto changed = exporter;
      alter(changed);
      return receipt.matches_exporter(changed);
    };
    for (auto member : {&DmaIdentity::runtime, &DmaIdentity::topology, &DmaIdentity::application,
                        &DmaIdentity::gpu_uuid})
      CHECK_FALSE(matches_after([&](auto& device) { (device.identity.*member).front() = 'a'; }));
    if (route == DmaRoute::Desktop)
      CHECK_FALSE(matches_after([](auto& device) { device.identity.producer = "other driver"; }));
    CHECK_FALSE(matches_after([](auto& device) { device.identity.unlock = true; }));
    CHECK_FALSE(matches_after([](auto& device) { device.identity.generation = 1; }));
    CHECK_FALSE(matches_after([](auto& device) { --device.slot_count; }));
    CHECK_FALSE(matches_after([](auto& device) { --device.slot_bytes; }));
    CHECK_FALSE(matches_after([](auto& device) { --device.resident_bytes; }));
    CHECK_FALSE(matches_after([](auto& device) { device.state = DmaState::Revoked; }));
    for (auto flag :
         {&DmaEvidence::fixture_only, &DmaEvidence::installed, &DmaEvidence::final_release,
          &DmaEvidence::explicit_raw_authority, &DmaEvidence::unlock_boot_verified}) {
      auto invalid = receipt;
      invalid.evidence.*flag = !(invalid.evidence.*flag);
      CHECK_FALSE(invalid.matches_exporter(exporter));
    }
    auto unlocked = exporter;
    unlocked.identity.unlock = true;
    id.unlock = true;
    CHECK_FALSE(receipt.matches_exporter(unlocked));
    receipt.evidence.unlock_boot_verified = true;
    CHECK(receipt.matches_exporter(unlocked));
    id.unlock = false;
    receipt.evidence.unlock_boot_verified = false;
    id.route = DmaRoute::Memory;
    CHECK_FALSE(receipt.matches_exporter(exporter));
    id.route = route;
    id.producer.clear();
    CHECK_FALSE(receipt.matches_exporter(exporter));
  }
}

void check_packing(DeviceDmaPool& pool, bool planar) {
  auto request = image(432, 432, planar);
  std::array<Lease, 15> holds{};
  const auto stride = planar ? 4U : 15U;
  for (std::uint32_t i = 0; i < holds.size(); ++i) {
    request.key.sample = i;
    auto& lease = holds[i];
    lease = pool.Reserve(request, true);
    REQUIRE(lease);
    CHECK(lease.grant().ticket.slot == i / stride);
    CHECK(lease.grant().offset == i % stride * request.padded_bytes);
    CHECK(lease.grant().contains(0, request.padded_bytes));
    CHECK_FALSE(lease.grant().contains(request.padded_bytes, 1));
  }
}

DmaAccess deferred(Lease& lease) {
  const auto access = lease.TrySubmitDeferred();
  REQUIRE(access);
  return *access;
}

Lease write(DeviceDmaPool& pool, const DmaRequest& request, unsigned char value,
            bool reserve_callback = false) {
  auto writer = pool.Reserve(request);
  REQUIRE(writer);
  pool.context().Bind();
  const auto access = reserve_callback ? deferred(writer) : writer.Submit();
  if (pool.backing().kind == SourceBacking::CudaAllocation)
    REQUIRE(access.dma_buf == -1);
  else
    REQUIRE(access.dma_buf == pool.registration_fd());
  REQUIRE(cuMemsetD8(access.address, value, request.padded_bytes) == CUDA_SUCCESS);
  REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
  return writer.PublishAndRead(visible);
}

void read_byte(CUdeviceptr pointer, unsigned char expected) {
  unsigned char value{};
  REQUIRE(cuMemcpyDtoH(&value, pointer, 1) == CUDA_SUCCESS);
  REQUIRE(value == expected);
}

TEST_CASE(
    "ten persistent windows per UUID survive load, context imports, edit and physical retirement",
    "[dma_slots][dma_memory]") {
  const int device_count = mmltk::testsupport::checked_cuda_device_count();
  REQUIRE(device_count > 0);
  DeviceDmaSession session;
  auto devices = session.devices();
  REQUIRE(devices.size() == static_cast<std::size_t>(device_count));
  std::set<std::array<std::uint8_t, 16>> uuids;
  std::set<std::uint64_t> inodes;
  for (int ordinal = 0; ordinal < device_count; ++ordinal) {
    INFO(devices.at(ordinal).reason);
    auto* pool = session.Find(ordinal);
    REQUIRE(pool);
    test_support::require_external_dma(*pool);
    REQUIRE(pool->Recheck().state == DmaState::CheckPending);
    const auto backing = pool->backing();
    REQUIRE(uuids.insert(backing.uuid).second);
    REQUIRE(inodes.insert(backing.inode).second);
    REQUIRE(backing.resident_bytes >= 110592000);
    check_packing(*pool, false);
    check_packing(*pool, true);
    auto full = image(2560, 1440);
    {
      auto capture = pool->ReserveCapture(2);
      CHECK_THROWS(pool->ReserveCapture(1));
      std::array<Lease, 8> ordinary;
      for (auto& held : ordinary) {
        held = pool->Reserve(full);
        REQUIRE(held);
      }
      CHECK_FALSE(pool->Reserve(full));
      auto camera = full;
      camera.producer = DmaProducer::Capture;
      camera.cache = false;
      REQUIRE(pool->Reserve(camera));
    }
    auto oversize = full;
    oversize.padded_bytes += 4096;
    CHECK_THROWS(pool->Reserve(oversize));
    std::array<Lease, 10> holds{};
    std::array<DmaTicket, 10> tickets{};
    CUdeviceptr first{};
    for (std::uint32_t i = 0; i < holds.size(); ++i) {
      full.key.sample = i;
      if (i == 9)
        CHECK_FALSE(pool->Reserve(full, true));
      holds[i] = write(*pool, full, static_cast<unsigned char>(i + 1));
      tickets[i] = holds[i].grant().ticket;
      const auto access = holds[i].Submit();
      if (!i)
        first = access.address;
      CHECK(access.address == first + i * 11059200ULL);
      REQUIRE(pool->Cached(full));
    }
    CHECK_FALSE(pool->Reserve(full));
    full.key.generation++;
    CHECK_FALSE(pool->Cached(full));
    for (std::uint32_t i = 0; i < holds.size(); ++i) {
      read_byte(first + i * 11059200ULL + 11059199, static_cast<unsigned char>(i + 1));
      holds[i].Complete(visible);
    }
    DeviceContext isolated(ordinal, cuda_image_copy_backend());
    auto other = pool->ImportContext(isolated);
    REQUIRE(other->backing() == backing);
    auto alias = other->Acquire(tickets[0]);
    REQUIRE(alias);
    auto editor = pool->BeginEdit(tickets[0]);
    REQUIRE(editor);
    CHECK_FALSE(editor.ready());
    CHECK_THROWS(editor.TrySubmitDeferred());
    std::stop_source stop;
    stop.request_stop();
    CHECK_FALSE(editor.WaitReady(stop.get_token()));
    CHECK_FALSE(pool->Acquire(tickets[0]));
    isolated.Bind();
    ImageStream stream(isolated);
    read_byte(deferred(alias).address, 1);
    alias.CompleteAfter(reinterpret_cast<CUstream>(stream.native_handle()), visible);
    REQUIRE(editor.WaitReady());
    other.reset();
    REQUIRE(editor.ready());
    pool->context().Bind();
    auto edited = editor.Submit();
    REQUIRE(cuMemsetD8(edited.address, 47, 1) == CUDA_SUCCESS);
    REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
    auto dirty = editor.PublishAndRead(visible);
    CHECK(dirty.grant().revision == 1);
    CHECK_FALSE(pool->Acquire(tickets[0]));
    CHECK_FALSE(pool->Cached(edited.grant.request));
    auto live = full;
    live.producer = DmaProducer::Capture;
    live.cache = false;
    live.producer_epoch = pool->BeginProducer();
    auto cancelled = pool->Reserve(live);
    REQUIRE(cancelled);
    const auto cancelled_ticket = cancelled.Submit().grant.ticket;
    cancelled.Complete(
        {.original = true, .cancellation_requested = true, .cancellation_drained = true});
    CHECK_FALSE(pool->Acquire(cancelled_ticket));
    CHECK_FALSE(pool->Latest());
    auto newest = write(*pool, live, 51);
    REQUIRE(pool->Latest().grant().ticket == newest.grant().ticket);
    CHECK_FALSE(pool->Acquire(tickets.back()));
    CHECK(pool->backing() == backing);
    read_byte(dirty.Submit().address, 47);
    dirty.Complete(visible);
    auto retained = pool->Latest();
    REQUIRE(retained);
    auto revoked = pool->ImportContext(isolated);
    revoked->Quarantine(cudaErrorInvalidDevice);
    CHECK_FALSE(pool->available());
    CHECK_THROWS(retained.Submit());
    CHECK_THROWS(retained.TrySubmitDeferred());
    CHECK_FALSE(pool->Reserve(full));
    CHECK_FALSE(evaluate_dma(pool->capability(), {}, false, true).legacy_permitted);
  }
}

TEST_CASE("publication follows capture order across edits, withdrawal and replacement",
          "[dma_slots][dma_memory]") {
  test_support::DmaPoolFixture source;
  auto* pool = &source.pool;
  test_support::require_external_dma(*pool);
  auto frame = capture_image();
  frame.producer_epoch = pool->BeginProducer();
  auto a = write(*pool, frame, 1);
  auto pending = pool->Reserve(frame);
  REQUIRE(pending);
  auto edit = pool->BeginEdit(a.grant().ticket);
  a = {};
  REQUIRE(edit.WaitReady());
  auto submit = [](Lease& lease) {
    REQUIRE(cuMemsetD8(lease.Submit().address, 2, 1) == CUDA_SUCCESS);
    REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
  };
  submit(edit);
  a = edit.PublishAndRead(visible);
  CHECK(pool->Latest().grant().ticket == a.grant().ticket);
  submit(pending);
  auto b = pending.PublishAndRead(visible);
  CHECK(pool->Latest().grant().ticket == b.grant().ticket);
  edit = pool->BeginEdit(a.grant().ticket);
  a = {};
  REQUIRE(edit.WaitReady());
  submit(edit);
  edit.Complete(visible);
  CHECK(pool->Latest().grant().ticket == b.grant().ticket);
  auto late = pool->Reserve(frame);
  auto newer = write(*pool, frame, 3);
  auto delayed = pool->Reserve(frame);
  submit(late);
  late.Complete(visible);
  CHECK(pool->Latest().grant().ticket == newer.grant().ticket);
  REQUIRE(pool->WithdrawProducer(frame.producer_epoch));
  CHECK_FALSE(pool->Latest());
  CHECK(pool->Acquire(newer.grant().ticket));
  CHECK_FALSE(pool->Reserve(frame));
  const auto old = frame.producer_epoch;
  frame.producer_epoch = pool->BeginProducer();
  auto replacement = write(*pool, frame, 4);
  submit(delayed);
  delayed.Complete(visible);
  CHECK_FALSE(pool->WithdrawProducer(old));
  CHECK(pool->Latest().grant().ticket == replacement.grant().ticket);
  REQUIRE(pool->WithdrawProducer(frame.producer_epoch));
  const auto ticket = replacement.grant().ticket;
  replacement = {};
  b = {};
  newer = {};
  std::array<Lease, kDmaSlots> windows;
  for (auto& held : windows) {
    held = pool->Reserve(image(2560, 1440));
    REQUIRE(held);
  }
  CHECK_FALSE(pool->Acquire(ticket));
  windows = {};
  DmaRequest packet{
    .key = {.generation = 1, .useful_bytes = 1},
    .view = {{SourceLayout::Packet, SourceChannels::Scalar, SourceElement::U8, 1, 1, 1}, 0, 1},
    .padded_bytes = 1,
    .alignment = 1,
    .producer = DmaProducer::Cuda};
  auto byte = pool->Reserve(packet);
  REQUIRE(byte);
  packet.view = {
    {SourceLayout::Numeric, SourceChannels::Scalar, SourceElement::F32, 1, 1, 4}, 0, 4};
  packet.padded_bytes = packet.key.useful_bytes = 4;
  auto scalar = pool->Reserve(packet);
  REQUIRE(scalar);
  CHECK(scalar.grant().offset == 4);
  CHECK(scalar.Submit().address % 4 == 0);
  scalar.NotSubmitted();
}

struct SliceCounters final {
  using Event = SliceObservation::Event;
  std::atomic<std::uint64_t> group{}, callback{}, mutex_ns{}, published{}, retired{}, useful{},
      padded{}, reader_ns{};
  SliceObservation::Clock::time_point start = SliceObservation::Clock::now();

  static void observe(void* self, Event event, const DmaGrant* grant,
                      std::chrono::nanoseconds elapsed) noexcept {
    auto& counters = *static_cast<SliceCounters*>(self);
    counters.mutex_ns += elapsed.count();
    if (event == Event::GroupPressure)
      ++counters.group;
    if (event == Event::CallbackPressure)
      ++counters.callback;
    if (event == Event::Published) {
      ++counters.published;
      counters.useful += grant->request.key.useful_bytes;
      counters.padded += grant->request.padded_bytes;
    }
    if (event == Event::Retired) {
      ++counters.retired;
      counters.reader_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               SliceObservation::Clock::now() - counters.start)
                               .count();
    }
  }
};

std::unique_ptr<DeviceDmaPool> measured_pool(DeviceDmaSession& session,
                                             const std::shared_ptr<SliceCounters>& counters) {
  auto* owner = session.Find(0);
  REQUIRE(owner);
  test_support::require_external_dma(*owner);
  auto pool = owner->ImportContext(owner->context(), {counters, SliceCounters::observe});
  REQUIRE(pool->backing() == owner->backing());
  return pool;
}

TEST_CASE("A displaced cached tail can be replaced only after its final reader",
          "[dma_slots][dma_memory][dma_fault]") {
  DeviceDmaSession session;
  auto pool = measured_pool(session, std::make_shared<SliceCounters>());
  using Admission = DeviceDmaPool::Admission;
  const auto full = image(2560, 1440);
  SECTION(
      "camera history, a distinct delayed read and coupled conversion reserve physical progress") {
    std::array<Lease, 4> held;
    for (auto& read : held)
      read = write(*pool, full, 0x29);
    CHECK_THROWS(pool->ReserveCapture(7, 1, 2));
    held.back() = {};
    auto capture = pool->ReserveCapture(7, 1, 2);
    CHECK(pool->background_slots() == 3U);
    auto live = full;
    live.producer = DmaProducer::Capture;
    live.cache = false;
    live.producer_epoch = pool->BeginProducer();
    auto output = live;
    output.producer = DmaProducer::Cuda;
    output.producer_epoch = 0;
    std::array<Lease, 3> history;
    Lease held_product;
    for (unsigned frame = 0; frame < 32; ++frame) {
      Lease original, destination;
      REQUIRE(pool->ReserveCaptureFrame(live, original, &destination));
      CHECK(pool->available_callbacks() == DeviceDmaPool::kDeferredCapacity - 2);
      destination.BindDestination(output);
      const auto src = deferred(original);
      const auto dst = deferred(destination);
      REQUIRE(cuMemsetD8(src.address, 0x42, full.padded_bytes) == CUDA_SUCCESS);
      REQUIRE(cuMemsetD8(dst.address, static_cast<unsigned char>(frame), full.padded_bytes) ==
              CUDA_SUCCESS);
      REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
      const auto wire_ticket = original.grant().ticket;
      original.Complete(visible);
      auto& recent = history[frame % history.size()];
      recent = destination.PublishAndRead(visible);
      if (!frame) {
        held_product = pool->Acquire(recent.grant().ticket);
        REQUIRE(held_product);
        REQUIRE(pool->AcquireDisplay(held_product.grant().ticket));
      } else
        CHECK_FALSE(pool->Acquire(recent.grant().ticket));
      CHECK_FALSE(pool->Reserve(full));
      if (frame == 31) {
        const auto old = held_product.Submit();
        read_byte(old.address, 0);
        held_product.Complete(visible);
        auto latest = pool->Latest();
        REQUIRE(latest);
        CHECK(latest.grant().ticket == wire_ticket);
      }
    }
    CHECK(pool->available_callbacks() == DeviceDmaPool::kDeferredCapacity);
    Lease wire, converted;
    REQUIRE(pool->ReserveCaptureFrame(live, wire, &converted));
    CHECK(wire.grant().ticket.slot != converted.grant().ticket.slot);
    CHECK_FALSE(pool->Reserve(full));
    auto target = live;
    target.producer = DmaProducer::Cuda;
    target.producer_epoch = 0;
    converted.BindDestination(target);
    CHECK_THROWS(converted.BindDestination(target));
    wire = {};
    converted = {};
    REQUIRE(pool->ReserveCaptureFrame(live, wire, &converted));
    REQUIRE(pool->WithdrawProducer(live.producer_epoch));
  }
  SECTION("desktop history rotates beside old model, held and physical display readers") {
    auto capture = pool->ReserveCapture(7, 3, 1);
    auto desktop = full;
    desktop.cache = false;
    desktop.producer = DmaProducer::Desktop;
    desktop.producer_epoch = pool->BeginProducer();
    std::array<Lease, 3> obligations, history, background;
    for (auto& reader : background)
      reader = write(*pool, full, 0x29);
    for (unsigned frame = 0; frame < 24; ++frame) {
      auto& recent = history[frame % history.size()];
      recent = write(*pool, desktop, static_cast<unsigned char>(frame), true);
      if (frame < obligations.size()) {
        obligations[frame] = pool->AcquireDisplay(recent.grant().ticket);
        REQUIRE(obligations[frame]);
      } else
        CHECK_FALSE(pool->Acquire(recent.grant().ticket));
    }
    for (unsigned i = 0; i < obligations.size(); ++i) {
      read_byte(obligations[i].Submit().address, static_cast<unsigned char>(i));
      obligations[i].Complete(visible);
    }
    REQUIRE(pool->WithdrawProducer(desktop.producer_epoch));
  }
  SECTION("withdrawn source and an ordinary reader survive default foreground replacement") {
    const auto exercise = [&](bool desktop, bool conversion) {
      const unsigned independent = desktop ? 5 : conversion ? 3 : 4;
      const unsigned callbacks = conversion ? 2 : 1;
      auto source = full;
      source.cache = false;
      source.producer = desktop ? DmaProducer::Desktop : DmaProducer::Capture;
      auto converted = source;
      converted.producer = DmaProducer::Cuda;
      auto frame = [&](unsigned char value) {
        if (desktop)
          return write(*pool, source, value, true);
        Lease wire, destination;
        REQUIRE(pool->ReserveCaptureFrame(source, wire, conversion ? &destination : nullptr));
        CHECK(pool->available_callbacks() == DeviceDmaPool::kDeferredCapacity - callbacks);
        if (!conversion) {
          CHECK_FALSE(destination);
          const auto ticket = wire.grant().ticket;
          REQUIRE(cuMemsetD8(deferred(wire).address, value, full.padded_bytes) == CUDA_SUCCESS);
          REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
          auto read = wire.PublishAndRead(visible);
          CHECK(read.grant().ticket == ticket);
          return read;
        }
        destination.BindDestination(converted);
        REQUIRE(cuMemsetD8(deferred(wire).address, 0x41, full.padded_bytes) == CUDA_SUCCESS);
        REQUIRE(cuMemsetD8(deferred(destination).address, value, full.padded_bytes) ==
                CUDA_SUCCESS);
        REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
        wire.Complete(visible);
        return destination.PublishAndRead(visible);
      };
      auto ordinary = write(*pool, full, 0x72);
      const auto file = ordinary.grant().ticket;
      Lease old, alias, origin;
      {
        auto capture = pool->ReserveCapture(9, independent, callbacks);
        source.producer_epoch = pool->BeginProducer();
        origin = frame(0x32);
        old = pool->Acquire(origin.grant().ticket);
        REQUIRE(old);
        alias = pool->AcquireDisplay(old.grant().ticket);
        REQUIRE(alias);
        REQUIRE(pool->WithdrawProducer(source.producer_epoch));
      }
      const auto ticket = old.grant().ticket;
      auto after_withdrawal = pool->Acquire(ticket);
      REQUIRE(after_withdrawal.independently_charged());
      alias = {};
      alias = std::move(after_withdrawal);
      CHECK_FALSE(pool->Latest());
      REQUIRE(file.slot != ticket.slot);
      const auto prior_epoch = source.producer_epoch;
      {
        auto first = write(*pool, image(432, 432), 0x17);
        auto second = write(*pool, image(432, 432), 0x18);
        REQUIRE(first.grant().ticket.slot == second.grant().ticket.slot);
        REQUIRE(first.grant().ticket.range != second.grant().ticket.range);
        const auto before = pool->progress();
        CHECK_THROWS(pool->ReserveCapture(9, independent, callbacks));
        CHECK(pool->background_slots() == kDmaSlots);
        CHECK(pool->progress() == before);
        CHECK(pool->available_callbacks() == DeviceDmaPool::kDeferredCapacity);
        first = {};
        CHECK_THROWS(pool->ReserveCapture(9, independent, callbacks));
        CHECK(pool->Acquire(ticket));
      }
      {
        auto writer = pool->Reserve(full);
        REQUIRE(writer);
        CHECK_THROWS(pool->ReserveCapture(9, independent, callbacks));
        CHECK(pool->background_slots() == kDmaSlots);
      }
      auto capture = pool->ReserveCapture(9, independent, callbacks);
      CHECK(pool->background_slots() == 1);
      CHECK_FALSE(pool->Reserve(full));
      source.producer_epoch = pool->BeginProducer();
      CHECK(source.producer_epoch != prior_epoch);
      CHECK_FALSE(pool->Latest());
      std::array<Lease, 3> history;
      std::array<Lease, 4> readers;
      for (unsigned i = 0; i < 24; ++i) {
        auto& fresh = history[i % history.size()];
        fresh = frame(static_cast<unsigned char>(i));
        REQUIRE(fresh.grant().ticket.slot != file.slot);
        REQUIRE(fresh.grant().ticket.slot != ticket.slot);
        {
          auto latest = pool->Latest();
          REQUIRE(latest);
          CHECK(latest.grant().request.producer_epoch == source.producer_epoch);
          if (!conversion)
            CHECK(latest.grant().ticket == fresh.grant().ticket);
        }
        if (i < independent - 2) {
          readers[i] = pool->Acquire(fresh.grant().ticket);
          REQUIRE(readers[i]);
        }
        CHECK(pool->available_callbacks() == DeviceDmaPool::kDeferredCapacity);
      }
      readers[independent - 2] = pool->Acquire(history[0].grant().ticket);
      REQUIRE(readers[independent - 2]);
      const auto extra = history[1].grant().ticket;
      CHECK_FALSE(pool->Acquire(extra));
      CHECK(old.grant().ticket == ticket);
      read_byte(old.Submit().address, 0x32);
      old.Complete(visible);
      CHECK_FALSE(pool->Acquire(extra));
      CHECK(ordinary.grant().ticket == file);
      read_byte(ordinary.Submit().address, 0x72);
      ordinary.Complete(visible);
      // The only charged alias now leaves via the actual stream callback.
      // The independent place also covers the old uncharged ingress origin.
      ImageStream delayed(pool->context()), signal(pool->context());
      const auto stream = reinterpret_cast<CUstream>(delayed.native_handle());
      const auto wake = reinterpret_cast<CUstream>(signal.native_handle());
      const auto scratch = zeroed_reader_scratch();
      if (desktop)
        origin = {};
      const auto access = deferred(alias);
      bool signalled = false;
      const mmltk::testsupport::ScopedTestCleanup release([&] {
        if (!signalled)
          static_cast<void>(cuStreamWriteValue32(wake, scratch, 1, 0));
        static_cast<void>(cuStreamSynchronize(stream));
        static_cast<void>(cuMemFree(scratch));
      });
      REQUIRE(cuStreamWaitValue32(stream, scratch, 1, CU_STREAM_WAIT_VALUE_EQ) == CUDA_SUCCESS);
      const auto copy = cuMemcpyDtoDAsync(scratch + 4, access.address, 1, stream);
      alias.CompleteAfter(stream, visible);
      const bool premature = bool(pool->Acquire(extra));
      const auto available = pool->available_callbacks();
      REQUIRE(cuStreamWriteValue32(wake, scratch, 1, 0) == CUDA_SUCCESS);
      signalled = true;
      delayed.Synchronize();
      REQUIRE(copy == CUDA_SUCCESS);
      CHECK_FALSE(premature);
      CHECK(available == DeviceDmaPool::kDeferredCapacity - 1);
      CHECK(pool->available_callbacks() == DeviceDmaPool::kDeferredCapacity);
      read_byte(scratch + 4, 0x32);
      if (!desktop)
        CHECK_FALSE(pool->Acquire(extra));
      origin = {};
      REQUIRE(pool->Acquire(extra));
      REQUIRE(pool->WithdrawProducer(source.producer_epoch));
      CHECK_FALSE(pool->Latest());
    };
    SECTION("original camera plus conversion") {
      exercise(false, true);
    }
    SECTION("packed camera views retain the original without conversion capacity") {
      exercise(false, false);
    }
    SECTION("desktop destination") {
      exercise(true, false);
    }
  }
  SECTION("restart validates the actual edited generation and excludes a closed writer") {
    auto ordinary = write(*pool, full, 0x75);
    Lease retained;
    {
      auto capture = pool->ReserveCapture(9, 3, 2);
      auto source = full;
      source.producer = DmaProducer::Capture;
      source.cache = false;
      source.producer_epoch = pool->BeginProducer();
      auto origin = write(*pool, source, 0x23);
      retained = pool->Acquire(origin.grant().ticket);
      REQUIRE(retained);
      REQUIRE(pool->WithdrawProducer(source.producer_epoch));
    }
    const auto before = retained.grant().ticket;
    REQUIRE(retained.TryEdit());
    CHECK_THROWS(pool->ReserveCapture(9, 3, 2));
    CHECK(pool->background_slots() == kDmaSlots);
    retained.RestoreEdit(visible);
    CHECK(retained.grant().ticket == before);
    {
      auto capture = pool->ReserveCapture(9, 3, 2);
      auto editor = pool->BeginEdit(before);
      REQUIRE(editor);
      CHECK_FALSE(editor.ready());
      retained = {};
      REQUIRE(editor.ready());
      REQUIRE(cuMemsetD8(editor.Submit().address, 0x58, 1) == CUDA_SUCCESS);
      REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
      retained = editor.PublishAndRead(visible);
      CHECK(retained.independently_charged());
    }
    CHECK_FALSE(pool->Acquire(before));
    REQUIRE(retained.grant().ticket.generation != before.generation);
    auto restarted = pool->ReserveCapture(9, 3, 2);
    REQUIRE_FALSE(pool->Latest());
    read_byte(retained.Submit().address, 0x58);
    retained.Complete(visible);
    read_byte(ordinary.Submit().address, 0x75);
    ordinary.Complete(visible);
  }
  SECTION("charged fragments cannot represent a full independent source after withdrawal") {
    auto ordinary = write(*pool, full, 0x76);
    Lease first, second;
    {
      auto capture = pool->ReserveCapture(9, 5, 1);
      auto source = image(432, 432);
      source.producer = DmaProducer::Desktop;
      source.cache = false;
      source.producer_epoch = pool->BeginProducer();
      auto a = write(*pool, source, 0x11);
      auto b = write(*pool, source, 0x22);
      REQUIRE(a.grant().ticket.slot == b.grant().ticket.slot);
      first = pool->Acquire(a.grant().ticket);
      second = pool->Acquire(b.grant().ticket);
      REQUIRE(first);
      REQUIRE(second);
      REQUIRE(pool->WithdrawProducer(source.producer_epoch));
    }
    CHECK_THROWS(pool->ReserveCapture(9, 5, 1));
    read_byte(first.Submit().address, 0x11);
    first.Complete(visible);
    CHECK_THROWS(pool->ReserveCapture(9, 5, 1));
    read_byte(second.Submit().address, 0x22);
    second.Complete(visible);
    auto capture = pool->ReserveCapture(9, 5, 1);
    REQUIRE(ordinary.ready());
  }
  SECTION("seven background reads cannot strand a three-frame history and its next conversion") {
    std::array<Lease, 7> background;
    for (auto& read : background)
      read = write(*pool, full, 0x31);
    CHECK_THROWS(pool->ReserveCapture(5, 1, 2));
    CHECK(pool->background_slots() == kDmaSlots);
    background[6] = {};
    background[5] = {};
    auto capture = pool->ReserveCapture(5, 1, 2);
    CHECK_FALSE(pool->Reserve(full));
    auto request = full;
    request.producer = DmaProducer::Capture;
    request.cache = false;
    std::array<Lease, 3> history;
    for (auto& frame : history)
      frame = write(*pool, request, 0x42, true);
    auto wire = write(*pool, request, 0x53, true);
    auto converted = write(*pool, request, 0x64, true);
    CHECK_FALSE(pool->Reserve(request));
    const auto original = wire.Submit();
    read_byte(original.address, 0x53);
    wire.Complete(visible);
    REQUIRE(pool->Reserve(request));
    for (auto& frame : history) {
      const auto view = frame.Submit();
      read_byte(view.address, 0x42);
      frame.Complete(visible);
    }
  }
  SECTION("capture starts after publication") {
    std::array<Lease, kDmaSlots - 1> held;
    for (auto& grant : held) {
      grant = pool->Reserve(full);
      REQUIRE(grant);
    }
    auto last = write(*pool, full, 1);
    REQUIRE(last.grant().ticket.slot == kDmaSlots - 1);
    const auto before = pool->progress();
    auto capture = pool->ReserveCapture(1);
    CHECK(pool->progress() != before);
    CHECK_FALSE(pool->Cached(full));
    REQUIRE(pool->Acquire(last.grant().ticket));
  }
  SECTION("two 2016-square extents and one reserved slot") {
    auto capture = pool->ReserveCapture(1);
    auto prefix = pool->Reserve(image(1024, 1024));
    REQUIRE(prefix);
    std::array<DmaRequest, kDmaSlots> requests{};
    for (unsigned i = 0; i < requests.size(); ++i) {
      auto& request = requests[i];
      request = i % 5 == 4 ? image(1476, 1024) : full;
      request.key.extent = (i % 5) * kDmaSlotBytes;
      request.key.sample = i / 5;
      REQUIRE(request.valid());
    }
    std::array<Lease, 5> cached;
    for (unsigned i = 0; i < cached.size(); ++i)
      cached[i] = write(*pool, requests[i], 7);
    REQUIRE(cached.back().grant().offset == 3145728U);
    REQUIRE(cached.back().grant().request.padded_bytes == 4534272U);
    const auto ticket = cached.back().grant().ticket;
    prefix = {};
    std::array<Lease, kDmaSlots> group;
    std::array<bool, kDmaSlots> writers{};
    const std::array lengths{5U, 5U};
    const auto before = pool->progress();
    REQUIRE(pool->AcquireGroup(requests, group, lengths, writers) == Admission::Pressure);
    CHECK(pool->progress() == before);
    REQUIRE(pool->Acquire(ticket));
    cached = {};
    REQUIRE(pool->AcquireGroup(requests, group, lengths, writers) == Admission::Write);
    for (unsigned i = 0; i < group.size(); ++i) {
      CHECK(writers[i]);
      CHECK(group[i].grant().ticket.slot < 9);
    }
    CHECK(group[4].grant().ticket.slot == group[9].grant().ticket.slot);
    CHECK_FALSE(pool->Acquire(ticket));
  }
}

TEST_CASE("group pressure waits for external capacity without publishing a partial extent",
          "[dma_slots][dma_memory][dma_fault]") {
  DeviceDmaSession session;
  const auto counters = std::make_shared<SliceCounters>();
  auto pool = measured_pool(session, counters);
  using Admission = DeviceDmaPool::Admission;
  const auto full = image(2560, 1440);
  auto tail = image(432, 432);
  tail.key.extent = kDmaSlotBytes;
  const std::array requests{full, tail};
  std::array<Lease, kDmaSlots - 1> busy;
  for (auto& lease : busy) {
    lease = pool->Reserve(full);
    REQUIRE(lease);
  }
  std::array<Lease, 2> output;
  SECTION("held full extent plus a missing donor") {
    busy.back() = {};
    auto previous = write(*pool, full, 11);
    const std::array lengths{1U, 1U};
    std::array<bool, 2> writers{};
    REQUIRE(pool->AcquireGroup(requests, output, lengths, writers) == Admission::Write);
    CHECK_FALSE(writers[0]);
    CHECK(writers[1]);
    CHECK(output.front().grant().ticket == previous.grant().ticket);
  }
  SECTION("only the first fragment is cached") {
    auto previous = write(*pool, full, 11);
    const auto ticket = previous.grant().ticket;
    const auto observed = pool->progress();
    REQUIRE(pool->AcquireGroup(requests, output) == Admission::Pressure);
    CHECK(counters->group.load() == 1);
    REQUIRE_FALSE(output.front());
    REQUIRE_FALSE(output.back());
    REQUIRE(pool->progress() == observed);
    REQUIRE(pool->Acquire(ticket));
  }
  SECTION("release between the failed trial and wait") {
    const auto observed = pool->progress();
    REQUIRE(pool->AcquireGroup(requests, output) == Admission::Pressure);
    REQUIRE(pool->progress() == observed);
    busy.back() = {};
    REQUIRE(pool->progress() != observed);
    REQUIRE(pool->WaitProgress(observed));
    REQUIRE(pool->AcquireGroup(requests, output) == Admission::Write);
    REQUIRE(output.front().grant().ticket.slot != output.back().grant().ticket.slot);
  }
  SECTION("two issuers see the same external release") {
    std::promise<void> attempted;
    std::stop_source cancel;
    const auto observed = pool->progress();
    auto other = mmltk::testsupport::launch_async([&] {
      std::array<Lease, 2> result;
      const auto admission = pool->AcquireGroup(requests, result);
      attempted.set_value();
      return admission == Admission::Pressure && pool->WaitProgress(observed, cancel.get_token());
    });
    attempted.get_future().get();
    CHECK(pool->AcquireGroup(requests, output) == Admission::Pressure);
    CHECK(pool->progress() == observed);
    busy.front() = {};
    REQUIRE(other.get());
    REQUIRE(pool->WaitProgress(observed));
    REQUIRE(pool->AcquireGroup(requests, output) == Admission::Write);
  }
  const auto pressured_generation = [&] {
    const auto observed = pool->progress();
    REQUIRE(pool->AcquireGroup(requests, output) == Admission::Pressure);
    return observed;
  };
  SECTION("stop while full") {
    std::stop_source stop;
    const auto observed = pressured_generation();
    auto waiter = mmltk::testsupport::launch_async(
        [&] { return pool->WaitProgress(observed, stop.get_token()); });
    stop.request_stop();
    REQUIRE_FALSE(waiter.get());
    REQUIRE(pool->available());
  }
  SECTION("backing loss while full") {
    const auto observed = pressured_generation();
    auto waiter = mmltk::testsupport::launch_async([&] { return pool->WaitProgress(observed); });
    pool->Quarantine(cudaErrorInvalidDevice);
    REQUIRE_FALSE(waiter.get());
    REQUIRE(pool->AcquireGroup(requests, output) == Admission::Pressure);
  }
}

TEST_CASE("callback pressure defers access on the same ticket until one record returns",
          "[dma_slots][dma_memory][dma_fault]") {
  DeviceDmaSession session;
  const auto counters = std::make_shared<SliceCounters>();
  auto pool = measured_pool(session, counters);
  const auto backing = pool->backing();
  const auto request = image(432, 432);
  // PublishAndRead settles explicitly, so its unused record must be available too.
  auto held = write(*pool, request, 31, true);
  const auto ticket = held.grant().ticket;
  ImageStream stream(pool->context());
  const auto native = reinterpret_cast<CUstream>(stream.native_handle());
  auto observation = PinnedHostBuffer::ForCurrentDevice();
  observation->ensure_bytes(1);
  std::array<Lease, DeviceDmaPool::kDeferredCapacity> readers;
  for (auto& reader : readers) {
    reader = pool->Acquire(ticket);
    REQUIRE(reader);
    REQUIRE(deferred(reader).grant.ticket == ticket);
  }
  auto retry = pool->Acquire(ticket);
  REQUIRE(retry);
  auto registration = std::make_shared<int>(0);
  std::weak_ptr<int> retained_registration = registration;
  retry.RetainRegistration(std::move(registration));
  REQUIRE_FALSE(retained_registration.expired());
  REQUIRE_FALSE(retry.TrySubmitDeferred());
  CHECK(retry.ready());
  CHECK(retry.grant().ticket == ticket);
  REQUIRE(pool->available());
  REQUIRE(pool->Cached(request).grant().ticket == ticket);
  // Explicit completion needs no callback, even at saturation.
  const auto original = held.Submit();
  read_byte(original.address, 31);
  held.Complete(visible);
  auto next = pool->Acquire(ticket);
  REQUIRE(next);
  Lease moved(std::move(readers.front()));
  REQUIRE_FALSE(readers.front());
  REQUIRE_FALSE(retry.TrySubmitDeferred());
  const auto observed = pool->progress();
  moved.NotSubmitted();
  REQUIRE(pool->progress() != observed);
  REQUIRE(pool->WaitProgress(observed));
  {
    auto second = pool->Acquire(ticket);
    auto third = pool->Acquire(ticket);
    std::array group{&second, &third};
    std::array<DmaAccess, 2> addresses{};
    std::stop_source cancel;
    auto waiter = mmltk::testsupport::launch_async(
        [&] { return pool->SubmitReaders(group, addresses, cancel.get_token()); });
    std::stop_source stopped;
    stopped.request_stop();
    std::array other{&retry};
    std::array<DmaAccess, 1> single{};
    CHECK_FALSE(pool->SubmitReaders(other, single, stopped.get_token()));
    cancel.request_stop();
    REQUIRE_FALSE(waiter.get());
    REQUIRE(second.ready());
    REQUIRE(third.ready());
  }
  const auto access = deferred(retry);
  CHECK(access.address == original.address);
  CHECK(access.dma_buf == original.dma_buf);
  CHECK(access.grant.ticket == ticket);
  CHECK_THROWS(retry.Submit());
  CHECK_THROWS(retry.TrySubmitDeferred());
  Lease active;
  active = std::move(retry);
  REQUIRE_FALSE(retry);
  moved.NotSubmitted();
  REQUIRE_FALSE(next.TrySubmitDeferred());
  REQUIRE(cuMemcpyDtoHAsync(observation->data(), access.address, 1, native) == CUDA_SUCCESS);
  active.CompleteAfter(native, visible);
  stream.Synchronize();
  CHECK_FALSE(retained_registration.expired());
  CHECK(*static_cast<unsigned char*>(observation->data()) == 31);
  CHECK(counters->published.load() == 1);
  CHECK(counters->useful.load() == request.key.useful_bytes);
  CHECK(counters->padded.load() == request.padded_bytes);
  CHECK(counters->callback.load() >= 3);
  CHECK(counters->retired.load() >= 2);
  CHECK(counters->reader_ns.load() > 0);
  std::printf(
      "source_pressure pool=%llu handle=%llu slot=%u usable=%u padded=%u callback_refused=%llu "
      "mutex_ns=%llu terminal_from_start_ns=%llu\n",
      static_cast<unsigned long long>(backing.epoch),
      static_cast<unsigned long long>(backing.inode), ticket.slot, request.key.useful_bytes,
      request.padded_bytes, static_cast<unsigned long long>(counters->callback.load()),
      static_cast<unsigned long long>(counters->mutex_ns.load()),
      static_cast<unsigned long long>(counters->reader_ns.load()));
  REQUIRE(deferred(next).grant.ticket == ticket);
  CHECK(retained_registration.expired());
  auto last = pool->Acquire(ticket);
  REQUIRE(last);
  active.NotSubmitted();
  REQUIRE_FALSE(last.TrySubmitDeferred());
  next.Complete(visible);
  REQUIRE(deferred(last).address == original.address);
  last.NotSubmitted();
  for (auto& reader : readers)
    reader.NotSubmitted();
  auto editor = pool->BeginEdit(ticket);
  REQUIRE(editor.ready());
  CHECK(pool->backing() == backing);
  CHECK(pool->available());
}

TEST_CASE("CUDA retirement requires pre-admission and separate physical completion",
          "[dma_slots][dma_memory][dma_fault]") {
  DeviceDmaSession session;
  auto* pool = session.Find(0);
  REQUIRE(pool);
  test_support::require_external_dma(*pool);
  auto writer = pool->Reserve(image(432, 432));
  REQUIRE(writer);
  // CLEANUP-IGNORE: This writer ticket and local stream are independent of the published-reader custody case.
  const auto ticket = writer.grant().ticket;
  ImageStream stream(pool->context());
  const auto native = reinterpret_cast<CUstream>(stream.native_handle());
  SECTION("an explicit submission cannot acquire callback custody afterwards") {
    static_cast<void>(writer.Submit());
    CHECK_THROWS(writer.CompleteAfter(native, visible));
  }
  SECTION("a cancellation receipt alone cannot release original work") {
    REQUIRE(writer.TrySubmitDeferred());
    CHECK_THROWS(writer.CompleteAfter(
        native, {.cancellation_requested = true, .cancellation_drained = true}));
  }
  SECTION("original completion cannot substitute for cancellation drainage") {
    REQUIRE(writer.TrySubmitDeferred());
    CHECK_THROWS(writer.CompleteAfter(native, {.original = true, .cancellation_requested = true}));
  }
  SECTION("a submitted lease cannot abandon its reservation") {
    REQUIRE(writer.TrySubmitDeferred());
    writer = {};
  }
  CHECK_FALSE(pool->available());
  CHECK_FALSE(pool->Acquire(ticket));
}

struct ExternalReaderFixture final {
  test_support::DmaPoolFixture source;
  Lease reader;

  ExternalReaderFixture() {
    test_support::require_external_dma(source.pool);
    reader = write(source.pool, image(432, 432), 21);
  }
};

TEST_CASE("External DMA mappings survive every uncertain reader retirement",
          "[dma_slots][dma_memory][dma_fault]") {
  std::weak_ptr<int> retained;
  {
    auto [source, lease] = ExternalReaderFixture{};
    auto* pool = &source.pool;
    auto mapping = std::make_shared<int>(1);
    retained = mapping;
    lease.RetainRegistration(std::move(mapping));
    SECTION("known synchronous retirement") {
      (void)lease.Submit();
      lease.Complete(visible);
      REQUIRE(retained.expired());
      return;
    }
    SECTION("abandoned synchronous") {
      (void)lease.Submit();
      lease = {};
    }
    SECTION("abandoned deferred") {
      REQUIRE(lease.TrySubmitDeferred());
      lease = {};
    }
    SECTION("missing callback reservation") {
      (void)lease.Submit();
      REQUIRE_THROWS(lease.CompleteAfter(nullptr, visible));
    }
    SECTION("incomplete original") {
      (void)lease.Submit();
      REQUIRE_THROWS(lease.Complete({}));
    }
    SECTION("interrupted published reader after first callback") {
      auto sibling = pool->Acquire(lease.grant().ticket);
      REQUIRE(sibling);
      sibling.RetainRegistration(retained.lock());
      std::array group{&sibling, &lease};
      std::array<DmaAccess, 2> addresses{};
      REQUIRE(pool->SubmitReaders(group, addresses));
      pool->context().Bind();
      ImageStream stream(pool->context());
      sibling.CompleteAfter(reinterpret_cast<CUstream>(stream.native_handle()), visible);
      REQUIRE_THROWS(lease.CompleteAfter(nullptr, visible));
    }
    SECTION("callback registration failed") {
      REQUIRE(lease.TrySubmitDeferred());
      REQUIRE_THROWS(lease.CompleteAfter(nullptr, visible));
    }
    REQUIRE_FALSE(pool->available());
    REQUIRE_FALSE(retained.expired());
  }
  REQUIRE_FALSE(retained.expired());
}

TEST_CASE("a delayed CUDA reader blocks only its editor until its own final operation",
          "[dma_slots][dma_memory][dma_fault]") {
  auto [source, first] = ExternalReaderFixture{};
  auto* pool = &source.pool;
  auto second = write(*pool, image(432, 432), 22);
  auto blocked = pool->BeginEdit(first.grant().ticket);
  auto ready = pool->BeginEdit(second.grant().ticket);
  ImageStream slow(pool->context()), fast(pool->context());
  auto delayed = reinterpret_cast<CUstream>(slow.native_handle());
  auto independent = reinterpret_cast<CUstream>(fast.native_handle());
  const auto scratch = zeroed_reader_scratch();
  const auto delayed_access = deferred(first);
  const auto independent_access = deferred(second);
  REQUIRE(cuStreamWaitValue32(delayed, scratch, 1, CU_STREAM_WAIT_VALUE_EQ) == CUDA_SUCCESS);
  REQUIRE(cuMemcpyDtoDAsync(scratch + 4, delayed_access.address, 1, delayed) == CUDA_SUCCESS);
  first.CompleteAfter(
      delayed, {.original = true, .cancellation_requested = true, .cancellation_drained = true});
  REQUIRE(cuMemcpyDtoDAsync(scratch + 5, independent_access.address, 1, independent) ==
          CUDA_SUCCESS);
  second.CompleteAfter(independent, visible);
  REQUIRE(ready.WaitReady());
  CHECK_FALSE(blocked.ready());
  std::stop_source cancelled;
  cancelled.request_stop();
  CHECK_FALSE(blocked.WaitReady(cancelled.get_token()));
  REQUIRE(cuStreamWriteValue32(independent, scratch, 1, 0) == CUDA_SUCCESS);
  REQUIRE(blocked.WaitReady());
  read_byte(scratch + 4, 21);
  read_byte(scratch + 5, 22);
  REQUIRE(cuMemFree(scratch) == CUDA_SUCCESS);
  if (mmltk::testsupport::checked_cuda_device_count() > 1) {
    DeviceContext different(1, cuda_image_copy_backend());
    CHECK_THROWS(pool->ImportContext(different));
  } else {
    WARN(
        "Cross-device import rejection requires a second visible GPU; same-device context and "
        "retirement checks continue");
  }
  REQUIRE(pool->available());
  DeviceContext foreign(0, cuda_image_copy_backend());
  ImageStream wrong(foreign);
  auto alias = pool->ImportContext(foreign);
  REQUIRE(alias);
  REQUIRE(ready.TrySubmitDeferred());
  CHECK_THROWS(ready.CompleteAfter(reinterpret_cast<CUstream>(wrong.native_handle()), visible));
  const auto reason = pool->capability().reason;
  CHECK(reason.ends_with(std::to_string(static_cast<int>(CUDA_ERROR_INVALID_CONTEXT))));
  alias->Quarantine(cudaErrorUnknown);
  CHECK(pool->capability().reason == reason);
  CHECK_FALSE(alias->available());
}

DeviceDmaRetirement run_borrower(DeviceDmaSession& parent, std::string_view mode) {
  std::vector<std::string> args{"/proc/self/exe", "[dma_borrower]"};
  auto control = parent.PrepareChild(args);
  std::string invitation =
      "MMLTK_TEST_DMA_PARENT=" + args[1].substr(DeviceDmaSession::kInheritance.size());
  std::string unsettled = "MMLTK_TEST_DMA_UNSETTLED=" + std::string(mode);
  std::vector<char*> environment;
  for (auto p = environ; *p; ++p)
    if (!std::string_view(*p).starts_with("MMLTK_TEST_DMA_"))
      environment.push_back(*p);
  environment.push_back(invitation.data());
  if (!mode.empty())
    environment.push_back(unsettled.data());
  environment.push_back(nullptr);
  char* command[] = {args[0].data(), args[2].data(), nullptr};
  posix_spawn_file_actions_t actions;
  REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
  REQUIRE(::posix_spawn_file_actions_adddup2(&actions, control.descriptor(),
                                             control.descriptor()) == 0);
  pid_t child{};
  const int status =
      ::posix_spawn(&child, command[0], &actions, nullptr, command, environment.data());
  ::posix_spawn_file_actions_destroy(&actions);
  REQUIRE(status == 0);
  if (mode == "stop")
    control.RequestStop();
  control.Attach(child);
  int result{};
  pid_t reaped;
  do {
    reaped = ::waitpid(child, &result, 0);
  } while (reaped == -1 && errno == EINTR);
  REQUIRE(reaped == child);
  REQUIRE(WIFEXITED(result));
  CHECK(WEXITSTATUS(result) == (mode == "exit" ? 29 : 0));
  return control.Retired();
}

TEST_CASE("an authenticated fresh worker imports the same generation and loss closes admission",
          "[dma_slots][dma_memory][dma_borrower]") {
  if (const auto* inherited = std::getenv("MMLTK_TEST_DMA_PARENT")) {
    DeviceDmaSession borrowed(inherited);
    auto* pool = borrowed.Find(0);
    REQUIRE(pool);
    auto latest = pool->Latest();
    REQUIRE(latest);
    pool->context().Bind();
    read_byte(latest.Submit().address, 53);
    if (const auto* mode = std::getenv("MMLTK_TEST_DMA_UNSETTLED")) {
      const std::string_view action(mode);
      if (action == "exit")
        std::_Exit(29);
      if (action == "stop") {
        std::promise<void> delivered;
        std::stop_callback notify(borrowed.parent_stop(), [&] { delivered.set_value(); });
        REQUIRE(delivered.get_future().wait_for(std::chrono::seconds(10)) ==
                std::future_status::ready);
        CHECK_FALSE(borrowed.parent_loss().stop_requested());
        latest.Complete(visible);
        CHECK(pool->available());
        return;
      }
      latest.Complete(visible);
      if (action == "failure") {
        pool->Quarantine(cudaErrorInvalidDevice);
      } else {
        const auto retirement = run_borrower(borrowed, "exit");
        CHECK_FALSE(retirement.released);
        CHECK(retirement.failed_operation == "shutdown receipt");
        CHECK(retirement.shared_error == 0);
      }
      REQUIRE_FALSE(pool->available());
      return;
    }
    latest.Complete(visible);
    return;
  }
  test_support::DmaPoolFixture source;
  auto& parent = source.session;
  auto* pool = &source.pool;
  auto frame = capture_image();
  if (pool->backing().kind == SourceBacking::CudaAllocation) {
    REQUIRE_THROWS(pool->registration_fd());
    REQUIRE_THROWS(pool->Reserve(frame));
    frame.producer = DmaProducer::Cuda;
  }
  frame.producer_epoch = pool->BeginProducer();
  auto held = write(*pool, frame, 53);
  DeviceDmaRetirement retirement;
  SECTION("early Stop and reuse before nested loss") {
    for (std::string_view mode : {"stop", ""}) {
      const auto result = run_borrower(parent, mode);
      REQUIRE(result.released);
      CHECK(result.DescribeFailure().empty());
      CHECK(pool->available());
      CHECK(pool->Acquire(held.grant().ticket));
    }
    retirement = run_borrower(parent, "nested");
    CHECK(retirement.shared_error == cudaErrorUnknown);
  }
  SECTION("a device failure prevents the final receipt") {
    retirement = run_borrower(parent, "failure");
    CHECK(retirement.shared_error == cudaErrorInvalidDevice);
    CHECK(retirement.DescribeFailure().contains("shared device error " +
                                                std::to_string(cudaErrorInvalidDevice)));
    CHECK(pool->capability().reason.ends_with(std::to_string(cudaErrorInvalidDevice)));
  }
  CHECK_FALSE(retirement.released);
  CHECK(retirement.failed_operation == "final settlement receipt");
  CHECK_FALSE(pool->available());
  CHECK_FALSE(pool->Acquire(held.grant().ticket));
  std::vector<std::string> retry{"/proc/self/exe"};
  REQUIRE_THROWS_WITH(parent.PrepareChild(retry),
                      "application disk queue owner unavailable: " + pool->capability().reason);
}
}  // namespace
}  // namespace mmltk::frameworks::gpu
