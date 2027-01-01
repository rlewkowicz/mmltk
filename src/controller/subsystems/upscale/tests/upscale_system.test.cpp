#include "test_support/image_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "controller/subsystems/validate/detail/validation_samples.h"
#include "frameworks/serialization/reflected_cbor.h"
#include <algorithm>
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "support/upscale_system_fixture.h"
#include "controller/subsystems/explore/tests/support/explore_system_fixture.h"
#include "controller/presentation/tests/support/presentation_writer_fixture.h"
#include "controller/presentation/tests/support/visual_system_fixture.h"
#include "controller/subsystems/upscale/upscale_system.h"
#include "controller/subsystems/explore/explore_system.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "frameworks/gpu/tests/fake_image_backend.h"
#include "backend/imaging/upscale/upscale_execution.h"
#include "backend/imaging/visual_geometry.h"
#include "common/system/runtime_paths.h"
#include "common/io/scoped_fd.h"
#include "controller/presentation/presentation_system.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/image/image_failure.h"
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <meta>
#include <optional>
#include <ranges>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <utility>
#include <variant>
#include <vector>

// CLEANUP-IGNORE: Namespace and using declarations provide test-local names; the fixture algorithms already have shared owners.
namespace mmltk::controller {
namespace {
namespace test = mmltk::testsupport;
namespace gpu = mmltk::frameworks::gpu;
using Stage = mmltk::backend::imaging::upscale::ImageUpscalerExecutionStage;
using namespace visual_test_support;
using mmltk::frameworks::gpu::test_support::FakeImageBackend;
using mmltk::frameworks::gpu::test_support::RuntimeFactory;
using mmltk::testsupport::TestNotification;
using namespace std::chrono_literals;

class ReferenceEnvironment final {
public:
  ReferenceEnvironment() {
    if (const auto* value = std::getenv("MMLTK_UPSCALE_ONNX_REFERENCE"))
      prior = value;
  }

  explicit ReferenceEnvironment(bool reference) : ReferenceEnvironment() { Set(reference); }

  ~ReferenceEnvironment() {
    if (prior)
      static_cast<void>(::setenv("MMLTK_UPSCALE_ONNX_REFERENCE", prior->c_str(), 1));
    else
      static_cast<void>(::unsetenv("MMLTK_UPSCALE_ONNX_REFERENCE"));
  }

  ReferenceEnvironment(const ReferenceEnvironment&) = delete;
  ReferenceEnvironment& operator=(const ReferenceEnvironment&) = delete;

  void Set(bool reference) {
    REQUIRE(::setenv("MMLTK_UPSCALE_ONNX_REFERENCE", reference ? "1" : "0", 1) == 0);
  }

private:
  std::optional<std::string> prior;
};

class FailingUpscaleAlgorithm final : public TestUpscalePreparation {
public:
  void Semantics(gpu::ImagePlaneView, const gpu::ImagePlaneView target, std::uintptr_t) override {
    if (target.valid())
      Fill(target, 0U);
  }

  explicit FailingUpscaleAlgorithm(std::shared_ptr<std::atomic_uint32_t> runs,
                                   const bool physical = false)
      : runs_(std::move(runs)), physical_(physical) {}

  void Warm() override {}

  void Run(UpscaleKernel, gpu::ImagePlaneView, const gpu::ImagePlaneView target, std::uintptr_t,
           const std::function<bool()>&, UpscalePurpose = UpscalePurpose::Normal) override {
    if (runs_->fetch_add(1U, std::memory_order_acq_rel) == 1U) {
      if (physical_)
        throw gpu::ImageStreamExecutionFailure(std::make_exception_ptr(
            gpu::CudaError(cudaErrorIllegalAddress, "injected shared execution failure")));
      throw std::runtime_error("deterministic Upscale failure");
    }
    Fill(target, 1U);
  }

private:
  std::shared_ptr<std::atomic_uint32_t> runs_;
  bool physical_ = false;
};

struct UpscaleActivationProbe final {
  std::atomic<std::size_t> warms{0U};
  std::atomic<std::size_t> runs{0U};
  std::atomic<std::size_t> fallback_activations{0U};
  std::array<std::atomic_uint32_t, 3U> warm_runs{};
  std::array<std::atomic_uint32_t, 3U> warm_widths{};
  std::array<std::atomic_uint32_t, 3U> warm_heights{};
  std::atomic_bool warm_geometry_valid{true};
  std::array<std::atomic_bool, 3U> ready{};
  std::atomic_bool fail_warm{false};
  std::atomic_bool hold_warm{false};
  std::promise<void> warm_entered;
  std::promise<void> warm_release;
  // CLEANUP-IGNORE: This shared future is activation-gate custody, not shell wiring state.
  std::shared_future<void> warm_released = warm_release.get_future().share();
  // CLEANUP-IGNORE: First-warm completion is a separate one-shot activation observation.
  std::promise<void> first_warm_completed;
};

class ActivationUpscaleAlgorithm final : public TestUpscalePreparation {
public:
  void Semantics(gpu::ImagePlaneView, const gpu::ImagePlaneView target, std::uintptr_t) override {
    if (target.valid())
      Fill(target, 0U);
  }

  explicit ActivationUpscaleAlgorithm(std::shared_ptr<UpscaleActivationProbe> probe)
      : probe_(std::move(probe)) {}

  void Warm() override {
    const auto call = probe_->warms.fetch_add(1U, std::memory_order_acq_rel);
    if (call == 0U && probe_->hold_warm.load(std::memory_order_acquire)) {
      probe_->warm_entered.set_value();
      probe_->warm_released.wait();
    }
    if (probe_->fail_warm.exchange(false, std::memory_order_acq_rel))
      throw std::runtime_error("deterministic Upscale warm failure");
    Activate();
    if (call == 0U)
      probe_->first_warm_completed.set_value();
  }

  void Run(UpscaleKernel kernel, const gpu::ImagePlaneView source, const gpu::ImagePlaneView target,
           std::uintptr_t, const std::function<bool()>&,
           UpscalePurpose purpose = UpscalePurpose::Normal) override {
    if (!probe_->ready[0U].load(std::memory_order_acquire)) {
      probe_->fallback_activations.fetch_add(1U, std::memory_order_acq_rel);
      Activate();
    }
    probe_->runs.fetch_add(1U, std::memory_order_acq_rel);
    if (purpose == UpscalePurpose::Warm) {
      const auto index = static_cast<std::size_t>(kernel);
      ++probe_->warm_runs[index];
      probe_->warm_widths[index] = source.descriptor.width;
      probe_->warm_heights[index] = source.descriptor.height;
      if (target.descriptor.width != source.descriptor.width * 4U ||
          target.descriptor.height != source.descriptor.height * 4U)
        probe_->warm_geometry_valid = false;
    }
    Fill(target, *reinterpret_cast<const std::uint8_t*>(source.data));
  }

private:
  void Activate() noexcept {
    for (auto& ready : probe_->ready)
      ready.store(true, std::memory_order_release);
  }

  std::shared_ptr<UpscaleActivationProbe> probe_;
};

struct UpscaleAdmissionRaceProbe final {
  std::atomic<std::uint8_t> received_value{0U};
  std::atomic<std::uint32_t> received_width{0U};
  std::atomic<std::uint32_t> received_height{0U};
};

class RacingUpscaleAlgorithm final : public TestUpscalePreparation {
public:
  void Semantics(gpu::ImagePlaneView, const gpu::ImagePlaneView target, std::uintptr_t) override {
    if (target.valid())
      Fill(target, 0U);
  }

  explicit RacingUpscaleAlgorithm(std::shared_ptr<UpscaleAdmissionRaceProbe> probe)
      : probe_(std::move(probe)) {}

  void Warm() override {}

  void Run(UpscaleKernel, const gpu::ImagePlaneView source, const gpu::ImagePlaneView target,
           std::uintptr_t, const std::function<bool()>&,
           UpscalePurpose = UpscalePurpose::Normal) override {
    const auto value = *reinterpret_cast<const std::uint8_t*>(source.data);
    probe_->received_value.store(value, std::memory_order_release);
    probe_->received_width.store(source.descriptor.width, std::memory_order_release);
    probe_->received_height.store(source.descriptor.height, std::memory_order_release);
    Fill(target, value);
  }

private:
  std::shared_ptr<UpscaleAdmissionRaceProbe> probe_;
};

struct UpscaleReleaseFailureProbe final {
  std::promise<void> warmed;
  std::atomic<std::size_t> releases{0U};
  std::atomic_bool destroyed{false};
};

class ReleaseFailingUpscaleAlgorithm final : public TestUpscalePreparation {
public:
  void Semantics(gpu::ImagePlaneView, const gpu::ImagePlaneView target, std::uintptr_t) override {
    if (target.valid())
      Fill(target, 0U);
  }

  explicit ReleaseFailingUpscaleAlgorithm(std::shared_ptr<UpscaleReleaseFailureProbe> probe)
      : probe_(std::move(probe)),
        failure_(
            std::make_exception_ptr(std::runtime_error("deterministic Upscale release failure"))) {}

  ~ReleaseFailingUpscaleAlgorithm() override {
    probe_->destroyed.store(true, std::memory_order_release);
  }

  void Warm() override { probe_->warmed.set_value(); }

  void Run(UpscaleKernel, gpu::ImagePlaneView, const gpu::ImagePlaneView target, std::uintptr_t,
           const std::function<bool()>&, UpscalePurpose = UpscalePurpose::Normal) override {
    Fill(target, 0U);
  }

  [[nodiscard]] Release ReleaseResources() noexcept override {
    probe_->releases.fetch_add(1U, std::memory_order_acq_rel);
    return {.all_released = false, .failure = failure_};
  }

private:
  std::shared_ptr<UpscaleReleaseFailureProbe> probe_;
  std::exception_ptr failure_;
};

[[nodiscard]] auto settle_upscale_on_exit(UpscaleSystem& upscale, std::promise<void>& release) {
  return test::ScopedTestCleanup{[&upscale, &release] {
    test::release_test_promise(release);
    upscale.Stop();
    upscale.Shutdown();
  }};
}

struct UpscaleInput final {
  std::shared_ptr<FakeImageBackend> backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source;
  std::shared_ptr<std::atomic<UpscaleKernel>> kernel =
      std::make_shared<std::atomic<UpscaleKernel>>(UpscaleKernel::Default);
  std::shared_ptr<std::atomic_uint32_t> runs = std::make_shared<std::atomic_uint32_t>(0U);

  explicit UpscaleInput(std::uint8_t value = 1U) : source(backend, {16U, 8U}, value) {}
};

struct UpscaleSourceFixture final {
  TestNotification events;
  UpscaleSystem upscale;

  UpscaleSourceFixture(MutableVisualSource& source, VisualRuntimeFactory runtime,
                       VisualDiagnosticSink diagnostics = {})
      : upscale{kDevice, std::move(runtime),
                [&source](const VisualFrame& frame) { return source.BorrowExact(frame); },
                events.sink(), diagnostics} {}
};

struct DefaultUpscaleFixture {
  UpscaleInput input;
  UpscaleSourceFixture output{
    input.source, TestUpscaleAlgorithm::CreateRuntime(input.backend, input.kernel, input.runs)};
};

TEST_CASE("Upscale owns and publishes its receiver image") {
  auto backend = std::make_shared<FakeImageBackend>();
  OpenedExplore opened_explore{backend, {32U, 32U}};
  auto& explore = opened_explore.system();
  TestNotification upscale_events;
  // CLEANUP-IGNORE: Upscale and Annotation are independently sealed receiver systems with different model factories,
  // intents, snapshots, and output invariants.
  auto selected_kernel = std::make_shared<std::atomic<UpscaleKernel>>(UpscaleKernel::Default);
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [selected_kernel] { return std::make_unique<TestUpscaleAlgorithm>(selected_kernel); }, 4U),
    borrow_exactly_from(explore), upscale_events.sink()};
  CHECK_FALSE(upscale.BorrowFrame().valid());
  const auto output =
      start_upscale_and_wait(upscale, upscale_events, {.source = explore.snapshot().frame}).frame;
  REQUIRE(upscale.BorrowFrame().valid());
  CHECK(output.extent.width == 128U);
  CHECK(output.extent.height == 128U);
  CHECK(selected_kernel->load(std::memory_order_acquire) == UpscaleKernel::Default);
  static_cast<void>(upscale.Start(test_upscale_request({
    .source = explore.snapshot().frame,
    .kernel = UpscaleKernel::ShiftLut,
  })));
  REQUIRE(upscale_events.Wait(
      [&] { return selected_kernel->load(std::memory_order_acquire) == UpscaleKernel::ShiftLut; }));
  static_cast<void>(upscale.Start(test_upscale_request({
    .source = explore.snapshot().frame,
    .kernel = UpscaleKernel::RealPlksr,
  })));
  REQUIRE(upscale_events.Wait([&] {
    return selected_kernel->load(std::memory_order_acquire) == UpscaleKernel::RealPlksr;
  }));
}

TEST_CASE("Upscale equal extent source changes replace actual receiver pixels") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto probe = std::make_shared<UpscaleExtentProbe>();
  MutableVisualSource source{backend, {16U, 8U}, 3U};
  auto [events, upscale] = UpscaleSourceFixture{
    source, RuntimeFactory(
                0, backend, gpu::ImageProductLayout::CleanAndSemantic,
                [probe] { return std::make_unique<ExtentUpscaleAlgorithm>(probe); }, 4U)};
  for (const auto value : {3U, 19U, 3U}) {
    source.Publish({16U, 8U}, static_cast<std::uint8_t>(value));
    const auto input = source.frame();
    const auto clears = backend->plane_clears.load();
    const auto selected = start_upscale_and_wait(upscale, events, {.source = input}, true);
    const auto observed = upscale.ObserveSource();
    CHECK(observed == UpscaleSystem::visual_source::Observe(selected));
    CHECK(observed.input == input);
    const auto output = upscale.BorrowDocument(selected.frame);
    REQUIRE(output.valid());
    const auto plane = output.pixels.plane(0U).plane();
    const auto* pixels = reinterpret_cast<const std::uint8_t*>(plane.data);
    CHECK(pixels[0] == value);
    CHECK(pixels[(plane.descriptor.height - 1U) * plane.descriptor.pitch_bytes +
                 plane.descriptor.row_bytes() - 1U] == value);
    CHECK(backend->plane_clears.load() == clears);
    const auto semantic = output.pixels.plane(1U).plane();
    for (std::uint32_t y = 0U; y < plane.descriptor.height; ++y)
      for (std::size_t x = 0U; x < plane.descriptor.row_bytes(); ++x) {
        REQUIRE(pixels[y * plane.descriptor.pitch_bytes + x] == value);
        REQUIRE(reinterpret_cast<const std::uint8_t*>(
                    semantic.data)[y * semantic.descriptor.pitch_bytes + x] == 0U);
      }
  }
}

TEST_CASE("Upscale complete fake writers replace poisoned retained planes", "[upscale]") {
  using namespace mmltk::frameworks::gpu;
  const auto method =
      GENERATE(UpscaleKernel::Default, UpscaleKernel::ShiftLut, UpscaleKernel::RealPlksr);
  const bool warm = GENERATE(false, true);
  auto backend = std::make_shared<FakeImageBackend>();
  backend->pitch_padding_bytes = 23U;
  auto kernel = std::make_shared<std::atomic<UpscaleKernel>>(UpscaleKernel::Default);
  auto runtime = TestUpscaleAlgorithm::CreateRuntime(
      backend, kernel, {})(std::make_shared<ImageProductRevisionSequence>());
  // CLEANUP-IGNORE: Each test starts work and inspects the model of its independently configured runtime before different input publications.
  runtime->BeginWork();
  auto* model = dynamic_cast<UpscaleAlgorithm*>(runtime->model());
  REQUIRE(model != nullptr);
  runtime->PublishInput(3U, 5U, [](auto clean, auto semantic, auto) {
    Fill(clean, 31U);
    Fill(semantic, 77U);
  });
  const auto input = runtime->BorrowInput();
  auto candidate = runtime->AcquireOutput();
  const auto clears = backend->plane_clears.load();
  runtime->PublishRetained(candidate, 12U, 20U, [&](auto clean, auto semantic, auto stream) {
    Fill(clean, 0xD7U);
    Fill(semantic, 0xA9U);
    model->Run(method, input.plane(0U).plane(), clean, stream, {},
               warm ? UpscalePurpose::Warm : UpscalePurpose::Normal);
    model->Semantics(warm ? ImagePlaneView{} : input.plane(1U).plane(), semantic, stream);
  });
  const auto product = runtime->CommitOutput(std::move(candidate));
  const auto read = test::require_borrowed_image(product);
  for (std::size_t index = 0U; index < 2U; ++index) {
    const auto plane = read.plane(index).plane();
    const auto expected = index == 0U ? static_cast<std::uint8_t>(method) + 1U : warm ? 0U : 77U;
    for (std::uint32_t y = 0U; y < plane.descriptor.height; ++y)
      for (std::size_t byte = 0U; byte < plane.descriptor.row_bytes(); ++byte)
        REQUIRE(reinterpret_cast<const std::uint8_t*>(
                    plane.data)[y * plane.descriptor.pitch_bytes + byte] == expected);
  }
  CHECK(backend->plane_clears.load() == clears);
}

TEST_CASE_METHOD(DefaultUpscaleFixture,
                 "Upscale restored geometry belongs to the selected method and exact source") {
  auto& [events, upscale] = output;
  auto frame = input.source.frame();
  frame.source_extent = {32, 32};
  frame.resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
  const auto show = [&](UpscaleKernel method,
                        std::source_location caller = std::source_location::current()) {
    const auto request = test_upscale_request({frame, method});
    static_cast<void>(upscale.Start(request));
    return await_visual_snapshot(
        upscale, events,
        [&](const auto& view) {
          return view.ready && !view.busy && view.kernel == method && view.input == frame;
        },
        2s, {}, caller);
  };
  const auto first = show(UpscaleKernel::Default);
  CHECK(first.prepared_extent == VisualExtent{16, 16});
  CHECK(first.prepared_content == VisualRegion{0, 0, 16, 16});
  CHECK(first.frame.extent == VisualExtent{64, 64});
  CHECK(first.frame.content == VisualRegion{0, 0, 64, 64});
  const auto second = show(UpscaleKernel::ShiftLut);
  CHECK(second.methods[0].available);
  CHECK(second.methods[1].available);
  const auto restored = show(UpscaleKernel::Default);
  CHECK(restored.frame == first.frame);
  CHECK(restored.prepared_content == first.prepared_content);
  CHECK(restored.prepared_extent == first.prepared_extent);
  CHECK(input.runs->load() == 2);
  frame.resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Letterbox;
  const auto letterbox = show(UpscaleKernel::Default);
  CHECK(letterbox.prepared_extent == VisualExtent{16, 8});
  CHECK(letterbox.frame.extent == VisualExtent{64, 32});
  CHECK_FALSE(letterbox.methods[1].available);
  CHECK(input.runs->load() == 3);
}

TEST_CASE("Upscale exact repeats avoid copying and method switches preserve completed pixels") {
  auto [backend, source, kernel, runs] = UpscaleInput{3U};
  auto semantics = std::make_shared<std::atomic_uint32_t>(0U);
  std::atomic_uint32_t copies{0U};
  const VisualDiagnosticSink diagnostics{
    .context = &copies, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      if (fact.operation == VisualDiagnosticOperation::CopyCompleted)
        static_cast<std::atomic_uint32_t*>(context)->fetch_add(1U);
    }};
  auto [events, upscale] = UpscaleSourceFixture{
    source, TestUpscaleAlgorithm::CreateRuntime(backend, kernel, runs, semantics), diagnostics};
  for (const auto selected : {UpscaleKernel::Default, UpscaleKernel::ShiftLut,
                              UpscaleKernel::RealPlksr, UpscaleKernel::Default}) {
    const auto request = test_upscale_request({.source = source.frame(), .kernel = selected});
    static_cast<void>(upscale.Start(request));
    const auto completed = await_visual_snapshot(upscale, events, [&](const auto& state) {
                             return state.ready && state.kernel == selected;
                           }).frame;
    CHECK(upscale.ObserveWorkspace().product_revision == completed.revision);
    const auto copied = copies.load();
    const auto inferred = runs->load();
    {
      const auto output = upscale.BorrowDocument(completed);
      REQUIRE(output.valid());
      CHECK(*reinterpret_cast<const std::uint8_t*>(output.pixels.plane(0U).plane().data) ==
            static_cast<std::uint8_t>(selected) + 1U);
    }
    const auto semantic_runs = semantics->load();
    const auto allocation = upscale.BorrowDocument(completed).pixels.plane(0U).plane().allocation;
    for (unsigned repeat = 0; repeat != 4U; ++repeat) {
      const auto repeated = request;
      const auto selected_result = upscale.Start(repeated);
      CHECK(selected_result.ready);
      CHECK(selected_result.frame == completed);
      CHECK(selected_result.methods[static_cast<std::size_t>(selected)].completed == repeated);
      CHECK(upscale.BorrowDocument(completed).pixels.plane(0U).plane().allocation == allocation);
      CHECK(copies.load() == copied);
      CHECK(runs->load() == inferred);
      CHECK(semantics->load() == semantic_runs);
    }
  }
  CHECK(runs->load() == 3U);
  const auto retained = upscale.snapshot().frame;
  upscale.Stop();
  CHECK_FALSE(upscale.snapshot().ready);
  CHECK(upscale.BorrowDocument(retained).valid());
  const auto previous = source.frame();
  source.Publish(previous.extent, 19U);
  static_cast<void>(upscale.Start(test_upscale_request({.source = source.frame()})));
  await_visual_snapshot(upscale, events, [&](const auto& state) {
    return state.ready && state.input == source.frame();
  });
  CHECK(runs->load() == 4U);
  auto cropped = source.frame();
  cropped.content = {1U, 1U, 4U, 3U};
  cropped.source_extent = {4000U, 2000U};
  const auto result = start_upscale_and_wait(upscale, events, {.source = cropped}, true);
  CHECK(runs->load() == 5U);
  CHECK(result.frame.source_extent == cropped.source_extent);
}

auto paired_upscale_source(const UpscaleSystem& upscale,
                           const VisualSourceObservation& observation) {
  std::shared_ptr<const mmltk::frameworks::serialization::wire::Value> source;
  const bool visited = upscale.VisitImageMetadata(
      observation, [&](const UpscaleImageMetadata& product, const auto& embedded) {
        CHECK(product.frame == observation.frame);
        CHECK(product.input == observation.input);
        source = embedded;
        return true;
      });
  REQUIRE(visited);
  REQUIRE(source);
  return source;
}

TEST_CASE("Validation clean identity reuses native Upscale while replacing paired semantics",
          "[controller][gpu][validation][upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  namespace rfdetr = mmltk::backend::models::rfdetr;
  TestNotification source_events, output_events;
  detail::ValidationSamples samples({.device = 0, .maximum_width = 512U, .maximum_height = 576U},
                                    source_events.sink());
  const auto catalog = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
      std::vector<std::string>{"truth"});
  auto pixels = std::make_shared<std::array<std::uint8_t, 8U * 8U * 3U>>();
  const mmltk::backend::ml::runtime::AnalysisAnnotationStorage annotations{.class_catalog =
                                                                               catalog};
  const std::array truth{rfdetr::Prediction{.class_reference = 0, .bbox_xyxy = {2, 2, 5, 5}}};
  const std::array<std::uint32_t, 1U> indices{3U};
  samples.Begin(1U, indices);
  const rfdetr::PredictionRecord record{.dataset_index = 3U};
  samples.Capture(
      1U, {record,
           {.width = 8U, .height = 8U, .device = 0, .rgb8 = pixels->data(), .custody = pixels},
           annotations,
           truth});
  samples.Settle(1U, true);
  REQUIRE(source_events.Wait([&] { return samples.snapshot().sample_available[0]; }, 20s));
  samples.Select({1U, 3U});
  const auto initial = await_visual_snapshot(
      samples, source_events, [](const auto& state) { return state.detail; }, 20s);
  REQUIRE(initial.frame.clean_revision != 0U);
  REQUIRE(initial.frame.content == VisualRegion{0U, 0U, 8U, 8U});
  std::atomic_uint32_t runs = 0U;
  UpscaleSystem upscale{
    kDevice,
    make_native_upscale_runtime_factory(kDevice,
                                        [&](Stage stage) {
                                          if (stage == Stage::BasicLaunchAdmitted)
                                            ++runs;
                                        }),
    [&samples](const VisualFrame& frame) { return samples.BorrowDocument(frame); },
    output_events.sink()};
  static_cast<void>(upscale.Start({.source = initial.frame, .document = initial.document}));
  const auto output =
      await_visual_snapshot(
          upscale, output_events, [](const auto& state) { return state.ready; }, 120s)
          .frame;
  const auto clean_launches = runs.load();
  REQUIRE(clean_launches > 0U);
  const auto check_metadata = [&](const auto& actual, const auto& frame) {
    REQUIRE(actual);
    const auto expected =
        mmltk::frameworks::serialization::reflected_transport_value(*samples.ImageSnapshot(frame));
    REQUIRE(expected);
    CHECK(*actual == *expected);
    return expected;
  };
  const auto original_metadata = paired_upscale_source(upscale, upscale.ObserveSource());
  const auto expected_initial = check_metadata(original_metadata, initial.frame);
  samples.SetDisplay({0.437F});
  const auto confidence_frame =
      await_visual_snapshot(
          samples, source_events,
          [&](const auto& state) { return state.frame.revision != initial.frame.revision; }, 20s)
          .frame;
  CHECK(samples.ImageSnapshot(confidence_frame)->display.confidence_threshold == 0.437F);
  CHECK(visual_clean_content_identity(confidence_frame) ==
        visual_clean_content_identity(initial.frame));
  static_cast<void>(upscale.Start({.source = confidence_frame, .document = initial.document}));
  await_visual_snapshot(
      upscale, output_events,
      [&](const auto& state) { return state.ready && state.input == confidence_frame; }, 120s);
  CHECK(runs.load() == clean_launches);
  static_cast<void>(
      check_metadata(paired_upscale_source(upscale, upscale.ObserveSource()), confidence_frame));
  samples.SetOverlays({false, false, false, false});
  const auto changed = await_visual_snapshot(
      samples, source_events,
      [&](const auto& state) { return state.frame.revision != confidence_frame.revision; }, 20s);
  CHECK(visual_clean_content_identity(changed.frame) ==
        visual_clean_content_identity(initial.frame));
  static_cast<void>(upscale.Start({.source = changed.frame, .document = changed.document}));
  const auto settled = await_visual_snapshot(
      upscale, output_events,
      [&](const auto& state) { return state.ready && state.input == changed.frame; }, 120s);
  CHECK(runs.load() == clean_launches);
  CHECK(settled.frame.clean_revision == output.clean_revision);
  static_cast<void>(
      check_metadata(paired_upscale_source(upscale, upscale.ObserveSource()), changed.frame));
  CHECK(*original_metadata == *expected_initial);
  auto result = upscale.BorrowDocument(settled.frame);
  REQUIRE(result.valid());
  // The processing receiver owns these planes after Validation releases its sources.
  samples.Shutdown();
  const auto& semantic = result.pixels.plane(1U);
  semantic.context().Bind();
  const auto plane = semantic.plane();
  std::vector<std::uint8_t> rgba(plane.descriptor.width * plane.descriptor.height * 4U);
  MMLTK_REQUIRE_CUDA(
      gpu::test_support::read_runtime_plane(plane, std::as_writable_bytes(std::span{rgba})));
  CHECK(std::ranges::all_of(rgba, [](auto byte) { return byte == 0U; }));
}

TEST_CASE("Upscale semantic revisions reuse clean pixels and retain exact input provenance") {
  const auto source_kind =
      GENERATE(PresentationSourceKind::Explore, PresentationSourceKind::Validation);
  const auto displayed = [source_kind](VisualFrame frame) {
    frame.source.kind = source_kind;
    return frame;
  };
  auto [backend, source, kernel, runs] = UpscaleInput{3U};
  TestNotification events;
  UpscaleSystem upscale{
    kDevice, TestUpscaleAlgorithm::CreateRuntime(backend, kernel, runs),
    [&source, source_kind](const VisualFrame& frame) {
      if (frame.source.kind != source_kind)
        return VisualDocumentRead{};
      auto native = frame;
      native.source.kind = PresentationSourceKind::Explore;
      auto result = source.BorrowExact(native);
      result.image_metadata =
          std::make_shared<const mmltk::frameworks::serialization::wire::Value>(frame.revision);
      return result;
    },
    events.sink()};
  const auto initial = displayed(source.frame());
  const auto started = start_upscale_and_wait(upscale, events, {.source = initial});
  const auto completed = upscale.ObserveSource();
  const auto& completed_frame = completed.frame;
  const auto retained_metadata = paired_upscale_source(upscale, completed);
  CHECK(*retained_metadata == mmltk::frameworks::serialization::wire::Value(initial.revision));
  const auto clean_revision = completed_frame.clean_revision;
  const auto baseline = upscale.BorrowDocument(started.frame);
  REQUIRE(baseline.valid());
  backend->watched_copy_source.store(baseline.pixels.plane(1U).plane().data);
  CHECK(started.input == initial);
  source.SetSemantics(55U);
  const auto current = displayed(source.frame());
  REQUIRE(current.clean_revision == initial.clean_revision);
  REQUIRE(current.revision != initial.revision);
  const bool visited_completed = upscale.VisitImageMetadata(
      completed, [&](const UpscaleImageMetadata& pinned, const auto& embedded) {
        const auto reselected = upscale.Start(test_upscale_request({.source = initial}));
        CHECK(reselected.frame == completed_frame);
        CHECK(reselected.input != current);
        CHECK(pinned.input == initial);
        CHECK(embedded == retained_metadata);
        return true;
      });
  REQUIRE(visited_completed);
  const auto reselected = upscale.ObserveSource();
  REQUIRE(reselected.frame == completed_frame);
  REQUIRE(reselected.snapshot_revision > completed.snapshot_revision);
  const auto accepts = [](const UpscaleImageMetadata&, const auto&) {
    return true;
  };
  CHECK_FALSE(upscale.VisitImageMetadata(completed, accepts));
  CHECK(paired_upscale_source(upscale, reselected) == retained_metadata);
  auto wrong_base = reselected;
  wrong_base.input = current;
  CHECK_FALSE(upscale.VisitImageMetadata(wrong_base, accepts));
  const auto copies = backend->same_copies.load(std::memory_order_acquire);
  const auto updated = start_upscale_and_wait(upscale, events, {.source = current}, true).frame;
  CHECK(runs->load(std::memory_order_acquire) == 1U);
  const auto next_metadata = paired_upscale_source(upscale, upscale.ObserveSource());
  CHECK(*next_metadata == mmltk::frameworks::serialization::wire::Value(current.revision));
  CHECK(*retained_metadata == mmltk::frameworks::serialization::wire::Value(initial.revision));
  CHECK_FALSE(upscale.VisitImageMetadata(reselected, accepts));
  CHECK(updated.clean_revision == clean_revision);
  CHECK(backend->same_copies.load(std::memory_order_acquire) == copies + 2U);
  CHECK(backend->watched_source_copies.load() == 0U);
  CHECK(*reinterpret_cast<const std::uint8_t*>(baseline.pixels.plane(1U).plane().data) == 23U);
  const auto output = upscale.BorrowDocument(updated);
  REQUIRE(output.valid());
  REQUIRE(output.pixels.plane_count() == 2U);
  CHECK(*reinterpret_cast<const std::uint8_t*>(output.pixels.plane(0U).plane().data) == 1U);
  CHECK(*reinterpret_cast<const std::uint8_t*>(output.pixels.plane(1U).plane().data) == 55U);
  CHECK(output.document->scene.categories.size() == 1U);
  CHECK(output.document->facts().resource == test_document({}).document->facts().resource);
  CHECK(output.document->facts().meaning_identity !=
        test_document({}).document->facts().meaning_identity);
}

TEST_CASE(
    "Upscale cached selection cannot redirect an active candidate and all methods retain one "
    "input") {
  auto [backend, source, kernel, runs] = UpscaleInput{3U};
  const bool has_metadata = GENERATE(false, true);
  const auto base = has_metadata
                        ? std::make_shared<const mmltk::frameworks::serialization::wire::Value>(
                              source.frame().revision)
                        : nullptr;
  auto gate = std::make_shared<MutationCommitProbe>();
  auto entered = gate->committed.get_future();
  std::atomic_uint32_t borrows{0U};
  TestNotification events;
  DiagnosticCapture diagnostics;
  UpscaleSystem upscale{kDevice,
                        RuntimeFactory(
                            0, backend, gpu::ImageProductLayout::CleanAndSemantic,
                            [kernel, gate, runs] {
                              return std::make_unique<TestUpscaleAlgorithm>(kernel, gate, runs, 3U);
                            },
                            4U),
                        [&source, &borrows, base](const VisualFrame& frame) {
                          ++borrows;
                          auto input = source.BorrowExact(frame);
                          input.image_metadata = base;
                          return input;
                        },
                        events.sink(), diagnostics.sink()};
  auto settle_upscale = settle_upscale_on_exit(upscale, gate->release);
  std::array<VisualFrame, 2U> cached;
  for (const auto method : {UpscaleKernel::Default, UpscaleKernel::ShiftLut}) {
    static_cast<void>(upscale.Start(test_upscale_request({source.frame(), method})));
    cached[static_cast<std::size_t>(method)] =
        await_visual_snapshot(upscale, events, [](const auto& state) { return !state.busy; }).frame;
  }
  const auto copies = backend->same_copies.load();
  static_cast<void>(
      upscale.Start(test_upscale_request({source.frame(), UpscaleKernel::RealPlksr})));
  const bool running = entered.wait_for(2s) == std::future_status::ready;
  if (!running)
    gate->release.set_value();
  REQUIRE(running);
  const auto pending = upscale.snapshot();
  REQUIRE(pending.pending);
  const auto repeated = upscale.Start(*pending.pending);
  CHECK(repeated.busy);
  CHECK(repeated.pending == pending.pending);
  CHECK(repeated.revision == pending.revision);
  const auto selected =
      upscale.Start(test_upscale_request({source.frame(), UpscaleKernel::Default}));
  CHECK(selected.busy);
  CHECK(selected.pending->kernel == UpscaleKernel::RealPlksr);
  CHECK(selected.frame == cached[0U]);
  CHECK(selected.frame.revision < cached[1U].revision);
  const auto cached_observation = upscale.ObserveSource();
  CHECK(cached_observation == UpscaleSystem::visual_source::Observe(selected));
  CHECK(cached_observation.input == source.frame());
  const bool visited_cached = upscale.VisitImageMetadata(
      cached_observation, [&](const UpscaleImageMetadata& product, const auto& embedded) {
        CHECK(product.kernel == UpscaleKernel::Default);
        CHECK(product.frame == cached[0U]);
        CHECK(product.input == source.frame());
        CHECK(embedded == base);
        return true;
      });
  REQUIRE(visited_cached);
  CHECK(upscale.ObserveWorkspace().product_revision == selected.frame.revision);
  CHECK(diagnostics.reused_revision.load() == selected.frame.revision);
  CHECK(diagnostics.reused_meaning.load() == test_document({}).document->facts().meaning_identity);
  CHECK(diagnostics.reused_observation.load() == selected.revision);
  const auto read = upscale.BorrowDocument(selected.frame);
  REQUIRE(read.valid());
  CHECK(*reinterpret_cast<const std::uint8_t*>(read.pixels.plane(0U).plane().data) == 1U);
  gate->release.set_value();
  const auto settled =
      await_visual_snapshot(upscale, events, [](const auto& state) { return !state.busy; });
  CHECK(settled.frame == cached[0U]);
  CHECK(upscale.ObserveWorkspace().product_revision == cached[0U].revision);
  for (const auto& method : settled.methods)
    CHECK(method.available);
  CHECK(upscale.Start(test_upscale_request({source.frame(), UpscaleKernel::RealPlksr})).kernel ==
        UpscaleKernel::RealPlksr);
  CHECK(runs->load() == 3U);
  CHECK(borrows.load() == 1U);
  CHECK(backend->same_copies.load() == copies);
}

TEST_CASE(
    "Held output readers prevent obsolete foreground and warm work from preparing a candidate") {
  const bool preempt_warm = GENERATE(false, true);
  auto [backend, source, kernel, runs] = UpscaleInput{};

  struct Admissions {
    std::atomic_uint32_t started{0U}, completed{0U}, prepared{0U};
    std::promise<void> blocked, returned;
  } admissions;

  auto blocked = admissions.blocked.get_future();
  auto returned = admissions.returned.get_future();
  const VisualDiagnosticSink diagnostics{
    .context = &admissions, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      auto& probe = *static_cast<Admissions*>(context);
      if (fact.operation == VisualDiagnosticOperation::UpscaleOutputAdmissionStarted &&
          ++probe.started == 5U)
        probe.blocked.set_value();
      if (fact.operation == VisualDiagnosticOperation::UpscaleOutputAdmissionCompleted &&
          ++probe.completed == 5U)
        probe.returned.set_value();
      if (fact.operation == VisualDiagnosticOperation::UpscaleOutputAllocation)
        ++probe.prepared;
    }};
  std::atomic<gpu::SystemImageRuntime*> output_runtime{nullptr};
  const auto factory = TestUpscaleAlgorithm::CreateRuntime(backend, kernel, runs);
  auto [events, upscale] =
      UpscaleSourceFixture{source,
                           [&output_runtime, factory](auto revisions) {
                             auto runtime = factory(std::move(revisions));
                             output_runtime.store(runtime.get(), std::memory_order_release);
                             return runtime;
                           },
                           diagnostics};
  std::vector<gpu::BorrowedImageProductReadView> readers;
  for (std::uint8_t value = 1U; value <= 4U; ++value) {
    source.Publish({16U, 8U}, value);
    static_cast<void>(upscale.Start(test_upscale_request({.source = source.frame()})));
    await_visual_snapshot(upscale, events, [&](const auto& state) {
      return !state.busy && state.input == source.frame();
    });
    readers.push_back(upscale.BorrowFrame());
    REQUIRE(readers.back().valid());
  }
  auto* const runtime = output_runtime.load(std::memory_order_acquire);
  REQUIRE(runtime != nullptr);
  // Check custody before starting competing work: an active reservation
  // must not mask an incorrectly writable reader-owned slot.
  REQUIRE(readers.size() == 4U);
  gpu::SystemImageRuntime::CompletedOutput baseline;
  auto reservation =
      test::launch_async([&] { return runtime->TryAcquireOutput(baseline).valid(); });
  REQUIRE_FALSE(test::await_test_future(reservation, "four held Upscale readers"));
  if (preempt_warm)
    upscale.Warm({16U, 8U});
  else {
    source.Publish({16U, 8U}, 5U);
    static_cast<void>(upscale.Start(test_upscale_request({.source = source.frame()})));
  }
  test::await_test_future(blocked, "blocked", 2s);
  const auto copied = backend->same_copies.load();
  const auto allocated = backend->planes_allocated.load();
  const auto prepared = admissions.prepared.load();
  source.Publish({16U, 8U}, 6U);
  const auto latest =
      test_upscale_request({.source = source.frame(), .kernel = UpscaleKernel::ShiftLut});
  static_cast<void>(upscale.Start(latest));
  readers[0U] = {};
  test::await_test_future(returned, "returned", 2s);
  await_visual_snapshot(upscale, events, [&](const auto& state) {
    return !state.busy && state.kernel == latest.kernel && state.input == latest.source;
  });
  CHECK(runs->load() == 5U);
  CHECK(admissions.prepared.load() == prepared + 1U);
  CHECK(backend->same_copies.load() == copied + 2U);
  CHECK(backend->planes_allocated.load() == allocated);
  readers.clear();
  upscale.Stop();
}

TEST_CASE("Upscale publishes only the newest selected kernel after obsolete device work settles") {
  auto [backend, source, kernel, runs] = UpscaleInput{};
  auto gate = std::make_shared<MutationCommitProbe>();
  auto entered = gate->committed.get_future();
  std::atomic_uint32_t ready_publications{0U};
  TestNotification events;
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [kernel, gate, runs] { return std::make_unique<TestUpscaleAlgorithm>(kernel, gate, runs); },
        4U),
    [&source](const VisualFrame& frame) { return source.BorrowExact(frame); },
    [&](UpscaleSystem::event_type event) {
      if (const auto* changed = std::get_if<UpscaleChanged>(&event);
          changed && changed->snapshot.ready)
        ready_publications.fetch_add(1U, std::memory_order_acq_rel);
      events.notify();
    }};
  auto settle_upscale = settle_upscale_on_exit(upscale, gate->release);
  static_cast<void>(upscale.Start(test_upscale_request({.source = source.frame()})));
  test::await_test_future(entered, "entered", 2s);
  static_cast<void>(upscale.Start(
      test_upscale_request({.source = source.frame(), .kernel = UpscaleKernel::ShiftLut})));
  static_cast<void>(upscale.Start(
      test_upscale_request({.source = source.frame(), .kernel = UpscaleKernel::RealPlksr})));
  CHECK_FALSE(upscale.snapshot().ready);
  gate->release.set_value();
  const auto published = await_visual_snapshot(upscale, events, [&](const auto& state) {
    return state.ready && ready_publications.load(std::memory_order_acquire) == 1U;
  });
  CHECK(published.kernel == UpscaleKernel::RealPlksr);
  CHECK(published.input == source.frame());
  CHECK(runs->load(std::memory_order_acquire) == 2U);
  CHECK(ready_publications.load(std::memory_order_acquire) == 1U);
}

TEST_CASE("Upscale Stop reaches active latest work after its receiver copy settles") {
  auto [backend, source, kernel, runs] = UpscaleInput{};

  struct CopyGate final {
    std::atomic_bool first{true};
    std::promise<void> copied;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
  } gate;

  const VisualDiagnosticSink diagnostics{
    .context = &gate, .write = [](void* context, VisualDiagnosticFact fact) noexcept {
      auto& current = *static_cast<CopyGate*>(context);
      if (fact.operation == VisualDiagnosticOperation::CopyCompleted &&
          current.first.exchange(false)) {
        current.copied.set_value();
        current.released.wait();
      }
    }};
  auto [events, upscale] = UpscaleSourceFixture{
    source, TestUpscaleAlgorithm::CreateRuntime(backend, kernel, runs), diagnostics};
  auto settle_upscale = settle_upscale_on_exit(upscale, gate.release);
  static_cast<void>(upscale.Start(test_upscale_request({.source = source.frame()})));
  REQUIRE_NOTHROW(test::await_test_promise(gate.copied, "gate.copied", 2s));
  upscale.Stop();
  CHECK_FALSE(upscale.snapshot().busy);
  CHECK_FALSE(upscale.snapshot().ready);
  gate.release.set_value();
  const auto restarted = start_upscale_and_wait(upscale, events, {.source = source.frame()});
  CHECK(runs->load(std::memory_order_acquire) == 1U);
  CHECK(restarted.input == source.frame());
}

TEST_CASE(
    "Superseded Upscale demand releases source custody without copying at both borrow windows") {
  const bool after_borrow = GENERATE(false, true);
  auto [backend, source, kernel, runs] = UpscaleInput{};

  struct Gate final {
    bool after = false;
    std::atomic_bool first{true};
    std::atomic_uint32_t borrows{0U};
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();

    void Await() {
      if (!first.exchange(false))
        return;
      entered.set_value();
      released.wait();
    }
  } gate;

  gate.after = after_borrow;
  const VisualDiagnosticSink diagnostics{
    .context = &gate, .write = [](void* context, const VisualDiagnosticFact fact) noexcept {
      auto& observed_gate = *static_cast<Gate*>(context);
      if (!observed_gate.after && fact.operation == VisualDiagnosticOperation::UpscaleWorkerStarted)
        observed_gate.Await();
    }};
  TestNotification events;
  UpscaleSystem upscale{kDevice, TestUpscaleAlgorithm::CreateRuntime(backend, kernel, runs),
                        [&source, &gate](const VisualFrame& frame) {
                          ++gate.borrows;
                          auto borrowed = source.BorrowExact(frame);
                          if (gate.after)
                            gate.Await();
                          return borrowed;
                        },
                        events.sink(), diagnostics};
  auto settle_upscale = settle_upscale_on_exit(upscale, gate.release);
  static_cast<void>(upscale.Start(test_upscale_request({source.frame(), UpscaleKernel::Default})));
  const auto entered = gate.entered.get_future().wait_for(2s);
  if (entered != std::future_status::ready)
    gate.release.set_value();
  REQUIRE(entered == std::future_status::ready);
  static_cast<void>(upscale.Start(test_upscale_request({source.frame(), UpscaleKernel::ShiftLut})));
  gate.release.set_value();
  const auto completed =
      await_visual_snapshot(upscale, events, [](const auto& state) { return state.ready; });
  CHECK(completed.kernel == UpscaleKernel::ShiftLut);
  CHECK(runs->load() == 1U);
  CHECK(gate.borrows.load() == (after_borrow ? 2U : 1U));
  CHECK(backend->same_copies.load() == 2U);
}

TEST_CASE("Upscale cached selection supersedes a different source while its exact borrow is held") {
  auto [backend, source, kernel, runs] = UpscaleInput{};
  const auto first = test_upscale_request({source.frame()});
  TestNotification events;
  std::promise<void> entered, release;
  auto blocked = entered.get_future();
  auto resumed = release.get_future();
  UpscaleSystem upscale{kDevice, TestUpscaleAlgorithm::CreateRuntime(backend, kernel, runs),
                        [&](const VisualFrame& frame) {
                          auto read = source.BorrowExact(frame);
                          if (frame != first.source) {
                            entered.set_value();
                            resumed.wait();
                          }
                          return read;
                        },
                        events.sink()};
  auto settle = settle_upscale_on_exit(upscale, release);
  const auto cached = start_upscale_and_wait(upscale, events, first).frame;
  source.Publish({12, 9}, 11);
  const auto copies = backend->same_copies.load();
  const auto replacement = test_upscale_request({source.frame(), UpscaleKernel::ShiftLut});
  static_cast<void>(upscale.Start(replacement));
  test::await_test_future(blocked, "replacement Upscale borrow", 2s);
  const auto selected = upscale.Start(first);
  CHECK_FALSE(selected.busy);
  CHECK_FALSE(selected.pending);
  CHECK(selected.frame == cached);
  CHECK(selected.input == first.source);
  CHECK(selected.methods[0].available);
  CHECK_FALSE(selected.methods[1].available);
  release.set_value();
  upscale.Shutdown();
  CHECK(runs->load() == 1U);
  CHECK(backend->same_copies.load() == copies);
  CHECK_FALSE(upscale.BorrowDocument(cached).valid());
}

TEST_CASE_METHOD(DefaultUpscaleFixture,
                 "Upscale completed and failed facts require exact immutable document meaning") {
  auto& [events, upscale] = output;
  const auto request = test_upscale_request({input.source.frame()});
  static_cast<void>(upscale.Start(request));
  REQUIRE(events.Wait([&] { return upscale.snapshot().ready; }));
  auto mismatched = request;
  mismatched.document.meaning_identity += 1U;
  static_cast<void>(upscale.Start(mismatched));
  const auto failed =
      await_visual_snapshot(upscale, events, [](const auto& state) { return !state.busy; });
  CHECK_FALSE(failed.methods[0U].available);
  CHECK(failed.methods[0U].failure == mismatched);
  CHECK(failed.methods[0U].warm);
  CHECK_FALSE(failed.methods[0U].initialization_failed);
  CHECK(failed.methods[0U].completed == request);
  static_cast<void>(upscale.Start(request));
  CHECK(upscale.snapshot().methods[0U].available);
  CHECK_FALSE(upscale.snapshot().methods[0U].failed);
  CHECK(input.runs->load() == 1U);
}

// CLEANUP-IGNORE: Warm idempotence and injected release-failure custody use distinct algorithms and lifecycle
// assertions.
TEST_CASE("Upscale warm activates every mode once and repeated ready signals are idempotent") {
  const VisualExtent extent{GENERATE(1U, 225U, 449U), 5U};
  auto backend = std::make_shared<FakeImageBackend>();
  auto activation = std::make_shared<UpscaleActivationProbe>();
  auto completed = activation->first_warm_completed.get_future();
  TestNotification events;
  UpscaleSystem upscale{
    {.device = 0, .maximum_width = 2048U, .maximum_height = 1024U},
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [activation] { return std::make_unique<ActivationUpscaleAlgorithm>(activation); }, 4U),
    [](const VisualFrame&) { return VisualDocumentRead{}; },
    events.sink()};
  upscale.Warm(extent);
  upscale.Warm(extent);
  test::await_test_future(completed, "completed", 2s);
  upscale.Warm(extent);
  REQUIRE(events.Wait([&] {
    return std::ranges::all_of(upscale.snapshot().methods,
                               [](const auto& method) { return method.warm; });
  }));
  CHECK(activation->warms.load(std::memory_order_acquire) == 1U);
  CHECK(activation->runs.load(std::memory_order_acquire) == 3U);
  CHECK(activation->warm_geometry_valid.load());
  for (std::size_t i = 0; i < activation->warm_runs.size(); ++i) {
    CHECK(activation->warm_runs[i].load() == 1U);
    CHECK(activation->warm_widths[i].load() == extent.width);
    CHECK(activation->warm_heights[i].load() == extent.height);
    CHECK(activation->ready[i].load());
  }
  CHECK_FALSE(upscale.snapshot().ready);
  CHECK_FALSE(upscale.BorrowFrame().valid());
  const VisualExtent replacement{extent.width, 3U};
  const auto warm_revision = upscale.snapshot().revision;
  upscale.Warm(replacement);
  REQUIRE(events.Wait([&] { return upscale.snapshot().revision >= warm_revision + 3U; }));
  CHECK(activation->runs.load() == 6U);
  CHECK(activation->warms.load() == 1U);
  for (std::size_t i = 0; i < activation->warm_runs.size(); ++i) {
    CHECK(activation->warm_runs[i].load() == 2U);
    CHECK(activation->warm_widths[i].load() == replacement.width);
    CHECK(activation->warm_heights[i].load() == replacement.height);
  }
}

TEST_CASE("Upscale CUDA tile replay preserves reference pixels and pitched receiver storage",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  ReferenceEnvironment environment;
  constexpr std::uint32_t width = 197U, height = 193U;
  SystemImageRuntime source{{.device = 0, .context_mode = DeviceContextMode::PrimaryInterop}};
  SystemImageRuntime readback{{.device = 0, .context_mode = DeviceContextMode::PrimaryInterop}};
  source.BeginWork();
  auto staging = PinnedHostBuffer::ForCurrentDevice();
  staging->ensure_bytes(width * height * 4U);
  auto* pixels = static_cast<std::uint8_t*>(staging->data());
  std::array<std::vector<std::uint8_t>, 6U> reference;
  for (const bool reference_run : {true, false}) {
    environment.Set(reference_run);
    std::size_t tensor_allocations = 0U;
    std::size_t model_constructions = 0U;
    auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
      if (stage == Stage::BuffersAllocated)
        ++tensor_allocations;
      if (stage == Stage::ContextCreated)
        ++model_constructions;
    })(std::make_shared<gpu::ImageProductRevisionSequence>());
    runtime->BeginWork();
    auto* model = dynamic_cast<UpscaleAlgorithm*>(runtime->model());
    REQUIRE(model != nullptr);
    CUdeviceptr previous_input = 0U;
    std::array<CUdeviceptr, 2U> output_slots{};
    std::size_t warm_tensors = 0U, warm_models = 0U;
    for (std::size_t iteration = 0U; iteration < (reference_run ? 6U : 12U); ++iteration) {
      const auto pattern = iteration % 2U;
      const auto method = static_cast<UpscaleKernel>((iteration / 2U) % 3U);
      CAPTURE(reference_run, iteration, method);
      for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
          const auto pixel = (static_cast<std::size_t>(y) * width + x) * 4U;
          pixels[pixel] = static_cast<std::uint8_t>((x * 7U + y * 3U + pattern * 73U) % 256U);
          pixels[pixel + 1U] = static_cast<std::uint8_t>((x ^ y) + pattern * 41U);
          pixels[pixel + 2U] = static_cast<std::uint8_t>((x * y + pattern * 109U) % 256U);
          pixels[pixel + 3U] = 255U;
        }
      }
      source.Publish(width, height, [&](const auto clean, const auto, const auto stream) {
        CUDA_MEMCPY2D upload{};
        upload.srcMemoryType = CU_MEMORYTYPE_HOST;
        upload.srcHost = pixels;
        upload.srcPitch = width * 4U;
        upload.dstMemoryType = CU_MEMORYTYPE_DEVICE;
        upload.dstDevice = clean.data;
        upload.dstPitch = clean.descriptor.pitch_bytes;
        upload.WidthInBytes = width * 4U;
        upload.Height = height;
        REQUIRE(cuMemcpy2DAsync(&upload, reinterpret_cast<CUstream>(stream)) == CUDA_SUCCESS);
      });
      const auto copied = runtime->CopyInputFrom(
          source.Borrow(),
          [model](const auto plane, const auto stream) { model->Semantics({}, plane, stream); });
      CHECK(copied[0U] == ImageCopyPath::SameDevice);
      const auto input = runtime->BorrowInput();
      REQUIRE(input.valid());
      const auto input_plane = input.plane(0U).plane();
      if (previous_input != 0U)
        CHECK(input_plane.data == previous_input);
      previous_input = input_plane.data;
      CHECK(input_plane.descriptor.pitch_bytes >= width * 4U);
      CHECK(input_plane.descriptor.pitch_bytes % 16U == 0U);
      runtime->Publish(
          width * 4U, height * 4U,
          [model, &input, method](const auto clean, const auto semantic, const auto stream) {
            model->Run(method, input.plane(0U).plane(), clean, stream);
            model->Semantics({}, semantic, stream);
          });
      // The receiver-copy boundary waits for producer completion before
      // this test-only readback. Product execution never reads through CPU memory.
      CHECK(readback.CopyFrom(runtime->Borrow())[0U] == ImageCopyPath::SameDevice);
      {
        const auto output = runtime->Borrow();
        const auto plane = output.plane(0U).plane();
        const auto slot = iteration % output_slots.size();
        if (output_slots[slot] != 0U)
          CHECK(plane.data == output_slots[slot]);
        output_slots[slot] = plane.data;
        if (output_slots[1U] != 0U)
          CHECK(output_slots[0U] != output_slots[1U]);
        CHECK(plane.descriptor.pitch_bytes % 16U == 0U);
      }
      const auto returned = readback.Borrow();
      const auto plane = returned.plane(0U).plane();
      std::vector<std::uint8_t> actual(static_cast<std::size_t>(width) * height * 64U);
      CUDA_MEMCPY2D download{};
      download.srcMemoryType = CU_MEMORYTYPE_DEVICE;
      download.srcDevice = plane.data;
      download.srcPitch = plane.descriptor.pitch_bytes;
      download.dstMemoryType = CU_MEMORYTYPE_HOST;
      download.dstHost = actual.data();
      download.dstPitch = width * 16U;
      download.WidthInBytes = width * 16U;
      download.Height = height * 4U;
      REQUIRE(cuMemcpy2D(&download) == CUDA_SUCCESS);
      if (iteration == 5U) {
        warm_tensors = tensor_allocations;
        warm_models = model_constructions;
      } else if (iteration > 5U) {
        CHECK(tensor_allocations == warm_tensors);
        CHECK(model_constructions == warm_models);
      }
      if (reference_run)
        reference[iteration] = std::move(actual);
      else
        CHECK(actual == reference[iteration % reference.size()]);
    }
    REQUIRE(runtime->Retire().safe_to_destroy);
  }
}

TEST_CASE("Native Upscale warm aggregate retires before model and primary context destruction") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  auto runtime = make_native_upscale_runtime_factory(kDevice)(
      std::make_shared<gpu::ImageProductRevisionSequence>());
  runtime->BeginWork();
  auto* const model = dynamic_cast<UpscaleAlgorithm*>(runtime->model());
  REQUIRE(model != nullptr);
  model->Warm();
  const auto retirement = runtime->Retire();
  CHECK(retirement.safe_to_destroy);
  CHECK_FALSE(retirement.failure);
  CHECK_FALSE(retirement.custody.valid());
  CHECK_NOTHROW(runtime.reset());
}

void run_native_upscale(gpu::SystemImageRuntime& runtime, UpscaleKernel kernel,
                        const std::function<bool()>& current = {},
                        UpscalePurpose purpose = UpscalePurpose::Normal,
                        VisualExtent extent = {8U, 8U}) {
  runtime.BeginWork();
  auto* model = dynamic_cast<UpscaleAlgorithm*>(runtime.model());
  REQUIRE(model != nullptr);
  const bool replace_input = [&] {
    const auto input = runtime.BorrowInput();
    return !input.valid() || input.plane(0U).plane().descriptor.width != extent.width ||
           input.plane(0U).plane().descriptor.height != extent.height;
  }();
  if (replace_input) {
    runtime.PublishInput(extent.width, extent.height,
                         [model](auto clean, auto semantic, auto stream) {
                           model->Semantics({}, clean, stream);
                           model->Semantics({}, semantic, stream);
                         });
  }
  const auto input = runtime.BorrowInput();
  auto candidate = runtime.AcquireOutput();
  runtime.PublishRetained(candidate, extent.width * 4U, extent.height * 4U,
                          [&](auto clean, auto semantic, auto stream) {
                            model->Run(kernel, input.plane(0U).plane(), clean, stream, current,
                                       purpose);
                            model->Semantics({}, semantic, stream);
                          });
  static_cast<void>(runtime.CommitOutput(std::move(candidate)));
}

void seed_native_upscale_cache() {
  auto seed = make_native_upscale_runtime_factory(kDevice)(
      std::make_shared<gpu::ImageProductRevisionSequence>());
  run_native_upscale(*seed, UpscaleKernel::RealPlksr);
  REQUIRE(seed->Retire().safe_to_destroy);
}

[[nodiscard]] std::array<std::vector<std::uint8_t>, 2U> native_upscale_pixels(
    gpu::SystemImageRuntime& runtime) {
  runtime.CompleteWork();
  const auto read = test::require_borrowed_image(runtime);
  std::array<std::vector<std::uint8_t>, 2U> pixels;
  for (std::size_t index = 0U; index < pixels.size(); ++index) {
    const auto plane = read.plane(index).plane();
    REQUIRE(plane.valid());
    pixels[index].resize(plane.descriptor.row_bytes() * plane.descriptor.height);
    MMLTK_REQUIRE_CUDA(gpu::test_support::read_runtime_plane(
        plane, std::as_writable_bytes(std::span{pixels[index]})));
  }
  return pixels;
}

TEST_CASE("Native warm purpose retains full extent and provider readiness with one tiled image",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const auto method =
      GENERATE(UpscaleKernel::Default, UpscaleKernel::ShiftLut, UpscaleKernel::RealPlksr);
  const VisualExtent extent{GENERATE(8U, 225U, 449U), 5U};
  const bool reference_run = GENERATE(false, true);
  ReferenceEnvironment environment{reference_run};
  std::array<unsigned, static_cast<std::size_t>(Stage::Count)> counts{};
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
    ++counts[static_cast<std::size_t>(stage)];
  })(std::make_shared<ImageProductRevisionSequence>());
  // CLEANUP-IGNORE: Warm readiness and warm cancellation each retain their runtime retirement guard through distinct subsequent operations.
  const auto retire = test::ScopedTestCleanup{[&] { CHECK(runtime->Retire().safe_to_destroy); }};
  run_native_upscale(*runtime, method, {}, UpscalePurpose::Warm, extent);
  const auto expected = native_upscale_pixels(*runtime);
  const auto count = [&](Stage stage) {
    return counts[static_cast<std::size_t>(stage)];
  };
  const auto* model = dynamic_cast<UpscaleAlgorithm*>(runtime->model());
  REQUIRE(model != nullptr);
  if (method == UpscaleKernel::Default) {
    CHECK(count(Stage::BasicLaunchAdmitted) == 2U);
    CHECK(count(Stage::TilePrepared) == 0U);
    CHECK_FALSE(model->GraphReplay(method));
  } else {
    const unsigned core = method == UpscaleKernel::ShiftLut ? 192U : 224U;
    const unsigned tiles = (extent.width + core - 1U) / core;
    CHECK(count(Stage::TilePrepared) == tiles);
    CHECK(count(Stage::TileInferred) == tiles);
    CHECK(count(Stage::TileStitched) == tiles);
    CHECK(model->GraphReplay(method) == (method == UpscaleKernel::RealPlksr || !reference_run));
    if (method == UpscaleKernel::ShiftLut) {
      CHECK(count(Stage::WarmSubmitted) == (reference_run ? tiles : std::max(3U, tiles)));
      CHECK(count(Stage::CompletionRecorded) == 1U);
    } else {
      CHECK(count(Stage::ContextCreated) == 2U);
      CHECK(count(Stage::ReplaySettled) == 2U);
      CHECK(count(Stage::CompletionRecorded) == std::min(2U, tiles));
    }
  }
  const auto warmed = counts;
  {
    const auto held = runtime->Borrow();
    REQUIRE(held.valid());
    const auto descriptor = held.plane(0U).plane().descriptor;
    CHECK(descriptor.width == extent.width * 4U);
    CHECK(descriptor.height == extent.height * 4U);
    // A normal call never adds readiness work and cannot overwrite a reader.
    run_native_upscale(*runtime, method, {}, UpscalePurpose::Normal, extent);
    CHECK(native_upscale_pixels(*runtime) == expected);
    CHECK(runtime->Borrow().plane(0U).plane().data != held.plane(0U).plane().data);
    CHECK(count(Stage::BuffersAllocated) ==
          warmed[static_cast<std::size_t>(Stage::BuffersAllocated)]);
    CHECK(count(Stage::ContextCreated) == warmed[static_cast<std::size_t>(Stage::ContextCreated)]);
    if (method == UpscaleKernel::ShiftLut) {
      const auto tiles = (extent.width + 191U) / 192U;
      CHECK(count(Stage::WarmSubmitted) - warmed[static_cast<std::size_t>(Stage::WarmSubmitted)] ==
            tiles);
    }
  }
}

TEST_CASE("Native warm cancellation joins touched tile lanes and retries resident buffers",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const auto method = GENERATE(UpscaleKernel::ShiftLut, UpscaleKernel::RealPlksr);
  const auto boundary = GENERATE(Stage::TilePrepared, Stage::TileInferred, Stage::TileStitched,
                                 Stage::CompletionRecorded);
  const unsigned occurrence = GENERATE(1U, 2U);
  if (method == UpscaleKernel::ShiftLut && boundary == Stage::CompletionRecorded &&
      occurrence == 2U)
    return;
  const VisualExtent extent{449U, 5U};
  bool armed = false, current = true;
  unsigned observed = 0U;
  std::array<unsigned, static_cast<std::size_t>(Stage::Count)> counts{};
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
    ++counts[static_cast<std::size_t>(stage)];
    if (armed && stage == boundary && ++observed == occurrence) {
      current = false;
      armed = false;
    }
  })(std::make_shared<ImageProductRevisionSequence>());
  // CLEANUP-IGNORE: Warm readiness and warm cancellation each retain their runtime retirement guard through distinct subsequent operations.
  const auto retire = test::ScopedTestCleanup{[&] { CHECK(runtime->Retire().safe_to_destroy); }};
  run_native_upscale(*runtime, method, {}, UpscalePurpose::Warm, extent);
  const auto expected = native_upscale_pixels(*runtime);
  const auto resident = counts;
  armed = true;
  CHECK_NOTHROW(
      run_native_upscale(*runtime, method, [&] { return current; }, UpscalePurpose::Warm, extent));
  CHECK_FALSE(armed);
  CHECK_FALSE(current);
  CHECK_NOTHROW(runtime->CompleteWork());
  current = true;
  run_native_upscale(*runtime, method, [&] { return current; }, UpscalePurpose::Warm, extent);
  CHECK(native_upscale_pixels(*runtime) == expected);
  for (const auto stage :
       {Stage::BuffersAllocated, Stage::ContextCreated, Stage::StreamCreated, Stage::EventCreated})
    CHECK(counts[static_cast<std::size_t>(stage)] == resident[static_cast<std::size_t>(stage)]);
}

TEST_CASE("ONNX ordinary inference leaves proactive readiness to an explicit warm request",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const bool reference_run = GENERATE(false, true);
  ReferenceEnvironment environment{reference_run};
  unsigned inferences = 0U, preparations = 0U, stitches = 0U;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
    if (stage == Stage::WarmSubmitted)
      ++inferences;
    if (stage == Stage::TilePrepared)
      ++preparations;
    if (stage == Stage::TileStitched)
      ++stitches;
  })(std::make_shared<ImageProductRevisionSequence>());
  const auto retire = test::ScopedTestCleanup{[&] { CHECK(runtime->Retire().safe_to_destroy); }};
  run_native_upscale(*runtime, UpscaleKernel::ShiftLut);
  const auto expected = native_upscale_pixels(*runtime);
  CHECK(inferences == 1U);
  CHECK_FALSE(
      dynamic_cast<UpscaleAlgorithm*>(runtime->model())->GraphReplay(UpscaleKernel::ShiftLut));
  run_native_upscale(*runtime, UpscaleKernel::ShiftLut, {}, UpscalePurpose::Warm);
  CHECK(native_upscale_pixels(*runtime) == expected);
  CHECK(inferences == (reference_run ? 2U : 3U));
  CHECK(preparations == 2U);
  CHECK(stitches == 2U);
  CHECK(dynamic_cast<UpscaleAlgorithm*>(runtime->model())->GraphReplay(UpscaleKernel::ShiftLut) ==
        !reference_run);
}

// CLEANUP-OFF: Test admission and scoped environment construction only; the shared environment behavior is owned by ReferenceEnvironment.
TEST_CASE(
    "ONNX first-capture fallback keeps warm execution to one image and disables readiness retries",
    "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  ReferenceEnvironment environment{false};
  // CLEANUP-ON
  bool reject = true;
  unsigned inferences = 0U, preparations = 0U, stitches = 0U, buffers = 0U, contexts = 0U;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
    if (stage == Stage::TilePrepared)
      ++preparations;
    if (stage == Stage::TileStitched)
      ++stitches;
    if (stage == Stage::BuffersAllocated)
      ++buffers;
    if (stage == Stage::ContextCreated)
      ++contexts;
    if (stage == Stage::WarmSubmitted) {
      ++inferences;
      if (std::exchange(reject, false))
        throw Ort::Exception("CUDA failure 900: injected first-capture restriction", ORT_FAIL);
    }
  })(std::make_shared<ImageProductRevisionSequence>());
  const auto retire = test::ScopedTestCleanup{[&] { CHECK(runtime->Retire().safe_to_destroy); }};
  run_native_upscale(*runtime, UpscaleKernel::ShiftLut, {}, UpscalePurpose::Warm);
  const auto expected = native_upscale_pixels(*runtime);
  CHECK_FALSE(reject);
  CHECK_FALSE(
      dynamic_cast<UpscaleAlgorithm*>(runtime->model())->GraphReplay(UpscaleKernel::ShiftLut));
  CHECK(inferences == 1U);
  CHECK(preparations == 1U);
  CHECK(stitches == 1U);
  const auto resident_buffers = buffers;
  run_native_upscale(*runtime, UpscaleKernel::ShiftLut, {}, UpscalePurpose::Warm);
  CHECK(native_upscale_pixels(*runtime) == expected);
  CHECK(inferences == 2U);
  CHECK(preparations == 2U);
  CHECK(stitches == 2U);
  CHECK(buffers == resident_buffers);
  CHECK(contexts == 1U);
  CHECK_FALSE(
      dynamic_cast<UpscaleAlgorithm*>(runtime->model())->GraphReplay(UpscaleKernel::ShiftLut));
}

TEST_CASE("ONNX warm readiness withdrawal settles its final bound tile before retry",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  ReferenceEnvironment environment{false};
  const unsigned occurrence = GENERATE(2U, 3U);
  bool current = true;
  unsigned inferences = 0U, preparations = 0U, stitches = 0U, contexts = 0U;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
    if (stage == Stage::TilePrepared)
      ++preparations;
    if (stage == Stage::TileStitched)
      ++stitches;
    if (stage == Stage::ContextCreated)
      ++contexts;
    if (stage == Stage::WarmSubmitted && ++inferences == occurrence)
      current = false;
  })(std::make_shared<ImageProductRevisionSequence>());
  const auto retire = test::ScopedTestCleanup{[&] { CHECK(runtime->Retire().safe_to_destroy); }};
  run_native_upscale(
      *runtime, UpscaleKernel::ShiftLut, [&] { return current; }, UpscalePurpose::Warm);
  CHECK_FALSE(current);
  CHECK(inferences == occurrence);
  CHECK(preparations == 1U);
  CHECK(stitches == 1U);
  CHECK_NOTHROW(runtime->CompleteWork());
  current = true;
  run_native_upscale(
      *runtime, UpscaleKernel::ShiftLut, [&] { return current; }, UpscalePurpose::Warm);
  CHECK_NOTHROW(runtime->CompleteWork());
  CHECK(contexts == 1U);
  CHECK(preparations == 2U);
  CHECK(stitches == 2U);
  CHECK(dynamic_cast<UpscaleAlgorithm*>(runtime->model())->GraphReplay(UpscaleKernel::ShiftLut));
}

class NativeUpscaleSource final {
public:
  NativeUpscaleSource()
      : runtime_({.device = 0,
                  .context_mode = gpu::DeviceContextMode::PrimaryInterop,
                  .output_layout = gpu::ImageProductLayout::CleanAndSemantic}) {
    runtime_.BeginWork();
    runtime_.Publish(8U, 8U, [](auto clean, auto semantic, auto stream) {
      for (auto plane : {clean, semantic})
        REQUIRE(cuMemsetD2D8Async(plane.data, plane.descriptor.pitch_bytes, 0, 32U, 8U,
                                  reinterpret_cast<CUstream>(stream)) == CUDA_SUCCESS);
    });
    frame = visual_frame({PresentationSourceKind::Explore, 1U}, {8U, 8U},
                         runtime_.OutputFacts().revision);
    frame.clean_revision = frame.revision;
  }

  VisualDocumentRead Borrow(const VisualFrame& requested) const {
    return test_document(borrow_matching_visual_product(requested, runtime_.Borrow()));
  }

  VisualFrame frame{};

private:
  gpu::SystemImageRuntime runtime_;
};

class NativeUpscaleFailureScenario final {
public:
  using Injection = std::function<void(Stage, std::atomic_bool&)>;

  explicit NativeUpscaleFailureScenario(Injection injection)
      : upscale{kDevice,
                make_native_upscale_runtime_factory(
                    kDevice, [this, injection = std::move(injection)](
                                 const Stage reached) { injection(reached, armed); }),
                [this](const VisualFrame& frame) { return source.Borrow(frame); },
                [this](UpscaleSystem::event_type event) {
                  if (auto* failure = std::get_if<UpscaleFailed>(&event))
                    failed.set_value(*failure);
                  events.notify();
                }} {}

  NativeUpscaleSource source;
  std::atomic_bool armed{true};
  std::promise<UpscaleFailed> failed;
  TestNotification events;
  UpscaleSystem upscale;
};

TEST_CASE(
    "Native Upscale cancellation settles admitted work without recording initialization failure",
    "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  const auto stage = GENERATE(Stage::InitializationAdmitted, Stage::ChecksumAdmitted,
                              Stage::BasicAllocationAdmitted, Stage::BasicLaunchAdmitted,
                              Stage::PreprocessAdmitted, Stage::TargetAdmitted, Stage::TilePrepared,
                              Stage::ContextCreated, Stage::WarmInputSubmitted, Stage::WarmSettled,
                              Stage::CaptureBegan, Stage::CaptureEnded, Stage::GraphInstantiated,
                              Stage::ReplaySettled, Stage::CacheLockAdmitted);
  const bool stop = GENERATE(false, true);
  const bool basic = stage == Stage::BasicAllocationAdmitted || stage == Stage::BasicLaunchAdmitted;
  const bool neural_warm = (stage >= Stage::WarmInputSubmitted && stage <= Stage::ReplaySettled) ||
                           stage == Stage::CacheLockAdmitted;
  const auto method = basic         ? UpscaleKernel::Default
                      : neural_warm ? UpscaleKernel::RealPlksr
                                    : UpscaleKernel::ShiftLut;
  CAPTURE(static_cast<std::uint32_t>(stage), stop, static_cast<std::uint32_t>(method));
  NativeUpscaleSource source;
  std::promise<void> admitted, release;
  auto released = release.get_future().share();
  std::atomic_bool armed{true};
  std::array<std::atomic_uint32_t, static_cast<std::size_t>(Stage::Count)> stages{};
  TestNotification events;
  UpscaleSystem upscale{
    kDevice,
    make_native_upscale_runtime_factory(kDevice,
                                        [&](Stage reached) {
                                          ++stages[static_cast<std::size_t>(reached)];
                                          if (reached == stage && armed.exchange(false)) {
                                            admitted.set_value();
                                            released.wait();
                                          }
                                        }),
    [&source](const VisualFrame& frame) { return source.Borrow(frame); }, events.sink()};
  auto settle_native = settle_upscale_on_exit(upscale, release);
  static_cast<void>(upscale.Start(test_upscale_request({source.frame, method})));
  REQUIRE_NOTHROW(test::await_test_promise(admitted, "native Upscale admitted boundary", 120s));
  if (stop)
    static_cast<void>(upscale.Stop());
  else
    static_cast<void>(upscale.Start(test_upscale_request(
        {source.frame,
         method == UpscaleKernel::Default ? UpscaleKernel::ShiftLut : UpscaleKernel::Default})));
  release.set_value();
  if (stop) {
    // A subsequent request is queued behind settlement, proving Stop did
    // not leave an activated owner or an incomplete capture behind.
    static_cast<void>(upscale.Start(test_upscale_request({source.frame, UpscaleKernel::Default})));
  }
  const auto settled = await_visual_snapshot(
      upscale, events, [&](const auto& state) { return state.ready && !state.busy; }, 120s);
  CHECK_FALSE(settled.methods[static_cast<std::size_t>(method)].initialization_failed);
  if (stage == Stage::ReplaySettled)
    CHECK(stages[static_cast<std::size_t>(Stage::ContextCreated)].load() == 1U);
}

TEST_CASE("Native CUDA failure scope reaches Upscale quarantine or isolated retry",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const auto status =
      GENERATE(cudaErrorDeviceUninitialized, cudaErrorContained, cudaErrorTensorMemoryLeak,
               cudaErrorSystemNotReady, cudaErrorMpsClientTerminated, cudaErrorExternalDevice,
               cudaErrorMemoryAllocation, cudaErrorInvalidValue, cudaErrorLaunchOutOfResources);
  NativeUpscaleFailureScenario scenario{[status](const Stage reached, std::atomic_bool& armed) {
    if (reached == Stage::ContextCreated && armed.exchange(false))
      throw CudaError(status, "injected native CUDA scope");
  }};
  start_upscale_and_wait(scenario.upscale, scenario.events, {scenario.source.frame});
  static_cast<void>(scenario.upscale.Start(
      test_upscale_request({scenario.source.frame, UpscaleKernel::ShiftLut})));
  auto failure = scenario.failed.get_future();
  const auto result = test::await_test_future(failure, "failure", 120s);
  CHECK((result.kind == UpscaleFailureKind::Physical) == cuda_shared_failure(status));
  if (cuda_shared_failure(status)) {
    CHECK_FALSE(result.snapshot.ready);
    CHECK_FALSE(scenario.upscale.BorrowFrame().valid());
    for (const auto& method : result.snapshot.methods)
      CHECK_FALSE(method.available);
  } else {
    CHECK(result.snapshot.ready);
    CHECK(result.snapshot.methods[0U].available);
    static_cast<void>(scenario.upscale.Start(
        test_upscale_request({scenario.source.frame, UpscaleKernel::ShiftLut})));
    const auto settled = await_visual_snapshot(
        scenario.upscale, scenario.events,
        [&](const auto& state) { return state.kernel == UpscaleKernel::ShiftLut && !state.busy; },
        120s);
    CHECK_FALSE(settled.methods[1U].initialization_failed);
  }
}

TEST_CASE(
    "Completed native activation survives same-method withdrawal without repeating initialization",
    "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const auto boundary =
      GENERATE(Stage::ReplaySettled, Stage::PreprocessAdmitted, Stage::TargetAdmitted,
               Stage::TilePrepared, Stage::RuntimeEnqueued, Stage::BindingsReady);
  const auto method =
      boundary == Stage::BindingsReady ? UpscaleKernel::ShiftLut : UpscaleKernel::RealPlksr;
  std::array<unsigned, static_cast<std::size_t>(Stage::Count)> counts{};
  bool current = true;
  bool armed = true;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage reached) {
    const auto count = ++counts[static_cast<std::size_t>(reached)];
    // Both TRT lanes must finish; withdrawing after lane one remains a
    // partial activation and intentionally does not establish residency.
    if (armed && reached == boundary && (boundary != Stage::ReplaySettled || count == 2U)) {
      armed = false;
      current = false;
    }
  })(std::make_shared<ImageProductRevisionSequence>());
  CHECK_NOTHROW(run_native_upscale(*runtime, method, [&] { return current; }));
  REQUIRE_FALSE(armed);
  REQUIRE_FALSE(current);
  const auto completed = counts;
  current = true;
  CHECK_NOTHROW(run_native_upscale(*runtime, method, [&] { return current; }));
  const auto check_unchanged = [&](const std::initializer_list<Stage> stages) {
    for (const auto stage : stages) {
      CAPTURE(boundary, stage);
      CHECK(counts[static_cast<std::size_t>(stage)] == completed[static_cast<std::size_t>(stage)]);
    }
  };
  check_unchanged({Stage::InitializationAdmitted, Stage::ChecksumAdmitted, Stage::CacheLockAdmitted,
                   Stage::BuildAdmitted, Stage::ContextCreated, Stage::BuffersAllocated,
                   Stage::StreamCreated, Stage::EventCreated, Stage::BindingsReady});
  if (method == UpscaleKernel::RealPlksr) {
    check_unchanged({Stage::WarmInputSubmitted, Stage::WarmSubmitted, Stage::WarmSettled,
                     Stage::CaptureBegan, Stage::CaptureSubmitted, Stage::CaptureEnded,
                     Stage::GraphInstantiated, Stage::ReplaySubmitted, Stage::ReplaySettled});
    CHECK(counts[static_cast<std::size_t>(Stage::ContextCreated)] == 2U);
    CHECK(counts[static_cast<std::size_t>(Stage::ReplaySettled)] == 2U);
  }
  CHECK(runtime->Retire().safe_to_destroy);
}

TEST_CASE("Native method failures are classified at the actual activation completion boundary",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const auto boundary =
      GENERATE(Stage::ContextCreated, Stage::PreprocessAdmitted, Stage::TargetAdmitted,
               Stage::WarmSubmitted, Stage::RuntimeEnqueued);
  NativeUpscaleFailureScenario scenario{[boundary](const Stage reached, std::atomic_bool& armed) {
    if (reached == boundary && armed.exchange(false))
      throw CudaError(cudaErrorMemoryAllocation, "settled activation-boundary allocation failure");
  }};
  const auto request = test_upscale_request({scenario.source.frame, UpscaleKernel::ShiftLut});
  static_cast<void>(scenario.upscale.Start(request));
  auto failure = scenario.failed.get_future();
  const auto result = test::await_test_future(failure, "failure", 120s);
  CHECK(result.kind == UpscaleFailureKind::Failed);
  CHECK(result.request == request);
  CHECK(result.snapshot.methods[1U].failed);
  CHECK(result.snapshot.methods[1U].initialization_failed == (boundary == Stage::ContextCreated));
  static_cast<void>(scenario.upscale.Start(request));
  const auto settled = await_visual_snapshot(
      scenario.upscale, scenario.events,
      [&](const auto& state) { return state.ready && !state.busy; }, 120s);
  CHECK_FALSE(settled.methods[1U].initialization_failed);
}

// CLEANUP-OFF: Test preamble only; physical/current select failure kind and demand, unlike release_failure/armed.
TEST_CASE("Native withdrawal does not erase a concurrently reported method failure",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const bool physical = GENERATE(false, true);
  bool current = true;
  // CLEANUP-ON
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
    if (stage == Stage::WarmSubmitted && std::exchange(current, false))
      throw CudaError(physical ? cudaErrorContained : cudaErrorMemoryAllocation,
                      "method failure concurrent with withdrawal");
  })(std::make_shared<ImageProductRevisionSequence>());
  std::exception_ptr failure;
  try {
    run_native_upscale(*runtime, UpscaleKernel::ShiftLut, [&] { return current; });
  } catch (...) {
    failure = std::current_exception();
  }
  REQUIRE(failure);
  CHECK_FALSE(current);
  CHECK(is_image_execution_failure(failure) == physical);
  CHECK(static_cast<bool>(find_image_failure<CudaError>(failure)));
  CHECK(runtime->Retire().safe_to_destroy);
}

TEST_CASE("Native cache lock admission remains cancellable while another process owns the cache",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  seed_native_upscale_cache();
  const auto cache =
      mmltk::common::system::runtime_paths::repository_root() / ".cache" / "mmltk" / "upscalers";
  std::vector<mmltk::common::io::ScopedFd> locks;
  for (const auto& entry : std::filesystem::directory_iterator(cache)) {
    if (entry.path().extension() != ".lock")
      continue;
    mmltk::common::io::ScopedFd descriptor{::open(entry.path().c_str(), O_RDWR | O_CLOEXEC)};
    REQUIRE(descriptor.get() >= 0);
    REQUIRE(::flock(descriptor.get(), LOCK_EX | LOCK_NB) == 0);
    locks.push_back(std::move(descriptor));
  }
  REQUIRE_FALSE(locks.empty());
  const bool stop = GENERATE(false, true);
  std::atomic_bool observed{false};
  std::promise<void> waiting;
  NativeUpscaleSource source;
  TestNotification events;
  UpscaleSystem upscale{
    kDevice,
    make_native_upscale_runtime_factory(kDevice,
                                        [&](Stage stage) {
                                          if (stage == Stage::CacheLockWaiting &&
                                              !observed.exchange(true))
                                            waiting.set_value();
                                        }),
    [&source](const VisualFrame& frame) { return source.Borrow(frame); }, events.sink()};
  static_cast<void>(upscale.Start(test_upscale_request({source.frame, UpscaleKernel::RealPlksr})));
  const auto reached = waiting.get_future().wait_for(120s);
  if (reached != std::future_status::ready)
    static_cast<void>(upscale.Stop());
  REQUIRE(reached == std::future_status::ready);
  if (stop)
    static_cast<void>(upscale.Stop());
  static_cast<void>(upscale.Start(test_upscale_request({source.frame, UpscaleKernel::Default})));
  const auto settled = await_visual_snapshot(
      upscale, events, [&](const auto& state) { return state.ready && !state.busy; });
  CHECK_FALSE(settled.methods[2U].initialization_failed);
  // Cache locks are still owned: completion therefore proves withdrawal,
  // rather than eventual admission after a lock happened to become free.
}

TEST_CASE("TensorRT build progress accepts cancellation without an initialization exception",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::backend::ml::runtime;
  const bool during_build = GENERATE(false, true);
  std::atomic_bool building{false};
  std::atomic_uint32_t observations{0U};
  TensorRtEngineOptions options{};
  options.device = 0;
  options.optimization_profiles = {{.input_name = "input",
                                    .minimum = {1, 3, 256, 256},
                                    .optimum = {1, 3, 256, 256},
                                    .maximum = {1, 3, 256, 256}}};
  options.log = [&](std::string_view message) {
    if (message == "[trt:build] building serialized engine")
      building.store(true);
  };
  options.continue_build = [&] {
    if (!during_build)
      return false;
    if (!building.load())
      return true;
    // The first check is the pre-build admission; the second comes from
    // the vendor progress monitor while buildSerializedNetwork is active.
    return ++observations < 2U;
  };
  std::optional<TensorRtEngine> engine;
  try {
    engine.emplace(mmltk::common::system::runtime_paths::repository_root() /
                       "src/backend/imaging/upscale/assets/RealPLKSR_fp16.onnx",
                   std::move(options));
  } catch (const TensorRtOperationError& failure) {
    FAIL("TensorRT cancellation reported operation error code " << failure.code());
  }
  REQUIRE(engine);
  CHECK(engine->cancelled());
  CHECK_FALSE(engine->available());
  if (during_build)
    CHECK(observations.load() >= 2U);
}

TEST_CASE(
    "Installed neural activation owns every submitted stage through settled failure and retry",
    "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const auto stage = GENERATE(
      Stage::StreamCreated, Stage::EventCreated, Stage::ContextCreated, Stage::BuffersAllocated,
      Stage::WarmInputSubmitted, Stage::WarmSubmitted, Stage::WarmSettled, Stage::CaptureBegan,
      Stage::CaptureSubmitted, Stage::CaptureEnded, Stage::GraphInstantiated,
      Stage::ReplaySubmitted, Stage::ReplaySettled);
  const auto method = GENERATE(UpscaleKernel::ShiftLut, UpscaleKernel::RealPlksr);
  const auto occurrence = GENERATE(1U, 2U, 3U, 4U);
  CAPTURE(static_cast<std::uint32_t>(stage), static_cast<std::uint32_t>(method), occurrence);
  if (method == UpscaleKernel::ShiftLut &&
      (stage == Stage::WarmInputSubmitted || stage > Stage::WarmSubmitted))
    return;
  const auto maximum =
      method == UpscaleKernel::ShiftLut
          ? ((stage == Stage::EventCreated || stage == Stage::WarmSubmitted)       ? 3U
             : (stage == Stage::BuffersAllocated || stage == Stage::StreamCreated) ? 2U
                                                                                   : 1U)
          : ((stage == Stage::BuffersAllocated || stage == Stage::EventCreated) ? 4U
             : stage == Stage::StreamCreated                                    ? 3U
                                                                                : 2U);
  if (occurrence > maximum)
    return;
  bool armed = true;
  unsigned reached_count = 0U;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage reached) {
    if (reached == stage && ++reached_count == occurrence && std::exchange(armed, false))
      throw CudaError(cudaErrorMemoryAllocation,
                      "injected settled neural activation allocation failure");
  })(std::make_shared<ImageProductRevisionSequence>());
  std::exception_ptr failure;
  try {
    for (unsigned replay = 0U; replay < 3U && armed; ++replay)
      run_native_upscale(*runtime, method);
  } catch (...) {
    failure = std::current_exception();
  }
  REQUIRE_FALSE(armed);
  REQUIRE(failure);
  CHECK_FALSE(is_image_execution_failure(failure));
  CHECK(static_cast<bool>(find_image_failure<CudaError>(failure)));
  CHECK_NOTHROW(run_native_upscale(*runtime, method == UpscaleKernel::ShiftLut
                                                 ? UpscaleKernel::RealPlksr
                                                 : UpscaleKernel::ShiftLut));
  CHECK_NOTHROW(run_native_upscale(*runtime, method));
  CHECK(runtime->Retire().safe_to_destroy);
}

TEST_CASE("Neural shared activation and release failures retain typed physical custody",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const bool release_failure = GENERATE(false, true);
  bool armed = true;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage reached) {
    const auto selected = release_failure ? Stage::ContextReleased : Stage::WarmSubmitted;
    if (reached == selected && std::exchange(armed, false))
      throw CudaError(cudaErrorIllegalAddress, "injected shared neural physical failure");
  })(std::make_shared<ImageProductRevisionSequence>());
  if (release_failure) {
    run_native_upscale(*runtime, UpscaleKernel::ShiftLut);
    auto retirement = runtime->Retire();
    CHECK_FALSE(armed);
    CHECK_FALSE(retirement.safe_to_destroy);
    CHECK(retirement.custody.valid());
    CHECK(is_image_execution_failure(retirement.failure));
    CHECK(static_cast<bool>(find_image_failure<CudaError>(retirement.failure)));
  } else {
    std::exception_ptr failure;
    try {
      run_native_upscale(*runtime, UpscaleKernel::ShiftLut);
    } catch (...) {
      failure = std::current_exception();
    }
    CHECK_FALSE(armed);
    CHECK(is_image_execution_failure(failure));
    CHECK(static_cast<bool>(find_image_failure<CudaError>(failure)));
    CHECK(runtime->Retire().safe_to_destroy);
  }
}

TEST_CASE("Neural cleanup attempts all settled releases after each destruction boundary fails",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const auto stage =
      GENERATE(Stage::GraphExecutableDestroyed, Stage::GraphDestroyed, Stage::EventDestroyed,
               Stage::StreamDestroyed, Stage::BufferReleased, Stage::ContextReleased);
  std::array<unsigned, static_cast<std::size_t>(Stage::Count)> released{};
  bool injected = false;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage reached) {
    ++released[static_cast<std::size_t>(reached)];
    if (reached == stage && !std::exchange(injected, true))
      throw CudaError(cudaErrorUnknown, "injected neural release failure");
  })(std::make_shared<ImageProductRevisionSequence>());
  run_native_upscale(*runtime, UpscaleKernel::RealPlksr);
  auto retirement = runtime->Retire();
  CHECK(injected);
  CHECK_FALSE(retirement.safe_to_destroy);
  CHECK(retirement.custody.valid());
  CHECK(is_image_execution_failure(retirement.failure));
  CHECK(released[static_cast<std::size_t>(Stage::GraphExecutableDestroyed)] == 2U);
  CHECK(released[static_cast<std::size_t>(Stage::GraphDestroyed)] == 2U);
  CHECK(released[static_cast<std::size_t>(Stage::EventDestroyed)] == 4U);
  CHECK(released[static_cast<std::size_t>(Stage::StreamDestroyed)] == 3U);
  CHECK(released[static_cast<std::size_t>(Stage::BufferReleased)] == 4U);
  CHECK(released[static_cast<std::size_t>(Stage::ContextReleased)] == 2U);
}

TEST_CASE("Valid TensorRT cache survives activation allocation and shared-context failures",
          "[upscale_gpu]") {
  if (!has_cuda_device())
    SKIP("CUDA device unavailable");
  using namespace mmltk::frameworks::gpu;
  const bool physical = GENERATE(false, true);
  seed_native_upscale_cache();
  std::vector<std::pair<std::filesystem::path, std::filesystem::file_time_type>> cache;
  const auto directory =
      mmltk::common::system::runtime_paths::repository_root() / ".cache" / "mmltk" / "upscalers";
  for (const auto& entry : std::filesystem::directory_iterator(directory))
    if (entry.path().extension() == ".engine")
      cache.emplace_back(entry.path(), entry.last_write_time());
  REQUIRE_FALSE(cache.empty());
  bool injected = false;
  auto runtime = make_native_upscale_runtime_factory(kDevice, [&](Stage stage) {
    if (stage == Stage::ContextCreated && !std::exchange(injected, true))
      throw CudaError(physical ? cudaErrorIllegalAddress : cudaErrorMemoryAllocation,
                      "valid cache activation failure");
  })(std::make_shared<ImageProductRevisionSequence>());
  std::exception_ptr failure;
  try {
    run_native_upscale(*runtime, UpscaleKernel::RealPlksr);
  } catch (...) {
    failure = std::current_exception();
  }
  REQUIRE(injected);
  REQUIRE(failure);
  CHECK(is_image_execution_failure(failure) == physical);
  CHECK(static_cast<bool>(find_image_failure<CudaError>(failure)));
  for (const auto& [path, modified] : cache) {
    REQUIRE(std::filesystem::is_regular_file(path));
    CHECK(std::filesystem::last_write_time(path) == modified);
  }
  CHECK(runtime->Retire().safe_to_destroy);
}

TEST_CASE("Warmed Upscale retains physical custody when model release fails") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto release = std::make_shared<UpscaleReleaseFailureProbe>();
  auto warmed = release->warmed.get_future();
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [release] { return std::make_unique<ReleaseFailingUpscaleAlgorithm>(release); }, 4U),
    [](const VisualFrame&) { return VisualDocumentRead{}; }};
  upscale.Warm({32U, 32U});
  test::await_test_future(warmed, "warmed", 2s);
  upscale.Shutdown();
  CHECK(upscale.stopped());
  CHECK(release->releases.load(std::memory_order_acquire) == 1U);
  CHECK_FALSE(release->destroyed.load(std::memory_order_acquire));
  CHECK(backend->contexts_destroyed.load(std::memory_order_acquire) == 0U);
  CHECK(backend->streams_destroyed.load(std::memory_order_acquire) == 0U);
}

TEST_CASE("Upscale requests behind warmup retain identities without queued source leases") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {20U, 12U}, 7U};
  auto activation = std::make_shared<UpscaleActivationProbe>();
  activation->hold_warm.store(true, std::memory_order_release);
  auto warm_entered = activation->warm_entered.get_future();
  std::atomic_uint32_t borrows{0U};
  std::atomic_uint32_t failures{0U};
  TestNotification events;
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [activation] { return std::make_unique<ActivationUpscaleAlgorithm>(activation); }, 4U),
    [&source, &borrows](const VisualFrame& frame) {
      borrows.fetch_add(1U);
      return source.BorrowExact(frame);
    },
    [&events, &failures](UpscaleSystem::event_type event) {
      if (std::holds_alternative<UpscaleFailed>(event))
        failures.fetch_add(1U);
      events.notify();
    }};
  auto settle_upscale = settle_upscale_on_exit(upscale, activation->warm_release);
  upscale.Warm(source.frame().extent);
  const bool warming = warm_entered.wait_for(2s) == std::future_status::ready;
  if (!warming)
    activation->warm_release.set_value();
  REQUIRE(warming);
  const auto admitted = upscale.Start(test_upscale_request({.source = source.frame()}));
  CHECK(admitted.busy);
  CHECK(borrows.load() == 0U);
  CHECK(activation->runs.load(std::memory_order_acquire) == 0U);
  source.Publish({20U, 12U}, 19U);
  activation->warm_release.set_value();
  // CLEANUP-IGNORE: Different visual owners report different failures; the wait and readiness assertion are independent system outcomes.
  REQUIRE(events.Wait([&] { return failures.load() == 1U; }));
  CHECK_FALSE(upscale.snapshot().ready);
  const auto restarted = start_upscale_and_wait(upscale, events, {.source = source.frame()});
  CHECK(restarted.input == source.frame());
  CHECK(borrows.load() == 2U);
  CHECK(activation->fallback_activations.load(std::memory_order_acquire) == 0U);
}

TEST_CASE("Upscale warm failure is isolated and Start retains first-use activation fallback") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {18U, 10U}, 5U};
  auto activation = std::make_shared<UpscaleActivationProbe>();
  activation->fail_warm.store(true, std::memory_order_release);
  std::promise<void> warm_failed;
  TestNotification events;
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [activation] { return std::make_unique<ActivationUpscaleAlgorithm>(activation); }, 4U),
    [&source](const VisualFrame& frame) { return source.BorrowExact(frame); },
    [&warm_failed, &events](UpscaleSystem::event_type event) {
      if (std::holds_alternative<UpscaleFailed>(event))
        warm_failed.set_value();
      events.notify();
    }};
  upscale.Warm({32U, 32U});
  REQUIRE_NOTHROW(test::await_test_promise(warm_failed, "warm_failed", 2s));
  upscale.Warm({32U, 32U});
  CHECK(activation->warms.load(std::memory_order_acquire) == 1U);
  CHECK_FALSE(upscale.snapshot().busy);
  CHECK_FALSE(upscale.snapshot().ready);
  await_visual_snapshot(upscale, events, [&](const auto& state) {
    return state.methods[1U].warm && state.methods[2U].warm;
  });
  CHECK(activation->runs.load(std::memory_order_acquire) == 2U);
  start_upscale_and_wait(upscale, events,
                         {.source = source.frame(), .kernel = UpscaleKernel::RealPlksr});
  REQUIRE(events.Wait([&] { return activation->runs.load(std::memory_order_acquire) == 3U; }));
  CHECK(activation->fallback_activations.load(std::memory_order_acquire) == 1U);
  for (const auto& ready : activation->ready)
    CHECK(ready.load(std::memory_order_acquire));
  CHECK(upscale.snapshot().methods[0U].initialization_failed);
  CHECK_FALSE(upscale.snapshot().methods[2U].initialization_failed);
  static_cast<void>(upscale.Start(
      test_upscale_request({.source = source.frame(), .kernel = UpscaleKernel::Default})));
  const auto settled = await_visual_snapshot(upscale, events, [&](const auto& state) {
    return state.ready && state.kernel == UpscaleKernel::Default;
  });
  CHECK_FALSE(settled.methods[0U].initialization_failed);
}

TEST_CASE("A preempted warm failure remains method-local through another method completion") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {18U, 10U}, 5U};
  auto activation = std::make_shared<UpscaleActivationProbe>();
  activation->fail_warm = true;
  activation->hold_warm = true;
  auto entered = activation->warm_entered.get_future();
  std::promise<control::UpscaleSnapshot> completed;
  auto result = completed.get_future();
  std::atomic_bool observed{false};
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [activation] { return std::make_unique<ActivationUpscaleAlgorithm>(activation); }, 4U),
    [&source](const VisualFrame& frame) { return source.BorrowExact(frame); },
    [&](UpscaleSystem::event_type event) {
      if (const auto* changed = std::get_if<UpscaleChanged>(&event);
          changed && changed->snapshot.ready &&
          changed->snapshot.kernel == UpscaleKernel::RealPlksr && !observed.exchange(true))
        completed.set_value(changed->snapshot);
    }};
  auto settle_upscale = settle_upscale_on_exit(upscale, activation->warm_release);
  upscale.Warm({32U, 32U});
  const auto waiting = entered.wait_for(2s);
  if (waiting != std::future_status::ready)
    activation->warm_release.set_value();
  REQUIRE(waiting == std::future_status::ready);
  static_cast<void>(upscale.Start(
      test_upscale_request({.source = source.frame(), .kernel = UpscaleKernel::RealPlksr})));
  activation->warm_release.set_value();
  const auto snapshot = test::await_test_future(result, "result", 2s);
  CHECK(snapshot.methods[0U].initialization_failed);
  CHECK_FALSE(snapshot.methods[0U].failed);
  CHECK_FALSE(snapshot.methods[0U].failure);
  CHECK_FALSE(snapshot.methods[0U].warm);
  CHECK(snapshot.methods[2U].warm);
  CHECK_FALSE(snapshot.methods[2U].initialization_failed);
}

TEST_CASE("Upscale exact-frame admission separates invalid kernels from unavailable sources") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {24U, 15U}};
  auto selected_kernel = std::make_shared<std::atomic<UpscaleKernel>>(UpscaleKernel::Default);
  std::atomic<std::size_t> borrows{0U};
  std::atomic<UpscaleFailureKind> failure_kind{UpscaleFailureKind::Failed};
  TestNotification events;
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [selected_kernel] { return std::make_unique<TestUpscaleAlgorithm>(selected_kernel); }, 4U),
    [&source, &borrows](const VisualFrame& frame) {
      borrows.fetch_add(1U, std::memory_order_acq_rel);
      return source.BorrowExact(frame);
    },
    [&events, &failure_kind](UpscaleSystem::event_type event) {
      if (const auto* failure = std::get_if<UpscaleFailed>(&event))
        failure_kind.store(failure->kind);
      events.notify();
    }};
  const auto current = source.frame();
  static_assert(kUpscaleKernelCount == 3);
  static_assert(static_cast<unsigned>(UpscaleKernel::Default) == 0U &&
                static_cast<unsigned>(UpscaleKernel::ShiftLut) == 1U &&
                static_cast<unsigned>(UpscaleKernel::RealPlksr) == 2U);
  CHECK_THROWS_WITH(upscale.Start({.kernel = static_cast<UpscaleKernel>(3U)}),
                    "Upscale kernel is invalid");
  CHECK_THROWS_WITH(upscale.Start({}), "Upscale document facts are invalid");
  CHECK_THROWS_WITH(upscale.Start(test_upscale_request({})), "Upscale source frame is invalid");
  CHECK_THROWS_AS(upscale.Start(test_upscale_request(
                      {.source = current, .kernel = static_cast<UpscaleKernel>(255U)})),
                  contracts::InvalidIntentError);
  CHECK(borrows.load(std::memory_order_acquire) == 0U);
  for (auto invalid : {VisualDocumentFacts{}, test_document({}).document->facts()}) {
    invalid.meaning_identity = 0U;
    CHECK_THROWS_AS(upscale.Start({.source = current, .document = invalid}),
                    contracts::InvalidIntentError);
  }
  auto invalid_resource = test_document({}).document->facts();
  invalid_resource.resource = {};
  CHECK_THROWS_AS(upscale.Start({.source = current, .document = invalid_resource}),
                  contracts::InvalidIntentError);
  auto invalid_revision = test_document({}).document->facts();
  invalid_revision.resource.revision = 0U;
  CHECK_THROWS_AS(upscale.Start({.source = current, .document = invalid_revision}),
                  contracts::InvalidIntentError);
  CHECK_THROWS_AS(upscale.Start(test_upscale_request({.source = {}})),
                  contracts::InvalidIntentError);
  CHECK(borrows.load(std::memory_order_acquire) == 0U);
  for (const auto& expired :
       {visual_frame(current.source, current.extent, current.revision + 1U),
        visual_frame(current.source, {current.extent.width + 1U, current.extent.height},
                     current.revision),
        visual_frame({PresentationSourceKind::Explore, 2U}, current.extent, current.revision)}) {
    static_cast<void>(upscale.Start(test_upscale_request({.source = expired})));
    const auto rejected = await_visual_snapshot(upscale, events, [&](const auto& state) {
      return !state.busy && failure_kind.load() == UpscaleFailureKind::Unavailable;
    });
    CHECK_FALSE(rejected.ready);
    CHECK(rejected.methods[0U].failed);
    CHECK(rejected.methods[0U].failure == test_upscale_request({expired}));
    CHECK_FALSE(rejected.pending);
    CHECK(failure_kind.load() == UpscaleFailureKind::Unavailable);
  }
  CHECK(borrows.load(std::memory_order_acquire) == 3U);
}

TEST_CASE("Upscale copies the admitted exact revision before a source update can replace it") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto copy_gate = backend->HoldSameDeviceCopies("Presentation source copy");
  auto race = std::make_shared<UpscaleAdmissionRaceProbe>();
  MutableVisualSource source{backend, {24U, 15U}, 11U};
  auto [events, upscale] = UpscaleSourceFixture{
    source, RuntimeFactory(
                0, backend, gpu::ImageProductLayout::CleanAndSemantic,
                [race] { return std::make_unique<RacingUpscaleAlgorithm>(race); }, 4U)};
  const auto admitted_frame = source.frame();
  test::ScopedTestCleanup settle_copy{[&] {
    copy_gate->Release();
    upscale.Stop();
    upscale.Shutdown();
  }};
  static_cast<void>(upscale.Start(test_upscale_request({.source = admitted_frame})));
  const bool copy_entered = copy_gate->WaitEntered(2s);
  if (!copy_entered)
    copy_gate->Release();
  REQUIRE(copy_entered);
  REQUIRE_FALSE(source.TryReserveOutput().valid());
  auto replacement = test::launch_async([&source] { source.Publish({24U, 15U}, 29U); });
  const auto release_replacement = release_on_exit(*copy_gate);
  copy_gate->Release();
  test::await_test_future(replacement, "replacement", 2s);
  CHECK(source.frame().revision > admitted_frame.revision);
  REQUIRE(events.Wait([&] { return upscale.snapshot().ready; }));
  CHECK(backend->same_copies.load(std::memory_order_acquire) == 2U);
  CHECK(race->received_value.load(std::memory_order_acquire) == 11U);
  CHECK(race->received_width.load(std::memory_order_acquire) == admitted_frame.extent.width);
  CHECK(race->received_height.load(std::memory_order_acquire) == admitted_frame.extent.height);
  // CLEANUP-IGNORE: Different systems borrow their retained products before independent pixel, extent and semantic assertions.
  auto product = upscale.BorrowFrame();
  REQUIRE(product.valid());
  CHECK(*reinterpret_cast<const std::uint8_t*>(product.plane(0U).plane().data) == 11U);
}

TEST_CASE("Upscale derives a checked fixed output envelope") {
  using backend::imaging::checked_visual_scale;
  constexpr auto scale = UpscaleImageMetadata::output_scale;
  CHECK((checked_visual_scale(VisualRegion{2U, 3U, 5U, 7U}, scale) ==
         VisualRegion{8U, 12U, 20U, 28U}));
  CHECK((checked_visual_scale(VisualRegion{}, scale) == VisualRegion{}));
  CHECK((checked_visual_scale(VisualExtent{1U, 2U}, 0U) == VisualExtent{}));
  const auto boundary = std::numeric_limits<std::uint32_t>::max() / scale;
  CHECK((checked_visual_scale(VisualExtent{boundary, boundary}, scale) ==
         VisualExtent{boundary * scale, boundary * scale}));
  backend::imaging::visit_visual_geometry_members<VisualRegion>([&]<std::meta::info Member>() {
    VisualRegion region{1U, 1U, 1U, 1U};
    region.[:Member:] = boundary + 1U;
    CHECK_FALSE(checked_visual_scale(region, scale));
  });
  CHECK(UpscaleImageMetadata::output_scale == 4U);
  CHECK((checked_upscale_output_extent({1U, 1U}) == VisualExtent{4U, 4U}));
  CHECK((checked_upscale_output_extent({320U, 180U}) == VisualExtent{1280U, 720U}));
  VisualFrame stretched{.extent = {2, 3},
                        .source_extent = {7, 4},
                        .resize_mode = backend::imaging::resample::ImageResizeMode::Stretch};
  CHECK(restored_upscale_input_extent(stretched) == VisualExtent{6, 3});
  stretched.source_extent = {std::numeric_limits<std::uint32_t>::max(), 1};
  CHECK_THROWS_WITH(restored_upscale_input_extent(stretched), "Upscale restored extent overflows");
  stretched.content = {0, 0, 1, 2};
  CHECK(restored_upscale_input_extent(stretched) == VisualExtent{2, 3});
  CHECK_THROWS_AS(checked_upscale_output_extent({}), contracts::InvalidIntentError);
  CHECK_THROWS_AS(
      checked_upscale_output_extent(
          {std::numeric_limits<std::uint32_t>::max() / UpscaleImageMetadata::output_scale + 1U,
           1U}),
      contracts::InvalidIntentError);
  CHECK_THROWS_AS(checked_upscale_output_extent({1U, std::numeric_limits<std::uint32_t>::max() /
                                                             UpscaleImageMetadata::output_scale +
                                                         1U}),
                  contracts::InvalidIntentError);
}

TEST_CASE("Upscale accepts output beyond the source systems base envelope") {
  auto backend = std::make_shared<FakeImageBackend>();
  OpenedExplore opened_explore{backend, {64U, 64U}};
  auto& explore = opened_explore.system();
  auto selected_kernel = std::make_shared<std::atomic<UpscaleKernel>>(UpscaleKernel::Default);
  TestNotification events;
  const VisualDeviceSettings base_envelope{
    .device = kDevice.device,
    .maximum_width = 64U,
    .maximum_height = 64U,
  };
  const VisualDeviceSettings output_envelope{
    .device = kDevice.device,
    .maximum_width = 256U,
    .maximum_height = 256U,
  };
  CHECK(explore.snapshot().frame.extent.width <= base_envelope.maximum_width);
  // CLEANUP-IGNORE: The base-envelope assertion and later high-water scenario setup are unrelated test operations.
  CHECK(explore.snapshot().frame.extent.height <= base_envelope.maximum_height);
  UpscaleSystem upscale{
    output_envelope,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        // CLEANUP-IGNORE: Upscale Start and Annotation Open are distinct typed runtime paths.
        [selected_kernel] { return std::make_unique<TestUpscaleAlgorithm>(selected_kernel); }, 4U),
    borrow_exactly_from(explore), events.sink()};
  const auto output =
      start_upscale_and_wait(upscale, events, {.source = explore.snapshot().frame}).frame;
  CHECK((output.extent == VisualExtent{256U, 256U}));
  REQUIRE(upscale.BorrowFrame().valid());
  CHECK(upscale.BorrowFrame().plane(0U).plane().descriptor.width == 256U);
  CHECK(upscale.BorrowFrame().plane(0U).plane().descriptor.height == 256U);
  const std::array sources{read_from(explore), read_from(upscale)};
  auto writer_state = std::make_shared<TestPresentationWriterState>();
  auto allocation_retired = writer_state->allocation_retired.get_future();
  TestNotification presentation_events;
  PresentationSystem presentation{output_envelope,
                                  test_presentation_writer_factory(backend, writer_state),
                                  std::span{sources}, presentation_events.sink()};
  PresentationScenario scenario{presentation, writer_state};
  const auto first =
      select_ready_source(presentation, *writer_state, presentation_events, sources[0].source);
  CHECK((first.capability.extent == VisualExtent{64U, 64U}));
  const auto initial_generation = first.capability.generation;
  const auto second =
      select_ready_source(presentation, *writer_state, presentation_events, sources[1].source);
  CHECK((second.capability.extent == VisualExtent{256U, 256U}));
  CHECK(second.capability.generation > initial_generation);
  CHECK(second.completed.revision == upscale.snapshot().frame.revision);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 0U);
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) ==
        initial_generation);
  writer_state->AcknowledgeAllocationRetirement(initial_generation);
  test::await_test_future(allocation_retired, "allocation retired", 2s);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 1U);
  CHECK(writer_state->retained_allocation_generation.load(std::memory_order_acquire) == 0U);
  const auto pump_count = writer_state->PumpCount();
  writer_state->AwaitAllocationRetirement(initial_generation, pump_count);
  CHECK(writer_state->allocation_retirements.load(std::memory_order_acquire) == 1U);
  CHECK(shutdown_presentation(presentation) == PresentationShutdownResult::Stopped);
  upscale.Shutdown();
  CHECK(upscale.stopped());
}

TEST_CASE("Upscale invalid exact-source admission preserves the active operation snapshot") {
  // CLEANUP-IGNORE: The existing opened-Explore fixture and fake backend establish separate isolated upscale scenarios.
  auto backend = std::make_shared<FakeImageBackend>();
  OpenedExplore opened_explore{backend, {32U, 32U}};
  auto& explore = opened_explore.system();
  auto selected_kernel = std::make_shared<std::atomic<UpscaleKernel>>(UpscaleKernel::Default);
  auto gate = std::make_shared<MutationCommitProbe>();
  auto entered = gate->committed.get_future();
  TestNotification events;
  UpscaleSystem upscale{kDevice,
                        RuntimeFactory(
                            0, backend, gpu::ImageProductLayout::CleanAndSemantic,
                            [selected_kernel, gate] {
                              return std::make_unique<TestUpscaleAlgorithm>(selected_kernel, gate);
                            },
                            4U),
                        borrow_exactly_from(explore), events.sink()};
  auto settle_upscale = settle_upscale_on_exit(upscale, gate->release);
  const auto admitted = upscale.Start(test_upscale_request({
    .source = explore.snapshot().frame,
    .kernel = UpscaleKernel::ShiftLut,
  }));
  test::await_test_future(entered, "entered", 2s);
  CHECK_FALSE(upscale.BorrowFrame().valid());
  CHECK_THROWS_AS(upscale.Start(test_upscale_request({
                    .source = {},
                    .kernel = UpscaleKernel::RealPlksr,
                  })),
                  contracts::InvalidIntentError);
  const auto after_duplicate = upscale.snapshot();
  CHECK(after_duplicate.revision == admitted.revision);
  CHECK(after_duplicate.busy);
  CHECK(after_duplicate.pending->kernel == UpscaleKernel::ShiftLut);
  gate->release.set_value();
  REQUIRE(events.Wait([&] { return upscale.snapshot().ready; }));
}

TEST_CASE("Upscale method failure preserves healthy resident products and permits isolated retry") {
  // CLEANUP-IGNORE: The existing opened-Explore fixture and fake backend establish separate isolated upscale scenarios.
  auto backend = std::make_shared<FakeImageBackend>();
  OpenedExplore opened_explore{backend, {32U, 32U}};
  auto& explore = opened_explore.system();
  auto runs = std::make_shared<std::atomic_uint32_t>(0U);
  std::promise<UpscaleFailed> failure;
  TestNotification events;
  UpscaleSystem upscale{kDevice,
                        RuntimeFactory(
                            0, backend, gpu::ImageProductLayout::CleanAndSemantic,
                            [runs] { return std::make_unique<FailingUpscaleAlgorithm>(runs); }, 4U),
                        borrow_exactly_from(explore),
                        [&failure, &events](UpscaleSystem::event_type event) {
                          events.notify();
                          if (auto* failed = std::get_if<UpscaleFailed>(&event))
                            failure.set_value(std::move(*failed));
                        }};
  start_upscale_and_wait(upscale, events, {.source = explore.snapshot().frame});
  REQUIRE(upscale.BorrowFrame().valid());
  static_cast<void>(upscale.Start(test_upscale_request(
      {.source = explore.snapshot().frame, .kernel = UpscaleKernel::ShiftLut})));
  auto failed_event = failure.get_future();
  const auto failed = test::await_test_future(failed_event, "failed event", 2s);
  CHECK(failed.snapshot.ready);
  CHECK(upscale.snapshot().frame.valid());
  CHECK(upscale.BorrowFrame().valid());
  CHECK(failed.snapshot.methods[0U].available);
  CHECK(failed.snapshot.methods[1U].failed);
  CHECK_FALSE(failed.snapshot.methods[1U].warm);
  CHECK_FALSE(failed.snapshot.busy);
  CHECK_FALSE(failed.snapshot.pending);
  CHECK(failed.snapshot.methods[1U].failure ==
        test_upscale_request({explore.snapshot().frame, UpscaleKernel::ShiftLut}));
  static_cast<void>(upscale.Start(test_upscale_request(
      {.source = explore.snapshot().frame, .kernel = UpscaleKernel::ShiftLut})));
  const auto settled = await_visual_snapshot(upscale, events, [&](const auto& state) {
    return !state.busy && state.kernel == UpscaleKernel::ShiftLut;
  });
  CHECK(runs->load(std::memory_order_acquire) == 3U);
  const auto recovered = upscale.BorrowDocument(settled.frame);
  REQUIRE(recovered.valid());
  CHECK(settled.input == explore.snapshot().frame);
  CHECK(*reinterpret_cast<const std::uint8_t*>(recovered.pixels.plane(0U).plane().data) == 1U);
}

TEST_CASE(
    "Shared Upscale execution failure invalidates every resident product and preserves typed "
    "failure authority") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {16U, 8U}};
  auto runs = std::make_shared<std::atomic_uint32_t>(0U);
  std::promise<UpscaleFailed> failed;
  TestNotification events;
  UpscaleSystem upscale{
    kDevice,
    RuntimeFactory(
        0, backend, gpu::ImageProductLayout::CleanAndSemantic,
        [runs] { return std::make_unique<FailingUpscaleAlgorithm>(runs, true); }, 4U),
    [&source](const VisualFrame& frame) { return source.BorrowExact(frame); },
    [&events, &failed](UpscaleSystem::event_type event) {
      if (auto* failure = std::get_if<UpscaleFailed>(&event))
        failed.set_value(*failure);
      events.notify();
    }};
  start_upscale_and_wait(upscale, events, {source.frame()});
  const auto request = test_upscale_request({source.frame(), UpscaleKernel::ShiftLut});
  static_cast<void>(upscale.Start(request));
  auto failure = failed.get_future();
  const auto result = test::await_test_future(failure, "failure", 2s);
  CHECK(result.kind == UpscaleFailureKind::Physical);
  CHECK(result.request == request);
  CHECK_FALSE(result.snapshot.pending);
  CHECK_FALSE(result.snapshot.busy);
  CHECK_FALSE(upscale.snapshot().frame.valid());
  CHECK_FALSE(result.snapshot.ready);
  CHECK_FALSE(upscale.BorrowFrame().valid());
  const auto unavailable = upscale.ObserveSource();
  CHECK(unavailable == UpscaleSystem::visual_source::Observe(upscale.snapshot()));
  CHECK_FALSE(unavailable.valid());
  for (const auto& method : result.snapshot.methods)
    CHECK_FALSE(method.available);
  CHECK(gpu::CudaError(cudaErrorIllegalAddress, "shared").shared_failure());
  CHECK_FALSE(gpu::CudaError(cudaErrorMemoryAllocation, "local").shared_failure());
}
}  // namespace
}  // namespace mmltk::controller
