#include "backend/media/live/live_sample_budget.h"
#include "test_support/link_wrap.h"
#include <cuda_runtime_api.h>
#include "common/io/checked_png.h"
#include "backend/media/live/live_decision.h"
#include <stdexcept>
#include "frameworks/gpu/tests/dma_test_fixture.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/async/async_test_assertions.hpp"
#include <algorithm>
#include <iostream>
#include "backend/imaging/raster/image_operations.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "support/visual_runtime_fixture.h"
#include "support/presentation_writer_fixture.h"
#include "support/visual_system_fixture.h"
#include "controller/subsystems/annotation/tests/support/annotation_system_fixture.h"
#include "controller/subsystems/explore/tests/support/explore_system_fixture.h"
#include "controller/subsystems/upscale/tests/support/upscale_system_fixture.h"
#include "controller/subsystems/live/tests/support/live_system_fixture.h"
#include "controller/subsystems/annotation/annotation_system.h"
#include "controller/subsystems/explore/explore_system.h"
#include "controller/subsystems/upscale/upscale_system.h"
#include "controller/subsystems/live/live_system.h"
#include "test_support/filesystem_test_utils.hpp"
#include "frameworks/gpu/tests/fake_image_backend.h"
#include "controller/subsystems/annotation/tests/support/annotation_test_utils.hpp"
#include "controller/presentation/presentation_system.h"
#include "controller/presentation/runtime/workspace_input.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/image/image_pixel_history.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "test_support/gpu/cuda_test_gate.h"
#include <utility>
#include "controller/contracts/diagnostic_context.h"
#include <array>
#include <catch2/generators/catch_generators.hpp>
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_file_layout.h"
#include "backend/data/compiled/compiled_image_geometry.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/media/live/samples/live_sample_collector.h"
#include "backend/media/live/decision/live_class_routing.h"
#include "backend/media/live/live_sample_provenance.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/media/live/tests/support/live_analysis_fixture.h"
#include "common/io/file_digest.h"
#include "common/io/scoped_fd.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "test_support/image_test_utils.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cuda.h>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <ranges>
#include <cstdlib>
#include <span>
#include <string>
#include <sys/stat.h>
#include <variant>
#include <vector>

namespace {
namespace support = mmltk::testsupport;
namespace gpu = mmltk::frameworks::gpu;
namespace gpu_test = mmltk::frameworks::gpu::test_support;
thread_local bool fail_snapshot{};

struct EditTimer {
  cudaEvent_t begin{}, end{};

  [[nodiscard]] float milliseconds() const {
    float result{};
    MMLTK_REQUIRE_CUDA(cudaEventElapsedTime(&result, begin, end));
    return result;
  }
};

thread_local EditTimer* copy_timer{};
thread_local std::array<std::size_t, 4> edit_bytes{};
}  // namespace

MMLTK_DECLARE_TEST_WRAP(cudaMemcpy2DAsync_ptsz, decltype(cudaMemcpy2DAsync));

extern "C" cudaError_t __wrap_cudaMemcpy2DAsync_ptsz(void* to, std::size_t pitch, const void* from,
                                                     std::size_t source_pitch, std::size_t width,
                                                     std::size_t height, cudaMemcpyKind direction,
                                                     cudaStream_t stream) {
  if (direction == cudaMemcpyDeviceToDevice && std::exchange(fail_snapshot, false))
    return cudaErrorInvalidValue;
  auto* timer =
      direction == cudaMemcpyDeviceToDevice ? std::exchange(copy_timer, nullptr) : nullptr;
  if (timer) {
    const auto start = cudaEventRecord(timer->begin, stream);
    if (start != cudaSuccess)
      return start;
  }
  const auto status = __real_cudaMemcpy2DAsync_ptsz(to, pitch, from, source_pitch, width, height,
                                                    direction, stream);
  return timer && status == cudaSuccess ? cudaEventRecord(timer->end, stream) : status;
}

// CLEANUP-IGNORE: Namespace and using declarations provide test-local names; the fixture algorithms already have shared owners.
namespace mmltk::controller {
namespace {
using namespace visual_test_support;
using mmltk::frameworks::gpu::test_support::FakeImageBackend;
using mmltk::frameworks::gpu::test_support::RuntimeFactory;
using mmltk::testsupport::TestNotification;
using namespace std::chrono_literals;

gpu::DmaImageRead filled_image(gpu::DeviceDmaPool& pool, const gpu::DmaRequest& request,
                               unsigned char value, std::size_t bytes) {
  auto writer = pool.Reserve(request);
  REQUIRE(writer);
  const auto access = writer.Submit();
  REQUIRE(cuMemsetD8(access.address, value, bytes) == CUDA_SUCCESS);
  REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
  return {&pool, writer.PublishAndRead({.original = true, .visible = true, .valid_payload = true}),
          access.address};
}

template <std::size_t N>
void check_uniform_bytes(CUdeviceptr address, unsigned char value) {
  std::array<unsigned char, N> bytes{};
  REQUIRE(cuMemcpyDtoH(bytes.data(), address, bytes.size()) == CUDA_SUCCESS);
  CHECK(std::ranges::all_of(bytes, [=](auto byte) { return byte == value; }));
}

TEST_CASE("Pixel history snapshots and restores exact overlapping capture generations",
          "[dma_edits][dma_fault][cuda]") {
  if (!has_cuda_device())
    SKIP("CUDA unavailable");
  gpu_test::DmaPoolFixture source;
  auto* pool = &source.pool;
  const auto& context = pool->context();
  const auto epoch = pool->BeginProducer();
  support::ScopedTestCleanup stop([&] { static_cast<void>(pool->WithdrawProducer(epoch)); });
  const gpu::DmaRequest request{.key = {.generation = 1, .useful_bytes = 512},
                                .view = {{gpu::SourceLayout::Packed, gpu::SourceChannels::Bgr,
                                          gpu::SourceElement::U8, 16, 8, 64},
                                         0,
                                         512},
                                .padded_bytes = 4096,
                                .producer = gpu::DmaProducer::Cuda,
                                .producer_epoch = epoch};
  auto image = filled_image(*pool, request, 19, 4096);
  auto original = image.lease.grant().ticket;
  const gpu::ImageRegion left{1, 1, 5, 4}, right{3, 2, 6, 3};
  using History = gpu::ImagePixelHistory;
  History insufficient(context, 192);
  // Logical patch capacity is independent of physical VMM granularity.
  CUmemAllocationProp properties{};
  properties.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  properties.location = {CU_MEM_LOCATION_TYPE_DEVICE, context.device()};
  std::size_t granularity{};
  REQUIRE(cuMemGetAllocationGranularity(&granularity, &properties,
                                        CU_MEM_ALLOC_GRANULARITY_MINIMUM) == CUDA_SUCCESS);
  REQUIRE(granularity > 96);
  const auto budget = 4096 + ((512U * 1024U + granularity - 1) / granularity) * granularity;
  REQUIRE(budget <= gpu::kDmaSlotBytes);
  History history(context, budget, 96);
  auto held = pool->Acquire(original);
  REQUIRE(held);
  CHECK_FALSE(history.Begin(image, left));
  held = {};
  CHECK_FALSE(insufficient.Begin(image, left));
  CHECK_FALSE(insufficient.Begin(image, {0, 0, 16, 8}));
  CHECK(history.status() == History::Snapshot::Unavailable);
  auto value = [&](unsigned x, unsigned y) {
    std::uint8_t pixel{};
    REQUIRE(cuMemcpyDtoH(&pixel, image.address + y * 64 + x * 3, 1) == CUDA_SUCCESS);
    return pixel;
  };
  const auto paint = [](int color) {
    return [color](gpu::ImagePlaneView target, std::uintptr_t stream) {
      gpu::ensure_cuda_ok(
          cudaMemset2DAsync(reinterpret_cast<void*>(target.data), target.descriptor.pitch_bytes,
                            color, target.descriptor.row_bytes(), target.descriptor.height,
                            reinterpret_cast<cudaStream_t>(stream)),
          "paint source");
    };
  };
  {
    History tight(context, 4096 + 96);
    REQUIRE(tight.Begin(image, left));
    REQUIRE(tight.Finish(image, paint(45)));
    CHECK_FALSE(tight.Begin(image, right));
    CHECK(tight.resident_bytes() == 4096);
    CHECK(value(1, 1) == 45);
    REQUIRE(tight.Undo(image));
    REQUIRE(tight.Reset());
  }
  original = image.lease.grant().ticket;
  fail_snapshot = true;
  REQUIRE_THROWS(history.Begin(image, left));
  CHECK_FALSE(fail_snapshot);
  CHECK(history.status() == History::Snapshot::Failed);
  CHECK(history.rolled_back());
  CHECK(image.lease.grant().ticket == original);
  CHECK(value(1, 1) == 19);
  gpu::ImageStream producer(context);
  auto event = context.CreateEvent();
  support::ScopedTestCleanup destroy([&] { context.DestroyEvent(event); });
  support::CudaTestGate delay;
  support::ScopedTestCleanup release([&] { delay.release(); });
  delay.hold(reinterpret_cast<cudaStream_t>(producer.native_handle()));
  producer.Record(event);
  REQUIRE(history.Begin(image, left, event));
  CHECK(history.status() == History::Snapshot::Pending);
  CHECK_FALSE(pool->Acquire(original));
  REQUIRE(history.Undo(image));
  delay.release();
  CHECK_FALSE(history.Finish(image, paint(250)));
  CHECK(value(1, 1) == 19);
  REQUIRE(history.Begin(image, left));
  REQUIRE_THROWS(history.Finish(image, [&](auto target, auto stream) {
    paint(250)(target, stream);
    throw std::runtime_error("partial raster submission");
  }));
  CHECK(value(1, 1) == 19);
  CHECK(image.lease.grant().ticket == original);
  REQUIRE(history.Begin(image, left));
  REQUIRE(history.Finish(image, paint(51)));
  REQUIRE(history.status() == History::Snapshot::Ready);
  {
    auto clean = pool->Latest();
    REQUIRE(clean);
    CHECK(clean.grant().provenance == original);
    CHECK(clean.grant().ticket != original);
    CHECK_FALSE(pool->Acquire(image.lease.grant().ticket));
    auto read = clean.Submit();
    check_uniform_bytes<384>(read.address, 19);
    clean.Complete({.original = true, .visible = true, .valid_payload = true});
  }
  CHECK_FALSE(pool->Acquire(original));
  CHECK(value(1, 1) == 51);
  CHECK(value(7, 2) == 19);
  auto patch = history.Original();
  REQUIRE(patch);
  CHECK(patch->original.ticket == original);
  CHECK(patch->saved.data != image.address);
  REQUIRE(history.Begin(image, right));
  REQUIRE(history.Finish(image, [&](auto target, auto stream) {
    // The previous overlay has been removed even in the overlap.
    auto area = target;
    area.data += target.descriptor.pitch_bytes + 6;
    area.descriptor.width = right.width;
    area.descriptor.height = right.height;
    paint(79)(area, stream);
  }));
  CHECK(history.reserved_bytes() == 4096);
  CHECK(history.patch_bytes() >= 96);
  CHECK(history.resident_bytes() <= budget);
  CHECK(value(1, 1) == 19);
  CHECK(value(4, 2) == 79);
  CHECK(value(7, 2) == 79);
  CHECK_FALSE(history.Begin(image, left));
  held = pool->AcquireDisplay(image.lease.grant().ticket);
  REQUIRE(held);
  CHECK_FALSE(history.Undo(image));
  held = {};
  REQUIRE(history.Undo(image));
  CHECK(value(4, 2) == 51);
  CHECK(value(7, 2) == 19);
  REQUIRE(history.Undo(image));
  auto restored = pool->Latest();
  REQUIRE(restored);
  CHECK(restored.grant().ticket == image.lease.grant().ticket);
  CHECK(restored.grant().ticket != original);
  check_uniform_bytes<4096>(image.address, 19);
  CHECK_FALSE(history.Reset());
  CHECK(history.reserved_bytes() == 4096);
  patch.reset();
  REQUIRE(history.Reset());
  CHECK(history.reserved_bytes() == 0);
  CHECK(history.resident_bytes() == history.patch_bytes());
  auto larger = request;
  larger.key.useful_bytes = 512U * 1024U;
  larger.padded_bytes = larger.key.useful_bytes;
  larger.view = {
    {gpu::SourceLayout::Packed, gpu::SourceChannels::Bgr, gpu::SourceElement::U8, 512, 340, 1536},
    0,
    512U * 1024U};
  auto large = filled_image(*pool, larger, 31, larger.padded_bytes);
  REQUIRE(history.Begin(large, left));
  REQUIRE(history.Finish(large, paint(73)));
  CHECK(history.reserved_bytes() == 512U * 1024U);
  CHECK(history.patch_bytes() == 0);
  CHECK(history.resident_bytes() <= budget);
  REQUIRE(history.Undo(large));
  REQUIRE(history.Reset());
  restored = {};
  for (unsigned pass = 0; pass < 3; ++pass) {
    REQUIRE(history.Begin(image, left));
    REQUIRE(history.Finish(image, paint(61)));
    REQUIRE(history.Begin(image, right));
    REQUIRE(history.Finish(image, paint(74)));
    CHECK(history.resident_bytes() <= budget);
    const auto storage = history.patch_bytes();
    REQUIRE(history.Undo(image));
    REQUIRE(history.Undo(image));
    REQUIRE(history.Reset());
    CHECK(history.resident_bytes() == storage);
    CHECK(value(4, 2) == 19);
  }
}

TEST_CASE("Independent raster and history parity across repeated source edits",
          "[dma_edits][dma_memory][cuda]") {
  namespace raster = backend::imaging::raster;
  using Transfer = gpu::ImagePixelTransfer;
  using Clock = std::chrono::steady_clock;
  using Event = gpu::SliceObservation::Event;
  if (!has_cuda_device())
    SKIP("CUDA unavailable");

  struct Charges {
    std::uint64_t imports{}, pins{}, wait_ns{}, hold_ns{}, observer_ns{}, pressure{};
  };

  const auto metrics = std::make_shared<Charges>();
  gpu::DeviceDmaSession session;
  auto* owner = session.Find(0);
  REQUIRE(owner);
  owner->context().Bind();
  auto pool = owner->ImportContext(owner->context(),
                                   {metrics, [](void* data, Event event, const gpu::DmaGrant*,
                                                std::chrono::nanoseconds delay) noexcept {
                                      auto& charges = *static_cast<Charges*>(data);
                                      if (event == Event::ContextImported)
                                        ++charges.imports;
                                      if (event == Event::GdrPinned)
                                        ++charges.pins;
                                      if (event == Event::AdmissionWait)
                                        charges.wait_ns += delay.count();
                                      if (event == Event::AdmissionHold)
                                        charges.hold_ns += delay.count();
                                      if (event == Event::ObserverDelay)
                                        charges.observer_ns += delay.count();
                                      if (event == Event::CallbackPressure)
                                        ++charges.pressure;
                                    }});
  const auto epoch = pool->BeginProducer();
  support::ScopedTestCleanup withdraw([&] { static_cast<void>(pool->WithdrawProducer(epoch)); });
  constexpr unsigned width = 432, height = 432, pixels = width * height, bytes = 3 * pixels,
                     output_bytes = 4 * pixels;
  constexpr gpu::ImageRegion full{0, 0, width, height};
  const gpu::DmaRequest request{.key = {.generation = 1, .useful_bytes = bytes},
                                .view = {{gpu::SourceLayout::Packed, gpu::SourceChannels::Bgr,
                                          gpu::SourceElement::U8, width, height, 3 * width},
                                         0,
                                         bytes},
                                .padded_bytes = gpu::kDmaSlotBytes,
                                .producer = gpu::DmaProducer::Cuda,
                                .producer_epoch = epoch};
  auto image = filled_image(*pool, request, 19, bytes);
  using Surface = std::array<std::uint8_t, output_bytes>;
  auto overlay = support::allocate_cuda_test_object<Surface>();
  auto output = support::allocate_cuda_test_object<Surface>();
  std::vector<std::uint8_t> rgba(output_bytes), bgr(bytes);
  for (unsigned i = 0; i < output_bytes; ++i)
    rgba[i] = static_cast<std::uint8_t>(i * 37 + i / 4);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(overlay.get(), rgba.data(), output_bytes, cudaMemcpyHostToDevice));
  auto* source = reinterpret_cast<std::uint8_t*>(image.address);
  raster::BgrComposition work{source,
                              width * 3,
                              reinterpret_cast<const std::uint8_t*>(overlay.get()),
                              width * 4,
                              reinterpret_cast<std::uint8_t*>(output.get()),
                              width * 4,
                              width,
                              height};
  support::ScopedTestStream stream;
  std::array<EditTimer, 4> timers{};
  support::ScopedTestCleanup cleanup([&] {
    copy_timer = nullptr;
    for (auto timer : timers) {
      if (timer.begin)
        static_cast<void>(cudaEventDestroy(timer.begin));
      if (timer.end)
        static_cast<void>(cudaEventDestroy(timer.end));
    }
  });
  for (auto& timer : timers) {
    MMLTK_REQUIRE_CUDA(cudaEventCreate(&timer.begin));
    MMLTK_REQUIRE_CUDA(cudaEventCreate(&timer.end));
  }
  const auto timer = [&](Transfer kind) -> EditTimer& {
    return timers[static_cast<unsigned>(kind)];
  };
  const auto count = [](Transfer kind, std::size_t row, std::uint32_t rows, std::uintptr_t,
                        bool begin) noexcept {
    if (!begin)
      edit_bytes[static_cast<unsigned>(kind)] += row * rows;
  };
  const auto compose = [&](Transfer kind, auto target, auto pitch, cudaStream_t queue) {
    auto invocation = work;
    invocation.destination = target;
    invocation.pitch = pitch;
    MMLTK_REQUIRE_CUDA(cudaEventRecord(timer(kind).begin, queue));
    REQUIRE(raster::compose_bgr(invocation, reinterpret_cast<std::uintptr_t>(queue)) ==
            cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaEventRecord(timer(kind).end, queue));
  };
  gpu::ImagePixelHistory history(pool->context(), (bytes + 4095U) & ~4095U);
  std::uintptr_t preimage{};
  nlohmann::json trials = nlohmann::json::array();
  constexpr unsigned rounds = 21;
  for (unsigned iteration = 0; iteration < rounds; ++iteration) {
    const auto original = image.lease.grant().ticket;
    edit_bytes = {};
    const auto start = Clock::now();
    auto reader = pool->Acquire(original);
    REQUIRE(reader);
    REQUIRE_FALSE(history.Begin(image, full));
    compose(Transfer::Output, work.destination, work.pitch, stream.get());
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    // The Live owner case observes the actual fused destination submission.
    reader = {};
    const auto composed = Clock::now();
    copy_timer = &timer(Transfer::Snapshot);
    REQUIRE(history.Begin(image, full, 0, count));
    REQUIRE_FALSE(copy_timer);
    const auto finish_edit = [&](gpu::ImagePlaneView target, std::uintptr_t queue) {
      REQUIRE(target.data == image.address);
      compose(Transfer::InPlace, source, target.descriptor.pitch_bytes,
              reinterpret_cast<cudaStream_t>(queue));
    };
    REQUIRE(history.Finish(image, finish_edit));
    const auto edited = Clock::now();
    REQUIRE(history.Original());
    REQUIRE(history.Original()->original.ticket == original);
    const auto charged = history.resident_bytes();
    const auto address = history.Original()->saved.data;
    if (!iteration)
      preimage = address;
    REQUIRE(address == preimage);
    reader = pool->AcquireDisplay(image.lease.grant().ticket);
    REQUIRE(reader);
    REQUIRE_FALSE(history.Undo(image));
    if (iteration == 0 || iteration + 1 == rounds) {
      REQUIRE(cuMemcpyDtoH(bgr.data(), image.address, bytes) == CUDA_SUCCESS);
      MMLTK_REQUIRE_CUDA(
          cudaMemcpy(rgba.data(), output.get(), output_bytes, cudaMemcpyDeviceToHost));
      bool equal = true;
      for (unsigned i = 0; i < pixels; ++i) {
        if (bgr[3 * i] != rgba[4 * i + 2] || bgr[3 * i + 1] != rgba[4 * i + 1] ||
            bgr[3 * i + 2] != rgba[4 * i] || rgba[4 * i + 3] != 255) {
          equal = false;
          break;
        }
      }
      REQUIRE(equal);
    }
    reader = {};
    const auto before_restore = Clock::now();
    copy_timer = &timer(Transfer::Restore);
    REQUIRE(history.Undo(image));
    const auto restored = Clock::now();
    REQUIRE_FALSE(copy_timer);
    REQUIRE(image.lease.grant().ticket.slot == original.slot);
    REQUIRE(image.lease.grant().ticket.generation != original.generation);
    REQUIRE(history.Reset());
    const auto elapsed = [](auto end, auto begin) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
    };
    nlohmann::json row{{"iteration", iteration},
                       {"warm", iteration != 0},
                       {"source_epoch", epoch},
                       {"slot", original.slot},
                       {"generation", original.generation},
                       {"output_host_ns", elapsed(composed, start)},
                       {"snapshot_and_edit_host_ns", elapsed(edited, composed)},
                       {"restore_host_ns", elapsed(restored, before_restore)},
                       {"preimage_resident_bytes", charged}};
    const auto record = [&](const char* name, Transfer kind, std::size_t expected) {
      const auto transferred = edit_bytes[static_cast<unsigned>(kind)];
      REQUIRE(transferred == expected);
      row[name] = {{"gpu_event_ms", timer(kind).milliseconds()}, {"write_bytes", transferred}};
    };
    record("snapshot", Transfer::Snapshot, bytes);
    record("in_place", Transfer::InPlace, bytes);
    record("restore", Transfer::Restore, bytes);
    row["reference_composition_gpu_event_ms"] = timer(Transfer::Output).milliseconds();
    trials.push_back(std::move(row));
  }
  REQUIRE(cuMemcpyDtoH(bgr.data(), image.address, bytes) == CUDA_SUCCESS);
  REQUIRE(std::ranges::all_of(bgr, [](auto byte) { return byte == 19; }));
  REQUIRE(metrics->imports == 1);
  REQUIRE(metrics->pins == 0);
  if (std::getenv("MMLTK_CAPTURE_ROUTE_COST"))
    std::cout << nlohmann::json{{"benchmark", "raster_history_parity"},
                                {"width", width},
                                {"height", height},
                                {"source_useful_bytes", bytes},
                                {"source_reserved_bytes", request.padded_bytes},
                                {"semantic_bytes", output_bytes},
                                {"reference_capacity_bytes", output_bytes},
                                {"context_imports", metrics->imports},
                                {"pins", metrics->pins},
                                {"admission_hold_ns", metrics->hold_ns},
                                {"admission_observer_ns", metrics->observer_ns},
                                {"admission_wait_ns", metrics->wait_ns},
                                {"callback_pressure", metrics->pressure},
                                {"physical_presentation_ns", nullptr},
                                {"trials", std::move(trials)}}
                     .dump()
              << '\n';
}

TEST_CASE("Explore visible loading and independent producers progress through shared mouse input",
          "[explore][priority]") {
  StreamingExploreFixture scenario{1U};
  StreamingExploreFixture independent{1U};
  const ExploreViewport viewport{.extent = {16U, 8U}, .row_count = 2U, .columns = 4U};
  scenario.OpenAndWait(viewport);
  independent.OpenAndWait(viewport);
  auto& explore = scenario.system();
  auto& probe = scenario.probe();
  explore.SetInputPeer(1U);
  const auto placeholders = explore.snapshot();
  CHECK(placeholders.order.visible_indices == std::vector<std::uint32_t>{0U, 1U, 2U, 3U, 4U, 5U});
  CHECK(std::ranges::none_of(placeholders.gallery.slots, [](bool ready) { return ready; }));
  scenario.probe().AllowAllocation();
  REQUIRE(probe.Wait([&] { return probe.assignments.size() == 1U; }));
  CHECK_THROWS_AS(explore.Input({.source = PresentationSourceKind::Explore, .peer_epoch = 2U}),
                  contracts::InvalidIntentError);
  CHECK_THROWS_AS(explore.Input({.source = PresentationSourceKind::Predict, .peer_epoch = 1U}),
                  contracts::InvalidIntentError);
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{12.5F, 0.5F}});
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{15.875F, 3.875F}});
  probe.Release(0U);
  REQUIRE(probe.Wait([&] {
    return probe.assignments.size() == 1U && probe.assignments.front().compiled_index == 1U;
  }));
  REQUIRE(scenario.Wait([&]() -> bool { return explore.snapshot().gallery.slots[0U]; }));
  CHECK(explore.snapshot().order.visible_indices == placeholders.order.visible_indices);
  CHECK_FALSE(explore.snapshot().gallery.slots[3U]);
  independent.probe().AllowAllocationAndWait(1U);
  independent.probe().Release(0U);
  REQUIRE(independent.Wait(
      [&]() -> bool { return independent.system().snapshot().gallery.slots[0U]; }));
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{8.0F, 4.0F}});
  probe.Release(1U);
  REQUIRE(probe.Wait([&] {
    return probe.assignments.size() == 1U && probe.assignments.front().compiled_index == 2U;
  }));
  REQUIRE(scenario.Wait([&]() -> bool { return explore.snapshot().gallery.slots[1U]; }));
  CHECK(explore.BorrowFrame().valid());
}

TEST_CASE(
    "Explore retains content and accepts input through pending image completion and source changes",
    "[explore][priority]") {
  auto gate = std::make_shared<ExploreRenderGate>(1U);
  LoadedSettings settings;
  ExploreScenario scenario{settings, ExploreControls{.after_render = gate}};
  auto& explore = scenario.system();
  support::ScopedTestCleanup release_gate{[&] { support::release_test_promise(gate->release); }};
  scenario.OpenAndWait({.extent = {96U, 48U}, .row_count = 1U, .columns = 2U});
  explore.SetInputPeer(1U);
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{1.5F, 1.5F}});
  const auto prior = explore.snapshot();
  const auto observation = explore.ObserveSource();
  REQUIRE(observation.frame == prior.frame);
  REQUIRE(explore.ImageSnapshot(prior.frame));
  auto retained = explore.BorrowFrame();
  auto overlay = prior.overlay;
  overlay.show_boxes = !overlay.show_boxes;
  static_cast<void>(explore.UpdateOverlay(overlay));
  support::await_test_promise(gate->entered, "pending Explore overlay");
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{60.5F, 1.5F}});
  support::release_test_promise(gate->release);
  const auto overlaid = await_visual_snapshot(explore, scenario, [&](const auto& state) {
    return state.overlay == overlay && state.frame != prior.frame;
  });
  CHECK(retained.valid());
  CHECK_FALSE(explore.ImageSnapshot(prior.frame));
  CHECK_FALSE(
      explore.VisitImageMetadata(observation, [](const ExploreImageMetadata&) { return true; }));
  CHECK(overlaid.order.visible_indices == prior.order.visible_indices);
  auto filter = overlaid.filter;
  filter.minimum_instances = 1U;
  filter.order = ExploreOrder::Shuffled;
  static_cast<void>(explore.UpdateFilter({.filter = filter, .overlay = overlay}));
  await_visual_snapshot(explore, scenario,
                        [&](const auto& state) { return !state.busy && state.filter == filter; });
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{1.5F, 1.5F}});
  const auto seed = explore.snapshot().order.shuffle_seed;
  static_cast<void>(explore.Reroll());
  await_visual_snapshot(explore, scenario, [&](const auto& state) {
    return !state.busy && state.order.shuffle_seed != seed;
  });
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{1.5F, 1.5F}});
  scenario.OpenAndWait(explore.snapshot().viewport, "/replacement");
  explore.Input({.source = PresentationSourceKind::Explore,
                 .peer_epoch = 1U,
                 .point = WorkspacePoint{1.5F, 1.5F}});
  const auto replacement = explore.ObserveSource();
  REQUIRE(replacement.valid());
  static_cast<void>(explore.Stop());
  CHECK(retained.valid());
  retained = {};
  explore.Shutdown();
  CHECK_FALSE(explore.ObserveSource().valid());
  CHECK_FALSE(explore.ImageSnapshot(replacement.frame));
  CHECK_FALSE(explore.BorrowFrame().valid());
  CHECK_THROWS_AS(explore.Input({}), contracts::UnavailableError);
}

TEST_CASE("Explore viewport and Annotation pointer work preserve their intended ordering") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto observed_nproc = std::make_shared<std::atomic<std::size_t>>(0U);
  DiagnosticCapture diagnostics;
  TestNotification explore_events;
  LoadedSettings settings;
  ExploreSystem explore{settings.system(),
                        kDevice,
                        4U,
                        RuntimeFactory(0, backend, gpu::ImageProductLayout::CleanAndSemantic,
                                       ExploreControls{.observed_nproc = observed_nproc}, 3U),
                        explore_events.sink(),
                        diagnostics.sink()};
  CHECK_FALSE(explore.BorrowFrame().valid());
  CHECK_THROWS_AS(explore.UpdateViewport({.viewport = {.extent = {48U, 48U}}}),
                  contracts::UnavailableError);
  const auto explore_admitted =
      explore.Open({.viewport = {.extent = {64U, 64U}}, .compiled_source = "/test"});
  CHECK(explore_admitted.busy);
  CHECK(explore_admitted.revision != 0U);
  REQUIRE(explore_events.Wait([&] { return explore.snapshot().ready; }));
  CHECK_FALSE(explore.snapshot().busy);
  CHECK(explore.snapshot().revision > explore_admitted.revision);
  explore.UpdateViewport({.viewport = {.extent = {48U, 48U}}});
  explore.UpdateViewport({.viewport = {.extent = {32U, 32U}}});
  REQUIRE(explore_events.Wait([&] {
    const auto state = explore.snapshot();
    return state.viewport.extent.width == 32U && state.frame.extent.width == 32U;
  }));
  CHECK(explore.snapshot().nproc == 4U);
  // CLEANUP-IGNORE: End-to-end visual routing independently checks the selected image revision against the Explore subsystem test boundary.
  REQUIRE(explore.BorrowFrame().valid());
  CHECK(explore.BorrowFrame().plane(0U).revision() == explore.snapshot().frame.revision);
  CHECK(observed_nproc->load(std::memory_order_acquire) == 4U);
  CHECK(diagnostics.count.load(std::memory_order_acquire) != 0U);
  CHECK(diagnostics.last_system.load(std::memory_order_acquire) ==
        contracts::DiagnosticOwner::Explore);
  TestNotification annotation_events;
  std::atomic_uint64_t failures{0U};
  auto probe = std::make_shared<AnnotationRenderProbe>();
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend, probe),
                              borrow_exactly_from(explore),
                              {},
                              [&](AnnotationSystem::event_type event) {
                                if (std::holds_alternative<AnnotationFailed>(event))
                                  failures.fetch_add(1U);
                                annotation_events.notify();
                              },
                              support::annotation_render_evidence()};
  CHECK_FALSE(annotation.BorrowFrame().valid());
  const auto admitted = annotation.Open(support::test_annotation_open(explore.snapshot().frame));
  CHECK(admitted.busy);
  await_visual_snapshot(annotation, annotation_events,
                        [&](const auto& state) { return state.ready && state.frame.valid(); });
  annotation.SetInputPeer(7U);
  auto retained =
      hold_annotation_frame(annotation, annotation_events, contracts::AnnotationTool::Box);
  const auto initial = annotation.snapshot();
  const auto mouse = [&](WorkspaceMouseKind kind, float x) {
    return support::annotation_mouse(annotation, 7U, kind, {x, 3.0F + x});
  };
  auto invalid = mouse(WorkspaceMouseKind::Motion, std::numeric_limits<float>::infinity());
  CHECK_THROWS_AS(annotation.Input(invalid), contracts::InvalidIntentError);
  annotation.Input(mouse(WorkspaceMouseKind::Press, 2.0F));
  annotation.Input(mouse(WorkspaceMouseKind::Motion, 7.0F));
  annotation.Input(mouse(WorkspaceMouseKind::Release, 9.0F));
  REQUIRE(annotation_events.Wait(
      [&] { return annotation.snapshot().ui.document_revision > initial.ui.document_revision; }));
  CHECK(annotation.snapshot().ui.scene.objects.back().box ==
        contracts::AnnotationBox{{2, 5}, {9, 12}});
  // Save and undo settle without waiting for the held output, and preserve the
  // ordered box commit in the real reducer/history rather than a mock journal.
  support::ScopedTempDir saved_document{"mmltk-annotation-independent-save"};
  const auto destination = saved_document / "annotation.cbor";
  const auto saved = annotation.Save({.destination = destination.string()});
  support::await_annotation_saved(annotation, annotation_events, saved.revision);
  std::filesystem::remove(destination);
  const auto objects = annotation.snapshot().ui.scene.objects.size();
  const auto undo = support::edit_annotation(annotation, annotation_events,
                                             {.edit = {.value = AnnotationUndoEdit{}}});
  CHECK(annotation.snapshot().ui.scene.objects.size() + 1U == objects);
  CHECK(annotation.snapshot().frame == initial.frame);
  retained = {};
  REQUIRE(annotation_events.Wait(
      [&] { return annotation.snapshot().frame.revision > initial.frame.revision; }));
  CHECK(annotation.snapshot().frame.clean_revision == initial.frame.clean_revision);
  support::await_annotation_render(annotation, annotation_events);
  const auto refused = annotation.Save({.destination = "/missing-annotation-directory/file.cbor"});
  support::await_annotation_command(annotation, annotation_events, refused.revision);
  CHECK(failures.load() == 1U);
  CHECK(annotation.snapshot().ui.save_status == contracts::AnnotationSaveStatus::Failed);
  explore.Shutdown();
  CHECK(annotation.BorrowFrame().valid());
  const auto retired_mouse = mouse(WorkspaceMouseKind::Press, 2.0F);
  annotation.Shutdown();
  CHECK_THROWS_AS(annotation.Input(retired_mouse), contracts::UnavailableError);
}

TEST_CASE("Upscale and Presentation preserve complete non-square four-times high-water storage") {
  auto backend = std::make_shared<FakeImageBackend>();
  OpenedExplore opened_explore{backend, {80U, 40U}};
  auto& source = opened_explore.system();
  auto extents = std::make_shared<UpscaleExtentProbe>();
  TestNotification upscale_events;
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [extents] { return std::make_unique<ExtentUpscaleAlgorithm>(extents); }, 4U),
    borrow_exactly_from(source), upscale_events.sink()};
  const auto initial =
      start_upscale_and_wait(upscale, upscale_events, {.source = source.snapshot().frame}).frame;
  REQUIRE((initial.extent == VisualExtent{320U, 160U}));
  REQUIRE(upscale.BorrowFrame().valid());
  const auto large_output = upscale.BorrowFrame().plane(0U).plane();
  CHECK(large_output.descriptor.width == 320U);
  CHECK(large_output.descriptor.height == 160U);
  REQUIRE(extents->sources.size() == 1U);
  REQUIRE(extents->targets.size() == 1U);
  CHECK(extents->sources[0U].descriptor.width == 80U);
  CHECK(extents->sources[0U].descriptor.height == 40U);
  CHECK(extents->targets[0U].descriptor.width == 320U);
  CHECK(extents->targets[0U].descriptor.height == 160U);
  const auto input_address = extents->sources[0U].data;
  const auto output_address = extents->targets[0U].data;
  const std::array presentation_sources{read_from(upscale), read_from(source)};
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  TestNotification presentation_events;
  PresentationSystem presentation{kDevice, test_presentation_writer_factory(backend, writer_state),
                                  presentation_sources, presentation_events.sink()};
  PresentationScenario scenario{presentation, writer_state};
  const auto large =
      present_and_wait(presentation, *writer_state, presentation_events,
                       presentation_sources[0U].source, completed_frame_revision(initial.revision));
  CHECK((large.completed.extent == VisualExtent{320U, 160U}));
  CHECK((large.capability.extent == VisualExtent{320U, 160U}));
  const auto allocations_at_high_water = backend->planes_allocated.load(std::memory_order_acquire);
  const auto copies_at_high_water = backend->same_copies.load(std::memory_order_acquire);
  CHECK(backend->staged_downloads.load(std::memory_order_acquire) == 0U);
  CHECK(backend->staged_uploads.load(std::memory_order_acquire) == 0U);
  opened_explore.Reopen({32U, 16U});
  static_cast<void>(upscale.Start(test_upscale_request(
      {.source = source.snapshot().frame, .kernel = UpscaleKernel::ShiftLut})));
  const auto resized = await_visual_snapshot(upscale, upscale_events, [&](const auto& state) {
    return state.ready && state.frame.extent == VisualExtent{128U, 64U};
  });
  REQUIRE(extents->sources.size() == 2U);
  REQUIRE(extents->targets.size() == 2U);
  CHECK(extents->sources[1U].data == input_address);
  CHECK(extents->targets[1U].data != output_address);
  CHECK(backend->planes_allocated.load(std::memory_order_acquire) ==
        allocations_at_high_water + 4U);
  const auto small = present_and_wait(presentation, *writer_state, presentation_events,
                                      presentation_sources[0U].source,
                                      completed_frame_revision(resized.frame.revision));
  CHECK((small.completed.extent == VisualExtent{128U, 64U}));
  CHECK((small.capability.extent == VisualExtent{320U, 160U}));
  CHECK(backend->planes_allocated.load(std::memory_order_acquire) ==
        allocations_at_high_water + 4U);
  CHECK(backend->same_copies.load(std::memory_order_acquire) == copies_at_high_water + 3U);
  CHECK(backend->staged_downloads.load(std::memory_order_acquire) == 0U);
  CHECK(backend->staged_uploads.load(std::memory_order_acquire) == 0U);
  CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
  upscale.Shutdown();
  CHECK(upscale.stopped());
  CHECK(backend->contexts_destroyed.load(std::memory_order_acquire) >= 2U);
}

TEST_CASE("Presentation forwards every private visual product to the simulated browser arena") {
  ProductPresentationSources products;
  const auto sources = products.sources();
  TestPresentation test{products.backend(), sources};
  test.writer->SignalReadiness();
  const auto graphics = await_visual_snapshot(
      test.system, test.events, [](const auto& state) { return state.graphics.valid(); });
  CHECK_FALSE(graphics.capability.valid());
  CHECK_FALSE(graphics.completed.valid());
  REQUIRE(graphics.withdrawn.stop_possible());
  CHECK_FALSE(graphics.withdrawn.stop_requested());
  std::uint64_t previous_presentation_revision = 0U;
  for (auto source = sources.rbegin(); source != sources.rend(); ++source) {
    const auto published =
        select_ready_source(test.system, *test.writer, test.events, source->source);
    const auto published_revision =
        test.writer->presentation_revision.load(std::memory_order_acquire);
    CHECK(published_revision > previous_presentation_revision);
    CHECK(published.presentation_revision == published_revision);
    CHECK(published.graphics == graphics.graphics);
    CHECK_FALSE(graphics.withdrawn.stop_requested());
    previous_presentation_revision = published_revision;
  }
  CHECK(test.writer->submissions.load(std::memory_order_acquire) == sources.size());
  CHECK(test.writer->timeline.load(std::memory_order_acquire) == sources.size());
  CHECK_THROWS_AS(test.system.Select({PresentationSourceKind::Explore, 2U}),
                  contracts::InvalidIntentError);
  test.writer->binding_generation.store(0U, std::memory_order_release);
  test.writer->SignalReadiness();
  REQUIRE(test.events.Wait([&] { return !test.system.snapshot().graphics.valid(); }));
  CHECK(graphics.withdrawn.stop_requested());
  test.writer->binding_generation.store(2U, std::memory_order_release);
  test.writer->SignalReadiness();
  const auto rebound = await_visual_snapshot(
      test.system, test.events, [&](const auto& state) { return state.graphics.generation == 2U; });
  CHECK(rebound.graphics != graphics.graphics);
  CHECK_FALSE(rebound.withdrawn.stop_requested());
  CHECK(shutdown_presentation(test.system) == PresentationShutdownResult::Stopped);
  CHECK(rebound.withdrawn.stop_requested());
}

TEST_CASE("Presentation switches sources while Live advances in background") {
  auto backend = std::make_shared<FakeImageBackend>();
  OpenedExplore opened_explore{backend, {40U, 20U}};
  auto& explore = opened_explore.system();
  TestNotification live_events;
  auto captures = std::make_shared<std::atomic<std::uint64_t>>(0U);
  auto token_changed = std::make_shared<std::atomic_bool>(false);
  LiveSystem live{
    kDevice,
    fixture_live_factory(
        backend, [=] { return std::make_unique<TestLiveAlgorithm>(captures, token_changed); }, 2),
    live_events.sink()};
  CHECK_FALSE(live.BorrowFrame().valid());
  const auto admitted_live =
      live.Start({.source = LiveSource::VideoDevice, .extent = {80U, 45U}, .rate_cap = {120, 1}});
  CHECK(admitted_live.revision != 0U);
  CHECK_THROWS_AS(
      live.Start({.source = LiveSource::VideoDevice, .extent = {80U, 45U}, .rate_cap = {120, 1}}),
      contracts::BusyError);
  REQUIRE(live_events.Wait([&] { return live.snapshot().completed_frames >= 2U; }));
  REQUIRE(live.BorrowFrame().valid());
  CHECK(live.snapshot().revision > admitted_live.revision);
  const auto before_switch = live.snapshot().completed_frames;
  const std::array sources{read_from(explore), read_from(live)};
  TestNotification presentation_events;
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  writer_state->allow_publication.store(false, std::memory_order_release);
  auto first_submission = writer_state->first_submission.get_future();
  PresentationSystem presentation{kDevice, test_presentation_writer_factory(backend, writer_state),
                                  std::span{sources}, presentation_events.sink()};
  PresentationScenario scenario{presentation, writer_state};
  CHECK(writer_state->constructions.load(std::memory_order_acquire) == 1U);
  const auto first_selection = presentation.Select(sources[0].source);
  CHECK(first_selection.revision != 0U);
  support::await_test_future(first_submission, "first submission", 2s);
  const auto admitted =
      await_visual_snapshot(presentation, presentation_events,
                            [](const auto& state) { return state.capability.valid(); });
  CHECK(admitted.capability.condition == PresentationCapabilityCondition::Admitted);
  const auto second_selection = presentation.Select(sources[1].source);
  CHECK(second_selection.revision > first_selection.revision);
  writer_state->AllowPublication();
  const auto switched = await_visual_snapshot(presentation, presentation_events,
                                              completed_frame_source(sources[1].source));
  CHECK(switched.capability.condition == PresentationCapabilityCondition::Ready);
  REQUIRE(live_events.Wait([&] { return live.snapshot().completed_frames > before_switch; }));
  const auto capability = presentation.snapshot().capability;
  CHECK(capability.extent.width == 80U);
  CHECK(capability.extent.height == 45U);
  CHECK(capability.generation != 0U);
  // Capture can publish more frames while the source-switch event is observed.
  CHECK(writer_state->submissions.load(std::memory_order_acquire) >= 2U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) ==
        presentation.snapshot().timeline_ready);
  CHECK(presentation.Shutdown() == PresentationShutdownResult::BrowserTerminalRequired);
  CHECK_FALSE(presentation.stopped());
  CHECK(writer_state->retirements.load(std::memory_order_acquire) == 0U);
  presentation.CloseAdmission();
  presentation.BrowserPeerLost();
  presentation.BrowserPeerLost();
  CHECK(presentation.Shutdown() == PresentationShutdownResult::Stopped);
  writer_state->CheckRetired();
  const auto stopping_live = live.Stop();
  CHECK(stopping_live.running);
  CHECK(stopping_live.cancellation_requested);
  const auto repeated_stop = live.Stop();
  CHECK(repeated_stop.revision >= stopping_live.revision);
  CHECK(repeated_stop.completed_frames >= stopping_live.completed_frames);
  if (repeated_stop.running) {
    // An already submitted frame can complete between the two Stop snapshots.
    CHECK(repeated_stop.revision - stopping_live.revision ==
          repeated_stop.completed_frames - stopping_live.completed_frames);
    CHECK(repeated_stop.cancellation_requested);
  } else {
    CHECK(repeated_stop.revision > stopping_live.revision);
    CHECK_FALSE(repeated_stop.cancellation_requested);
  }
  REQUIRE(live_events.Wait([&] { return !live.snapshot().running; }));
  REQUIRE(live.BorrowFrame().valid());
  CHECK_FALSE(live.snapshot().cancellation_requested);
  CHECK(live.snapshot().revision > stopping_live.revision);
  CHECK_FALSE(token_changed->load(std::memory_order_acquire));
}

template <class Producer>
ProducerWorkspaceRequest request_delayed_workspace(
    Producer& producer, const std::shared_ptr<FakeImageBackend>& backend) {
  auto layout = gpu_test::ImageWorkspaceTestAccess::Layout(0);
  {
    const auto raw = producer.BorrowFrame();
    REQUIRE(raw.valid());
    const auto descriptor = raw.plane(0U).plane().descriptor;
    layout.width = descriptor.width;
    layout.height = descriptor.height;
    layout.pitch_bytes = ((descriptor.row_bytes() + 63U) / 64U) * 64U;
    layout.required_allocation_bytes = layout.pitch_bytes * layout.height;
  }
  ProducerWorkspaceRequest request{.workspace =
                                       gpu_test::ImageWorkspaceTestAccess::Create(backend, layout)};
  request.workspace->Admit(request.workspace->identity(), layout.device_incarnation);
  backend->defer_notifications = true;
  auto submitted = backend->ObserveNextNotificationStream();
  request.Request(producer);
  request.stream =
      support::await_test_future(submitted, "producer workspace finalization submitted");
  CHECK_FALSE(request.workspace->Contains(request.content));
  CHECK_FALSE(producer.BorrowWorkspace().valid());
  MMLTK_EXPECT_PENDING(CHECK, request.ready);
  return request;
}

template <class Producer>
void complete_producer_workspace(Producer& producer,
                                 const std::shared_ptr<FakeImageBackend>& backend,
                                 ProducerWorkspaceRequest& request) {
  auto settlement =
      backend->HoldStreamSettlements("producer workspace physical completion", request.stream);
  backend->CompleteNotifications(request.stream);
  REQUIRE(settlement->WaitEntered(2s));
  // The owner observed the callback, but has not crossed its physical
  // settlement boundary. Access remains unpublished.
  CHECK(request.workspace->revision() == 0U);
  MMLTK_EXPECT_PENDING(CHECK, request.ready);
  settlement->Release();
  request.CheckCompleted(producer);
  backend->defer_notifications = false;
  const auto finalizations = backend->workspace_finalizations.load();
  request.Request(producer);
  request.CheckCompleted(producer);
  CHECK(backend->workspace_finalizations == finalizations);
}

TEST_CASE(
    "Explore Annotation Live and Upscale endpoints complete retained workspaces independently",
    "[presentation][workspace]") {
  // A backend models one CUDA implementation; independent producers create
  // separate contexts within it, including for cross-context source copies.
  auto backend = gpu_test::ResetImageBackend();
  auto explore_work = std::make_shared<ExploreWorkProbe>();
  LoadedSettings settings;
  ExploreScenario opened(settings, 2U,
                         RuntimeFactory(0, backend, gpu::ImageProductLayout::CleanAndSemantic,
                                        ExploreControls{.work = explore_work}, 3U,
                                        gpu_test::FakeWorkspaceFinalizer(backend)));
  opened.OpenAndWait({.extent = {32U, 32U}, .columns = 1U});
  auto& explore = opened.system();
  TestNotification annotation_events, live_events, upscale_events;
  auto annotation_work = std::make_shared<AnnotationRenderProbe>();
  AnnotationSystem annotation{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [annotation_work] { return std::make_unique<TestAnnotationAlgorithm>(annotation_work); },
        3U, gpu_test::FakeWorkspaceFinalizer(backend)),
    borrow_exactly_from(explore),
    {},
    annotation_events.sink(),
    support::annotation_render_evidence()};
  support::open_annotation(annotation, annotation_events, explore.snapshot().frame);
  auto captures = std::make_shared<std::atomic<std::uint64_t>>(0U);
  LiveSystem live{kDevice,
                  fixture_live_factory(
                      backend, [captures] { return std::make_unique<TestLiveAlgorithm>(captures); },
                      1U, gpu_test::FakeWorkspaceFinalizer(backend)),
                  live_events.sink()};
  static_cast<void>(
      live.Start({.source = LiveSource::VideoDevice, .extent = {32U, 32U}, .rate_cap = {120, 1}}));
  REQUIRE(live_events.Wait([&] { return live.snapshot().completed_frames != 0U; }));
  static_cast<void>(live.Stop());
  REQUIRE(live_events.Wait([&] { return !live.snapshot().running; }));
  auto kernel = std::make_shared<std::atomic<UpscaleKernel>>(UpscaleKernel::Default);
  auto upscale_runs = std::make_shared<std::atomic_uint32_t>(0U);
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [=] { return std::make_unique<TestUpscaleAlgorithm>(kernel, nullptr, upscale_runs); }, 4U,
        gpu_test::FakeWorkspaceFinalizer(backend)),
    borrow_exactly_from(explore), upscale_events.sink()};
  start_upscale_and_wait(upscale, upscale_events, {.source = explore.snapshot().frame});
  {
    const std::array products{explore.BorrowFrame(), annotation.BorrowFrame(), live.BorrowFrame(),
                              upscale.BorrowFrame()};
    for (std::size_t index = 0U; index != products.size(); ++index) {
      CAPTURE(index);
      REQUIRE(products[index].valid());
    }
    const std::array contexts{products[0].plane(0U).context(), products[1].plane(0U).context(),
                              products[2].plane(0U).context(), products[3].plane(0U).context()};
    for (std::size_t left = 0U; left != contexts.size(); ++left)
      for (std::size_t right = left + 1U; right != contexts.size(); ++right)
        CHECK_FALSE(contexts[left] == contexts[right]);
  }
  const auto shutdown = [&] {
    backend->defer_notifications = false;
    backend->CompleteNotifications();
    upscale.Shutdown();
    annotation.Shutdown();
    live.Shutdown();
    explore.Shutdown();
  };
  auto cleanup = support::ScopedTestCleanup{shutdown};
  const auto renders = explore_work->renders.load();
  const auto opens = explore_work->opens.load();
  const auto prepares = explore_work->prepares.load();
  auto explore_display = request_delayed_workspace(explore, backend);
  const auto annotations = annotation_work->calls.load();
  auto annotation_display = request_delayed_workspace(annotation, backend);
  complete_producer_workspace(explore, backend, explore_display);
  CHECK(explore_work->renders == renders);
  CHECK(explore_work->opens == opens);
  CHECK(explore_work->prepares == prepares);
  MMLTK_EXPECT_PENDING(CHECK, annotation_display.ready);
  CHECK_FALSE(annotation.BorrowWorkspace().valid());
  const auto captured = captures->load();
  auto live_display = request_delayed_workspace(live, backend);
  complete_producer_workspace(live, backend, live_display);
  CHECK(captures->load() == captured);
  const auto upscaled = upscale_runs->load();
  auto upscale_display = request_delayed_workspace(upscale, backend);
  complete_producer_workspace(upscale, backend, upscale_display);
  CHECK(upscale_runs->load() == upscaled);
  complete_producer_workspace(annotation, backend, annotation_display);
  CHECK(annotation_work->calls == annotations);
  // Hold the completed semantic image while a new document render is queued.
  auto previous = annotation.BorrowWorkspace();
  REQUIRE(previous.valid());
  const auto previous_pixel = *reinterpret_cast<const std::uint8_t*>(previous.plane().data);
  const auto previous_content = annotation_display.content;
  annotation_work->semantic_value = 0xf0U;
  backend->defer_notifications = true;
  auto submitted = backend->ObserveNextNotificationStream();
  const auto changed =
      annotation.Edit({.edit = {.value = AnnotationCategoryEdit{
                                  contracts::AnnotationText::From("workspace replacement")}}});
  const auto replacement_stream =
      support::await_test_future(submitted, "replacement annotation render submitted");
  CHECK(annotation.ObserveWorkspace().product_revision == previous_content.revision);
  CHECK(annotation.BorrowWorkspace().revision() == previous_content.revision);
  CHECK(previous.revision() == previous_content.revision);
  CHECK(*reinterpret_cast<const std::uint8_t*>(previous.plane().data) == previous_pixel);
  backend->defer_notifications = false;
  backend->CompleteNotifications(replacement_stream);
  support::await_annotation_command(annotation, annotation_events, changed.revision);
  REQUIRE(annotation_events.Wait(
      [&] { return annotation.snapshot().frame.revision != previous_content.revision; }));
  previous = {};
  auto replacement_display = request_delayed_workspace(annotation, backend);
  CHECK(replacement_display.content != previous_content);
  complete_producer_workspace(annotation, backend, replacement_display);
  {
    const auto replacement = annotation.BorrowWorkspace();
    REQUIRE(replacement.valid());
    CHECK(*reinterpret_cast<const std::uint8_t*>(replacement.plane().data) != previous_pixel);
  }
  explore_display.workspace.reset();
  annotation_display.workspace.reset();
  live_display.workspace.reset();
  upscale_display.workspace.reset();
  replacement_display.workspace.reset();
  shutdown();
  CHECK(backend->planes_allocated == backend->planes_freed);
  CHECK(backend->contexts_created == backend->contexts_destroyed);
  CHECK(backend->events_created == backend->events_destroyed);
}

TEST_CASE("Training image and encoding allowances are independent and admit the exact limit") {
  using Budget = backend::media::live::LiveSampleBudget;
  constexpr auto detail = "training sample exceeds allowance";
  Budget::RequirePreparation(320U << 20, detail);
  CHECK_THROWS_AS(Budget::RequirePreparation((320U << 20) + 1, detail), std::length_error);
  constexpr std::size_t maximum = std::numeric_limits<std::size_t>::max();
  CHECK(Budget::MaximumRuns(maximum, maximum, 1000000) == 1000000);
  CHECK(Budget::MaximumRuns(2, maximum, 1000000) == 131070);
  CHECK(Budget::MaximumRuns(3, 7, 50) == 12);
  CHECK(Budget::MaximumRuns(0, maximum, 50) == 0);
  Budget segment;
  segment.Image(64, 32, detail);
  segment.Classes(2, detail);
  segment.Schema(3, 2, detail);
  constexpr auto fixed = (16U << 20) + 8192 + 3072 + 1024;
  const auto available = (384U << 20) - fixed - common::io::png_encode_workspace_bytes(64, 32, 3);
  auto sample = segment;
  CHECK_THROWS_AS(sample.Records(maximum, detail), std::length_error);
  CHECK_THROWS_AS(sample.MaskRuns(maximum, detail), std::length_error);
  sample.Records(2, detail);
  sample.MaskRuns(4, detail);
  sample.Charge(available - 32768 - 384, 1, detail);
  CHECK_THROWS_AS(sample.Charge(1, 1, detail), std::length_error);
  segment.Charge(available, 1, detail);
  CHECK_THROWS_AS(segment.Charge(1, 1, detail), std::length_error);
}

TEST_CASE(
    "Retained Annotation saves corrected clean pixels and labels through the Directory compiler",
    "[annotation][cuda]") {
  if (!has_cuda_device())
    SKIP("CUDA unavailable");
  namespace data = backend::data;
  namespace media = backend::media::live;
  using backend::imaging::resample::ImageResizeMode;
  support::ScopedTempDir temp{"reviewed-annotation"};
  const bool reviewed_shapes = GENERATE(false, true);
  const bool native_crop = !reviewed_shapes && GENERATE(false, true);
  enum class Reference {
    ExplicitRemoved,
    Matched,
    ExtentOnly,
    ResizeOnly,
    Replaced,
    Truncated,
    Unlinked,
    Fifo
  };
  const auto reference =
      reviewed_shapes ? GENERATE(Reference::ExplicitRemoved, Reference::Matched,
                                 Reference::ExtentOnly, Reference::ResizeOnly, Reference::Replaced,
                                 Reference::Truncated, Reference::Unlinked, Reference::Fifo)
                      : Reference::ExplicitRemoved;
  const bool shutdown_after_handoff = reference == Reference::Fifo && GENERATE(false, true);
  const auto compiled_reference = temp / "temporary-reference.bin";
  const auto destination = temp / "reviewed";
  const VisualExtent bin_extent =
      reference == Reference::ResizeOnly ? VisualExtent{9, 4} : VisualExtent{32, 16};
  const auto bin_resize =
      reference == Reference::ExtentOnly ? ImageResizeMode::Letterbox : ImageResizeMode::Stretch;
  const auto layout =
      data::compute_file_layout(1, bin_extent.width * bin_extent.height * 3 * sizeof(float));
  const auto header = data::make_file_header(
      {1, bin_extent.width, bin_extent.height, 3, 0, layout.image_stride, bin_resize},
      std::array<std::string, 1>{"reference"}, layout);
  (void)data::testsupport::create_compiled_fixture_file(compiled_reference, header);
  const auto checked = data::read_compiled_image_geometry(compiled_reference);
  REQUIRE(checked);
  const VisualExtent size = native_crop ? VisualExtent{100, 100} : VisualExtent{16, 8};
  const VisualExtent capture = native_crop ? VisualExtent{110, 116} : size;
  const VisualRegion sample_region =
      native_crop ? VisualRegion{5, 8, 100, 100} : VisualRegion{0, 0, size.width, size.height};
  gpu::SystemImageRuntime source({.device = 0,
                                  .backend = gpu::cuda_image_copy_backend(),
                                  .context_mode = gpu::DeviceContextMode::PrimaryInterop});
  const auto publish = [&](std::uint8_t red) {
    source.Publish(capture.width, capture.height, [=](auto plane, auto, auto stream) {
      const auto pitch = capture.width * 4;
      std::vector<std::uint8_t> rgba(pitch * capture.height);
      for (std::size_t i = 0; i < rgba.size(); i += 4) {
        const auto x = i % pitch / 4, y = i / pitch;
        if (x < sample_region.x || x >= sample_region.x + sample_region.width ||
            y < sample_region.y || y >= sample_region.y + sample_region.height)
          continue;
        rgba[i] = red;
        rgba[i + 1] = 10;
        rgba[i + 2] = 20;
        rgba[i + 3] = 255;
      }
      const auto native = reinterpret_cast<cudaStream_t>(stream);
      gpu::ensure_cuda_ok(cudaMemcpy2DAsync(reinterpret_cast<void*>(plane.data),
                                            plane.descriptor.pitch_bytes, rgba.data(), pitch, pitch,
                                            capture.height, cudaMemcpyHostToDevice, native),
                          "upload fixture image");
      gpu::ensure_cuda_ok(cudaStreamSynchronize(native), "settle fixture upload");
    });
  };
  publish(190);
  const auto frame =
      visual_frame({PresentationSourceKind::Live, 1}, capture, source.OutputFacts().revision);
  auto paired = std::make_shared<VisualDocument>();
  paired->BindResource(contracts::WorkspaceResource::From("live://frame", frame.revision));
  const media::LiveFrameId id{12, 14};
  TestNotification events;
  auto policy = std::make_shared<media::LivePolicyRead>();
  policy->inherited_confidence = 0.F;
  std::uint64_t policy_revision = 3;
  std::optional<nlohmann::json> automatic_policy;
  std::optional<nlohmann::json> automatic_segment;
  std::shared_ptr<const media::LiveSampleProvenance> provenance;
  std::weak_ptr<const media::LiveClassRouting> issued;
  const bool routed = reference == Reference::Matched && GENERATE(false, true);
  const bool equal_shape = reference == Reference::Matched && !routed && GENERATE(false, true);
  std::optional<nlohmann::json> automatic_label;
  if (reference == Reference::Matched) {
    using media::test_support::LiveAnalysisFixture;
    const media::LiveSpatialBinding binding{
      LiveSource::VideoDevice, {id.session, 1}, size, {0, 0, size.width, size.height}};
    policy->inherited_confidence = .375F;
    policy->policy.regions.push_back({.id = {1},
                                      .kind = media::LiveRuleKind::Background,
                                      .binding = binding,
                                      .area = binding.sampled});
    support::ScopedTestStream stream(0);
    LiveAnalysisFixture raw;
    std::array regions{raw.Annotation(false), raw.Annotation(false), raw.Annotation(false)};
    for (std::size_t i = 0; i < regions.size(); ++i) {
      regions[i].source_region.x = static_cast<std::uint32_t>(4 * i);
      regions[i].masks_available = false;
    }
    if (equal_shape) {
      policy->policy.regions.front().target = media::LiveCompiledPolicy::Key(*raw.catalog, 0);
      regions.front().source_region = {0, 0, size.width, size.height};
    }
    std::shared_ptr<const media::LiveClassRouting> routing;
    if (routed) {
      std::array<media::LiveModelSlotState, 3> models{};
      for (auto i : {0, 2}) {
        models[i].phase = media::LiveModelPhase::Ready;
        models[i].catalog = {raw.catalog, data::catalog::ClassReferenceDomain::Foreground, 2};
      }
      auto file = std::make_shared<const common::io::FileDigests>(
          common::io::FileDigests{.snapshot = {}, .sha256 = {1}, .md5 = {}});
      models[0].catalog.artifact = std::make_shared<const backend::ml::runtime::AnalysisArtifact>(
          "original.plan", file, common::io::Sha256Digest{2}, common::io::Sha256Digest{3});
      const std::array routes{media::LiveCropRoute{0, {"person"}}, media::LiveCropRoute{2},
                              media::LiveCropRoute{0, {"box", "person"}}};
      routing = std::make_shared<const media::LiveClassRouting>(models, routes);
      issued = routing;
    }
    const auto execution =
        gpu::resolve_device_execution(0, common::system::NumaTopology::Capture());
    const auto completion = LiveAnalysisFixture::WhitePixelCompletion(
        id, size, stream.get(), execution, std::make_shared<media::LivePolicyCompiler>(), policy, 2,
        {}, std::span{regions}.first(routed ? regions.size() : 1), 0, {}, true, {}, routing);
    provenance = completion->provenance();
    policy_revision = completion->initial()->policy->revision;
    media::LiveSampleCollector collector(events.sink());
    collector.Configure(media::LiveSampleDestination{.directory = (temp / "automatic").string(),
                                                     .size = media::LiveSaveSize::Capture,
                                                     .extent = size,
                                                     .resize = ImageResizeMode::Stretch});
    collector.Start(completion->catalog());
    collector.Reserve({}).Complete(completion);
    REQUIRE(events.Wait([&] { return collector.state().saved || collector.state().failed; }, 5s));
    const auto sample = collector.Find(completion);
    REQUIRE(sample);
    REQUIRE(sample->disposition == media::LiveSampleDisposition::Published);
    CHECK(sample->origin == media::LiveSampleOrigin::Automatic);
    if (equal_shape) {
      const auto train = std::filesystem::path(sample->path) / "train";
      automatic_label = nlohmann::json::parse(std::ifstream(train / "000001.jsonl"));
      const auto origins =
          nlohmann::json::parse(std::ifstream(train / "000001.provenance.json")).at("objects");
      REQUIRE(origins.size() == 1);
      CHECK(origins[0].at("line") == 1);
      CHECK(origins[0].at("candidate") == 1);
      CHECK_FALSE(origins[0].contains("manual"));
    }
    automatic_policy = nlohmann::json::parse(
        std::ifstream(std::filesystem::path(sample->path) /
                      ("policy-" + std::to_string(policy_revision) + ".json")));
    automatic_segment =
        nlohmann::json::parse(std::ifstream(std::filesystem::path(sample->path) / "segment.json"));
  }
  CHECK(issued.expired());
  const auto borrow_exact = [&](const VisualFrame& asked) -> VisualDocumentRead {
    if (asked != frame)
      return {};
    return {source.Borrow(), paired};
  };
  AnnotationSystem annotation{
    kDevice,
    make_native_annotation_runtime_factory(kDevice),
    borrow_exact,
    [&](const VisualFrame& asked) {
      VisualTrainingDocumentRead read{borrow_exact(asked)};
      if (!read.exact.valid())
        return read;
      read.materialize = [&](std::uint64_t hold) {
        if (hold != 1)
          throw contracts::InvalidIntentError("Expired held selection");
        VisualTrainingDocument value;
        value.meaning.source = {
          .document = paired->facts(),
          .frame = id,
          .model = 2,
          .hold = hold,
          .policy_revision = policy_revision,
          .capture = {LiveSource::VideoDevice,
                      {12, 1},
                      capture,
                      {0, 0, capture.width, capture.height}},
          .original =
              media::LiveSampleIdentity{id, 2, 1, 4, media::LiveSampleOrigin::Kept,
                                        media::LiveSampleDisposition::Published, "original"},
          .destination = destination.string(),
          .size = media::LiveSaveSize::Capture,
          .target = size,
          .resize = ImageResizeMode::Stretch};
        value.meaning.policy = policy->policy;
        value.meaning.provenance = provenance;
        value.meaning.inherited_confidence = policy->inherited_confidence;
        value.meaning.source.bin = compiled_reference.string();
        value.meaning.candidates = {{{.region = 0, .candidate = 0, .training = true}},
                                    {{.region = 0, .candidate = 1}}};
        value.origins = {{id, 2, {0, 0}}};
        value.scene = {.document = paired->scene.document,
                       .categories = {{"animal"}, {"dog"}},
                       .objects = {{.box = {{1, 1}, {6, 5}}}},
                       .frame_width = 16,
                       .frame_height = 8,
                       .frame_ready = true};
        if (native_crop) {
          auto& facts = value.meaning.source;
          facts.sample_region = sample_region;
          facts.crop = 0;
          facts.original->crop = facts.crop;
          facts.bin.clear();
          value.scene.frame_width = value.scene.frame_height = 100;
          value.scene.categories.clear();
          for (const auto& name : backend::models::rfdetr::learning_profile("hud").classes)
            value.scene.categories.push_back({name});
        }
        if (reviewed_shapes) {
          if (equal_shape) {
            value.scene.categories[0].value = "box";
            value.scene.objects.front().box = {{.5F, .5F}, {1.5F, 1.5F}};
          }
          value.meaning.source.size = media::LiveSaveSize::Custom;
          value.meaning.source.target = {32, 16};
          if (reference != Reference::ExplicitRemoved) {
            auto& matched = value.meaning.matched_source.emplace();
            matched.identity = checked->identity;
            if (reference != Reference::ResizeOnly) {
              value.meaning.source.size = media::LiveSaveSize::MatchDataset;
              matched.extent = value.meaning.source.target;
            }
            if (reference != Reference::ExtentOnly)
              matched.resize = value.meaning.source.resize;
          }
          value.scene.keypoint_schemas = {
            {}, {.names = {"nose"}, .horizontal_flip = {0}, .oks_sigmas = {1}}};
          value.scene.objects.push_back({.shape = contracts::AnnotationShape::Mask,
                                         .box = {{1, 1}, {4, 4}},
                                         .mask = {.present = true}});
          value.scene.objects.push_back({.shape = contracts::AnnotationShape::Spline,
                                         .spline_knots = {{{3, 1}}, {{7, 1}}, {{7, 5}}, {{3, 5}}},
                                         .spline_closed = true});
          value.scene.objects.push_back(
              {.shape = contracts::AnnotationShape::Skeleton,
               .box = {{1, 1}, {5, 5}},
               .skeleton_nodes = {{"nose", {3, 2}, data::catalog::KeypointVisibility::Visible}},
               .category = 1});
          // Two cubic arcs join the same endpoints above and below their chord.
          value.scene.objects.push_back({.shape = contracts::AnnotationShape::Spline,
                                         .spline_knots = {{{1, 4}, {{1, 7}, true}, {{1, 1}, true}},
                                                          {{9, 4}, {{9, 1}, true}, {{9, 7}, true}}},
                                         .spline_closed = true});
          value.scene.objects.push_back({.shape = contracts::AnnotationShape::Spline,
                                         .box = {{3, 3}, {6, 6}},
                                         .spline_knots = {{{3, 3}}, {{6, 3}}},
                                         .spline_closed = true});
          for (unsigned candidate = 2; candidate <= 6; ++candidate) {
            value.meaning.candidates.push_back(
                {{.region = 0, .candidate = candidate, .training = true}});
            value.origins.push_back({id, 2, {0, candidate}});
          }
        }
        for (std::size_t i = 0; i < value.scene.objects.size(); ++i)
          value.scene.objects[i].name =
              contracts::AnnotationText::From("object " + std::to_string(i + 1));
        return value;
      };
      return read;
    },
    events.sink(),
    support::annotation_render_evidence()};
  (void)annotation.Refine({frame, 0, 1});
  const auto imported = await_visual_snapshot(
      annotation, events, [&](const auto& state) { return state.ready && state.frame.valid(); });
  CHECK(imported.frame.extent == size);
  if (routed) {
    provenance.reset();
    publish(40);
  }
  if (reviewed_shapes) {
    const auto candidates = [&](const AnnotationSnapshot& state) {
      std::vector<media::LiveTrainingCandidateFacts> facts;
      facts.reserve(state.candidate_count);
      for (std::uint32_t i = 0; i < state.candidate_count; ++i)
        facts.push_back(
            annotation.ReadCandidate({state.input_document_epoch, state.review_target.meaning, i})
                .candidate);
      return facts;
    };
    const auto before_save = candidates(imported);
    const auto no_prefix = [&] {
      return !std::filesystem::exists(destination) || std::filesystem::is_empty(destination);
    };
    switch (reference) {
      case Reference::Replaced: {
        const auto replacement = temp / "replacement.bin";
        std::filesystem::copy_file(compiled_reference, replacement);
        std::filesystem::rename(replacement, compiled_reference);
        REQUIRE(common::io::FileSnapshot::Read(compiled_reference).inode !=
                checked->identity.inode);
        break;
      }
      case Reference::Truncated:
        std::filesystem::resize_file(compiled_reference, sizeof(data::FileHeader) - 1);
        break;
      case Reference::ExplicitRemoved:
      case Reference::Unlinked:
        REQUIRE(std::filesystem::remove(compiled_reference));
        break;
      case Reference::Fifo:
        REQUIRE(std::filesystem::remove(compiled_reference));
        REQUIRE(::mkfifo(compiled_reference.c_str(), 0600) == 0);
        break;
      case Reference::Matched:
      case Reference::ExtentOnly:
      case Reference::ResizeOnly:
        break;
    }
    std::future<void> stopping;
    bool awaiting_fifo = reference == Reference::Fifo;
    const support::ScopedTestCleanup release_on_failure([&] {
      if (!awaiting_fifo)
        return;
      // Only a failed observation opens a peer. Keep it alive through the writer join.
      const common::io::ScopedFd peer(
          ::open(compiled_reference.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
      if (stopping.valid())
        stopping.wait();
      else
        annotation.Shutdown();
    });
    // CLEANUP-IGNORE: The FIFO shutdown scenario and stale-save scenario submit distinct targets; their asynchronous waiting is already shared by await_annotation_command.
    const auto admission = annotation.SaveTrainingSample(imported.review_target);
    support::await_annotation_command(annotation, events, admission.revision);
    REQUIRE(annotation.snapshot().training_save.generation > imported.training_save.generation);
    if (shutdown_after_handoff) {
      stopping = support::launch_async([&] { annotation.Shutdown(); });
      support::await_test_future(stopping, "reviewed writer shutdown with an unpaired FIFO", 5s);
      awaiting_fifo = false;
      CHECK(annotation.stopped());
      CHECK(no_prefix());
      return;
    }
    REQUIRE(events.Wait(
        [&] {
          const auto receipt = annotation.snapshot().training_save;
          return receipt.generation &&
                 receipt.sample.disposition != media::LiveSampleDisposition::Pending;
        },
        5s));
    awaiting_fifo = false;
    const auto settled = annotation.snapshot();
    const auto& receipt = settled.training_save;
    INFO(receipt.detail);
    if (reference == Reference::Replaced || reference == Reference::Truncated ||
        reference == Reference::Unlinked || reference == Reference::Fifo) {
      CHECK(receipt.sample.disposition == media::LiveSampleDisposition::Failed);
      CHECK_FALSE(receipt.detail.empty());
      CHECK(receipt.sample.path.empty());
      CHECK(no_prefix());
      CHECK(settled.ui.scene == imported.ui.scene);
      CHECK(candidates(settled) == before_save);
      CHECK(settled.frame == imported.frame);
      {
        const auto image = annotation.BorrowFrame();
        REQUIRE(image.valid());
        CHECK(image.plane(0).revision() == imported.frame.revision);
      }
      const auto category = contracts::AnnotationText::From("another category");
      (void)support::edit_annotation(annotation, events,
                                     {.edit = {.value = AnnotationCategoryEdit{category}}});
      const auto edited = annotation.snapshot();
      CHECK(edited.ui.document_revision > imported.ui.document_revision);
      CHECK(std::ranges::contains(edited.ui.scene.categories, category.view(),
                                  &data::catalog::ClassName::value));
      return;
    }
    REQUIRE(receipt.sample.disposition == media::LiveSampleDisposition::Published);
    const auto root = std::filesystem::path(receipt.sample.path);
    if (automatic_policy) {
      const auto segment = nlohmann::json::parse(std::ifstream(root / "segment.json"));
      REQUIRE(automatic_segment);
      for (const auto key : {"crop_routes", "models"}) {
        REQUIRE(automatic_segment->contains(key) == routed);
        REQUIRE(segment.contains(key) == routed);
        if (routed)
          CHECK(segment.at(key) == automatic_segment->at(key));
      }
      if (routed) {
        const auto& routes = segment.at("crop_routes");
        REQUIRE(routes.size() == 3);
        CHECK(routes[0].at("slot") == 0);
        CHECK(routes[0].at("classes") == nlohmann::json::array({"person"}));
        CHECK(routes[1].at("slot") == 2);
        CHECK(routes[1].at("classes").empty());
        CHECK(routes[2].at("slot") == 0);
        CHECK(routes[2].at("classes") == nlohmann::json::array({"box", "person"}));
        const auto& models = segment.at("models");
        REQUIRE(models.size() == 2);
        CHECK(models.at("2").is_null());
        const auto& artifact = models.at("0");
        CHECK(artifact.at("path") == "original.plan");
        CHECK(artifact.at("sha256") == "01" + std::string(62, '0'));
        CHECK(artifact.at("companion_sha256") == "02" + std::string(62, '0'));
        CHECK(artifact.at("descriptor_sha256") == "03" + std::string(62, '0'));
      }
      const auto reviewed_policy = nlohmann::json::parse(
          std::ifstream(root / ("policy-" + std::to_string(policy_revision) + ".json")));
      CHECK(reviewed_policy == *automatic_policy);
      CHECK(reviewed_policy.at("revision") == policy_revision);
      CHECK(reviewed_policy.at("inherited_confidence") == policy->inherited_confidence);
      CHECK(reviewed_policy.at("policy").at("regions").size() == 1);
    }
    std::ifstream labels(root / "train/000001.jsonl");
    std::vector<nlohmann::json> rows;
    for (std::string line; std::getline(labels, line);)
      rows.push_back(nlohmann::json::parse(line));
    REQUIRE(rows.size() == 6);
    if (equal_shape) {
      REQUIRE(automatic_label);
      CHECK(rows[0] == *automatic_label);
      CHECK(rows[0].at("bbox_xyxy") == nlohmann::json::array({1, 1, 3, 3}));
      const auto origins =
          nlohmann::json::parse(std::ifstream(root / "train/000001.provenance.json")).at("objects");
      REQUIRE(origins.size() == rows.size());
      CHECK(origins[0].at("line") == 1);
      CHECK(origins[0].at("manual") == false);
      CHECK(origins[0].at("candidate").at("index").at("candidate") == 0);
    }
    CHECK_FALSE(rows[0].contains("mask_rle"));
    CHECK(rows[1].at("mask_rle") == "");
    CHECK(rows[1].at("bbox_xyxy") == nlohmann::json::array({2, 2, 8, 8}));
    CHECK(rows[2].at("bbox_xyxy") == nlohmann::json::array({6, 2, 14, 10}));
    CHECK(rows[2].at("area") == 64);
    CHECK(rows[3].at("keypoints") == nlohmann::json::array({6, 4, 2}));
    CHECK_FALSE(rows[4].at("mask_rle").get<std::string>().empty());
    CHECK(rows[4].at("area").get<double>() > 0);
    CHECK(rows[5].at("mask_rle") == "");
    CHECK(rows[5].at("area") == 0);
    const auto png = support::read_rgba_image(root / "train/000001.png");
    CHECK(png.width == 32);
    CHECK(png.height == 16);
    return;
  }
  REQUIRE(imported.candidate_count == 2);
  const auto initial_image = annotation.ImageSnapshot(imported.frame);
  REQUIRE(initial_image);
  CHECK(imported.frame.clean_revision == imported.frame.revision);
  CHECK(initial_image->input_document_epoch == imported.input_document_epoch);
  CHECK(initial_image->assist_revision == 0);
  REQUIRE(initial_image->diagnostics);
  CHECK(initial_image->diagnostics->scene_revision == imported.ui.scene_revision);
  CHECK_THROWS_AS(annotation.ReadCandidate(
                      {imported.input_document_epoch + 1, imported.review_target.meaning, 0}),
                  contracts::InvalidIntentError);
  CHECK_THROWS_AS(annotation.ReadCandidate(
                      {imported.input_document_epoch, imported.review_target.meaning + 1, 0}),
                  contracts::InvalidIntentError);
  CHECK_THROWS_AS(
      annotation.ReadCandidate({imported.input_document_epoch, imported.review_target.meaning,
                                imported.candidate_count}),
      contracts::InvalidIntentError);
  auto rejected =
      annotation.ReadCandidate({imported.input_document_epoch, imported.review_target.meaning, 1});
  CHECK_FALSE(rejected.candidate.decision.training);
  auto wrong_hold = annotation.Refine({frame, imported.input_document_epoch, 2});
  support::await_annotation_command(annotation, events, wrong_hold.revision);
  CHECK(annotation.snapshot().review_target == imported.review_target);
  CHECK(annotation.snapshot().frame == imported.frame);
  auto edit = [&](auto action) {
    return support::edit_annotation(annotation, events, {.edit = {.value = action}});
  };
  (void)edit(AnnotationObjectEdit{0});
  (void)edit(AnnotationSelectedObjectEdit{1, true});
  const auto reviewed = annotation.snapshot();
  const bool assisted = GENERATE(false, true);
  if (assisted) {
    const auto assist = [&](AnnotationAssistOperation op, backend::imaging::AssistSeed click = {}) {
      REQUIRE(events.Wait([&] {
        const auto state = annotation.snapshot();
        auto image = annotation.ImageSnapshot(state.frame);
        return image &&
               (!state.assist.preview ||
                image->assist_revision == state.review_target.recipe_revision) &&
               image->diagnostics && image->diagnostics->scene_revision == state.ui.scene_revision;
      }));
      const auto state = annotation.snapshot();
      AnnotationAssistRequest request{.target = state.review_target,
                                      .drawn = state.frame,
                                      .operation = op,
                                      .application = AnnotationMaskApplication::Replace,
                                      .recipe = state.assist.recipe,
                                      .click = click};
      request.recipe.color.enabled = true;
      request.recipe.connected = true;
      auto receipt = annotation.Assist(request);
      support::await_annotation_command(annotation, events, receipt.revision);
      return annotation.snapshot();
    };
    REQUIRE(assist(AnnotationAssistOperation::Pick).assist.swatch);
    REQUIRE(assist(AnnotationAssistOperation::Preview).assist.preview);
    REQUIRE(assist(AnnotationAssistOperation::Seed).assist.recipe.seeds.size() == 1);
    const auto undone = assist(AnnotationAssistOperation::UndoSeed);
    CHECK(undone.assist.recipe.seeds.empty());
    backend::imaging::AssistSeed brush{.x = size.width,
                                       .shape = backend::imaging::AssistSeedShape::Brush};
    const auto refused_brush = assist(AnnotationAssistOperation::Seed, brush);
    CHECK(refused_brush.review_target == undone.review_target);
    CHECK(refused_brush.assist.recipe.seeds.empty());
    CHECK(refused_brush.assist.can_redo);
    REQUIRE(assist(AnnotationAssistOperation::RedoSeed).assist.recipe.seeds.size() == 1);
    --brush.x;
    const auto painted = assist(AnnotationAssistOperation::Seed, brush);
    REQUIRE(painted.assist.recipe.seeds.size() == 2);
    CHECK(painted.assist.recipe.seeds.back() == brush);
    REQUIRE(assist(AnnotationAssistOperation::UndoSeed).assist.recipe.seeds.size() == 1);
    REQUIRE(assist(AnnotationAssistOperation::Apply).ui.scene.objects.front().mask.runs.size() ==
            size.height);
    CHECK(assist(AnnotationAssistOperation::Cancel).assist.recipe.seeds.empty());
  }
  auto expired = annotation.snapshot().review_target;
  ++expired.recipe_revision;
  const auto refused = annotation.SaveTrainingSample(expired);
  support::await_annotation_command(annotation, events, refused.revision);
  CHECK(annotation.snapshot().training_save.generation == imported.training_save.generation);
  const auto target = annotation.snapshot().review_target;
  const auto admission = annotation.SaveTrainingSample(target);
  support::await_annotation_command(annotation, events, admission.revision);
  publish(40);
  (void)edit(AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::Delete});
  REQUIRE(events.Wait([&] {
    return annotation.snapshot().training_save.sample.disposition !=
           media::LiveSampleDisposition::Pending;
  }));
  const auto receipt = annotation.snapshot().training_save;
  INFO(receipt.detail);
  REQUIRE(receipt.sample.disposition == media::LiveSampleDisposition::Published);
  CHECK(receipt.revision == target.revision);
  CHECK(receipt.sample.origin == media::LiveSampleOrigin::Reviewed);
  CHECK(annotation.snapshot().ui.scene.objects.empty());
  CHECK(annotation.snapshot().ui.save_generation == 0);
  const auto root = std::filesystem::path(receipt.sample.path);
  const auto png = support::read_rgba_image(root / "train/000001.png");
  REQUIRE(imported.training_source);
  CHECK(receipt.sample.crop == imported.training_source->crop);
  REQUIRE(png.width == static_cast<int>(size.width));
  REQUIRE(png.height == static_cast<int>(size.height));
  for (unsigned i = 0; i < size.width * size.height; ++i)
    for (unsigned c = 0; c < 3; ++c)
      CHECK(png.pixels.get()[4 * i + c] == std::array{190, 10, 20}[c]);
  const auto sidecar =
      nlohmann::json::parse(support::read_text_file(root / "train/000001.provenance.json"));
  CHECK(sidecar.at("source").at("original").at("ordinal") == 4);
  CHECK(sidecar.at("candidates").size() == 2);
  CHECK(sidecar.at("objects")[0].at("candidate").at("index").at("candidate") == 0);
  data::CompilerConfig config{.source_dir = root.string(),
                              .output_dir = (temp / "compiled").string(),
                              .split = "train",
                              .target_width = size.width,
                              .target_height = size.height,
                              .num_workers = 1};
  data::DatasetCompiler::compile(data::DatasetCompiler::prepare(config, {"train"}), 0);
  const auto compiled =
      data::CompiledDataset::open(std::filesystem::path(config.output_dir) / "train.bin");
  const auto labels = compiled.image_labels(0);
  REQUIRE(labels.size() == 1);
  CHECK(labels[0].class_id == 1);
  CHECK(std::abs(compiled.image_pixels(0)[0] - 190.F / 255.F) < 1e-6F);
  const auto stale = annotation.SaveTrainingSample(reviewed.review_target);
  support::await_annotation_command(annotation, events, stale.revision);
  CHECK(annotation.snapshot().training_save.generation == receipt.generation);
  // A newly drawn, unboxed point is a positive edit requiring correction.
  (void)edit(AnnotationToolEdit{contracts::AnnotationTool::Point});
  annotation.SetInputPeer(1);
  const auto before_point = annotation.snapshot();
  annotation.Input(support::annotation_mouse(annotation, 1, WorkspaceMouseKind::Press, {4, 3}));
  annotation.Input(support::annotation_mouse(annotation, 1, WorkspaceMouseKind::Release, {4, 3}));
  const auto point = await_visual_snapshot(
      annotation, events, [](const auto& state) { return state.ui.scene.objects.size() == 1; });
  REQUIRE(point.ui.scene.objects.front().shape == contracts::AnnotationShape::Point);
  REQUIRE(point.ui.document_revision > before_point.ui.document_revision);
  (void)annotation.SaveTrainingSample(point.review_target);
  REQUIRE(events.Wait([&] {
    const auto outcome = annotation.snapshot().training_save;
    return outcome.generation > receipt.generation &&
           outcome.sample.disposition == media::LiveSampleDisposition::Failed;
  }));
  CHECK(annotation.snapshot().training_save.detail.find("positive box") != std::string::npos);
  CHECK(annotation.snapshot().ui.scene == point.ui.scene);
  const auto ordinary = temp / "review.cbor";
  auto save = annotation.Save({ordinary.string()});
  support::await_annotation_command(annotation, events, save.revision);
  REQUIRE(annotation.snapshot().ui.save_status == contracts::AnnotationSaveStatus::Saved);
  auto load = annotation.Load({ordinary.string()});
  support::await_annotation_command(annotation, events, load.revision);
  CHECK_FALSE(annotation.snapshot().training_source);
  CHECK(annotation.snapshot().candidate_count == 0);
  CHECK_FALSE(annotation.snapshot().review_target.meaning);
  const auto replacement = annotation.snapshot();
  CHECK(replacement.input_document_epoch == point.input_document_epoch + 1);
  CHECK(replacement.training_save.generation == point.training_save.generation + 1);
  CHECK(replacement.training_save.sample.disposition == media::LiveSampleDisposition::Failed);
  auto late = annotation.Assist({.target = point.review_target,
                                 .drawn = point.frame,
                                 .operation = AnnotationAssistOperation::Apply});
  support::await_annotation_command(annotation, events, late.revision);
  CHECK(annotation.snapshot().ui.scene == replacement.ui.scene);
  CHECK(annotation.snapshot().review_target == replacement.review_target);
  CHECK_THROWS_AS(annotation.ReadCandidate(rejected.request), contracts::InvalidIntentError);
}
}  // namespace
}  // namespace mmltk::controller
