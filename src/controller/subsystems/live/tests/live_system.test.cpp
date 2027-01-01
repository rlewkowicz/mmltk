#include "backend/media/live/live_detection_policy.h"
#include "test_support/link_wrap.h"
#include <cuda.h>
#include "backend/media/live/live_sample_settings.h"
#include "frameworks/gpu/tests/dma_test_fixture.h"
#include "backend/media/live/overlay/manual_overlay_document.h"
#include "backend/media/live/live_session_controller.h"
#include "backend/media/live/live_types.h"
#include "backend/media/capture/capture_selection.h"
#include "backend/media/capture/capture_transport.h"
#include <cstring>
#include <string>
#include <string_view>
#include <iostream>
#include <cstdlib>
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_product_pool.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/image/image_pixel_history.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/tests/vulkan_workspace_fixture.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "backend/media/live/drawing/detail/live_instance_drawing.h"
#include "backend/media/live/detail/live_region.h"
#include "controller/services/tests/support/settings_test_fixture.h"
#include "backend/media/live/samples/live_sample_collector.h"
#include "backend/media/live/samples/live_training_sample.h"
#include "test_support/image_test_utils.hpp"
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include "backend/media/live/drawing/live_held_renderer.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "test_support/console_output.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/runtime/product_revision_sequence.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "controller/presentation/tests/support/visual_runtime_fixture.h"
#include "support/live_system_fixture.h"
#include "controller/presentation/tests/support/visual_system_fixture.h"
#include "backend/media/live/analysis/live_analysis_product.h"
#include "controller/subsystems/live/live_algorithm.h"
#include "controller/subsystems/live/live_system.h"
#include "controller/presentation/visual/annotation_palette.h"
#include "controller/subsystems/live/live_receiver_copy.h"
#include "backend/media/live/tests/support/live_analysis_fixture.h"
#include "backend/media/live/tests/support/live_capture_fixture.h"
#include "backend/media/live/tests/support/live_measurement_fixture.h"
#include "backend/media/live/timing/live_measurement.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/async/async_test_assertions.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "frameworks/gpu/tests/fake_image_backend.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "backend/media/capture/tests/support/screen_capture_fixture.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <algorithm>
#include <atomic>
#include <array>
#include <limits>
#include <vector>
#include <condition_variable>
#include "controller/subsystems/live/analysis/live_analysis_configuration.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/models/rfdetr/core/tests/class_artifact_fixture.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/data/compiled/compiled_file_layout.h"
#include "controller/subsystems/system/dataset_system.h"
#include "controller/subsystems/system/model_system.h"
#include "controller/services/settings/settings_system.h"
#include "controller/services/settings/settings_store.h"
#include "controller/contracts/settings/settings_commands.h"
#include "test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <mutex>
#include "common/system/time_utils.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <exception>
#include <functional>
#include <optional>
#include <filesystem>
#include <format>
#include <future>
#include <memory>
#include <new>
#include <source_location>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>

namespace {
thread_local bool refuse_skeleton_registration = false;
}

MMLTK_DECLARE_TEST_WRAP(cuMemHostRegister_v2, decltype(cuMemHostRegister));

extern "C" CUresult __wrap_cuMemHostRegister_v2(void* address, std::size_t bytes, unsigned flags) {
  if (std::exchange(refuse_skeleton_registration, false))
    return CUDA_ERROR_OUT_OF_MEMORY;
  return __real_cuMemHostRegister_v2(address, bytes, flags);
}

// CLEANUP-IGNORE: Namespace and using declarations provide test-local names; the fixture algorithms already have shared owners.
namespace mmltk::controller {
namespace {
using namespace visual_test_support;
using mmltk::testsupport::TestNotification;
namespace media = mmltk::backend::media::live;
using media::test_support::LiveAnalysisFixture;
using mmltk::frameworks::gpu::test_support::FakeImageBackend;
using mmltk::frameworks::gpu::test_support::RuntimeFactory;
using namespace std::chrono_literals;

TEST_CASE("Live launch selection preserves saved transport and requires separate qualification",
          "[live][dma_capture]") {
  using namespace backend::media::capture;
  const CaptureSelection defaults{};
  CHECK(defaults.camera == CaptureTransport::Auto);
  CHECK(defaults.desktop == DesktopTransport::Auto);
  CHECK(defaults.clean_order == frameworks::gpu::SourceChannels::Bgr);
  CHECK(defaults.valid_order());
  CHECK_FALSE(qualification_attempt(defaults.camera, "UsbVramDma"));
  CHECK_FALSE(qualification_attempt(defaults.desktop, "DesktopVramDma"));
  const CaptureSelection saved{CaptureTransport::UsbVramDma, DesktopTransport::PipeWire};
  CHECK(selected_transport(saved.camera, nullptr) == saved.camera);
  CHECK(selected_transport(saved.desktop, nullptr) == saved.desktop);
  CHECK(selected_transport(saved.camera, "") == saved.camera);
  CHECK(selected_transport(saved.desktop, "") == saved.desktop);
  CHECK_FALSE(qualification_attempt(saved.camera, nullptr));
  CHECK_FALSE(qualification_attempt(saved.desktop, "DesktopVramDma"));
  CHECK_FALSE(qualification_attempt(saved.camera, "DesktopVramDma"));
  CHECK(qualification_attempt(saved.camera, "UsbVramDma"));
  CHECK(selected_transport(saved.camera, "UsbGdrRows") == CaptureTransport::UsbGdrRows);
  const auto desktop = selected_transport(saved.desktop, "DesktopVramDma");
  CHECK(desktop == DesktopTransport::DesktopVramDma);
  CHECK(qualification_attempt(desktop, "DesktopVramDma"));
  CHECK_FALSE(qualification_attempt(desktop, "UsbVramDma"));
  CHECK_FALSE(qualification_attempt(desktop, ""));
  CHECK_THROWS(selected_transport(saved.camera, "Unknown"));
  CHECK_THROWS(selected_transport(saved.desktop, "Unknown"));
}

TEST_CASE(
    "Live profiles preserve the capture routes and complete missing channel and route settings",
    "[live][dma_capture]") {
  using backend::media::capture::CaptureSelection;
  using backend::media::capture::CaptureTransport;
  using backend::media::capture::DesktopTransport;
  testsupport::ScopedTempDir root{"live-transport"};
  auto draft = contracts::default_gui_settings_state();
  const CaptureSelection saved{CaptureTransport::UsbDmaChannels, DesktopTransport::PipeWire,
                               frameworks::gpu::SourceChannels::Rgb};
  draft.workflows.live.capture_transport = saved;
  const std::vector<media::LiveCropPlacement> crops{{3, -12, {280, 240}},
                                                    {INT32_MIN, INT32_MAX, {UINT32_MAX, 0}}};
  draft.workflows.live.capture_regions = crops;
  test_support::LoadedSettingsFixture fixture{test_support::install_settings(root.path(), draft)};
  auto& settings = fixture.settings;
  const auto snapshot =
      settings.LiveProfile({contracts::LiveProfileOperation::Save, {"Transport"}});
  CHECK(snapshot.settings_state.workflows.live.capture_transport == saved);
  const auto path = root / "live-profiles/Transport.json";
  auto record = nlohmann::json::parse(testsupport::read_text_file(path));
  auto& selection = record.at("live").at("capture_transport");
  const nlohmann::json expected{
    {"camera", "UsbDmaChannels"}, {"desktop", "PipeWire"}, {"clean_order", "Rgb"}};
  REQUIRE(selection == expected);
  selection.erase("desktop");
  selection.erase("clean_order");
  record.at("live").erase("slot");
  record.at("live").erase("other_models");
  for (auto& crop : record.at("live").at("capture_regions"))
    crop.erase("route");
  testsupport::write_text_file(path, record.dump());
  REQUIRE(settings.Reset({}).settings_state.workflows.live.capture_regions.empty());
  const contracts::LiveProfileRequest load{contracts::LiveProfileOperation::Load, {"Transport"}};
  const auto restored = settings.LiveProfile(load);
  CHECK(restored.settings_state.workflows.live.capture_transport == CaptureSelection{saved.camera});
  CHECK(restored.settings_state.workflows.live.capture_regions == crops);
  test_support::LoadedSettingsFixture reopened{fixture.location};
  CHECK(reopened.settings.snapshot().settings_state.workflows.live.capture_regions == crops);
  selection["camera"] = "Unknown";
  testsupport::write_text_file(path, record.dump());
  CHECK_THROWS(settings.LiveProfile(load));
  CHECK(settings.snapshot() == restored);
}

TEST_CASE(
    "Desktop qualification only becomes verified on the first bound non-neutral run and can be "
    "withdrawn",
    "[live][dma_capture][dma_settings]") {
  using backend::media::capture::DesktopTransport;
  using backend::media::capture::ScreenStorage;
  media::LiveCaptureFacts facts{};
  facts.source_extent = {1920, 1080};
  facts.identity = {2, 1};
  const auto geometry = facts.identity;
  facts.desktop_route(true, false, std::nullopt, {});
  CHECK_FALSE(facts.desktop_storage);
  CHECK_FALSE(facts.route_verified);
  facts.desktop_route(true, false, ScreenStorage::DmaBuf, {});
  CHECK(facts.desktop_transport == DesktopTransport::DesktopVramDma);
  CHECK(facts.desktop_storage == ScreenStorage::DmaBuf);
  CHECK(facts.route_verified);
  CHECK(facts.identity == geometry);
  CHECK_FALSE(facts.qualification_run);
  facts.desktop_route(true, true, ScreenStorage::DmaBuf, {});
  CHECK_FALSE(facts.route_verified);
  CHECK(facts.qualification_run);
  facts.desktop_route(false, false, ScreenStorage::DmaBuf, "presentation changed");
  CHECK(facts.desktop_transport == DesktopTransport::PipeWire);
  CHECK(facts.desktop_storage == ScreenStorage::DmaBuf);
  CHECK_FALSE(facts.route_verified);
  CHECK_FALSE(facts.qualification_run);
  CHECK(facts.transport_refusal == "presentation changed");
  facts.desktop_route(false, false, ScreenStorage::SharedMemory, "modifier refused");
  CHECK(facts.desktop_storage == ScreenStorage::SharedMemory);
  CHECK(facts.transport_refusal == "modifier refused");
  facts.desktop_route(true, false, ScreenStorage::DmaBuf, {});
  CHECK(facts.route_verified);
  CHECK(facts.transport_refusal.empty());
  CHECK(facts.identity == geometry);
}

TEST_CASE("A stopped Live verification requires a physically settled selection",
          "[live][dma_capture]") {
  using namespace frameworks::gpu;
  std::stop_source graphics, cancel;
  auto run =
      std::make_shared<CaptureQualification>(CaptureGraphics{"display", graphics.get_token()});
  SECTION("Missing eligible output") {
    run->retire(1, true);
    run->finish(true);
  }
  SECTION("Withdrawal") {
    graphics.request_stop();
  }
  SECTION("Cancellation") {
    cancel.request_stop();
  }
  SECTION("Failed capture") {
    run->retire(1, false);
    run->finish(true);
  }
  SECTION("Failed Live") {
    run->retire(1, true);
    run->finish(false);
  }
  SECTION("Deadline") {
  }
  CHECK_THROWS(run->await_stop(cancel.get_token(), std::chrono::milliseconds(0)));
  CHECK_THROWS(run->result("display"));
}

TEST_CASE("Live DMA requires exact current evidence through physical retirement",
          "[live][dma_capture]") {
  using namespace frameworks::gpu;
  DmaCapability live{};
  live.state = DmaState::CheckPending;
  live.resident_bytes = kDmaSourceBytes;
  live.identity = {.route = GENERATE(DmaRoute::Usb, DmaRoute::Desktop),
                   .package = std::string(64, '1'),
                   .application = std::string(64, '2'),
                   .runtime = std::string(64, '3'),
                   .trial = "trial",
                   .boot = "boot",
                   .gpu_uuid = "gpu",
                   .pci = "pci",
                   .producer = "producer",
                   .negotiated_format = "1920x1080 60/1",
                   .topology = "local",
                   .consumers = "live",
                   .graphics_session = "current"};
  DmaEvidence evidence{.identity = live.identity,
                       .installed = true,
                       .physical_transfer = true,
                       .visible = true,
                       .final_release = true,
                       .exact_result = true,
                       .all_consumers = true};
  CHECK(evaluate_dma(live, {}, false, false).legacy_permitted);
  CHECK_FALSE(evaluate_dma(live, {}, true, false).legacy_permitted);
  CHECK(evaluate_dma(live, evidence, false, false).admitted);
  for (auto flag :
       {&DmaEvidence::physical_transfer, &DmaEvidence::visible, &DmaEvidence::final_release,
        &DmaEvidence::exact_result, &DmaEvidence::all_consumers}) {
    auto incomplete = evidence;
    incomplete.*flag = false;
    CHECK_FALSE(evaluate_dma(live, incomplete, true, false).admitted);
    CHECK_FALSE(evaluate_dma(live, incomplete, false, true).legacy_permitted);
  }
  for (auto field :
       {&DmaIdentity::application, &DmaIdentity::runtime, &DmaIdentity::package, &DmaIdentity::boot,
        &DmaIdentity::producer, &DmaIdentity::gpu_uuid, &DmaIdentity::topology,
        &DmaIdentity::negotiated_format, &DmaIdentity::consumers, &DmaIdentity::graphics_session}) {
    auto stale = evidence;
    (stale.identity.*field) += "-changed";
    CHECK(evaluate_dma(live, stale, false, false).legacy_permitted);
    CHECK_FALSE(evaluate_dma(live, stale, true, false).admitted);
    CHECK_FALSE(evaluate_dma(live, stale, false, true).legacy_permitted);
  }
  evidence.fixture_only = true;
  CHECK_FALSE(evaluate_dma(live, evidence, false, false).admitted);
  evidence.fixture_only = false;
  live.identity.graphics_session = "new";
  const auto lost = evaluate_dma(live, evidence, false, true);
  CHECK_FALSE(lost.legacy_permitted);
  CHECK(lost.capability.state == DmaState::Revoked);
}

LiveAnalysisRead read_frame(const LiveSystem& live, const VisualFrame& frame,
                            std::source_location caller = std::source_location::current()) {
  INFO("requested Live revision " << frame.revision << " at " << caller.file_name() << ':'
                                  << caller.line());
  auto read = live.ReadAnalysis(frame);
  REQUIRE(read.valid());
  return read;
}

LiveSnapshot await_snapshot(const LiveSystem& live, TestNotification& events,
                            std::function_ref<bool(const LiveSnapshot&)> matches,
                            std::chrono::seconds timeout = 2s,
                            std::source_location caller = std::source_location::current()) {
  LiveSnapshot observed;
  const bool ready = events.Wait(
      [&] {
        observed = live.snapshot();
        return matches(observed);
      },
      timeout);
  INFO("Live wait at " << caller.file_name() << ':' << caller.line() << ", actual="
                       << observed.completed_frames << ", running=" << observed.running
                       << ", cancelling=" << observed.cancellation_requested);
  REQUIRE(ready);
  return observed;
}

auto await_frame(const LiveSystem& live, TestNotification& events, std::uint64_t completed) {
  INFO("expected frames=" << completed);
  return await_snapshot(live, events,
                        [=](const auto& s) { return s.completed_frames == completed; });
}

auto await_document(LiveSystem& live, TestNotification& events, std::uint64_t completed) {
  auto snapshot = await_frame(live, events, completed);
  auto read = live.BorrowDocument(snapshot.frame);
  REQUIRE(read.valid());
  return std::pair{std::move(snapshot), std::move(read)};
}

void check_retained_raw_pixel(const VisualDocumentRead& read) {
  REQUIRE(read.valid());
  CHECK(*reinterpret_cast<const std::uint8_t*>(read.pixels.plane(0).plane().data) == 31);
}

auto await_capture_failure(const LiveSystem& live, TestNotification& events) {
  auto stopped = await_snapshot(live, events, [](const auto& s) { return !s.running; }, 12s);
  CHECK(stopped.capture.mode == LiveCaptureMode::Failed);
  return stopped;
}

void stop_and_wait(LiveSystem& live, TestNotification& events) {
  static_cast<void>(live.Stop());
  REQUIRE(events.Wait([&] { return !live.snapshot().running; }));
}

struct LiveReceiverCopyProbe final {
  static inline cudaError_t wait_status = cudaSuccess;
  static inline cudaError_t copy_status = cudaSuccess;
  static inline std::size_t waits = 0U;
  static inline std::size_t copies = 0U, semantic_bytes = 0U, clean_bytes = 0U, fail_copy = 1U;
  static inline std::size_t completions = 0U, abandonments = 0U;
  static inline media::LiveAnalysisProduct* source_product = nullptr;
  static inline std::uint8_t semantic_value = 0;

  static void Complete(void*, media::PhysicalFrameRevision) noexcept {
    ++completions;
    if (source_product)
      source_product->Reset();
  }

  static void Abandon(void*, media::PhysicalFrameRevision) noexcept { ++abandonments; }

  static media::LiveCompositeOutputLease Lease(media::LiveAnalysisProduct* product = nullptr,
                                               bool preview = false, bool transparent = false,
                                               VisualExtent extent = {4, 4}) {
    static int owner = 0;
    return media::LiveCompositeOutputLease::Create(
        &owner, &Complete, &Abandon,
        {.clean = 2,
         .clean_pitch_bytes = extent.width * 4ULL,
         .semantic = 5,
         .semantic_pitch_bytes = extent.width * 4ULL,
         .semantic_transparent = transparent,
         .width = extent.width,
         .height = extent.height,
         .ready_event = 3,
         .capture = {.preview = preview},
         .analysis = product},
        {.revision = 1, .frame = {1, 1}, .slot = 0, .ready_event = 3});
  }

  static void Reset() noexcept {
    wait_status = cudaSuccess;
    copy_status = cudaSuccess;
    waits = 0U;
    copies = clean_bytes = semantic_bytes = 0U;
    fail_copy = 1U;
    completions = abandonments = 0U;
    source_product = nullptr;
    semantic_value = 0;
  }

  static cudaError_t Wait(std::uintptr_t, std::uintptr_t) noexcept {
    ++waits;
    return wait_status;
  }

  static cudaError_t Copy(mmltk::frameworks::gpu::ImagePlaneView plane, std::uintptr_t, std::size_t,
                          std::uintptr_t) noexcept {
    ++copies;
    if (copies == fail_copy && copy_status != cudaSuccess)
      return copy_status;
    (plane.descriptor.kind == frameworks::gpu::ImagePlaneKind::Semantic ? semantic_bytes
                                                                        : clean_bytes) +=
        plane.descriptor.row_bytes() * plane.descriptor.height;
    for (std::uint32_t row = 0; row < plane.descriptor.height; ++row)
      std::memset(
          reinterpret_cast<void*>(plane.data + row * plane.descriptor.pitch_bytes),
          plane.descriptor.kind == frameworks::gpu::ImagePlaneKind::Semantic ? semantic_value : 31,
          plane.descriptor.row_bytes());
    return cudaSuccess;
  }
};

constexpr detail::LiveReceiverCopyOperations kLiveReceiverCopyProbe{
  .wait = &LiveReceiverCopyProbe::Wait,
  .copy = &LiveReceiverCopyProbe::Copy,
};

TEST_CASE(
    "Live physical capture retains charged products across history rotation and workspace reuse",
    "[live][cuda][live_retained_physical]") {
  namespace gpu = frameworks::gpu;
  namespace camera = backend::media::capture;
  namespace fixture = camera::test_support;
  const auto* attempt = std::getenv("MMLTK_QUALIFY_CAPTURE");
  if (!attempt)
    SKIP("Requires an explicitly scoped native capture qualification");
  const bool desktop =
      camera::qualification_attempt(camera::DesktopTransport::DesktopVramDma, attempt);
  const auto* selection =
      std::getenv(desktop ? "MMLTK_DESKTOP_TRANSPORT" : "MMLTK_CAPTURE_TRANSPORT");
  REQUIRE(selection);
  REQUIRE(std::string_view{selection} == attempt);
  REQUIRE(
      (desktop || camera::qualification_attempt(camera::CaptureTransport::UsbVramDma, attempt)));
  REQUIRE(testsupport::checked_cuda_device_count());
  const auto ordinal = testsupport::configured_cuda_test_device();
  INFO(testsupport::select_cuda_test_device(ordinal));
  auto* pool = gpu::DeviceDmaSession::Application().Find(ordinal);
  REQUIRE(pool);
  gpu::test_support::require_external_dma(*pool);
  auto context = pool->context();
  context.Bind();
  fixture::ScreenFixtureOptions options;
  std::unique_ptr<fixture::ScreenCaptureFixture> monitor;
  LiveCaptureStart start;
  LiveNativeConfiguration config;
  start.source = desktop ? LiveSource::Screen : LiveSource::VideoDevice;
  start.preferred_crop = {640, 640};
  start.crop_placements = {{0, 0, start.preferred_crop}};
  if (desktop) {
    CUdevice device{};
    char pci[32]{};
    REQUIRE(cuDeviceGet(&device, ordinal) == CUDA_SUCCESS);
    REQUIRE(cuDeviceGetPCIBusId(pci, sizeof(pci), device) == CUDA_SUCCESS);
    options.pattern.width = 1280;
    options.pattern.height = 720;
    options.pattern.stationary = false;
    options.pattern.select_modifier = true;
    options.pattern.render_node = fixture::monitor_render_node(pci);
    REQUIRE_FALSE(options.pattern.render_node.empty());
    monitor = std::make_unique<fixture::ScreenCaptureFixture>(options);
    config.screen_bus_address = monitor->bus_address();
    start.selection.desktop = camera::DesktopTransport::DesktopVramDma;
  } else {
    const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
    REQUIRE((path && *path));
    start.video_device_path = path;
    start.extent = {config.capture_width, config.capture_height};
    start.selection.camera = camera::CaptureTransport::UsbVramDma;
  }
  const auto check_route = [&](const auto& facts) {
    REQUIRE(facts.qualification_run);
    CHECK_FALSE(facts.route_verified);
    if (desktop) {
      REQUIRE(facts.desktop_transport == camera::DesktopTransport::DesktopVramDma);
      return;
    }
    REQUIRE(facts.transport == camera::CaptureTransport::UsbVramDma);
    REQUIRE(facts.active_hdmi);
    REQUIRE((facts.pixel_format == "BGR3" || facts.pixel_format == "NV12"));
    REQUIRE(facts.source_extent.width >= start.preferred_crop.width);
    REQUIRE(facts.source_extent.height >= start.preferred_crop.height);
    REQUIRE(facts.cadence.negotiated.numerator > 0);
    REQUIRE(facts.cadence.negotiated.denominator > 0);
    REQUIRE(facts.link.speed_mbps.value_or(0) > 0);
  };
  if (GENERATE(false, true)) {
    // Exercise the independent data-plane configuration before the normal
    // controller schedule. Keep the stopped result and one ordinary full slot.
    struct Worker {
      std::thread::id owner = std::this_thread::get_id();
      std::atomic_bool failed{};
    } worker;

    gpu::DeviceDmaPool::Lease retained, background;
    std::array<std::uint8_t, 3> expected{};
    gpu::DmaTicket previous{};
    std::uint64_t session{}, offset{};
    constexpr gpu::DmaCompletion settled{.original = true, .visible = true, .valid_payload = true};
    for (const bool restart : {false, true}) {
      if (restart && desktop) {
        monitor.reset();
        monitor = std::make_unique<fixture::ScreenCaptureFixture>(options);
        config.screen_bus_address = monitor->bus_address();
      }
      media::LiveDataPlaneConfig settings;
      settings.source = start.source;
      settings.preferred_crop = start.preferred_crop;
      settings.crop_placements = start.crop_placements;
      settings.screen_bus_address = config.screen_bus_address;
      settings.output_capacity = {1920, 1080};
      settings.capture.device_path = start.video_device_path;
      settings.capture.selection = start.selection;
      settings.capture.cuda_device_index = ordinal;
      settings.capture.width = config.capture_width;
      settings.capture.height = config.capture_height;
      settings.composite_slots = restart ? 3U : 1U;
      settings.retained_analysis_slots = restart ? 5U : 0U;
      settings.resource_worker = gpu::ResourceOwnerWorkerCapability{
        &worker, 1,
        [](const void* worker_context, std::uintptr_t) noexcept {
          return static_cast<const Worker*>(worker_context)->owner == std::this_thread::get_id();
        },
        [](const void* worker_context, std::uintptr_t) noexcept {
          const_cast<Worker*>(static_cast<const Worker*>(worker_context))->failed = true;
          return true;
        }};
      testsupport::TestNotification changed;
      media::LiveMediaDataPlane plane(settings);
      plane.set_revision_listener({&changed, &testsupport::TestNotification::Notify});
      const auto started = plane.start();
      REQUIRE(started.running());
      const testsupport::ScopedTestCleanup close([&] { static_cast<void>(plane.stop()); });
      REQUIRE(started.identity.session != session);
      session = started.identity.session;
      plane.configure_model(false, {});
      media::LiveFrameId prior{};
      for (const bool preview : {true, false}) {
        if (!preview)
          REQUIRE(plane.edit(media::CancelLiveCrop{}).ok());
        for (unsigned i = 0; i < 6; ++i) {
          media::LiveCompositeOutputLease output;
          const testsupport::ScopedTestCleanup release([&] {
            if (output)
              std::move(output).Complete();
          });
          REQUIRE(changed.Wait(
              [&] {
                const auto newest = plane.newest_revision();
                return newest && newest->frame.sequence > prior.sequence &&
                       plane.try_acquire_output(*newest, &output);
              },
              10s));
          const auto& view = output.view();
          REQUIRE(view.valid());
          // Camera start admits its worker before asynchronous USB setup. A
          // completed output proves that the physical reservation is installed.
          if (preview && !i)
            CHECK(pool->background_slots() == (restart ? 1U : desktop ? 4U : 2U));
          REQUIRE(view.capture.preview == preview);
          REQUIRE_FALSE(view.model_generation);
          REQUIRE(view.binding.read);
          REQUIRE(view.binding.read->lease.independently_charged());
          const auto& grant = view.binding.read->lease.grant();
          REQUIRE(grant.ticket != previous);
          previous = grant.ticket;
          prior = output.frame_revision().frame;
          REQUIRE(prior.session == session);
          check_route(plane.capture_facts());
          if (!restart && !preview && i == 5) {
            retained = pool->Acquire(previous);
            REQUIRE(retained);
            offset = view.clean - view.binding.read->address;
            REQUIRE(cuMemcpyDtoH(expected.data(), view.clean, expected.size()) == CUDA_SUCCESS);
            auto file = grant.request;
            file.producer = gpu::DmaProducer::File;
            file.producer_epoch = 0;
            file.alignment = 4096;
            file.key.extent = 0;
            file.key.object[0] = 1;
            file.cache = true;
            auto writer = pool->Reserve(file);
            REQUIRE(writer);
            gpu::ImageStream upload(context);
            MMLTK_REQUIRE_CUDA(cudaMemsetAsync(
                reinterpret_cast<void*>(writer.Submit().address), 0x39, file.padded_bytes,
                reinterpret_cast<cudaStream_t>(upload.native_handle())));
            upload.Synchronize();
            background = writer.PublishAndRead(settled);
          }
          if (restart) {
            CHECK(grant.ticket.slot != retained.grant().ticket.slot);
            CHECK(grant.ticket.slot != background.grant().ticket.slot);
          }
        }
      }
      REQUIRE(plane.stop().ok());
      REQUIRE_FALSE(worker.failed.load());
      REQUIRE_FALSE(pool->Latest());
      auto old = pool->Acquire(retained.grant().ticket);
      REQUIRE(old);
      std::array<std::uint8_t, 3> actual{};
      REQUIRE(cuMemcpyDtoH(actual.data(), old.Submit().address + offset, actual.size()) ==
              CUDA_SUCCESS);
      old.Complete(settled);
      CHECK(actual == expected);
    }
    std::uint8_t ordinary{};
    REQUIRE(cuMemcpyDtoH(&ordinary, background.Submit().address, 1) == CUDA_SUCCESS);
    background.Complete(settled);
    CHECK(ordinary == 0x39);
    return;
  }
  auto manual = std::make_shared<media::ManualOverlayDocumentSnapshot>();
  manual->capture_width = manual->capture_height = 640;
  auto& mark = manual->instances.emplace_back();
  mark.instance_id = "opaque marker";
  mark.mask_region = {10, 10, 12, 12};
  mark.mask.assign(144, 1);
  mark.style = media::ManualOverlayStyle{.r = 71, .g = 125, .b = 229};
  config.retained_reader_document = std::move(manual);
  gpu::test_support::VulkanWorkspaceFixture first(ordinal, 1920, 1080), second(ordinal, 1920, 1080);
  const auto admit = [&](auto& allocation) {
    auto layout = allocation.layout();
    layout.direct_sampling = true;
    auto workspace = gpu::ImageWorkspace::Create(context, layout);
    REQUIRE(workspace->QueueAllocation(allocation.Export()));
    workspace->Admit(workspace->identity(), layout.device_incarnation);
    return workspace;
  };
  const std::array workspaces{admit(first), admit(second)};
  auto ready = std::make_shared<testsupport::TestNotification>();
  auto revision = std::make_shared<std::atomic_uint64_t>();
  const auto notify = [ready, revision] {
    ++*revision;
    ready->notify();
  };
  auto runtime =
      make_native_live_runtime({.device = ordinal, .maximum_width = 1920, .maximum_height = 1080},
                               config, std::make_shared<gpu::ImageProductRevisionSequence>());
  runtime->BeginWork();
  runtime->SetOutputAvailableSink(notify);
  auto& algorithm = dynamic_cast<LiveAlgorithm&>(*runtime->model());
  algorithm.SetOutputAvailableSink(notify);
  algorithm.Start(start, {}, {});
  const testsupport::ScopedTestCleanup stop([&] { static_cast<void>(algorithm.Stop()); });
  algorithm.ConfigureModel(false, {});
  const auto until = std::chrono::steady_clock::now() + 30s;
  const auto progress = [&](auto operation) {
    while (std::chrono::steady_clock::now() < until) {
      const auto old = revision->load();
      if (operation())
        return true;
      if (!ready->Wait([&] { return revision->load() != old; },
                       std::chrono::duration_cast<std::chrono::milliseconds>(
                           until - std::chrono::steady_clock::now())))
        return false;
    }
    return false;
  };
  gpu::SystemImageRuntime::CompletedOutput retained;
  bool direct{}, shared{}, edited{}, early{}, late{}, reclaimed{};
  for (unsigned frame = 0;
       frame < 24 && !(direct && shared && edited && early && late && reclaimed); ++frame) {
    std::optional<LiveOutputGeometry> input;
    REQUIRE(progress([&] {
      input = algorithm.AcquireOutput(nullptr);
      return input.has_value();
    }));
    const auto facts = algorithm.CaptureFacts();
    REQUIRE(facts);
    check_route(*facts);
    REQUIRE(input->binding.read);
    REQUIRE(input->binding.read->lease.independently_charged());
    const auto ticket = input->binding.read->lease.grant().ticket;
    gpu::SystemImageRuntime::CompletedOutput previous;
    auto candidate = runtime->TryAcquireOutput(previous);
    REQUIRE(candidate.valid());
    media::LiveAnalysisProduct analysis;
    std::exception_ptr refusal;
    REQUIRE(algorithm.Capture(*runtime, candidate, *input, analysis, refusal, {}));
    REQUIRE_FALSE(refusal);
    input->binding = {};
    auto workspace = candidate.ObserveWorkspace().workspace;
    const bool attached = bool(workspace);
    if (!workspace)
      workspace = workspaces[frame % 2];
    runtime->FinalizeWorkspace(candidate);
    REQUIRE(progress([&] {
      runtime->CompleteWorkspaces();
      return !candidate.pending();
    }));
    auto product = runtime->CommitFinalizedOutput(std::move(candidate));
    if (retained.valid()) {
      const auto prior = retained.Observe();
      auto planes = retained.Borrow();
      REQUIRE(planes.valid());
      retained = {};
      runtime->CompleteWorkspaces();
      REQUIRE(planes.valid());
      REQUIRE(planes.plane(0).source());
      REQUIRE(prior.Lock().valid());
      planes = {};
      runtime->CompleteWorkspaces();
      CHECK_FALSE(prior.Lock().valid());
      REQUIRE(product.valid());
      reclaimed = true;
    }
    REQUIRE(progress([&] {
      runtime->CompleteWorkspaces();
      return runtime->PrepareDisplay(product.revision(), workspace);
    }));
    early |= attached;
    late |= !attached;
    auto sampled = workspace->SampledSource();
    auto pristine = product.Borrow();
    REQUIRE(pristine.valid());
    const auto* source = pristine.plane(0).source();
    REQUIRE(source);
    if (input->capture.preview) {
      REQUIRE(sampled.read);
      REQUIRE(sampled.read->lease.grant().ticket == ticket);
      direct = true;
      REQUIRE(algorithm.Edit(media::CancelLiveCrop{}, {}).ok());
      continue;
    }
    const bool modified = bool(source->preimage);
    if (sampled.read && !modified)
      continue;  // Manual worker has not published yet.
    const auto plane = sampled.read ? sampled.clean()
                                    : workspace->plane(input->extent.width, input->extent.height);
    const auto stride = sampled.read ? 3U : 4U;
    std::array<unsigned char, 4> color{};
    REQUIRE(cuMemcpyDtoH(color.data(), plane.data + 15 * plane.descriptor.pitch_bytes + 15 * stride,
                         stride) == CUDA_SUCCESS);
    const bool bgr = plane.descriptor.format == gpu::ImageFormat::Bgr8;
    REQUIRE(color[bgr ? 2 : 0] == 71);
    REQUIRE(color[1] == 125);
    REQUIRE(color[bgr ? 0 : 2] == 229);
    if (modified) {
      REQUIRE(sampled.read);
      CHECK(source->preimage->original.ticket == ticket);
      auto delayed = pool->AcquireDisplay(sampled.read->lease.grant().ticket);
      REQUIRE(delayed);
      sampled = {};
      CHECK(delayed.independently_charged());
      edited = true;
    } else {
      REQUIRE_FALSE(sampled.read);
      CHECK(color[3] == 255);
      REQUIRE(source->read);
      CHECK(source->read->lease.grant().ticket == ticket);
      shared = true;
      if (!reclaimed)
        retained = product;
    }
  }
  REQUIRE((direct && shared && edited && reclaimed));
  REQUIRE((early && late));
  REQUIRE(algorithm.Stop().retirement.ok());
}

TEST_CASE(
    "Live manual output retains pristine pixels through direct, shared and exclusive physical "
    "products",
    "[live][dma_edits][cuda]") {
  namespace gpu = frameworks::gpu;
  MMLTK_SKIP_IF_NO_CUDA();
  enum class Treatment {
    Direct,
    Shared,
    Exclusive
  };
  const auto treatment = GENERATE(Treatment::Direct, Treatment::Shared, Treatment::Exclusive);
  const auto order = GENERATE(gpu::SourceChannels::Bgr, gpu::SourceChannels::Rgb);
  using Charge = gpu::SliceObservation::Event;

  struct Cost {
    std::uint64_t imports{}, pins{}, wait{}, hold{}, observer{}, pressure{}, callback{},
        admissions{}, live{}, peak{}, peak_slots{};
    std::array<std::uint64_t, gpu::kDmaSlots> slots{};
  };

  static std::mutex cost_mutex;
  auto cost = std::make_shared<Cost>();
  const auto snapshot = [&] {
    std::lock_guard lock(cost_mutex);
    return *cost;
  };
  gpu::DeviceDmaSession devices;
  auto* owner = devices.Find(0);
  REQUIRE(owner);
  auto context = owner->context();
  context.Bind();
  auto mapping = owner->ImportContext(
      context,
      {cost, [](void* data, Charge event, const gpu::DmaGrant* grant,
                std::chrono::nanoseconds delay) noexcept {
         std::lock_guard lock(cost_mutex);
         auto& c = *static_cast<Cost*>(data);
         if (event == Charge::ContextImported)
           ++c.imports;
         if (event == Charge::GdrPinned)
           ++c.pins;
         if (event == Charge::AdmissionWait)
           c.wait += delay.count();
         if (event == Charge::AdmissionHold)
           c.hold += delay.count();
         if (event == Charge::ObserverDelay)
           c.observer += delay.count();
         if (event == Charge::GroupPressure)
           ++c.pressure;
         if (event == Charge::CallbackPressure)
           ++c.callback;
         if (event == Charge::Acquired)
           ++c.admissions;
         if (event == Charge::Resident && grant->request.producer == gpu::DmaProducer::Cuda) {
           c.live += grant->request.padded_bytes;
           c.slots[grant->ticket.slot] += grant->request.padded_bytes;
           c.peak = std::max(c.peak, c.live);
           c.peak_slots =
               std::max(c.peak_slots, static_cast<std::uint64_t>(std::ranges::count_if(
                                          c.slots, [](auto used) { return used != 0; })));
         }
       }});
  auto* pool = mapping.get();
  context.Bind();
  const bool desktop = GENERATE(false, true);
  auto capture = pool->ReserveCapture(9U, desktop ? 5U : 3U, desktop ? 1U : 2U);
  const auto epoch = pool->BeginProducer();
  testsupport::ScopedTestCleanup stop([&] { static_cast<void>(pool->WithdrawProducer(epoch)); });
  constexpr unsigned width = 432, height = 432, row = 3 * width, bytes = row * height;
  const gpu::DmaRequest request{
    .key = {.generation = 7, .sample = 1, .useful_bytes = bytes},
    .view = {{gpu::SourceLayout::Packed, order, gpu::SourceElement::U8, width, height, row},
             0,
             bytes},
    .padded_bytes = gpu::kDmaSlotBytes,
    .producer = gpu::DmaProducer::Cuda,
    .producer_epoch = epoch};
  static std::array<std::atomic_uint64_t, 4> writes{};

  struct Operation {
    cudaEvent_t begin{}, end{};
    std::atomic<unsigned> count{};
    std::atomic<bool> failed{};
  };

  static std::array<Operation, 4> operations{};
  testsupport::ScopedTestCleanup release_events([&] {
    for (auto& op : operations) {
      if (op.begin)
        static_cast<void>(cudaEventDestroy(op.begin));
      if (op.end)
        static_cast<void>(cudaEventDestroy(op.end));
      op.begin = op.end = nullptr;
    }
  });
  gpu::test_support::VulkanWorkspaceFixture allocation(0, width, height);
  auto layout = allocation.layout();
  layout.direct_sampling = true;
  auto workspace = allocation.Admit(context, layout);
  gpu::ImageProductPool products(context, gpu::ImageProductLayout::CleanAndSemantic, 2);
  gpu::ImageStream stream(context);
  auto event = context.CreateEvent();
  cudaEvent_t start{}, end{};
  testsupport::ScopedTestCleanup destroy([&] {
    context.DestroyEvent(event);
    if (start)
      static_cast<void>(cudaEventDestroy(start));
    if (end)
      static_cast<void>(cudaEventDestroy(end));
  });
  const auto* cost_setting = std::getenv("MMLTK_CAPTURE_ROUTE_COST");
  const bool report = cost_setting && std::string_view(cost_setting) == "1";
  if (report) {
    MMLTK_REQUIRE_CUDA(cudaEventCreate(&start));
    MMLTK_REQUIRE_CUDA(cudaEventCreate(&end));
  }
  using Layer = std::array<std::uint32_t, width * height>;
  auto layer = std::shared_ptr<Layer>(testsupport::allocate_cuda_test_object<Layer>());
  const auto queue = reinterpret_cast<cudaStream_t>(stream.native_handle());
  const auto workspace_identity = workspace->identity();
  if (report)
    for (auto& op : operations) {
      MMLTK_REQUIRE_CUDA(cudaEventCreate(&op.begin));
      MMLTK_REQUIRE_CUDA(cudaEventCreate(&op.end));
    }
  const auto trials = report ? 21U : 1U;
  std::size_t peak_bytes{};
  for (unsigned trial = 1; trial <= trials; ++trial) {
    for (auto& count : writes)
      count.store(0);
    for (auto& op : operations) {
      op.failed = false;
      op.count = 0;
    }
    const auto before = snapshot();
    const auto prior_storage = products.StorageFootprint();
    auto write = pool->Reserve(request);
    REQUIRE(write);
    const auto address = write.Submit().address;
    REQUIRE(cuMemsetD8(address, 37, bytes) == CUDA_SUCCESS);
    REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);

    struct Raw {
      gpu::DmaImageRead lease;
      media::DeviceFrameView view;
    };

    auto raw = std::make_shared<Raw>();
    raw->lease = {pool,
                  write.PublishAndRead({.original = true, .visible = true, .valid_payload = true}),
                  address};
    const auto ticket = raw->lease.lease.grant().ticket;
    media::DeviceFrameMetadata facts{
      .frame = {1, 1},
      .capture_sequence = 1,
      .capture_identity = {1, 1},
      .clean_order = order,
      .requested_order = gpu::SourceChannels::Rgb,
      .region = {0, 0, width, height},
      .capture = {
        .identity = {1, 1}, .source_extent = {width, height}, .sampled = {0, 0, width, height}}};
    raw->view =
        facts.View(0, address, row, {width, height}, bytes, reinterpret_cast<cudaEvent_t>(event),
                   reinterpret_cast<cudaStream_t>(stream.native_handle()));
    raw->view.source = &raw->lease;
    media::DeviceFrameLease history{raw, &raw->view};
    raw.reset();
    auto binding = media::LiveInstanceDrawing::RetainSource(history);
    CHECK(binding.clean().descriptor.stored_component(0) ==
          (order == gpu::SourceChannels::Rgb ? 0U : 2U));
    binding.observe_transfer = [](gpu::ImagePixelTransfer operation, std::size_t size,
                                  std::uint32_t rows, std::uintptr_t issuing_stream,
                                  bool begin) noexcept {
      const auto index = static_cast<unsigned>(operation);
      auto& op = operations[index];
      if (op.begin &&
          cudaEventRecord(begin ? op.begin : op.end,
                          reinterpret_cast<cudaStream_t>(issuing_stream)) != cudaSuccess)
        op.failed = true;
      if (!begin) {
        writes[index] += size * rows;
        ++op.count;
      }
    };
    REQUIRE(cuMemsetD32Async(reinterpret_cast<CUdeviceptr>(layer.get()),
                             treatment == Treatment::Direct ? 0 : 0xff335577U, width * height,
                             reinterpret_cast<CUstream>(stream.native_handle())) == CUDA_SUCCESS);
    stream.Record(event);
    binding.layer = layer;
    binding.semantic = {
      reinterpret_cast<CUdeviceptr>(layer.get()),
      {gpu::ImagePlaneKind::Semantic, gpu::ImageFormat::Rgba8, width, height, 4 * width},
      {gpu::next_image_allocation_identity(), width, height}};
    media::LiveAnalysisProduct analysis;
    LiveReceiverCopyProbe::Reset();
    auto output = media::LiveCompositeOutputLease::Create(
        pool, &LiveReceiverCopyProbe::Complete, &LiveReceiverCopyProbe::Abandon,
        {.clean = address,
         .clean_pitch_bytes = row,
         .semantic = binding.semantic.data,
         .semantic_pitch_bytes = width * 4U,
         .semantic_transparent = treatment == Treatment::Direct,
         .width = width,
         .height = height,
         .ready_event = event,
         .capture = facts.capture,
         .binding = std::move(binding)},
        {.revision = 1, .frame = facts.frame, .ready_event = event});
    REQUIRE(output);
    if (!report) {
      const auto& retained = output.view().binding;
      const detail::LiveReceiverCopyOperations probe{
        &LiveReceiverCopyProbe::Wait,
        [](gpu::ImagePlaneView, std::uintptr_t, std::size_t, std::uintptr_t) noexcept {
          ++LiveReceiverCopyProbe::copies;
          return cudaErrorInvalidValue;
        }};
      const auto receive = [&](auto clean, auto semantic) {
        return detail::copy_live_receiver_frame(clean, semantic, output, analysis,
                                                stream.native_handle(), probe, false);
      };
      analysis.Reset({9, 7});
      for (const bool first : {false, true}) {
        auto clean = retained.clean();
        auto semantic = retained.semantic;
        auto& plane = first ? clean : semantic;
        ++plane.allocation.identity;
        CHECK(receive(clean, semantic) == cudaErrorInvalidValue);
        --plane.allocation.identity;
        ++plane.data;
        CHECK(receive(clean, semantic) == cudaErrorInvalidValue);
        --plane.data;
        --plane.descriptor.width;
        CHECK(receive(clean, semantic) == cudaErrorInvalidValue);
      }
      CHECK(analysis.frame() == media::LiveFrameId{9, 7});
      CHECK(LiveReceiverCopyProbe::waits == 0U);
      CHECK(receive(retained.clean(), retained.semantic) == cudaSuccess);
      CHECK(LiveReceiverCopyProbe::waits == 1U);
      CHECK(LiveReceiverCopyProbe::copies == 0U);
      CHECK(LiveReceiverCopyProbe::completions == 0U);
    }
    const auto begin = std::chrono::steady_clock::now();
    if (report)
      MMLTK_REQUIRE_CUDA(cudaEventRecord(start, queue));
    auto candidate = products.Acquire();
    candidate.BindSource(output.view().binding);
    gpu::ImagePlaneView overlay;
    products.PublishRetained(
        stream, candidate, width, height, trial, [&](auto clean, auto semantic, auto copy_stream) {
          CHECK(clean.data == address);
          overlay = semantic;
          REQUIRE(detail::copy_live_receiver_frame(clean, semantic, output, analysis, copy_stream,
                                                   detail::native_live_receiver_copy_operations(),
                                                   false) == cudaSuccess);
        });
    if (output.view().semantic_transparent)
      candidate.RememberTransparentSemantic(overlay);
    std::move(output).Complete();
    REQUIRE(LiveReceiverCopyProbe::completions == 1);
    if (treatment != Treatment::Shared)
      history.reset();
    auto product = products.Commit(std::move(candidate));
    const auto reject = [](auto, auto, auto, auto, auto) {
      FAIL("unexpected RGBA receiver");
    };
    if (!products.PrepareDisplay(stream, trial, workspace, reject)) {
      auto settled = products.SettleWorkspaces();
      REQUIRE(settled.completion_reached);
      REQUIRE_FALSE(settled.failure);
      REQUIRE(products.PrepareDisplay(stream, trial, workspace, reject));
    }
    {
      std::lock_guard lock(cost_mutex);
      cost->slots = {};
      cost->live = 0;
    }
    pool->ObserveResidency();
    const auto footprint = products.StorageFootprint();
    peak_bytes = std::max(peak_bytes, footprint.device_bytes);
    auto sampled = workspace->SampledSource();
    const auto aliases = sampled.read.use_count();
    CHECK(sampled.typed() == (treatment != Treatment::Shared));
    auto clean = product.Borrow();
    REQUIRE(clean.valid());
    CHECK(bool(clean.plane(0).source()->preimage) == (treatment == Treatment::Exclusive));
    const auto read = [](CUdeviceptr ptr) {
      std::array<std::uint8_t, 3> pixel{};
      REQUIRE(cuMemcpyDtoH(pixel.data(), ptr, 3) == CUDA_SUCCESS);
      return pixel;
    };
    const std::array<std::uint8_t, 3> pristine{37, 37, 37}, rgb{119, 85, 51}, bgr{51, 85, 119};
    CHECK(read(clean.plane(0).plane().data) == pristine);
    if (treatment == Treatment::Shared)
      CHECK(read(workspace->plane(width, height).data) == rgb);
    if (treatment == Treatment::Exclusive) {
      CHECK(read(address) == (order == gpu::SourceChannels::Rgb ? rgb : bgr));
      auto original = pool->Latest();
      REQUIRE(original);
      CHECK(original.grant().provenance == ticket);
      original = {};
      clean = {};
      products.CancelEdits();
      CHECK(read(address) != pristine);
      auto delayed = pool->AcquireDisplay(sampled.read->lease.grant().ticket);
      REQUIRE(delayed);
      sampled = {};
      products.CompleteWorkspaces();
      CHECK(read(address) != pristine);
      delayed = {};
      gpu::test_support::wait_for_restored_slot(*pool, ticket);
      CHECK(read(address) == pristine);
    } else
      CHECK(read(address) == pristine);
    const bool edited = treatment == Treatment::Exclusive;
    CHECK(writes[0] == (edited ? bytes : 0U));
    CHECK(writes[1] == (edited ? bytes : 0U));
    CHECK(writes[2] == (edited ? bytes : 0U));
    CHECK(writes[3] == (treatment == Treatment::Shared ? 4UL * width * height : 0U));
    CHECK(workspace->identity() == workspace_identity);
    if (report) {
      MMLTK_REQUIRE_CUDA(cudaEventRecord(end, queue));
      MMLTK_REQUIRE_CUDA(cudaEventSynchronize(end));
      float elapsed{};
      MMLTK_REQUIRE_CUDA(cudaEventElapsedTime(&elapsed, start, end));
      const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - begin)
                          .count();
      nlohmann::json timings;
      constexpr std::array names{"snapshot", "restore", "in_place", "final_output"};
      for (unsigned i = 0; i < operations.size(); ++i) {
        auto& op = operations[i];
        const auto count = op.count.load();
        auto& measure = timings[names[i]];
        const auto written_bytes = writes[i].load();
        const auto read_bytes = i < 2 ? written_bytes : count * (bytes + 4UL * width * height);
        measure = {{"launches", count},
                   {"read_bytes", read_bytes},
                   {"write_bytes", written_bytes},
                   {"issuing_stream_ms", nullptr}};
        if (count == 1 && !op.failed) {
          MMLTK_REQUIRE_CUDA(cudaEventQuery(op.end));
          float ms{};
          if (cudaEventElapsedTime(&ms, op.begin, op.end) == cudaSuccess)
            measure["issuing_stream_ms"] = ms;
        }
      }
      const auto after = snapshot();
      std::cout << nlohmann::json{{"benchmark", "live_receiver_gpu"},
                                  {"operations", timings},
                                  {"route", edited                           ? "exclusive_edit"
                                            : treatment == Treatment::Shared ? "final_output"
                                                                             : "direct_sample"},
                                  {"trial", trial},
                                  {"warm", trial > 2},
                                  {"width", width},
                                  {"height", height},
                                  {"bgr", order == gpu::SourceChannels::Bgr},
                                  {"snapshot_bytes", writes[0].load()},
                                  {"restored_bytes", writes[1].load()},
                                  {"edited_bytes", writes[2].load()},
                                  {"output_written_bytes", writes[3].load()},
                                  {"gpu_event_interval_including_host_checks_ms", elapsed},
                                  {"receiver_through_check_ns", ns},
                                  {"useful_bytes", bytes},
                                  {"useful_bytes_per_second",
                                   ns > 0 ? nlohmann::json(bytes * 1e9 / static_cast<double>(ns))
                                          : nlohmann::json(nullptr)},
                                  {"physical_presentation_ns", nullptr},
                                  {"workspace", workspace_identity},
                                  {"workspace_bytes", workspace->allocation_bytes()},
                                  {"source_slot", ticket.slot},
                                  {"source_generation", ticket.generation},
                                  {"source_aliases", aliases},
                                  {"occupied_bytes_by_slot", after.slots},
                                  {"source_pool_admissions", after.admissions - before.admissions},
                                  {"pool_peak_bytes", after.peak},
                                  {"peak_slots", after.peak_slots},
                                  {"product_peak_bytes", peak_bytes},
                                  {"preimage_reserved_bytes", footprint.preimage_reserved_bytes},
                                  {"patch_resident_bytes", footprint.patch_resident_bytes},
                                  {"product_pinned_bytes", footprint.pinned_bytes},
                                  {"context_imports", after.imports},
                                  {"new_context_imports", after.imports - before.imports},
                                  {"new_pins", after.pins - before.pins},
                                  {"device_bytes_growth",
                                   footprint.device_bytes - std::min(footprint.device_bytes,
                                                                     prior_storage.device_bytes)},
                                  {"callback_pressure", after.callback - before.callback},
                                  {"admission_pressure", after.pressure - before.pressure},
                                  {"admission_hold_ns", after.hold - before.hold},
                                  {"admission_observer_ns", after.observer - before.observer},
                                  {"admission_wait_ns", after.wait - before.wait}}
                       .dump()
                << '\n';
    }
  }
}

struct ReceiverCopyFixture final : CameraTestAlgorithm {
  std::shared_ptr<FakeImageBackend> backend = std::make_shared<FakeImageBackend>();
  frameworks::gpu::SystemImageRuntime runtime{
    {.device = 0,
     .backend = backend,
     .output_layout = frameworks::gpu::ImageProductLayout::CleanAndSemantic,
     .output_buffer_count = 2}};
  media::LiveCompositeOutputLease lease;
  std::exception_ptr draw_failure, settlement_failure;
  bool draw_skeleton = false;

  void SetOutputAvailableSink(std::function<void()>) override {}

  LiveStopResult CloseCapture() noexcept override { return {}; }

  bool EnqueueCapture(frameworks::gpu::ImagePlaneView target,
                      frameworks::gpu::ImagePlaneView semantic, std::uintptr_t stream,
                      media::LiveCompositeOutputLease& read, media::LiveAnalysisProduct& analysis,
                      std::stop_token, bool semantic_already_transparent) override {
    read = std::move(lease);
    if (settlement_failure)
      backend->SetStreamSettlement(stream, {.failure = settlement_failure});
    auto status =
        detail::copy_live_receiver_frame(target, semantic, read, analysis, stream,
                                         kLiveReceiverCopyProbe, semantic_already_transparent);
    if (status == cudaErrorMemoryAllocation)
      throw std::bad_alloc{};
    frameworks::gpu::ensure_cuda_ok(status, "receiver probe");
    return true;
  }

  bool RenderAnalysis(frameworks::gpu::ImagePlaneView semantic, std::uintptr_t,
                      const media::LiveAnalysisProduct&, media::LiveDisplaySettings) override {
    CHECK(LiveReceiverCopyProbe::completions == 0);
    if (draw_failure)
      std::rethrow_exception(draw_failure);
    if (draw_skeleton)
      *reinterpret_cast<std::uint8_t*>(semantic.data) = 127;
    return draw_skeleton;
  }

  std::exception_ptr Receive(media::LiveAnalysisProduct& analysis, bool preview = false,
                             VisualExtent extent = {4, 4}) {
    auto candidate = runtime.AcquireOutput();
    std::exception_ptr refusal;
    if (!Capture(runtime, candidate, {.extent = extent, .capture = {.preview = preview}}, analysis,
                 refusal, {}))
      throw std::runtime_error("receiver probe cancelled");
    if (!refusal)
      static_cast<void>(runtime.CommitFinalizedOutput(std::move(candidate)));
    return refusal;
  }
};

TEST_CASE("Live receiver completes image and semantic copies before releasing the media lease") {
  LiveReceiverCopyProbe::Reset();
  LiveAnalysisFixture fixture;
  media::LiveAnalysisProduct source, destination;
  fixture.Deliver(source, {1, 1});
  LiveReceiverCopyProbe::source_product = &source;
  ReceiverCopyFixture receiver;
  receiver.lease = LiveReceiverCopyProbe::Lease(&source);
  receiver.Receive(destination);
  CHECK(LiveReceiverCopyProbe::waits == 1);
  CHECK(LiveReceiverCopyProbe::copies == 2);
  CHECK(receiver.backend->synchronized == 1);
  CHECK(LiveReceiverCopyProbe::completions == 1);
  CHECK_FALSE(receiver.lease);
  CHECK_FALSE(source.ready());
  REQUIRE(destination.ready());
  CHECK(destination.frame() == media::LiveFrameId{1, 1});
  REQUIRE(destination.regions().size() == 1);
  CHECK(destination.regions()[0].keypoints[0].covariance_xy == -.5F);
  CHECK(destination.regions()[0].class_catalog == fixture.catalog);
  LiveReceiverCopyProbe::source_product = nullptr;
  for (const bool preview : {false, true}) {
    LiveReceiverCopyProbe::Reset();
    receiver.lease = LiveReceiverCopyProbe::Lease(nullptr, preview);
    receiver.Receive(destination, preview);
    CHECK(destination.ready() == !preview);
    CHECK_FALSE(destination.analyzed());
    CHECK(destination.regions().empty());
    CHECK_FALSE(destination.completion());
    CHECK_FALSE(destination.decisions());
  }
}

TEST_CASE("Live receiver reuses only a settled transparent physical extent") {
  ReceiverCopyFixture receiver;
  media::LiveAnalysisProduct analysis;
  const auto receive = [&](VisualExtent extent, bool transparent, bool skeleton,
                           std::size_t expected_copies) {
    LiveReceiverCopyProbe::Reset();
    LiveReceiverCopyProbe::semantic_value = transparent ? 0 : 201;
    receiver.draw_skeleton = skeleton;
    receiver.lease = LiveReceiverCopyProbe::Lease(nullptr, false, transparent, extent);
    REQUIRE_FALSE(receiver.Receive(analysis, false, extent));
    CHECK(LiveReceiverCopyProbe::copies == expected_copies);
    CHECK(LiveReceiverCopyProbe::clean_bytes == extent.width * extent.height * 4U);
    CHECK(LiveReceiverCopyProbe::semantic_bytes ==
          (expected_copies - 1U) * extent.width * extent.height * 4U);
    CHECK(LiveReceiverCopyProbe::completions == 1);
    const auto image = receiver.runtime.Completed().Borrow();
    REQUIRE(image.valid());
    const auto semantic = image.plane(1).plane();
    for (std::uint32_t row = 0; row < extent.height; ++row) {
      const auto* bytes = reinterpret_cast<const std::uint8_t*>(
          semantic.data + row * semantic.descriptor.pitch_bytes);
      for (std::size_t x = 0; x < semantic.descriptor.row_bytes(); ++x)
        REQUIRE(bytes[x] ==
                (skeleton && row == 0 && x == 0 ? 127 : LiveReceiverCopyProbe::semantic_value));
    }
  };
  const auto check_transparent_reuse = [&](VisualExtent extent) {
    for (std::size_t copies : {2U, 1U})
      for (unsigned slot = 0; slot < 2; ++slot)
        receive(extent, true, false, copies);
  };
  check_transparent_reuse({4, 4});
  receive({4, 4}, false, false, 2);
  receive({4, 4}, true, true, 1);
  for (unsigned slot = 0; slot < 2; ++slot)
    receive({2, 2}, true, false, 2);
  check_transparent_reuse({4, 4});
}

TEST_CASE("Live receiver failures settle prior reads or retain terminal media custody") {
  enum class Fault {
    Wait,
    FirstCopy,
    SecondCopy,
    Draw,
    Settlement,
    InvalidDraw,
    InvalidDrawAndSettlement
  };
  const auto fault =
      GENERATE(Fault::Wait, Fault::FirstCopy, Fault::SecondCopy, Fault::Draw, Fault::Settlement,
               Fault::InvalidDraw, Fault::InvalidDrawAndSettlement);
  ReceiverCopyFixture receiver;
  media::LiveAnalysisProduct destination;
  LiveReceiverCopyProbe::Reset();
  receiver.lease = LiveReceiverCopyProbe::Lease();
  receiver.Receive(destination);
  const auto retained = receiver.runtime.Completed();
  const auto before = receiver.backend->synchronized.load();
  LiveReceiverCopyProbe::Reset();
  receiver.lease = LiveReceiverCopyProbe::Lease();
  if (fault == Fault::Draw)
    receiver.draw_failure = std::make_exception_ptr(std::runtime_error("receiver draw failed"));
  if (fault == Fault::InvalidDraw || fault == Fault::InvalidDrawAndSettlement)
    receiver.draw_failure = std::make_exception_ptr(std::invalid_argument("invalid skeleton"));
  if (fault == Fault::Settlement || fault == Fault::InvalidDrawAndSettlement)
    receiver.settlement_failure =
        std::make_exception_ptr(std::domain_error("receiver settlement failed"));
  if (fault == Fault::Wait)
    LiveReceiverCopyProbe::wait_status = cudaErrorLaunchFailure;
  if (fault == Fault::FirstCopy || fault == Fault::SecondCopy) {
    LiveReceiverCopyProbe::copy_status = cudaErrorLaunchFailure;
    LiveReceiverCopyProbe::fail_copy = fault == Fault::FirstCopy ? 1 : 2;
  }
  destination.Reset({8, 9});
  if (fault == Fault::InvalidDraw) {
    CHECK(receiver.Receive(destination) == receiver.draw_failure);
  } else if (fault == Fault::InvalidDrawAndSettlement) {
    try {
      receiver.Receive(destination);
      FAIL("The unsettled submission returned");
    } catch (const frameworks::gpu::ImageStreamExecutionFailure& failure) {
      REQUIRE(failure.primary());
      try {
        std::rethrow_exception(failure.primary());
      } catch (const frameworks::gpu::ImageFailure& causes) {
        CHECK(causes.primary() == receiver.draw_failure);
        CHECK(frameworks::gpu::find_image_failure<std::domain_error>(causes.secondary()) ==
              receiver.settlement_failure);
      }
    }
  } else {
    CHECK_THROWS(receiver.Receive(destination));
  }
  CHECK(LiveReceiverCopyProbe::copies == (fault == Fault::Wait        ? 0
                                          : fault == Fault::FirstCopy ? 1
                                                                      : 2));
  CHECK(receiver.backend->synchronized > before);
  CHECK(LiveReceiverCopyProbe::completions == (receiver.settlement_failure ? 0 : 1));
  CHECK(LiveReceiverCopyProbe::abandonments == (receiver.settlement_failure ? 1 : 0));
  if (fault == Fault::Wait || fault == Fault::FirstCopy || fault == Fault::SecondCopy)
    CHECK(destination.frame() == media::LiveFrameId{8, 9});
  CHECK(receiver.runtime.Completed().revision() == retained.revision());
}

TEST_CASE("Live receiver semantic allocation failure releases only after settled pixels") {
  LiveReceiverCopyProbe::Reset();
  LiveAnalysisFixture fixture;
  media::LiveAnalysisProduct source;
  fixture.Deliver(source, {1, 1});
  media::LiveAnalysisProduct destination{
    media::LiveAnalysisProduct::Storage::Host,
    [](std::size_t, media::LiveAnalysisProduct::Storage) -> std::shared_ptr<void> {
      throw std::bad_alloc{};
    }};
  destination.Reset({8, 9});
  ReceiverCopyFixture receiver;
  receiver.lease = LiveReceiverCopyProbe::Lease(&source);
  CHECK_THROWS_AS(receiver.Receive(destination), std::bad_alloc);
  CHECK(receiver.backend->synchronized == 1);
  CHECK(LiveReceiverCopyProbe::completions == 1);
  CHECK(destination.frame() == media::LiveFrameId{8, 9});
  CHECK_FALSE(receiver.lease);
}

struct ControlledLiveCapture final {
  TestNotification changed;
  std::mutex mutex;
  std::function<void()> wake;
  std::atomic_bool available{false};
  std::atomic_size_t acquisitions{0U}, captures{0U};
  bool result = true;
  std::function<void()> after_capture;
  std::string started_path;
  std::optional<bool> started_qualification;
  backend::media::capture::CaptureSelection started_selection{};
  VisualExtent started_crop{};
  std::function<void(std::shared_ptr<const LiveAnalysisConfiguration>, std::stop_token)> on_start;
  std::function<void(std::shared_ptr<const LiveAnalysisConfiguration>)> on_replace;
  std::function<void(LiveCaptureFacts&)> observe_capture;
  std::atomic_uint rate_sets{};
  std::atomic<backend::media::capture::SourceRate> applied_rate{};
  std::atomic_bool model_failed{false};
  std::atomic_uint64_t ready_generation{};
  std::atomic<std::shared_ptr<media::LiveSourceProgress>> progress{
    std::make_shared<media::LiveSourceProgress>()};
  bool prepare_model{};
  std::optional<backend::media::capture::SourceArrival> offered_arrival, offered_pair;
  std::uint64_t offered_produced_ns{};
  std::atomic<testsupport::TestGate*> committing{};
  backend::media::capture::SourceArrival arrival{}, paired_arrival{};
  backend::ml::runtime::AnalysisCatalog catalog;
  std::atomic_size_t stops{0};
  std::function<void()> on_stop;
  mmltk::backend::media::capture::Status stop_status = mmltk::backend::media::capture::Status::Ok();
  std::function<void(media::LiveAnalysisProduct&, std::uint64_t)> fill_analysis;
  std::function<void(frameworks::gpu::ImagePlaneView)> fill_clean;

  void Offer() {
    std::function<void()> notify;
    {
      std::scoped_lock lock(mutex);
      available.store(true, std::memory_order_release);
      notify = wake;
    }
    if (notify)
      notify();
  }
};

// The controller installs a real model receipt even where the test supplies
// the pixels and annotations through its own image backend.
services::SettingsLocation controlled_model_settings(
    const std::filesystem::path& root, ControlledLiveCapture& state,
    std::shared_ptr<const backend::data::catalog::ClassCatalog> catalog =
        LiveAnalysisFixture::MakeCatalog()) {
  auto draft = contracts::default_gui_settings_state();
  auto& live = draft.workflows.live;
  live.enable_model = true;
  live.model_source = contracts::ModelSelectionSource::Custom;
  live.model_input = contracts::ModelArtifactInputKind::Onnx;
  live.engine = backend::models::rfdetr::InferenceArtifactKind::Onnx;
  live.request.onnx_path = root / "controller.onnx";
  live.request.resolution = 8;
  live.request.device_id = 0;
  backend::models::rfdetr::test_support::write_prediction_model(live.request.onnx_path);
  state.catalog = {std::move(catalog), backend::data::catalog::ClassReferenceDomain::Foreground, 2};
  state.prepare_model = true;
  state.ready_generation = 1;
  return test_support::install_settings(root, draft);
}

struct ControllerModel final {
  testsupport::ScopedTempDir directory{"live-controller-model"};
  SettingsSystem settings{{}, {{.ordinal = 0, .name = "Test GPU"}}};
  ModelSystem model{settings, [] { return std::make_unique<ArtifactModelRuntime>(); }};

  explicit ControllerModel(ControlledLiveCapture& state,
                           std::shared_ptr<const backend::data::catalog::ClassCatalog> catalog) {
    REQUIRE(settings.Load(controlled_model_settings(directory.path(), state, std::move(catalog)))
                .applied());
  }
};

void place_live_joints(LiveAnalysisFixture& input,
                       const backend::ml::runtime::AnalysisRegion& region) {
  for (auto& joint : input.joints) {
    joint.x += static_cast<float>(region.x);
    joint.y += static_cast<float>(region.y);
  }
}

void start_camera_frame(LiveSystem& live, ControlledLiveCapture& state, VisualExtent extent) {
  static_cast<void>(
      live.Start({.source = LiveSource::VideoDevice, .extent = extent, .rate_cap = {240, 1}}));
  // A stopped synthetic source must not wake the prior receiver before Start
  // admits the new device. Native capture starts its producer in OpenCapture.
  state.Offer();
}

class ControlledLiveAlgorithm : public CameraTestAlgorithm {
public:
  void SetRateCap(backend::media::capture::SourceRate cap) override {
    state_->applied_rate = cap;
    ++state_->rate_sets;
  }

  void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration> next) override {
    if (state_->prepare_model) {
      configuration_ = next;
      PrepareGeneration();
    }
    if (state_->on_replace)
      state_->on_replace(std::move(next));
  }

  void ConfigurePolicy(std::shared_ptr<const LivePolicyRead> policy,
                       media::LiveViewRequest) override {
    policy_ = std::move(policy);
  }

  void ConfigureModel(bool, media::LiveDisplaySettings display, bool) override {
    display_ = display;
  }

  LiveModelState ModelState() const override {
    if (state_->model_failed)
      return {LiveModelPhase::Failed, "provider admission failed"};
    const auto generation = state_->ready_generation.load();
    auto model = generation ? LiveModelState{.phase = LiveModelPhase::Ready,
                                             .generation = generation,
                                             .catalog = state_->catalog,
                                             .progress = state_->progress.load()}
                            : LiveModelState{};
    if (generation)
      model.slots[0] = {.phase = LiveModelPhase::Ready, .catalog = state_->catalog};
    if (auto* gate = state_->committing.exchange(nullptr))
      gate->ArriveAndWait();
    return model;
  }

  std::optional<LiveCaptureFacts> CaptureFacts() const override {
    auto facts = CameraTestAlgorithm::CaptureFacts();
    if (facts && state_->prepare_model) {
      facts->identity = {1, 1};
      facts->source_extent = extent_;
      facts->committed = {0, 0, extent_.width, extent_.height};
    }
    std::function<void(LiveCaptureFacts&)> observe;
    {
      std::scoped_lock lock(state_->mutex);
      observe = state_->observe_capture;
    }
    if (facts && observe)
      observe(*facts);
    return facts;
  }

  explicit ControlledLiveAlgorithm(std::shared_ptr<ControlledLiveCapture> state)
      : state_(std::move(state)) {}

  void OpenCapture(const LiveCaptureStart& request,
                   std::shared_ptr<const LiveAnalysisConfiguration> configuration,
                   std::stop_token stop) override {
    CameraTestAlgorithm::OpenCapture(request, configuration, stop);
    extent_ = request.extent;
    state_->started_path = request.video_device_path;
    state_->started_qualification = static_cast<bool>(request.qualification);
    state_->started_selection = request.selection;
    state_->started_crop = request.preferred_crop;
    if (state_->on_start)
      state_->on_start(std::move(configuration), stop);
  }

  void SetOutputAvailableSink(std::function<void()> wake) override {
    std::scoped_lock lock(state_->mutex);
    state_->wake = std::move(wake);
  }

  std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed_screen_frame) override {
    ++state_->acquisitions;
    const bool ready = state_->available.exchange(false, std::memory_order_acq_rel);
    state_->changed.notify();
    auto output = ready ? CameraTestAlgorithm::AcquireOutput(observed_screen_frame) : std::nullopt;
    if (output && !state_->model_failed) {
      output->model_generation = state_->ready_generation.load();
      if (output->model_generation) {
        if (configuration_ && prepared_ != output->model_generation)
          PrepareGeneration();
        const auto ordinal = state_->captures.load() + 1;
        state_->arrival =
            state_->offered_arrival.value_or(backend::media::capture::SourceArrival{1, ordinal});
        state_->paired_arrival = state_->offered_pair.value_or(state_->arrival);
        if (auto progress = state_->progress.load()) {
          progress->install(output->model_generation);
          progress->arrived(state_->arrival);
        }
        output->arrival = state_->arrival;
        output->produced_ns = state_->offered_produced_ns;
        output->display = display_;
        if (state_->prepare_model) {
          const auto facts = CaptureFacts().value();
          output->capture = {facts.source, facts.identity, facts.source_extent, facts.committed};
          output->capture.crop_regions.assign_range(facts.regions);
          geometry_ = output->capture;
          generation_ = output->model_generation;
        }
      }
    }
    return output;
  }

  bool EnqueueCapture(mmltk::frameworks::gpu::ImagePlaneView target,
                      mmltk::frameworks::gpu::ImagePlaneView semantic, std::uintptr_t,
                      mmltk::backend::media::live::LiveCompositeOutputLease&,
                      mmltk::backend::media::live::LiveAnalysisProduct& analysis, std::stop_token,
                      bool) override {
    const auto value = ++state_->captures;
    Fill(semantic, static_cast<std::uint8_t>(value + 100U));
    analysis.Reset({1U, value});
    for (std::uint32_t y = 0U; y != target.descriptor.height; ++y)
      for (std::uint32_t x = 0U; x != target.descriptor.row_bytes(); ++x)
        *(reinterpret_cast<std::uint8_t*>(target.data) + y * target.descriptor.pitch_bytes + x) =
            static_cast<std::uint8_t>(value * 31U + y * 7U + x);
    std::function<void()> after;
    std::function<void(media::LiveAnalysisProduct&, std::uint64_t)> fill;
    bool result = false;
    {
      std::scoped_lock lock(state_->mutex);
      after = state_->after_capture;
      fill = state_->fill_analysis;
      result = state_->result;
    }
    if (state_->fill_clean)
      state_->fill_clean(target);
    if (fill)
      fill(analysis, value);
    if (state_->prepare_model && analysis.analyzed())
      LiveAnalysisFixture::BindControllerDecisions(analysis, geometry_, state_->paired_arrival,
                                                   generation_, compiler_, policy_,
                                                   state_->catalog);
    state_->changed.notify();
    if (after)
      after();
    return result;
  }

  LiveStopResult CloseCapture() noexcept override {
    ++state_->stops;
    if (state_->on_stop)
      state_->on_stop();
    return {.retirement = state_->stop_status};
  }

private:
  void PrepareGeneration() {
    if (!configuration_)
      return;
    prepared_ = state_->ready_generation.load();
    static_cast<void>(configuration_->slots[0]->prepare({}, {}));
  }

  VisualExtent extent_{};
  media::LiveFrameGeometry geometry_{};
  media::LiveDisplaySettings display_{};
  std::uint64_t generation_{}, prepared_{};
  media::LivePolicyCompiler compiler_;
  std::shared_ptr<const LivePolicyRead> policy_;
  std::shared_ptr<const LiveAnalysisConfiguration> configuration_;
  std::shared_ptr<ControlledLiveCapture> state_;
};

struct ControlledCamera final {
  std::shared_ptr<FakeImageBackend> backend = std::make_shared<FakeImageBackend>();
  std::shared_ptr<ControlledLiveCapture> state = std::make_shared<ControlledLiveCapture>();

  [[nodiscard]] LiveRuntimeFactory Factory(std::size_t count = 1) const {
    return fixture_live_factory(
        backend, [state = state] { return std::make_unique<ControlledLiveAlgorithm>(state); },
        count);
  }
};

struct ControlledAnalysisFixture final {
  ControlledCamera camera;
  std::shared_ptr<LiveAnalysisFixture> analysis = std::make_shared<LiveAnalysisFixture>();
  ControllerModel context{*camera.state, analysis->catalog};
};

TEST_CASE("Setup cancellation or a stop without an analyzed read cannot publish capture proof",
          "[gui][settings][dma_settings]") {
  using contracts::SetupAction;
  using contracts::SetupPhase;
  enum class End {
    Stop,
    Cancel,
    Withdrawal,
    Fixture
  };
  auto end = End::Stop;
  LiveNativeConfiguration config;
  std::optional<std::string_view> attempt;
  std::optional<testsupport::ScopedEnvironmentVariable> measurement;
  if (!media::test_support::in_measurement_child())
    measurement.emplace("MMLTK_LIVE_MEASUREMENT");
  SECTION("Explicit verification cancellation") {
    end = End::Cancel;
  }
  SECTION("Presentation withdrawal") {
    end = End::Withdrawal;
  }
  SECTION("No eligible read") {
    REQUIRE(std::getenv("MMLTK_LIVE_MEASUREMENT") == nullptr);
  }
  SECTION("Empty and enabled measurement paths") {
    // The measurement owner caches its first mapping for the process lifetime.
    if (!media::test_support::in_measurement_child()) {
      for (bool enabled : {false, true}) {
        const auto child = media::test_support::run_measurement_child(
            "Setup cancellation or a stop without an analyzed read*",
            "Empty and enabled measurement paths", enabled);
        INFO(child.output_text);
        REQUIRE(child.exit_code == 0);
      }
      return;
    }
    const auto* path = std::getenv("MMLTK_LIVE_MEASUREMENT");
    REQUIRE(path);
    REQUIRE((media::performance::LiveMeasurement::active() != nullptr) == (*path != '\0'));
  }
  SECTION("Fixtures are excluded with observation disabled") {
    end = End::Fixture;
    REQUIRE(std::getenv("MMLTK_LIVE_MEASUREMENT") == nullptr);
    SECTION("Wayland fixture origin") {
      config.fixture_origin = true;
    }
    SECTION("Private screen bus") {
      config.screen_bus_address = "private";
    }
    SECTION("Retained reader") {
      config.retained_reader_document = std::make_shared<media::ManualOverlayDocumentSnapshot>();
    }
    SECTION("Injected camera API") {
      config.capture_api.ioctl = [](void*, int, unsigned long, void*) noexcept {
        return -1;
      };
    }
    SECTION("Explicit capture attempt") {
      attempt = "UsbVramDma";
    }
  }
  const testsupport::ScopedEnvironmentVariable qualification("MMLTK_QUALIFY_CAPTURE", attempt);
  testsupport::ScopedTempDir root{"capture-settlement"};
  const auto location = test_support::install_settings(root.path());
  std::stop_source presentation;
  std::promise<contracts::SystemInfo> completion;
  SettingsSystem settings{
    [&](SettingsSystem::event_type event) {
      if (auto* setup = std::get_if<SetupChanged>(&event))
        completion.set_value(std::move(setup->info));
    },
    {{.ordinal = kDevice.device, .name = "Test GPU"}},
    &frameworks::gpu::DeviceDmaSession::Application(),
    [&] { return frameworks::gpu::CaptureGraphics{"current", presentation.get_token()}; }};
  REQUIRE(settings.Load(location).applied());
  const auto saved = settings.snapshot();
  const auto persisted = testsupport::read_text_file(location.value());
  const auto armed = settings.Setup({SetupAction::Capture, settings.Setup({}).revision});
  REQUIRE(armed.phase == SetupPhase::WaitingForCapture);
  const LiveStart start{.source = LiveSource::VideoDevice, .extent = {32, 32}};
  ControlledCamera controlled;
  auto& camera = controlled.state;
  TestNotification events;
  LiveSystem live{kDevice, controlled.Factory(), events.sink(), {}, &settings,
                  nullptr, std::move(config)};
  const auto open = [&](bool requested) {
    const auto before = camera->acquisitions.load();
    REQUIRE(live.Start(start).running);
    REQUIRE(camera->changed.Wait([&] { return camera->acquisitions.load() > before; }));
    REQUIRE(camera->started_qualification == requested);
  };
  if (end == End::Fixture) {
    REQUIRE(live.Start(start).running);
    const auto refusal = await_capture_failure(live, events);
    CHECK(refusal.capture.transport_refusal ==
          "Fixture capture cannot verify an application route");
    CHECK_FALSE(camera->started_qualification.has_value());
  } else {
    open(true);
    CHECK_THROWS_AS(live.Start(start), contracts::BusyError);
    // A second owner is refused at crop admission. The consumed setup
    // request must also remain unavailable until settlement.
    ControlledCamera other;
    LiveSystem competing{kDevice, other.Factory(), [](LiveSystem::event_type) {}, {}, &settings};
    CHECK_THROWS_WITH(competing.Start(start), "Live settings changed before capture admission");
    CHECK_FALSE(competing.snapshot().running);
    CHECK_FALSE(other.state->started_qualification.has_value());
    REQUIRE(settings.Setup({}).operation == armed.operation);
    CHECK_THROWS_AS(settings.Setup({SetupAction::Capture, armed.revision}), contracts::BusyError);
    if (end == End::Cancel) {
      CHECK_THROWS_AS(settings.Setup({SetupAction::Cancel, armed.revision, armed.operation + 1}),
                      contracts::InvalidIntentError);
      static_cast<void>(settings.Setup({SetupAction::Cancel, armed.revision, armed.operation}));
    } else if (end == End::Withdrawal) {
      presentation.request_stop();
    } else {
      stop_and_wait(live, events);
    }
  }
  const auto settled =
      testsupport::await_test_promise(completion, "capture verification settlement", 5s);
  const bool cancelled = end == End::Cancel || end == End::Withdrawal;
  CHECK(settled.phase == (cancelled ? SetupPhase::Cancelled : SetupPhase::Failed));
  CHECK(settled.operation == armed.operation);
  CHECK(settled.action == SetupAction::Capture);
  CHECK(settled.nonce.empty());
  CHECK(settled.usb_proof == frameworks::gpu::DmaState::Unavailable);
  CHECK(settled.desktop_proof == frameworks::gpu::DmaState::Unavailable);
  if (end == End::Stop)
    CHECK(settled.detail == "No matching analyzed capture was presented");
  if (cancelled)
    stop_and_wait(live, events);
  CHECK(settings.Setup({}).phase == settled.phase);
  open(false);
  stop_and_wait(live, events);
  CHECK(settings.snapshot() == saved);
  CHECK(testsupport::read_text_file(location.value()) == persisted);
}

TEST_CASE(
    "Video inventory refresh coalesces on the capture query worker and reports disconnection") {
  testsupport::ScopedTempDir directory{"live-video-inventory"};
  media::test_support::LiveCaptureFixture camera(directory / "video7");
  testsupport::TestGate entered{"video inventory query"};
  media::test_support::LiveCaptureIntercept query(
      camera, [&](auto forward, int, unsigned long operation, void*) noexcept {
        if (operation == VIDIOC_QUERYCAP)
          entered.ArriveAndWait();
        return forward();
      });
  std::promise<LiveVideoDevicesChanged> connected, removed;
  LiveSystem live{
    kDevice,
    fixture_live_factory(std::make_shared<FakeImageBackend>(), {}),
    [&](LiveSystem::event_type event) {
      if (auto* change = std::get_if<LiveVideoDevicesChanged>(&event))
        (change->inventory.devices.empty() ? removed : connected).set_value(std::move(*change));
    },
    {},
    nullptr,
    nullptr,
    {.video_device_directory = directory.path(), .capture_api = query.api()}};
  const auto release = release_on_exit(entered);
  const auto admitted = live.RefreshVideoDevices();
  REQUIRE(admitted.refreshing);
  REQUIRE(entered.WaitEntered(2s));
  CHECK(live.RefreshVideoDevices().revision == admitted.revision);
  CHECK(live.snapshot().revision == 0);
  entered.Release();
  const auto found = testsupport::await_test_promise(connected, "video discovery");
  REQUIRE_FALSE(found.refreshing);
  REQUIRE(found.inventory.devices.size() == 1);
  CHECK(found.inventory.devices[0].path == camera.path());
  CHECK(found.inventory.devices[0].availability ==
        backend::media::capture::VideoDeviceAvailability::Available);
  REQUIRE(std::filesystem::remove(camera.path()));
  CHECK(live.RefreshVideoDevices().revision > found.revision);
  const auto empty = testsupport::await_test_promise(removed, "unplugged video device");
  CHECK_FALSE(empty.refreshing);
  CHECK(empty.inventory.devices.empty());
  CHECK(empty.revision > found.revision);
  CHECK(live.snapshot().revision == 0);
}
enum class SelectionCase {
  Following,
  Held,
  KeepEmpty,
  KeepPopulated,
  InspectRaw,
  InspectRejected,
  MatchExtent,
  MatchResize,
  MatchBoth,
  ProducerCadence
};

void exercise_live_selection(SelectionCase selection_case) {
  using backend::imaging::resample::ImageResizeMode;
  const bool hold_next = selection_case != SelectionCase::Following;
  const bool populated_keep = selection_case == SelectionCase::KeepPopulated;
  const bool raw_slots = selection_case == SelectionCase::InspectRaw;
  const bool match_extent =
      selection_case == SelectionCase::MatchExtent || selection_case == SelectionCase::MatchBoth;
  const bool match_resize =
      selection_case == SelectionCase::MatchResize || selection_case == SelectionCase::MatchBoth;
  const bool inspection =
      raw_slots || match_extent || match_resize || selection_case == SelectionCase::InspectRejected;
  const bool real_keep = selection_case == SelectionCase::KeepEmpty || populated_keep;
  const bool producer_case = selection_case == SelectionCase::ProducerCadence;
  constexpr std::uint64_t final_producer_frame = 7;
  const bool gpu_source = inspection || real_keep || producer_case;
  if (gpu_source && !testsupport::checked_cuda_device_count())
    SKIP("CUDA unavailable for retained Keep");
  using backend::models::rfdetr::ClassArtifactAdmission;
  using backend::models::rfdetr::ModelTask;
  std::atomic<testsupport::TestGate*> hold_acquisition{};
  std::atomic_int acquired_device{-1};

  class PreparedModel final : public ModelRuntime {
  public:
    PreparedModel(std::atomic<testsupport::TestGate*>& hold, std::atomic_int& device)
        : hold_(hold), device_(device) {}

    ModelArtifactAdmission Acquire(
        const contracts::ModelSelectionKey& key, const std::filesystem::path& artifact, int device,
        std::stop_token, const std::function<void(const contracts::ModelProgress&)>&) override {
      if (key.workflow != contracts::FeatureId::Live)
        return {.selection = {.artifact = artifact.string()}};
      device_ = device;
      if (auto* gate = hold_.exchange(nullptr))
        gate->ArriveAndWait();
      return {.selection = {.artifact = artifact.string(),
                            .task = artifact.filename() == "independent-live.onnx"
                                        ? ModelTask::Keypoints
                                        : ModelTask::Segmentation},
              .evidence = {std::make_shared<ClassArtifactAdmission>(artifact)}};
    }

  private:
    std::atomic<testsupport::TestGate*>& hold_;
    std::atomic_int& device_;
  };

  mmltk::testsupport::ScopedTempDir root{"live-admitted-settings"};
  const auto original = (root / "independent-live.onnx").string();
  const auto replacement = (root / "replacement.onnx").string();
  backend::models::rfdetr::test_support::write_prediction_model(original, 2, false);
  backend::models::rfdetr::test_support::write_prediction_model(replacement, 2, true);
  auto draft = contracts::default_gui_settings_state();
  draft.workflows.predict.model_source = contracts::ModelSelectionSource::Custom;
  draft.workflows.predict.model_input = contracts::ModelArtifactInputKind::Onnx;
  draft.workflows.predict.request.onnx_path = "/tmp/admitted-live.onnx";
  draft.workflows.predict.request.resolution = 64;
  draft.workflows.predict.request.threshold = .25F;
  draft.workflows.live.model_source = contracts::ModelSelectionSource::Custom;
  draft.workflows.live.model_input = contracts::ModelArtifactInputKind::Onnx;
  draft.workflows.live.request.onnx_path = original;
  draft.workflows.live.request.device_id = gpu_source ? 0 : 1;
  draft.workflows.live.video_device_path = "/dev/video23";
  const backend::media::capture::CaptureSelection saved_transport{
    backend::media::capture::CaptureTransport::UsbVramDma,
    backend::media::capture::DesktopTransport::DesktopVramDma,
    frameworks::gpu::SourceChannels::Rgb};
  draft.workflows.live.capture_transport = saved_transport;
  draft.workflows.live.capture_crop = {240, 190};
  draft.workflows.live.samples.size = media::LiveSaveSize::Custom;
  draft.workflows.live.samples.resize = media::LiveResizePreference::Letterbox;
  draft.workflows.live.samples.custom = {7, 3};
  draft.workflows.live.samples.destination = (root / "collected").string();
  draft.workflows.live.engine = backend::models::rfdetr::InferenceArtifactKind::Onnx;
  const auto bin_path = root / "review-reference.bin";
  const VisualExtent bin_extent{9, 4};
  const auto write_bin = [&](VisualExtent extent, ImageResizeMode resize) {
    const auto layout =
        backend::data::compute_file_layout(1, extent.width * extent.height * 3 * sizeof(float));
    const std::array<std::string, 1> names{"review"};
    const auto header = backend::data::make_file_header(
        {1, extent.width, extent.height, 3, 0, layout.image_stride, resize}, names, layout);
    (void)backend::data::testsupport::create_compiled_fixture_file(bin_path, header);
  };
  if (inspection) {
    write_bin(bin_extent, ImageResizeMode::Stretch);
    draft.workflows.live.samples.bin_override = bin_path.string();
    draft.workflows.live.samples.resize = match_resize ? media::LiveResizePreference::MatchDataset
                                                       : media::LiveResizePreference::Letterbox;
    if (match_extent)
      draft.workflows.live.samples.size = media::LiveSaveSize::MatchDataset;
  }
  const auto location = test_support::install_settings(root.path(), draft);
  // CLEANUP-IGNORE: Independent migration and failed-retirement scenarios construct their own Settings owner with the same two-device inventory.
  SettingsSystem settings{
    {}, {{.ordinal = 0, .name = "First GPU"}, {.ordinal = 1, .name = "Second GPU"}}};
  REQUIRE(settings.Load(location).applied());
  TestNotification events;
  ModelSystem model{
    settings, [&] { return std::make_unique<PreparedModel>(hold_acquisition, acquired_device); },
    events.sink()};
  const auto prepare = [&] {
    static_cast<void>(model.Select({.workflow = contracts::FeatureId::Predict}));
    REQUIRE(events.Wait([&] { return !model.snapshot().active; }));
    REQUIRE(model.snapshot().terminal.outcome == contracts::ModelSelectionOutcome::Accepted);
  };
  prepare();
  auto backend = std::make_shared<FakeImageBackend>();
  auto state = std::make_shared<ControlledLiveCapture>();
  std::mutex admitted_mutex;
  std::shared_ptr<const LiveAnalysisConfiguration> admitted;
  std::stop_token admitted_stop;
  std::atomic_bool entered{false}, failed{false};
  std::atomic_uint replacements{};
  std::atomic_uint64_t capture_generation{};

  struct Admission {
    media::LivePolicyCompiler compiler;
    std::shared_ptr<const LivePolicyRead> policy;
    std::atomic_bool malformed_failure{};
    std::atomic<testsupport::TestGate*> acquiring{};
    std::uint32_t capture_samples{};
    bool omit_generation{};
    media::LivePacing delay{};
  } admission;

  if (producer_case)
    admission.capture_samples = 1;

  class Provider final : public ControlledLiveAlgorithm {
  public:
    Provider(std::shared_ptr<ControlledLiveCapture> state, Admission& admission)
        : ControlledLiveAlgorithm(std::move(state)), admission_(admission) {}

    void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration> model) override {
      configured_ = static_cast<bool>(model);
      extra_ = model && model->slots[2];
      ControlledLiveAlgorithm::ReplaceModel(std::move(model));
    }

    LiveModelState ModelState() const override {
      auto state = ControlledLiveAlgorithm::ModelState();
      state.performance.capture_samples = admission_.capture_samples;
      if (configured_ && state.phase == LiveModelPhase::Disabled)
        state.phase = state.slots[0].phase = LiveModelPhase::Preparing;
      if (extra_) {
        state.slots[2] = {LiveModelPhase::Failed, "Slot preparation refused"};
        if (admission_.malformed_failure) {
          // Replacement adds two bytes, leaving one byte for the final two-byte scalar.
          auto& message = state.slots[2].error;
          message += " é\xff";
          message.resize(kVisualFailureByteCapacity - 3, 'x');
          message += "é";
        }
      }
      return state;
    }

    void ConfigurePolicy(std::shared_ptr<const LivePolicyRead> policy,
                         media::LiveViewRequest) override {
      admission_.policy = std::move(policy);
    }

    std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* id) override {
      if (auto* gate = admission_.acquiring.exchange(nullptr))
        gate->ArriveAndWait();
      auto result = ControlledLiveAlgorithm::AcquireOutput(id);
      if (result && admission_.omit_generation)
        result->model_generation = 0;
      if (result)
        result->pacing = admission_.delay;
      return result;
    }

  private:
    Admission& admission_;
    bool configured_{}, extra_{};
  };

  std::uint64_t ready_event{};
  bool ready_model_installed{}, frame_delivered{}, ready_after_frame{};
  std::mutex observation_mutex;
  std::thread::id capture_worker;

  struct CaptureChange {
    control::LiveSnapshot reported;
    LiveOutputObservation physical;
  };

  std::optional<CaptureChange> first_capture_change;
  LiveOutputObservation first_delivery, latest_compact;
  std::optional<media::LivePerformance> replacement_performance;
  std::promise<LiveSnapshot> final_stop;
  std::atomic_uint64_t physical_sequence{1};
  std::array<std::weak_ptr<const media::LiveDetectionCompletion>, 10> completed_reads;
  std::atomic_bool observed_candidate{}, stop_delivered{};
  state->observe_capture = [capture = state.get(), &capture_generation](LiveCaptureFacts& facts) {
    facts.identity = {1, 1};
    facts.source_extent = {7, 3};
    facts.committed = {0, 0, 7, 3};
    if (const auto generation = capture_generation.load()) {
      facts.cadence.negotiated = {60, 1};
      capture->ready_generation = generation;
    }
  };
  std::optional<frameworks::gpu::DeviceExecution> source_execution;
  std::unique_ptr<testsupport::ScopedTestStream> source_stream;
  auto sample_policies = std::make_shared<media::LivePolicyCompiler>();
  if (gpu_source) {
    state->offered_produced_ns = 1;
    source_execution =
        frameworks::gpu::resolve_device_execution(0, common::system::NumaTopology::Capture());
    source_stream = std::make_unique<testsupport::ScopedTestStream>(0);
    state->fill_clean = [](frameworks::gpu::ImagePlaneView target) {
      Fill(target, 0);
      std::fill_n(reinterpret_cast<std::uint8_t*>(target.data), 4, 255);
    };
  }
  state->fill_analysis = [capture = state.get(), &admission, &source_execution, &source_stream,
                          sample_policies, populated_keep, inspection, raw_slots, producer_case,
                          &physical_sequence, &completed_reads](media::LiveAnalysisProduct& product,
                                                                std::uint64_t value) {
    if (capture->ready_generation && !capture->model_failed) {
      if (source_execution) {
        const auto display =
            [&](std::shared_ptr<const LivePolicyRead> initial,
                std::span<const LiveAnalysisFixture::RuntimeAnnotation> regions = {}) {
              auto completed = LiveAnalysisFixture::WhitePixelCompletion(
                  {1, value}, {7, 3}, source_stream->get(), *source_execution, sample_policies,
                  std::move(initial), capture->ready_generation.load(), capture->catalog, regions,
                  1, producer_case ? physical_sequence.load() : value, true,
                  capture->paired_arrival);
              if (producer_case)
                completed_reads.at(value) = completed;
              LiveAnalysisFixture::Display(product, std::move(completed), admission.policy);
            };
        if (populated_keep || inspection) {
          LiveAnalysisFixture raw;
          raw.catalog = capture->catalog.catalog;
          raw.classes = {1, 1};
          raw.joint_counts = {2, 2};
          raw.scores[1] = .1F;
          auto region = raw.Annotation(false);
          place_live_joints(raw, region.source_region);
          region.masks_available = false;
          if (inspection)
            raw.boxes[1] = {1, 1, 1, 1};
          if (raw_slots) {
            raw.classes = {7, 8};
            region.class_domain = backend::data::catalog::ClassReferenceDomain::RawOutputSlot;
            region.class_catalog.reset();
            region.keypoints_available = false;
          }
          auto initial = std::make_shared<LivePolicyRead>(*admission.policy);
          initial->inherited_confidence = 1.F;
          display(std::move(initial), std::span{&region, 1});
        } else
          display(admission.policy);
        return;
      }
      LiveAnalysisFixture::DeliverEmpty(product, {1, value}, {0, 0, 4, 3});
      const media::LiveFrameGeometry geometry{
        LiveSource::VideoDevice, {1, 1}, {7, 3}, {0, 0, 7, 3}};
      LiveAnalysisFixture::BindControllerDecisions(product, geometry, capture->paired_arrival,
                                                   capture->ready_generation, admission.compiler,
                                                   admission.policy, capture->catalog);
    }
  };
  state->on_start = [&](auto, std::stop_token stop) {
    {
      std::scoped_lock lock(admitted_mutex, observation_mutex);
      admitted_stop = stop;
      capture_worker = std::this_thread::get_id();
    }
    entered = true;
    events.notify();
  };
  state->on_replace = [&](auto configuration) {
    state->ready_generation = 0;
    {
      std::lock_guard lock(admitted_mutex);
      admitted = std::move(configuration);
    }
    ++replacements;
    events.notify();
  };
  auto launch = kDevice;
  launch.numa_node = gpu_source ? -1 : 4;
  std::atomic_int numa_node{-2};
  std::promise<LiveFailed> unplugged;
  std::shared_ptr<media::LiveSampleCollector> native_samples;
  testsupport::TestGate collecting_event("collection observer holds the preceding revision");
  // The capture worker may have taken a gate pointer before a deadline expires.
  testsupport::TestGate acquiring_first{"first Ready output after observed Preparing"};
  std::optional<testsupport::TestGate> commit_gate, following_gate;
  std::atomic_uint64_t missed_revision{};
  std::atomic<std::shared_ptr<const media::LiveCollectionState>> delivered_collection;
  auto factory = fixture_live_factory(
      backend, [state, &admission] { return std::make_unique<Provider>(state, admission); },
      producer_case ? 3 : 2, {},
      [&](auto device, const LiveNativeConfiguration& config) {
        numa_node = device.numa_node;
        native_samples = config.samples;
      });
  DatasetSystem dataset{settings, [] { return std::make_unique<ArtifactDatasetRuntime>(); }};
  LiveSystem live{
    launch,
    std::move(factory),
    [&](LiveSystem::event_type event) {
      if (const auto* change = std::get_if<LiveCollectionChanged>(&event); real_keep && change) {
        const auto& collection = change->collection;
        if (collection.phase == media::LiveCollectionPhase::Collecting && !collection.saved)
          collecting_event.ArriveAndWait();
        if (collection.saved == 1 && !collection.pending) {
          if (!missed_revision.load()) {
            missed_revision = collection.revision;
            events.notify();
            throw std::bad_alloc{};
          }
          delivered_collection.store(std::make_shared<media::LiveCollectionState>(collection));
        }
      }
      if (const auto* failure = std::get_if<LiveFailed>(&event)) {
        failed = true;
        if (failure->detail == "open /dev/video72: device disconnected")
          unplugged.set_value(*failure);
      }
      const auto* compact = std::get_if<LiveOutputObservation>(&event);
      {
        std::lock_guard lock(observation_mutex);
        const auto record_first = [&](const LiveOutputObservation& frame) {
          if (frame.completed_frames == 2 && !first_delivery.revision) {
            first_delivery = frame;
            const auto delivery_model = live.snapshot().admitted_model;
            ready_model_installed = delivery_model && delivery_model->generation == 4;
          }
        };
        if (const auto* change = std::get_if<LiveChanged>(&event)) {
          const auto& observed = change->snapshot;
          if (!first_capture_change &&
              observed.capture.cadence.negotiated == backend::media::capture::SourceRate{60, 1})
            first_capture_change = CaptureChange{observed, live.snapshot().output()};
          // Geometry publishes its own lifecycle copies independently of the capture worker.
          if (observed.running && std::this_thread::get_id() == capture_worker) {
            if (!ready_event && observed.admitted_model &&
                observed.admitted_model->generation == 4 && observed.completed_frames == 1) {
              ready_after_frame = frame_delivered;
              ready_event = observed.revision;
            }
            if (hold_next && observed.hold == LiveHoldPhase::Held) {
              const auto delivered = live.snapshot();
              if (observed.held_frame == delivered.held_frame)
                record_first(delivered.output());
            }
            if (producer_case && !replacement_performance && observed.completed_frames == 4 &&
                observed.admitted_model && observed.admitted_model->generation == 5)
              replacement_performance = observed.performance;
          }
        } else if (compact) {
          if (compact->completed_frames == 2)
            frame_delivered = true;
          if (!hold_next)
            record_first(*compact);
          if (producer_case)
            latest_compact = *compact;
        } else if (producer_case && std::holds_alternative<LiveTelemetry>(event)) {
          latest_compact = live.snapshot().output();
        }
      }
      // Stop at delivery, before the serial worker can observe the model again.
      if (producer_case && compact && compact->completed_frames == final_producer_frame &&
          !stop_delivered.exchange(true))
        final_stop.set_value(live.Stop());
      events.notify();
    },
    {},
    &settings,
    &model,
    {},
    inspection ? &dataset : nullptr};
  const auto release_observer = release_on_exit(collecting_event);
  const auto policy_version = settings.live_policy_candidate().version;
  const media::LivePolicyEdit preview{policy_version, media::LiveEditDelivery::Preview,
                                      media::LiveGainEdit{3}};
  const auto previewed = live.EditPolicy(preview);
  CHECK(previewed.policy_revision != 0);
  const auto effective = live.EffectivePolicy();
  CHECK(effective.edit_revision == previewed.policy_revision);
  CHECK(effective.settings_version == policy_version);
  CHECK(effective.policy.gain == 3.F);
  CHECK(settings.live_policy_candidate().policy.gain == 2.F);
  CHECK(live.EditPolicy({policy_version, media::LiveEditDelivery::Cancel, {}}).policy_revision >
        previewed.policy_revision);
  CHECK(live.EffectivePolicy().policy.gain == 2.F);
  (void)live.EditPolicy({policy_version, media::LiveEditDelivery::Commit, preview.mutation});
  CHECK(live.EffectivePolicy().policy.gain == 3.F);
  CHECK_THROWS_AS(live.EditPolicy(preview), contracts::BusyError);
  const auto start = [&] {
    entered = false;
    start_camera_frame(live, *state, {7, 3});
    REQUIRE(events.Wait([&] { return entered.load(); }));
  };
  const auto stop = [&] {
    CHECK_FALSE(live.Stop().admitted_model);
    await_snapshot(live, events,
                   [](const auto& s) { return !s.running && !s.cancellation_requested; });
  };
  const auto edit = [&](std::string path, mmltk::frameworks::serialization::wire::FlatValue value) {
    contracts::SettingsUpdateRequest request;
    request.updates.push_back({.path = std::move(path), .value = std::move(value)});
    static_cast<void>(settings.Update(std::move(request)));
    live.SettingsChanged();
  };
  edit("workflows.live.rate_cap.numerator", std::int64_t{30});
  start();
  const auto initial_frame = await_frame(live, events, 1).frame;
  CHECK_THROWS_AS(live.Keep(initial_frame), contracts::UnavailableError);
  CHECK(state->applied_rate.load() == backend::media::capture::SourceRate{30, 1});
  CHECK(state->rate_sets == 1);
  CHECK(state->started_path == "/dev/video23");
  CHECK(state->started_selection == saved_transport);
  CHECK(state->started_crop == VisualExtent{240, 190});
  CHECK(live.BorrowFrame().plane(0).device() == draft.workflows.live.request.device_id);
  CHECK(numa_node == -1);
  {
    std::scoped_lock lock(admitted_mutex);
    CHECK_FALSE(admitted);
  }
  edit("workflows.live.enable_model", true);
  REQUIRE(events.Wait([&] { return replacements == 1; }));
  const auto current_configuration = [&] {
    std::lock_guard lock(admitted_mutex);
    return admitted;
  };
  edit("workflows.live.request.device_id", std::int64_t{0});
  edit("workflows.live.video_device_path",
       mmltk::frameworks::serialization::wire::FlatValue::text(
           "/dev/video72", mmltk::frameworks::reflection::kMaximumPathBytes)
           .value());
  const auto prepared = current_configuration()->slots[0]->prepare({}, {});
  REQUIRE(prepared.installed.proof);
  CHECK(acquired_device == draft.workflows.live.request.device_id);
  namespace catalog = backend::data::catalog;
  catalog::OrderedClassCatalog record{.names = {{"large"}},
                                      .keypoints = std::vector<catalog::ClassKeypointSchema>(1)};
  auto& joints = record.keypoints->front();
  for (catalog::JointIndex n = 0; n < catalog::kKeypointsPerClassCapacity; ++n) {
    auto name = std::to_string(n);
    name.resize(catalog::kKeypointNameCapacity, 'x');
    joints.names.push_back(std::move(name));
    joints.horizontal_flip.push_back(n);
    joints.oks_sigmas.push_back(1);
    if (n)
      joints.skeleton.push_back({static_cast<catalog::JointIndex>(n - 1), n});
  }
  REQUIRE(events.Wait([&] { return live.snapshot().model_phase == LiveModelPhase::Preparing; }));
  if (hold_next)
    REQUIRE(live.Hold({}).hold == LiveHoldPhase::Next);
  const auto unblock = release_on_exit(acquiring_first);
  admission.acquiring = &acquiring_first;
  live.SettingsChanged();
  REQUIRE(acquiring_first.WaitEntered(5s));
  const auto artifact = std::make_shared<const backend::ml::runtime::AnalysisArtifact>(
      prepared.installed.proof->artifact_path(), prepared.installed.proof->file(),
      prepared.installed.proof->companion_digest(), prepared.installed.proof->descriptor_digest());
  if (populated_keep || inspection) {
    record.names.push_back({"person"});
    record.keypoints->push_back(LiveAnalysisFixture::MakeCatalog()->keypoints(0));
  }
  state->catalog = {std::make_shared<const catalog::ClassCatalog>(record),
                    catalog::ClassReferenceDomain::Foreground,
                    static_cast<std::uint32_t>(record.names.size()), artifact};
  if (raw_slots) {
    state->catalog.domain = catalog::ClassReferenceDomain::RawOutputSlot;
    state->catalog.output_slots = 9;
  }
  state->ready_generation = 4;
  state->Offer();
  acquiring_first.Release();
  const auto retained = await_frame(live, events, 2);
  REQUIRE(events.Wait([&] {
    std::lock_guard lock(observation_mutex);
    return ready_event && first_delivery.revision;
  }));
  {
    std::lock_guard lock(observation_mutex);
    CHECK(ready_model_installed);
    CHECK(ready_after_frame);
    CHECK(ready_event < first_delivery.revision);
    CHECK(first_delivery.frame == retained.frame);
    CHECK(first_delivery.performance == retained.performance);
  }
  REQUIRE(retained.admitted_model);
  REQUIRE(retained.model_phase == LiveModelPhase::Ready);
  REQUIRE(retained.model_slots.size() == 1);
  REQUIRE(retained.model_slots.front().admitted_model);
  CHECK(retained.model_slots.front().slot == 0);
  CHECK(retained.model_slots.front().admitted_model->generation == 4);
  CHECK(retained.admitted_model->generation == 4);
  CHECK(retained.admitted_model->task == ModelTask::Keypoints);
  CHECK(retained.admitted_model->model == current_configuration()->slots[0]->model);
  if (hold_next) {
    REQUIRE(retained.held_frame == retained.frame);
    REQUIRE(retained.held_catalog);
    CHECK(retained.held_catalog->revision == retained.catalog.revision);
  } else
    CHECK(retained.hold == LiveHoldPhase::Following);
  auto original_read = read_frame(live, retained.frame);
  REQUIRE(original_read.model());
  REQUIRE(original_read.selection());
  REQUIRE(native_samples);
  const auto original_selection = original_read.selection();
  const auto original_model = *original_read.model();
  CHECK(retained.performance.producer_samples == (gpu_source ? 1 : 0));
  CHECK(retained.performance.producer_fps == 0);
  if (producer_case) {
    REQUIRE(retained.held_frame == retained.frame);
    const auto await_compact = [&](std::uint64_t count, const VisualFrame& frame,
                                   std::uint64_t after_revision = 0) {
      LiveOutputObservation delivered;
      REQUIRE(events.Wait([&] {
        std::lock_guard lock(observation_mutex);
        if (latest_compact.completed_frames != count || latest_compact.frame != frame ||
            latest_compact.revision <= after_revision)
          return false;
        delivered = latest_compact;
        return true;
      }));
      return delivered;
    };
    const auto offer = [&](std::uint64_t sequence, std::uint64_t visual) {
      physical_sequence = sequence;
      state->Offer();
      const auto snapshot = await_frame(live, events, visual);
      const auto delivered = await_compact(visual, snapshot.frame);
      CHECK(delivered.performance == snapshot.performance);
      const auto paired = read_frame(live, snapshot.frame);
      REQUIRE(paired.analysis().completion());
      CHECK(paired.analysis().completion()->frame().sequence == state->captures.load());
      CHECK(paired.analysis().completion()->capture_frame().sequence == sequence);
      return delivered;
    };
    testsupport::TestGate release_first(
        "caller retains the first semantic checkout across two replacements");
    auto caller = testsupport::launch_async([&] {
      auto read = live.ReadAnalysis(retained.frame);
      release_first.ArriveAndWait();
      return read.valid() && read.analysis().completion() == completed_reads[2].lock();
    });
    testsupport::AwaitedTestGate acquired_first(release_first, 2s);
    static_cast<void>(live.Resume());
    const bool consecutive = GENERATE(false, true);
    const auto second = offer(consecutive ? 2 : 1, 3);
    REQUIRE_FALSE(completed_reads[3].expired());
    if (consecutive)
      CHECK(second.performance.producer_samples == 2);
    else
      CHECK(second.performance == retained.performance);
    const auto fresh = offer(consecutive ? 3 : 2, 4);
    CHECK(fresh.performance.producer_samples == (consecutive ? 3 : 2));
    CHECK(fresh.performance.producer_ms > 0);
    CHECK(fresh.performance.producer_fps > 0);
    CHECK(original_read.analysis().completion()->capture_frame().sequence == 1);
    original_read = {};
    CHECK_FALSE(completed_reads[2].expired());
    CHECK(completed_reads[3].expired());
    release_first.Release();
    REQUIRE(testsupport::await_test_future(caller, "final semantic return on reader thread"));
    CHECK(completed_reads[2].expired());
    REQUIRE_FALSE(completed_reads[4].expired());
    {
      auto current = read_frame(live, fresh.frame);
      CHECK(current.analysis().completion() == completed_reads[4].lock());
    }
    enum class Publication {
      Ordinary,
      Ten,
      Eleven,
      PacedTen,
      PacedEleven,
      Session,
      Generation,
      Pair,
      PairSession,
      MissingGeneration,
      MissingProgress,
      MissingSession,
      MissingOrdinal,
      MissingBoth,
      DifferentClocks,
      AbsentClocks
    };
    const auto publication = GENERATE(
        Publication::Ordinary, Publication::Ten, Publication::Eleven, Publication::PacedTen,
        Publication::PacedEleven, Publication::Session, Publication::Generation, Publication::Pair,
        Publication::PairSession, Publication::MissingGeneration, Publication::MissingProgress,
        Publication::MissingSession, Publication::MissingOrdinal, Publication::MissingBoth,
        Publication::DifferentClocks, Publication::AbsentClocks);
    CAPTURE(static_cast<unsigned>(publication));
    if (publication != Publication::Ordinary) {
      auto& delay = commit_gate.emplace("Native image awaiting commit after the model-state read");
      auto& following =
          following_gate.emplace("Following frame acquisition after rejected installation");
      const auto release = release_on_exit(delay, following);
      const bool paced =
          publication == Publication::PacedTen || publication == Publication::PacedEleven;
      if (paced) {
        edit("workflows.live.display.tracking.smooth_boxes", true);
        edit("workflows.live.display.tracking.pace_to_annotations", true);
        const auto tracking = settings.snapshot().settings_state.workflows.live.display.tracking;
        CHECK(tracking.paced());
        CHECK_FALSE(tracking.enabled);
        admission.delay = {tracking.history_frames, tracking.history_frames, 15, 41.67};
      }
      const bool admitted_pair =
          publication == Publication::Ten || publication == Publication::PacedTen ||
          publication == Publication::DifferentClocks || publication == Publication::AbsentClocks;
      auto progress = state->progress.load();
      admission.omit_generation = publication == Publication::MissingGeneration;
      backend::media::capture::SourceArrival arrival{1, 20};
      if (publication == Publication::MissingSession || publication == Publication::MissingBoth)
        arrival.session = 0;
      if (publication == Publication::MissingOrdinal)
        arrival.ordinal = 0;
      if (publication == Publication::MissingProgress || publication == Publication::MissingBoth)
        state->progress.store({});
      auto pair = arrival;
      if (publication == Publication::Pair)
        --pair.ordinal;
      if (publication == Publication::PairSession)
        ++pair.session;
      if (publication == Publication::DifferentClocks || publication == Publication::AbsentClocks) {
        pair = {1, 20, 110, 90};
        if (publication == Publication::DifferentClocks)
          arrival = {1, 20, 120, 95};
        state->offered_produced_ns = publication == Publication::AbsentClocks ? 0 : 2;
      }
      state->offered_arrival = arrival;
      state->offered_pair = pair;
      physical_sequence = 4;
      {
        std::lock_guard lock(state->mutex);
        state->after_capture = [&] {
          state->committing = &delay;
        };
      }
      auto retained_read = read_frame(live, fresh.frame);
      state->Offer();
      REQUIRE(delay.WaitEntered(5s));
      const auto extra =
          publication == Publication::Eleven || publication == Publication::PacedEleven;
      progress->arrived({1, 30U + admission.delay.source_frames + extra, 0, 0});
      if (publication == Publication::Session)
        progress->arrived({2, 1, 0, 0});
      if (publication == Publication::Generation)
        progress->install(5);
      if (!admitted_pair)
        admission.acquiring = &following;
      delay.Release();
      if (admitted_pair) {
        const auto accepted_frame = await_frame(live, events, 5);
        auto product = read_frame(live, accepted_frame.frame);
        REQUIRE(product.analysis().completion()->arrival() == pair);
        CHECK(accepted_frame.performance.producer_samples ==
              fresh.performance.producer_samples + 1);
        REQUIRE(live.Hold({accepted_frame.frame}).held_frame == accepted_frame.frame);
        progress->arrived({1, 31, 0, 0});
        progress->arrived({2, 1, 0, 0});
        CHECK(live.snapshot().held_frame == accepted_frame.frame);
        CHECK(product.analysis().completion() == completed_reads[5].lock());
      } else {
        REQUIRE(following.WaitEntered(5s));
        const auto rejected = live.snapshot();
        CHECK(rejected.completed_frames == fresh.completed_frames);
        CHECK(rejected.frame == fresh.frame);
        CHECK(rejected.performance.producer_samples == fresh.performance.producer_samples);
        CHECK(completed_reads[5].expired());
        following.Release();
      }
      CHECK(retained_read.analysis().completion() == completed_reads[4].lock());
      CHECK(state->captures.load() == 5);
      stop();
      live.Shutdown();
      CHECK(retained_read.valid());
      return;
    }
    if (consecutive) {
      physical_sequence = 4;
      {
        std::lock_guard lock(state->mutex);
        state->after_capture = [&] {
          observed_candidate = !completed_reads[5].expired();
          throw std::length_error("refused completed analysis");
        };
      }
      state->Offer();
      const auto rejected = await_snapshot(live, events, [](const auto& s) {
        return s.view_failure == "refused completed analysis";
      });
      CHECK(observed_candidate.load());
      CHECK(completed_reads[5].expired());
      CHECK(rejected.frame == fresh.frame);
      {
        std::lock_guard lock(state->mutex);
        state->after_capture = {};
      }
      state->Offer();
      auto resumed = await_frame(live, events, 5);
      REQUIRE_FALSE(completed_reads[6].expired());
      auto late = read_frame(live, resumed.frame);
      CHECK(completed_reads[4].expired());
      stop();
      live.Shutdown();
      REQUIRE(late.valid());
      REQUIRE_FALSE(completed_reads[6].expired());
      CHECK(late.analysis().completion() == completed_reads[6].lock());
      late = {};
      CHECK(completed_reads[6].expired());
      return;
    }
    const auto preceding_frame = fresh.frame;
    const auto preceding_observation = live.ObserveSource();
    CHECK(preceding_observation == LiveSystem::visual_source::Observe(live.snapshot()));
    CHECK(preceding_observation.snapshot_revision == fresh.frame.revision);
    live.ObservePresentation({live.snapshot().capture.identity.session + 1, fresh.frame.revision, 0,
                              media::LivePresentationStatus::Unmatched});
    CHECK(live.snapshot().performance == fresh.performance);
    auto stage_only = fresh.performance;
    stage_only.capture_samples = 2;
    {
      std::lock_guard lock(state->mutex);
      state->after_capture = [&, preceding_frame] {
        observed_candidate = !completed_reads[5].expired();
        // The next captured candidate loses publication to a hold of the preceding pixels.
        static_cast<void>(live.Hold({preceding_frame}));
        admission.capture_samples = 2;
      };
    }
    physical_sequence = 3;
    state->Offer();
    const auto stage_event = await_compact(4, preceding_frame, fresh.revision);
    {
      std::lock_guard lock(state->mutex);
      state->after_capture = {};
    }
    const auto stage = live.snapshot();
    CHECK(state->captures.load() == 5);
    CHECK(observed_candidate.load());
    CHECK(completed_reads[5].expired());
    CHECK_FALSE(completed_reads[4].expired());
    CHECK(stage.completed_frames == 4);
    CHECK(stage.held_frame == preceding_frame);
    CHECK(stage.frame == preceding_frame);
    CHECK(stage_event.performance == stage_only);
    CHECK(stage.performance == stage_event.performance);
    CHECK(LiveSystem::visual_source::Observe(stage) == preceding_observation);
    CHECK(live.ObserveSource() == preceding_observation);
    static_cast<void>(live.Resume());
    state->ready_generation = 5;
    live.SettingsChanged();
    REQUIRE(events.Wait([&] {
      std::lock_guard lock(observation_mutex);
      return replacement_performance.has_value();
    }));
    const auto reset = *replacement_performance;
    const auto replacement_snapshot = live.snapshot();
    REQUIRE(replacement_snapshot.admitted_model);
    CHECK(replacement_snapshot.admitted_model->generation == 5);
    CHECK(reset == replacement_snapshot.performance);
    CHECK(reset.producer_samples == 0);
    CHECK(offer(2, 5).performance.producer_samples == 0);
    const auto replaced = offer(3, 6);
    CHECK(replaced.performance.producer_samples == 1);
    CHECK(replaced.performance.producer_fps == 0);
    const auto final = offer(4, final_producer_frame);
    CHECK(final.performance.producer_samples == 2);
    CHECK(final.performance.producer_ms > 0);
    CHECK(final.performance.producer_fps > 0);
    const auto stopping =
        testsupport::await_test_promise(final_stop, "Stop on the final native output");
    CHECK_FALSE(stopping.admitted_model);
    CHECK(stopping.cancellation_requested);
    CHECK(stopping.frame == final.frame);
    REQUIRE(events.Wait([&] {
      const auto snapshot = live.snapshot();
      return !snapshot.running && !snapshot.cancellation_requested;
    }));
    const auto stopped = live.snapshot();
    CHECK(state->captures.load() == 8);
    CHECK(stopped.frame == final.frame);
    CHECK(stopped.completed_frames == final.completed_frames);
    if (spdlog::should_log(spdlog::level::trace)) {
      // Catch's successful-assertion output carries the receiver values at round-trip precision.
      const std::array<const media::LivePerformance*, 6> observations{
        &first_delivery.performance, &fresh.performance, &stage_event.performance, &reset,
        &replaced.performance,       &final.performance};
      for (const auto* measured : observations)
        UNSCOPED_INFO(
            std::format("Finite Live receiver (session, capture samples, producer samples, age ms, "
                        "FPS) = ({}, {}, {}, {}, {})",
                        retained.capture.identity.session, measured->capture_samples,
                        measured->producer_samples, measured->producer_ms, measured->producer_fps));
    }
    CHECK(stopped.performance == final.performance);
    auto stopped_read = read_frame(live, final.frame);
    CHECK(stopped_read.analysis().completion() == completed_reads[8].lock());
    start();
    auto restarted = await_frame(live, events, final_producer_frame + 1);
    REQUIRE(restarted.frame != final.frame);
    REQUIRE(live.ReadAnalysis(restarted.frame).valid());
    CHECK(stopped_read.analysis().completion() == completed_reads[8].lock());
    stopped_read = {};
    CHECK(completed_reads[8].expired());
    stop();
    return;
  }
  if (inspection) {
    original_read = {};
    REQUIRE(events.Wait([&] { return live.snapshot().save_geometry.bin_extent == bin_extent; }));
    auto materialize = live.BorrowHeldTrainingDocument(retained.frame).materialize;
    REQUIRE(materialize);
    const auto review = materialize(retained.held_selection);
    REQUIRE(review.meaning.candidates.size() == 2);
    CHECK(review.meaning.source.class_domain == state->catalog.domain);
    CHECK_FALSE(review.meaning.candidates[1].decision.training);
    CHECK(review.meaning.candidates[1].proposal_xyxy[0] ==
          review.meaning.candidates[1].proposal_xyxy[2]);
    CHECK(review.meaning.source.bin == bin_path.string());
    const auto& matched = review.meaning.matched_source;
    REQUIRE(matched.has_value() == (match_extent || match_resize));
    CHECK(review.meaning.source.target ==
          (match_extent ? bin_extent : draft.workflows.live.samples.custom));
    CHECK(review.meaning.source.resize ==
          (match_resize ? ImageResizeMode::Stretch : ImageResizeMode::Letterbox));
    if (matched) {
      CHECK(matched->identity == common::io::FileSnapshot::ReadIfRegular(bin_path));
      CHECK(matched->extent == (match_extent ? std::optional{bin_extent} : std::nullopt));
      CHECK(matched->resize ==
            (match_resize ? std::optional{ImageResizeMode::Stretch} : std::nullopt));
    }
    if (raw_slots) {
      CHECK(review.meaning.candidates[0].decision.class_reference == 7);
      CHECK(review.origins.empty());
      CHECK_FALSE(review.meaning.source.save_error.empty());
    } else {
      REQUIRE(review.origins.size() == 1);
      CHECK(review.origins.front().index == media::LiveCandidateIndex{0, 0});
      const auto collection = live.Keep(retained.frame).collection;
      REQUIRE(collection.last);
      const auto failed_collection =
          await_snapshot(live, events, [](const auto& s) { return s.collection.failed > 0; });
      CHECK(failed_collection.collection.saved == 0);
    }
    if (matched) {
      if (match_extent != match_resize) {
        write_bin(match_extent ? bin_extent : VisualExtent{10, 6},
                  match_resize ? ImageResizeMode::Stretch : ImageResizeMode::Letterbox);
        const auto independent = materialize(retained.held_selection);
        CHECK(independent.meaning.source.save_error.empty());
        REQUIRE(independent.meaning.matched_source);
        CHECK(independent.meaning.matched_source->identity ==
              common::io::FileSnapshot::ReadIfRegular(bin_path));
      }
      write_bin({10, 6}, ImageResizeMode::Letterbox);
      const auto changed = materialize(retained.held_selection);
      CHECK_FALSE(changed.meaning.source.save_error.empty());
      CHECK_FALSE(changed.meaning.matched_source);
      CHECK(changed.scene == review.scene);
      CHECK(changed.meaning.candidates == review.meaning.candidates);
    }
    REQUIRE(std::filesystem::remove(bin_path));
    const auto after = materialize(retained.held_selection);
    CHECK_FALSE(after.meaning.matched_source);
    CHECK(after.meaning.source.save_error.empty() == (!raw_slots && !matched));
    CHECK(after.scene == review.scene);
    CHECK(after.meaning.candidates == review.meaning.candidates);
    stop();
    return;
  }
  CHECK(live.StartCollection().collection.phase == media::LiveCollectionPhase::Preparing);
  REQUIRE(events.Wait(
      [&] { return live.snapshot().collection.phase == media::LiveCollectionPhase::Collecting; }));
  CHECK(native_samples->state().phase == media::LiveCollectionPhase::Collecting);
  CHECK_FALSE(live.SavedIdentity(original_read));
  if (real_keep) {
    REQUIRE(retained.held_frame == retained.frame);
    REQUIRE(collecting_event.WaitEntered(5s));
    native_samples->Stop();
    const auto reconnected = live.snapshot().collection;
    CHECK(reconnected.phase == media::LiveCollectionPhase::Idle);
    CHECK(reconnected == native_samples->state());
    collecting_event.Release();
    const auto completion = original_read.analysis().completion();
    REQUIRE(completion);
    REQUIRE(original_read.analysis().analyzed());
    REQUIRE(completion->candidates());
    CHECK(original_read.analysis().regions().data() == completion->candidates()->regions().data());
    media::LiveAnalysisProduct retained_copy{
      media::LiveAnalysisProduct::Storage::Host,
      [](std::size_t, media::LiveAnalysisProduct::Storage) -> std::shared_ptr<void> {
        throw std::bad_alloc{};
      }};
    retained_copy.CopyFrom(original_read.analysis());
    original_read = {};
    CHECK(retained_copy.completion() == completion);
    CHECK(retained_copy.regions().data() == completion->candidates()->regions().data());
    retained_copy.Reset();
    CHECK(completion->candidates()->ready());
    const auto candidate_count = populated_keep ? 2U : 0U;
    REQUIRE(completion->initial()->candidates.size() == candidate_count);
    if (populated_keep) {
      REQUIRE(completion->initial()->policy->revision != original_selection->policy->revision);
      CHECK_FALSE(completion->initial()->candidates[0].training);
    } else
      CHECK(completion->initial() == original_selection);
    const media::LiveTrainingSample training(completion, original_selection);
    const backend::data::SampleGeometry native(
        {7, 3}, {7, 3}, backend::imaging::resample::ImageResizeMode::Stretch);
    std::vector<media::LiveCandidateOrigin> origins;
    std::size_t visited = 0;
    training.VisitCandidates([&](media::LiveTrainingSample::Candidate candidate) {
      ++visited;
      if (const auto object = candidate.Project(native, {}))
        origins.push_back(object->origin);
    });
    REQUIRE(visited == candidate_count);
    if (populated_keep)
      REQUIRE(origins == std::vector<media::LiveCandidateOrigin>{
                           {completion->frame(), completion->generation(), {0, 0}}});
    else
      REQUIRE(origins.empty());
    const auto accepted = live.Keep(retained.frame);
    REQUIRE(accepted.collection.last);
    CHECK(accepted.collection.last->origin == media::LiveSampleOrigin::Kept);
    REQUIRE(events.Wait([&] { return delivered_collection.load() != nullptr; }, 10s));
    const auto terminal = live.snapshot().collection;
    CHECK(terminal.revision == missed_revision);
    CHECK(terminal == *delivered_collection.load());
    CHECK(terminal == native_samples->state());
    const auto saved = live.SavedIdentity(live.ReadAnalysis(retained.frame));
    REQUIRE(saved);
    CHECK(terminal.last == saved);
    CHECK(saved->ordinal == 1);
    CHECK(saved->disposition == media::LiveSampleDisposition::Published);
    {
      auto paired = live.BorrowHeldTrainingDocument(retained.frame);
      REQUIRE(paired.materialize);
      CHECK_THROWS_AS(paired.materialize(retained.held_selection + 1),
                      contracts::InvalidIntentError);
      auto reviewed = paired.materialize(retained.held_selection);
      REQUIRE(paired.exact.valid());
      const auto allocation = paired.exact.pixels.plane(0).plane().allocation;
      paired.exact.pixels = {};
      auto ordinary = live.BorrowDocument(retained.frame);
      REQUIRE(ordinary.valid());
      CHECK(ordinary.document == paired.exact.document);
      REQUIRE(ordinary.image_metadata);
      REQUIRE(paired.exact.image_metadata);
      CHECK(*ordinary.image_metadata == *paired.exact.image_metadata);
      CHECK(ordinary.pixels.plane(0).plane().allocation == allocation);
      CHECK(reviewed.meaning.source.document == paired.exact.document->facts());
      CHECK(reviewed.meaning.source.original == saved);
      CHECK_FALSE(reviewed.meaning.matched_source);
      CHECK(reviewed.meaning.source.resize == ImageResizeMode::Letterbox);
      CHECK(reviewed.meaning.source.policy_revision == original_selection->policy->revision);
      CHECK(reviewed.meaning.source.model == original_model.generation);
      CHECK(reviewed.origins == origins);
      CHECK(reviewed.scene.objects.size() == origins.size());
      REQUIRE(reviewed.meaning.candidates.size() == candidate_count);
      if (populated_keep) {
        REQUIRE(original_selection->candidates.front().display);
        CHECK_FALSE(original_selection->candidates.back().display);
        REQUIRE(ordinary.document->scene.objects.size() == 1);
        CHECK(ordinary.document->scene.objects.front().category == 1);
        REQUIRE(ordinary.document->scene.objects.front().skeleton_nodes.size() == 2);
        CHECK(ordinary.document->scene.objects.front().skeleton_nodes[0].point ==
              contracts::AnnotationPoint{2.25F, 2.5F});
        CHECK(reviewed.meaning.candidates.back().decision == original_selection->candidates.back());
        CHECK_FALSE(reviewed.meaning.candidates.back().decision.training);
        REQUIRE(reviewed.scene.objects.front().skeleton_nodes.size() == 2);
        CHECK(reviewed.scene.objects.front().skeleton_nodes[0].point ==
              contracts::AnnotationPoint{2.25F, 2.5F});
      }
    }
    const auto repeated = live.Keep(retained.frame).collection;
    CHECK(repeated.last == saved);
    CHECK(repeated.saved == 1);
    CHECK(repeated.pending == 0);
    const auto image =
        testsupport::read_rgba_image(std::filesystem::path(saved->path) / "train/000001.png");
    REQUIRE(image.width == 7);
    REQUIRE(image.height == 3);
    for (int i = 0; i < 21; ++i)
      for (int c = 0; c < 3; ++c)
        CHECK(image.pixels.get()[i * 4 + c] == (i == 0 ? 255 : 0));
    const auto frame = nlohmann::json::parse(testsupport::read_text_file(
        std::filesystem::path(saved->path) / "train/000001.provenance.json"));
    CHECK(frame.at("policy_revision") == original_selection->policy->revision);
    CHECK(frame.at("frame") == original_selection->frame.sequence);
    CHECK(frame.at("session") == original_selection->frame.session);
    CHECK(frame.at("model_generation") == original_model.generation);
    const auto labels = std::filesystem::path(saved->path) / "train/000001.jsonl";
    if (populated_keep) {
      const auto index = origins.front().index;
      CHECK(frame.at("objects") ==
            nlohmann::json::array(
                {{{"line", 1}, {"region", index.region}, {"candidate", index.candidate}}}));
      REQUIRE(frame.at("candidates").size() == candidate_count);
      CHECK(frame.at("candidates")[1].at("decision").at("training") == false);
      CHECK(frame.at("candidates")[1].at("decision").at("candidate") == 1);
      const auto row = nlohmann::json::parse(testsupport::read_text_file(labels));
      const nlohmann::json expected{{"class", "person"}, {"bbox_xyxy", {2, 2, 3, 3}},
                                    {"area", 1},         {"iscrowd", false},
                                    {"ignore", false},   {"keypoints", {2.25, 2.5, 2, 0, 0, 0}}};
      CHECK(row == expected);
    } else {
      CHECK(std::filesystem::file_size(labels) == 0);
      CHECK(frame.at("candidates") == nlohmann::json::array());
      CHECK(frame.at("objects") == nlohmann::json::array());
    }
    {
      const auto before = live.BorrowHeldTrainingDocument(retained.frame).materialize;
      const auto held_again = live.Hold({retained.frame});
      REQUIRE(held_again.held_frame == retained.frame);
      REQUIRE(held_again.held_selection != retained.held_selection);
      const auto after = live.BorrowHeldTrainingDocument(retained.frame).materialize;
      REQUIRE(before);
      REQUIRE(after);
      CHECK_THROWS_AS(before(0), contracts::InvalidIntentError);
      CHECK_THROWS_AS(after(retained.held_selection), contracts::InvalidIntentError);
      CHECK_THROWS_AS(before(held_again.held_selection), contracts::InvalidIntentError);
      CHECK(before(retained.held_selection).meaning.source.hold == retained.held_selection);
      CHECK(after(held_again.held_selection).meaning.source.hold == held_again.held_selection);
    }
    stop();
    return;
  }
  CHECK(original_read.selection() == original_read.analysis().decisions());
  CHECK(original_read.selection()->frame == original_read.analysis().frame());
  CHECK(original_read.selection()->model == original_read.model()->generation);
  CHECK(original_read.selection()->policy->catalog.artifact == artifact);
  CHECK(original_read.selection()->policy->catalog.catalog == state->catalog.catalog);
  CHECK(original_read.model()->model == current_configuration()->slots[0]->model);
  CHECK(original_read.model()->task == ModelTask::Keypoints);
  const auto original_allocation = original_read.image().plane(0).plane().allocation;
  original_read = {};
  CHECK(live.StopCollection().collection.phase == media::LiveCollectionPhase::Idle);
  CHECK(live.snapshot().collection.saved == 0);
  CHECK_FALSE(std::filesystem::exists(draft.workflows.live.samples.destination));
  // Each worker owns its raw read until the capture has stopped and restarted on another GPU.
  testsupport::TestGate retained_analysis("original model and selection through capture restart");
  auto analysis_reader = testsupport::launch_async([&] {
    const auto read = live.ReadAnalysis(retained.frame);
    retained_analysis.ArriveAndWait();
    testsupport::require_condition(read.valid(),
                                   "Original analysis expired during capture restart");
    return std::tuple{read.image().plane(0).plane().allocation, read.model(), read.selection()};
  });
  testsupport::AwaitedTestGate analysis_acquired(retained_analysis, 2s);
  testsupport::TestGate retained_document("paired document through capture restart");
  auto document_reader = testsupport::launch_async([&] {
    const auto read = live.BorrowDocument(retained.frame);
    retained_document.ArriveAndWait();
    testsupport::require_condition(read.valid(),
                                   "Original paired image expired during capture restart");
    const auto& clean = read.pixels.plane(0);
    return std::tuple{clean.plane().allocation, clean.device(), read.document->facts(),
                      read.image_metadata};
  });
  testsupport::AwaitedTestGate document_acquired(retained_document, 2s);
  edit("workflows.predict.request.threshold", 1.0);
  {
    std::scoped_lock lock(admitted_mutex);
    REQUIRE(admitted);
    CHECK(admitted->slots[0]->model.selection.artifact == original);
    CHECK(admitted->slots[0]->model.selection.key.workflow == contracts::FeatureId::Live);
    CHECK(replacements == 1);
    CHECK(state->rate_sets == 1);
    CHECK_FALSE(admitted_stop.stop_requested());
  }
  const auto ready = [&](std::uint64_t generation) {
    state->ready_generation = generation;
    live.SettingsChanged();
    const auto snapshot = await_snapshot(live, events, [=](const auto& s) {
      return s.admitted_model && s.admitted_model->generation == generation;
    });
    REQUIRE(snapshot.model_phase == LiveModelPhase::Ready);
    return *snapshot.admitted_model;
  };
  const auto first_ready = ready(4);
  const auto observed_catalog = live.snapshot().catalog;
  REQUIRE(observed_catalog.rows == 1);
  std::optional<LiveCatalogCursor> page_cursor = LiveCatalogCursor{observed_catalog.revision};
  catalog::ClassKeypointSchema assembled;
  while (page_cursor) {
    const auto page = live.ReadCatalog(*page_cursor);
    CHECK(page.slot_mask == 1U);
    REQUIRE(page.key == media::LiveCompiledPolicy::Key(*state->catalog.catalog, 0));
    CHECK(page.color == annotation_class_palette(observed_catalog.rows).at(page.cursor.row));
    REQUIRE(page.schema.names.size() <= 16);
    frameworks::reflection::visit_materialized_members<catalog::ClassKeypointSchema>(
        [&]<class Member>(const auto&) {
          (assembled.*Member::pointer).append_range(page.schema.*Member::pointer);
        });
    page_cursor = page.next;
  }
  CHECK(assembled == joints);
  CHECK_THROWS_AS(live.ReadCatalog({observed_catalog.revision, 0, 1}),
                  contracts::InvalidIntentError);
  CHECK(first_ready.model == current_configuration()->slots[0]->model);
  CHECK(first_ready.task == ModelTask::Keypoints);
  CHECK_FALSE(first_ready.has_masks);
  CHECK_FALSE(first_ready.has_keypoints);
  const auto original_image = live.ImageSnapshot(retained.frame);
  REQUIRE(original_image);
  REQUIRE(original_image->analyzed);
  CHECK(original_image->model_generation == 4);
  capture_generation = 5;
  // CLEANUP-IGNORE: This waits for capture/catalog replacement; the matching notification prefix instead waits for model-performance reset.
  live.SettingsChanged();
  REQUIRE(events.Wait([&] {
    std::lock_guard lock(observation_mutex);
    return first_capture_change.has_value();
  }));
  {
    std::lock_guard lock(observation_mutex);
    const auto& [reported, physical] = *first_capture_change;
    REQUIRE(reported.admitted_model);
    CHECK(reported.capture.cadence.negotiated == backend::media::capture::SourceRate{60, 1});
    CHECK(reported.admitted_model->generation == 5);
    if (hold_next)
      CHECK(live.ReadCatalog({observed_catalog.revision}).key ==
            media::LiveCompiledPolicy::Key(*state->catalog.catalog, 0));
    else
      CHECK_THROWS_AS(live.ReadCatalog({observed_catalog.revision}), contracts::BusyError);
    CHECK(reported.admitted_model->task == first_ready.task);
    // Model admission can advance the control revision again in the same worker
    // turn. The native sample at delivery must still be the retained output.
    CHECK(physical.revision >= reported.revision);
    CHECK(physical.completed_frames == reported.completed_frames);
    CHECK(physical.frame == retained.frame);
  }
  const auto old_image = live.ImageSnapshot(retained.frame);
  REQUIRE(old_image);
  CHECK(old_image->model_generation == 4);
  REQUIRE(live.Hold({retained.frame}).held_frame == retained.frame);
  auto pinned = read_frame(live, retained.frame);
  REQUIRE(pinned.model());
  CHECK(pinned.selection() == original_selection);
  CHECK(pinned.model()->generation == 4);
  CHECK(original_model.generation == 4);
  CHECK(original_model.model == first_ready.model);
  (void)live.Resume();
  CHECK(pinned.valid());
  pinned = {};
  capture_generation = 0;
  stop();
  {
    std::scoped_lock lock(admitted_mutex);
    CHECK(admitted_stop.stop_requested());
  }
  state->model_failed = true;
  const auto stops = state->stops.load();
  start();
  REQUIRE(events.Wait([&] { return failed.load(); }));
  CHECK(state->stops == stops);
  const auto failed_frame = await_snapshot(
      live, events, [&](const auto& s) { return s.completed_frames > retained.completed_frames; });
  CHECK(failed_frame.running);
  CHECK(failed_frame.model_phase == LiveModelPhase::Failed);
  CHECK(state->started_path == "/dev/video72");
  CHECK(state->started_selection == saved_transport);
  CHECK(live.BorrowFrame().plane(0).device() == 0);
  CHECK(numa_node == launch.numa_node);
  CHECK_FALSE(failed_frame.admitted_model);
  stop();
  const auto last_raw = live.snapshot();
  edit("workflows.live.request.device_id", std::int64_t{9});
  CHECK_THROWS_AS(live.Start({}), contracts::UnavailableError);
  CHECK(live.snapshot().frame == last_raw.frame);
  edit("workflows.live.request.device_id", std::int64_t{0});
  {
    std::scoped_lock lock(admitted_mutex);
    CHECK(admitted->slots[0]->model.selection.artifact == original);
    CHECK(model.selection().key.workflow == contracts::FeatureId::Predict);
  }
  retained_document.Release();
  retained_analysis.Release();
  const auto [image_allocation, source_device, document_facts, paired_metadata] =
      testsupport::await_test_future(document_reader, "retained document observations");
  CHECK(image_allocation == original_allocation);
  CHECK(source_device == 1);
  CHECK(document_facts == retained.document);
  REQUIRE(paired_metadata);
  CHECK(std::holds_alternative<mmltk::frameworks::serialization::wire::Value::Array>(
      paired_metadata->storage));
  const auto [analysis_allocation, model_facts, selection] =
      testsupport::await_test_future(analysis_reader, "retained analysis observations");
  CHECK(analysis_allocation == original_allocation);
  REQUIRE(model_facts);
  CHECK(model_facts->generation == 4);
  CHECK(model_facts->model == first_ready.model);
  CHECK(model_facts->model.selection.artifact == original);
  CHECK(model_facts->task == ModelTask::Keypoints);
  REQUIRE(selection);
  CHECK(selection == original_selection);
  CHECK(selection->policy->catalog.artifact->file == prepared.installed.proof->file());
  state->model_failed = false;
  auto held = live.BorrowDocument(last_raw.frame);
  REQUIRE(held.valid());
  const auto check_stopped_product = [&] {
    CHECK(live.snapshot().frame == last_raw.frame);
    CHECK(live.snapshot().document == last_raw.document);
    REQUIRE(held.valid());
    const auto document = held.document;
    const auto metadata = held.image_metadata;
    const auto address = held.pixels.plane(0).plane().data;
    held = {};
    auto current = live.BorrowDocument(last_raw.frame);
    REQUIRE(current.valid());
    CHECK(current.document == document);
    REQUIRE(current.image_metadata);
    REQUIRE(metadata);
    CHECK(*current.image_metadata == *metadata);
    CHECK(current.pixels.plane(0).plane().data == address);
    held = std::move(current);
  };
  state->on_start = [](auto, auto) {
    throw std::runtime_error("open /dev/video72: device disconnected");
  };
  static_cast<void>(live.Start({.source = LiveSource::VideoDevice, .extent = {7, 3}}));
  const auto refusal =
      testsupport::await_test_promise(unplugged, "recoverable camera startup refusal");
  CHECK_FALSE(refusal.snapshot.running);
  CHECK(refusal.snapshot.capture.mode == LiveCaptureMode::Failed);
  check_stopped_product();
  edit("workflows.live.request.device_id", std::int64_t{1});
  state->on_start = [&](std::shared_ptr<const LiveAnalysisConfiguration>,
                        std::stop_token cancellation) {
    entered = true;
    events.notify();
    std::mutex mutex;
    std::condition_variable_any cancelled;
    std::unique_lock lock(mutex);
    cancelled.wait(lock, cancellation, [] { return false; });
  };
  const auto completed = live.snapshot().completed_frames;
  start();
  stop();
  CHECK(live.snapshot().completed_frames == completed);
  check_stopped_product();
  held = {};
  state->on_start = {};
  edit("workflows.live.request.device_id", std::int64_t{0});
  const auto select_model = [&](const std::string& path) {
    edit("workflows.live.request.onnx_path",
         mmltk::frameworks::serialization::wire::FlatValue::text(
             path, mmltk::frameworks::reflection::kMaximumPathBytes)
             .value());
  };
  select_model(replacement);
  start_camera_frame(live, *state, {7, 3});
  REQUIRE(events.Wait([&] {
    const auto config = current_configuration();
    return config && config->slots[0]->model.selection.artifact == replacement;
  }));
  CHECK(live.snapshot().running);
  auto obsolete = current_configuration();
  testsupport::TestGate acquiring{"superseded acquisition"};
  hold_acquisition = &acquiring;
  auto late = testsupport::launch_async([obsolete] { return obsolete->slots[0]->prepare({}, {}); });
  const auto release = release_on_exit(acquiring);
  REQUIRE(acquiring.WaitEntered(2s));
  select_model(original);
  REQUIRE(events.Wait([&] { return current_configuration() != obsolete; }));
  REQUIRE(current_configuration()->slots[0]->prepare({}, {}).installed.proof);
  acquiring.Release();
  REQUIRE(testsupport::await_test_future(late, "superseded preparation").installed.proof);
  const auto latest = ready(7);
  CHECK(latest.model.selection.artifact == original);
  CHECK(latest.task == ModelTask::Keypoints);
  if (selection_case == SelectionCase::Following) {
    const auto first = current_configuration()->slots[0];
    const auto added =
        settings.LiveSlot({contracts::LiveSlotOperation::Add, 2, settings.snapshot().revision});
    live.SettingsChanged();
    REQUIRE(events.Wait([&] { return current_configuration()->slots[2] != nullptr; }));
    const auto both = current_configuration();
    CHECK(added.settings_state.workflows.live.slot == 2);
    CHECK(both->slots[0] == first);
    CHECK_FALSE(both->slots[1]);
    CHECK_FALSE(both->slots[3]);
    CHECK(both->slots[2]->model.selection.key.preset == "rf-detr-seg-nano");
    const auto selected =
        settings.LiveSlot({contracts::LiveSlotOperation::Select, 0, added.revision});
    CHECK(selected.live_policy_version == added.live_policy_version);
    CHECK(selected.live_membership_version == added.live_membership_version);
    CHECK(ready(8).model == first->model);
    CHECK(current_configuration() == both);
    const auto partial = live.snapshot();
    REQUIRE(partial.model_slots.size() == 2);
    CHECK(partial.model_slots[0].phase == LiveModelPhase::Ready);
    REQUIRE(partial.model_slots[0].admitted_model);
    CHECK(partial.model_slots[0].admitted_model->model == first->model);
    CHECK(partial.model_slots[0].admitted_model->generation == 8);
    CHECK(partial.model_slots[1].slot == 2);
    CHECK(partial.model_slots[1].phase == LiveModelPhase::Failed);
    CHECK(partial.model_slots[1].error == "Slot preparation refused");
    CHECK_FALSE(partial.model_slots[1].admitted_model);
    admission.malformed_failure = true;
    live.SettingsChanged();
    const auto malformed = await_snapshot(live, events, [&](const auto& s) {
      return s.model_slots.at(1).error != partial.model_slots[1].error;
    });
    const auto& error = malformed.model_slots.at(1).error;
    CHECK(error.starts_with("Slot preparation refused é\xef\xbf\xbd"));
    CHECK(error.size() == kVisualFailureByteCapacity - 1);
    CHECK(error.ends_with('x'));
    const auto acquisitions = state->acquisitions.load();
    live.SettingsChanged();
    // An unchanged refusal must allow the next acquire instead of republishing
    // a model update on every continuation.
    REQUIRE(state->changed.Wait([&] { return state->acquisitions > acquisitions; }));
    CHECK(live.snapshot().model_slots.at(1).error == error);
  }
  live.Shutdown();
}

TEST_CASE(
    "Live installs its own selection during capture and cancels partial starts without replacing "
    "retained products") {
  exercise_live_selection(GENERATE(
      SelectionCase::Following, SelectionCase::Held, SelectionCase::KeepEmpty,
      SelectionCase::KeepPopulated, SelectionCase::InspectRaw, SelectionCase::InspectRejected,
      SelectionCase::MatchExtent, SelectionCase::MatchResize, SelectionCase::MatchBoth));
}

TEST_CASE("Live reports the final committed producer measurements from a finite capture",
          "[controller][live][cuda]") {
  exercise_live_selection(SelectionCase::ProducerCadence);
}

TEST_CASE("Live reads one effective policy across preview persistence and invalidation",
          "[controller][live][settings]") {
  testsupport::ScopedTempDir root{"live-effective-policy"};
  testsupport::TestGate notifying{"Settings installed during Live policy commit"};
  std::atomic_bool pause_notification = false;
  LiveSystem* receiver = nullptr;
  SettingsSystem settings{[&](SettingsSystem::event_type) {
    if (receiver)
      receiver->SettingsChanged();
    if (pause_notification.exchange(false))
      notifying.ArriveAndWait();
  }};
  REQUIRE(settings.Load(services::SettingsLocation{(root / "settings.json").string()}).applied());
  LiveSystem live{
    kDevice, fixture_live_factory(std::make_shared<FakeImageBackend>(), {}), {}, {}, &settings};
  receiver = &live;
  media::LiveClassEdit insert;
  insert.value = media::LiveClassOverride{{3, {"selected"}}, .375F};
  const auto base = settings.CommitLivePolicy(settings.live_policy_candidate().version, insert);
  REQUIRE(base.policy.gain == 2.F);
  const auto preview =
      live.EditPolicy({base.version, media::LiveEditDelivery::Preview, media::LiveGainEdit{3}});
  std::promise<LivePolicyRead> initial_read, installed_read;
  std::atomic_bool mixed = false;
  std::jthread reader{[&](std::stop_token stopped) {
    initial_read.set_value(live.EffectivePolicy());
    bool installed_seen = false;
    while (!stopped.stop_requested()) {
      auto read = live.EffectivePolicy();
      if (read.policy.gain != 3 || read.policy.classes != base.policy.classes ||
          read.edit_revision < preview.policy_revision ||
          (read.settings_version == base.version &&
           read.edit_revision != preview.policy_revision) ||
          (read.inherited_confidence != .75F &&
           (read.inherited_confidence != base.inherited_confidence ||
            read.settings_version != base.version)))
        mixed = true;
      if (!installed_seen && read.settings_version != base.version) {
        installed_read.set_value(std::move(read));
        installed_seen = true;
      }
    }
  }};
  const auto before = testsupport::await_test_promise(initial_read, "effective preview");
  REQUIRE(before.policy.gain == 3.F);
  REQUIRE(before.settings_version == base.version);
  REQUIRE(before.edit_revision == preview.policy_revision);
  contracts::SettingsUpdateRequest confidence;
  confidence.updates.push_back({"workflows.live.display.confidence", .75});
  REQUIRE(settings.Update(std::move(confidence)).live_policy_version == base.version);
  const auto adjusted = live.EffectivePolicy();
  CHECK(adjusted.edit_revision == before.edit_revision);
  CHECK(adjusted.settings_version == before.settings_version);
  CHECK(adjusted.inherited_confidence == .75F);
  CHECK(adjusted.policy == before.policy);
  CHECK(before.inherited_confidence == media::kDefaultLiveConfidence);
  CHECK(before.SameVersions(adjusted.settings_version, adjusted.edit_revision));
  CHECK_FALSE(before.SameReceipt(adjusted));
  CHECK(adjusted.SameReceipt(base.version, preview.policy_revision, .75F));
  CHECK_FALSE(adjusted.SameReceipt(base.version + 1, preview.policy_revision, .75F));
  CHECK_FALSE(adjusted.SameReceipt(base.version, preview.policy_revision + 1, .75F));
  pause_notification = true;
  auto commit = testsupport::launch_async([&] {
    return live.EditPolicy({base.version, media::LiveEditDelivery::Commit, media::LiveGainEdit{3}});
  });
  {
    testsupport::AwaitedTestGate held{notifying, 2s};
    const auto during =
        testsupport::await_test_promise(installed_read, "read while commit notification is held");
    CHECK(during.settings_version == settings.live_policy_candidate().version);
    CHECK(during.edit_revision == preview.policy_revision);
    CHECK(during.policy.gain == 3.F);
    CHECK(during.inherited_confidence == adjusted.inherited_confidence);
  }
  const auto committed = testsupport::await_test_future(commit, "Live policy commit");
  const auto after = live.EffectivePolicy();
  reader.request_stop();
  reader.join();
  CHECK_FALSE(mixed);
  REQUIRE(after.policy.gain == 3.F);
  REQUIRE(after.settings_version > base.version);
  REQUIRE(after.edit_revision == committed.policy_revision);
  REQUIRE(after.edit_revision > preview.policy_revision);
  const auto editing = live.EditPolicy(
      {after.settings_version, media::LiveEditDelivery::Preview, media::LiveGainEdit{6}});
  REQUIRE(live.EffectivePolicy().policy.gain == 6.F);
  live.SetInputPeer(72);
  const auto detached = live.EffectivePolicy();
  CHECK(detached.settings_version == after.settings_version);
  CHECK(detached.edit_revision > editing.policy_revision);
  CHECK(detached.policy.gain == 3.F);
  CHECK(detached.inherited_confidence == adjusted.inherited_confidence);
  const auto last_preview = live.EditPolicy(
      {after.settings_version, media::LiveEditDelivery::Preview, media::LiveGainEdit{5}});
  media::LiveLayerEdit add;
  add.value = media::LiveAssistLayer{.id = {53}};
  auto authoring = *add.value;
  authoring.binding = media::LiveSpatialBinding{LiveSource::Screen, {1, 1}, {4, 4}, {0, 0, 4, 4}};
  authoring.recipe.connected = true;
  authoring.recipe.color.enabled = true;
  add.value = authoring;
  (void)live.EditPolicy({after.settings_version, media::LiveEditDelivery::Preview, add});
  media::LiveSeedEdit injected;
  injected.layer = authoring.id;
  injected.value = backend::imaging::AssistSeed{backend::imaging::AssistSeedOperation::Add, 2, 2};
  CHECK_THROWS_AS(
      live.EditPolicy({after.settings_version, media::LiveEditDelivery::Commit, injected}),
      contracts::InvalidIntentError);
  auto replace_layer = add;
  replace_layer.operation = media::LiveListOperation::Replace;
  replace_layer.value->recipe.seeds.push_back(*injected.value);
  CHECK_THROWS_AS(
      live.EditPolicy({after.settings_version, media::LiveEditDelivery::Preview, replace_layer}),
      contracts::InvalidIntentError);
  (void)live.EditPolicy({after.settings_version, media::LiveEditDelivery::Cancel});
  (void)live.EditPolicy(
      {after.settings_version, media::LiveEditDelivery::Preview, media::LiveGainEdit{5}});
  const auto replacement =
      settings.CommitLivePolicy(after.settings_version, media::LiveGainEdit{1});
  const auto changed = live.EffectivePolicy();
  CHECK(changed.settings_version == replacement.version);
  CHECK(changed.edit_revision > last_preview.policy_revision);
  CHECK(changed.policy == replacement.policy);
  media::LiveClassEdit reset;
  reset.operation = media::LiveListOperation::Reset;
  (void)live.EditPolicy({changed.settings_version, media::LiveEditDelivery::Preview, reset});
  const auto inheriting = live.EffectivePolicy();
  CHECK(inheriting.policy.classes.empty());
  CHECK(inheriting.inherited_confidence == adjusted.inherited_confidence);
  contracts::SettingsUpdateRequest model;
  model.updates.push_back(
      {"workflows.live.engine",
       static_cast<std::uint64_t>(backend::models::rfdetr::InferenceArtifactKind::Onnx)});
  REQUIRE(settings.Update(std::move(model)).live_policy_version > inheriting.settings_version);
  const auto rebound = live.EffectivePolicy();
  CHECK(rebound.policy.classes == base.policy.classes);
  CHECK(rebound.inherited_confidence == inheriting.inherited_confidence);
  CHECK(inheriting.policy.classes.empty());
}

void use_capture_save_size(SettingsSystem& settings,
                           contracts::SettingsUpdateRequest request = {}) {
  request.updates.push_back(
      {"workflows.live.samples.size", static_cast<std::uint64_t>(media::LiveSaveSize::Capture)});
  (void)settings.Update(std::move(request));
}

TEST_CASE("Live save geometry resolves the selected bin and falls back independently of capture",
          "[controller][live][geometry]") {
  namespace data = backend::data;
  using backend::imaging::resample::ImageResizeMode;
  testsupport::ScopedTempDir root{"live-save-geometry"};
  SettingsSystem settings;
  DatasetSystem dataset{settings, [] { return std::make_unique<ArtifactDatasetRuntime>(); }};
  LiveSystem live{kDevice, fixture_live_factory(std::make_shared<FakeImageBackend>(), {}),
                  {},      {},
                  nullptr, nullptr,
                  {},      &dataset};
  auto draft = contracts::default_gui_settings_state();
  draft.workflows.train.request.train_compiled_path = root / "missing.bin";
  auto selection = contracts::live_save_selection(draft, {120, 87});
  CHECK(live.ResolveSaveGeometry(selection).phase == LiveSaveGeometryPhase::Failed);
  selection.format.size = media::LiveSaveSize::Capture;
  auto resolved = live.ResolveSaveGeometry(selection);
  CHECK(resolved.phase == LiveSaveGeometryPhase::Ready);
  CHECK(resolved.extent == selection.crop);
  CHECK(resolved.Ready());
  CHECK(media::live_save_target(resolved.size, resolved.extent, {35, 71}) == VisualExtent{35, 71});
  CHECK(resolved.resize == backend::imaging::resample::ImageResizeMode::Letterbox);
  selection.crop = {};
  CHECK(live.ResolveSaveGeometry(selection).phase == LiveSaveGeometryPhase::Pending);
  selection.format.size = media::LiveSaveSize::Custom;
  selection.format.custom = {55, 99};
  selection.format.resize = media::LiveResizePreference::Stretch;
  resolved = live.ResolveSaveGeometry(selection);
  CHECK(resolved.extent == selection.format.custom);
  CHECK(media::live_save_target(resolved.size, resolved.extent, {35, 71}) == VisualExtent{55, 99});
  CHECK(resolved.resize == backend::imaging::resample::ImageResizeMode::Stretch);
  const auto path = root / "reference.bin";
  const auto layout = data::compute_file_layout(1, 29 * 41 * 3 * sizeof(float));
  const std::array<std::string, 1> names{"red"};
  const auto header = data::make_file_header(
      {1, 29, 41, 3, 0, layout.image_stride, ImageResizeMode::Stretch}, names, layout);
  (void)data::testsupport::create_compiled_fixture_file(path, header);
  draft.workflows.live.samples.bin_override = path.string();
  selection = contracts::live_save_selection(draft, {120, 87});
  resolved = live.ResolveSaveGeometry(selection);
  CHECK(resolved.phase == LiveSaveGeometryPhase::Ready);
  CHECK(resolved.explicit_bin);
  CHECK(resolved.source.compiled_source == path.string());
  CHECK(resolved.extent == VisualExtent{29, 41});
  CHECK(media::live_save_target(resolved.size, resolved.extent, {35, 71}) == VisualExtent{29, 41});
  CHECK(resolved.bin_extent == resolved.extent);
  CHECK(resolved.resize == ImageResizeMode::Stretch);
  const auto location = test_support::install_settings(root.path(), draft);
  SettingsSystem installed{{}, {{.ordinal = 0, .name = "test"}}};
  REQUIRE(installed.Load(location).applied());
  TestNotification events;
  testsupport::TestGate chooser{"new monitor selection"};
  ControlledCamera controlled;
  auto& camera = controlled.state;
  testsupport::TestGate resolving{"previous Live geometry request"};
  std::atomic_bool hold_resolution{}, stale_geometry{};
  const auto obsolete = (root / "old-selection.bin").string();
  LiveSystem stopped{
    kDevice,
    controlled.Factory(),
    [&](LiveSystem::event_type event) {
      if (auto changed = std::get_if<LiveChanged>(&event);
          changed && changed->snapshot.save_geometry.source.compiled_source == obsolete) {
        if (changed->snapshot.save_geometry.phase == LiveSaveGeometryPhase::Pending &&
            hold_resolution.exchange(false))
          resolving.ArriveAndWait();
        else if (changed->snapshot.save_geometry.phase != LiveSaveGeometryPhase::Pending)
          stale_geometry = true;
      }
      events.notify();
    },
    {},
    &installed,
    nullptr,
    {},
    &dataset};
  const auto resolve_release = release_on_exit(resolving);
  REQUIRE(events.Wait([&] {
    const auto snapshot = stopped.snapshot();
    return !snapshot.running && snapshot.save_geometry.phase == LiveSaveGeometryPhase::Ready &&
           snapshot.save_geometry.extent == VisualExtent{29, 41};
  }));
  CHECK_THROWS_AS(stopped.StartCollection(), contracts::UnavailableError);
  CHECK(stopped.StopCollection().collection.phase == media::LiveCollectionPhase::Idle);
  const auto select_bin = [&](const std::string& name) {
    contracts::SettingsUpdateRequest request;
    request.updates.push_back(
        {"workflows.live.samples.bin_override", frameworks::serialization::wire::FlatValue::text(
                                                    name, frameworks::reflection::kMaximumPathBytes)
                                                    .value()});
    (void)installed.Update(std::move(request));
    stopped.SettingsChanged();
  };
  hold_resolution = true;
  select_bin(obsolete);
  REQUIRE(resolving.WaitEntered(2s));
  select_bin(path.string());
  resolving.Release();
  REQUIRE(events.Wait([&] {
    auto g = stopped.snapshot().save_geometry;
    return g.source.compiled_source == path.string() && g.phase == LiveSaveGeometryPhase::Ready;
  }));
  CHECK_FALSE(stale_geometry);
  use_capture_save_size(installed);
  stopped.SettingsChanged();
  camera->observe_capture = [](auto& facts) {
    facts.committed = {0, 0, 7, 3};
  };
  start_camera_frame(stopped, *camera, {7, 3});
  REQUIRE(
      events.Wait([&] { return stopped.snapshot().save_geometry.extent == VisualExtent{7, 3}; }));
  stop_and_wait(stopped, events);
  const auto chooser_release = release_on_exit(chooser);
  camera->on_start = chooser.borrowed_wait();
  camera->observe_capture = [](auto& facts) {
    facts.source = LiveSource::Screen;
    facts.mode = LiveCaptureMode::Selecting;
  };
  auto choosing = stopped.Start({.source = LiveSource::Screen});
  REQUIRE(choosing.save_geometry.phase == LiveSaveGeometryPhase::Pending);
  CHECK_FALSE(choosing.save_geometry.extent.valid());
  REQUIRE(chooser.WaitEntered(2s));
  CHECK(stopped.snapshot().save_geometry.phase == LiveSaveGeometryPhase::Pending);
  chooser.Release();
  stop_and_wait(stopped, events);
  std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
  resolved = live.ResolveSaveGeometry(selection);
  CHECK(resolved.phase == LiveSaveGeometryPhase::Failed);
  CHECK_FALSE(resolved.detail.empty());
  CHECK_FALSE(live.snapshot().running);
}

TEST_CASE("Live joins a started replacement before reporting incumbent GPU retirement failure") {
  const bool old_released = GENERATE(false, true);
  const bool replacement_released = GENERATE(false, true);
  const bool borrowed_incumbent = GENERATE(false, true);
  CAPTURE(old_released, replacement_released, borrowed_incumbent);

  class RetiringCamera final : public ControlledLiveAlgorithm {
  public:
    RetiringCamera(std::shared_ptr<ControlledLiveCapture> state, bool safe)
        : ControlledLiveAlgorithm(std::move(state)),
          result_{safe,
                  std::make_exception_ptr(std::runtime_error("previous GPU retirement failed"))} {}

    Release ReleaseReceiverResources() noexcept override { return result_; }

  private:
    Release result_;
  };

  testsupport::ScopedTempDir root{"live-retiring-gpu"};
  const auto location =
      test_support::install_settings(root.path(), contracts::default_gui_settings_state());
  // CLEANUP-IGNORE: Independent migration and failed-retirement scenarios construct their own Settings owner with the same two-device inventory.
  SettingsSystem settings{
    {}, {{.ordinal = 0, .name = "First GPU"}, {.ordinal = 1, .name = "Second GPU"}}};
  REQUIRE(settings.Load(location).applied());
  auto backend = std::make_shared<FakeImageBackend>();
  auto original = std::make_shared<ControlledLiveCapture>();
  auto replacement = std::make_shared<ControlledLiveCapture>();
  if (!replacement_released)
    replacement->stop_status = {backend::media::capture::StatusCode::kCudaError,
                                "replacement camera cleanup unproved"};
  auto incumbent = fixture_live_factory(
      backend, [=] { return std::make_unique<RetiringCamera>(original, old_released); }, 2);
  auto next = ControlledCamera{backend, replacement}.Factory(2);
  TestNotification events;
  std::promise<LiveFailed> failure;
  std::mutex observations_mutex;
  std::vector<int> runtime_devices;
  std::vector<std::string> failures;
  LiveSystem live{kDevice,
                  [&](auto device, const auto& config, auto revisions) {
                    {
                      std::lock_guard lock(observations_mutex);
                      runtime_devices.push_back(device.device);
                    }
                    return (device.device == 0 ? incumbent : next)(device, config,
                                                                   std::move(revisions));
                  },
                  [&](LiveSystem::event_type event) {
                    if (auto* failed = std::get_if<LiveFailed>(&event)) {
                      std::lock_guard lock(observations_mutex);
                      failures.push_back(failed->detail);
                      if (failures.size() == 1)
                        failure.set_value(std::move(*failed));
                    }
                    events.notify();
                  },
                  {},
                  &settings};
  start_camera_frame(live, *original, {7, 3});
  const auto first = await_frame(live, events, 1);
  stop_and_wait(live, events);
  if (borrowed_incumbent) {
    auto held = std::make_shared<VisualDocumentRead>(live.BorrowDocument(first.frame));
    REQUIRE(held->valid());
    // The incumbent retires first. Release its reader as the new capture joins.
    replacement->on_stop = [held] {
      *held = {};
    };
  }
  contracts::SettingsUpdateRequest request;
  request.updates.push_back({.path = "workflows.live.request.device_id", .value = std::int64_t{1}});
  REQUIRE(settings.Update(std::move(request)).settings_state.workflows.live.request.device_id == 1);
  start_camera_frame(live, *replacement, {7, 3});
  const auto failed = testsupport::await_test_promise(failure, "failed GPU handoff");
  CHECK_FALSE(failed.snapshot.running);
  CHECK_FALSE(live.snapshot().frame.valid());
  CHECK(failed.snapshot.completed_frames == first.completed_frames);
  CHECK(failed.detail.contains("previous GPU retirement failed"));
  CHECK(original->stops == 1);
  CHECK(replacement->stops == 1);
  CHECK(replacement->captures == 0);
  if (old_released && replacement_released) {
    start_camera_frame(live, *replacement, {7, 3});
    LiveSnapshot retry;
    const bool recovered = events.Wait([&] {
      retry = live.snapshot();
      return retry.completed_frames == 2 || !retry.running;
    });
    {
      std::lock_guard lock(observations_mutex);
      CAPTURE(runtime_devices, failures);
      REQUIRE(recovered);
      REQUIRE(retry.running);
      REQUIRE(retry.completed_frames == 2);
      CHECK(runtime_devices == std::vector<int>{0, 1, 1});
    }
    stop_and_wait(live, events);
  } else {
    CHECK_THROWS_AS(live.Start({.source = LiveSource::VideoDevice, .extent = {7, 3}}),
                    contracts::BusyError);
  }
}

TEST_CASE("Live display proof belongs to the current browser peer throughout a running capture") {
  class TimedCamera final : public ControlledLiveAlgorithm {
  public:
    using ControlledLiveAlgorithm::ControlledLiveAlgorithm;

    LiveModelState ModelState() const override {
      auto state = ControlledLiveAlgorithm::ModelState();
      state.performance.timing.source_session = 1;
      state.performance.timing.newest_ordinal = 1;
      return state;
    }

    std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed) override {
      auto output = ControlledLiveAlgorithm::AcquireOutput(observed);
      if (output)
        output->arrival = {1, 1, common::system::steady_clock_now_ns()};
      return output;
    }
  };

  auto state = std::make_shared<ControlledLiveCapture>();
  TestNotification events;
  const auto receipt_thread = std::this_thread::get_id();
  std::size_t receipt_events = 0;
  LiveSystem live{kDevice,
                  fixture_live_factory(
                      std::make_shared<FakeImageBackend>(),
                      [state] { return std::make_unique<TimedCamera>(state); }, 2),
                  [&](LiveSystem::event_type) {
                    if (std::this_thread::get_id() == receipt_thread)
                      ++receipt_events;
                    events.notify();
                  },
                  {},
                  nullptr,
                  nullptr,
                  {.capture_width = 7, .capture_height = 3}};
  live.SetInputPeer(3);
  start_camera_frame(live, *state, {7, 3});
  const auto frame = await_frame(live, events, 1).frame;
  using Status = media::LivePresentationStatus;
  const auto receipt = [&](std::uint64_t peer, std::uint64_t texture, Status status) {
    const auto now = common::system::steady_clock_now_ns();
    const auto stamp = status == Status::Presented ? now : 0;
    live.ObservePresentation({1, frame.revision, stamp, status, peer, texture, now, now, 1});
    return live.snapshot();
  };
  const auto initial = receipt(3, 8, Status::Presented);
  REQUIRE(initial.performance.timing.display_frames_behind == 0);
  const auto initial_events = receipt_events;
  CHECK(receipt(3, 9, Status::Presented).revision == initial.revision);
  CHECK(receipt_events == initial_events);
  const auto unmatched = receipt(3, 10, Status::Unmatched);
  REQUIRE(unmatched.revision > initial.revision);
  CHECK(unmatched.performance.timing.presentation == Status::Unmatched);
  CHECK_FALSE(unmatched.performance.timing.display_frames_behind);
  CHECK(receipt_events == initial_events + 1);
  CHECK(receipt(3, 11, Status::Unmatched).revision == unmatched.revision);
  CHECK(receipt(3, 12, Status::Unmatched).revision == unmatched.revision);
  CHECK(receipt_events == initial_events + 1);
  const auto lost = receipt(3, 13, Status::Lost);
  CHECK(lost.revision > unmatched.revision);
  CHECK(lost.performance.timing.presentation == Status::Lost);
  CHECK(receipt_events == initial_events + 2);
  CHECK(receipt(3, 14, Status::Lost).revision == lost.revision);
  CHECK(receipt(3, 15, Status::Lost).revision == lost.revision);
  CHECK(receipt_events == initial_events + 2);
  // The quiet losses still advanced texture ordering in the receiver.
  CHECK(receipt(3, 14, Status::Presented).revision == lost.revision);
  CHECK(receipt_events == initial_events + 2);
  const auto recovered = receipt(3, 16, Status::Presented);
  CHECK(recovered.revision > lost.revision);
  CHECK(recovered.performance.timing.display_frames_behind == 0);
  CHECK(receipt_events == initial_events + 3);
  live.SetInputPeer(0);
  REQUIRE_FALSE(live.snapshot().performance.timing.display_frames_behind);
  live.SetInputPeer(7);
  const auto replacement_events = receipt_events;
  CHECK_FALSE(receipt(3, 17, Status::Presented).performance.timing.display_frames_behind);
  CHECK(receipt_events == replacement_events);
  CHECK(receipt(7, 18, Status::Presented).performance.timing.display_frames_behind == 0);
  CHECK(receipt_events == replacement_events + 1);
  CHECK(live.snapshot().frame == frame);
  CHECK(live.snapshot().running);
  stop_and_wait(live, events);
  const auto stopped = live.snapshot();
  const auto stopped_events = receipt_events;
  const auto late = receipt(7, 19, Status::Unmatched);
  CHECK(late.performance.timing == stopped.performance.timing);
  CHECK(late.revision == stopped.revision);
  CHECK(receipt_events == stopped_events);
}

TEST_CASE("Live complete frames alternate native output slots without preparation copies") {
  ControlledCamera controlled;
  auto& [backend, state] = controlled;
  backend->pitch_padding_bytes = 17U;
  TestNotification events;
  LiveSystem live{kDevice,
                  controlled.Factory(2),
                  events.sink(),
                  {},
                  nullptr,
                  nullptr,
                  {.capture_width = 7U, .capture_height = 3U}};
  const auto check = [](const auto& read, const std::size_t value) {
    REQUIRE(read.valid());
    const auto plane = read.plane(0U).plane();
    for (std::uint32_t y = 0U; y != plane.descriptor.height; ++y)
      for (std::uint32_t x = 0U; x != plane.descriptor.row_bytes(); ++x)
        CHECK(*(reinterpret_cast<const std::uint8_t*>(plane.data) +
                y * plane.descriptor.pitch_bytes + x) ==
              static_cast<std::uint8_t>(value * 31U + y * 7U + x));
  };
  CHECK_THROWS_WITH(live.Start({.source = LiveSource::VideoDevice, .extent = {7U, 0U}}),
                    "Live camera width and height must both be positive");
  CHECK_THROWS_WITH(live.Start({.source = LiveSource::VideoDevice, .extent = {7680U, 4320U}}),
                    "Live camera size 7680x4320 exceeds capture capacity 1024x1024");
  CHECK_THROWS_WITH(live.Start({.source = LiveSource::VideoDevice, .rate_cap = {60, 0}}),
                    "Live frame-rate denominator must be positive");
  VisualExtent requested{7U, 3U};
  SECTION("Explicit camera dimensions") {
  }
  SECTION("Native default camera dimensions") {
    requested = {};
  }
  static_cast<void>(
      live.Start({.source = LiveSource::VideoDevice, .extent = requested, .rate_cap = {240, 1}}));
  REQUIRE(state->changed.Wait([&] { return state->acquisitions.load() != 0U; }));
  CHECK(state->captures == 0U);
  CHECK(live.snapshot().completed_frames == 0U);
  state->Offer();
  await_frame(live, events, 1);
  // CLEANUP-IGNORE: This capture test retains the first physical reader across subsequent frames; Predict independently acquires a workspace receiver. The shared borrowing API already owns the
  // implementation.
  auto first = live.BorrowFrame();
  REQUIRE(first.valid());
  CHECK(first.plane(0U).plane().descriptor.width == 7U);
  CHECK(first.plane(0U).plane().descriptor.height == 3U);
  check(first, 1U);
  const auto first_pointer = first.plane(0U).plane().data;
  state->Offer();
  await_frame(live, events, 2);
  auto second = live.BorrowFrame();
  check(first, 1U);
  check(second, 2U);
  CHECK(second.plane(0U).plane().data != first_pointer);
  state->Offer();
  CHECK(live.snapshot().completed_frames == 2U);
  first = {};
  await_frame(live, events, 3);
  check(second, 2U);
  auto third = live.BorrowFrame();
  check(third, 3U);
  CHECK(third.plane(0U).plane().data == first_pointer);
  second = {};
  third = {};
  stop_and_wait(live, events);
  state->Offer();
  static_cast<void>(
      live.Start({.source = LiveSource::VideoDevice, .extent = {3U, 5U}, .rate_cap = {240, 1}}));
  await_frame(live, events, 4);
  auto resized = live.BorrowFrame();
  check(resized, 4U);
  CHECK(resized.plane(0U).plane().descriptor.width == 3U);
  CHECK(resized.plane(0U).plane().descriptor.height == 5U);
  resized = {};
  stop_and_wait(live, events);
  CHECK(backend->same_copies == 0U);
  CHECK(backend->plane_clears == 0U);
}

TEST_CASE("Live rejected or stopped complete captures never report frame progress") {
  const bool stop_after_capture = GENERATE(false, true);
  ControlledCamera controlled;
  auto& [backend, state] = controlled;
  state->result = stop_after_capture;
  TestNotification events;
  LiveSystem live{kDevice, controlled.Factory(2), events.sink()};
  if (stop_after_capture)
    state->after_capture = [&] {
      static_cast<void>(live.Stop());
    };
  state->Offer();
  static_cast<void>(
      live.Start({.source = LiveSource::VideoDevice, .extent = {7U, 3U}, .rate_cap = {240, 1}}));
  if (stop_after_capture)
    REQUIRE(events.Wait([&] { return !live.snapshot().running; }));
  else {
    REQUIRE(state->changed.Wait([&] { return state->acquisitions.load() >= 2U; }));
    stop_and_wait(live, events);
  }
  CHECK(state->captures == 1U);
  CHECK(live.snapshot().completed_frames == 0U);
  CHECK_FALSE(live.snapshot().frame.valid());
  CHECK_FALSE(live.BorrowFrame().valid());
}

TEST_CASE("Live keeps its selected frame when a retained reader occupies the only back buffer") {
  ControlledCamera controlled;
  auto& [backend, state] = controlled;
  TestNotification events;

  struct Pressure {
    TestNotification changed;
    std::atomic_uint64_t selected{};
  } pressure;

  LiveSystem live{
    kDevice,
    controlled.Factory(2),
    events.sink(),
    {.context = &pressure, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
       if (fact.operation != VisualDiagnosticOperation::FrameOutputBusy)
         return;
       auto& blocked = *static_cast<Pressure*>(context);
       blocked.selected = fact.generation;
       blocked.changed.notify();
     }}};
  start_camera_frame(live, *state, {4, 4});
  auto [first, reader] = await_document(live, events, 1);
  state->Offer();
  const auto selected = await_frame(live, events, 2).frame;
  REQUIRE(selected != first.frame);
  state->Offer();  // Backpressure is observed when the next capture becomes ready.
  REQUIRE(pressure.changed.Wait([&] { return pressure.selected == selected.revision; }));
  {
    std::scoped_lock lock(state->mutex);
    state->result = false;
  }
  pressure.selected = 0;
  state->Offer();
  REQUIRE(pressure.changed.Wait([&] { return pressure.selected == selected.revision; }));
  REQUIRE(state->captures == 2);
  REQUIRE(live.ImageSnapshot(selected));
  REQUIRE(live.BorrowFrame().valid());
  check_retained_raw_pixel(reader);
  const auto before = state->acquisitions.load();
  reader = {};
  REQUIRE(state->changed.Wait(
      [&] { return state->captures == 3 && state->acquisitions >= before + 2; }));
  stop_and_wait(live, events);
  REQUIRE(live.snapshot().frame == selected);
  auto current = live.BorrowDocument(selected);
  REQUIRE(current.valid());
  CHECK(*reinterpret_cast<const std::uint8_t*>(current.pixels.plane(0).plane().data) == 62);
  CHECK(live.snapshot().completed_frames == 2);
}

TEST_CASE("Following Live output reports capacity recovery and continues native publication") {
  ControlledCamera controlled;
  auto& [backend, state] = controlled;
  ControllerModel context(*state, LiveAnalysisFixture::MakeCatalog());
  state->fill_analysis = [](media::LiveAnalysisProduct& product, std::uint64_t sequence) {
    if (sequence == 2)
      throw std::length_error("Live candidate storage occupied");
    LiveAnalysisFixture::DeliverEmpty(product, {1, sequence}, {0, 0, 4, 4});
  };
  TestNotification events;
  std::promise<LiveSnapshot> refused, recovered;
  std::promise<LiveOutputObservation> ordinary;
  LiveSystem live{
    kDevice,
    controlled.Factory(2),
    [&](LiveSystem::event_type event) {
      if (const auto* failure = std::get_if<LiveFailed>(&event);
          failure && !failure->snapshot.view_failure.empty())
        refused.set_value(live.snapshot());
      if (const auto* changed = std::get_if<LiveChanged>(&event);
          changed && changed->snapshot.running && changed->snapshot.completed_frames == 2)
        recovered.set_value(live.snapshot());
      if (const auto* frame = std::get_if<LiveOutputObservation>(&event);
          frame && frame->completed_frames == 3)
        ordinary.set_value(*frame);
      events.notify();
    },
    {},
    &context.settings,
    &context.model};
  start_camera_frame(live, *state, {4, 4});
  auto [first, original] = await_document(live, events, 1);
  state->Offer();
  const auto failure = testsupport::await_test_promise(refused, "following capacity refusal");
  REQUIRE(failure.view_failure == "Live candidate storage occupied");
  REQUIRE(failure.frame == first.frame);
  REQUIRE(failure.hold == LiveHoldPhase::Following);
  REQUIRE(failure.completed_frames == first.completed_frames);
  REQUIRE(live.snapshot().completed_frames == first.completed_frames);
  {
    const auto pixels = live.BorrowFrame();
    const auto paired = live.BorrowDocument(first.frame);
    REQUIRE(pixels.valid());
    REQUIRE(paired.valid());
    CHECK(paired.document == original.document);
    CHECK(failure.document == original.document->facts());
    CHECK(pixels.plane(0).plane().data == original.pixels.plane(0).plane().data);
    CHECK(paired.pixels.plane(0).revision() == first.frame.revision);
  }
  state->Offer();
  const auto recovery = testsupport::await_test_promise(recovered, "following recovery lifecycle");
  CHECK(recovery.view_failure.empty());
  CHECK(recovery.lifecycle_revision > failure.lifecycle_revision);
  CHECK(recovery.frame != failure.frame);
  CHECK(recovery.hold == failure.hold);
  CHECK(recovery.view == failure.view);
  CHECK(recovery.model_phase == LiveModelPhase::Ready);
  CHECK(recovery.model_phase == failure.model_phase);
  CHECK(recovery.catalog.revision == failure.catalog.revision);
  CHECK(recovery.capture == failure.capture);
  {
    const auto installed = live.snapshot();
    const auto pixels = live.BorrowFrame();
    const auto paired = live.BorrowDocument(recovery.frame);
    REQUIRE(pixels.valid());
    REQUIRE(paired.valid());
    CHECK(recovery.revision == installed.revision);
    CHECK(recovery.frame == installed.frame);
    CHECK(recovery.completed_frames == first.completed_frames + 1);
    CHECK(recovery.completed_frames == installed.completed_frames);
    CHECK(recovery.document == paired.document->facts());
    CHECK(pixels.plane(0).revision() == recovery.frame.revision);
    CHECK(pixels.plane(0).plane().data == paired.pixels.plane(0).plane().data);
    check_retained_raw_pixel(original);
  }
  original = {};
  state->Offer();
  const auto next = testsupport::await_test_promise(ordinary, "native output after recovery");
  CHECK(next.lifecycle_revision == recovery.lifecycle_revision);
  CHECK(next.revision > recovery.revision);
  stop_and_wait(live, events);
}

TEST_CASE("Live receiver publication failure does not commit a captured candidate") {
  const auto point = GENERATE(FakeImageBackend::FailurePoint::RecordEvent,
                              FakeImageBackend::FailurePoint::SynchronizeStream);
  ControlledCamera controlled;
  auto& [backend, state] = controlled;
  state->after_capture = [backend, point] {
    backend->FailAfter(point);
  };
  TestNotification events;
  std::atomic_bool failed{false};
  LiveSystem live{kDevice, controlled.Factory(2), [&](LiveSystem::event_type event) {
                    if (std::holds_alternative<LiveFailed>(event))
                      failed = true;
                    events.notify();
                  }};
  state->Offer();
  static_cast<void>(
      live.Start({.source = LiveSource::VideoDevice, .extent = {7U, 3U}, .rate_cap = {240, 1}}));
  REQUIRE(events.Wait([&] { return failed.load(); }));
  CHECK(state->captures == 1U);
  CHECK(live.snapshot().completed_frames == 0U);
  CHECK_FALSE(live.BorrowFrame().valid());
}

TEST_CASE("Held Live review binds the selected native crop and its ordered learning catalog",
          "[controller][live][geometry][multicrop]") {
  namespace rf = backend::models::rfdetr;
  ControlledAnalysisFixture inputs;
  auto& [controlled, fixture, context] = inputs;
  auto& [backend, state] = controlled;
  constexpr std::array regions{VisualRegion{0, 0, 640, 640}, VisualRegion{145, 145, 350, 350},
                               VisualRegion{270, 270, 100, 100}};
  state->observe_capture = [regions](LiveCaptureFacts& facts) {
    facts.full_source = false;
    facts.regions.assign_range(regions);
  };
  state->fill_analysis = [fixture, regions](media::LiveAnalysisProduct& product,
                                            std::uint64_t sequence) {
    std::array<LiveAnalysisFixture, regions.size()> per_region;
    std::array<LiveAnalysisFixture::RuntimeAnnotation, regions.size()> annotations;
    for (std::size_t i = 0; i < regions.size(); ++i) {
      const auto r = regions[i];
      auto& region = annotations[i];
      auto& input = per_region[i];
      input = *fixture;
      region = input.Annotation(false);
      region.masks = {};
      region.masks_available = false;
      region.source_region = {r.x, r.y, r.width, r.height};
      place_live_joints(input, region.source_region);
    }
    LiveAnalysisFixture::DeliverAnnotations(product, {1, sequence}, annotations, {}, {640, 640});
  };
  TestNotification events;
  LiveSystem live{kDevice, controlled.Factory(2), events.sink(),
                  {},      &context.settings,     &context.model};
  start_camera_frame(live, *state, {640, 640});
  const auto frame = await_frame(live, events, 1).frame;
  {
    const auto following = live.BorrowHeldTrainingDocument(frame);
    REQUIRE(following.exact.valid());
    CHECK_FALSE(following.materialize);
  }
  const auto held = live.Hold({frame});
  REQUIRE(held.held_selection);
  const auto select = [&](std::uint64_t crop) {
    contracts::SettingsUpdateRequest request;
    request.updates.push_back({"workflows.live.samples.learning_crop", crop});
    (void)context.settings.Update(std::move(request));
    live.SettingsChanged();
  };
  std::function<VisualTrainingDocument(std::uint64_t)> first;
  for (std::size_t i = 0; i < regions.size(); ++i) {
    const auto r = regions[i];
    const VisualExtent extent{r.width, r.height};
    const auto* profile = rf::find_learning_profile(r.width, r.height);
    REQUIRE(profile);
    select(i + 1);
    REQUIRE(events.Wait([&] {
      const auto geometry = live.snapshot().save_geometry;
      return geometry.phase == LiveSaveGeometryPhase::Ready && geometry.extent == extent;
    }));
    auto read = live.BorrowHeldTrainingDocument(frame);
    REQUIRE(read.materialize);
    if (!i) {
      first = read.materialize;
      CHECK_THROWS_AS(first(held.held_selection + 1), contracts::InvalidIntentError);
    }
    const auto review = read.materialize(held.held_selection);
    const auto& source = review.meaning.source;
    CHECK(source.crop == i);
    CHECK(source.sample_region == r);
    CHECK(source.target == extent);
    CHECK(source.size == media::LiveSaveSize::Capture);
    CHECK(source.bin.empty());
    CHECK(std::filesystem::path(source.destination).filename().string() == profile->key);
    CHECK(review.scene.frame_width == extent.width);
    CHECK(review.scene.frame_height == extent.height);
    CHECK(std::ranges::equal(review.scene.categories, profile->classes, {},
                             &mmltk::backend::data::catalog::ClassName::value));
    REQUIRE(review.scene.objects.size() == 1);
    REQUIRE(review.origins.size() == 1);
    CHECK(review.origins[0].index.region == i);
    REQUIRE(review.meaning.candidates.size() == 1);
    CHECK(review.meaning.candidates[0].region_xywh == std::array{0U, 0U, r.width, r.height});
    CHECK(review.scene.objects.front().box.first == contracts::AnnotationPoint{1, 1});
    REQUIRE(review.scene.objects.front().skeleton_nodes.size() == 2);
    CHECK(review.scene.objects.front().skeleton_nodes[0].point ==
          contracts::AnnotationPoint{1.25F, 1.5F});
  }
  select(4);
  REQUIRE(events.Wait(
      [&] { return live.snapshot().save_geometry.phase == LiveSaveGeometryPhase::Failed; }));
  CHECK_THROWS_AS(live.BorrowHeldTrainingDocument(frame), contracts::InvalidIntentError);
  select(3);
  REQUIRE(events.Wait([&] {
    const auto geometry = live.snapshot().save_geometry;
    return geometry.phase == LiveSaveGeometryPhase::Ready &&
           geometry.extent == VisualExtent{100, 100};
  }));
  {
    std::scoped_lock lock(state->mutex);
    state->observe_capture = [regions](LiveCaptureFacts& facts) {
      facts.full_source = false;
      facts.regions.assign_range(regions);
      std::swap(facts.regions[1], facts.regions[2]);
    };
  }
  state->Offer();
  REQUIRE(events.Wait([&] {
    const auto geometry = live.snapshot().save_geometry;
    return geometry.phase == LiveSaveGeometryPhase::Ready &&
           geometry.extent == VisualExtent{350, 350};
  }));
  CHECK_THROWS_AS(live.Keep(frame), contracts::InvalidIntentError);
  CHECK_THROWS_AS(live.BorrowHeldTrainingDocument(frame), contracts::InvalidIntentError);
  CHECK(first(held.held_selection).meaning.source.sample_region == regions.front());
  stop_and_wait(live, events);
}

TEST_CASE(
    "Live exact-frame analysis reads retain image and schema across reuse Stop and extent "
    "changes") {
  ControlledAnalysisFixture inputs;
  auto& [controlled, fixture, context] = inputs;
  auto& [backend, state] = controlled;
  const auto catalog = fixture->catalog;
  state->fill_analysis = [fixture](media::LiveAnalysisProduct& product, std::uint64_t sequence) {
    if (sequence >= 4)
      return;  // Capture's Reset supplies an explicit no-analysis frame.
    *fixture->count = sequence == 2 ? 0 : 2;
    fixture->joints[0].x = static_cast<float>(sequence);
    fixture->Deliver(product, {1, sequence});
  };
  TestNotification events;
  LiveSystem live{kDevice, controlled.Factory(2), events.sink(),
                  {},      &context.settings,     &context.model};
  const auto stop = [&] {
    stop_and_wait(live, events);
  };
  start_camera_frame(live, *state, {7, 3});
  const auto first_frame = await_frame(live, events, 1).frame;
  auto first = read_frame(live, first_frame);
  CHECK(first.frame() == first_frame);
  CHECK(first.analysis().frame() == media::LiveFrameId{1, 1});
  CHECK(first.analysis().regions()[0].class_catalog == catalog);
  CHECK(first.analysis().regions()[0].keypoints[0].covariance_xy == -.5F);
  const bool await_empty = GENERATE(false, true);
  if (await_empty) {
    const auto waiting = live.Hold({});
    REQUIRE(waiting.hold == LiveHoldPhase::Next);
    CHECK(waiting.frame == first_frame);
    CHECK(waiting.completed_frames == 1);
  }
  state->Offer();
  const auto second_snapshot = await_frame(live, events, 2);
  auto second = read_frame(live, second_snapshot.frame);
  if (await_empty) {
    REQUIRE(second_snapshot.hold == LiveHoldPhase::Held);
    CHECK(second_snapshot.held_frame == second.frame());
  }
  CHECK(second.analysis().analyzed());
  REQUIRE(second.analysis().completion());
  CHECK(second.analysis().completion()->arrival().ordinal == 2);
  REQUIRE(second.selection());
  CHECK(second.selection()->source.lock() == second.analysis().completion()->candidates());
  CHECK(second.analysis().regions()[0].count == 0);
  CHECK(first.analysis().regions()[0].count == 2);
  CHECK(first.analysis().regions()[0].keypoints[0].x == 1.F);
  CHECK_FALSE(live.ReadAnalysis(first_frame).valid());
  CHECK_THROWS_AS(live.Hold({first_frame}), contracts::BusyError);
  REQUIRE(live.Hold({second.frame()}).held_frame == second.frame());
  REQUIRE(live.ImageSnapshot(second.frame()));
  CHECK_THROWS_AS(live.PreviewAssist({.frame = first_frame}), contracts::BusyError);
  CHECK_THROWS_AS(live.PreviewAssist({.frame = second.frame(),
                                      .edit_revision = live.snapshot().policy_revision + 1}),
                  contracts::BusyError);
  CHECK(live.Resume().hold == LiveHoldPhase::Following);
  REQUIRE(live.Hold({}).hold == LiveHoldPhase::Next);
  const auto image = first.image().plane(0).plane();
  CHECK(*reinterpret_cast<const std::uint8_t*>(image.data) == 31);
  state->Offer();
  CHECK(live.snapshot().completed_frames == 2);
  first = {};
  const auto third_snapshot = await_frame(live, events, 3);
  CHECK(second.analysis().frame() == media::LiveFrameId{1, 2});
  CHECK(second.analysis().regions()[0].count == 0);
  second = {};
  const auto after_release = live.snapshot();
  REQUIRE(after_release.hold == LiveHoldPhase::Held);
  REQUIRE(after_release.held_frame == after_release.frame);
  REQUIRE(after_release.frame == third_snapshot.frame);
  auto third = read_frame(live, third_snapshot.frame);
  state->Offer();
  CHECK(state->captures == 3);
  CHECK(live.snapshot().frame == third.frame());
  stop();
  CHECK(live.snapshot().hold == LiveHoldPhase::Following);
  CHECK(third.valid());
  CHECK(third.analysis().regions()[0].keypoints[0].x == 3.F);
  CHECK(live.ReadAnalysis(third.frame()).valid());
  state->ready_generation = 0;
  start_camera_frame(live, *state, {3, 5});
  auto resized = read_frame(live, await_frame(live, events, 4).frame);
  CHECK(resized.frame().extent == VisualExtent{3, 5});
  CHECK_FALSE(resized.analysis().analyzed());
  CHECK(resized.analysis().regions().empty());
  {
    const auto ordinary = live.BorrowHeldTrainingDocument(resized.frame());
    REQUIRE(ordinary.exact.valid());
    CHECK_FALSE(ordinary.materialize);
    CHECK(ordinary.exact.document->scene.objects.empty());
  }
  CHECK(third.analysis().regions()[0].class_catalog == catalog);
  CHECK(third.analysis().regions()[0].keypoints[0].x == 3.F);
  stop();
  resized = {};
  third = {};
  live.Shutdown();
}

TEST_CASE("Live failed and cancelled replacements preserve a retained completed semantic read") {
  const int outcome = GENERATE(0, 1, 2);
  ControlledAnalysisFixture inputs;
  auto& [controlled, fixture, context] = inputs;
  auto& [backend, state] = controlled;
  state->fill_analysis = [fixture](media::LiveAnalysisProduct& product, std::uint64_t sequence) {
    fixture->Deliver(product, {1, sequence});
  };
  TestNotification events;
  std::atomic_bool failed{false};
  LiveSystem live{kDevice,
                  controlled.Factory(2),
                  [&](LiveSystem::event_type event) {
                    if (std::holds_alternative<LiveFailed>(event))
                      failed = true;
                    events.notify();
                  },
                  {},
                  &context.settings,
                  &context.model};
  start_camera_frame(live, *state, {7, 3});
  auto retained = read_frame(live, await_frame(live, events, 1).frame);
  {
    std::scoped_lock lock(state->mutex);
    state->result = outcome != 0;
    state->after_capture = [&] {
      if (outcome == 1)
        static_cast<void>(live.Stop());
      if (outcome == 2)
        throw std::runtime_error("failed Live replacement");
    };
  }
  state->Offer();
  if (outcome == 0) {
    REQUIRE(state->changed.Wait(
        [&] { return state->captures.load() == 2 && state->acquisitions.load() >= 3; }));
    static_cast<void>(live.Stop());
  }
  REQUIRE(events.Wait([&] { return !live.snapshot().running; }));
  // Failure has published its terminal state while this exact image read still
  // holds deferred retirement; its independently owned semantics remain usable.
  CHECK(retained.analysis().frame() == media::LiveFrameId{1, 1});
  CHECK(retained.analysis().regions()[0].keypoint_counts[0] == 2);
  CHECK(retained.analysis().regions()[0].keypoints[0].covariance_xy == -.5F);
  CHECK(retained.image().valid());
  retained = {};
  live.Shutdown();
  CHECK(live.snapshot().completed_frames == 1);
  CHECK(failed.load() == (outcome == 2));
}

TEST_CASE(
    "Live metadata refusal isolates its generation, resumes raw capture and preserves held paired "
    "reads") {
  const bool cleanup_failure = GENERATE(false, true);
  ControlledAnalysisFixture inputs;
  auto& [controlled, fixture, context] = inputs;
  auto& [backend, state] = controlled;
  auto& generation = state->ready_generation;
  auto& refused = state->model_failed;

  class Model final : public ControlledLiveAlgorithm {
  public:
    Model(std::shared_ptr<ControlledLiveCapture> camera, std::atomic_uint64_t& generation,
          std::atomic_bool& refused)
        : ControlledLiveAlgorithm(std::move(camera)), generation_(generation), refused_(refused) {}

    LiveModelState ModelState() const override {
      return refused_
                 ? LiveModelState{LiveModelPhase::Failed,
                                  "Live image metadata exceeds the aggregate publication capacity"}
                 : ControlledLiveAlgorithm::ModelState();
    }

    void RejectModel(std::uint64_t generation, std::string) override {
      if (generation == generation_)
        refused_ = true;
    }

  private:
    std::atomic_uint64_t& generation_;
    std::atomic_bool& refused_;
  };

  state->fill_analysis = [&](media::LiveAnalysisProduct& product, std::uint64_t sequence) {
    if (sequence == 2 || sequence == 5) {
      LiveAnalysisFixture::DeliverLargeSchema(product, {1, sequence}, 128);
      if (sequence == 5)
        ++generation;
    } else if (!refused)
      fixture->Deliver(product, {1, sequence});
  };
  TestNotification events;
  std::promise<std::string> physical_failure;
  LiveSystem live{
    kDevice,
    fixture_live_factory(
        backend, [&] { return std::make_unique<Model>(state, generation, refused); }, 4),
    [&](LiveSystem::event_type event) {
      if (auto* failure = std::get_if<LiveFailed>(&event); failure && !failure->snapshot.running)
        physical_failure.set_value(failure->detail);
      events.notify();
    },
    {},
    &context.settings,
    &context.model};
  start_camera_frame(live, *state, {4, 4});
  auto [first, held] = await_document(live, events, 1);
  const auto check_held = [&] {
    check_retained_raw_pixel(held);
    CHECK(*reinterpret_cast<const std::uint8_t*>(held.pixels.plane(1).plane().data) == 101);
    CHECK(held.document->facts() == first.document);
  };
  state->Offer();
  const auto failed_model = await_snapshot(
      live, events, [](const auto& s) { return s.model_phase == LiveModelPhase::Failed; });
  CHECK(failed_model.running);
  CHECK(failed_model.frame == first.frame);
  state->Offer();
  const auto raw_image = live.ImageSnapshot(await_frame(live, events, 2).frame);
  REQUIRE(raw_image);
  CHECK_FALSE(raw_image->analyzed);
  check_held();
  ++generation;
  refused = false;
  state->Offer();
  const auto analyzed_image = live.ImageSnapshot(await_frame(live, events, 3).frame);
  REQUIRE(analyzed_image);
  CHECK(analyzed_image->analyzed);
  state->Offer();
  REQUIRE(state->changed.Wait([&] { return state->captures >= 5; }));
  state->Offer();
  await_frame(live, events, 4);
  CHECK_FALSE(refused);
  if (cleanup_failure)
    state->stop_status = {mmltk::backend::media::capture::StatusCode::kCudaError,
                          "cudaStreamSynchronize: injected illegal address (700)"};
  stop_and_wait(live, events);
  if (cleanup_failure) {
    auto failed = physical_failure.get_future();
    REQUIRE(failed.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(failed.get().contains("injected illegal address (700)"));
  }
  check_held();
  held = {};
  live.Shutdown();
}

TEST_CASE("Live joins source loss during Stop before selecting the retained crop") {
  using backend::media::capture::StatusCode;
  const bool unsafe = GENERATE(false, true);
  const bool hold = GENERATE(false, true);

  struct Loss {
    testsupport::TestGate joining{"Live source retirement"};
    LiveStopResult result{};
    std::atomic_bool model_failed{false};
  } loss;

  class Screen final : public ControlledLiveAlgorithm {
  public:
    Screen(std::shared_ptr<ControlledLiveCapture> capture, Loss& loss)
        : ControlledLiveAlgorithm(std::move(capture)), loss_(loss) {}

    std::optional<LiveCaptureFacts> CaptureFacts() const override { return facts_; }

    LiveModelState ModelState() const override {
      return loss_.model_failed
                 ? LiveModelState{LiveModelPhase::Failed, "provider admission failed"}
                 : ControlledLiveAlgorithm::ModelState();
    }

    backend::media::capture::Status Edit(LiveCropCommand command, std::stop_token) override {
      if (!std::holds_alternative<media::BeginLiveCrop>(command)) {
        loss_.model_failed = true;
        return {StatusCode::kCapacityRefused, "Insufficient registered screen pages"};
      }
      facts_.mode = LiveCaptureMode::Editing;
      return {};
    }

    std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed_screen_frame) override {
      auto output = ControlledLiveAlgorithm::AcquireOutput(observed_screen_frame);
      if (!output)
        return {};
      const bool preview = facts_.mode == LiveCaptureMode::Editing;
      const VisualRegion sampled = preview ? VisualRegion{0, 0, 8, 8} : facts_.committed;
      if (preview)
        output = LiveOutputGeometry{};
      output->extent = {sampled.width, sampled.height};
      output->capture = {LiveSource::Screen, facts_.identity, facts_.source_extent, sampled,
                         preview};
      return output;
    }

    LiveStopResult CloseCapture() noexcept override {
      loss_.joining.ArriveAndWait();
      return loss_.result;
    }

  private:
    Loss& loss_;
    LiveCaptureFacts facts_{
      LiveSource::Screen, LiveCaptureMode::Processing, {1, 1}, {8, 8}, {8, 8}, {2, 2, 4, 4},
      {2, 2, 4, 4}};
  };

  auto backend = std::make_shared<FakeImageBackend>();
  auto capture = std::make_shared<ControlledLiveCapture>();
  std::optional<ControllerModel> context;
  if (hold) {
    auto fixture = std::make_shared<LiveAnalysisFixture>();
    context.emplace(*capture, fixture->catalog);
    capture->fill_analysis = [fixture](media::LiveAnalysisProduct& product,
                                       std::uint64_t sequence) {
      if (sequence == 1)
        fixture->Deliver(product, {1, sequence});
    };
  }
  TestNotification events;
  std::promise<LiveFailed> refused, model_failed, failed;
  LiveSystem live{
    kDevice,
    fixture_live_factory(
        backend, [capture, &loss] { return std::make_unique<Screen>(capture, loss); }, 3),
    [&](auto event) {
      if (const auto* failure = std::get_if<LiveFailed>(&event)) {
        auto& outcome = !failure->snapshot.running                       ? failed
                        : failure->detail == "provider admission failed" ? model_failed
                                                                         : refused;
        outcome.set_value(*failure);
      }
      events.notify();
    },
    {},
    context ? &context->settings : nullptr,
    context ? &context->model : nullptr};
  const testsupport::ScopedTestCleanup cleanup([&] {
    loss.joining.Release();
    live.Shutdown();
  });
  capture->Offer();
  static_cast<void>(live.Start({.source = LiveSource::Screen, .rate_cap = {240, 1}}));
  auto [crop, original] = await_document(live, events, 1);
  LiveAnalysisRead pinned;
  if (hold) {
    REQUIRE(live.Hold({crop.frame}).held_frame == crop.frame);
    CHECK(live.ObserveSource() == LiveSystem::visual_source::Observe(crop));
    pinned = read_frame(live, crop.frame);
  }
  REQUIRE(live.BeginCropEdit().crop_pending);
  REQUIRE(events.Wait([&] { return live.snapshot().capture.mode == LiveCaptureMode::Editing; }));
  capture->Offer();
  const auto preview_state = await_frame(live, events, 2);
  const auto preview = preview_state.frame;
  CHECK(live.ObserveSource() == LiveSystem::visual_source::Observe(preview_state));
  const auto preview_metadata = live.ImageSnapshot(preview);
  REQUIRE(preview_metadata);
  REQUIRE(preview_metadata->capture.preview);
  CHECK_FALSE(live.ReadAnalysis(preview).valid());
  if (hold) {
    auto document = live.BorrowDocument(crop.frame);
    REQUIRE(document.valid());
    CHECK(document.document == original.document);
    CHECK(document.pixels.plane(0).plane().data == pinned.image().plane(0).plane().data);
  } else
    CHECK_FALSE(live.ReadAnalysis(crop.frame).valid());
  CHECK_THROWS_AS(live.BeginCropEdit(), contracts::UnavailableError);
  const auto pending = live.ApplyCrop({preview_metadata->capture.identity, {{0, 0, 8, 8}}});
  REQUIRE(pending.crop_pending);
  const auto capacity = testsupport::await_test_promise(refused, "Live crop capacity refusal");
  CHECK(capacity.detail == "Insufficient registered screen pages");
  CHECK(capacity.snapshot.running);
  CHECK_FALSE(capacity.snapshot.crop_pending);
  CHECK(capacity.snapshot.revision > pending.revision);
  CHECK(capacity.snapshot.capture == pending.capture);
  CHECK(live.snapshot().frame == preview);
  CHECK(capacity.snapshot.model_phase == LiveModelPhase::Failed);
  CHECK_FALSE(capacity.snapshot.admitted_model);
  const auto provider =
      testsupport::await_test_promise(model_failed, "coincident Live model failure");
  CHECK(provider.snapshot.revision > capacity.snapshot.revision);
  CHECK(provider.snapshot.model_phase == LiveModelPhase::Failed);
  CHECK(live.snapshot().frame == preview);
  const auto stopping = live.Stop();
  REQUIRE(stopping.cancellation_requested);
  REQUIRE(loss.joining.WaitEntered(2s));
  CHECK_THROWS_AS(live.Start({.source = LiveSource::Screen}), contracts::BusyError);
  CHECK_THROWS_AS(live.Hold({crop.frame}), contracts::UnavailableError);
  CHECK_THROWS_AS(live.CancelCropEdit(), contracts::UnavailableError);
  CHECK_THROWS_AS(live.StartCollection(), contracts::UnavailableError);
  const auto repeated = live.Stop();
  CHECK(repeated.cancellation_requested);
  if (!hold)
    CHECK(repeated.revision == stopping.revision);
  loss.result.operation = {StatusCode::kStreamError, "selected monitor disconnected"};
  if (unsafe)
    loss.result.retirement = {StatusCode::kCudaError, "monitor transfer cleanup failed"};
  loss.joining.Release();
  const auto result = testsupport::await_test_promise(failed, "joined Live source terminal");
  CHECK_FALSE(result.snapshot.running);
  CHECK_FALSE(result.snapshot.cancellation_requested);
  CHECK_FALSE(result.snapshot.crop_pending);
  CHECK(result.detail.contains(loss.result.operation.message));
  CHECK(result.snapshot.lifecycle_revision > repeated.lifecycle_revision);
  if (!hold)
    CHECK(live.Stop().revision == result.snapshot.revision);
  CHECK_FALSE(live.ImageSnapshot(preview));
  check_retained_raw_pixel(original);
  if (hold) {
    REQUIRE(pinned.valid());
    CHECK(pinned.frame() == crop.frame);
    CHECK(pinned.analysis().regions().front().count == 2);
  }
  if (unsafe) {
    CHECK(result.detail.contains(loss.result.retirement.message));
    CHECK_FALSE(live.snapshot().frame.valid());
    CHECK_FALSE(live.ObserveSource().valid());
    CHECK_FALSE(live.BorrowDocument(crop.frame).valid());
  } else {
    CHECK(live.snapshot().frame == crop.frame);
    CHECK(live.ObserveSource() == LiveSystem::visual_source::Observe(crop));
    CHECK(live.snapshot().document == crop.document);
    auto selected = live.BorrowFrame();
    REQUIRE(selected.valid());
    CHECK(selected.plane(0).revision() == crop.frame.revision);
    auto metadata = live.ImageSnapshot(crop.frame);
    REQUIRE(metadata);
    CHECK_FALSE(metadata->capture.preview);
    CHECK(metadata->capture.sampled == crop.capture.committed);
    auto fresh = live.BorrowDocument(crop.frame);
    REQUIRE(fresh.valid());
    CHECK(fresh.document->facts() == original.document->facts());
    CHECK(fresh.pixels.plane(0).plane().data == original.pixels.plane(0).plane().data);
  }
}

TEST_CASE("Phone protects its reconnect model across edits and releases superseded assignments",
          "[controller][live][phone][settings]") {
  using Operation = contracts::LiveSlotOperation;
  testsupport::ScopedTempDir directory{"live-phone-assignments"};
  SettingsSystem settings{{}, {{.ordinal = 0, .name = "Test GPU"}}};
  auto initial = contracts::default_gui_settings_state();
  auto& configured = initial.workflows.live;
  configured.source = LiveSource::Phone;
  for (std::uint32_t id = 1; id < media::kLiveModelSlots; ++id)
    configured.other_models.emplace_back().slot = id;
  configured.capture_regions = {{0, 0, {4, 4}, {3}}};
  REQUIRE(settings.Load(test_support::install_settings(directory.path(), initial)).applied());

  struct Source {
    std::mutex mutex;
    media::LiveRegion region;
  } source{{},
           media::LiveRegion{
             {8, 8}, LiveSource::Phone, configured.capture_crop, configured.capture_regions}};

  class Phone final : public ControlledLiveAlgorithm {
  public:
    explicit Phone(Source& source)
        : ControlledLiveAlgorithm(std::make_shared<ControlledLiveCapture>()), source_(source) {}

    std::optional<LiveCaptureFacts> CaptureFacts() const override {
      std::lock_guard lock(source_.mutex);
      return source_.region.facts();
    }

    backend::media::capture::Status Edit(LiveCropCommand command, std::stop_token) override {
      std::lock_guard lock(source_.mutex);
      return source_.region.edit(command);
    }

  private:
    Source& source_;
  };

  TestNotification events;
  LiveSystem live{kDevice,
                  fixture_live_factory(std::make_shared<FakeImageBackend>(),
                                       [&] { return std::make_unique<Phone>(source); }),
                  events.sink(),
                  {},
                  &settings};
  const auto remove = [&](std::uint32_t id) {
    return settings.LiveSlot({Operation::Remove, id, settings.snapshot().revision});
  };
  const auto observe = [&](VisualExtent extent) {
    LiveCaptureFacts expected;
    {
      std::lock_guard lock(source.mutex);
      if (extent.valid()) {
        REQUIRE(source.region.observe({7, 1}, extent));
      } else {
        source.region.disconnect_phone();
      }
      expected = source.region.facts();
    }
    live.SettingsChanged();
    REQUIRE(events.Wait([&] { return live.snapshot().capture == expected; }));
  };
  const auto apply = [&](std::uint32_t id, std::uint32_t size) {
    const auto identity = live.BeginCropEdit().capture.identity;
    REQUIRE(events.Wait([&] { return !live.snapshot().crop_pending; }));
    REQUIRE(live.ApplyCrop({identity,
                            {{0, 0, size, size}},
                            {{id}},
                            settings.snapshot().live_membership_version})
                .crop_pending);
    REQUIRE(events.Wait([&] { return !live.snapshot().crop_pending; }));
    REQUIRE(settings.snapshot().settings_state.workflows.live.capture_regions.at(0).route.slot ==
            id);
  };
  REQUIRE(live.Start({.source = LiveSource::Phone}).capture.protected_slots[3]);
  CHECK_THROWS_AS(settings.Reset({}), contracts::BusyError);
  observe({8, 8});
  apply(2, 6);
  CHECK_THROWS_AS(remove(3), contracts::BusyError);
  observe({});
  CHECK(live.snapshot().capture.protected_slots[2]);
  CHECK_THROWS_AS(settings.Reset({}), contracts::BusyError);
  CHECK_FALSE(remove(3).settings_state.workflows.live.model_at(3));
  observe({8, 8});
  apply(1, 4);
  apply(0, 2);
  CHECK_THROWS_AS(remove(2), contracts::BusyError);
  CHECK_THROWS_AS(remove(1), contracts::BusyError);
  observe({4, 4});
  CHECK(live.snapshot().capture.default_routes.empty());
  CHECK_THROWS_AS(remove(2), contracts::BusyError);
  CHECK_THROWS_AS(settings.Reset({}), contracts::BusyError);
  CHECK_FALSE(remove(1).settings_state.workflows.live.model_at(1));
  observe({8, 8});
  CHECK(live.snapshot().capture.default_routes.at(0).slot == 2);
  static_cast<void>(live.Stop());
  REQUIRE(events.Wait([&] { return !live.snapshot().running; }));
  CHECK_FALSE(remove(2).settings_state.workflows.live.model_at(2));
}

TEST_CASE(
    "Departure withdraws an admitted crop while its same-coordinate replacement is unavailable") {
  enum class Departure {
    Cancel,
    Peer,
    Stop
  };
  const auto departure = GENERATE(Departure::Cancel, Departure::Peer, Departure::Stop);
  const auto source = GENERATE(LiveSource::Screen, LiveSource::VideoDevice);
  const bool refused = GENERATE(false, true);

  struct Replacement {
    std::promise<void> apply_entered, abandoned, cancel_entered;
    testsupport::StopGate pixels;
    std::atomic_bool release_default{};
    LiveCaptureFacts initial{
      LiveSource::Screen, LiveCaptureMode::Editing, {7, 1}, {8, 8}, {8, 8}, {2, 2, 4, 4},
      {2, 2, 4, 4}};
  } input;

  input.initial.source = source;
  if (refused) {
    input.initial.source_extent.width = 10;
    input.initial.committed = {};
    input.initial.full_source = true;
    input.initial.crop_refusal.emplace();
  }

  class Screen final : public ControlledLiveAlgorithm {
  public:
    Screen(std::shared_ptr<ControlledLiveCapture> capture, Replacement& input)
        : ControlledLiveAlgorithm(std::move(capture)), input_(input), facts_(input.initial) {}

    std::optional<LiveCaptureFacts> CaptureFacts() const override {
      auto observed = facts_;
      if (input_.release_default)
        observed.protected_slots[3] = false;
      return observed;
    }

    backend::media::capture::Status Edit(LiveCropCommand command,
                                         std::stop_token withdrawn) override {
      auto* crop = std::get_if<LiveCrop>(&command);
      (crop ? input_.apply_entered : input_.cancel_entered).set_value();
      if (!input_.pixels.Wait(withdrawn)) {
        input_.abandoned.set_value();
        return {backend::media::capture::StatusCode::kNotReady, "Superseded crop"};
      }
      if (crop)
        facts_.committed = crop->regions.at(0);
      facts_.mode = LiveCaptureMode::Processing;
      return {};
    }

  private:
    Replacement& input_;
    LiveCaptureFacts facts_;
  };

  auto capture = std::make_shared<ControlledLiveCapture>();
  TestNotification events;
  std::atomic_uint failures{}, starts{};
  auto backend = std::make_shared<FakeImageBackend>();
  testsupport::ScopedTempDir directory{"live-crop-membership"};
  SettingsSystem settings{{}, {{.ordinal = 0, .name = "Test GPU"}}};
  const bool routed = departure == Departure::Cancel && !refused;
  using Operation = contracts::LiveSlotOperation;
  if (routed) {
    REQUIRE(settings.Load(test_support::install_settings(directory.path())).applied());
    static_cast<void>(settings.LiveSlot({Operation::Add, 2, settings.snapshot().revision}));
    static_cast<void>(settings.LiveSlot({Operation::Add, 3, settings.snapshot().revision}));
    input.initial.previous_crop = VisualRegion{0, 0, 4, 4};
    input.initial.previous_regions = {*input.initial.previous_crop};
    input.initial.previous_routes = {{2}};
    input.initial.protected_slots[2] = true;
    input.initial.protected_slots[3] = true;
  }
  LiveSystem live{kDevice,
                  fixture_live_factory(backend,
                                       [capture, &input, &starts] {
                                         ++starts;
                                         return std::make_unique<Screen>(capture, input);
                                       }),
                  [&](auto event) {
                    if (std::holds_alternative<LiveFailed>(event))
                      ++failures;
                    events.notify();
                  },
                  {},
                  routed ? &settings : nullptr};
  const testsupport::ScopedTestCleanup cleanup([&] {
    input.pixels.Release();
    live.Shutdown();
  });
  live.SetInputPeer(1);
  static_cast<void>(live.Start({.source = source, .extent = {8, 8}}));
  REQUIRE(events.Wait([&] { return live.snapshot().capture == input.initial; }));
  if (refused)
    CHECK_THROWS_AS(live.CancelCropEdit(), contracts::InvalidIntentError);
  LiveCrop edit{input.initial.identity, {{0, 0, 8, 8}}};
  if (routed) {
    CHECK_THROWS_AS(settings.LiveSlot({Operation::Remove, 2, settings.snapshot().revision}),
                    contracts::BusyError);
    const auto first = settings.LiveSlot({Operation::Add, 1, settings.snapshot().revision});
    edit.routes = {{1}};
    edit.live_membership_version = first.live_membership_version;
    const auto removed = settings.LiveSlot({Operation::Remove, 1, first.revision});
    const auto replacement = settings.LiveSlot({Operation::Add, 1, removed.revision});
    CHECK(removed.live_membership_version != first.live_membership_version);
    CHECK(replacement.live_membership_version == removed.live_membership_version);
    CHECK_THROWS_AS(live.ApplyCrop(edit), contracts::BusyError);
    edit.live_membership_version = replacement.live_membership_version;
  }
  REQUIRE(live.ApplyCrop(edit).crop_pending);
  testsupport::await_test_promise(input.apply_entered, "Apply awaiting replacement");
  if (routed) {
    CHECK_THROWS_AS(settings.LiveSlot({Operation::Remove, 1, settings.snapshot().revision}),
                    contracts::BusyError);
    CHECK_THROWS_AS(settings.Reset({}), contracts::BusyError);
  }
  CHECK_THROWS_AS(live.BeginCropEdit(), contracts::BusyError);
  if (departure == Departure::Stop) {
    REQUIRE(live.Stop().cancellation_requested);
  } else if (departure == Departure::Peer) {
    live.SetInputPeer(2);
  } else {
    REQUIRE(live.CancelCropEdit().crop_pending);
  }
  testsupport::await_test_promise(input.abandoned, "withdraw old Apply before replacement arrives");
  LiveSnapshot observed_crop;
  if (departure == Departure::Stop) {
    observed_crop = await_snapshot(live, events, [](const auto& s) { return !s.running; });
  } else if (refused) {
    observed_crop = await_snapshot(live, events, [](const auto& s) { return !s.crop_pending; });
    CHECK(observed_crop.capture == input.initial);
    MMLTK_EXPECT_PENDING(CHECK, input.cancel_entered.get_future());
    CHECK_THROWS_AS(live.CancelCropEdit(), contracts::InvalidIntentError);
    observed_crop = live.snapshot();
  } else {
    testsupport::await_test_promise(input.cancel_entered, "Cancel awaiting replacement");
    CHECK(live.snapshot().crop_pending);
    input.pixels.Release();
    observed_crop = await_snapshot(live, events, [](const auto& s) {
      return !s.crop_pending && s.capture.mode == LiveCaptureMode::Processing;
    });
  }
  CHECK(observed_crop.capture.committed == input.initial.committed);
  CHECK(observed_crop.capture.identity == input.initial.identity);
  if (routed) {
    const auto released = settings.LiveSlot({Operation::Remove, 1, settings.snapshot().revision});
    CHECK_FALSE(released.settings_state.workflows.live.model_at(1));
    CHECK_THROWS_AS(settings.LiveSlot({Operation::Remove, 2, released.revision}),
                    contracts::BusyError);
    CHECK_THROWS_AS(settings.LiveSlot({Operation::Remove, 3, released.revision}),
                    contracts::BusyError);
    // Retiring an unresolved default can change just the protected set.
    input.release_default = true;
    live.SettingsChanged();
    REQUIRE(events.Wait([&] { return !live.snapshot().capture.protected_slots[3]; }));
    CHECK_FALSE(settings.LiveSlot({Operation::Remove, 3, released.revision})
                    .settings_state.workflows.live.model_at(3));
  }
  CHECK(failures == 0);
  CHECK(starts == 1);
}

TEST_CASE("Held Live previews and connected clicks keep their exact source and ordered recipe",
          "[controller][live][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  namespace gpu = frameworks::gpu;
  namespace imaging = backend::imaging;
  testsupport::TestGate first_preview{"older held preview completed"},
      second_preview{"current held preview completed"};
  auto state = std::make_shared<ControlledLiveCapture>();

  struct Following {
    testsupport::TestGate first{"following copy"}, second{"pending Hold Next copy"},
        renewed{"redraw before renewed Hold"}, resumed{"redraw before Resume"};
    std::atomic<testsupport::TestGate*> gate{&first};
    std::atomic_uint64_t sequence{1};
    std::atomic_uint materializations{};
  } following;

  struct Sample : ControlledLiveAlgorithm {
    Sample(std::shared_ptr<ControlledLiveCapture> state, gpu::DeviceExecution device_execution,
           testsupport::TestGate& first_gate, testsupport::TestGate& second_gate,
           Following& sequence_state, std::shared_ptr<media::LivePolicyCompiler> policy_compiler)
        : ControlledLiveAlgorithm(state),
          execution(std::move(device_execution)),
          first(first_gate),
          second(second_gate),
          following(sequence_state),
          capture(std::move(state)),
          compiler(std::move(policy_compiler)) {}

    gpu::DeviceExecution execution;
    testsupport::TestGate& first;
    testsupport::TestGate& second;
    Following& following;
    std::shared_ptr<ControlledLiveCapture> capture;
    std::shared_ptr<media::LivePolicyCompiler> compiler;
    media::LiveHeldRenderer renderer;
    std::shared_ptr<const media::LiveDetectionCompletion> latest;
    media::LiveDisplaySettings display;

    void ConfigureModel(bool, media::LiveDisplaySettings next, bool) override { display = next; }

    LiveModelState ModelState() const override {
      auto state = ControlledLiveAlgorithm::ModelState();
      state.performance.inference_samples = static_cast<std::uint32_t>(following.sequence.load());
      return state;
    }

    void RefreshFollowing() override {
      if (latest)
        capture->Offer();
    }

    std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* frame) override {
      auto available = ControlledLiveAlgorithm::AcquireOutput(frame);
      if (available) {
        available->display = display;
        available->arrival.ordinal = following.sequence.load();
        capture->paired_arrival = available->arrival;
        capture->progress.load()->arrived(available->arrival);
      }
      return available;
    }

    std::shared_ptr<const LivePolicyRead> policy;

    void ConfigurePolicy(std::shared_ptr<const LivePolicyRead> value,
                         media::LiveViewRequest) override {
      policy = std::move(value);
    }

    bool EnqueueCapture(gpu::ImagePlaneView clean, gpu::ImagePlaneView semantic,
                        std::uintptr_t stream,
                        mmltk::backend::media::live::LiveCompositeOutputLease&,
                        media::LiveAnalysisProduct& analysis, std::stop_token, bool) override {
      const auto w = clean.descriptor.width, h = clean.descriptor.height;
      const auto device_stream = reinterpret_cast<cudaStream_t>(stream);
      const auto sequence = following.sequence.load();
      if (!latest || latest->frame().sequence != sequence) {
        latest = LiveAnalysisFixture::WhitePixelCompletion(
            {1, sequence}, {w, h}, device_stream, execution, compiler, policy,
            capture->ready_generation.load(), capture->catalog, {}, 0, sequence, true,
            capture->paired_arrival);
        ++following.materializations;
      }
      gpu::ensure_cuda_ok(
          cudaMemset2DAsync(reinterpret_cast<void*>(clean.data), clean.descriptor.pitch_bytes, 0,
                            w * 4, h, device_stream),
          "clear test image");
      gpu::ensure_cuda_ok(
          cudaMemsetAsync(reinterpret_cast<void*>(clean.data), 255, 4, device_stream),
          "write white test source");
      gpu::ensure_cuda_ok(
          cudaMemset2DAsync(reinterpret_cast<void*>(semantic.data), semantic.descriptor.pitch_bytes,
                            0, w * 4, h, device_stream),
          "clear test semantics");
      LiveAnalysisFixture::Display(analysis, latest, policy);
      if (auto* gate = following.gate.exchange(nullptr))
        gate->ArriveAndWait();
      return true;
    }

    void RenderHeld(gpu::SystemImageRuntime& runtime,
                    gpu::SystemImageRuntime::OutputCandidate& destination,
                    const media::LiveAnalysisProduct& source, media::LiveAnalysisProduct& output,
                    std::shared_ptr<const LivePolicyRead> requested_policy,
                    media::LiveViewRequest view, media::LiveDisplaySettings requested_display,
                    std::stop_token stop) override {
      renderer.Render(runtime, destination, source, output, std::move(requested_policy), view,
                      requested_display, stop);
      if (view.preview.opacity == .25F)
        first.ArriveAndWait();
      if (view.preview.opacity == .75F)
        second.ArriveAndWait();
      if (auto* gate = following.gate.exchange(nullptr))
        gate->ArriveAndWait();
    }
  };

  TestNotification events;
  testsupport::ScopedTempDir root{"live-confirmed-geometry"};
  const auto path = controlled_model_settings(root.path(), *state);
  LiveSystem* receiver{};
  auto devices = gpu::discover_cuda_devices();
  REQUIRE(!devices.empty());
  std::atomic_bool notify_settings{true};
  SettingsSystem settings{[&](auto) {
                            if (receiver && notify_settings)
                              receiver->SettingsChanged();
                          },
                          devices};
  REQUIRE(settings.Load(path).applied());
  ModelSystem model{settings, [] { return std::make_unique<ArtifactModelRuntime>(); }};
  LiveSystem live{kDevice,
                  [&](VisualDeviceSettings device, const auto& config, auto revisions) {
                    auto execution = resolve_visual_device_execution(device);
                    return make_visual_runtime(
                        device, execution, std::move(revisions), 5U,
                        std::make_unique<Sample>(state, execution, first_preview, second_preview,
                                                 following, config.policies),
                        gpu::DeviceContextMode::PrimaryInterop);
                  },
                  events.sink(),
                  {},
                  &settings,
                  &model};
  receiver = &live;
  const auto unblock = release_on_exit(following.first, following.second, following.renewed,
                                       following.resumed, first_preview, second_preview);
  media::LiveLayerEdit insert;
  insert.value = media::LiveAssistLayer{.id = {1}};
  insert.value->recipe.color.enabled = true;
  insert.value->recipe.connected = true;
  auto version = live.EffectivePolicy().settings_version;
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, insert});
  (void)live.EditPolicy({version, media::LiveEditDelivery::Commit, insert});
  version = live.EffectivePolicy().settings_version;
  start_camera_frame(live, *state, {8, 4});
  REQUIRE(following.first.WaitEntered(5s));
  notify_settings = false;
  contracts::SettingsUpdateRequest confidence;
  confidence.updates.push_back({"workflows.live.display.confidence", .75});
  REQUIRE(settings.Update(std::move(confidence)).live_policy_version == version);
  following.first.Release();
  const auto first_frame = await_frame(live, events, 1);
  auto acknowledged = read_frame(live, first_frame.frame);
  CHECK(acknowledged.analysis().decisions()->request->inherited_confidence == .75F);
  const auto initial_image = live.ImageSnapshot(first_frame.frame);
  REQUIRE(initial_image);
  const auto first_binding = spatial_binding(initial_image->capture);
  REQUIRE(live.AssistClick({first_frame.frame,
                            {1},
                            version,
                            first_frame.policy_revision,
                            0,
                            0,
                            {},
                            imaging::AssistSeedShape::Connected,
                            first_binding})
              .assist_pending);
  const auto await_assist = [&] {
    return await_snapshot(live, events, [](const auto& s) {
      return !s.assist_pending && s.assist_result.has_value();
    });
  };
  const auto await_following_swatch = [&] {
    const auto result = await_assist();
    REQUIRE(result.assist_result->swatch);
    CHECK(result.assist_result->swatch->value == 1.F);
    CHECK(result.hold == LiveHoldPhase::Following);
    return result.policy_revision;
  };
  await_following_swatch();
  CHECK(live.EffectivePolicy().policy.layers.front().recipe.color.swatch.value == 1.F);
  // Restore black support for the connected-selection checks below.
  auto black = live.EffectivePolicy().policy.layers.front();
  black.recipe.color.swatch = {};
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview,
                         media::LiveLayerEdit{{media::LiveListOperation::Replace, 0, 0}, black}});
  notify_settings = true;
  live.SettingsChanged();
  REQUIRE(live.Hold({}).hold == LiveHoldPhase::Next);
  following.gate = &following.second;
  state->Offer();
  REQUIRE(following.second.WaitEntered(5s));
  const auto revised =
      live.EditPolicy({version, media::LiveEditDelivery::Preview, media::LiveGainEdit{4}});
  following.second.Release();
  const auto selected =
      await_snapshot(live, events, [](const auto& s) { return s.hold == LiveHoldPhase::Held; });
  REQUIRE(selected.held_frame == selected.frame);
  auto next = read_frame(live, selected.frame);
  CHECK(next.analysis().decisions()->request->edit_revision == revised.policy_revision);
  CHECK(next.analysis().decisions()->policy->revision !=
        acknowledged.analysis().decisions()->policy->revision);
  const auto completion = next.analysis().completion();
  REQUIRE(completion);
  const auto selection = next.selection();
  CHECK(selection == next.analysis().decisions());
  CHECK(completion->initial()->request->inherited_confidence !=
        selection->request->inherited_confidence);
  CHECK(completion == acknowledged.analysis().completion());
  CHECK(following.materializations == 1);
  acknowledged = {};
  auto borrowed = live.BorrowDocument(selected.frame);
  REQUIRE(borrowed.valid());
  const auto preview = [&](float opacity) {
    return live.PreviewAssist({selected.frame,
                               live.snapshot().policy_revision,
                               {media::LiveAssistView::Selection, {1}, opacity}});
  };
  (void)preview(.25F);
  REQUIRE(first_preview.WaitEntered(5s));
  const auto original_layer = live.EffectivePolicy().policy.layers.front();
  for (const auto algorithm :
       {imaging::AssistEdgeAlgorithm::Canny, imaging::AssistEdgeAlgorithm::Sobel,
        original_layer.recipe.edge.algorithm}) {
    auto layer = original_layer;
    layer.recipe.edge.algorithm = algorithm;
    const auto edited =
        live.EditPolicy({version, media::LiveEditDelivery::Preview,
                         media::LiveLayerEdit{{media::LiveListOperation::Replace, 0, 0}, layer}});
    CHECK(live.EffectivePolicy().policy.layers.front().recipe.edge.algorithm == algorithm);
    CHECK(live.snapshot().policy_revision == edited.policy_revision);
    CHECK(live.snapshot().frame == selected.frame);
  }
  auto newest = preview(.75F);
  first_preview.Release();
  REQUIRE(second_preview.WaitEntered(5s));
  CHECK(live.snapshot().frame == selected.frame);
  CHECK(live.ImageSnapshot(selected.frame)->view != newest.view);
  second_preview.Release();
  const auto drawn = [&] {
    return await_snapshot(live, events, [&](const auto& s) {
      const auto image = live.ImageSnapshot(s.frame);
      return image && image->view == s.view && !s.assist_pending;
    });
  };
  auto current = drawn();
  auto expected_selection = selection;
  for (bool resume : {false, true}) {
    // CLEANUP-IGNORE: Preview continuity and cross-device held-frame migration independently verify a view revision before reading their retained image.
    CHECK(current.view == newest.view);
    auto preview_read = read_frame(live, current.frame);
    CHECK(preview_read.analysis().completion() == completion);
    CHECK(preview_read.selection() == expected_selection);
    CHECK(preview_read.analysis().decisions() != expected_selection);
    CHECK(preview_read.analysis().decisions()->view == newest.view);
    CHECK(borrowed.document->facts() == selected.document);
    auto preview_document = live.BorrowDocument(current.frame);
    REQUIRE(preview_document.valid());
    const auto displayed = preview_read.analysis().decisions();
    auto& pending = resume ? following.resumed : following.renewed;
    following.gate = &pending;
    (void)live.PreviewAssist(
        {current.frame, current.policy_revision, {media::LiveAssistView::Combined, {}, .6F}});
    REQUIRE(pending.WaitEntered(5s));
    if (resume)
      REQUIRE(live.Resume().hold == LiveHoldPhase::Following);
    const auto previous_hold = current.held_selection;
    const auto reheld = live.Hold({current.frame});
    REQUIRE(reheld.held_frame == current.frame);
    CHECK(reheld.held_selection != previous_hold);
    auto renewed = live.ReadAnalysis(current.frame);
    auto document = live.BorrowDocument(current.frame);
    REQUIRE(renewed.valid());
    REQUIRE(document.valid());
    CHECK(renewed.selection() == displayed);
    CHECK(&renewed.analysis() == &preview_read.analysis());
    CHECK(renewed.analysis().completion() == completion);
    CHECK(renewed.image().plane(0).plane().data == preview_read.image().plane(0).plane().data);
    CHECK(document.document == preview_document.document);
    REQUIRE(document.image_metadata);
    REQUIRE(preview_document.image_metadata);
    CHECK(*document.image_metadata == *preview_document.image_metadata);
    CHECK(preview_read.selection() == expected_selection);
    CHECK(next.selection() == selection);
    CHECK(following.materializations == 1);
    pending.Release();
    current = drawn();
    CHECK(live.ReadAnalysis(current.frame).selection() == displayed);
    newest = live.PreviewAssist({current.frame, current.policy_revision, newest.view.preview});
    current = drawn();
    expected_selection = displayed;
  }
  next = {};
  const auto click = [&](std::uint32_t x, std::uint32_t y,
                         std::optional<imaging::AssistSeedOperation> op,
                         imaging::AssistSeedShape shape = imaging::AssistSeedShape::Connected) {
    auto s = drawn();
    auto r = live.AssistClick({s.frame,
                               {1},
                               version,
                               s.policy_revision,
                               x,
                               y,
                               op,
                               shape,
                               first_binding,
                               s.held_selection});
    REQUIRE(r.assist_pending);
    const auto result = *await_assist().assist_result;
    INFO(result.detail);
    if (!op)
      REQUIRE(result.swatch);
    return result;
  };
  CHECK_THROWS_AS(live.AssistClick({selected.frame,
                                    {1},
                                    version,
                                    current.policy_revision,
                                    1,
                                    1,
                                    imaging::AssistSeedOperation::Add,
                                    imaging::AssistSeedShape::Connected,
                                    first_binding,
                                    selected.held_selection}),
                  contracts::BusyError);
  LiveAssistClick stale{current.frame,
                        {1},
                        version,
                        current.policy_revision + 1,
                        0,
                        0,
                        imaging::AssistSeedOperation::Add,
                        imaging::AssistSeedShape::Brush,
                        first_binding,
                        current.held_selection};
  CHECK_THROWS_AS(live.AssistClick(stale), contracts::BusyError);
  stale.edit_revision = current.policy_revision;
  stale.x = current.frame.extent.width;
  CHECK_THROWS_AS(live.AssistClick(stale), contracts::InvalidIntentError);
  CHECK_FALSE(live.snapshot().assist_pending);
  CHECK(click(0, 0, {}).swatch->value == 1.F);
  CHECK(click(1, 1, {}).swatch->value == 0.F);
  CHECK_FALSE(click(0, 0, imaging::AssistSeedOperation::Add).eligible);
  stale.edit_revision = live.snapshot().policy_revision;
  stale.x = 0;
  media::LiveLayerEdit preceding;
  preceding.value = media::LiveAssistLayer{.id = {2}, .enabled = false};
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, preceding});
  CHECK_THROWS_AS(live.AssistClick(stale), contracts::BusyError);
  const auto brushed =
      click(0, 0, imaging::AssistSeedOperation::Add, imaging::AssistSeedShape::Brush);
  REQUIRE(brushed.eligible);
  CHECK(brushed.request.held_selection == current.held_selection);
  CHECK(brushed.request.shape == imaging::AssistSeedShape::Brush);
  const auto shifted = live.EffectivePolicy();
  REQUIRE(shifted.policy.layers.size() == 2);
  CHECK(shifted.policy.layers.front() == *preceding.value);
  CHECK(shifted.policy.layers.back().id == media::LiveLayerId{1});
  REQUIRE(shifted.policy.layers.back().recipe.seeds.size() == 1);
  CHECK(shifted.policy.layers.back().recipe.seeds.front().shape == imaging::AssistSeedShape::Brush);
  preceding.operation = media::LiveListOperation::Remove;
  preceding.value.reset();
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, preceding});
  media::LiveSeedEdit undo;
  undo.operation = media::LiveListOperation::Remove;
  undo.layer = {1};
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, undo});
  CHECK(live.EffectivePolicy().policy.layers.front().recipe.seeds.empty());
  CHECK(click(1, 1, imaging::AssistSeedOperation::Add).eligible);
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, media::LiveGainEdit{3}});
  CHECK(click(2, 1, imaging::AssistSeedOperation::Subtract).eligible);
  const auto recipe = live.EffectivePolicy().policy;
  REQUIRE(recipe.layers.size() == 1);
  REQUIRE(recipe.layers[0].recipe.seeds.size() == 2);
  auto reordered = recipe.layers.front();
  std::ranges::reverse(reordered.recipe.seeds);
  const media::LiveLayerEdit replace{{media::LiveListOperation::Replace, 0, 0}, reordered};
  CHECK_THROWS_AS(live.EditPolicy({version, media::LiveEditDelivery::Preview, replace}),
                  contracts::InvalidIntentError);
  CHECK(live.EffectivePolicy().policy == recipe);
  undo.index = 1;
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, undo});
  undo.operation = media::LiveListOperation::Insert;
  undo.value = recipe.layers[0].recipe.seeds.back();
  auto duplicate = undo;
  duplicate.value = recipe.layers[0].recipe.seeds.front();
  CHECK_THROWS_AS(live.EditPolicy({version, media::LiveEditDelivery::Preview, duplicate}),
                  contracts::InvalidIntentError);
  REQUIRE(live.EffectivePolicy().policy.layers.front().recipe.seeds.size() == 1);
  auto substitute = undo;
  substitute.operation = media::LiveListOperation::Replace;
  substitute.index = 0;
  for (const auto& seed :
       {recipe.layers[0].recipe.seeds.back(), recipe.layers[0].recipe.seeds.front()}) {
    substitute.value = seed;
    (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, substitute});
    CHECK(live.EffectivePolicy().policy.layers.front().recipe.seeds == std::vector{seed});
  }
  (void)live.EditPolicy({version, media::LiveEditDelivery::Preview, undo});
  (void)live.EditPolicy({version, media::LiveEditDelivery::Apply});
  version = live.EffectivePolicy().settings_version;
  CHECK(settings.live_policy_candidate().policy == recipe);
  SettingsSystem reloaded;
  REQUIRE(reloaded.Load(path).applied());
  auto restored_recipe = recipe;
  for (auto& layer : restored_recipe.layers)
    if (layer.binding)
      layer.binding->geometry = {};
  CHECK(reloaded.live_policy_candidate().policy == restored_recipe);
  CHECK(borrowed.valid());
  auto previous = drawn();
  auto failed = live.PreviewAssist(
      {previous.frame, previous.policy_revision, {media::LiveAssistView::Layer, {99}, .5F}});
  previous = drawn();
  CHECK(previous.view == failed.view);
  CHECK_FALSE(previous.view_failure.empty());
  auto fallback = live.ImageSnapshot(previous.frame);
  REQUIRE(fallback);
  CHECK_FALSE(fallback->preview_applied);
  CHECK(fallback->assist_failure == previous.view_failure);
  {
    auto pixels = live.BorrowFrame();
    auto read = live.ReadAnalysis(previous.frame);
    auto document = live.BorrowDocument(previous.frame);
    REQUIRE(pixels.valid());
    REQUIRE(read.valid());
    REQUIRE(document.valid());
    CHECK(pixels.plane(0).revision() == previous.frame.revision);
    CHECK(read.image().plane(0).plane().data == pixels.plane(0).plane().data);
    CHECK(document.pixels.plane(0).plane().data == pixels.plane(0).plane().data);
    CHECK(document.document->facts() == fallback->document);
    CHECK(fallback->document == previous.document);
    CHECK(read.analysis().decisions()->assist_failure == fallback->assist_failure);
  }
  CHECK(click(0, 0, {}).swatch->value == 1.F);
  previous = drawn();
  auto retry = live.PreviewAssist({previous.frame, previous.policy_revision, failed.view.preview});
  CHECK(retry.view.revision > failed.view.revision);
  (void)drawn();
  for (bool newer : {false, true}) {
    const auto before_preview = live.snapshot();
    (void)live.PreviewAssist({before_preview.frame,
                              before_preview.policy_revision,
                              {media::LiveAssistView::Combined, {}, .6F}});
    auto held = drawn();
    const auto preview_image = live.ImageSnapshot(held.frame);
    REQUIRE(preview_image);
    REQUIRE(preview_image->preview_applied);
    auto reader = live.ReadAnalysis(held.frame);
    if (newer) {
      ++following.sequence;
      state->Offer();
      const auto hidden_frame = await_snapshot(
          live, events, [](const auto& s) { return s.performance.inference_samples == 2; });
      CHECK(hidden_frame.frame == held.frame);
      CHECK(following.materializations == 1);  // No receiver copy of the newer, hidden completion.
    }
    (void)live.Resume();
    const auto resumed = await_snapshot(live, events, [&](const auto& s) {
      const auto image = live.ImageSnapshot(s.frame);
      return s.frame != held.frame && image &&
             image->view.preview.view == media::LiveAssistView::Off &&
             image->capture_frame.sequence == following.sequence.load();
    });
    auto active = read_frame(live, resumed.frame);
    const auto layer = active.image().plane(1).plane();
    std::array<std::uint8_t, 4> pixel{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(pixel.data(), reinterpret_cast<const void*>(layer.data), 4,
                                  cudaMemcpyDeviceToHost));
    CHECK(pixel == std::array<std::uint8_t, 4>{});
    CHECK(following.materializations == (newer ? 2 : 1));
    CHECK(resumed.performance.inference_samples == following.sequence.load());
    CHECK(reader.analysis().frame().sequence == 1);
    if (!newer)
      REQUIRE(live.Hold({active.frame()}).held_frame == active.frame());
  }
  // Following clicks are spatial input, not a race with recycled display slots.
  // Keep their original UI frame identity while admitting a current clean image.
  const auto streaming_frame = live.snapshot();
  const auto streaming_image = live.ImageSnapshot(streaming_frame.frame);
  REQUIRE(streaming_image);
  LiveAssistClick streaming{.frame = first_frame.frame,
                            .layer = {1},
                            .policy_version = version,
                            .edit_revision = streaming_frame.policy_revision,
                            .x = 0,
                            .y = 0,
                            .seed = {},
                            .binding = spatial_binding(streaming_image->capture)};
  REQUIRE(live.AssistClick(streaming).assist_pending);
  streaming.edit_revision = await_following_swatch();
  ++streaming.binding.geometry.generation;
  CHECK_THROWS_AS(live.AssistClick(streaming), contracts::BusyError);
  live.SetInputPeer(22);
  const auto peer_change = live.snapshot();
  CHECK_FALSE(peer_change.assist_result);
  CHECK_FALSE(peer_change.assist_pending);
  CHECK(live.EffectivePolicy().policy == recipe);
  stop_and_wait(live, events);
  live.SetInputPeer(0);
  CHECK(borrowed.valid());
  const auto read_image = [](const auto& borrowed_plane) {
    const auto plane = borrowed_plane.plane();
    const auto row = plane.descriptor.row_bytes();
    std::vector<std::uint8_t> bytes(row * plane.descriptor.height);
    int previous_device{};
    MMLTK_REQUIRE_CUDA(cudaGetDevice(&previous_device));
    MMLTK_REQUIRE_CUDA(cudaSetDevice(borrowed_plane.device()));
    const mmltk::testsupport::ScopedTestCleanup restore(
        [previous_device] { static_cast<void>(cudaSetDevice(previous_device)); });
    MMLTK_REQUIRE_CUDA(frameworks::gpu::test_support::read_runtime_plane(
        plane, std::as_writable_bytes(std::span{bytes})));
    return bytes;
  };
  const auto held_clean = read_image(borrowed.pixels.plane(0));
  const auto held_semantic = read_image(borrowed.pixels.plane(1));
  const auto destination = devices.size() > 1 ? devices[1].ordinal : devices.front().ordinal;
  contracts::SettingsUpdateRequest switch_device;
  switch_device.updates.push_back({"workflows.live.request.device_id", std::int64_t{destination}});
  // This camera fixture has no dataset service to supply a resize policy.
  switch_device.updates.push_back(
      {"workflows.live.samples.resize",
       static_cast<std::uint64_t>(media::LiveResizePreference::Letterbox)});
  use_capture_save_size(settings, std::move(switch_device));
  state->observe_capture = [](auto& facts) {
    facts.committed = {0, 0, 4, 8};
  };
  (void)live.Start({.source = LiveSource::VideoDevice, .extent = {4, 8}});
  REQUIRE(
      events.Wait([&] { return live.snapshot().capture.committed == VisualRegion{0, 0, 4, 8}; }));
  auto migrated = live.snapshot().frame;
  CHECK(migrated.extent == VisualExtent{8, 4});
  REQUIRE(live.Hold({migrated}).held_frame == migrated);
  auto pinned = drawn();
  auto newer = live.PreviewAssist(
      {pinned.frame, pinned.policy_revision, {media::LiveAssistView::Combined, {}, .6F}});
  const auto redrawn = drawn();
  // CLEANUP-IGNORE: Preview continuity and cross-device held-frame migration independently verify a view revision before reading their retained image.
  CHECK(redrawn.view == newer.view);
  auto exact = read_frame(live, redrawn.frame);
  CHECK(exact.frame().extent == VisualExtent{8, 4});
  CHECK(exact.image().plane(0).device() == destination);
  CHECK(borrowed.pixels.plane(0).device() == 0);
  const auto migrated_clean = read_image(exact.image().plane(0));
  REQUIRE(migrated_clean.size() == held_clean.size());
  for (std::size_t offset = 0; offset < held_clean.size(); ++offset)
    if (offset % 4U != 3U)
      REQUIRE(migrated_clean[offset] == held_clean[offset]);
  CHECK(read_image(borrowed.pixels.plane(1)) == held_semantic);
  CHECK(exact.analysis().decisions()->view == newer.view);
  REQUIRE(events.Wait([&] {
    const auto geometry = live.snapshot().save_geometry;
    return geometry.Ready() && geometry.extent == VisualExtent{4, 8};
  }));
  {
    const auto training = live.BorrowHeldTrainingDocument(redrawn.frame);
    REQUIRE(training.exact.valid());
    REQUIRE(training.materialize);
    const auto retained = training.materialize(redrawn.held_selection);
    CHECK(retained.meaning.source.target == VisualExtent{8, 4});
    CHECK(retained.meaning.source.sample_region == VisualRegion{0, 0, 8, 4});
    CHECK(retained.meaning.source.target != live.snapshot().save_geometry.extent);
    CHECK(retained.meaning.source.size == media::LiveSaveSize::Capture);
  }
  (void)live.Resume();
  stop_and_wait(live, events);
  CHECK(exact.valid());
  CHECK(borrowed.valid());
  exact = {};
  borrowed = {};
  receiver = nullptr;
}

TEST_CASE(
    "Native Live follows distinct camera detections while a consumer retains the preceding "
    "receiver pixels",
    "[controller][live][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  bool measure_held = false;
  bool ran_child = false;
  SECTION("The first displayed held revision retains the originating detector end") {
    if (!media::test_support::in_measurement_child()) {
      const auto child = media::test_support::run_measurement_child(
          "Native Live follows distinct camera detections*",
          "The first displayed held revision retains the originating detector end");
      INFO(child.output_text);
      REQUIRE(child.exit_code == 0);
      ran_child = true;
    } else
      measure_held = true;
  }
  SECTION("Following images under receiver pressure") {
  }
  if (ran_child)
    return;
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  namespace rfdetr = backend::models::rfdetr;
  testsupport::ScopedTempDir directory("live-native-following");
  media::test_support::LiveCaptureFixture camera(directory / "video7", 1);
  static constexpr VisualExtent extent{32, 32};
  auto settings_state = contracts::default_gui_settings_state();
  auto& chosen = settings_state.workflows.live;
  chosen.video_device_path = camera.path();
  // The in-process camera supplies V4L2 user buffers. It has no supervised USB endpoint.
  chosen.capture_transport.camera = backend::media::capture::CaptureTransport::V4l2;
  chosen.capture_crop = extent;
  chosen.capture_regions = {{0, 0, extent}};
  chosen.rate_cap = {};
  chosen.enable_model = true;
  chosen.model_source = contracts::ModelSelectionSource::Custom;
  chosen.model_input = contracts::ModelArtifactInputKind::Onnx;
  chosen.engine = measure_held ? rfdetr::InferenceArtifactKind::Onnx
                               : GENERATE(rfdetr::InferenceArtifactKind::Onnx,
                                          rfdetr::InferenceArtifactKind::TensorRt);
  CAPTURE(static_cast<unsigned>(chosen.engine));
  chosen.request.onnx_path = directory / "following.onnx";
  chosen.request.resolution = 8;
  chosen.request.device_id = 0;
  chosen.display = {.confidence = .5F, .labels = true, .masks = true, .boxes = true};
  rfdetr::test_support::write_prediction_model(chosen.request.onnx_path);
  SettingsSystem settings{{}, {{.ordinal = 0, .name = "Test GPU"}}};
  REQUIRE(
      settings.Load(test_support::install_settings(directory.path(), settings_state)).applied());
  ModelSystem model{settings, [] { return std::make_unique<ArtifactModelRuntime>(); }};

  struct Observations {
    TestNotification events;
    std::atomic_uint64_t first_detected{}, detected{}, busy_after{}, busy_revision{};
  } observed;

  LiveNativeConfiguration config{.video_device_directory = directory.path()};
  // Mark the first BGR pixel of each filled driver buffer before its normal camera upload.
  media::test_support::LiveCaptureIntercept driver(
      camera, [](auto forward, int, unsigned long operation, void* argument) noexcept {
        const int status = forward();
        if (!status && operation == VIDIOC_DQBUF) {
          const auto& buffer = *static_cast<v4l2_buffer*>(argument);
          reinterpret_cast<std::uint8_t*>(buffer.m.userptr)[0] =
              static_cast<std::uint8_t>(buffer.sequence + 1);
        }
        return status;
      });
  config.capture_api = driver.api();
  config.detection_completed = [&](auto completion) {
    const auto sequence = completion->capture_frame().sequence;
    std::uint64_t first{};
    observed.first_detected.compare_exchange_strong(first, sequence);
    observed.detected = sequence;
    observed.events.notify();
  };
  LiveSystem live({.device = 0, .maximum_width = extent.width, .maximum_height = extent.height},
                  make_native_live_runtime, observed.events.sink(),
                  {.context = &observed,
                   .write =
                       [](void* context, VisualDiagnosticFact fact) noexcept {
                         if (fact.operation != VisualDiagnosticOperation::FrameOutputBusy)
                           return;
                         auto& obs = *static_cast<Observations*>(context);
                         obs.busy_revision = fact.generation;
                         obs.busy_after = obs.detected.load();
                         obs.events.notify();
                       }},
                  &settings, &model, std::move(config));
  const testsupport::ScopedTestCleanup shutdown([&] { live.Shutdown(); });
  live.SetInputPeer(1);
  REQUIRE(live.Start({.source = LiveSource::VideoDevice, .extent = extent}).running);
  REQUIRE(observed.events.Wait(
      [&] {
        auto state = live.snapshot();
        return state.frame.valid() && state.capture.mode == LiveCaptureMode::Editing &&
               state.model_phase == LiveModelPhase::Ready;
      },
      60s));
  REQUIRE(live.CancelCropEdit().crop_pending);
  REQUIRE(
      observed.events.Wait([&] { return live.snapshot().performance.producer_samples == 1; }, 30s));
  if (measure_held) {
    const auto original = live.snapshot();
    auto read = read_frame(live, original.frame);
    const auto completion = read.analysis().completion();
    REQUIRE(completion);
    REQUIRE(completion->detector().valid());
    REQUIRE(original.performance.timing.source_session == completion->arrival().session);
    const auto hold = live.Hold({original.frame});
    REQUIRE(hold.held_frame == original.frame);
    const auto request = live.PreviewAssist(
        {original.frame, hold.policy_revision, {media::LiveAssistView::Combined, {}, .6F}});
    REQUIRE(observed.events.Wait(
        [&] {
          const auto replacement = live.snapshot();
          const auto metadata = live.ImageSnapshot(replacement.frame);
          return replacement.frame != original.frame && metadata && metadata->view == request.view;
        },
        30s));
    const auto replacement = live.snapshot();
    auto composed = read_frame(live, replacement.frame);
    REQUIRE(composed.analysis().completion() == completion);
    const auto stamp = common::system::steady_clock_now_ns();
    const auto presented = [&](std::uint64_t peer) {
      live.ObservePresentation({completion->arrival().session, replacement.frame.revision, stamp,
                                media::LivePresentationStatus::Presented, peer, 7, stamp, stamp,
                                1});
    };
    const auto* analysis = media::performance::AnalysisMeasurement::configured();
    const auto* base = media::performance::LiveMeasurement::configured();
    REQUIRE(analysis);
    REQUIRE(base);
    const auto& window = analysis->windows.front();
    presented(2);
    REQUIRE(window.commit_count == 0);
    presented(1);
    presented(1);
    REQUIRE(window.commit_count == 1);
    const auto& physical = window.commits.front();
    CHECK(physical.frame.arrival == completion->arrival());
    CHECK(physical.frame.model == completion->generation());
    CHECK(physical.frame.detector_end == completion->detector().end_ns);
    CHECK(physical.produced == completion->produced_ns());
    CHECK(physical.stamp == stamp);
    CHECK(physical.valid());
    CHECK_FALSE(physical.estimated);
    CHECK(
        base->windows[0].counters[media::performance::CounterMetric::presented_analyzed_products] ==
        0);
    CHECK(live.snapshot().performance.producer_samples == original.performance.producer_samples);
    CHECK(live.snapshot().performance.timing.display_frames_behind.has_value());
    CHECK(live.snapshot().held_frame == replacement.frame);
    stop_and_wait(live, observed.events);
    return;
  }
  const auto pixels = [&](const LiveAnalysisRead& read) {
    std::array<std::array<std::uint8_t, extent.width * extent.height * 4>, 2> result;
    for (std::size_t i = 0; i < result.size(); ++i) {
      const auto plane = read.image().plane(i).plane();
      REQUIRE(plane.descriptor.width == extent.width);
      REQUIRE(plane.descriptor.height == extent.height);
      REQUIRE(plane.descriptor.row_bytes() == extent.width * 4);
      MMLTK_REQUIRE_CUDA(frameworks::gpu::test_support::read_runtime_plane(
          plane, std::as_writable_bytes(std::span{result[i]})));
    }
    return result;
  };
  const auto published = [&](std::uint64_t sequence) {
    const auto metadata = live.ImageSnapshot(live.snapshot().frame);
    return metadata && metadata->analyzed && metadata->capture_frame.sequence == sequence;
  };
  const auto borrow = [&](std::uint64_t sequence) {
    const auto snapshot = live.snapshot();
    auto read = read_frame(live, snapshot.frame);
    const auto metadata = live.ImageSnapshot(snapshot.frame);
    REQUIRE(metadata);
    REQUIRE(metadata->analyzed);
    REQUIRE(read.model());
    REQUIRE(read.analysis().completion());
    const auto& completed = *read.analysis().completion();
    CHECK(completed.capture_frame() == LiveFrameId{snapshot.capture.identity.session, sequence});
    CHECK(completed.frame() == metadata->capture_frame);
    CHECK(completed.capture() == metadata->capture);
    CHECK(completed.generation() == metadata->model_generation);
    CHECK(completed.generation() == read.model()->generation);
    REQUIRE(completed.initial());
    REQUIRE(read.selection());
    const auto& candidates = read.selection()->candidates;
    auto expected = candidates | std::views::filter([&](const auto& decision) {
                      return metadata->complete_decisions || decision.display;
                    });
    CHECK(std::ranges::equal(expected, metadata->decisions));
    CHECK(metadata->region_candidate_counts ==
          std::vector<std::uint32_t>{static_cast<std::uint32_t>(candidates.size())});
    REQUIRE_FALSE(metadata->labels.empty());
    REQUIRE(read.analysis().regions().size() == 1);
    const auto& region = read.analysis().regions().front();
    REQUIRE(region.count >= 2);
    REQUIRE(region.masks_available);
    const auto index =
        std::ranges::find(region.class_references, 0) - region.class_references.begin();
    REQUIRE(static_cast<std::size_t>(index) < region.count);
    const auto [r, g, b] = region.colors_rgb[index];
    const auto pair = pixels(read);
    CHECK(pair[0][0] == 16);
    CHECK(pair[0][1] == 24);
    CHECK(pair[0][2] == sequence);
    CHECK(pair[0][3] == 255);
    const auto mask = (28 * extent.width + 2) * 4;
    CHECK((std::array{pair[1][mask], pair[1][mask + 1], pair[1][mask + 2], pair[1][mask + 3]} ==
           std::array<std::uint8_t, 4>{r, g, b, 115}));
    // CUDA owns the box stroke; Iced captions use the paired labels above.
    // The native plane must not add a second numeric caption over the mask.
    CHECK(pair[1][(16 * extent.width + 7) * 4 + 3] == 255);
    CHECK(pair[1][12 * 4 + 3] == 115);
    CHECK(pair[1][8 * 4 + 3] == 115);
    return read;
  };
  std::vector<LiveAnalysisRead> retained;
  retained.push_back(borrow(1));
  CHECK(observed.first_detected == 1);
  const auto first_pair = pixels(retained.front());
  std::uint64_t sequence = 1;
  LiveSnapshot blocked;
  for (;;) {
    // This finite test source uses one byte for the physical identity in its pixels.
    REQUIRE(sequence < std::numeric_limits<std::uint8_t>::max() - 2);
    ++sequence;
    const auto previous = live.snapshot();
    camera.emit();
    REQUIRE(observed.events.Wait(
        [&] {
          return observed.detected == sequence &&
                 (published(sequence) || (observed.busy_after == sequence &&
                                          observed.busy_revision == previous.frame.revision));
        },
        30s));
    const auto current = live.snapshot();
    if (current.frame == previous.frame) {
      REQUIRE(current.performance.producer_samples == previous.performance.producer_samples);
      CHECK(current.performance.producer_fps == previous.performance.producer_fps);
      blocked = current;
      break;
    }
    CHECK(current.performance.producer_samples ==
          std::min(current.performance.window_size, previous.performance.producer_samples + 1));
    CHECK(current.performance.producer_fps > 0);
    CHECK(current.performance.producer_ms > 0);
    retained.push_back(borrow(sequence));
    CHECK(retained.front().image().plane(0).plane().allocation !=
          retained.back().image().plane(0).plane().allocation);
    CHECK(pixels(retained.front()) == first_pair);
  }
  REQUIRE(retained.size() >= 2);
  // Another individually released source completes inference under sustained receiver pressure.
  camera.emit();
  ++sequence;
  REQUIRE(observed.events.Wait(
      [&] {
        return observed.detected == sequence && observed.busy_after == sequence &&
               observed.busy_revision == blocked.frame.revision;
      },
      30s));
  const auto pressure = live.snapshot();
  CHECK(pressure.frame == blocked.frame);
  CHECK(pressure.performance.producer_samples == blocked.performance.producer_samples);
  CHECK(pressure.performance.producer_fps == blocked.performance.producer_fps);
  CHECK(pressure.performance.producer_ms == blocked.performance.producer_ms);
  CHECK(pressure.performance.capture_dropped == blocked.performance.capture_dropped);
  CHECK(pressure.performance.ingress_dropped == blocked.performance.ingress_dropped);
  CHECK(pressure.performance.model_dropped == blocked.performance.model_dropped);
  CHECK(pixels(retained.front()) == first_pair);
  retained.erase(retained.begin() + 1, retained.end());
  REQUIRE(observed.events.Wait([&] { return published(sequence); }, 30s));
  camera.emit();
  ++sequence;
  REQUIRE(observed.events.Wait([&] { return published(sequence); }, 30s));
  auto recovered = borrow(sequence);
  CHECK(live.snapshot().performance.producer_samples > pressure.performance.producer_samples);
  CHECK(recovered.frame() != retained.front().frame());
  CHECK(pixels(retained.front()) == first_pair);
  // Cover a drawn frame while the mailbox advances and another
  // dispatch arrives before the Hold command.
  const auto offered = recovered.frame();
  const auto completion = recovered.analysis().completion();
  recovered = {};
  for (unsigned i = 0; i < LiveAlgorithm::kReceiverSlots - 2U; ++i) {
    camera.emit();
    ++sequence;
    REQUIRE(observed.events.Wait([&] { return published(sequence); }, 30s));
  }
  const auto newer = live.snapshot().frame;
  REQUIRE(live.Hold({offered}).held_frame == offered);
  REQUIRE(observed.events.Wait(
      [&] {
        const auto frozen = live.snapshot();
        return frozen.held_frame == frozen.frame && frozen.frame != newer &&
               frozen.frame != offered;
      },
      30s));
  CHECK(read_frame(live, live.snapshot().frame).analysis().completion() == completion);
  CHECK(live.Resume().hold == LiveHoldPhase::Following);
  camera.emit();
  ++sequence;
  REQUIRE(observed.events.Wait([&] { return published(sequence); }, 30s));
  CHECK(pixels(retained.front()) == first_pair);
  static_cast<void>(live.Stop());
  REQUIRE(observed.events.Wait([&] { return !live.snapshot().running; }, 30s));
}

TEST_CASE(
    "Live skeletons recover smaller pinned staging after a refused growth while a reader remains "
    "held",
    "[live][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  namespace gpu = frameworks::gpu;
  auto runtime =
      make_native_live_runtime({.device = 0, .maximum_width = 16, .maximum_height = 16}, {},
                               std::make_shared<gpu::ImageProductRevisionSequence>());
  runtime->BeginWork();
  auto& algorithm = dynamic_cast<LiveAlgorithm&>(*runtime->model());
  const auto render = [&](const media::LiveAnalysisProduct& product, bool refuse) {
    gpu::SystemImageRuntime::CompletedOutput baseline;
    auto candidate = runtime->TryAcquireOutput(baseline);
    REQUIRE(candidate.valid());
    bool rejected = false;
    runtime->PublishRetained(candidate, 4, 4, [&](auto clean, auto semantic, auto stream) {
      MMLTK_REQUIRE_CUDA(cudaMemset2DAsync(reinterpret_cast<void*>(clean.data),
                                           clean.descriptor.pitch_bytes, 31, 16, 4,
                                           reinterpret_cast<cudaStream_t>(stream)));
      MMLTK_REQUIRE_CUDA(cudaMemset2DAsync(reinterpret_cast<void*>(semantic.data),
                                           semantic.descriptor.pitch_bytes, 0, 16, 4,
                                           reinterpret_cast<cudaStream_t>(stream)));
      refuse_skeleton_registration = refuse;
      try {
        algorithm.RenderAnalysis(semantic, stream, product, {});
      } catch (const std::length_error&) {
        rejected = true;
      }
      REQUIRE_FALSE(refuse_skeleton_registration);
    });
    if (!rejected)
      static_cast<void>(runtime->CommitOutput(std::move(candidate)));
    return !rejected;
  };
  media::LiveAnalysisProduct small, large;
  LiveAnalysisFixture{}.Deliver(small, {1, 1});
  LiveAnalysisFixture::DeliverLargeSchema(large, {1, 2}, 3);
  REQUIRE(render(small, false));
  auto held = runtime->Borrow();
  REQUIRE(held.valid());
  REQUIRE_FALSE(render(large, true));
  REQUIRE(render(small, false));
  std::uint8_t first{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(&first, reinterpret_cast<const void*>(held.plane(0).plane().data),
                                1, cudaMemcpyDeviceToHost));
  CHECK(first == 31);
  held = {};
}

TEST_CASE(
    "Live monitor selection responds to Stop, navigation and replacement before the first image",
    "[live][screen][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable for native screen publication");
  namespace fixture = backend::media::capture::test_support;
  enum class Departure {
    Stop,
    Navigate,
    Replace,
    Stay,
    Denied
  };
  const auto departure = GENERATE(Departure::Stop, Departure::Navigate, Departure::Replace,
                                  Departure::Stay, Departure::Denied);
  const bool denied = departure == Departure::Denied;
  fixture::ScreenCaptureFixture desktop(
      {.pattern = {.width = 83, .height = 71, .stationary = true, .producing = false},
       .delay = fixture::PortalStep::Start,
       .refuse = denied ? std::optional{fixture::PortalStep::Start} : std::nullopt});
  const bool limited = departure == Departure::Stay;
  const VisualDeviceSettings device{
    .device = 0, .maximum_width = limited ? 64U : 96U, .maximum_height = limited ? 48U : 80U};
  TestNotification events;
  std::string failure;
  std::mutex failures;
  LiveSystem live(device, make_native_live_runtime,
                  [&](auto event) {
                    if (const auto* failed = std::get_if<LiveFailed>(&event)) {
                      std::scoped_lock lock(failures);
                      failure = failed->detail;
                    }
                    events.notify();
                  },
                  {}, nullptr, nullptr, {.screen_bus_address = desktop.bus_address()});
  const testsupport::ScopedTestCleanup shutdown([&] { live.Shutdown(); });
  live.SetInputPeer(1);
  testsupport::console_output::ScopedStderrCapture console;
  const auto selecting = live.Start({});
  REQUIRE(selecting.running);
  CHECK(selecting.capture.mode == LiveCaptureMode::Selecting);
  REQUIRE(desktop.wait_for(fixture::PortalStep::Start, 12s));
  if (departure == Departure::Stop) {
    CHECK(live.Stop().cancellation_requested);
    const auto stopped =
        await_snapshot(live, events, [](const auto& s) { return !s.running; }, 12s);
    CHECK(stopped.completed_frames == 0);
    CHECK(desktop.wait_for_close());
    live.Shutdown();
    CHECK_FALSE(console.finish().contains("fatal: Live capture:"));
    return;
  }
  if (departure == Departure::Navigate)
    CHECK(live.CancelCropEdit().crop_pending);
  if (departure == Departure::Replace) {
    live.SetInputPeer(0);
    live.SetInputPeer(2);
  }
  desktop.resume();
  if (denied) {
    await_capture_failure(live, events);
    live.Shutdown();
    const auto output = console.finish();
    const auto first = output.find("fatal: Live capture:");
    REQUIRE(first != std::string::npos);
    CHECK(output.find("ScreenCast Start response", first) != std::string::npos);
    CHECK(output.find("fatal: Live capture:", first + 1) == std::string::npos);
    std::scoped_lock lock(failures);
    CHECK(failure.contains("ScreenCast Start response"));
    return;
  }
  const auto waiting_source = await_snapshot(
      live, events,
      [](const auto& s) { return s.capture.mode == LiveCaptureMode::WaitingForSource; }, 12s);
  CHECK(waiting_source.completed_frames == 0);
  CHECK_FALSE(live.BorrowFrame().valid());
  desktop.change({.width = 83, .height = 71, .stationary = true});
  auto wait_image = [&](bool preview) {
    return await_snapshot(
        live, events,
        [&](const auto& snapshot) {
          if (!snapshot.frame.valid() || snapshot.crop_pending ||
              (snapshot.capture.mode == LiveCaptureMode::Editing) != preview)
            return false;
          auto metadata = live.ImageSnapshot(snapshot.frame);
          return metadata && metadata->capture.identity == snapshot.capture.identity &&
                 metadata->capture.preview == preview;
        },
        12s);
  };
  if (departure == Departure::Stay) {
    const auto preview = wait_image(true);
    CHECK(preview.frame.extent == VisualExtent{56, 48});
    CHECK_FALSE(live.BorrowDocument(preview.frame).valid());
    CHECK_FALSE(live.ReadAnalysis(preview.frame).valid());
    CHECK_THROWS_AS(live.ApplyCrop({preview.capture.identity, {{UINT32_MAX, 0, 1, 1}}}),
                    contracts::InvalidIntentError);
    CHECK(live.snapshot().capture == preview.capture);
    REQUIRE(preview.capture.crop_refusal ==
            "Live image exceeds receiver capacity. Select a smaller crop.");
    CHECK(preview.capture.full_source);
    CHECK(preview.capture.rejected_placements.empty());
    CHECK(preview.capture.regions.empty());
    CHECK_FALSE(preview.capture.committed.valid());
    CHECK_THROWS_AS(live.CancelCropEdit(), contracts::InvalidIntentError);
    REQUIRE(
        live.ApplyCrop({preview.capture.identity, {preview.capture.default_crop}}).crop_pending);
  }
  auto first = wait_image(false);
  CHECK_FALSE(first.capture.crop_refusal);
  CHECK_FALSE(first.capture.previous_crop);
  CHECK(first.capture.full_source == !limited);
  if (!limited)
    CHECK(first.capture.committed == VisualRegion{0, 0, 83, 71});
  auto healthy = live.BorrowDocument(first.frame);
  REQUIRE(healthy.valid());
  REQUIRE(live.BeginCropEdit().crop_pending);
  auto preview = wait_image(true);
  REQUIRE(live.ImageSnapshot(preview.frame)->capture.sampled == VisualRegion{0, 0, 83, 71});
  CHECK(healthy.valid());
  live.SetInputPeer(3);
  auto resumed = wait_image(false);
  CHECK(resumed.frame.revision > preview.frame.revision);
  CHECK(resumed.capture.committed == first.capture.committed);
  REQUIRE(live.BeginCropEdit().crop_pending);
  auto second = wait_image(true);
  const VisualRegion crop{23, 11, 28, 32};
  REQUIRE(live.ApplyCrop({second.capture.identity, {crop}}).crop_pending);
  auto applied = wait_image(false);
  CHECK(applied.frame.extent == VisualExtent{28, 32});
  CHECK(applied.frame.content == VisualRegion{0, 0, 28, 32});
  REQUIRE(live.ImageSnapshot(applied.frame)->capture.sampled == crop);
  CHECK(desktop.observations().monitor_selections == 1);
  CHECK(desktop.observations().published == 1);
  auto last = live.BorrowDocument(applied.frame);
  REQUIRE(last.valid());
  desktop.remove_source();
  await_capture_failure(live, events);
  CHECK(last.valid());
  CHECK(live.BorrowDocument(applied.frame).valid());
  {
    std::scoped_lock lock(failures);
    CHECK_FALSE(failure.empty());
  }
}

class FailingLiveAlgorithm final : public CameraTestAlgorithm {
public:
  void SetOutputAvailableSink(std::function<void()>) override {}

  bool EnqueueCapture(mmltk::frameworks::gpu::ImagePlaneView,
                      mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t,
                      mmltk::backend::media::live::LiveCompositeOutputLease&,
                      mmltk::backend::media::live::LiveAnalysisProduct&, std::stop_token,
                      bool) override {
    throw std::runtime_error("deterministic Live capture failure");
  }

  LiveStopResult CloseCapture() noexcept override { return {}; }
};

TEST_CASE("Live queued discrete cancellation settles without running obsolete work") {
  auto [backend, captures] = VisualRuntimeFixture{};
  std::promise<void> latest_entered;
  std::promise<void> release_latest;
  auto release = release_latest.get_future().share();
  std::promise<void> queued_cancelled;
  std::promise<void> active_cancelled;
  std::atomic_bool queued_ran = false;
  std::atomic_bool owner_failed = false;
  detail::VisualRuntimeOwner owner{
    test_live_runtime_factory(backend, captures),
    [&owner_failed](std::exception_ptr) { owner_failed.store(true, std::memory_order_release); }};
  auto settle_owner = settle_visual_on_exit(owner, release_latest);
  owner.SubmitLatest([&latest_entered, &active_cancelled, release](
                         mmltk::frameworks::gpu::SystemImageRuntime&,
                         std::stop_token stop) mutable {
    std::stop_callback observe_stop{stop, [&active_cancelled] { active_cancelled.set_value(); }};
    latest_entered.set_value();
    release.wait();
    return detail::VisualRuntimeOwner::Notification{};
  });
  mmltk::testsupport::await_test_promise(latest_entered, "latest_entered");
  REQUIRE(owner.SubmitDiscrete(
      [&queued_ran](mmltk::frameworks::gpu::SystemImageRuntime&, std::stop_token) {
        queued_ran.store(true, std::memory_order_release);
        return detail::VisualRuntimeOwner::Notification{};
      },
      [&queued_cancelled] { queued_cancelled.set_value(); }));
  owner.RequestActiveStop();
  REQUIRE_NOTHROW(mmltk::testsupport::await_test_promise(active_cancelled, "active_cancelled", 2s));
  REQUIRE_NOTHROW(mmltk::testsupport::await_test_promise(queued_cancelled, "queued_cancelled", 2s));
  CHECK_FALSE(queued_ran.load(std::memory_order_acquire));
  release_latest.set_value();
  owner.StopAndWait();
  CHECK_FALSE(owner_failed.load(std::memory_order_acquire));
}

TEST_CASE("Live partial camera startup reports its original failure before a failed retirement") {
  ControlledCamera controlled;
  auto& [backend, state] = controlled;
  state->on_start = [](auto, auto) {
    throw std::runtime_error("camera open failed");
  };
  state->stop_status = {backend::media::capture::StatusCode::kCudaError, "camera teardown failed"};
  std::promise<LiveFailed> failure;
  LiveSystem live{kDevice, controlled.Factory(), [&](LiveSystem::event_type event) {
                    if (auto* failed = std::get_if<LiveFailed>(&event))
                      failure.set_value(std::move(*failed));
                  }};
  REQUIRE(live.Start({.source = LiveSource::VideoDevice, .extent = {7, 3}}).running);
  const auto result =
      testsupport::await_test_promise(failure, "failed camera startup and retirement");
  const auto retirement = result.detail.find("camera teardown failed");
  REQUIRE(retirement != std::string::npos);
  CHECK(result.detail.find("camera open failed") < retirement);
  CHECK_FALSE(result.snapshot.running);
  CHECK_FALSE(result.snapshot.cancellation_requested);
  CHECK(state->stops == 1U);
  CHECK_FALSE(live.BorrowFrame().valid());
}

TEST_CASE("Live failure publishes its newer settled snapshot") {
  auto backend = std::make_shared<FakeImageBackend>();
  std::promise<LiveFailed> failure;
  LiveSystem live{
    kDevice, fixture_live_factory(backend, [] { return std::make_unique<FailingLiveAlgorithm>(); }),
    [&failure](LiveSystem::event_type event) {
      if (auto* failed = std::get_if<LiveFailed>(&event))
        failure.set_value(std::move(*failed));
    }};
  const auto admitted =
      live.Start({.source = LiveSource::VideoDevice, .extent = {80U, 45U}, .rate_cap = {120, 1}});
  const auto failed = failure.get_future().get();
  CHECK_FALSE(failed.snapshot.running);
  CHECK_FALSE(failed.snapshot.cancellation_requested);
  CHECK(failed.snapshot.revision > admitted.revision);
  CHECK(failed.snapshot.revision == live.snapshot().revision);
  CHECK(failed.snapshot.completed_frames == live.snapshot().completed_frames);
  CHECK_FALSE(live.snapshot().frame.valid());
  CHECK_FALSE(live.BorrowFrame().valid());
}
}  // namespace
}  // namespace mmltk::controller
