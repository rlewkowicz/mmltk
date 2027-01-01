#include "test_support/image_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "backend/imaging/upscale/upscale_execution.h"
#include "common/io/scoped_fd.h"
#include "common/types/generation.h"
#include "controller/browser/application_materializer.h"
#include "controller/browser/schema/schema_fingerprint.h"
#include "controller/browser/visual_control_delivery.h"
#include "controller/contracts/application_boundary.h"
#include "controller/presentation/abi/workspace_frame_signal.h"
#include "controller/presentation/detail/native_presentation_writer_test_access.h"
#include "controller/presentation/detail/workspace_surface_import_channel.h"
#include "controller/presentation/presentation_acceptance_gate.h"
#include "controller/presentation/presentation_system.h"
#include "support/visual_runtime_fixture.h"
#include "support/presentation_writer_fixture.h"
#include "support/visual_system_fixture.h"
#include "support/workspace_surface_socket_test_utils.hpp"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "controller/subsystems/live/tests/support/live_system_fixture.h"
#include "controller/subsystems/explore/tests/support/explore_system_fixture.h"
#include "controller/subsystems/upscale/upscale_system.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/tests/fake_image_backend.h"
#include "test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <cuda_runtime_api.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <source_location>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

// CLEANUP-IGNORE: Namespace and using declarations provide test-local names; the fixture algorithms already have shared owners.
namespace mmltk::controller {
namespace {
namespace support = mmltk::testsupport;
namespace gpu = mmltk::frameworks::gpu;
namespace gpu_test = mmltk::frameworks::gpu::test_support;
namespace abi = presentation::detail::workspace_surface_import;
using Access = test_support::NativePresentationWriterTestAccess;
using support::receive_workspace_record;
using support::send_workspace_record;
constexpr char tags[] = "[workspace][protocol]";
using namespace visual_test_support;
using mmltk::frameworks::gpu::test_support::FakeImageBackend;
using mmltk::frameworks::gpu::test_support::RuntimeFactory;
using mmltk::testsupport::TestNotification;
using namespace std::chrono_literals;

auto require_submitted_release(presentation::WorkspaceSurfaceImportChannel& channel) {
  auto release = channel.take_source_transition();
  REQUIRE(release.has_value());
  CHECK(release->opcode == abi::Opcode::ReleaseSubmitted);
  return release;
}

PresentationSnapshot await_completed_presentation(
    PresentationSystem& presentation, TestNotification& events, std::uint64_t revision,
    std::source_location caller = std::source_location::current()) {
  const auto selected = presentation.snapshot().selected;
  return await_visual_snapshot(
      presentation, events,
      [&](const auto& state) {
        return state.completed.source == selected && state.completed.revision == revision;
      },
      2s, {}, caller);
}

PresentationSnapshot select_completed_presentation(
    TestPresentation& test, PresentationSourceIdentity source, std::uint64_t revision,
    std::source_location caller = std::source_location::current()) {
  static_cast<void>(test.system.Select(source));
  return await_completed_presentation(test.system, test.events, revision, caller);
}

PresentationSnapshot await_preserved_product(
    PresentationSystem& presentation, TestNotification& events,
    const TestPresentationWriterState& writer, const PresentationSnapshot& prior,
    std::source_location caller = std::source_location::current()) {
  writer.SignalReadiness();
  auto current = await_visual_snapshot(
      presentation, events,
      [&](const auto& state) { return state.presentation_revision > prior.presentation_revision; },
      2s, {}, caller);
  CHECK(current.completed == prior.completed);
  return current;
}

bool presentation_admitted(const PresentationSnapshot& state) {
  return state.capability.condition == PresentationCapabilityCondition::Admitted;
}

void check_graphics_withdrawal(PresentationSystem& presentation, std::function_ref<void()> trigger,
                               PresentationSourceIdentity select = {}) {
  const auto prior = presentation.snapshot();
  REQUIRE(prior.graphics.valid());
  REQUIRE(prior.withdrawn.stop_possible());
  REQUIRE_FALSE(prior.withdrawn.stop_requested());
  std::promise<void> entered;
  auto reader = support::launch_async([&, started = entered.get_future()] {
    started.wait();
    const auto during = presentation.snapshot();
    bool signalled = false;
    {
      std::stop_callback registration(during.withdrawn, [&] { signalled = true; });
    }
    if (select.valid())
      static_cast<void>(presentation.Select(select));
    return std::pair{during, signalled};
  });
  const support::ScopedTestCleanup release{[&] { support::release_test_promise(entered); }};
  std::promise<bool> read_before_return;
  std::stop_callback withdrawal(prior.withdrawn, [&] {
    entered.set_value();
    // A callback under the presentation mutex would block the snapshot. Give
    // it a bounded wait so that such a failure releases the worker as well.
    read_before_return.set_value(reader.wait_for(2s) == std::future_status::ready);
  });
  trigger();
  CHECK(support::await_test_promise(read_before_return, "graphics withdrawal callback", 4s));
  const auto [during, signalled] =
      support::await_test_future(reader, "snapshot during graphics withdrawal");
  CHECK(prior.withdrawn.stop_requested());
  CHECK(during.graphics == prior.graphics);
  CHECK(during.withdrawn == prior.withdrawn);
  CHECK(signalled);
}

TEST_CASE("Graphics signal publishes exact bounded image metadata with its physical transfer",
          "[presentation][metadata]") {
  namespace graphics = presentation::detail;
  auto owned = presentation::WorkspaceSurfaceFrameSignal::create();
  auto* signal = owned.mapping();
  const int descriptor = owned.descriptor();
  struct stat metadata{};
  REQUIRE(::fstat(descriptor, &metadata) == 0);
  CHECK(metadata.st_size == static_cast<off_t>(graphics::kWorkspaceFrameMappingBytes));
  CHECK(::fcntl(descriptor, F_GETFD) == FD_CLOEXEC);
  CHECK(::fcntl(descriptor, F_GET_SEALS) == (F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
  auto replacement = presentation::WorkspaceSurfaceFrameSignal::create();
  const int previous = replacement.descriptor();
  {
    auto moved = std::move(owned);
    CHECK(owned.descriptor() == -1);
    CHECK(owned.mapping() == nullptr);
    REQUIRE(moved.mapping() == signal);
    replacement = std::move(moved);
    CHECK(moved.descriptor() == -1);
    CHECK(moved.mapping() == nullptr);
  }
  REQUIRE(replacement.mapping() == signal);
  CHECK(replacement.descriptor() == descriptor);
  CHECK(::fcntl(previous, F_GETFD) == -1);
  CHECK(errno == EBADF);
  const std::array first{std::byte{0x83}, std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
  graphics::publish_workspace_frame_signal(signal, 1U, 1U,
                                           presentation::WorkspacePresentationLayer::Primary,
                                           {1U, 7U}, 3U, 640U, 480U, 7U, first);
  CHECK(signal->metadata_bytes == first.size());
  CHECK(signal->transfer_sequence == 1U);
  CHECK(signal->physical_revision == 7U);
  CHECK((signal->sequence_lock & 1U) == 0U);
  const auto* payload = reinterpret_cast<const std::byte*>(signal) + sizeof(*signal);
  CHECK(std::equal(first.begin(), first.end(), payload));
  const auto sequence = signal->sequence_lock;
  const std::vector<std::byte> oversized(graphics::kWorkspaceMetadataByteCapacity + 1U);
  CHECK_THROWS_AS(graphics::publish_workspace_frame_signal(
                      signal, 3U, 2U, presentation::WorkspacePresentationLayer::Primary, {1U, 8U},
                      4U, 640U, 480U, 8U, oversized),
                  std::length_error);
  CHECK(signal->sequence_lock == sequence);
  CHECK(signal->transfer_sequence == 1U);
  CHECK(std::equal(first.begin(), first.end(), payload));
  const std::array second{std::byte{0x81}, std::byte{0x09}};
  graphics::publish_workspace_frame_signal(signal, 3U, 2U,
                                           presentation::WorkspacePresentationLayer::Primary,
                                           {1U, 8U}, 4U, 640U, 480U, 8U, second);
  CHECK(signal->metadata_bytes == second.size());
  CHECK(signal->transfer_sequence == 2U);
  CHECK(std::equal(second.begin(), second.end(), payload));
  const std::vector<std::byte> maximum(graphics::kWorkspaceMetadataByteCapacity, std::byte{0x37});
  graphics::publish_workspace_frame_signal(signal, 5U, 3U,
                                           presentation::WorkspacePresentationLayer::Primary,
                                           {1U, 9U}, 5U, 640U, 480U, 9U, maximum);
  CHECK(signal->metadata_bytes + graphics::kSamplingEnvelopeBytes ==
        graphics::kGraphicsMetadataByteCapacity);
  CHECK(std::equal(maximum.begin(), maximum.end(), payload));
}

TEST_CASE("Committed visual frames exactly authorize one- and two-plane products") {
  auto backend = std::make_shared<FakeImageBackend>();
  gpu::SystemImageRuntime clean{
    {.device = 0, .backend = backend, .output_layout = gpu::ImageProductLayout::Clean}};
  clean.Publish(8U, 6U, [](auto, auto, auto) {});
  auto clean_product = support::require_borrowed_image(clean);
  const auto clean_frame = visual_frame({PresentationSourceKind::Explore, 1U}, {8U, 6U},
                                        clean_product.plane(0U).revision());
  CHECK(visual_product_matches_frame(clean_frame, clean_product));
  CHECK_FALSE(visual_product_matches_frame({}, clean_product));
  CHECK_FALSE(visual_product_matches_frame(
      visual_frame(clean_frame.source, clean_frame.extent, clean_frame.revision + 1U),
      clean_product));
  CHECK_FALSE(visual_product_matches_frame(
      visual_frame(clean_frame.source, {clean_frame.extent.width + 1U, clean_frame.extent.height},
                   clean_frame.revision),
      clean_product));
  CHECK_FALSE(visual_product_matches_frame(clean_frame, {}));
  gpu::SystemImageRuntime layered{
    {.device = 0, .backend = backend, .output_layout = gpu::ImageProductLayout::CleanAndSemantic}};
  layered.Publish(9U, 7U, [](auto, auto, auto) {});
  auto layered_product = support::require_borrowed_image(layered);
  REQUIRE(layered_product.plane_count() == 2U);
  const auto layered_frame = visual_frame({PresentationSourceKind::Annotation, 1U}, {9U, 7U},
                                          layered_product.plane(0U).revision());
  CHECK(visual_product_matches_frame(layered_frame, layered_product));
}

TEST_CASE("Workspace layout rejects delayed undersized capacity") {
  abi::Record layout{.opcode = abi::Opcode::ArenaReady,
                     .id_high = 1U,
                     .width = 100U,
                     .height = 100U,
                     .stride = 400U,
                     .size = 40'000U,
                     .device_incarnation = 2U,
                     .alignment = 16U,
                     .device_uuid = {1U},
                     .memory_type_bits = 1U};
  CHECK(abi::valid(layout));
  layout.width = 200U;
  layout.height = 200U;
  CHECK_FALSE(abi::valid(layout));
  layout.stride = 1024U;
  layout.size = 204'800U;
  CHECK(abi::valid(layout));
  layout.stride = 799U;
  CHECK_FALSE(abi::valid(layout));
}

class PresentationSourceFixture final {
public:
  explicit PresentationSourceFixture(
      const std::size_t buffers = 1U, PresentationSourceKind kind = PresentationSourceKind::Explore,
      VisualFrame input = {},
      std::shared_ptr<FakeImageBackend> backend = std::make_shared<FakeImageBackend>())
      : backend_(std::move(backend)),
        revisions_(std::make_shared<gpu::ImageProductRevisionSequence>()),
        source_(std::make_unique<gpu::SystemImageRuntime>(
            gpu::SystemImageRuntimeConfig{.device = 0,
                                          .backend = backend_,
                                          .output_buffer_count = buffers,
                                          .product_revisions = revisions_})),
        identity_{kind, 1U},
        input_source_(input.source),
        input_revision_(input.revision),
        sources_{VisualSourceReader{
          .source = identity_,
          .observe =
              [this] {
                const auto cutoff = withdrawn_through_.load(std::memory_order_acquire);
                if (lifecycle_.load(std::memory_order_acquire) != Lifecycle::Ready)
                  return VisualSourceObservation{.withdrawn_through = cutoff};
                return VisualSourceObservation{
                  .frame = visual_frame(identity_, {16U, 16U},
                                        latest_revision_.load(std::memory_order_acquire)),
                  .snapshot_revision = snapshot_revision_.load(std::memory_order_acquire),
                  .withdrawn_through = cutoff,
                  .input = visual_frame(input_source_, {16U, 16U},
                                        input_revision_.load(std::memory_order_acquire)),
                };
              },
          .borrow = [this] { return source_->Borrow(); },
        }} {
    source_->Publish(16U, 16U, [](auto, auto, auto) {});
  }

  [[nodiscard]] std::shared_ptr<FakeImageBackend> backend() const noexcept { return backend_; }

  [[nodiscard]] std::span<const VisualSourceReader> sources() const noexcept { return sources_; }

  [[nodiscard]] PresentationSourceIdentity identity() const noexcept { return identity_; }

  void Close() {
    withdrawn_through_.store(latest_revision_.load(std::memory_order_acquire),
                             std::memory_order_release);
    lifecycle_.store(Lifecycle::Closed, std::memory_order_release);
  }

  void Reopen() { REQUIRE(lifecycle_.exchange(Lifecycle::Opening) == Lifecycle::Closed); }

  void CommitReopened() {
    REQUIRE(lifecycle_ == Lifecycle::Opening);
    Advance();
    lifecycle_.store(Lifecycle::Ready, std::memory_order_release);
  }

  void Derive(const VisualFrame& input) {
    REQUIRE(input.source == input_source_);
    input_revision_.store(input.revision, std::memory_order_release);
    Advance();
  }

  void AdvanceObservation() { snapshot_revision_.fetch_add(1U, std::memory_order_acq_rel); }

  void PublishUnobserved() {
    source_->Publish(16U, 16U, [](auto, auto, auto) {});
  }

  void Advance() {
    PublishUnobserved();
    UpdateObservation();
  }

  void Advance(PresentationSystem& presentation) {
    Advance();
    presentation.SourceChanged(identity_);
  }

  [[nodiscard]] auto Completed() const { return source_->Completed(); }

  void SelectCompleted(const gpu::SystemImageRuntime::CompletedOutput& product) {
    source_->SelectOutput(product);
    UpdateObservation();
  }

  void Reconstruct() {
    source_ = std::make_unique<gpu::SystemImageRuntime>(gpu::SystemImageRuntimeConfig{
      .device = 0, .backend = backend_, .product_revisions = revisions_});
    Advance();
  }

private:
  void UpdateObservation() {
    const auto borrowed = source_->Borrow();
    REQUIRE(borrowed.valid());
    latest_revision_.store(borrowed.plane(0U).revision(), std::memory_order_release);
    snapshot_revision_.fetch_add(1U, std::memory_order_acq_rel);
  }

  std::shared_ptr<FakeImageBackend> backend_;
  std::shared_ptr<gpu::ImageProductRevisionSequence> revisions_;
  std::unique_ptr<gpu::SystemImageRuntime> source_;
  enum class Lifecycle {
    Ready,
    Closed,
    Opening
  };
  std::atomic<Lifecycle> lifecycle_{Lifecycle::Ready};
  std::atomic<std::uint64_t> withdrawn_through_{};
  std::atomic<std::uint64_t> latest_revision_{1U};
  std::atomic<std::uint64_t> snapshot_revision_{1U};
  PresentationSourceIdentity identity_{PresentationSourceKind::Explore, 1U};
  PresentationSourceIdentity input_source_;
  std::atomic<std::uint64_t> input_revision_;
  std::array<VisualSourceReader, 1U> sources_;
};

struct DerivedPresentationFixture final {
  PresentationSourceFixture source;
  VisualFrame original = source.sources().front().observe().frame;
  PresentationSourceFixture derived{1U, PresentationSourceKind::Upscale, original,
                                    source.backend()};
};

struct NotifiedPresentation {
  PresentationSystem presentation;
  PresentationScenario scenario;

  NotifiedPresentation(const PresentationSourceFixture& source,
                       const std::shared_ptr<TestPresentationWriterState>& writer,
                       TestNotification& events, VisualDiagnosticSink diagnostics = {})
      : presentation{kDevice, test_presentation_writer_factory(source.backend(), writer),
                     source.sources(), events.sink(), diagnostics},
        scenario{presentation, writer} {}
};

class PresentationFailureProbe final {
public:
  void Observe(PresentationSystem::event_type event) {
    if (std::holds_alternative<PresentationFailed>(event))
      failures_.fetch_add(1U, std::memory_order_acq_rel);
    events_.notify();
  }

  [[nodiscard]] TestNotification& events() noexcept { return events_; }

  [[nodiscard]] std::size_t failures() const noexcept {
    return failures_.load(std::memory_order_acquire);
  }

private:
  TestNotification events_;
  std::atomic<std::size_t> failures_{0U};
};

[[nodiscard]] PresentationSystem make_failure_presentation(
    const PresentationSourceFixture& source,
    const std::shared_ptr<TestPresentationWriterState>& writer_state,
    PresentationFailureProbe& failures) {
  return PresentationSystem{
    kDevice, test_presentation_writer_factory(source.backend(), writer_state), source.sources(),
    [&failures](PresentationSystem::event_type event) { failures.Observe(std::move(event)); }};
}

TEST_CASE("Presentation monotonic identities fail before wrap") {
  namespace identity = mmltk::common::types;
  CHECK(identity::advance_monotonic_identity(0U) == 1U);
  CHECK(identity::advance_monotonic_identity(4U, 2U) == 6U);
  CHECK_THROWS_AS(identity::advance_monotonic_identity(4U, 0U), std::overflow_error);
  CHECK_THROWS_AS(identity::advance_monotonic_identity(std::numeric_limits<std::uint64_t>::max()),
                  std::overflow_error);
  std::uint64_t next = 0U;
  CHECK_THROWS_AS(identity::take_monotonic_identity(next), std::overflow_error);
  CHECK(next == 0U);
  next = 3U;
  CHECK(identity::take_monotonic_identity(next, 0U) == 3U);
  CHECK(next == 3U);
  CHECK(identity::take_monotonic_identity(next, 2U) == 3U);
  CHECK(next == 5U);
  std::uint64_t timeline = std::numeric_limits<std::uint64_t>::max() - 1U;
  CHECK_THROWS_AS(identity::take_monotonic_identity(timeline, 2U), std::overflow_error);
  CHECK(timeline == std::numeric_limits<std::uint64_t>::max() - 1U);
}

TEST_CASE("Atomic identities preserve their initial minimum and saturate without reuse") {
  using mmltk::common::types::try_increment_identity;
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  std::atomic<std::uint64_t> counter{0U};
  CHECK_FALSE(try_increment_identity(counter, 1U));
  CHECK(counter.load() == 0U);
  CHECK(try_increment_identity(counter, 0U) == 0U);
  CHECK(try_increment_identity(counter, 1U) == 1U);
  counter.store(maximum - 1U);
  CHECK(try_increment_identity(counter, 1U) == maximum - 1U);
  CHECK_FALSE(try_increment_identity(counter, 0U));
  CHECK(counter.load() == maximum);
  constexpr std::size_t count = 64U;
  counter.store(maximum - count);
  std::array<std::vector<std::uint64_t>, 4> issued;
  {
    std::array<std::jthread, issued.size()> workers;
    for (std::size_t index = 0; index < workers.size(); ++index)
      workers[index] = std::jthread([&, index] {
        while (const auto value = try_increment_identity(counter, 1U))
          issued[index].push_back(*value);
      });
  }
  std::vector<std::uint64_t> all;
  for (const auto& batch : issued)
    all.insert(all.end(), batch.begin(), batch.end());
  std::ranges::sort(all);
  REQUIRE(all.size() == count);
  for (std::size_t index = 0; index < count; ++index)
    CHECK(all[index] == maximum - count + index);
  CHECK_FALSE(try_increment_identity(counter, 1U));
  CHECK(counter.load() == maximum);
}

TEST_CASE("Workspace transfer sequences map to their odd timeline values") {
  namespace workspace = mmltk::controller::presentation::detail;
  CHECK(workspace::workspace_timeline_ready(1U) == 1U);
  CHECK(workspace::workspace_timeline_ready(2U) == 3U);
  CHECK(workspace::workspace_timeline_ready(3U) == 5U);
  CHECK_THROWS_AS(workspace::workspace_timeline_ready(0U), std::overflow_error);
  CHECK_THROWS_AS(workspace::workspace_timeline_ready(std::numeric_limits<std::uint64_t>::max()),
                  std::overflow_error);
}

TEST_CASE(
    "Native Basic settled allocation and launch failures permit neural work and lazy Basic retry",
    "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  const bool allocation_failure = GENERATE(false, true);
  using namespace mmltk::frameworks::gpu;
  using Stage = mmltk::backend::imaging::upscale::ImageUpscalerExecutionStage;
  const Stage failure_stage =
      allocation_failure ? Stage::BasicAllocationAdmitted : Stage::BasicLaunchAdmitted;
  std::atomic_uint32_t stage_occurrence = 0U;
  std::atomic_bool injected = false;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](const Stage stage) {
    if (stage == failure_stage && stage_occurrence.fetch_add(1U, std::memory_order_relaxed) == 1U) {
      injected.store(true, std::memory_order_relaxed);
      throw CudaError(allocation_failure ? cudaErrorMemoryAllocation : cudaErrorInvalidPitchValue,
                      "injected settled Basic operation failure");
    }
  })(std::make_shared<ImageProductRevisionSequence>());
  // CLEANUP-IGNORE: Each test starts work and inspects the model of its independently configured runtime before different input publications.
  runtime->BeginWork();
  auto* model = dynamic_cast<UpscaleAlgorithm*>(runtime->model());
  REQUIRE(model != nullptr);
  runtime->PublishInput(8U, 8U, [model](auto clean, auto semantic, auto stream) {
    model->Semantics({}, clean, stream);
    model->Semantics({}, semantic, stream);
  });
  {
    const auto input = runtime->BorrowInput();
    const auto publish = [&](const UpscaleKernel method) {
      runtime->Publish(32U, 32U, [&](auto output, auto semantic, auto stream) {
        auto source = input.plane(0U).plane();
        model->Run(method, source, output, stream);
        model->Semantics({}, semantic, stream);
      });
    };
    try {
      publish(UpscaleKernel::Default);
      FAIL("Basic accepted the failing allocation or launch");
    } catch (const CudaError& failure) {
      CHECK(failure.status() ==
            (allocation_failure ? cudaErrorMemoryAllocation : cudaErrorInvalidPitchValue));
      CHECK_FALSE(failure.shared_failure());
    }
    CHECK(injected.load(std::memory_order_relaxed));
    CHECK_NOTHROW(publish(UpscaleKernel::ShiftLut));
    CHECK_NOTHROW(publish(UpscaleKernel::Default));
  }
  // The local error must not poison the aggregate's checked release.
  CHECK(runtime->Retire().safe_to_destroy);
}

TEST_CASE("Presentation serializes consecutive growth through exact retirement acknowledgements") {
  ProductPresentationSources products;
  const auto sources = products.sources();
  REQUIRE(sources.size() >= 5U);
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  auto third_submission = writer_state->third_submission.get_future();
  TestNotification events;
  // CLEANUP-IGNORE: The shared writer factory and PresentationScenario already own setup and settlement; these tests retain different source and publication scenarios.
  PresentationSystem presentation{
    kDevice, test_presentation_writer_factory(products.backend(), writer_state), sources,
    events.sink()};
  PresentationScenario scenario{presentation, writer_state};
  const auto source_a = sources[0].source;
  const auto source_b = sources[2].source;
  const auto source_c = sources[4].source;
  const auto first = select_ready_source(presentation, *writer_state, events, source_a);
  const auto generation_a = first.capability.generation;
  REQUIRE(first.withdrawn.stop_possible());
  CHECK_FALSE(first.withdrawn.stop_requested());
  const auto second = select_ready_source(presentation, *writer_state, events, source_b);
  const auto generation_b = second.capability.generation;
  REQUIRE(generation_b > generation_a);
  CHECK_FALSE(first.withdrawn.stop_requested());
  CHECK(second.graphics == first.graphics);
  CHECK_FALSE(second.withdrawn.stop_requested());
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) ==
        generation_a);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 0U);
  static_cast<void>(presentation.Select(source_c));
  writer_state->SignalReadiness();
  support::await_test_future(third_submission, "third submission", 2s);
  CHECK(presentation.snapshot().completed.source == source_b);
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) ==
        generation_a);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 0U);
  auto pump_count = writer_state->PumpCount();
  writer_state->AwaitAllocationRetirement(generation_b, pump_count);
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) ==
        generation_a);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 0U);
  writer_state->AcknowledgeAllocationRetirement(generation_a);
  const auto third = await_visual_snapshot(presentation, events, completed_frame_source(source_c));
  CHECK(third.completed.revision == sources[4].observe().frame.revision);
  CHECK(third.capability.generation > generation_b);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 1U);
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) ==
        generation_b);
  pump_count = writer_state->PumpCount();
  writer_state->AwaitAllocationRetirement(generation_a, pump_count);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 1U);
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) ==
        generation_b);
  pump_count = writer_state->PumpCount();
  writer_state->AwaitAllocationRetirement(generation_b, pump_count);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 2U);
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) == 0U);
  check_graphics_withdrawal(
      presentation,
      [&] {
        writer_state->binding_generation = first.graphics.generation + 1U;
        writer_state->SignalReadiness();
      },
      source_a);
  const auto successor =
      await_visual_snapshot(presentation, events, completed_frame_source(source_a));
  CHECK(first.withdrawn.stop_requested());
  CHECK(successor.graphics.generation == first.graphics.generation + 1U);
  CHECK(successor.withdrawn != first.withdrawn);
  CHECK(successor.withdrawn.stop_possible());
  CHECK_FALSE(successor.withdrawn.stop_requested());
  CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
  CHECK(successor.withdrawn.stop_requested());
}

TEST_CASE("Source admission writes retain complete packet and frame provenance", tags) {
  const bool deferred = GENERATE(false, true);
  enum class Diagnostics {
    Absent,
    Disabled,
    Enabled
  };
  const auto diagnostics =
      GENERATE(Diagnostics::Absent, Diagnostics::Disabled, Diagnostics::Enabled);
  CAPTURE(deferred, static_cast<int>(diagnostics));
  support::ScopedTempDir root{"presentation-admission-diagnostics"};
  const auto path = root / "import.sock";

  struct Capture final {
    std::array<VisualDiagnosticFact, 2> facts{};
    std::size_t count = 0U;
    bool enabled = false;
  } capture;

  capture.enabled = diagnostics == Diagnostics::Enabled;
  const VisualDiagnosticSink sink{
    .context = &capture,
    .write =
        [](void* context, const VisualDiagnosticFact fact) noexcept {
          auto& value = *static_cast<Capture*>(context);
          if (value.count < value.facts.size())
            value.facts[value.count] = fact;
          ++value.count;
        },
    .enabled = [](void* context) noexcept { return static_cast<Capture*>(context)->enabled; }};
  presentation::WorkspaceSurfaceImportChannel channel{
    path, diagnostics == Diagnostics::Absent ? VisualDiagnosticSink{} : sink};
  auto peer = support::connect_workspace_surface_shell(path);
  channel.pump();
  REQUIRE(channel.connected());
  std::size_t queued_fillers = 0U;
  const abi::Record filler{.opcode = abi::Opcode::Drop, .id_high = 101U, .id_low = 102U};
  if (deferred) {
    const int send_bytes = 4096;
    REQUIRE(::setsockopt(channel.poll_fd(), SOL_SOCKET, SO_SNDBUF, &send_bytes,
                         sizeof(send_bytes)) == 0);
    // Fill the real outbound socket before admitting the source. The bounded
    // loop stops on EAGAIN; no sleeps or assumed kernel queue length.
    while (queued_fillers < 256U && send_workspace_record(channel.poll_fd(), filler))
      ++queued_fillers;
    REQUIRE(queued_fillers > 0U);
    REQUIRE(queued_fillers < 256U);
  }
  auto edge = support::workspace_surface_event_descriptor();
  auto signal = presentation::WorkspaceSurfaceFrameSignal::create();
  const presentation::WorkspaceSurfaceImportId id{11U, 12U};
  abi::Record record{.id_high = id.high,
                     .id_low = id.low,
                     .width = 64U,
                     .height = 32U,
                     .stride = 512U,
                     .size = 32768U,
                     .descriptors = abi::kAllocateDescriptorCount,
                     .arena_high = 1U,
                     .arena_low = 2U,
                     .allocation_identity = 3U,
                     .device_incarnation = 4U,
                     .offset = 256U,
                     .alignment = 256U,
                     .device_uuid = {1U},
                     .memory_type_bits = 1U};
  const bool typed = GENERATE(false, true);
  if (typed) {
    record.direct_sampling = 1;
    record.source_epoch = 62;
    record.source_inode = 83;
    record.source_buffer_bytes = record.source_bytes = gpu::kDmaSourceBytes;
    record.source_usage = 1;
    record.source_alignment = 256;
    record.source_version = gpu::DmaBacking{}.version;
    CHECK_FALSE(abi::valid(record));
    record.descriptors = abi::kMaximumDescriptorCount;
    REQUIRE(abi::valid(record));
    auto invalid = record;
    --invalid.source_buffer_bytes;
    CHECK_FALSE(abi::valid(invalid));
    invalid = record;
    invalid.opcode = abi::Opcode::Ready;
    CHECK_FALSE(abi::valid(invalid));
    invalid.descriptors = abi::kReadyDescriptorCount;
    CHECK(abi::valid(invalid));
  }
  const auto admitted = record;
  CHECK_FALSE(channel.admit_source(record, 7U, edge.get(), signal.descriptor(), edge.get(), 19U,
                                   23U, typed ? -1 : edge.get()));
  REQUIRE(channel.admit_source(record, 7U, edge.get(), signal.descriptor(), edge.get(), 19U, 23U,
                               typed ? edge.get() : -1));
  CHECK(channel.claimable(id) == !deferred);
  CHECK(channel.wants_write() == deferred);
  REQUIRE(capture.count == (capture.enabled ? (deferred ? 1U : 2U) : 0U));
  record = {};
  if (deferred) {
    for (std::size_t index = 0U; index < queued_fillers; ++index) {
      abi::Record received{};
      CHECK(receive_workspace_record(peer.get(), received).descriptor_count == 0U);
      CHECK(received.opcode == filler.opcode);
      CHECK(received.id_high == filler.id_high);
      CHECK(received.id_low == filler.id_low);
    }
    channel.pump();
  }
  REQUIRE(channel.claimable(id));
  CHECK_FALSE(channel.wants_write());
  CHECK_FALSE(channel.terminal_error());
  abi::Record sent{};
  const auto descriptors = receive_workspace_record(peer.get(), sent);
  REQUIRE(descriptors.descriptor_count == abi::descriptor_count(abi::Opcode::Allocate, typed));
  for (std::size_t index = 0U; index < descriptors.descriptor_count; ++index)
    CHECK(::fcntl(descriptors.descriptors[index].get(), F_GETFD) >= 0);
  CHECK(abi::valid(sent));
  // Record is the canonical allocation-request wire layout.
  CHECK(std::memcmp(&sent, &admitted, sizeof(sent)) == 0);
  REQUIRE(capture.count == (capture.enabled ? 2U : 0U));
  if (!capture.enabled)
    return;
  CHECK(capture.facts[0].operation ==
        VisualDiagnosticOperation::PresentationSourceAdmissionEnqueued);
  CHECK(capture.facts[1].operation ==
        VisualDiagnosticOperation::PresentationSourceAdmissionWritten);
  for (const auto& fact : capture.facts) {
    CHECK(fact.context.surface_high == id.high);
    CHECK(fact.context.surface_low == id.low);
    CHECK(fact.generation == 7U);
    CHECK(fact.context.selection_generation == 19U);
    CHECK(fact.context.frame_revision == 23U);
    CHECK(fact.context.condition ==
          static_cast<std::uint64_t>(PresentationCapabilityCondition::Admitted));
    CHECK(fact.context.outcome == 1U);
    CHECK(fact.context.allocation.allocation_generation == 7U);
    CHECK(fact.context.capacity_width == sent.width);
    CHECK(fact.context.capacity_height == sent.height);
    const auto& workspace = fact.context.workspace;
    CHECK(workspace.workspace_source_high == sent.id_high);
    CHECK(workspace.workspace_source_low == sent.id_low);
    CHECK(workspace.workspace_allocation == sent.allocation_identity);
    CHECK(workspace.workspace_arena_high == sent.arena_high);
    CHECK(workspace.workspace_arena_low == sent.arena_low);
    CHECK(workspace.workspace_bytes == sent.size);
    CHECK(workspace.workspace_pitch == sent.stride);
    CHECK(workspace.workspace_width == sent.width);
    CHECK(workspace.workspace_height == sent.height);
  }
}

class WorkspaceChannelFixture final {
  using Record = abi::Record;
  using Opcode = abi::Opcode;
  using Id = presentation::WorkspaceSurfaceImportId;
  support::ScopedTempDir root_{"workspace-channel"};

public:
  presentation::WorkspaceSurfaceImportChannel channel{root_ / "import.sock"};
  mmltk::common::io::ScopedFd peer =
      support::connect_workspace_surface_shell(root_ / "import.sock");

  WorkspaceChannelFixture() {
    channel.pump();
    REQUIRE(channel.connected());
  }

  [[nodiscard]] static Record Layout(const Id id) {
    auto layout = support::workspace_peer_layout(id.high, id.low, 5U);
    layout.opcode = Opcode::ArenaReady;
    return layout;
  }

  [[nodiscard]] static Record Sample(const Id arena) {
    return {.opcode = Opcode::Presented,
            .id_high = arena.high,
            .id_low = arena.low,
            .stride = 7U,
            .size = 8U,
            .code = 1U,
            .presentation_revision = 9U};
  }

  [[nodiscard]] static Record Acquisition(const Id source) {
    auto acquired = Sample(source);
    acquired.opcode = Opcode::Acquired;
    acquired.code = 0U;
    acquired.offset = 1U;
    return acquired;
  }

  void SubmitTransition(const Record& record) {
    REQUIRE(support::send_workspace_record(peer.get(), record));
    channel.pump();
    REQUIRE(channel.take_source_transition());
  }

  void ReleaseRead(Record acquired) {
    acquired.opcode = Opcode::ReleaseSubmitted;
    SubmitTransition(acquired);
    REQUIRE(channel.read_settled({{acquired.id_high, acquired.id_low}, {{7U, 8U}, 9U}, 1U}));
    Record settled{};
    static_cast<void>(support::receive_workspace_record(peer.get(), settled));
    CHECK(settled.opcode == Opcode::ReadSettled);
  }

  Record AdmitArena(const Id id, const std::uint64_t generation, const bool direct = false) {
    auto layout = Layout(id);
    layout.direct_sampling = direct ? 1U : 0U;
    REQUIRE(channel.admit_arena(id, generation, layout.width, layout.height));
    ExpectRecord(id, Opcode::Arena);
    REQUIRE(support::send_workspace_record(peer.get(), layout));
    channel.pump();
    const auto outcome = channel.take_outcome();
    REQUIRE(outcome.has_value());
    CHECK(outcome->id == id);
    REQUIRE(outcome->imported);
    return layout;
  }

  void AdmitSource(const Id id, const Id arena, const Record layout,
                   const std::uint64_t generation) {
    auto memory = support::workspace_surface_event_descriptor();
    auto edge = support::workspace_surface_event_descriptor();
    auto signal = presentation::WorkspaceSurfaceFrameSignal::create();
    auto imported = layout;
    imported.id_high = id.high;
    imported.id_low = id.low;
    imported.arena_high = arena.high;
    imported.arena_low = arena.low;
    imported.allocation_identity = 6U;
    REQUIRE(
        channel.admit_source(imported, generation, edge.get(), signal.descriptor(), edge.get()));
    Record received{};
    CHECK(support::receive_workspace_record(peer.get(), received).descriptor_count ==
          abi::kAllocateDescriptorCount);
    auto timeline = support::workspace_surface_event_descriptor();
    const std::array descriptors{memory.get(), timeline.get()};
    received.opcode = Opcode::Ready;
    received.descriptors = abi::kReadyDescriptorCount;
    REQUIRE(support::send_workspace_record(peer.get(), received, descriptors));
    channel.pump();
    const auto outcome = channel.take_outcome();
    REQUIRE(outcome.has_value());
    REQUIRE(outcome->imported);
  }

  [[nodiscard]] Record AdmitSourceForAcquisition(const Id source) {
    const Id arena{1U, 2U};
    AdmitSource(source, arena, AdmitArena(arena, 1U), 2U);
    return Acquisition(source);
  }

  void Withdraw(const Id id) {
    const auto withdrawal = channel.withdraw(id);
    REQUIRE(withdrawal.progress == presentation::WorkspaceSurfaceWithdrawalProgress::Submitted);
    const auto duplicate = channel.withdraw(id);
    CHECK(duplicate.progress == presentation::WorkspaceSurfaceWithdrawalProgress::Pending);
    CHECK(duplicate.generation == withdrawal.generation);
    ExpectRecord(id, Opcode::Drop);
  }

  void Retire(const Id id, const std::uint64_t generation) {
    REQUIRE(support::send_workspace_record(
        peer.get(), {.opcode = Opcode::Retired, .id_high = id.high, .id_low = id.low}));
    channel.pump();
    CHECK_FALSE(channel.claimable(id));
    const auto pending = channel.withdraw(id);
    CHECK(pending.progress == presentation::WorkspaceSurfaceWithdrawalProgress::Retired);
    CHECK(pending.generation == 0U);
    const auto retired = channel.take_retirement();
    REQUIRE(retired.has_value());
    CHECK(retired->id == id);
    CHECK(retired->generation == generation);
    CHECK(channel.withdraw(id).progress ==
          presentation::WorkspaceSurfaceWithdrawalProgress::Invalid);
  }

private:
  void ExpectRecord(const Id id, const Opcode opcode) {
    Record received{};
    CHECK(support::receive_workspace_record(peer.get(), received).descriptor_count == 0U);
    CHECK(received.opcode == opcode);
    CHECK(received.id_high == id.high);
    CHECK(received.id_low == id.low);
  }
};

TEST_CASE(
    "Explicit visible withdrawal crosses the FD channel with its registered source and exact "
    "product cutoff",
    tags) {
  WorkspaceChannelFixture fixture;
  const presentation::WorkspaceSurfaceImportId arena{12U, 13U};
  const auto layout = fixture.AdmitArena(arena, 2U, false);
  const PresentationSourceIdentity producer{PresentationSourceKind::Explore, 1U};
  REQUIRE(fixture.channel.withdraw_visible(producer, 19U));
  abi::Record received{};
  REQUIRE(support::receive_workspace_record(fixture.peer.get(), received).descriptor_count == 0U);
  CHECK(received.opcode == abi::Opcode::WithdrawVisible);
  CHECK(received.id_high == arena.high);
  CHECK(received.id_low == arena.low);
  CHECK(received.stride == presentation_source_session(producer.kind));
  CHECK(received.code == producer.instance);
  CHECK(received.withdrawn_product_revision == 19U);
  CHECK(received.presentation_revision == 0U);
  CHECK(fixture.channel.claimable(arena));
  CHECK_FALSE(fixture.channel.take_retirement());
  const presentation::WorkspaceSurfaceImportId successor{14U, 15U};
  fixture.AdmitSource(successor, arena, layout, 3U);
  const auto acquired = WorkspaceChannelFixture::Acquisition(successor);
  fixture.SubmitTransition(acquired);
  fixture.Withdraw(arena);
  CHECK_FALSE(fixture.channel.claimable(arena));
  CHECK(fixture.channel.claimable(successor));
  fixture.Withdraw(successor);
  CHECK_FALSE(fixture.channel.read_settled({successor, {{7U, 8U}, 9U}, 1U}));
  fixture.ReleaseRead(acquired);
  fixture.Retire(successor, 3U);
  fixture.Retire(arena, 2U);
  // The bound page may still own an action when the last arena is fully retired.
  REQUIRE(fixture.channel.withdraw_visible(producer, 21U));
  REQUIRE(support::receive_workspace_record(fixture.peer.get(), received).descriptor_count == 0U);
  CHECK(received.id_low == arena.low);
  CHECK(received.withdrawn_product_revision == 21U);
  CHECK_FALSE(fixture.channel.take_retirement());
}

TEST_CASE("Retired source admission does not retire its occupied sample arena", tags) {
  // CLEANUP-IGNORE: This case aliases an existing shared workspace fixture; the following retirement scenario is independent.
  WorkspaceChannelFixture fixture;
  auto& channel = fixture.channel;
  auto& peer = fixture.peer;
  const presentation::WorkspaceSurfaceImportId arena{1U, 2U};
  const presentation::WorkspaceSurfaceImportId source{3U, 4U};
  abi::Record received{};
  const auto layout = fixture.AdmitArena(arena, 1U, GENERATE(false, true));
  fixture.AdmitSource(source, arena, layout, 2U);
  // A capacity retry may repeat content and presentation while representing
  // a new physical source transfer. The wire must preserve that distinction.
  for (const auto transfer : {1U, 2U}) {
    REQUIRE(send_workspace_record(peer.get(), {.opcode = abi::Opcode::Acquired,
                                               .id_high = source.high,
                                               .id_low = source.low,
                                               .stride = 7U,
                                               .size = 8U,
                                               .presentation_revision = 9U,
                                               .offset = transfer}));
    channel.pump();
    const auto acquisition = channel.take_source_transition();
    REQUIRE(acquisition.has_value());
    CHECK(acquisition->offset == transfer);
    CHECK(acquisition->opcode == abi::Opcode::Acquired);
    CHECK_FALSE(channel.take_source_transition().has_value());
    CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, transfer}));
    auto release = *acquisition;
    release.opcode = abi::Opcode::ReleaseSubmitted;
    REQUIRE(send_workspace_record(peer.get(), release));
    channel.pump();
    CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, transfer}));
    const auto submitted = require_submitted_release(channel);
    CHECK(submitted->offset == transfer);
    REQUIRE(channel.read_settled({source, {{7U, 8U}, 9U}, transfer}));
    static_cast<void>(receive_workspace_record(peer.get(), received));
    CHECK(received.opcode == abi::Opcode::ReadSettled);
    CHECK(received.offset == transfer);
    CHECK(received.stride == 7U);
    CHECK(received.size == 8U);
    CHECK(received.presentation_revision == 9U);
    CHECK(abi::valid(received));
    auto malformed = received;
    malformed.offset = 0U;
    CHECK_FALSE(abi::valid(malformed));
    malformed = received;
    malformed.opcode = abi::Opcode::Presented;
    malformed.code = 1U;
    CHECK_FALSE(abi::valid(malformed));
  }
  CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, 0U}));
  auto sample = WorkspaceChannelFixture::Sample(arena);
  REQUIRE(send_workspace_record(peer.get(), sample));
  channel.pump();
  fixture.Withdraw(source);
  fixture.Retire(source, 2U);
  CHECK(channel.claimable(arena));
  CHECK_FALSE(channel.terminal_error());
  fixture.Withdraw(arena);
  sample.opcode = abi::Opcode::Completed;
  REQUIRE(send_workspace_record(peer.get(), sample));
  fixture.Retire(arena, 1U);
  CHECK_FALSE(channel.terminal_error());
}

// CLEANUP-IGNORE: Binding replacement and mailbox-independent completion use the same fixture for different channel identities and
// transition sequences.
TEST_CASE("Scoped binding retirement preserves a replacement while an old physical read settles",
          tags) {
  WorkspaceChannelFixture fixture;
  CHECK(fixture.channel.binding_generation() == 0U);
  abi::Record graphics{.opcode = abi::Opcode::BindingChanged, .id_low = 1U, .code = 1U};
  REQUIRE(abi::valid(graphics));
  REQUIRE(send_workspace_record(fixture.peer.get(), graphics));
  fixture.channel.pump();
  CHECK(fixture.channel.binding_generation() == 1U);
  CHECK_FALSE(fixture.channel.take_outcome());
  const presentation::WorkspaceSurfaceImportId old_arena{11U, 12U}, new_arena{21U, 22U},
      source{31U, 32U};
  const auto layout = fixture.AdmitArena(old_arena, 1U, GENERATE(false, true));
  fixture.AdmitSource(source, old_arena, layout, 2U);
  auto acquired = WorkspaceChannelFixture::Acquisition(source);
  fixture.SubmitTransition(acquired);
  REQUIRE(send_workspace_record(
      fixture.peer.get(),
      {.opcode = abi::Opcode::BindingRetired, .id_high = old_arena.high, .id_low = old_arena.low}));
  fixture.channel.pump();
  const auto binding = fixture.channel.take_source_transition();
  REQUIRE(binding);
  CHECK(binding->opcode == abi::Opcode::BindingRetired);
  graphics.code = 0U;
  REQUIRE(send_workspace_record(fixture.peer.get(), graphics));
  fixture.channel.pump();
  CHECK(fixture.channel.binding_generation() == 0U);
  graphics.id_low = 2U;
  graphics.code = 1U;
  REQUIRE(send_workspace_record(fixture.peer.get(), graphics));
  fixture.channel.pump();
  CHECK(fixture.channel.binding_generation() == 2U);
  fixture.AdmitArena(new_arena, 3U);
  CHECK(fixture.channel.claimable(new_arena));
  fixture.Withdraw(old_arena);
  CHECK_FALSE(fixture.channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
  fixture.ReleaseRead(acquired);
  fixture.Withdraw(source);
  fixture.Retire(source, 2U);
  fixture.Retire(old_arena, 1U);
  CHECK(fixture.channel.claimable(new_arena));
  CHECK_FALSE(fixture.channel.terminal_error());
  const auto reject_binding = [&] {
    REQUIRE(send_workspace_record(fixture.peer.get(), graphics));
    fixture.channel.pump();
    CHECK(fixture.channel.terminal_error());
    CHECK(fixture.channel.binding_generation() == 0U);
  };
  SECTION("connection loss withdraws the binding without a source publication") {
    fixture.peer.reset();
    fixture.channel.pump();
    CHECK(fixture.channel.binding_generation() == 0U);
  }
  SECTION("a stale binding cannot replace the current generation") {
    graphics.id_low = 1U;
    reject_binding();
  }
  SECTION("a duplicate binding is a terminal protocol error") {
    reject_binding();
  }
  SECTION("withdrawal must name the bound generation") {
    graphics.id_low = 1U;
    graphics.code = 0U;
    reject_binding();
  }
  SECTION("binding records cannot carry an allocation or invalid state") {
    for (const unsigned code : {2U, UINT32_MAX}) {
      graphics.code = code;
      CHECK_FALSE(abi::valid(graphics));
    }
    graphics.code = 1U;
    graphics.width = 1U;
    CHECK_FALSE(abi::valid(graphics));
    graphics.width = 0U;
    graphics.id_high = 1U;
    CHECK_FALSE(abi::valid(graphics));
  }
}

TEST_CASE("A completed source can acquire and settle without any presented mailbox", tags) {
  WorkspaceChannelFixture fixture;
  const bool blocked = GENERATE(false, true);
  support::TestGate consumer{"graphics peer stays connected during delayed logical encoding"};
  std::atomic_uint64_t lost{};
  browser::VisualControlDelivery control([](auto, auto) {}, [&](auto peer) { lost.store(peer); });
  control.BeginPeer(1);
  const auto release = release_on_exit(consumer);
  if (blocked) {
    control.Submit(1, contracts::reflection::EventDelivery::Critical,
                   [gate = consumer.receipt()] { gate.ArriveAndWait(); });
    REQUIRE(consumer.WaitEntered(2s));
  }
  const presentation::WorkspaceSurfaceImportId arena{41U, 42U}, older{51U, 52U}, newer{61U, 62U};
  const auto layout = fixture.AdmitArena(arena, 1U, GENERATE(false, true));
  fixture.AdmitSource(older, arena, layout, 2U);
  fixture.AdmitSource(newer, arena, layout, 3U);
  for (const auto id : {newer, older}) {
    if (id == older) {
      control.EndPeer();
      control.BeginPeer(2);
      CHECK(control.peer() == 2);
    }
    REQUIRE(fixture.channel.connected());
    auto acquired = WorkspaceChannelFixture::Acquisition(id);
    fixture.SubmitTransition(acquired);
    CHECK_FALSE(fixture.channel.read_settled({id, {{7U, 8U}, 9U}, 1U}));
    fixture.ReleaseRead(acquired);
  }
  REQUIRE(send_workspace_record(fixture.peer.get(), WorkspaceChannelFixture::Sample(arena)));
  fixture.channel.pump();
  fixture.Withdraw(older);
  fixture.Retire(older, 2U);
  fixture.Withdraw(newer);
  fixture.Retire(newer, 3U);
  CHECK(lost.load() == 0);
  control.EndPeer();
  CHECK(fixture.channel.claimable(arena));
  CHECK_FALSE(fixture.channel.terminal_error());
}

TEST_CASE("A blocked acquisition notification retains exact settlement after a racing Drop", tags) {
  const bool direct = GENERATE(false, true);
  const unsigned terminal = GENERATE(0U, 1U, 2U);
  CAPTURE(direct, terminal);
  WorkspaceChannelFixture fixture;
  auto& channel = fixture.channel;
  auto& peer = fixture.peer;
  const presentation::WorkspaceSurfaceImportId arena{1U, 2U};
  const presentation::WorkspaceSurfaceImportId source{3U, 4U};
  const auto layout = fixture.AdmitArena(arena, 1U, direct);
  fixture.AdmitSource(source, arena, layout, 2U);
  const int send_bytes = 4096;
  REQUIRE(::setsockopt(peer.get(), SOL_SOCKET, SO_SNDBUF, &send_bytes, sizeof(send_bytes)) == 0);
  const abi::Record filler{.opcode = abi::Opcode::Drop, .id_high = 101U, .id_low = 102U};
  std::size_t fillers = 0U;
  while (fillers < 256U && send_workspace_record(peer.get(), filler))
    ++fillers;
  REQUIRE(fillers > 0U);
  REQUIRE(fillers < 256U);
  const auto acquired = WorkspaceChannelFixture::Acquisition(source);
  auto submitted_release = acquired;
  submitted_release.opcode = abi::Opcode::ReleaseSubmitted;
  std::barrier blocked{2};
  std::barrier drop_seen{2};
  std::barrier writable{2};
  bool backpressured = false;
  bool release_backpressured = false;
  bool dropped = false;
  bool notified = false;
  std::exception_ptr failure;
  std::jthread browser([&] {
    try {
      backpressured = !send_workspace_record(peer.get(), acquired);
      release_backpressured = !send_workspace_record(peer.get(), submitted_release);
    } catch (...) {
      failure = std::current_exception();
    }
    blocked.arrive_and_wait();
    try {
      abi::Record received{};
      static_cast<void>(receive_workspace_record(peer.get(), received));
      dropped = received.opcode == abi::Opcode::Drop && received.id_high == source.high &&
                received.id_low == source.low;
    } catch (...) {
      failure = std::current_exception();
    }
    drop_seen.arrive_and_wait();
    writable.arrive_and_wait();
    try {
      if (terminal == 1U)
        peer.reset();
      else {
        notified = send_workspace_record(peer.get(), acquired);
        if (terminal == 2U) {
          peer.reset();
        } else {
          notified = notified && send_workspace_record(peer.get(), submitted_release);
        }
      }
    } catch (...) {
      failure = std::current_exception();
    }
  });
  blocked.arrive_and_wait();
  const auto withdrawal = channel.withdraw(source);
  CHECK(withdrawal.progress == presentation::WorkspaceSurfaceWithdrawalProgress::Submitted);
  CHECK_FALSE(channel.claimable(source));
  drop_seen.arrive_and_wait();
  CHECK(backpressured);
  CHECK(release_backpressured);
  CHECK(dropped);
  // Remove transport fillers directly; they are deliberately not protocol
  // messages delivered to the native channel. Drop already crossed in the
  // opposite direction while the real Acquired datagram could not be sent.
  for (std::size_t index = 0U; index < fillers; ++index) {
    abi::Record received{};
    static_cast<void>(receive_workspace_record(channel.poll_fd(), received));
    CHECK(received.opcode == filler.opcode);
  }
  writable.arrive_and_wait();
  browser.join();
  if (failure)
    std::rethrow_exception(failure);
  channel.pump();
  if (terminal) {
    CHECK_FALSE(channel.connected());
    if (const auto observed = channel.take_source_transition()) {
      CHECK(terminal == 2U);
      CHECK(observed->opcode == abi::Opcode::Acquired);
    }
    CHECK_FALSE(channel.take_source_transition());
    CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
    CHECK_FALSE(channel.take_retirement());
    return;
  }
  REQUIRE(notified);
  const auto acquisition = channel.take_source_transition();
  REQUIRE(acquisition.has_value());
  CHECK(acquisition->opcode == abi::Opcode::Acquired);
  CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
  const auto release = require_submitted_release(channel);
  CHECK(release->offset == acquired.offset);
  CHECK_FALSE(channel.take_source_transition());
  CHECK_FALSE(channel.claimable(source));
  CHECK_FALSE(channel.take_retirement());
  CHECK_FALSE(channel.read_settled({source, {{7U, 99U}, 9U}, 1U}));
  CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 10U}, 1U}));
  CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, 2U}));
  REQUIRE(channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
  CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
  abi::Record settled{};
  static_cast<void>(receive_workspace_record(peer.get(), settled));
  CHECK(settled.opcode == abi::Opcode::ReadSettled);
  CHECK(settled.stride == acquired.stride);
  CHECK(settled.size == acquired.size);
  CHECK(settled.presentation_revision == acquired.presentation_revision);
  CHECK(settled.offset == acquired.offset);
  fixture.Retire(source, 2U);
  CHECK_FALSE(channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
  CHECK_FALSE(channel.take_retirement());
  CHECK_FALSE(channel.terminal_error());
}

TEST_CASE("Source admission rejects duplicate acquisition and retirement before exact settlement",
          tags) {
  const bool premature_retirement = GENERATE(false, true);
  WorkspaceChannelFixture fixture;
  const presentation::WorkspaceSurfaceImportId source{3U, 4U};
  const auto acquired = fixture.AdmitSourceForAcquisition(source);
  fixture.SubmitTransition(acquired);
  if (premature_retirement) {
    fixture.Withdraw(source);
    REQUIRE(send_workspace_record(
        fixture.peer.get(),
        {.opcode = abi::Opcode::Retired, .id_high = source.high, .id_low = source.low}));
  } else {
    REQUIRE(send_workspace_record(fixture.peer.get(), acquired));
  }
  fixture.channel.pump();
  CHECK(fixture.channel.terminal_error().has_value());
  CHECK_FALSE(fixture.channel.take_retirement());
}

TEST_CASE("Source release submission requires one exact acquired transfer", tags) {
  const unsigned invalid = GENERATE(0U, 1U, 2U, 3U, 4U, 5U, 6U);
  CAPTURE(invalid);
  WorkspaceChannelFixture fixture;
  const presentation::WorkspaceSurfaceImportId source{3U, 4U};
  const auto acquired = fixture.AdmitSourceForAcquisition(source);
  auto release = acquired;
  release.opcode = abi::Opcode::ReleaseSubmitted;
  if (invalid != 0U) {
    // CLEANUP-IGNORE: This acquisition receipt is an independent protocol precondition for the following malformed or stale release.
    fixture.SubmitTransition(acquired);
  }
  switch (invalid) {
    case 0U:
      break;  // Release before any acquisition.
    case 1U:
      REQUIRE(send_workspace_record(fixture.peer.get(), release));
      fixture.channel.pump();
      REQUIRE(fixture.channel.take_source_transition().has_value());
      break;  // Duplicate release.
    case 2U:
      ++release.offset;
      break;
    case 3U:
      ++release.presentation_revision;
      break;
    case 4U:
      ++release.stride;
      break;
    case 5U:
      ++release.size;
      break;
    case 6U:
      ++release.id_low;
      break;
    default:
      FAIL("unknown invalid source release case");
  }
  REQUIRE(send_workspace_record(fixture.peer.get(), release));
  fixture.channel.pump();
  CHECK(fixture.channel.terminal_error().has_value());
  CHECK_FALSE(fixture.channel.take_source_transition());
  CHECK_FALSE(fixture.channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
  CHECK_FALSE(fixture.channel.take_retirement());
}

TEST_CASE("A release receipt from an earlier transfer cannot settle the next acquisition", tags) {
  WorkspaceChannelFixture fixture;
  const presentation::WorkspaceSurfaceImportId source{3U, 4U};
  auto acquired = fixture.AdmitSourceForAcquisition(source);
  auto release = acquired;
  release.opcode = abi::Opcode::ReleaseSubmitted;
  REQUIRE(send_workspace_record(fixture.peer.get(), acquired));
  REQUIRE(send_workspace_record(fixture.peer.get(), release));
  fixture.channel.pump();
  const auto first = fixture.channel.take_source_transition();
  const auto second = fixture.channel.take_source_transition();
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->opcode == abi::Opcode::Acquired);
  CHECK(second->opcode == abi::Opcode::ReleaseSubmitted);
  REQUIRE(fixture.channel.read_settled({source, {{7U, 8U}, 9U}, 1U}));
  abi::Record settled{};
  static_cast<void>(support::receive_workspace_record(fixture.peer.get(), settled));
  ++acquired.offset;
  // CLEANUP-IGNORE: This acquisition receipt is an independent protocol precondition for the following malformed or stale release.
  fixture.SubmitTransition(acquired);
  // CLEANUP-IGNORE: This error is for a previous-transfer receipt; malformed current releases have separate input assertions.
  REQUIRE(send_workspace_record(fixture.peer.get(), release));
  fixture.channel.pump();
  CHECK(fixture.channel.terminal_error().has_value());
  CHECK_FALSE(fixture.channel.read_settled({source, {{7U, 8U}, 9U}, 2U}));
}

TEST_CASE("Arena capacity tickets remain exact until consumed or withdrawn", tags) {
  WorkspaceChannelFixture fixture;
  auto& channel = fixture.channel;
  auto& peer = fixture.peer;
  const presentation::WorkspaceSurfaceImportId arena{1U, 2U};
  fixture.AdmitArena(arena, arena.high);
  auto sample = WorkspaceChannelFixture::Sample(arena);
  REQUIRE(send_workspace_record(peer.get(), sample));
  sample.opcode = abi::Opcode::Completed;
  REQUIRE(send_workspace_record(peer.get(), sample));
  auto available = sample;
  available.opcode = abi::Opcode::Available;
  REQUIRE(send_workspace_record(peer.get(), available));
  channel.pump();
  SECTION("one original availability survives unrelated outcomes and retirement") {
    // Model an ineligible consumer by leaving the ticket untouched. This
    // proves channel retention, not the native writer's GPU interleaving.
    for (std::uint64_t iteration = 2U; iteration <= 301U; ++iteration) {
      const presentation::WorkspaceSurfaceImportId unrelated{iteration, 3U};
      fixture.AdmitArena(unrelated, unrelated.high);
      fixture.Withdraw(unrelated);
      fixture.Retire(unrelated, unrelated.high);
      channel.pump();
      REQUIRE_FALSE(channel.terminal_error());
    }
    const auto ticket = channel.take_capacity_wake();
    REQUIRE(ticket.has_value());
    CHECK(*ticket == arena);
  }
  SECTION("repeated availability coalesces into one exact ticket") {
    for (std::uint64_t iteration = 0U; iteration < 300U; ++iteration) {
      REQUIRE(send_workspace_record(peer.get(), available));
      channel.pump();
      REQUIRE_FALSE(channel.terminal_error());
    }
    const auto ticket = channel.take_capacity_wake();
    REQUIRE(ticket.has_value());
    CHECK(*ticket == arena);
  }
  SECTION("withdrawal clears its own ticket and ignores queued stale availability") {
    fixture.Withdraw(arena);
    REQUIRE(send_workspace_record(peer.get(), available));
    fixture.Retire(arena, arena.high);
  }
  SECTION("a replacement outcome cannot relabel a stale arena ticket") {
    const presentation::WorkspaceSurfaceImportId replacement{2U, 3U};
    fixture.AdmitArena(replacement, replacement.high);
    const auto ticket = channel.take_capacity_wake();
    REQUIRE(ticket.has_value());
    CHECK(*ticket == arena);
    CHECK(*ticket != replacement);
  }
  SECTION("old arena withdrawal cannot erase the replacement ticket") {
    const presentation::WorkspaceSurfaceImportId replacement{2U, 3U};
    fixture.AdmitArena(replacement, replacement.high);
    auto replacement_available = available;
    replacement_available.id_high = replacement.high;
    replacement_available.id_low = replacement.low;
    REQUIRE(send_workspace_record(peer.get(), replacement_available));
    channel.pump();
    fixture.Withdraw(arena);
    REQUIRE(send_workspace_record(peer.get(), available));
    fixture.Retire(arena, arena.high);
    const auto ticket = channel.take_capacity_wake();
    REQUIRE(ticket.has_value());
    CHECK(*ticket == replacement);
  }
  CHECK_FALSE(channel.take_capacity_wake().has_value());
  CHECK_FALSE(channel.take_outcome().has_value());
  CHECK_FALSE(channel.take_retirement().has_value());
  CHECK_FALSE(channel.terminal_error());
  CHECK(channel.connected());
}

TEST_CASE("Held acquired-read completion retains page capacity in either arrival order", tags) {
  for (const bool capacity_first : {false, true}) {
    PresentationAcceptanceGate gate;
    std::vector<PresentationAcceptanceGate::Receipt> observed;
    unsigned wakes = 0U;
    gate.SetObserver([&](auto receipt) { observed.push_back(receipt); });
    gate.SetWake([&] { ++wakes; });
    REQUIRE(gate.Arm());
    if (capacity_first)
      gate.ObserveCapacity();
    REQUIRE(gate.Hold({.source_high = 1U, .source_low = 2U, .transfer = 3U, .publication = 4U}));
    if (!capacity_first)
      gate.ObserveCapacity();
    gate.ObserveCapacity();
    REQUIRE(observed.size() == 2U);
    CHECK(observed[0].boundary == PresentationAcceptanceGate::Boundary::Completion);
    CHECK(observed[1].boundary == PresentationAcceptanceGate::Boundary::Capacity);
    CHECK(observed[0].source_high == observed[1].source_high);
    CHECK(observed[0].source_low == observed[1].source_low);
    CHECK(observed[0].transfer == observed[1].transfer);
    CHECK(observed[0].publication == observed[1].publication);
    REQUIRE(gate.Release());
    CHECK(wakes == 1U);
    CHECK_FALSE(gate.Hold({.source_high = 8U}));
    CHECK_FALSE(gate.Release());
  }
}

TEST_CASE("Graphics retirement keeps an identity occupied until its outcome is consumed", tags) {
  WorkspaceChannelFixture fixture;
  const presentation::WorkspaceSurfaceImportId id{7U, 19U};
  fixture.AdmitArena(id, 3U);
  fixture.Withdraw(id);
  REQUIRE(support::send_workspace_record(
      fixture.peer.get(), {.opcode = abi::Opcode::Retired, .id_high = id.high, .id_low = id.low}));
  fixture.channel.pump();
  REQUIRE_FALSE(fixture.channel.terminal_error());
  SECTION("a duplicate remains terminal before consumption") {
    CHECK_FALSE(fixture.channel.admit_arena(id, 4U, 8U, 6U));
    CHECK(fixture.channel.terminal_error());
  }
  SECTION("the next generation can reuse a consumed capability") {
    const auto retired = fixture.channel.take_retirement();
    REQUIRE(retired);
    CHECK(retired->generation == 3U);
    fixture.AdmitArena(id, 4U);
    CHECK(fixture.channel.claimable(id));
  }
}

TEST_CASE("Backlogged Drop blocks claims and clears availability only on submission", tags) {
  using Progress = presentation::WorkspaceSurfaceWithdrawalProgress;
  WorkspaceChannelFixture fixture;
  auto& channel = fixture.channel;
  const presentation::WorkspaceSurfaceImportId id{81U, 17U};
  fixture.AdmitArena(id, 3U);
  auto available = WorkspaceChannelFixture::Sample(id);
  available.opcode = abi::Opcode::Available;
  REQUIRE(support::send_workspace_record(fixture.peer.get(), available));
  channel.pump();
  const int send_bytes = 4096;
  REQUIRE(::setsockopt(channel.poll_fd(), SOL_SOCKET, SO_SNDBUF, &send_bytes, sizeof(send_bytes)) ==
          0);
  std::uint64_t accepted = 0U;
  while (accepted < 200U && channel.admit_arena({99U, accepted + 1U}, 1U, 4U, 3U))
    ++accepted;
  REQUIRE(accepted >= 32U);
  REQUIRE(accepted < 200U);
  REQUIRE(channel.claimable(id));
  const auto retained = channel.withdraw(id);
  CHECK(retained.progress == Progress::Retained);
  CHECK(retained.generation == 3U);
  CHECK(channel.withdraw(id).progress == Progress::Pending);
  CHECK_FALSE(channel.claimable(id));
  CHECK(channel.take_capacity_wake() == id);
  REQUIRE(support::send_workspace_record(fixture.peer.get(), available));
  abi::Record record{};
  for (std::uint64_t index = 1; index <= accepted; ++index) {
    static_cast<void>(support::receive_workspace_record(fixture.peer.get(), record));
    REQUIRE(record.opcode == abi::Opcode::Arena);
    REQUIRE(record.id_low == index);
    channel.pump();
  }
  static_cast<void>(support::receive_workspace_record(fixture.peer.get(), record));
  CHECK(record.opcode == abi::Opcode::Drop);
  CHECK(record.id_high == id.high);
  CHECK(record.id_low == id.low);
  CHECK_FALSE(channel.take_capacity_wake());
  CHECK(channel.withdraw(id).progress == Progress::Pending);
  CHECK_FALSE(channel.wants_write());
  CHECK_FALSE(channel.terminal_error());
  fixture.Retire(id, 3U);
}

TEST_CASE("A withdrawn source validates a late Ready and disposes of both descriptors", tags) {
  WorkspaceChannelFixture fixture;
  const presentation::WorkspaceSurfaceImportId id{5U, 6U};
  auto layout = WorkspaceChannelFixture::Layout(id);
  layout.arena_high = 2U;
  layout.arena_low = 1U;
  layout.allocation_identity = 9U;
  auto edge = support::workspace_surface_event_descriptor();
  REQUIRE(fixture.channel.admit_source(layout, 3U, edge.get(), edge.get(), edge.get()));
  abi::Record reply{};
  static_cast<void>(support::receive_workspace_record(fixture.peer.get(), reply));
  fixture.Withdraw(id);
  reply.opcode = abi::Opcode::Ready;
  reply.descriptors = abi::kReadyDescriptorCount;
  const bool changed = GENERATE(false, true);
  if (changed)
    ++reply.allocation_identity;
  std::array<int, 2> pipe{};
  REQUIRE(::pipe2(pipe.data(), O_CLOEXEC | O_NONBLOCK) == 0);
  mmltk::common::io::ScopedFd reader(pipe[0]), writer(pipe[1]);
  const std::array descriptors{writer.get(), writer.get()};
  REQUIRE(support::send_workspace_record(fixture.peer.get(), reply, descriptors));
  writer.reset();
  fixture.channel.pump();
  char byte = 0;
  CHECK(::read(reader.get(), &byte, 1) == 0);
  CHECK(fixture.channel.terminal_error().has_value() == changed);
  CHECK_FALSE(fixture.channel.claimable(id));
  CHECK_FALSE(fixture.channel.take_outcome());
  CHECK_FALSE(fixture.channel.take_retirement());
  if (!changed)
    fixture.Retire(id, 3U);
}

TEST_CASE("Workspace capability ledgers survive sequential retirement beyond concurrent capacity",
          tags) {
  WorkspaceChannelFixture fixture;
  auto& channel = fixture.channel;
  auto& peer = fixture.peer;
  auto edge = support::workspace_surface_event_descriptor();
  auto signal = presentation::WorkspaceSurfaceFrameSignal::create();
  auto timeline = support::workspace_surface_event_descriptor();
  auto memory = support::workspace_surface_event_descriptor();
  const std::array descriptors{memory.get(), timeline.get()};
  for (std::uint64_t iteration = 1U; iteration <= 300U; ++iteration) {
    for (const bool source : {false, true}) {
      for (const bool ready : {false, true}) {
        const presentation::WorkspaceSurfaceImportId id{iteration, 1U + 2U * source + ready};
        auto layout = WorkspaceChannelFixture::Layout(id);
        if (source) {
          layout.arena_high = iteration;
          layout.arena_low = 9U;
          layout.allocation_identity = iteration;
          REQUIRE(
              channel.admit_source(layout, iteration, edge.get(), signal.descriptor(), edge.get()));
        } else {
          REQUIRE(channel.admit_arena(id, iteration, 4U, 3U));
        }
        abi::Record received{};
        static_cast<void>(receive_workspace_record(peer.get(), received));
        if (ready) {
          if (source) {
            received.opcode = abi::Opcode::Ready;
            received.descriptors = abi::kReadyDescriptorCount;
            REQUIRE(send_workspace_record(peer.get(), received, descriptors));
          } else {
            REQUIRE(send_workspace_record(peer.get(), layout));
          }
          channel.pump();
          REQUIRE(channel.take_outcome().has_value());
        }
        fixture.Withdraw(id);
        REQUIRE(send_workspace_record(
            peer.get(),
            {.opcode = ready ? abi::Opcode::Retired : abi::Opcode::Failed,
             .id_high = id.high,
             .id_low = id.low,
             .code = ready ? 0U : static_cast<std::uint32_t>(abi::FailureCode::NotAdmitted)}));
        channel.pump();
        REQUIRE(channel.take_retirement().has_value());
        CHECK_FALSE(channel.claimable(id));
        CHECK(channel.withdraw(id).progress ==
              presentation::WorkspaceSurfaceWithdrawalProgress::Invalid);
        CHECK_FALSE(channel.take_outcome().has_value());
        CHECK_FALSE(channel.terminal_error());
        CHECK(channel.connected());
      }
    }
  }
  // A still-live admission remains unique even after all the preceding churn.
  const presentation::WorkspaceSurfaceImportId active{301U, 1U};
  REQUIRE(channel.admit_arena(active, 301U, 4U, 3U));
  CHECK_FALSE(channel.admit_arena(active, 301U, 4U, 3U));
  CHECK(channel.terminal_error().has_value());
}

PresentationSnapshot publish_first_presentation(
    PresentationSystem& presentation, const PresentationSourceFixture& source,
    const TestPresentationWriterState& writer, TestNotification& events,
    std::source_location caller = std::source_location::current()) {
  auto first = present_and_wait(presentation, writer, events, source.identity(),
                                completed_frame_revision(1U), caller);
  CHECK(first.completed_source_revision == 1U);
  return first;
}

TEST_CASE(
    "Published frames retain their physical allocation while a waiting candidate is advertised") {
  PresentationSourceFixture source;
  TestNotification events;
  auto writer = std::make_shared<TestPresentationWriterState>();
  writer->advertise_waiting_candidate.store(true);
  auto [presentation, scenario] = NotifiedPresentation(source, writer, events);
  const auto completed = publish_first_presentation(presentation, source, *writer, events);
  CHECK(completed.capability.surface_low == 1U);
  CHECK(completed.capability.generation == 1U);
  CHECK(completed.capability.condition == PresentationCapabilityCondition::Ready);
  writer->allow_publication.store(false);
  source.Advance();
  static_cast<void>(presentation.Select(source.identity()));
  const auto waiting = await_visual_snapshot(
      presentation, events, [](const auto& state) { return state.capability.surface_low == 101U; });
  CHECK(waiting.capability.condition == PresentationCapabilityCondition::Admitted);
  CHECK(waiting.completed == completed.completed);
  presentation.CloseAdmission();
  presentation.BrowserPeerLost();
  REQUIRE(presentation.Shutdown() == PresentationShutdownResult::Stopped);
}

TEST_CASE(
    "Presentation diagnostics join admitted and completed snapshots to one surface identity") {
  PresentationSourceFixture source;
  TestNotification events;

  struct Capture final {
    std::mutex mutex;
    std::vector<VisualDiagnosticFact> facts;
  } capture;

  capture.facts.reserve(16U);
  const VisualDiagnosticSink diagnostics{
    .context = &capture, .write = [](void* context, const VisualDiagnosticFact fact) noexcept {
      if (fact.operation != VisualDiagnosticOperation::PresentationCapabilityPublished &&
          fact.operation != VisualDiagnosticOperation::TimelineReady)
        return;
      auto& result = *static_cast<Capture*>(context);
      std::scoped_lock lock(result.mutex);
      result.facts.push_back(fact);
    }};
  auto writer = std::make_shared<TestPresentationWriterState>();
  writer->allow_publication.store(false, std::memory_order_release);
  auto [presentation, scenario] = NotifiedPresentation(source, writer, events, diagnostics);
  static_cast<void>(presentation.Select(source.identity()));
  const auto admitted =
      await_visual_snapshot(presentation, events, presentation_admitted).capability;
  writer->AllowPublication();
  const auto completed = await_completed_presentation(presentation, events, 1U);
  presentation.CloseAdmission();
  presentation.BrowserPeerLost();
  REQUIRE(presentation.Shutdown() == PresentationShutdownResult::Stopped);
  REQUIRE_FALSE(capture.facts.empty());
  for (const auto& fact : capture.facts) {
    CHECK(fact.context.surface_high == admitted.surface_high);
    CHECK(fact.context.surface_low == admitted.surface_low);
    CHECK(fact.generation == admitted.generation);
    CHECK(fact.context.selection_generation != 0U);
    CHECK(fact.context.frame_revision == completed.completed.revision);
  }
}

TEST_CASE("Presentation replaces one terminal browser while retaining source products",
          "[presentation][browser-runtime]") {
  const auto retirement = GENERATE(PresentationNativeWriter::Retirement::Released,
                                   PresentationNativeWriter::Retirement::RetainedBrowserRead,
                                   PresentationNativeWriter::Retirement::UnsafeFailure,
                                   PresentationNativeWriter::Retirement::ReleasedWithFailure);
  PresentationSourceFixture source;
  TestNotification events;
  const auto first = std::make_shared<TestPresentationWriterState>();
  const auto second = std::make_shared<TestPresentationWriterState>();
  first->terminal_retirement = retirement;
  std::atomic_uint constructions{0U};
  PresentationSystem presentation{kDevice,
                                  [&, backend = source.backend()] {
                                    return make_test_presentation_writer(
                                        backend,
                                        constructions.fetch_add(1U) == 0U ? first : second);
                                  },
                                  source.sources(), events.sink()};
  PresentationScenario scenario{presentation, second};
  const auto prior = publish_first_presentation(presentation, source, *first, events);
  const bool recoverable = retirement == PresentationNativeWriter::Retirement::Released ||
                           retirement == PresentationNativeWriter::Retirement::RetainedBrowserRead;
  check_graphics_withdrawal(presentation,
                            [&] { REQUIRE(presentation.RestartBrowser() == recoverable); });
  CHECK_FALSE(presentation.RestartBrowser());
  CHECK(presentation.snapshot().selected == prior.selected);
  CHECK(first->browser_terminals.load() == 1U);
  if (recoverable) {
    const auto replacement = await_visual_snapshot(
        presentation, events, [](const auto& state) { return state.capability.valid(); }, 2s,
        [&] { return second->submissions.load() == 1U; });
    CHECK(constructions.load() == 2U);
    CHECK(replacement.completed == prior.completed);
    CHECK(replacement.withdrawn != prior.withdrawn);
    CHECK(replacement.withdrawn.stop_possible());
    CHECK_FALSE(replacement.withdrawn.stop_requested());
    source.Advance(presentation);
    await_visual_snapshot(presentation, events, completed_frame_revision(2U));
  } else {
    CHECK(constructions.load() == 1U);
  }
  CHECK(first->retirements.load() ==
        (retirement == PresentationNativeWriter::Retirement::Released ||
                 retirement == PresentationNativeWriter::Retirement::ReleasedWithFailure
             ? 1U
             : 0U));
  CHECK(first->terminal_custody_notifications.load() ==
        (retirement == PresentationNativeWriter::Retirement::RetainedBrowserRead ? 1U : 0U));
  CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
  CHECK_FALSE(presentation.RestartBrowser());
}

TEST_CASE("Presentation directly refreshes a selected private product") {
  PresentationSourceFixture source;
  TestNotification events;
  std::atomic<std::uint64_t> completed_events{0U};
  std::atomic<std::uint64_t> last_completed_revision{0U};
  std::atomic<std::uint64_t> last_completed_product{0U};
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  PresentationSystem presentation{
    kDevice, test_presentation_writer_factory(source.backend(), writer_state), source.sources(),
    [&events, &completed_events, &last_completed_revision,
     &last_completed_product](PresentationSystem::event_type event) {
      if (const auto* completed = std::get_if<PresentationCompleted>(&event)) {
        last_completed_revision.store(completed->snapshot.revision, std::memory_order_release);
        completed_events.fetch_add(1U, std::memory_order_acq_rel);
        last_completed_product.store(completed->snapshot.completed.revision,
                                     std::memory_order_release);
      }
      events.notify();
    }};
  PresentationScenario scenario{presentation, writer_state};
  publish_first_presentation(presentation, source, *writer_state, events);
  REQUIRE(
      events.Wait([&] { return last_completed_product.load(std::memory_order_acquire) == 1U; }));
  const auto advance_source = [&] {
    source.Advance(presentation);
    writer_state->SignalReadiness();
  };
  advance_source();
  const auto second = await_visual_snapshot(presentation, events, completed_frame_revision(2U));
  CHECK(second.completed_source_revision == 2U);
  CHECK(writer_state->submissions.load(std::memory_order_acquire) == 2U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) == 2U);
  REQUIRE(
      events.Wait([&] { return last_completed_product.load(std::memory_order_acquire) == 2U; }));
  writer_state->allow_publication.store(false, std::memory_order_release);
  advance_source();
  await_visual_snapshot(presentation, events, presentation_admitted);
  // A pending refresh can outlive its wake while the submitted frame waits.
  // The next producer notification must wake that submitted work as well.
  const auto before_coalesced_refresh = writer_state->PumpCount();
  presentation.SourceChanged(source.identity());
  REQUIRE(writer_state->WaitForPumpAfter(before_coalesced_refresh));
  source.Advance();
  writer_state->allow_publication.store(true, std::memory_order_release);
  presentation.SourceChanged(source.identity());
  const auto fourth = await_visual_snapshot(presentation, events, completed_frame_revision(4U));
  CHECK(fourth.completed_source_revision == 4U);
  CHECK(writer_state->submissions.load(std::memory_order_acquire) == 4U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) == 3U);
  presentation.SetApplicationPeerConnected(false);
  CHECK_THROWS_AS(presentation.Select(source.identity()), contracts::UnavailableError);
  const auto retained_selection = presentation.snapshot().selected;
  advance_source();
  const auto disconnected =
      await_visual_snapshot(presentation, events, completed_frame_revision(5U));
  CHECK(disconnected.selected == retained_selection);
  presentation.SetApplicationPeerConnected(true);
  CHECK(writer_state->submissions.load(std::memory_order_acquire) == 5U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) == 4U);
  writer_state->allow_publication.store(false, std::memory_order_release);
  source.Advance(presentation);
  await_visual_snapshot(presentation, events, presentation_admitted);
  presentation.SetApplicationPeerConnected(false);
  writer_state->AllowPublication();
  await_visual_snapshot(presentation, events, completed_frame_revision(6U));
  presentation.SetApplicationPeerConnected(true);
  CHECK(writer_state->submissions.load(std::memory_order_acquire) == 6U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) == 5U);
  // A producer can retire its old storage before newer metadata arrives.
  // The stale advertised frame must not resubmit itself on every pump.
  source.PublishUnobserved();
  const auto before_rejected_borrow = writer_state->PumpCount();
  static_cast<void>(presentation.Select(source.identity()));
  REQUIRE(writer_state->WaitForPumpAfter(before_rejected_borrow));
  const auto rejected_borrow = writer_state->PumpCount();
  writer_state->SignalReadiness();
  REQUIRE(writer_state->WaitForPumpAfter(rejected_borrow));
  CHECK(writer_state->submissions.load(std::memory_order_acquire) == 7U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) == 5U);
  CHECK(presentation.snapshot().completed.revision == 6U);
  source.Advance(presentation);
  await_visual_snapshot(presentation, events, completed_frame_revision(8U));
  CHECK(writer_state->submissions.load(std::memory_order_acquire) == 8U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) == 6U);
  // If the newer observation is already available at rejection, catch up
  // immediately even before its separate source notification is delivered.
  // CLEANUP-IGNORE: This later admission tests an already-available newer source observation, not disconnected-peer recovery.
  writer_state->allow_publication.store(false, std::memory_order_release);
  source.Advance(presentation);
  await_visual_snapshot(presentation, events, presentation_admitted);
  source.Advance();
  writer_state->AllowPublication();
  await_visual_snapshot(presentation, events, completed_frame_revision(10U));
  CHECK(writer_state->submissions.load(std::memory_order_acquire) == 10U);
  CHECK(writer_state->timeline.load(std::memory_order_acquire) == 7U);
  CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
}

TEST_CASE(
    "Presentation republishes an unchanged completed product after scoped binding retirement") {
  PresentationSourceFixture source;
  TestPresentation test{source.backend(), source.sources()};
  const auto prior = select_completed_presentation(test, source.identity(), 1U);
  test.writer->retire_binding.store(true, std::memory_order_release);
  const auto preserved = await_preserved_product(test.system, test.events, *test.writer, prior);
  CHECK(preserved.selected == prior.selected);
}

TEST_CASE(
    "An authoritative source withdrawal clears the retained view while its control peer is "
    "absent") {
  DerivedPresentationFixture inputs;
  auto& [source, original, derived] = inputs;
  const bool derived_view = GENERATE(false, true);
  const bool coalesced = GENERATE(false, true);
  // CLEANUP-IGNORE: This parent/derived source inventory differs from the unrelated Explore/Validation fixture; their lifetime owner is already shared.
  const std::array readers{source.sources().front(), derived.sources().front()};
  TestPresentation test{source.backend(), readers};
  const auto prior = select_completed_presentation(
      test, derived_view ? derived.identity() : source.identity(), 1U);
  const auto check_cleared = [&] {
    test.writer->AwaitPump([&] { test.system.SourceChanged(source.identity()); });
    CHECK_FALSE(test.system.snapshot().completed.valid());
  };
  test.system.SetApplicationPeerConnected(false);
  REQUIRE(test.system.snapshot().completed == prior.completed);
  if (derived_view) {
    test.writer->AwaitPump([&] { source.Advance(test.system); });
    CHECK(test.system.snapshot().completed == prior.completed);
    CHECK(test.writer->submissions == 1U);
  }
  source.Close();
  if (!coalesced)
    check_cleared();
  // Open is admitted before it has produced any pixels. Its wake can replace
  // the Stop wake, while the selected Upscale system still retains U1.
  source.Reopen();
  check_cleared();
  CHECK(test.system.snapshot().selected == prior.selected);
  CHECK(test.writer->submissions == 1U);
  source.CommitReopened();
  const auto replacement = source.sources().front().observe().frame;
  REQUIRE(replacement.revision > original.revision);
  if (derived_view) {
    check_cleared();
    CHECK(test.writer->submissions == 1U);
    derived.Derive(replacement);
    test.system.SourceChanged(derived.identity());
  } else
    test.system.SourceChanged(source.identity());
  const auto successor = await_completed_presentation(test.system, test.events, 2U);
  const auto exact = (derived_view ? derived : source).sources().front().observe();
  CHECK(successor.completed == exact.frame);
  if (derived_view)
    CHECK(exact.input == replacement);
}

TEST_CASE("An Explore source cutoff reaches the graphics binding after an unrelated publication") {
  PresentationSourceFixture explore;
  PresentationSourceFixture other{1U, PresentationSourceKind::Validation, {}, explore.backend()};
  const std::array readers{explore.sources().front(), other.sources().front()};
  TestPresentation test{explore.backend(), readers};
  const auto old = select_completed_presentation(test, explore.identity(), 1U);
  const auto current = select_completed_presentation(test, other.identity(), 1U);
  test.system.SetApplicationPeerConnected(false);
  explore.Close();
  explore.Reopen();
  test.writer->AwaitPump([&] { test.system.SourceChanged(explore.identity()); });
  CHECK(test.writer->withdrawn_product_revision == old.completed.revision);
  CHECK(test.system.snapshot().completed == current.completed);
  CHECK(test.writer->submissions == 2U);
}

TEST_CASE("An Explore withdrawal scopes an in-flight derived transfer to its actual parent") {
  const auto ordering = GENERATE(0U, 1U, 2U);
  const bool healthy_transfer = ordering == 1U;
  const bool unrelated_incumbent = ordering == 2U;
  DerivedPresentationFixture inputs;
  auto& [source, original, derived] = inputs;
  PresentationSourceFixture other{1U, PresentationSourceKind::Validation, {}, source.backend()};
  const std::array readers{source.sources().front(), derived.sources().front(),
                           other.sources().front()};
  TestPresentation test{source.backend(), readers};
  const auto prior = select_completed_presentation(
      test, unrelated_incumbent ? other.identity() : derived.identity(), 1U);
  test.writer->allow_publication.store(false);
  if (healthy_transfer) {
    source.Close();
    source.Reopen();
    source.CommitReopened();
  }
  derived.Derive(source.sources().front().observe().frame);
  if (unrelated_incumbent)
    static_cast<void>(test.system.Select(derived.identity()));
  else
    test.system.SourceChanged(derived.identity());
  support::await_test_promise(test.writer->second_submission, "submitted derived replacement", 2s);
  if (!healthy_transfer)
    source.Close();
  test.writer->AwaitPump([&] { test.system.SourceChanged(source.identity()); });
  REQUIRE(test.events.Wait([&] { return test.writer->source_withdrawal.load(); }));
  CHECK(test.writer->withdrawn_product_revision == original.revision);
  if (unrelated_incumbent)
    CHECK(test.system.snapshot().completed == other.sources().front().observe().frame);
  else
    CHECK_FALSE(test.system.snapshot().completed.valid());
  if (healthy_transfer) {
    test.writer->AllowPublication();
    const auto successor = await_completed_presentation(test.system, test.events, 2U);
    CHECK(successor.completed == derived.sources().front().observe().frame);
    CHECK(test.writer->submissions == 2U);
  } else {
    test.writer->AwaitPump([&] { test.writer->AllowPublication(); });
    if (unrelated_incumbent)
      CHECK(test.system.snapshot().completed == prior.completed);
    else
      CHECK_FALSE(test.system.snapshot().completed.valid());
    CHECK(test.writer->submissions == 2U);
  }
}

TEST_CASE(
    "Presentation carries its submitted observation through metadata changes and reselection") {
  PresentationSourceFixture source;
  TestNotification events;
  auto writer = std::make_shared<TestPresentationWriterState>();
  writer->allow_publication.store(false);
  auto [presentation, scenario] = NotifiedPresentation(source, writer, events);
  static_cast<void>(presentation.Select(source.identity()));
  await_visual_snapshot(presentation, events, presentation_admitted);
  source.AdvanceObservation();
  writer->AllowPublication(std::memory_order_seq_cst);
  const auto completed = await_completed_presentation(presentation, events, 1U);
  CHECK(completed.completed_source_revision == 1U);
  CHECK(source.sources().front().observe().snapshot_revision == 2U);
  static_cast<void>(presentation.Select(source.identity()));
  const auto refreshed = await_preserved_product(presentation, events, *writer, completed);
  CHECK(refreshed.completed_source_revision == 2U);
  writer->AwaitPump([&] { presentation.SourceChanged(source.identity()); });
  CHECK(writer->submissions == 2U);
  CHECK(presentation.snapshot().presentation_revision == refreshed.presentation_revision);
  static_cast<void>(presentation.Select(source.identity()));
  await_preserved_product(presentation, events, *writer, refreshed);
  CHECK(writer->submissions == 3U);
  CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
}

struct ExplorePresentationSources final {
  SettingsSystem* settings;
  ExploreSystem* explore;
};

TEST_CASE("Native display reservations pair Explore metadata across a pending physical write",
          "[presentation][metadata]") {
  namespace serial = mmltk::frameworks::serialization;
  auto backend = gpu_test::ResetImageBackend();
  LoadedSettings settings;
  ExploreScenario scenario{
    settings, 2U,
    RuntimeFactory(0, backend, gpu::ImageProductLayout::CleanAndSemantic, ExploreControls{}, 3U,
                   gpu_test::FakeWorkspaceFinalizer(backend))};
  auto& explore = scenario.system();
  scenario.OpenAndWait({.extent = {16U, 16U}, .row_count = 1U, .columns = 1U});
  const auto visible = explore.snapshot().order.visible_indices;
  REQUIRE_FALSE(visible.empty());
  const auto selecting = explore.Select({.compiled_index = visible.front()});
  REQUIRE(scenario.Wait([&] {
    const auto state = explore.snapshot();
    return state.mode == ExploreMode::Detail && !state.render_pending &&
           state.revision > selecting.revision;
  }));
  auto readers = browser::materialize_visual_source_readers(
      ExplorePresentationSources{&settings.system(), &explore});
  auto& reader = readers.front();
  const auto submitted = reader.observe();
  const auto original = explore.ImageSnapshot(submitted.frame);
  REQUIRE(original);
  auto layout = gpu_test::ImageWorkspaceTestAccess::Layout(0);
  layout.width = layout.height = 16U;
  auto destination = gpu_test::ImageWorkspaceTestAccess::CreateAdmitted(backend, layout);
  const std::weak_ptr target{destination};
  auto& slot = *destination;
  support::ScopedTempDir temporary{"mmltk-display-metadata-reservation"};
  auto writer =
      Access::Create(gpu::DeviceContext(0, backend), {.import_socket = temporary / "import.sock"},
                     std::move(destination));
  const auto reserve = [&](const VisualSourceObservation& observation) {
    return Access::ReserveDisplayWrite(*writer, reader, observation);
  };
  support::ScopedTestCleanup settle{[&] {
    backend->defer_notifications = false;
    backend->CompleteNotifications();
    slot.CancelDisplayWrite();
    explore.Shutdown();
  }};
  SECTION("metadata acquisition failures release the physical reservation") {
    const auto miss = [&] {
      const auto result = reserve(submitted);
      REQUIRE_FALSE(result);
      CHECK(result.error() == PresentationNativeProgress::Superseded);
      CHECK(slot.WriteAvailable());
    };
    reader.image_metadata = [](const auto&, auto&) {
      return false;
    };
    miss();
    reader.image_metadata = [](const auto&, auto&) {
      return true;
    };
    miss();
    reader.image_metadata = [](const auto&, auto& bytes) -> bool {
      bytes.push_back(std::byte{1});
      throw std::runtime_error("metadata acquisition failed");
    };
    CHECK_THROWS_WITH(reserve(submitted), "metadata acquisition failed");
    CHECK(slot.WriteAvailable());
    reader.image_metadata = {};
    const auto without_metadata = reserve(submitted);
    REQUIRE(without_metadata);
    CHECK(without_metadata->empty());
    CHECK_FALSE(Access::ConfirmDisplayContent(
        *writer, {reader.observe_workspace().product_owner, submitted.frame.revision}));
    CHECK(slot.WriteAvailable());
  }
  SECTION("a new observation arrives before physical completion") {
    const bool advance_pixels = GENERATE(false, true);
    const auto bytes = reserve(submitted);
    REQUIRE(bytes);
    const auto* allocation = bytes->data();
    const auto observed = reader.observe_workspace();
    const gpu::ImageWorkspaceContent captured{observed.product_owner, submitted.frame.revision};

    struct RequestReceipt final {
      std::promise<void> changed_selection_retry, ready;
      std::atomic_uint responses{0U};
    };

    const auto receipt = std::make_shared<RequestReceipt>();
    auto diagnostics = std::make_shared<VisualWorkspaceDiagnostics>();
    diagnostics->sink = {
      .context = receipt.get(), .write = [](void* context, VisualDiagnosticFact fact) noexcept {
        const auto& progress = fact.context.workspace_progress;
        if (fact.operation == VisualDiagnosticOperation::PresentationWorkspaceService &&
            fact.failure_detail == "prepare_retry" && progress.observed_product_revision != 0U &&
            progress.observed_product_revision != progress.requested_product_revision)
          support::release_test_promise(
              static_cast<RequestReceipt*>(context)->changed_selection_retry);
      }};
    const auto request = [&](gpu::ImageWorkspaceContent content,
                             const std::shared_ptr<RequestReceipt>& response,
                             std::shared_ptr<const VisualWorkspaceDiagnostics> trace = {}) {
      slot.InvalidateWrite();
      reader.request_workspace({.product_owner = content.owner,
                                .product_revision = content.revision,
                                .destination = target,
                                .ready =
                                    [response] {
                                      if (++response->responses == 1U)
                                        response->ready.set_value();
                                    },
                                .diagnostics = std::move(trace)});
    };
    backend->defer_notifications = true;
    auto enqueued = backend->ObserveNextNotification();
    request(captured, receipt, std::move(diagnostics));
    support::await_test_future(enqueued, "admitted workspace finalization");
    backend->defer_notifications = false;
    REQUIRE(slot.FinalizationPending());
    static_cast<void>(explore.UpdateDetail(
        {.show_original_dimensions = !original->detail.show_original_dimensions}));
    auto replacement = reader.observe();
    REQUIRE(replacement.frame == submitted.frame);
    REQUIRE(replacement.snapshot_revision > submitted.snapshot_revision);
    if (advance_pixels) {
      static_cast<void>(explore.Navigate({ExploreNavigation::Next}));
      REQUIRE(scenario.Wait([&] {
        const auto next = reader.observe();
        return next.valid() && next.frame.revision != submitted.frame.revision;
      }));
      replacement = reader.observe();
      REQUIRE(replacement.valid());
      support::await_test_promise(receipt->changed_selection_retry,
                                  "pending display write retried after raw selection changed");
    }
    REQUIRE(slot.FinalizationPending());
    CHECK(receipt->responses.load() == 0U);
    CHECK_FALSE(slot.ReserveWrite());
    const auto busy = reserve(replacement);
    REQUIRE_FALSE(busy);
    CHECK(busy.error() == PresentationNativeProgress::Waiting);
    backend->CompleteNotifications();
    support::await_test_promise(receipt->ready, "producer ready after admitted finalization");
    CHECK(receipt->responses.load() == 1U);
    CHECK_FALSE(slot.FinalizationPending());
    CHECK_FALSE(slot.WriteAvailable());
    REQUIRE_FALSE(slot.ReserveWrite());
    REQUIRE(Access::ConfirmDisplayContent(*writer, captured));
    const auto check_payload = [&](std::span<const std::byte> payload,
                                   const ExploreImageMetadata& image) {
      const auto product = serial::reflected_transport_value(image);
      REQUIRE(product);
      const auto expected = serial::reflected_transport_value(browser::WorkspaceImageMetadata{
        .schema_fingerprint =
            browser::application_schema_fingerprint<ExplorePresentationSources>().words,
        .frame = image.frame,
        .product = {
          .system_id =
              browser::application_system_stable_id<&ExplorePresentationSources::explore>(),
          .value = *product}});
      REQUIRE(expected);
      const auto decoded = serial::wire::decode(
          {.first = payload}, browser::application_materializer_detail::kGraphicsMetadataLimits);
      REQUIRE(decoded);
      CHECK(*decoded == *expected);
    };
    auto signal = presentation::WorkspaceSurfaceFrameSignal::create();
    const auto& frame = submitted.frame;
    presentation::detail::publish_workspace_frame_signal(
        signal.mapping(), 1U, 1U, presentation::WorkspacePresentationLayer::Primary,
        {presentation_source_session(frame.source.kind), frame.revision}, 1U, frame.extent.width,
        frame.extent.height, slot.revision(), *bytes);
    const auto* published = signal.mapping();
    CHECK(published->content_sequence == submitted.frame.revision);
    CHECK(published->physical_revision == slot.revision());
    check_payload({reinterpret_cast<const std::byte*>(published + 1), published->metadata_bytes},
                  *original);
    slot.CancelDisplayWrite();
    REQUIRE(slot.ReserveWrite());
    CHECK_FALSE(Access::ConfirmDisplayContent(*writer, captured));
    CHECK_FALSE(slot.WriteAvailable());
    slot.CancelWrite();
    const auto obsolete = reserve(submitted);
    REQUIRE_FALSE(obsolete);
    CHECK(obsolete.error() == PresentationNativeProgress::Superseded);
    REQUIRE(slot.WriteAvailable());
    const auto updated = reserve(replacement);
    REQUIRE(updated);
    if (!advance_pixels)
      CHECK(updated->data() == allocation);
    const auto current = explore.ImageSnapshot(replacement.frame);
    REQUIRE(current);
    REQUIRE(current->detail.show_original_dimensions != original->detail.show_original_dimensions);
    check_payload(*updated, *current);
    if (advance_pixels) {
      const gpu::ImageWorkspaceContent next{reader.observe_workspace().product_owner,
                                            replacement.frame.revision};
      const auto replaced = std::make_shared<RequestReceipt>();
      request(next, replaced);
      support::await_test_promise(replaced->ready, "producer installed replacement content");
      CHECK(replaced->responses.load() == 1U);
      REQUIRE(slot.Contains(next));
      CHECK_FALSE(Access::ConfirmDisplayContent(*writer, captured));
    } else {
      CHECK_FALSE(Access::ConfirmDisplayContent(*writer, {captured.owner + 1U, captured.revision}));
    }
    CHECK(slot.WriteAvailable());
  }
}

TEST_CASE(
    "Presentation diagnostics retain exact observations across supersession cache reuse reconnect "
    "and reconstruction") {
  PresentationSourceFixture source{2U};
  TestNotification events;

  struct Capture final {
    std::array<VisualDiagnosticFact, 6U> completed{};
    std::size_t count = 0U;
  } capture;

  const VisualDiagnosticSink diagnostics{
    .context = &capture, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      auto& output = *static_cast<Capture*>(context);
      if (fact.operation == VisualDiagnosticOperation::TimelineReady &&
          output.count < output.completed.size())
        output.completed[output.count++] = fact;
    }};
  auto writer = std::make_shared<TestPresentationWriterState>();
  auto [presentation, scenario] = NotifiedPresentation(source, writer, events, diagnostics);
  const auto await_publication = [&](std::uint64_t revision) {
    writer->SignalReadiness();
    REQUIRE(events.Wait([&] { return presentation.snapshot().presentation_revision == revision; }));
  };
  auto first = source.Completed();
  static_cast<void>(presentation.Select(source.identity()));
  await_publication(1U);
  writer->allow_publication.store(false);
  source.Advance();
  auto second = source.Completed();
  static_cast<void>(presentation.Select(source.identity()));
  REQUIRE_NOTHROW(
      support::await_test_promise(writer->second_submission, "writer->second_submission", 2s));
  source.SelectCompleted(first);
  static_cast<void>(presentation.Select(source.identity()));
  writer->allow_publication.store(true);
  await_publication(2U);
  source.SelectCompleted(second);
  static_cast<void>(presentation.Select(source.identity()));
  await_publication(3U);
  source.SelectCompleted(first);
  static_cast<void>(presentation.Select(source.identity()));
  await_publication(4U);
  static_cast<void>(presentation.Select(
      source.identity()));  // Reconnected renderer requests a new physical receipt.
  await_publication(5U);
  first = {};
  second = {};
  source.Reconstruct();
  static_cast<void>(presentation.Select(source.identity()));
  await_publication(6U);
  presentation.CloseAdmission();
  presentation.BrowserPeerLost();
  REQUIRE(presentation.Shutdown() == PresentationShutdownResult::Stopped);
  REQUIRE(capture.count == 6U);
  constexpr std::array products{1U, 1U, 2U, 1U, 1U, 3U};
  constexpr std::array observations{1U, 3U, 4U, 5U, 5U, 6U};
  for (std::size_t index = 0U; index < capture.count; ++index) {
    const auto& fact = capture.completed[index];
    CHECK(fact.context.frame_revision == products[index]);
    CHECK(fact.context.source.source_revision == products[index]);
    CHECK(fact.context.source.source_observation_revision == observations[index]);
    CHECK(fact.context.source.clean_revision == products[index]);
    CHECK(fact.context.publication.presentation_revision == index + 1U);
    CHECK(fact.context.transfer.transfer_sequence == index + 1U);
    CHECK(fact.context.transfer.timeline_ready == fact.value);
    CHECK(fact.context.allocation.allocation_generation == 1U);
    CHECK(fact.context.surface_high == capture.completed[0U].context.surface_high);
    CHECK(fact.context.surface_low == capture.completed[0U].context.surface_low);
  }
  CHECK(capture.completed[4U].context.selection_generation >
        capture.completed[3U].context.selection_generation);
}

TEST_CASE(
    "Presentation operation projection never combines a new borrow with an incumbent publication") {
  const PresentationCapability allocation{.surface_high = 10U,
                                          .surface_low = 11U,
                                          .extent = {32U, 32U},
                                          .generation = 7U,
                                          .condition = PresentationCapabilityCondition::Ready};
  const PresentationSubmittedSource first{
    {.frame = {.source = {PresentationSourceKind::Explore, 1U},
               .extent = {16U, 16U},
               .revision = 9U,
               .clean_revision = 5U},
     .snapshot_revision = 20U},
    30U};
  const PresentationSubmittedSource second{
    {.frame = {.source = {PresentationSourceKind::Explore, 1U},
               .extent = {16U, 16U},
               .revision = 12U,
               .clean_revision = 8U},
     .snapshot_revision = 21U},
    31U};
  const PresentationDiagnosticRecord incumbent{first,
                                               {.capability = allocation,
                                                .timeline_ready = 17U,
                                                .presentation_revision = 40U,
                                                .transfer_sequence = 9U}};
  const auto released = presentation_diagnostic_fact(
      VisualDiagnosticOperation::PresentationReleaseWaitCompleted, incumbent, 0, 1U);
  // CLEANUP-IGNORE: Release and borrow diagnostics intentionally compare against different selection generations and frame identities.
  CHECK(released.context.selection_generation == first.selection_generation);
  CHECK(released.context.frame_revision == released.context.source.source_revision);
  CHECK(released.context.source.source_revision == 9U);
  CHECK(released.value == released.context.publication.presentation_revision);
  CHECK(released.value == 40U);
  CHECK(released.context.transfer.transfer_sequence == 9U);
  const auto borrowed =
      presentation_diagnostic_fact(VisualDiagnosticOperation::PresentationSourceBorrowStarted,
                                   {second, {.capability = allocation}}, 0);
  // CLEANUP-IGNORE: Release and borrow diagnostics intentionally compare against different selection generations and frame identities.
  CHECK(borrowed.context.selection_generation == second.selection_generation);
  CHECK(borrowed.context.frame_revision == borrowed.context.source.source_revision);
  CHECK(borrowed.context.source.source_revision == 12U);
  CHECK(borrowed.value == 0U);
  CHECK(borrowed.context.publication.presentation_revision == 0U);
  CHECK(borrowed.context.transfer.transfer_sequence == 0U);
  CHECK(borrowed.context.transfer.timeline_ready == 0U);
}

TEST_CASE("Native retirement and real detach requests retain one durable cleanup responsibility",
          "[presentation][workspace]") {
  // 0: parked behind raw access; 1: copying before Detach; 2: detached, with
  // the executing request still strong at its completed-service boundary.
  const unsigned ordering = GENERATE(0U, 1U, 2U);
  // CLEANUP-IGNORE: These generated booleans have different test meanings; the shared backend factory already owns backend reset and construction.
  const bool fail_release = GENERATE(false, true);
  auto backend = gpu_test::ResetImageBackend();
  auto workspace = gpu_test::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, gpu_test::ImageWorkspaceTestAccess::Layout(0));
  auto observation = workspace->ObserveRetirement();
  std::exception_ptr producer_failure;
  unsigned failure_reports = 0U;
  std::promise<void> initialized, ready, parked;
  bool prepared = false;
  std::atomic<unsigned> responses{0U};
  detail::VisualRuntimeOwner owner{
    [backend](auto revisions) {
      return std::make_unique<gpu::SystemImageRuntime>(
          gpu_test::WorkspaceRuntimeConfig(backend, std::move(revisions)));
    },
    [&](std::exception_ptr failure) {
      producer_failure = failure;
      ++failure_reports;
    }};
  REQUIRE(owner.SubmitOrdered([&](auto& runtime, std::stop_token) {
    runtime.Publish(4U, 3U, [](auto, auto, auto) {});
    prepared = runtime.PrepareDisplay(runtime.Completed().revision(), workspace);
    runtime.Publish(4U, 3U, [](auto, auto, auto) {});
    return detail::VisualRuntimeOwner::Notification{[&] { initialized.set_value(); }};
  }));
  support::await_test_promise(initialized, "direct workspace initialized");
  REQUIRE(prepared);
  auto copy_gate = backend->HoldSameDeviceCopies("active detach copy");
  support::TestGate completed_service{"detached request retains its strong attempt"};
  auto raw = ordering == 0U ? owner.Borrow() : gpu::BorrowedImageProductReadView{};
  support::ScopedTestCleanup settle_owner{[&] {
    raw = {};
    copy_gate->Release();
    completed_service.Release();
    owner.StopAndWait();
  }};
  auto request_diagnostics = std::make_shared<VisualWorkspaceDiagnostics>();
  if (ordering == 2U)
    request_diagnostics->sink = {
      .context = &completed_service,
      .write = [](void* context, VisualDiagnosticFact fact) noexcept {
        if (fact.operation == VisualDiagnosticOperation::PresentationWorkspaceService &&
            fact.failure_detail == "prepare_completed")
          static_cast<support::TestGate*>(context)->ArriveAndWait();
      }};
  owner.RequestWorkspace({.detach_only = true,
                          .destination = workspace,
                          .ready =
                              [&] {
                                ++responses;
                                ready.set_value();
                              },
                          .diagnostics = request_diagnostics});
  if (ordering == 0U) {
    REQUIRE(owner.SubmitOrdered([&](auto&, std::stop_token) {
      return detail::VisualRuntimeOwner::Notification{[&] { parked.set_value(); }};
    }));
    support::await_test_promise(parked, "detach parked behind raw read");
  } else {
    REQUIRE(copy_gate->WaitEntered(2s));
    if (ordering == 2U) {
      copy_gate->Release();
      REQUIRE(completed_service.WaitEntered(2s));
      CHECK(workspace->product_owner() == 0U);
    }
  }
  CHECK(responses.load() == 0U);
  std::promise<void> native_releasing;

  struct NativeFacts {
    std::promise<void>* releasing;
    std::uint64_t outcome = 9U;
  } facts{&native_releasing};

  VisualDiagnosticSink diagnostics{
    .context = &facts, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      auto& observed = *static_cast<NativeFacts*>(context);
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceWorkspaceReleaseStarted)
        observed.releasing->set_value();
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceWorkspaceReleaseCompleted)
        observed.outcome = fact.context.outcome;
    }};
  support::ScopedTempDir temporary{"mmltk-native-detach-handoff"};
  auto writer = test_support::NativePresentationWriterTestAccess::Create(
      gpu::DeviceContext(0, backend), {.import_socket = temporary / "import.sock"},
      std::move(workspace), diagnostics);
  auto terminal = support::launch_async([&] { return writer->BrowserPeerLost(); });
  support::ScopedTestCleanup settle_terminal{[&] {
    raw = {};
    copy_gate->Release();
    completed_service.Release();
  }};
  support::await_test_promise(native_releasing, "native source releases its reference");
  if (ordering != 2U) {
    REQUIRE(terminal.wait_for(2s) == std::future_status::ready);
    CHECK(terminal.get() == PresentationNativeWriter::Retirement::Released);
    CHECK(facts.outcome == 2U);
  } else {
    CHECK_FALSE(observation.TakeResult().complete);
    CHECK_FALSE(observation.TransferToProducer());
  }
  // Only physical workspace cleanup fails. Producer stream and private raw
  // storage remain healthy after detachment.
  if (fail_release)
    gpu_test::ImportedImageBufferTestAccess::unmap_result = CUDA_ERROR_UNKNOWN;
  raw = {};
  copy_gate->Release();
  completed_service.Release();
  support::await_test_promise(ready, "detach request ready once");
  if (ordering == 2U) {
    REQUIRE(terminal.wait_for(2s) == std::future_status::ready);
    CHECK(terminal.get() == (fail_release
                                 ? PresentationNativeWriter::Retirement::ReleasedWithFailure
                                 : PresentationNativeWriter::Retirement::Released));
    CHECK(facts.outcome == (fail_release ? 0U : 1U));
  }
  owner.StopAndWait();
  CHECK(responses.load() == 1U);
  const auto released = observation.TakeResult();
  REQUIRE(released.complete);
  CHECK_FALSE(released.claimed);
  CHECK(bool(released.settlement.failure) == fail_release);
  CHECK(failure_reports == (fail_release && ordering != 2U ? 1U : 0U));
  if (fail_release && ordering != 2U)
    CHECK(gpu_test::ContainsImageFailure(producer_failure, released.settlement.failure));
}

TEST_CASE("Unretired adopted native sources release before their stream is destroyed",
          "[presentation][workspace]") {
  // CLEANUP-IGNORE: These independent failure and lifetime parameter axes merely precede the shared backend factory.
  const bool completed_failure = GENERATE(false, true);
  // CLEANUP-IGNORE: These generated booleans have different test meanings; the shared backend factory already owns backend reset and construction.
  const bool producer_attached = GENERATE(false, true);
  auto backend = gpu_test::ResetImageBackend();
  auto workspace = gpu_test::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, gpu_test::ImageWorkspaceTestAccess::Layout(1));
  auto observation = workspace->ObserveRetirement();
  std::unique_ptr<gpu::SystemImageRuntime> producer;
  if (producer_attached) {
    producer = std::make_unique<gpu::SystemImageRuntime>(gpu::SystemImageRuntimeConfig{
      .device = 0,
      .backend = backend,
      .workspace_finalize = [](auto clean, auto, auto destination, auto, auto) {
        gpu_test::CopyImagePlane(destination, clean);
      }});
    producer->Publish(4U, 3U, [](auto, auto, auto) {});
    REQUIRE(producer->PrepareDisplay(producer->Completed().revision(), workspace));
  }

  struct RollbackFacts {
    FakeImageBackend* backend;
    std::exception_ptr failure;
    unsigned releases = 0U;
    std::uint64_t outcome = 9U;
    bool released_before_stream = false;
    std::uintptr_t source_context = 0U;
    bool source_context_restored = false;
  } facts{backend.get(),
          completed_failure
              ? std::make_exception_ptr(std::runtime_error("completed source rollback failure"))
              : std::exception_ptr{}};

  VisualDiagnosticSink diagnostics{
    .context = &facts, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      auto& observed = *static_cast<RollbackFacts*>(context);
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceStreamSettlementStarted) {
        observed.source_context = observed.backend->last_bound_context.load();
        if (observed.failure)
          observed.backend->FailAfter(FakeImageBackend::FailurePoint::SynchronizeStream, 0U,
                                      observed.failure);
      }
      if (fact.operation ==
          VisualDiagnosticOperation::PresentationSourceWorkspaceReleaseCompleted) {
        ++observed.releases;
        observed.outcome = fact.context.outcome;
      }
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceStreamDestructionStarted)
        observed.released_before_stream = observed.releases == 1U;
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceProbeDeviceReleaseStarted)
        observed.source_context_restored =
            observed.backend->last_bound_context.load() == observed.source_context;
    }};
  support::ScopedTempDir temporary{"mmltk-native-admission-rollback"};
  auto writer = test_support::NativePresentationWriterTestAccess::Create(
      gpu::DeviceContext(0, backend), {.import_socket = temporary / "import.sock"},
      std::move(workspace), diagnostics);
  // Neither ordinary source removal nor terminal browser retirement ran.
  writer.reset();
  CHECK(facts.releases == 1U);
  CHECK(facts.released_before_stream);
  CHECK(facts.source_context_restored);
  CHECK(facts.outcome == (completed_failure ? 0U : producer_attached ? 2U : 1U));
  CHECK(observation.TakeResult().complete == !producer_attached);
  if (producer) {
    const auto retired = producer->Retire();
    CHECK(retired.safe_to_destroy);
    CHECK_FALSE(retired.failure);
    producer.reset();
  }
  const auto released = observation.TakeResult();
  CHECK(released.complete);
  CHECK_FALSE(released.claimed);
  CHECK(released.settlement.completion_reached);
  CHECK_FALSE(released.settlement.failure);
  CHECK(gpu_test::ImportedImageBufferTestAccess::unmaps == 1U);
  CHECK(gpu_test::ImportedImageBufferTestAccess::allocation_releases == 1U);
  CHECK(backend->planes_allocated == backend->planes_freed);
  CHECK(backend->events_created == backend->events_destroyed);
  CHECK(backend->contexts_created == backend->contexts_destroyed);
}

TEST_CASE("Native display-last retirement consumes physical cleanup and its diagnostic outcome",
          "[presentation][workspace]") {
  const bool terminal = GENERATE(false, true);
  // CLEANUP-IGNORE: This case aliases an existing shared workspace fixture; the following presentation scenario is independent.
  const bool fail_release = GENERATE(false, true);
  gpu_test::WorkspaceTestFixture resources{true};
  REQUIRE(resources.prepared);
  auto& backend = resources.backend;
  auto& producer = *resources.runtime;
  auto& workspace = resources.workspace;
  REQUIRE(producer.DetachDisplay(workspace));
  REQUIRE(producer.Retire().safe_to_destroy);
  auto observation = workspace->ObserveRetirement();

  struct Outcomes {
    std::uint64_t workspace = 9U;
    std::uint64_t source = 9U;
  } outcomes;

  VisualDiagnosticSink diagnostics{
    .context = &outcomes, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      auto& result = *static_cast<Outcomes*>(context);
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceWorkspaceReleaseCompleted)
        result.workspace = fact.context.outcome;
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceRetirement)
        result.source = fact.context.outcome;
    }};
  support::ScopedTempDir temporary{"mmltk-native-display-retirement"};
  auto writer =
      Access::Create(gpu::DeviceContext(0, backend), {.import_socket = temporary / "import.sock"},
                     std::move(workspace), diagnostics);
  const auto cleanup = std::make_exception_ptr(std::runtime_error("display-last binding failure"));
  if (fail_release)
    backend->FailDeviceBinding(1, cleanup);
  if (terminal) {
    CHECK(writer->BrowserPeerLost() ==
          (fail_release ? PresentationNativeWriter::Retirement::ReleasedWithFailure
                        : PresentationNativeWriter::Retirement::Released));
  } else {
    std::exception_ptr failure;
    try {
      Access::RetireSource(*writer);
    } catch (...) {
      failure = std::current_exception();
    }
    CHECK(gpu_test::ContainsImageFailure(failure, cleanup) == fail_release);
    CHECK(writer->BrowserPeerLost() == PresentationNativeWriter::Retirement::Released);
  }
  const auto result = observation.TakeResult();
  REQUIRE(result.complete);
  CHECK_FALSE(result.claimed);
  CHECK(gpu_test::ContainsImageFailure(result.settlement.failure, cleanup) == fail_release);
  CHECK(outcomes.workspace == (fail_release ? 0U : 1U));
  CHECK(outcomes.source == (fail_release ? 0U : 1U));
  if (!fail_release) {
    CHECK(gpu_test::ImportedImageBufferTestAccess::unmaps == 1U);
    CHECK(gpu_test::ImportedImageBufferTestAccess::allocation_releases == 1U);
  }
}

TEST_CASE("Stopped visual owners finish released products without waiting for external readers",
          "[presentation][workspace]") {
  auto backend = std::make_shared<FakeImageBackend>();
  std::atomic<unsigned> failures{0U};
  detail::VisualRuntimeOwner owner{RuntimeFactory(0, backend),
                                   [&](std::exception_ptr) { ++failures; }};
  gpu::SystemImageRuntime::CompletedOutput retained;
  std::promise<void> published;
  REQUIRE(owner.SubmitOrdered([&](auto& runtime, std::stop_token) {
    runtime.Publish(4U, 3U, [](auto, auto, auto) {});
    retained = runtime.Completed();
    return detail::VisualRuntimeOwner::Notification{[&] { published.set_value(); }};
  }));
  support::await_test_promise(published, "retained product publication");
  auto reader = support::require_borrowed_image(owner);
  owner.StopAndWait();
  owner.FinishStoppedRetirement();
  CHECK(backend->contexts_destroyed == 0U);
  retained = {};
  owner.FinishStoppedRetirement();
  CHECK(reader.valid());
  CHECK(backend->contexts_destroyed == 0U);
  reader = {};
  owner.FinishStoppedRetirement();
  CHECK(backend->planes_allocated == backend->planes_freed);
  CHECK(backend->contexts_created == backend->contexts_destroyed);
  CHECK(backend->events_created == backend->events_destroyed);
  CHECK(failures == 0U);
}

TEST_CASE("Native display release hands retained receiver cleanup to producer custody",
          "[presentation][workspace]") {
  const bool fail_release = GENERATE(false, true);
  gpu_test::WorkspaceTestFixture resources{true};
  REQUIRE(resources.prepared);
  auto& backend = resources.backend;
  auto& producer = *resources.runtime;
  auto& workspace = resources.workspace;
  auto completion = std::move(producer.BorrowWorkspace()).TakeCompletion();
  REQUIRE(completion);
  REQUIRE(completion->pending());
  auto observation = workspace->ObserveRetirement();
  auto retirement = producer.Retire();
  REQUIRE(retirement.custody.deferred());
  support::ScopedTempDir temporary{"mmltk-native-receiver-retirement"};
  auto writer = test_support::NativePresentationWriterTestAccess::Create(
      gpu::DeviceContext(0, backend), {.import_socket = temporary / "import.sock"},
      std::move(workspace));
  CHECK(writer->BrowserPeerLost() == PresentationNativeWriter::Retirement::Released);
  CHECK(completion->pending());
  CHECK_FALSE(observation.TakeResult().complete);
  CHECK(retirement.custody.deferred());
  std::atomic<unsigned> notifications{0U};
  retirement.custody.SetRetirementSink(
      std::make_shared<const std::function<void()>>([&] { ++notifications; }));
  const auto cleanup = std::make_exception_ptr(std::runtime_error("receiver-last binding failure"));
  if (fail_release)
    backend->FailDeviceBinding(1, cleanup);
  completion->Complete();
  CHECK_FALSE(completion->pending());
  CHECK_FALSE(observation.TakeResult().complete);
  completion.reset();
  CHECK(notifications.load() != 0U);
  // CLEANUP-IGNORE: Independent workspace and presentation tests exercise FinishRetirement before different custody, notification and failure assertions.
  const auto settled = retirement.custody.FinishRetirement();
  CHECK(settled.completion_reached == !fail_release);
  CHECK(gpu_test::ContainsImageFailure(settled.failure, cleanup) == fail_release);
  const auto result = observation.TakeResult();
  CHECK(result.complete);
  CHECK_FALSE(result.claimed);
  retirement.custody.SetRetirementSink({});
}

TEST_CASE(
    "Native pending allocation release wakes retirement without treating a wake as completion",
    "[presentation][workspace]") {
  // CLEANUP-IGNORE: These fixture aliases and observation call precede separate presentation fault paths.
  gpu_test::WorkspaceTestFixture resources;
  auto& backend = resources.backend;
  auto& attempt = resources.workspace;
  auto observation = attempt->ObserveRetirement();
  support::ScopedTempDir temporary{"mmltk-native-pending-retirement"};
  auto writer = test_support::NativePresentationWriterTestAccess::Create(
      gpu::DeviceContext(0, backend), {.import_socket = temporary / "import.sock"}, attempt);
  test_support::NativePresentationWriterTestAccess::RetireSource(*writer);
  CHECK_FALSE(observation.TakeResult().complete);
  // An unrelated writer wake cannot discharge the executing attempt's custody.
  test_support::NativePresentationWriterTestAccess::RetireSource(*writer);
  CHECK_FALSE(observation.TakeResult().complete);
  const auto cleanup = std::make_exception_ptr(std::runtime_error("pending allocation cleanup"));
  backend->FailDeviceBinding(1, cleanup);
  attempt.reset();
  std::exception_ptr failure;
  try {
    test_support::NativePresentationWriterTestAccess::RetireSource(*writer);
  } catch (...) {
    failure = std::current_exception();
  }
  CHECK(gpu_test::ContainsImageFailure(failure, cleanup));
  CHECK(observation.TakeResult().complete);
  CHECK(writer->BrowserPeerLost() == PresentationNativeWriter::Retirement::Released);
}

TEST_CASE(
    "Native terminal retirement observes independently completing detached allocation cleanup",
    "[presentation][workspace]") {
  gpu_test::WorkspaceTestFixture resources;
  auto& backend = resources.backend;
  auto& attempt = resources.workspace;
  auto observation = attempt->ObserveRetirement();
  std::promise<void> releasing;
  VisualDiagnosticSink diagnostics{
    .context = &releasing, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      if (fact.operation == VisualDiagnosticOperation::PresentationSourceWorkspaceReleaseStarted)
        static_cast<std::promise<void>*>(context)->set_value();
    }};
  support::ScopedTempDir temporary{"mmltk-native-terminal-pending"};
  auto writer = test_support::NativePresentationWriterTestAccess::Create(
      gpu::DeviceContext(0, backend), {.import_socket = temporary / "import.sock"}, attempt,
      diagnostics);
  auto terminal = support::launch_async([&] { return writer->BrowserPeerLost(); });
  support::await_test_promise(releasing, "source release started");
  attempt.reset();
  REQUIRE(terminal.wait_for(2s) == std::future_status::ready);
  CHECK(terminal.get() == PresentationNativeWriter::Retirement::Released);
  CHECK(observation.TakeResult().complete);
}

TEST_CASE(
    "Queued workspace requests release expired and displaced destinations without parking "
    "allocation custody",
    "[presentation][workspace]") {
  auto [backend, captures] = VisualRuntimeFixture{.backend = gpu_test::ResetImageBackend()};
  std::promise<void> entered;
  std::promise<void> release;
  auto gate = release.get_future().share();
  std::atomic<unsigned> failures{0U};
  detail::VisualRuntimeOwner owner{test_live_runtime_factory(backend, captures),
                                   [&](std::exception_ptr) { ++failures; }};
  auto settle = settle_visual_on_exit(owner, release);
  REQUIRE(owner.SubmitOrdered([&](auto&, std::stop_token) {
    entered.set_value();
    gate.wait();
    return detail::VisualRuntimeOwner::Notification{};
  }));
  support::await_test_promise(entered, "queued workspace gate");
  auto workspace = gpu_test::ImageWorkspaceTestAccess::Create(
      backend, gpu_test::ImageWorkspaceTestAccess::Layout());
  auto observation = workspace->ObserveRetirement();
  std::atomic<unsigned> displaced{0U};
  std::promise<void> expired;
  owner.RequestWorkspace(
      {.detach_only = true, .destination = workspace, .ready = [&] { ++displaced; }});
  owner.RequestWorkspace(
      {.detach_only = true, .destination = workspace, .ready = [&] { expired.set_value(); }});
  CHECK(displaced.load() == 1U);
  workspace.reset();
  CHECK(observation.TakeResult().complete);
  release.set_value();
  support::await_test_promise(expired, "expired workspace completion");
  owner.StopAndWait();
  std::atomic<unsigned> rejected{0U};
  auto rejected_workspace = gpu_test::ImageWorkspaceTestAccess::Create(
      backend, gpu_test::ImageWorkspaceTestAccess::Layout());
  owner.RequestWorkspace(
      {.detach_only = true, .destination = rejected_workspace, .ready = [&] { ++rejected; }});
  CHECK(rejected.load() == 1U);
  CHECK(failures.load() == 0U);
}

TEST_CASE("Workspace retries cancellation and worker failure settle their ready response",
          "[presentation][workspace]") {
  const unsigned outcome = GENERATE(0U, 1U, 2U);
  auto backend = gpu_test::ResetImageBackend();
  const auto injected = std::make_exception_ptr(std::runtime_error("workspace finalizer failure"));
  std::promise<void> failed;
  std::exception_ptr failure;
  detail::VisualRuntimeOwner owner{
    [=](auto revisions) {
      return std::make_unique<gpu::SystemImageRuntime>(
          gpu::SystemImageRuntimeConfig{.device = 0,
                                        .backend = backend,
                                        .workspace_finalize =
                                            [=](auto clean, auto, auto destination, auto, auto) {
                                              if (outcome == 2U)
                                                std::rethrow_exception(injected);
                                              gpu_test::CopyImagePlane(destination, clean);
                                            },
                                        .product_revisions = std::move(revisions)});
    },
    [&](std::exception_ptr value) {
      failure = value;
      failed.set_value();
    }};
  std::promise<void> published;
  REQUIRE(owner.SubmitOrdered([&](auto& runtime, std::stop_token) {
    runtime.Publish(4U, 3U, [](auto, auto, auto) {});
    return detail::VisualRuntimeOwner::Notification{[&] { published.set_value(); }};
  }));
  support::await_test_promise(published, "workspace source publication");
  // CLEANUP-IGNORE: Workspace creation already uses the shared admission factory; each test retains its own retirement observation for distinct lifetime checks.
  auto workspace = gpu_test::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, gpu_test::ImageWorkspaceTestAccess::Layout(0));
  auto observation = workspace->ObserveRetirement();
  auto raw = outcome == 2U ? gpu::BorrowedImageProductReadView{} : owner.Borrow();
  const auto source = owner.ObserveWorkspace();
  std::atomic<unsigned> responses{0U};
  std::promise<void> ready;
  owner.RequestWorkspace({.product_owner = source.product_owner,
                          .product_revision = source.product_revision,
                          .destination = workspace,
                          .ready = [&] {
                            ++responses;
                            ready.set_value();
                          }});
  if (outcome != 2U) {
    std::promise<void> attempted;
    std::promise<void> resume;
    const auto resumed = resume.get_future().share();
    auto cleanup = support::ScopedTestCleanup{[&] { support::release_test_promise(resume); }};
    REQUIRE(owner.SubmitOrdered([&](auto&, std::stop_token) {
      attempted.set_value();
      resumed.wait();
      return detail::VisualRuntimeOwner::Notification{};
    }));
    support::await_test_promise(attempted, "workspace retry parked");
    CHECK(responses.load() == 0U);
    workspace.reset();
    CHECK(observation.TakeResult().complete);
    resume.set_value();
    if (outcome == 1U)
      owner.StopAndWait();
    raw = {};
  }
  support::await_test_promise(ready, "workspace request settled");
  if (outcome == 2U) {
    support::await_test_promise(failed, "workspace worker failure");
    CHECK(gpu_test::ContainsImageFailure(failure, injected));
  }
  owner.StopAndWait();
  CHECK(responses.load() == 1U);
}

TEST_CASE("Presentation control remains available during a native wait") {
  PresentationSourceFixture source;
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  writer_state->block_pump.store(true, std::memory_order_release);
  auto pump_entered = writer_state->pump_entered.get_future();
  PresentationSystem presentation{
    kDevice, test_presentation_writer_factory(source.backend(), writer_state), source.sources()};
  PresentationScenario scenario{presentation, writer_state};
  static_cast<void>(presentation.Select(source.identity()));
  support::await_test_future(pump_entered, "pump entered", 2s);
  auto admission_closed = support::launch_async([&presentation] { presentation.CloseAdmission(); });
  support::ScopedTestCleanup release_wait{[&] {
    try {
      writer_state->release_pump.set_value();
    } catch (...) {
    }
  }};
  CHECK(admission_closed.wait_for(2s) == std::future_status::ready);
  writer_state->release_pump.set_value();
  support::await_test_future(admission_closed, "released Presentation admission close");
  presentation.BrowserPeerLost();
  CHECK(presentation.Shutdown() == PresentationShutdownResult::Stopped);
}

TEST_CASE("Presentation release failure publishes once and still stops") {
  PresentationSourceFixture source;
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  writer_state->terminal_retirement.store(PresentationNativeWriter::Retirement::ReleasedWithFailure,
                                          std::memory_order_release);
  // CLEANUP-IGNORE: The failure-presentation factory and lifetime guard are shared; release failure and worker-pump failure require separate source-selection histories.
  PresentationFailureProbe failures;
  auto presentation = make_failure_presentation(source, writer_state, failures);
  PresentationScenario scenario{presentation, writer_state};
  static_cast<void>(presentation.Select(source.identity()));
  REQUIRE(failures.events().Wait([&] { return presentation.snapshot().completed.valid(); }));
  presentation.CloseAdmission();
  presentation.BrowserPeerLost();
  presentation.BrowserPeerLost();
  check_graphics_withdrawal(
      presentation, [&] { CHECK(presentation.Shutdown() == PresentationShutdownResult::Stopped); });
  CHECK(presentation.stopped());
  CHECK(failures.failures() == 1U);
  writer_state->CheckRetired();
}

TEST_CASE("Presentation retains an unprovable native source read through terminal shutdown") {
  PresentationSourceFixture source;
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  using Retirement = PresentationNativeWriter::Retirement;
  const auto outcome = GENERATE(Retirement::RetainedBrowserRead, Retirement::UnsafeFailure);
  writer_state->terminal_retirement.store(outcome, std::memory_order_release);
  PresentationFailureProbe failures;
  {
    auto presentation = make_failure_presentation(source, writer_state, failures);
    PresentationScenario scenario{presentation, writer_state};
    CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
    CHECK(failures.failures() == (outcome == Retirement::UnsafeFailure ? 1U : 0U));
    CHECK(writer_state->terminal_custody_notifications.load(std::memory_order_acquire) ==
          (outcome == Retirement::RetainedBrowserRead ? 1U : 0U));
    CHECK(writer_state->browser_terminals.load(std::memory_order_acquire) == 1U);
    CHECK(writer_state->retirements.load(std::memory_order_acquire) == 0U);
  }
  CHECK(writer_state->retirements.load(std::memory_order_acquire) == 0U);
}

TEST_CASE("Presentation worker failure rejects later direct selection") {
  PresentationSourceFixture source;
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  const bool active_session = GENERATE(false, true);
  writer_state->fail_pump.store(!active_session, std::memory_order_release);
  // CLEANUP-IGNORE: The failure-presentation factory and lifetime guard are shared; release failure and worker-pump failure require separate source-selection histories.
  PresentationFailureProbe failures;
  auto presentation = make_failure_presentation(source, writer_state, failures);
  PresentationScenario scenario{presentation, writer_state};
  if (active_session) {
    publish_first_presentation(presentation, source, *writer_state, failures.events());
    check_graphics_withdrawal(presentation, [&] {
      writer_state->fail_pump = true;
      writer_state->SignalReadiness();
    });
  } else {
    static_cast<void>(presentation.Select(source.identity()));
  }
  REQUIRE(failures.events().Wait([&] { return failures.failures() == 1U; }));
  CHECK(writer_state->browser_terminals.load(std::memory_order_acquire) == 0U);
  CHECK(writer_state->retirements.load(std::memory_order_acquire) == 0U);
  CHECK_THROWS_AS(presentation.Select(source.identity()), contracts::FailedError);
  CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
  writer_state->CheckRetired();
}
}  // namespace
}  // namespace mmltk::controller

namespace {
TEST_CASE("test_direct_presentation_descriptor", "[browser_runtime][direct][presentation]") {
  const mmltk::controller::PresentationPublication publication{
    .capability =
        {
          .surface_high = 4U,
          .surface_low = 5U,
          .extent = {1'200U, 800U},
          .generation = 2U,
          .condition = mmltk::controller::PresentationCapabilityCondition::Ready,
        },
    .timeline_ready = 3U,
    .presentation_revision = 4U,
  };
  CHECK(publication.valid());
}
}  // namespace
