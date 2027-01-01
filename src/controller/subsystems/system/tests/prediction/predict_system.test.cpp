#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "frameworks/gpu/tests/terminal_retirement_fixture.h"
#include "controller/subsystems/system/compute_runtime.h"
#include "controller/subsystems/system/tests/application_data_test_support.h"
#include "prediction_test_support.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "controller/subsystems/system/prediction/predict_system.h"
#include "controller/subsystems/system/prediction/detail/prediction_preview.h"
#include "controller/subsystems/system/prediction/detail/predict_revision.h"
#include "controller/subsystems/system/prediction/detail/prediction_output.h"
#include "backend/models/rfdetr/inference/prediction_delivery.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include <stb_image.h>
#include <stb_image_write.h>
#include "backend/ml/runtime/backend_factory.h"
#include "backend/data/catalog/class_catalog.h"
#include "common/system/numa_topology.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
import mmltk.backend.models.rfdetr.inference.prediction;
using namespace mmltk::controller::test_support;

namespace mmltk::controller {
namespace {
namespace test = mmltk::testsupport;
namespace gpu = mmltk::frameworks::gpu;
namespace rf = mmltk::backend::models::rfdetr;
namespace app = mmltk::controller;
using Composition = mmltk::controller::detail::PredictionPreviewComposition;
namespace ml = mmltk::backend::ml::runtime;

gpu::DeviceExecution select_preview_device() {
  auto selected = gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  return selected;
}

std::array<std::uint8_t, 16> read_two_by_two_rgba(gpu::ImagePlaneView plane) {
  std::array<std::uint8_t, 16> pixels{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy2D(pixels.data(), 8U, reinterpret_cast<const void*>(plane.data),
                                  plane.descriptor.pitch_bytes, 8U, 2U, cudaMemcpyDeviceToHost));
  return pixels;
}

class AdmittedPredictRuntime final : public PredictRuntime {
  bool conflict_;

public:
  explicit AdmittedPredictRuntime(bool conflict) : conflict_(conflict) {}

  contracts::ComputeTerminal Run(rf::PredictRequest request, std::stop_token,
                                 const ComputeProgressSink&, const ProductSink&,
                                 const PlaybackGate&, VisualExtent, const ContextProvider&,
                                 const PreviewRetirement&, const ComputeArtifactSink&,
                                 const PredictionRunOutput&, std::uint64_t,
                                 const ExecutionSink& admitted, const Evidence&) override {
    auto facts = rf::derive_execution_facts(request, 0);
    facts.admitted_capacity = 1;
    admitted(facts, {});
    if (conflict_)
      ++facts.admitted_capacity;
    admitted(facts, {});
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded);
  }
};

TEST_CASE("Predict retains admission facts with accepted settings and operation ownership",
          "[controller][systems][predict]") {
  PreparedModelFixture fixture{"predict-capacity-facts", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  AdmittedCapacity admission(settings);
  const bool conflict = GENERATE(false, true);
  PredictSystem prediction{settings,
                           dataset,
                           model,
                           {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
                           [conflict](DirectComputeConfiguration) {
                             return std::make_unique<AdmittedPredictRuntime>(conflict);
                           },
                           [&](PredictSystem::event_type event) {
                             if (const auto* failed = std::get_if<PredictFailed>(&event);
                                 failed && !failed->snapshot.operation.active)
                               test::release_test_promise(admission.settled);
                             if (const auto* changed = std::get_if<PredictChanged>(&event);
                                 changed && !changed->snapshot.operation.active &&
                                 changed->snapshot.operation.generation_frontier)
                               test::release_test_promise(admission.settled);
                           },
                           [](int, int) { return DirectComputeConfiguration{}; }};
  static_cast<void>(prediction.Start({}));
  test::await_test_promise(admission.settled, "prediction admitted capacity");
  const auto snapshot = prediction.snapshot();
  admission.check(snapshot);
  CHECK(snapshot.operation.terminal.outcome ==
        (conflict ? contracts::ComputeOperationOutcome::Failed
                  : contracts::ComputeOperationOutcome::Succeeded));
  if (conflict)
    CHECK(snapshot.operation.terminal.detail ==
          "prediction capacity changed during an admitted operation");
}

TEST_CASE("Predict revision capacity preserves cancellation and terminal observations",
          "[controller][systems][predict]") {
  using Revision = detail::PredictRevision;
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  for (std::uint64_t reserved = 0U; reserved <= 5U; ++reserved)
    CHECK_THROWS_AS(Revision::Admit(maximum - reserved), contracts::FailedError);
  const auto admitted = Revision::Admit(maximum - 7U);
  REQUIRE(admitted == maximum - 6U);
  const auto progressed = Revision::Progress(admitted, false);
  REQUIRE(progressed == maximum - 5U);
  CHECK_FALSE(Revision::Progress(*progressed, false));
  const auto cancelled = Revision::Cancel(*progressed);
  REQUIRE(cancelled == maximum - 4U);
  CHECK_FALSE(Revision::Progress(*cancelled, true));
  const auto settled = Revision::Complete(*cancelled);
  REQUIRE(settled == maximum - 3U);
  CHECK_FALSE(Revision::Complete(*settled));
  const auto copied = Revision::Frame(*settled, false, false);
  REQUIRE(copied == maximum - 2U);
  const auto latest = Revision::Frame(*copied, false, false);
  REQUIRE(latest == maximum - 1U);
  CHECK_FALSE(Revision::Frame(*latest, false, false));
  CHECK(Revision::Fail(*latest) == maximum);
  CHECK_FALSE(Revision::Fail(maximum));
  CHECK(Revision::Fail(*cancelled) == maximum - 3U);
  CHECK(Revision::Complete(Revision::Admit(maximum - 6U)) == maximum - 4U);
  const auto earlier_cancel = Revision::Cancel(admitted);
  REQUIRE(earlier_cancel == maximum - 5U);
  CHECK(Revision::Progress(*earlier_cancel, true) == maximum - 4U);
}

class UnsafePredictRuntime final : public PredictRuntime {
public:
  UnsafePredictRuntime(bool on_close, std::shared_ptr<int> custody, bool preview_terminal = false)
      : on_close_(on_close), preview_terminal_(preview_terminal), custody_(std::move(custody)) {}

  void Close() noexcept override {
    ++*custody_;
    unsafe_ = true;
  }

  [[nodiscard]] bool HasUnsafeCustody() const noexcept override { return unsafe_; }

  contracts::ComputeTerminal Run(rf::PredictRequest, std::stop_token, const ComputeProgressSink&,
                                 const ProductSink&, const PlaybackGate&, VisualExtent,
                                 const ContextProvider&, const PreviewRetirement& retirement,
                                 const ComputeArtifactSink&, const PredictionRunOutput&,
                                 std::uint64_t, const ExecutionSink&, const Evidence&) override {
    if (preview_terminal_) {
      auto lease = gpu::ReserveTerminalCudaLease(*retirement);
      auto retained = custody_;
      std::move(lease).Install(gpu::TerminalCudaCustody::Share(std::move(retained)),
                               cudaErrorUnknown);
      throw gpu::CudaContextFailure(true);
    }
    unsafe_ = !on_close_;
    throw std::runtime_error("test prediction failure");
  }

private:
  bool on_close_;
  bool preview_terminal_;
  bool unsafe_ = false;
  std::shared_ptr<int> custody_;
};

TEST_CASE("Predict seals unsafe execution and close custody across repeated admission",
          "[controller][systems][predict][custody]") {
  const bool on_close = GENERATE(false, true);
  const bool preview_terminal = GENERATE(false, true);
  PreparedModelFixture fixture{"predict-unsafe-admission", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  auto custody = std::make_shared<int>(7);
  std::weak_ptr<int> retained = custody;
  std::atomic_size_t constructions = 0U;
  std::promise<void> failed;
  {
    PredictSystem prediction{settings,
                             dataset,
                             model,
                             {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
                             [&](DirectComputeConfiguration) {
                               ++constructions;
                               return std::make_unique<UnsafePredictRuntime>(on_close, custody,
                                                                             preview_terminal);
                             },
                             [&](PredictSystem::event_type event) {
                               if (const auto* failure = std::get_if<PredictFailed>(&event);
                                   failure && !failure->snapshot.operation.active)
                                 test::release_test_promise(failed);
                             },
                             [](int, int) { return DirectComputeConfiguration{}; }};
    static_cast<void>(prediction.Start({}));
    test::await_test_promise(failed, "unsafe Predict settlement");
    REQUIRE_FALSE(prediction.snapshot().operation.active);
    for (unsigned attempt = 0U; attempt < 4U; ++attempt)
      CHECK_THROWS_AS(prediction.Start({}), contracts::UnavailableError);
    CHECK(constructions == 1U);
    CHECK(*custody == (on_close && !preview_terminal ? 8 : 7));
    custody.reset();
  }
  CHECK_FALSE(retained.expired());
}

TEST_CASE("Predict observes receiver retirement discovered while releasing a replaced runtime",
          "[controller][systems][predict][custody]") {
  class ReleasingRuntime final : public PredictRuntime {
  public:
    ~ReleasingRuntime() override {
      if (lease_)
        std::move(lease_).Install(gpu::TerminalCudaCustody::Share(std::move(custody_)),
                                  cudaErrorUnknown);
    }

    contracts::ComputeTerminal Run(rf::PredictRequest, std::stop_token, const ComputeProgressSink&,
                                   const ProductSink&, const PlaybackGate&, VisualExtent,
                                   const ContextProvider&, const PreviewRetirement& retirement,
                                   const ComputeArtifactSink&, const PredictionRunOutput&,
                                   std::uint64_t, const ExecutionSink&, const Evidence&) override {
      retirement_ = retirement;
      lease_ = gpu::ReserveTerminalCudaLease(*retirement_);
      return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded);
    }

  private:
    PreviewRetirement retirement_;
    gpu::TerminalCudaRetirementLease lease_;
    std::shared_ptr<int> custody_ = std::make_shared<int>(1);
  };

  PreparedModelFixture fixture{"predict-release-admission", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  unsigned constructions = 0;
  std::array<std::promise<void>, 2> settled;
  PredictSystem prediction{
    settings,
    dataset,
    model,
    {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
    [&](DirectComputeConfiguration) {
      ++constructions;
      return std::make_unique<ReleasingRuntime>();
    },
    [&](const PredictSystem::event_type& event) {
      std::visit(
          [&](const auto& value) {
            if constexpr (requires { value.snapshot.operation; })
              if (!value.snapshot.operation.active && value.snapshot.operation.generation_frontier)
                test::release_test_promise(
                    settled.at(value.snapshot.operation.generation_frontier - 1U));
          },
          event);
    },
    [](int device, int numa) { return DirectComputeConfiguration{.numa_node = device + numa}; }};
  static_cast<void>(prediction.Start({}));
  test::await_test_promise(settled[0], "initial receiver run");
  REQUIRE(prediction.snapshot().operation.terminal.outcome ==
          contracts::ComputeOperationOutcome::Succeeded);
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back(
      {.path = "workflows.predict.request.device_id",
       .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{7}}});
  static_cast<void>(settings.Update(std::move(edit)));
  static_cast<void>(prediction.Start({}));
  test::await_test_promise(settled[1], "receiver release failure");
  CHECK(prediction.snapshot().operation.terminal.outcome ==
        contracts::ComputeOperationOutcome::Failed);
  CHECK(constructions == 1U);
  for (unsigned attempt = 0; attempt < 3; ++attempt)
    CHECK_THROWS_AS(prediction.Start({}), contracts::UnavailableError);
  static_cast<void>(prediction.Stop({}));
  prediction.Shutdown();
}

TEST_CASE("Predict distinguishes ordinary from terminal runtime construction failure",
          "[controller][systems][predict][custody]") {
  const bool terminal = GENERATE(false, true);
  PreparedModelFixture fixture{"predict-construction-admission", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  unsigned constructions = 0U;
  std::array<std::promise<void>, 2> failed;
  PredictSystem prediction{
    settings,
    dataset,
    model,
    {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
    [&](DirectComputeConfiguration) -> std::unique_ptr<PredictRuntime> {
      ++constructions;
      const auto failure =
          std::make_exception_ptr(std::runtime_error("injected runtime construction refusal"));
      if (terminal)
        throw gpu::ImageStreamExecutionFailure(failure);
      std::rethrow_exception(failure);
    },
    [&](PredictSystem::event_type event) {
      if (const auto* value = std::get_if<PredictFailed>(&event);
          value && !value->snapshot.operation.active)
        test::release_test_promise(failed.at(value->snapshot.operation.generation_frontier - 1U));
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  static_cast<void>(prediction.Start({}));
  test::await_test_promise(failed[0], "prediction construction refusal");
  if (terminal)
    CHECK_THROWS_AS(prediction.Start({}), contracts::UnavailableError);
  else {
    static_cast<void>(prediction.Start({}));
    test::await_test_promise(failed[1], "prediction ordinary construction retry");
  }
  CHECK(constructions == (terminal ? 1U : 2U));
  prediction.Shutdown();
}

TEST_CASE(
    "prediction count inspection preserves source identity and revalidates Start before output "
    "admission",
    "[controller][systems][predict][output]") {
  PreparedModelFixture fixture{"predict-count-inspection", contracts::FeatureId::Predict};
  auto [settings, unused_dataset, model] = fixture.systems;
  DatasetSystem dataset{settings, [refuse = true]() mutable {
                          if (std::exchange(refuse, false))
                            throw std::runtime_error("inspection unavailable");
                          return std::make_unique<FakeDatasetRuntime>(nullptr, false);
                        }};
  std::promise<void> inspected, failed, unavailable;
  std::atomic_size_t constructions = 0U;
  const auto path = (fixture.root / "train.bin").string();
  PredictSystem prediction{settings,
                           dataset,
                           model,
                           {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
                           [&](DirectComputeConfiguration) {
                             ++constructions;
                             return std::make_unique<UnsafePredictRuntime>(
                                 false, std::make_shared<int>(0));
                           },
                           [&](PredictSystem::event_type event) {
                             if (const auto* changed = std::get_if<PredictChanged>(&event);
                                 changed && !changed->snapshot.inspection.active &&
                                 !changed->snapshot.inspection.error.empty())
                               test::release_test_promise(unavailable);
                             if (const auto* changed = std::get_if<PredictChanged>(&event);
                                 changed && changed->snapshot.inspection.path == path &&
                                 !changed->snapshot.inspection.active)
                               test::release_test_promise(inspected);
                             if (const auto* failure = std::get_if<PredictFailed>(&event);
                                 failure && !failure->snapshot.operation.active)
                               test::release_test_promise(failed);
                           },
                           [](int, int) { return DirectComputeConfiguration{}; }};
  CHECK_THROWS_AS(prediction.Inspect({}), contracts::InvalidIntentError);
  const auto missing = (fixture.root / "missing.bin").string();
  static_cast<void>(prediction.Inspect({missing}));
  test::await_test_promise(unavailable, "unavailable prediction source");
  const auto rejected = prediction.snapshot();
  CHECK(rejected.inspection.path == missing);
  CHECK(rejected.inspection.count == 0U);
  CHECK_FALSE(rejected.inspection.error.empty());
  CHECK(rejected.operation.output.directory.empty());
  static_cast<void>(prediction.Inspect({path}));
  test::await_test_promise(inspected, "prediction source inspection");
  const auto snapshot = prediction.snapshot();
  CHECK(snapshot.inspection.path == path);
  CHECK(snapshot.inspection.count == 1U);
  CHECK(snapshot.inspection.error.empty());
  CHECK_FALSE(snapshot.operation.active);
  CHECK(snapshot.operation.output.directory.empty());
  CHECK(constructions == 0U);
  contracts::PredictWorkflowIntent intent;
  intent.compiled_population = 2U;
  static_cast<void>(prediction.Start(intent));
  test::await_test_promise(failed, "prediction replacement admission");
  CHECK_FALSE(prediction.snapshot().operation.active);
  CHECK(prediction.snapshot().operation.output.directory.empty());
  CHECK(constructions == 0U);
}

class OutputDatasetRuntime final : public DatasetRuntime {
public:
  services::ArtifactCompileResult Compile(
      const services::ArtifactCompileRequest&, std::stop_token,
      const std::function<void(const contracts::ArtifactProgress&)>&) override {
    throw std::logic_error("unexpected compilation");
  }

  contracts::ArtifactInspection Inspect(
      const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>& paths,
      std::string_view, std::uint32_t, std::stop_token) override {
    auto result = successful_inspection(paths);
    for (auto& item : result.splits)
      item.image_count = 100;
    return result;
  }
};

class OutputPredictRuntime final : public PredictRuntime {
public:
  contracts::ComputeTerminal Run(rf::PredictRequest request, std::stop_token,
                                 const ComputeProgressSink&, const ProductSink&,
                                 const PlaybackGate&, VisualExtent, const ContextProvider&,
                                 const PreviewRetirement&, const ComputeArtifactSink& published,
                                 const PredictionRunOutput& options, std::uint64_t,
                                 const ExecutionSink&, const Evidence&) override {
    const bool compiled = request.source_kind == rf::PredictSourceKind::CompiledDataset;
    const bool saving = compiled ? options.saving.compiled_enabled : options.saving.single_enabled;
    DirectComputeConfiguration config;
    if (saving)
      config.execution =
          gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
    detail::PredictionOutput output(config, request.source_kind, options, {});
    auto catalog = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
        std::vector<std::string>{"object"});
    rf::PredictionRunResult summary{
      .class_catalog = catalog,
      .class_domain = mmltk::backend::data::catalog::ClassReferenceDomain::Foreground,
      .source_images = compiled ? 100U : 1U};
    summary.artifacts.class_layout = rf::native_training_class_layout(*catalog);
    output.Begin(summary);
    std::unique_ptr<rf::PredictionJsonWriter> json;
    if (!request.output_path.empty()) {
      json = std::make_unique<rf::PredictionJsonWriter>(request);
      json->Begin(summary);
    }
    const auto total =
        compiled ? std::min<std::size_t>(100U, request.limit_images ? request.limit_images : 100U)
                 : 1U;
    for (std::size_t ordinal = 0; ordinal < total; ++ordinal) {
      rf::PredictionRecord record{.dataset_index =
                                      static_cast<std::int64_t>(compiled ? 99U - ordinal : 0U)};
      if (output.Wants(record.dataset_index)) {
        std::vector<std::uint8_t> pixels(16U * 16U * 3U, 80U);
        auto source = PredictionSource::Decoded({16, 16}, pixels, catalog);
        static_cast<void>(output.Capture(record, source.pixels(0), source.annotations()));
      }
      if (json)
        json->Append(record);
    }
    output.Finish(true);
    if (json) {
      json->Complete();
      if (published)
        published(request.output_path);
    }
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded, 0U,
                                            total, request.output_path.string());
  }
};

TEST_CASE(
    "prediction application retains admitted outputs with independent media and JSON consumers",
    "[controller][systems][predict][output][gpu]") {
  const bool saving = GENERATE(false, true);
  if (saving && !test::checked_cuda_device_count())
    SKIP("no CUDA device available");
  const bool json = GENERATE(false, true);
  const bool compiled = GENERATE(false, true);
  const test::ScopedTempDir root("predict-output-admission");
  ApplicationDataFixture fixture{root.path()};
  auto [settings, unused_dataset, model] = fixture.systems();
  contracts::SettingsUpdateRequest edit;
  using Value = mmltk::frameworks::serialization::wire::FlatValue;
  edit.updates.push_back({"workflows.predict.write_report_json", Value{json}});
  edit.updates.push_back({"workflows.predict.request.limit_images", Value{std::uint64_t{2}}});
  if (!compiled) {
    const std::array<std::uint8_t, 16U * 16U * 3U> pixels{};
    REQUIRE(stbi_write_png((root / "image.png").c_str(), 16, 16, 3, pixels.data(), 16 * 3) != 0);
    edit.updates.push_back(
        {"workflows.predict.source.kind",
         Value::text("SingleImage", mmltk::frameworks::reflection::kMaximumNameBytes).value()});
    edit.updates.push_back({"workflows.predict.source.single_image_path",
                            Value::text((root / "image.png").string(),
                                        mmltk::frameworks::reflection::kMaximumPathBytes)
                                .value()});
  }
  static_cast<void>(settings.Update(std::move(edit)));
  fixture.PrepareModel(contracts::FeatureId::Predict);
  DatasetSystem dataset{settings, [] { return std::make_unique<OutputDatasetRuntime>(); }};
  std::promise<void> terminal;
  PredictSystem prediction{
    settings,
    dataset,
    model,
    {.device = 0, .maximum_width = 8U, .maximum_height = 8U},
    [](DirectComputeConfiguration) { return std::make_unique<OutputPredictRuntime>(); },
    [&](PredictSystem::event_type event) {
      if (const auto* changed = std::get_if<PredictChanged>(&event);
          changed && changed->snapshot.operation.terminal.outcome ==
                         contracts::ComputeOperationOutcome::Succeeded)
        test::release_test_promise(terminal);
      else if (std::holds_alternative<PredictFailed>(event))
        test::release_test_promise(terminal);
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  contracts::PredictWorkflowIntent intent;
  intent.saving.compiled_enabled = saving;
  intent.saving.single_enabled = saving;
  intent.saving.compiled_percent = 1;
  static_cast<void>(prediction.Start(intent));
  test::await_test_promise(terminal, "prediction output terminal");
  const auto snapshot = prediction.snapshot();
  REQUIRE(snapshot.operation.terminal.outcome == contracts::ComputeOperationOutcome::Succeeded);
  CHECK(snapshot.operation.terminal.completed == (compiled ? 2U : 1U));
  REQUIRE_FALSE(snapshot.operation.output.directory.empty());
  CHECK(std::filesystem::is_directory(snapshot.operation.output.directory));
  CHECK(snapshot.operation.output.completed_samples == (saving ? 1U : 0U));
  CHECK(snapshot.operation.output.artifacts.size() == (json ? 1U : 0U));
  if (json)
    CHECK(std::filesystem::is_regular_file(snapshot.operation.output.artifacts.front()));
  if (saving) {
    CHECK(std::filesystem::is_regular_file(snapshot.operation.output.recent_sample));
    if (!compiled)
      CHECK(std::filesystem::path(snapshot.operation.output.recent_sample).filename() ==
            "sample.png");
    int width = 0, height = 0, channels = 0;
    REQUIRE(stbi_info(snapshot.operation.output.recent_sample.c_str(), &width, &height, &channels));
    CHECK(width == 16);
    CHECK(height == 16);
  }
}

TEST_CASE("impossible compiled saving under inference limit fails before reservation",
          "[controller][systems][predict][output]") {
  const test::ScopedTempDir root("predict-impossible-limit");
  ApplicationDataFixture fixture{root.path()};
  fixture.PrepareModel(contracts::FeatureId::Predict);
  auto [settings, unused_dataset, model] = fixture.systems();
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back({"workflows.predict.request.limit_images",
                          mmltk::frameworks::serialization::wire::FlatValue{std::uint64_t{9}}});
  static_cast<void>(settings.Update(std::move(edit)));
  DatasetSystem dataset{settings, [] { return std::make_unique<OutputDatasetRuntime>(); }};
  std::promise<void> failed;
  std::atomic_size_t constructions = 0;
  PredictSystem prediction{settings,
                           dataset,
                           model,
                           {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
                           [&](DirectComputeConfiguration) {
                             ++constructions;
                             return std::make_unique<OutputPredictRuntime>();
                           },
                           [&](PredictSystem::event_type event) {
                             if (std::holds_alternative<PredictFailed>(event))
                               test::release_test_promise(failed);
                           },
                           [](int, int) { return DirectComputeConfiguration{}; }};
  static_cast<void>(prediction.Start({}));
  test::await_test_promise(failed, "prediction impossible saving count");
  CHECK(constructions == 0U);
  CHECK(prediction.snapshot().operation.output.directory.empty());
  CHECK_FALSE(std::filesystem::exists(root / "prediction"));
}

TEST_CASE("receiver retirement outlives concurrent preview pool destruction",
          "[controller][gpu][custody]") {
  auto [execution, context] = gpu::test_support::IsolatedTestDevice{select_preview_device()};
  auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(
      detail::PredictionPreviewPool::kSlotCapacity + 2U);
  PredictionReceiverFault fault;
  fault.enabled = fault.terminal = true;
  const ScopedPredictionReceiverFault registration{fault};
  const auto operations = PredictionReceiverFault::Operations();
  auto pool =
      std::make_unique<detail::PredictionPreviewPool>(execution, context, operations, authority);
  std::array<std::uint8_t, 48U> pixels;
  pixels.fill(127U);
  auto input = PredictionSource::Decoded({4U, 4U}, pixels);
  auto& decoded = input.custody();
  std::weak_ptr<void> retained = decoded;
  auto raw = pool->Capture(input.pixels(), {}, {}, input.classes(), 1);
  REQUIRE(raw);
  auto draw = test::launch_async([raw, context] {
    try {
      gpu::SystemImageRuntime runtime({.device = 0,
                                       .context_mode = gpu::DeviceContextMode::Isolated,
                                       .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                       .adopted_context = context});
      auto candidate = runtime.AcquireOutput();
      raw->Draw(runtime, candidate);
    } catch (...) {
      return std::current_exception();
    }
    return std::exception_ptr{};
  });
  const test::ScopedTestCleanup release{[&] {
    fault.upload.Release();
    if (draw.valid())
      draw.wait();
  }};
  REQUIRE(fault.upload.WaitEntered(std::chrono::seconds{2}));
  CHECK_FALSE(pool->HasUnsafeSourceCustody());
  raw.reset();
  decoded.reset();
  pool.reset();  // the receiver transaction, not this replaceable shell, owns the fact
  CHECK(authority->admission_open());
  // The source frame and the in-flight composition reserve independent
  // custody. Terminal composition retains the real frame, including its lease.
  CHECK(authority->fact().reservations == 2U);
  fault.upload.Release();
  const auto failure = test::await_test_future(draw, "receiver completion after pool destruction");
  CHECK(gpu::is_image_execution_failure(failure));
  CHECK_FALSE(authority->admission_open());
  CHECK(authority->fact().occupancy == 1U);
  CHECK(authority->fact().reservations == 1U);
  CHECK_FALSE(retained.expired());
  for (unsigned attempt = 0U; attempt < 4U; ++attempt)
    CHECK_THROWS(detail::PredictionPreviewPool(execution, context, operations, authority));
  CHECK(authority->fact().occupancy == 1U);
}

TEST_CASE(
    "late receiver custody seals Predict admission while optional visual failure preserves "
    "semantic success",
    "[controller][systems][predict][custody]") {
  const bool terminal = GENERATE(false, true);
  PreparedModelFixture fixture{"predict-late-receiver", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  auto gate = std::make_shared<test::StopGate>(true);
  auto fault = std::make_shared<PredictionReceiverFault>();
  fault->terminal = terminal;
  const ScopedPredictionReceiverFault registration{*fault};
  std::atomic_size_t constructions = 0U;
  std::promise<void> first_frame, first_done, second_done, visual_failure, recovered;
  {
    PredictSystem prediction{
      settings,
      dataset,
      model,
      {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
      [&](DirectComputeConfiguration) {
        ++constructions;
        return std::make_unique<FakePredictRuntime>(
            PredictionScenario{.compute = {.gate = gate}, .receiver_fault = fault});
      },
      [&](PredictSystem::event_type event) {
        if (const auto* changed = std::get_if<PredictChanged>(&event)) {
          const auto& state = changed->snapshot;
          if (!state.operation.active) {
            if (state.operation.generation_frontier == 1U)
              test::release_test_promise(first_done);
            if (state.operation.generation_frontier == 2U)
              test::release_test_promise(second_done);
          }
        }
        if (std::holds_alternative<VisualSourceChanged>(event)) {
          const auto state = prediction.snapshot();
          if (state.frame.valid() && state.operation.generation_frontier == 1U)
            test::release_test_promise(first_frame);
          if (state.operation.generation_frontier == 3U && state.frame.revision > 1U)
            test::release_test_promise(recovered);
        }
        if (std::holds_alternative<PredictFailed>(event))
          test::release_test_promise(visual_failure);
      },
      [](int, int) { return DirectComputeConfiguration{}; }};
    const test::ScopedTestCleanup stop{[&] {
      fault->upload.Release();
      prediction.Shutdown();
    }};
    static_cast<void>(prediction.Start({}));
    test::await_test_promise(first_frame, "initial retained Predict image");
    test::await_test_promise(first_done, "initial semantic completion");
    const auto retained = prediction.snapshot().frame;
    fault->enabled = true;
    static_cast<void>(prediction.Start({}));
    REQUIRE(fault->upload.WaitEntered(std::chrono::seconds{2}));
    test::await_test_promise(second_done, "semantic completion before receiver outcome");
    // CLEANUP-IGNORE: Semantic success and retained frame identity are intentionally checked before and after a late visual failure.
    CHECK(prediction.snapshot().operation.terminal.outcome ==
          contracts::ComputeOperationOutcome::Succeeded);
    CHECK(prediction.snapshot().frame == retained);
    REQUIRE(fault->retirement);
    CHECK(fault->retirement->admission_open());
    fault->upload.Release();
    test::await_test_promise(visual_failure, "late receiver failure");
    // CLEANUP-IGNORE: Semantic success and retained frame identity are intentionally checked before and after a late visual failure.
    CHECK(prediction.snapshot().operation.terminal.outcome ==
          contracts::ComputeOperationOutcome::Succeeded);
    CHECK(prediction.snapshot().frame == retained);
    CHECK(fault->retirement->admission_open() == !terminal);
    if (terminal) {
      CHECK(fault->retirement->fact().occupancy == 1U);
      for (unsigned attempt = 0U; attempt < 4U; ++attempt)
        CHECK_THROWS_AS(prediction.Start({}), contracts::UnavailableError);
      CHECK_FALSE(fault->decoded.expired());
    } else {
      fault->enabled = false;
      static_cast<void>(prediction.Start({}));
      test::await_test_promise(recovered, "safely settled visual recovery");
      CHECK(prediction.snapshot().frame.revision > retained.revision);
      CHECK(fault->retirement->fact().occupancy == 0U);
    }
    CHECK(constructions == 1U);
  }
  CHECK(fault->decoded.expired() == !terminal);
  if (terminal) {
    const auto facts = fault->retirement->fact();
    CHECK(facts.occupancy == 1U);
    CHECK(facts.occupancy + facts.reservations <=
          detail::PredictionPreviewPool::kSlotCapacity + 4U);
  }
}

TEST_CASE("prediction preview refusal preserves successful inference completion",
          "[controller][systems][compute]") {
  PreparedModelFixture fixture{"prediction-preview-refusal", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  auto gate = std::make_shared<test::StopGate>(true);
  std::promise<control::PredictSnapshot> completed;
  std::promise<PredictFailed> preview_failed;
  PredictSystem prediction{settings,
                           dataset,
                           model,
                           {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
                           [gate](DirectComputeConfiguration) {
                             return std::make_unique<FakePredictRuntime>(PredictionScenario{
                               .compute = {.gate = gate}, .refuse_preview = true});
                           },
                           [&](PredictSystem::event_type event) {
                             if (auto* failure = std::get_if<PredictFailed>(&event))
                               preview_failed.set_value(std::move(*failure));
                             if (auto* changed = std::get_if<PredictChanged>(&event);
                                 changed && !changed->snapshot.operation.active)
                               completed.set_value(std::move(changed->snapshot));
                           },
                           [](int, int) { return DirectComputeConfiguration{}; }};
  static_cast<void>(prediction.Start({}));
  const auto failure = test::await_test_promise(preview_failed, "prediction preview refusal");
  CHECK(failure.snapshot.operation.terminal.outcome != contracts::ComputeOperationOutcome::Failed);
  const auto terminal =
      test::await_test_promise(completed, "prediction completion after preview refusal");
  CHECK(terminal.operation.terminal.outcome == contracts::ComputeOperationOutcome::Succeeded);
  CHECK(terminal.operation.terminal.completed == 2U);
  CHECK(terminal.operation.terminal.output == "result");
}

TEST_CASE("prediction raw custody is bounded under retained readers and preserves pixels",
          "[controller][gpu]") {
  using namespace mmltk::controller;
  const auto execution = select_preview_device();
  const auto classes = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
      std::vector<std::string>{"first", "last"});
  const std::array<float, 12U> pixels{1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1};
  auto input = PredictionSource::Device(execution, {2U, 2U}, pixels, {}, classes);
  std::optional<detail::PredictionPreviewPool> pool;
  gpu::DeviceContext context(0, gpu::cuda_image_copy_backend(), gpu::DeviceContextMode::Isolated,
                             execution.placement.numa_node, execution);
  using Transfers = detail::PredictionPreviewPool::TransferOperations;
  for (const auto& incomplete : {Transfers{.copy = nullptr}, Transfers{.record = nullptr},
                                 Transfers{.settle = nullptr}, Transfers{.register_host = nullptr}})
    CHECK_THROWS_AS(detail::PredictionPreviewPool(execution, context, incomplete),
                    std::invalid_argument);
  pool.emplace(execution, context);
  std::array<std::shared_ptr<const detail::PredictionPreviewFrame>, 3U> readers;
  for (auto& reader : readers) {
    reader = pool->Capture(input.pixels(), {}, {}, classes, 2);
    REQUIRE(reader);
  }
  CHECK_FALSE(pool->Capture(input.pixels(), {}, {}, classes, 2));
  CHECK_FALSE(pool->Capture({}, {}, {}, classes, 2));  // Exhaustion precedes source validation.
  // CLEANUP-IGNORE: Runtime construction and output acquisition precede distinct successful and rejected draw operations with different custody expectations.
  gpu::SystemImageRuntime runtime({.device = 0,
                                   .context_mode = gpu::DeviceContextMode::Isolated,
                                   .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                   .adopted_context = context});
  auto candidate = runtime.AcquireOutput();
  readers[0]->Draw(runtime, candidate);
  const auto complete = runtime.CommitOutput(std::move(candidate));
  REQUIRE(complete.valid());
  gpu::SystemImageRuntime::OutputCandidate invalid_candidate;
  CHECK_THROWS_AS(readers[0]->Draw(runtime, invalid_candidate), std::invalid_argument);
  CHECK(runtime.Completed().revision() == complete.revision());
  auto image = complete.Borrow();
  const auto rgba = read_two_by_two_rgba(image.plane(0U).plane());
  CHECK(rgba == std::array<std::uint8_t, 16U>{255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255,
                                              255, 255, 255});
  // A replacement renderer rejects a pending old-context frame before touching its candidate.
  gpu::DeviceContext replacement_context(0, gpu::cuda_image_copy_backend(),
                                         gpu::DeviceContextMode::Isolated,
                                         execution.placement.numa_node, execution);
  gpu::SystemImageRuntime replacement({.device = 0,
                                       .context_mode = gpu::DeviceContextMode::Isolated,
                                       .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                       .adopted_context = replacement_context});
  CHECK(readers[0]->CompatibleWith(runtime));
  CHECK_FALSE(readers[0]->CompatibleWith(replacement));
  gpu::SystemImageRuntime::OutputCandidate untouched;
  CHECK_THROWS_AS(readers[0]->Draw(replacement, untouched), std::runtime_error);
  CHECK_FALSE(replacement.Completed().valid());
  CHECK(runtime.Completed().revision() == complete.revision());
  detail::PredictionPreviewPool replacement_pool(execution, replacement_context);
  auto next = replacement_pool.Capture(input.pixels(), {}, {}, classes, 2);
  REQUIRE(next);
  CHECK(next->CompatibleWith(replacement));
  auto next_candidate = replacement.AcquireOutput();
  next->Draw(replacement, next_candidate);
  CHECK(replacement.CommitOutput(std::move(next_candidate)).valid());
  readers[1].reset();
  auto latest = pool->Capture(input.pixels(), {}, {}, classes, 2);
  REQUIRE(latest);
  auto invalid = execution;
  invalid.device = std::numeric_limits<int>::max();
  CHECK_THROWS_AS(detail::PredictionPreviewPool(invalid, context), std::invalid_argument);
  std::vector<rf::Prediction> excessive(contracts::kAnnotationObjectCapacity + 1U);
  readers[2].reset();
  CHECK_THROWS_AS(pool->Capture(input.pixels(), excessive, {}, classes, 2), std::invalid_argument);
  {
    auto missing = input.pixels();
    missing.chw = nullptr;
    CHECK_THROWS_AS(pool->Capture(missing, {}, {}, classes, 2), std::invalid_argument);
    auto mixed = input.pixels();
    const std::array<std::uint8_t, 12> rgb{};
    mixed.rgb8 = rgb.data();
    CHECK_THROWS_AS(pool->Capture(mixed, {}, {}, classes, 2), std::invalid_argument);
    auto unowned = input.pixels();
    unowned.custody.reset();
    CHECK_THROWS_AS(pool->Capture(unowned, {}, {}, classes, 2), std::invalid_argument);
  }
  gpu::DeviceContext other(0, gpu::cuda_image_copy_backend());
  other.Bind();
  CUcontext before = nullptr;
  REQUIRE(cuCtxGetCurrent(&before) == CUDA_SUCCESS);
  latest.reset();
  readers = {};
  pool.reset();
  CUcontext after = nullptr;
  REQUIRE(cuCtxGetCurrent(&after) == CUDA_SUCCESS);
  CHECK(after == before);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
}

TEST_CASE("prediction transfer faults settle or retain exact source custody", "[controller][gpu]") {
  const auto execution = select_preview_device();
  const auto classes = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
      std::vector<std::string>{"object"});
  const std::array<float, 12U> pixels{};
  auto input = PredictionSource::Device(execution, {2U, 2U}, pixels,
                                        {{.class_reference = 0, .score = .7F}}, classes);
  auto& custody = input.custody();
  const std::weak_ptr<void> lifetime = custody;
  const auto& annotations = input.annotations();
  const auto& predictions = input.detections();
  gpu::DeviceContext context(0, gpu::cuda_image_copy_backend(), gpu::DeviceContextMode::Isolated,
                             execution.placement.numa_node, execution);
  PredictionTransferFault fault;
  const auto operations = PredictionTransferFault::Operations();
  auto pool = std::make_unique<app::detail::PredictionPreviewPool>(execution, context, operations);
  auto wrong_domain = predictions;
  wrong_domain.front().class_domain =
      mmltk::backend::data::catalog::ClassReferenceDomain::RawOutputSlot;
  CHECK_THROWS_AS(pool->Capture(input.pixels(), wrong_domain, annotations, classes, 1),
                  std::invalid_argument);
  CHECK(fault.copies == 0);
  for (int stage : {1, 2, 3, 4, 5}) {
    fault.Reset({.fail_copy = stage < 5 ? stage : 0, .fail_record = stage == 5});
    CHECK_THROWS_AS(pool->Capture(input.pixels(), predictions, annotations, classes, 1),
                    std::runtime_error);
    CHECK(fault.settlements == 1);
    CHECK(custody.use_count() == 1);
    fault.Reset();
    auto recovered = pool->Capture(input.pixels(), predictions, annotations, classes, 1);
    REQUIRE(recovered);
    CHECK(fault.settlements == 0);
  }
  fault.Reset({.fail_copy = 2, .fail_settle = true});
  int stopped = 0;
  auto stopping = input.pixels();
  stopping.stop_source = &CountPredictionSourceStop;
  stopping.source_control = &stopped;
  CHECK_THROWS_AS(pool->Capture(std::move(stopping), predictions, annotations, classes, 1),
                  ml::CudaOperationError);
  CHECK(stopped == 1);
  CHECK(pool->HasUnsafeSourceCustody());
  const auto attempted = fault.copies;
  CHECK_THROWS(pool->Capture(input.pixels(), predictions, annotations, classes, 1));
  CHECK(fault.copies == attempted);
  custody.reset();
  CHECK_FALSE(lifetime.expired());
  pool.reset();
  CHECK_FALSE(lifetime.expired());
  fault.Reset();
}

TEST_CASE("preview slot reuse orders cross-stream writes and preserves fault custody",
          "[controller][gpu]") {
  const bool decoded = GENERATE(false, true);
  const auto execution = select_preview_device();
  test::ScopedTestStream first, second;
  const auto classes = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
      std::vector<std::string>{"object"});
  const std::array<float, 12> pixels{};
  const std::array<std::uint8_t, 12> rgb{};
  auto input =
      PredictionSource::Device(execution, {2U, 2U}, pixels, {{.class_reference = 0}}, classes);
  auto bytes = PredictionSource::Decoded({2U, 2U}, rgb, classes);
  auto custody = std::make_shared<std::pair<std::shared_ptr<void>, std::shared_ptr<void>>>(
      input.custody(), bytes.custody());
  gpu::DeviceContext context(0, gpu::cuda_image_copy_backend(), gpu::DeviceContextMode::Isolated,
                             execution.placement.numa_node, execution);
  PredictionTransferFault fault;
  for (int stage : {0, 1, 2, 3, 4}) {
    fault.Reset();
    app::detail::PredictionPreviewPool pool(execution, context,
                                            PredictionTransferFault::Operations(), {}, 1U);
    auto capture = [&](cudaStream_t stream) {
      auto source = (decoded ? bytes : input).pixels();
      source.stream = reinterpret_cast<std::uintptr_t>(stream);
      source.custody = custody;
      return pool.Capture(std::move(source), input.detections(), input.annotations(), classes, 1);
    };
    auto previous = capture(first.get());
    REQUIRE(previous);
    previous.reset();  // The peer copy need not have completed or been drawn.
    fault.Reset({.fail_copy = stage == 2 || stage == 4 ? 1 : 0,
                 .fail_record = stage == 3,
                 .fail_settle = stage == 4,
                 .fail_wait = stage == 1});
    if (stage == 0) {
      REQUIRE(capture(second.get()));
      CHECK(fault.settlements == 0);
    } else if (stage == 4) {
      CHECK_THROWS_AS(capture(second.get()), ml::CudaOperationError);
      CHECK(pool.HasUnsafeSourceCustody());
    } else {
      CHECK_THROWS_AS(capture(second.get()), std::runtime_error);
      CHECK(fault.settlements == 1);
      CHECK_FALSE(pool.HasUnsafeCustody());
    }
    CHECK(fault.waits == 1);
    CHECK(fault.waited_stream == second.get());
    fault.Reset();
    if (stage != 4)
      REQUIRE(capture(first.get()));
  }
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
}

TEST_CASE("preview recapture invalidates retained scratch and destination regions",
          "[controller][gpu]") {
  const bool decoded = GENERATE(false, true);
  PredictionReceiverFixture receiver;
  const auto& execution = receiver.device.execution;
  const int device_count = test::checked_cuda_device_count();
  REQUIRE(device_count > 0);
  const auto other = device_count > 1 ? gpu::resolve_device_execution(
                                            1, mmltk::common::system::NumaTopology::Capture())
                                      : execution;
  if (device_count < 2)
    WARN("Only one CUDA GPU is visible; physical source-device rebinding remains unverified");
  auto& context = receiver.device.context;
  auto& fault = receiver.fault;
  detail::PredictionPreviewPool pool(execution, context, PredictionReceiverFault::Operations(), {},
                                     1U);
  // CLEANUP-IGNORE: Independent Predict and Validate composition scenarios retain their own runtime, composition and catalog; source and allocation checks differ.
  gpu::SystemImageRuntime runtime({.device = 0,
                                   .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                   .output_buffer_count = 2U,
                                   .adopted_context = context});
  Composition retained;
  const auto classes = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
      std::vector<std::string>{"sample"});
  const detail::PredictionPreviewFrame* slot = nullptr;
  for (std::uint32_t generation = 0U; generation < 3U; ++generation) {
    const auto side = generation == 1U ? 3U : 2U;
    const auto count = side * side;
    std::vector<float> pixels(count * 3U, 0.0F);
    std::fill_n(pixels.begin() + generation * count, count, 1.0F);
    std::vector<std::uint8_t> rgb(count * 3U, 0U);
    for (std::size_t pixel = 0U; pixel < count; ++pixel)
      rgb[pixel * 3U + generation] = 255U;
    const bool bytes = decoded != (generation == 1U);
    const auto& source_execution = generation == 1U ? other : execution;
    auto source =
        bytes ? PredictionSource::Decoded({side, side}, rgb, classes)
              : PredictionSource::Device(source_execution, {side, side}, pixels, {}, classes);
    auto frame = pool.Capture(source.pixels(source_execution.device), {}, source.annotations(),
                              classes, 1, {}, true);
    REQUIRE(frame);
    if (slot)
      CHECK(frame.get() == slot);  // Weak preparation records cannot occupy a raw slot.
    slot = frame.get();
    const std::array regions{Composition::Region{frame, {0U, 0U, 4U, 4U}}};
    for (unsigned publication = 0U; publication < 2U; ++publication) {
      auto candidate = runtime.AcquireOutput();
      Composition::Draw(runtime, candidate, {4U, 4U}, regions, {}, &retained);
      // CLEANUP-IGNORE: The completed output and borrowed view retain separate lifetimes through each scenario-specific device copy and allocation check.
      auto completed = runtime.CommitOutput(std::move(candidate));
      auto image = completed.Borrow();
      context.Bind();
      const auto clean = image.plane(0U).plane();
      std::array<std::array<std::uint8_t, 4U>, 16U> actual{};
      MMLTK_REQUIRE_CUDA(cudaMemcpy2D(actual.data(), 16U, reinterpret_cast<const void*>(clean.data),
                                      clean.descriptor.pitch_bytes, 16U, 4U,
                                      cudaMemcpyDeviceToHost));
      std::array<std::uint8_t, 4U> expected{0, 0, 0, 255};
      expected[generation] = 255U;
      CHECK(std::ranges::all_of(actual, [&](auto pixel) { return pixel == expected; }));
      CHECK(fault.draws == generation + 1U);
    }
  }
}

TEST_CASE(
    "decoded compact preview retains bytes through retry and release without widening admission",
    "[controller][gpu]") {
  // CLEANUP-IGNORE: Shared receiver fixture owns construction; these aliases retain each scenario's local resource names.
  PredictionReceiverFixture receiver;
  const auto& execution = receiver.device.execution;
  auto& context = receiver.device.context;
  auto& fault = receiver.fault;
  PredictionTransferFault transfer;
  auto operations = PredictionReceiverFault::Operations();
  operations.copy = PredictionTransferFault::Operations().copy;
  detail::PredictionPreviewPool pool(execution, context, operations, {}, 1U);
  gpu::SystemImageRuntime runtime({.device = 0,
                                   .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                   .adopted_context = context});
  const auto classes = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
      std::vector<std::string>{"object"});
  // Odd 3P puts every typed annotation after required alignment padding.
  constexpr VisualExtent extent{3U, 3U};
  std::array<std::uint8_t, 27U> rgb{};
  for (std::size_t index = 0U; index < rgb.size(); ++index)
    rgb[index] = static_cast<std::uint8_t>(index * 9U);
  auto decoded = PredictionSource::Decoded(extent, rgb, classes);
  const std::array<float, 27U> unused{};
  const std::array<std::uint8_t, 9U> mask{1, 0, 0, 0, 1, 0, 0, 0, 1};
  auto annotations =
      PredictionSource::Device(execution, extent, unused,
                               {{.class_reference = 0, .bbox_xyxy = {0, 0, 2, 2}}}, classes, mask);
  auto custody = std::make_shared<std::pair<std::shared_ptr<void>, std::shared_ptr<void>>>(
      decoded.custody(), annotations.custody());
  std::weak_ptr<void> lifetime = decoded.custody();
  rf::Prediction gt{.class_reference = 0};
  gt.mask.runs.emplace_back(0U, 9U);
  const std::array ground_truth{gt};
  auto source = decoded.pixels();
  source.custody = custody;
  auto frame = pool.Capture(std::move(source), annotations.detections(), annotations.annotations(),
                            classes, 1, ground_truth, true);
  REQUIRE(frame);
  custody.reset();
  decoded.custody().reset();
  annotations.custody().reset();
  fault.draw_failures_remaining = 1U;
  {
    auto candidate = runtime.AcquireOutput();
    CHECK_THROWS(frame->Draw(runtime, candidate));
  }
  CHECK_FALSE(lifetime.expired());
  CHECK(fault.uploaded_bytes == rgb.size());
  const auto storage = fault.upload_destination.load();
  REQUIRE(transfer.copies == 4);
  CHECK(transfer.destinations[0] == storage + 28U);
  CHECK(transfer.destinations[1] == storage + 44U);
  CHECK(transfer.destinations[2] == storage + 48U);
  CHECK(transfer.destinations[3] == storage + 52U);
  CHECK(transfer.copy_bytes == std::array<std::size_t, 4U>{16U, 4U, 4U, 9U});
  CHECK(transfer.destinations[0] % alignof(float) == 0U);
  CHECK(transfer.destinations[1] % alignof(std::int32_t) == 0U);
  const auto staging = fault.upload_staging.load();
  for (unsigned draw = 0U; draw < 3U; ++draw) {
    auto candidate = runtime.AcquireOutput();
    const std::array regions{Composition::Region{frame, {0U, 0U, 3U, 3U}}};
    Composition::Draw(runtime, candidate, extent, regions,
                      {.prediction_boxes = false,
                       .prediction_masks = true,
                       .ground_truth_masks = true,
                       .complementary_layers = true});
    auto complete = runtime.CommitOutput(std::move(candidate));
    CHECK(lifetime.expired());
    auto image = complete.Borrow();
    context.Bind();
    std::array<std::uint8_t, 36U> pixels{}, semantic{};
    for (std::size_t layer = 0U; layer < 2U; ++layer) {
      const auto plane = image.plane(layer).plane();
      MMLTK_REQUIRE_CUDA(cudaMemcpy2D(
          layer == 0U ? pixels.data() : semantic.data(), 12U, reinterpret_cast<void*>(plane.data),
          plane.descriptor.pitch_bytes, 12U, 3U, cudaMemcpyDeviceToHost));
    }
    for (std::size_t pixel = 0U; pixel < 9U; ++pixel) {
      for (std::size_t channel = 0U; channel < 3U; ++channel)
        CHECK(pixels[pixel * 4U + channel] == rgb[pixel * 3U + channel]);
      CHECK(pixels[pixel * 4U + 3U] == 255U);
      CHECK(semantic[pixel * 4U + 3U] == 96U);
      if (mask[pixel])
        for (std::size_t channel = 0U; channel < 3U; ++channel)
          CHECK(semantic[pixel * 4U + channel] == 255U);
    }
  }
  CHECK(fault.uploads == 3U);  // RGB failure, RGB retry, and once-only ground truth.
  CHECK(fault.uploaded_bytes == rgb.size() * 2U + 2U * sizeof(std::uint32_t));
  CHECK(fault.upload_destination ==
        storage + 64U);  // Aligned pixels, boxes, confidence, labels, mask, and colors.
  CHECK(fault.upload_destination.load() % alignof(std::uint32_t) == 0U);
  // Pinned storage may grow for GT, but repeated settled draws never upload again.
  CHECK(staging != 0U);
  const auto retained_staging = fault.upload_staging.load() - rgb.size();
  frame.reset();
  auto tiny = PredictionSource::Decoded({1U, 1U}, std::array<std::uint8_t, 3U>{7U, 31U, 129U});
  auto next = pool.Capture(tiny.pixels(), {}, {}, tiny.classes(), 0);
  REQUIRE(next);
  {
    auto candidate = runtime.AcquireOutput();
    next->Draw(runtime, candidate);
  }
  CHECK(fault.upload_destination == storage);  // Existing raw high-water storage is reused.
  CHECK(fault.upload_staging == retained_staging);
  next.reset();
  // No GPU read is reachable for either former refusal: 12P first, then the
  // complete former 12P + annotations + scratch aggregate, even though RGB fits.
  auto oversized = tiny.pixels();
  oversized.width = 89478486U;
  CHECK_THROWS_AS(pool.Capture(oversized, {}, {}, tiny.classes(), 0), std::invalid_argument);
  oversized.width = 60000000U;
  CHECK_THROWS_AS(pool.Capture(oversized, {}, {}, tiny.classes(), 0, {}, true),
                  std::invalid_argument);
  oversized.width = 83000000U;
  CHECK_THROWS_AS(
      pool.Capture(oversized, annotations.detections(), annotations.annotations(), classes, 1),
      std::invalid_argument);
  CHECK(fault.uploads == 4U);
}

TEST_CASE("ordinary preview allocation refusal leaves its decoded source intact",
          "[controller][gpu]") {
  auto [execution, context] = gpu::test_support::IsolatedTestDevice{select_preview_device()};
  const auto operations = RefusePinnedRegistration();
  app::detail::PredictionPreviewPool pool(execution, context, operations);
  const std::array<std::uint8_t, 12U> pixels{255, 0, 0};
  // CLEANUP-IGNORE: Decoded pixels, weak custody, and class references remain local to distinct allocation-refusal and context-failure lifetime tests.
  auto input = PredictionSource::Decoded({2U, 2U}, pixels);
  auto& source = input.custody();
  const std::weak_ptr<void> source_lifetime = source;
  const auto& classes = input.classes();
  auto raw = pool.Capture(input.pixels(), {}, {}, classes, 1);
  REQUIRE(raw);
  source.reset();
  REQUIRE_FALSE(source_lifetime.expired());
  // CLEANUP-IGNORE: Runtime construction and output acquisition precede distinct successful and rejected draw operations with different custody expectations.
  gpu::SystemImageRuntime runtime({.device = 0,
                                   .context_mode = gpu::DeviceContextMode::Isolated,
                                   .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                   .adopted_context = context});
  auto candidate = runtime.AcquireOutput();
  CHECK_THROWS(raw->Draw(runtime, candidate));
  REQUIRE_FALSE(source_lifetime.expired());
  CHECK(input.pixels().rgb8[0] == 255U);
  candidate = {};
  app::detail::PredictionPreviewPool healthy(execution, context);
  auto retry = input.pixels();
  retry.custody = source_lifetime.lock();
  auto recovered = healthy.Capture(std::move(retry), {}, {}, classes, 1);
  REQUIRE(recovered);
  auto output = runtime.AcquireOutput();
  recovered->Draw(runtime, output);
  const auto completed = runtime.CommitOutput(std::move(output));
  auto view = completed.Borrow();
  const auto rgba = read_two_by_two_rgba(view.plane(0U).plane());
  CHECK(rgba[0] == 255U);
  CHECK(rgba[1] == 0U);
  CHECK(rgba[2] == 0U);
  CHECK(rgba[3] == 255U);
}

TEST_CASE("preview context failure retains initialized state and source before returning",
          "[controller][gpu][context]") {
  const bool query_failure = GENERATE(false, true);
  const bool terminal = GENERATE(false, true);
  enum class Stage {
    Capture,
    Draw,
    Destruction
  };
  const auto stage = GENERATE(Stage::Capture, Stage::Draw, Stage::Destruction);
  PredictionContextFault driver{query_failure ? PredictionContextFault::Failure::Query
                                : terminal    ? PredictionContextFault::Failure::RestoreAlways
                                              : PredictionContextFault::Failure::RestoreOnce};
  const auto api = driver.Api();
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  gpu::DeviceContext context(0, gpu::cuda_image_copy_backend(), gpu::DeviceContextMode::Isolated,
                             execution.placement.numa_node, execution);
  auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(
      detail::PredictionPreviewPool::kSlotCapacity);
  const detail::PredictionPreviewPool::TransferOperations operations{.context_api = api};
  auto pool =
      std::make_unique<detail::PredictionPreviewPool>(execution, context, operations, authority);
  const std::array<std::uint8_t, 12U> pixels{};
  // CLEANUP-IGNORE: Decoded pixels, weak custody, and class references remain local to distinct allocation-refusal and context-failure lifetime tests.
  auto input = PredictionSource::Decoded({2U, 2U}, pixels);
  auto& decoded = input.custody();
  const std::weak_ptr<void> retained = decoded;
  const auto& classes = input.classes();
  int stopped = 0;
  const auto capture = [&] {
    auto source = input.pixels();
    source.stop_source = &CountPredictionSourceStop;
    source.source_control = &stopped;
    return pool->Capture(std::move(source), {}, {}, classes, 1);
  };
  const test::ScopedTestCleanup disarm{[&] { driver.armed = false; }};
  if (stage == Stage::Destruction) {
    auto raw = capture();
    REQUIRE(raw);
  }
  const bool unsafe = query_failure || terminal;
  if (stage == Stage::Draw) {
    auto raw = capture();
    REQUIRE(raw);
    gpu::SystemImageRuntime runtime({.device = 0,
                                     .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                     .adopted_context = context});
    auto candidate = runtime.AcquireOutput();
    const test::ScopedTestCleanup disarm_draw{[&] { driver.armed = false; }};
    driver.armed = true;
    if (unsafe) {
      CHECK_THROWS_AS(raw->Draw(runtime, candidate), gpu::ImageStreamExecutionFailure);
      CHECK_THROWS(runtime.BeginWork());
      CHECK_FALSE(runtime.Retire().safe_to_destroy);
    } else {
      CHECK_THROWS_AS(raw->Draw(runtime, candidate), gpu::CudaContextFailure);
      CHECK_NOTHROW(runtime.BeginWork());
    }
    driver.armed = false;
    raw.reset();
    pool.reset();
  } else if (stage == Stage::Destruction) {
    driver.armed = true;
    pool.reset();
  } else {
    driver.armed = true;
    if (unsafe)
      CHECK_THROWS_AS(capture(), ml::CudaOperationError);
    else
      CHECK_THROWS_AS(capture(), gpu::CudaContextFailure);
    CHECK(stopped == (unsafe ? 1 : 0));
    if (unsafe) {
      const auto calls = driver.calls;
      CHECK_THROWS(capture());
      CHECK(driver.calls == calls);
    }
    pool.reset();
  }
  gpu::test_support::check_terminal_occupancy(*authority, unsafe);
  decoded.reset();
  // A destructor restore failure occurs after settled source custody releases.
  if (stage == Stage::Capture || query_failure)
    CHECK(retained.expired() == !unsafe);
  driver.armed = false;
}

TEST_CASE("Predict replacement pressure coalesces without overwriting its selected image",
          "[controller][systems][predict][gpu]") {
  PreparedModelFixture fixture{"predict-replacement-pressure", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  auto gate = std::make_shared<test::StopGate>(true);
  auto fault = std::make_shared<PredictionReceiverFault>();
  const ScopedPredictionReceiverFault registration{*fault};
  auto source_index = std::make_shared<std::atomic_int64_t>(0);
  std::array<std::promise<void>, 6U> done;
  std::array<std::promise<void>, 3U> images;
  std::promise<void> failed;
  std::atomic_size_t published = 0U;
  std::atomic_uint64_t last_revision = 0U;
  PredictSystem prediction{
    settings,
    dataset,
    model,
    {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
    [&](DirectComputeConfiguration) {
      return std::make_unique<FakePredictRuntime>(PredictionScenario{
        .compute = {.gate = gate}, .source_index = source_index, .labels = 1U});
    },
    [&](PredictSystem::event_type event) {
      if (const auto* changed = std::get_if<PredictChanged>(&event)) {
        const auto& snapshot = changed->snapshot;
        if (!snapshot.operation.active && snapshot.operation.generation_frontier <= done.size())
          test::release_test_promise(done[snapshot.operation.generation_frontier - 1U]);
      }
      if (std::holds_alternative<VisualSourceChanged>(event)) {
        const auto snapshot = prediction.ObserveSource();
        if (snapshot.frame.valid() && snapshot.frame.revision > last_revision.load()) {
          last_revision = snapshot.frame.revision;
          const auto index = published.fetch_add(1U);
          if (index < images.size())
            test::release_test_promise(images[index]);
        }
      }
      if (std::holds_alternative<PredictFailed>(event))
        test::release_test_promise(failed);
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  const test::ScopedTestCleanup stop{[&] { prediction.Shutdown(); }};
  const auto run = [&](std::size_t index) {
    source_index->store(static_cast<std::int64_t>(index));
    static_cast<void>(prediction.Start({}));
    test::await_test_promise(done[index], "Predict semantic completion under display pressure");
  };
  run(0U);
  test::await_test_promise(images[0U], "first Predict slot");
  auto old_reader = prediction.BorrowFrame();
  REQUIRE(old_reader.valid());
  run(1U);
  test::await_test_promise(images[1U], "selected Predict slot");
  const auto selected = prediction.snapshot();
  const auto pixels = [&] {
    auto borrowed = prediction.BorrowFrame();
    REQUIRE(borrowed.valid());
    const auto plane = borrowed.plane(0U).plane();
    borrowed.plane(0U).context().Bind();
    std::array<std::uint8_t, 64U> result{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy2D(result.data(), 16U, reinterpret_cast<void*>(plane.data),
                                    plane.descriptor.pitch_bytes, 16U, 4U, cudaMemcpyDeviceToHost));
    return result;
  };
  const auto selected_pixels = pixels();
  const auto check_metadata = [&] {
    const auto metadata = prediction.ImageSnapshot(selected.frame);
    REQUIRE(metadata);
    CHECK(metadata->frame == selected.frame);
    CHECK(metadata->frame.content ==
          VisualRegion{0U, 0U, selected.frame.extent.width, selected.frame.extent.height});
    CHECK(metadata->content_identity == selected.content_identity);
    CHECK(metadata->image_id == selected.image_id);
    REQUIRE(metadata->labels.size() == selected.labels.size());
    for (std::size_t index = 0U; index < selected.labels.size(); ++index) {
      CHECK(metadata->labels[index].name == selected.labels[index].name);
      CHECK(metadata->labels[index].box == selected.labels[index].box);
      CHECK(metadata->labels[index].confidence == selected.labels[index].confidence);
      CHECK(metadata->labels[index].class_reference == selected.labels[index].class_reference);
      CHECK(metadata->labels[index].class_domain == selected.labels[index].class_domain);
      CHECK(metadata->labels[index].color == selected.labels[index].color);
    }
  };
  fault->partial_draw = true;
  run(2U);
  run(3U);  // bounded latest-product replacement while the other output is held
  CHECK(published == 2U);
  CHECK(prediction.snapshot().frame == selected.frame);
  check_metadata();
  CHECK(pixels() == selected_pixels);
  old_reader = {};
  test::await_test_promise(failed, "partial replacement draw failure after reader release");
  CHECK(prediction.snapshot().frame == selected.frame);
  check_metadata();
  CHECK(pixels() == selected_pixels);
  fault->partial_draw = false;
  old_reader = prediction.BorrowFrame();
  run(4U);
  test::await_test_promise(images[2U], "successful replacement recovery");
  CHECK(prediction.snapshot().content_identity > selected.content_identity);
  CHECK(prediction.snapshot().frame.revision > selected.frame.revision);
  CHECK(prediction.BorrowFrame().valid());
  gate->Reset();
  static_cast<void>(prediction.Start({}));
  auto stopping = test::launch_async([&] { return prediction.Stop({}); });
  static_cast<void>(test::await_test_future(stopping, "Stop while old output remains borrowed"));
  test::await_test_promise(done[5U],
                           "cancelled Predict execution with both display roles occupied");
  CHECK_FALSE(prediction.snapshot().operation.active);
  CHECK(prediction.snapshot().operation.terminal.outcome ==
        contracts::ComputeOperationOutcome::Cancelled);
}

TEST_CASE("preview context construction publishes only after exact caller restoration",
          "[controller][gpu][context]") {
  using Failure = PredictionContextFault::Failure;
  const auto failure =
      GENERATE(Failure::None, Failure::Query, Failure::RestoreOnce, Failure::RestoreAlways);
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  const int devices = test::checked_cuda_device_count();
  REQUIRE(devices > 0);
  gpu::DeviceContext caller(devices > 1 ? 1 : 0, gpu::cuda_image_copy_backend());
  caller.Bind();
  PredictionContextFault driver{failure};
  driver.armed = true;
  driver.observe_candidate = true;
  CUcontext previous{};
  REQUIRE(cuCtxGetCurrent(&previous) == CUDA_SUCCESS);
  const auto api = driver.Api();
  auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(
      detail::PredictionPreviewPool::kSlotCapacity + 3U);
  // Existing current, in-flight and pending frames can reserve all five other slots.
  std::array<gpu::TerminalCudaRetirementLease, detail::PredictionPreviewPool::kSlotCapacity + 2U>
      frames;
  for (auto& lease : frames)
    lease = gpu::ReserveTerminalCudaLease(*authority);
  std::optional<gpu::DeviceContext> published;
  const auto create = [&] {
    published = detail::CreatePredictionPreviewContext(execution, authority, api);
  };
  if (failure == Failure::None)
    CHECK_NOTHROW(create());
  else
    CHECK_THROWS_AS(create(), gpu::CudaContextFailure);
  const bool terminal = failure == Failure::Query || failure == Failure::RestoreAlways;
  CHECK(published.has_value() == (failure == Failure::None));
  gpu::test_support::check_terminal_occupancy(*authority, terminal);
  CHECK(authority->fact().reservations == frames.size());
  CUcontext restored{};
  REQUIRE(cuCtxGetCurrent(&restored) == CUDA_SUCCESS);
  CHECK(restored == previous);
  if (failure == Failure::RestoreAlways) {
    REQUIRE(driver.candidate != previous);
    unsigned version{};
    CHECK(cuCtxGetApiVersion(driver.candidate, &version) == CUDA_SUCCESS);
  }
}
}  // namespace
}  // namespace mmltk::controller

namespace mmltk::controller {
TEST_CASE("preview source rebinding preserves borrowed frames through a failed replacement",
          "[controller][gpu]") {
  const auto [receiver_execution, alternate, count] = gpu::test_support::test_device_pair();
  if (count < 2)
    WARN("Only one CUDA GPU is visible; cross-device borrowed-frame custody remains unverified");
  gpu::DeviceContext receiver(0, gpu::cuda_image_copy_backend(), gpu::DeviceContextMode::Isolated,
                              receiver_execution.placement.numa_node, receiver_execution);
  gpu::SystemImageRuntime runtime({.device = 0,
                                   .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                   .adopted_context = receiver});
  static thread_local CUdeviceptr last_destination = 0;
  static thread_local bool refuse_context = false;
  const detail::PredictionPreviewPool::TransferOperations operations{
    .copy =
        [](CUdeviceptr target, CUcontext receiver_context, CUdeviceptr source,
           CUcontext source_context, std::size_t bytes, CUstream stream) {
          last_destination = target;
          return cuMemcpyPeerAsync(target, receiver_context, source, source_context, bytes, stream);
        },
    .source_context =
        [](const gpu::DeviceExecution& execution) {
          if (refuse_context)
            throw std::runtime_error("ordinary source context refusal");
          return gpu::DeviceContext(execution.device, gpu::cuda_image_copy_backend(),
                                    gpu::DeviceContextMode::PrimaryInterop,
                                    execution.placement.numa_node, execution);
        }};
  const test::ScopedTestCleanup disarm{[&] { refuse_context = false; }};
  detail::PredictionPreviewPool pool(receiver_execution, receiver, operations, {}, 2U);
  const auto classes = std::make_shared<const mmltk::backend::data::catalog::ClassCatalog>(
      std::vector<std::string>{"sample"});
  const std::array<float, 12> red{1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
  const std::array<float, 12> green{0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0};
  auto first =
      test_support::PredictionSource::Device(receiver_execution, {2U, 2U}, red, {}, classes);
  auto second = test_support::PredictionSource::Device(alternate, {2U, 2U}, green, {}, classes);
  const auto capture = [&](auto& source, int device) {
    return pool.Capture(source.pixels(device), {}, source.annotations(), classes, 1, {}, true);
  };
  auto borrowed = capture(first, receiver_execution.device);
  REQUIRE(borrowed);
  auto free = capture(second, alternate.device);
  REQUIRE(free);
  CHECK(free.get() != borrowed.get());
  const auto slot = free.get();
  const std::weak_ptr<const detail::PredictionPreviewFrame> retained_slot = free;
  const auto allocation = last_destination;
  free.reset();
  auto rebound = capture(first, receiver_execution.device);
  REQUIRE(rebound);
  CHECK(rebound.get() == slot);
  rebound.reset();
  CHECK_THROWS(capture(second, 999999));
  CHECK_FALSE(pool.HasUnsafeCustody());
  CHECK_FALSE(retained_slot.expired());
  CHECK(last_destination == allocation);
  if (count > 1) {
    refuse_context = true;
    CHECK_THROWS(capture(second, alternate.device));
    refuse_context = false;
    CHECK_FALSE(retained_slot.expired());
    CHECK_FALSE(pool.HasUnsafeCustody());
  }
  auto prior_retry = capture(first, receiver_execution.device);
  REQUIRE(prior_retry);
  CHECK(prior_retry.get() == slot);
  CHECK(last_destination == allocation);
  prior_retry.reset();
  // The still-borrowed first slot retains its own source identity and red pixels.
  const std::array regions{Composition::Region{borrowed, {0U, 0U, 2U, 2U}}};
  auto candidate = runtime.AcquireOutput();
  Composition::Draw(runtime, candidate, {2U, 2U}, regions, {});
  // CLEANUP-IGNORE: The completed output and borrowed view retain separate lifetimes through each scenario-specific device copy and allocation check.
  auto displayed = runtime.CommitOutput(std::move(candidate));
  auto image = displayed.Borrow();
  receiver.Bind();
  const auto actual = read_two_by_two_rgba(image.plane(0U).plane());
  CHECK(actual == std::array<std::uint8_t, 16>{255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255,
                                               0, 0, 255});
  auto retry = capture(second, alternate.device);
  REQUIRE(retry);
  CHECK(retry.get() == slot);
  CHECK(last_destination == allocation);
}
}  // namespace mmltk::controller
