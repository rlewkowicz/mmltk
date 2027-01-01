#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "backend/data/catalog/tests/keypoint_schema_fixture.h"
#include "controller/subsystems/system/prediction/detail/prediction_output.h"
#include "prediction_test_support.h"
#include "controller/subsystems/system/tests/application_data_test_support.h"
#include "frameworks/serialization/reflected_cbor.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "test_support/image_test_utils.hpp"
#include <stb_image_write.h>
#include "pch_std.h"
#include "controller/subsystems/system/detail/rendered_sample.h"
#include "pch_json.h"
#include "backend/media/video/video_file_source.h"
#include "test_support/process/subprocess_test_utils.hpp"

namespace {
namespace test = mmltk::testsupport;
namespace categories = mmltk::backend::data::catalog;
namespace media = mmltk::backend::media::video;
namespace gpu = mmltk::frameworks::gpu;
namespace rfdetr = mmltk::backend::models::rfdetr;
using namespace mmltk::controller;
using namespace mmltk::controller::test_support;

auto begin_video_samples(detail::PredictionOutput& output) {
  auto catalog =
      std::make_shared<const categories::ClassCatalog>(std::vector<std::string>{"frame"});
  output.Begin(
      {.class_catalog = catalog, .class_domain = categories::ClassReferenceDomain::Foreground});
  return catalog;
}

void capture_decoded_sample(detail::PredictionOutput& output, int index,
                            const std::shared_ptr<const categories::ClassCatalog>& catalog) {
  std::vector<std::uint8_t> pixels(16U * 16U * 3U, 80U);
  auto source = PredictionSource::Decoded({16, 16}, pixels, catalog);
  REQUIRE(output.Capture({.dataset_index = index}, source.pixels(0), source.annotations()));
}

TEST_CASE(
    "Predict publishes full custom schemas and refuses aggregate excess before replacing its "
    "paired product",
    "[controller][prediction][metadata][keypoints][gpu]") {
  REQUIRE(test::checked_cuda_device_count() > 0);
  const auto replacement_count = GENERATE(std::size_t{64}, std::size_t{128});
  namespace serial = mmltk::frameworks::serialization;
  const auto schema = categories::test_support::maximum_keypoint_schema();
  const auto catalog_ptr = std::make_shared<const categories::ClassCatalog>(
      categories::OrderedClassCatalog{{{"custom"}}, std::vector{schema}});
  auto count = std::make_shared<std::atomic_size_t>(32);

  class Runtime final : public PredictRuntime {
  public:
    Runtime(std::shared_ptr<std::atomic_size_t> count,
            std::shared_ptr<const categories::ClassCatalog> catalog)
        : count_(std::move(count)), catalog_(std::move(catalog)) {}

    contracts::ComputeTerminal Run(rfdetr::PredictRequest, std::stop_token,
                                   const ComputeProgressSink&, const ProductSink& products,
                                   const PlaybackGate&, VisualExtent,
                                   const ContextProvider& current_context,
                                   const PreviewRetirement& retirement, const ComputeArtifactSink&,
                                   const PredictionRunOutput&, std::uint64_t, const ExecutionSink&,
                                   const Evidence&) override {
      const auto execution =
          gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
      const auto context = current_context();
      if (!context)
        throw std::runtime_error("Predict publication test has no receiver context");
      if (!pool_)
        pool_ = std::make_unique<detail::PredictionPreviewPool>(
            execution, *context, PredictionReceiverFault::Operations(), retirement);
      rfdetr::Prediction detection;
      detection.class_reference = 0;
      detection.score = .9F;
      detection.bbox_xyxy = {0, 0, 3, 3};
      detection.keypoints.resize(256, {2, 2, .9F, {}});
      std::array<float, 48> pixels;
      pixels.fill(1);
      auto source = PredictionSource::Device(
          execution, {4, 4}, pixels, std::vector<rfdetr::Prediction>(count_->load(), detection),
          catalog_);
      auto raw = pool_->Capture(source.pixels(), source.detections(), source.annotations(),
                                source.classes(), 1);
      products(Product{.extent = source.extent(), .raw = std::move(raw), .image_id = 1});
      return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded);
    }

  private:
    std::shared_ptr<std::atomic_size_t> count_;
    std::shared_ptr<const categories::ClassCatalog> catalog_;
    std::unique_ptr<detail::PredictionPreviewPool> pool_;
  };

  PreparedModelFixture fixture{"prediction-schema-publication", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  std::promise<void> first, first_done, refused, second_done;
  const auto* trace_flag = std::getenv("MMLTK_TEST_PREDICTION_PUBLICATION_TRACE");
  const bool trace = trace_flag && std::string_view{trace_flag} == "1";
  PredictSystem prediction{
    settings,
    dataset,
    model,
    {.device = 0, .maximum_width = 64, .maximum_height = 64},
    [count, catalog_ptr](DirectComputeConfiguration) {
      return std::make_unique<Runtime>(count, catalog_ptr);
    },
    [&](PredictSystem::event_type event) {
      if (trace) {
        const auto state = prediction.snapshot();
        nlohmann::json record{{"event", "test.prediction_publication"},
                              {"generation", state.operation.generation_frontier},
                              {"active", state.operation.active},
                              {"frame_valid", state.frame.valid()},
                              {"labels", state.labels.size()}};
        if (const auto* failed = std::get_if<PredictFailed>(&event))
          record["detail"] = failed->detail;
        std::fprintf(stderr, "%s\n", record.dump().c_str());
      }
      if (std::holds_alternative<VisualSourceChanged>(event)) {
        const auto snapshot = prediction.snapshot();
        if (snapshot.frame.valid() && snapshot.operation.generation_frontier == 1)
          test::release_test_promise(first);
      }
      if (const auto* changed = std::get_if<PredictChanged>(&event)) {
        const auto& snapshot = changed->snapshot;
        if (!snapshot.operation.active && snapshot.operation.generation_frontier == 1)
          test::release_test_promise(first_done);
        if (!snapshot.operation.active && snapshot.operation.generation_frontier == 2)
          test::release_test_promise(second_done);
      }
      if (const auto* failure = std::get_if<PredictFailed>(&event);
          failure && failure->snapshot.operation.generation_frontier == 2)
        test::release_test_promise(refused);
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  contracts::PredictWorkflowIntent intent;
  intent.preview = {.labels = false,
                    .boxes = true,
                    .masks = false,
                    .keypoints = true,
                    .uncertainty = true,
                    .confidence_threshold = .9F};
  static_cast<void>(prediction.Start(intent));
  test::await_test_promise(first, "complete custom skeleton publication");
  test::await_test_promise(first_done, "custom skeleton inference completion");
  const auto accepted = prediction.snapshot();
  REQUIRE(accepted.labels.size() == 32);
  CHECK(accepted.preview == intent.preview);
  CHECK(PredictSystem::visual_source::ImageOf(accepted).preview == intent.preview);
  CHECK(accepted.labels.front().skeleton.schema == schema);
  const serial::wire::Limits limits{.max_bytes = kVisualMetadataByteBudget,
                                    .max_items = kVisualMetadataByteBudget};
  std::vector<std::byte> bytes;
  REQUIRE(serial::encode(accepted, bytes, limits));
  CHECK(bytes.size() > 2U * 1024U * 1024U);
  const auto transport = serial::reflected_transport_value(accepted);
  REQUIRE(transport);
  const auto transported = serial::wire::CountingEncoder({.max_bytes = kPredictSnapshotByteBudget,
                                                          .max_items = kVisualMetadataByteBudget})
                               .measure(*transport);
  REQUIRE(transported);
  CHECK(*transported > 2U * 1024U * 1024U);
  const auto decoded = serial::decode<PredictSnapshot>({.first = bytes}, limits);
  REQUIRE(decoded);
  CHECK(decoded->labels.back().skeleton.schema == schema);
  CHECK(decoded->labels.back().skeleton.joints.size() == 256);
  auto oversized = accepted;
  oversized.labels.resize(replacement_count, accepted.labels.front());
  CHECK(visual_metadata_admitted(PredictSystem::visual_source::ImageOf(oversized)) ==
        (replacement_count == 64));
  const auto replacement = serial::reflected_transport_value(oversized);
  REQUIRE(replacement);
  const auto previous_bytes = bytes;
  CHECK_FALSE(serial::wire::encode(
      *replacement, bytes,
      {.max_bytes = kPredictSnapshotByteBudget, .max_items = kVisualMetadataByteBudget}));
  CHECK(bytes == previous_bytes);
  auto held = prediction.BorrowDocument(accepted.frame);
  REQUIRE(held.valid());
  REQUIRE(held.image_metadata);
  CHECK(std::holds_alternative<serial::wire::Value::Array>(held.image_metadata->storage));
  CHECK(held.document->facts() == accepted.document);
  const auto paired =
      serial::reflected_transport_value(PredictSystem::visual_source::ImageOf(accepted));
  REQUIRE(paired);
  CHECK(*held.image_metadata == *paired);
  auto stale = accepted.frame;
  ++stale.revision;
  const auto absent = prediction.BorrowDocument(stale);
  CHECK_FALSE(absent.pixels.valid());
  CHECK_FALSE(absent.document);
  CHECK_FALSE(absent.image_metadata);
  const auto read_pixels = [](const auto& read) {
    const auto plane = read.pixels.plane(0).plane();
    std::array<std::uint8_t, 64> pixels{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy2D(pixels.data(), 16, reinterpret_cast<const void*>(plane.data),
                                    plane.descriptor.pitch_bytes, 16, 4, cudaMemcpyDeviceToHost));
    return pixels;
  };
  const auto pixels = read_pixels(held);
  count->store(replacement_count);
  intent.preview = {.labels = true,
                    .boxes = false,
                    .masks = true,
                    .keypoints = false,
                    .uncertainty = false,
                    .confidence_threshold = 1.0F};
  static_cast<void>(prediction.Start(intent));
  test::await_test_promise(refused, "oversized skeleton metadata refusal");
  test::await_test_promise(second_done, "inference completion after metadata refusal");
  const auto retained = prediction.snapshot();
  CHECK(retained.frame == accepted.frame);
  CHECK(retained.document == accepted.document);
  CHECK(retained.labels.size() == accepted.labels.size());
  CHECK(retained.preview == accepted.preview);
  CHECK(retained.preview != intent.preview);
  CHECK(PredictSystem::visual_source::ImageOf(retained).preview == accepted.preview);
  CHECK(retained.operation.terminal.outcome == contracts::ComputeOperationOutcome::Succeeded);
  auto current = prediction.BorrowDocument(retained.frame);
  REQUIRE(current.valid());
  CHECK(read_pixels(current) == pixels);
  CHECK(read_pixels(held) == pixels);
}

TEST_CASE("prediction captions floor coordinates and retain raw slot suffixes",
          "[controller][prediction][output]") {
  rfdetr::Prediction detection{.class_reference = 6, .bbox_xyxy = {-0.25F, 22.99F, 50, 32}};
  const auto caption = [&] {
    return detail::RenderedSample::Caption(detection, 7, 0, false,
                                           "prediction caption coordinate is invalid", " 6 0.5");
  };
  CHECK(caption().x == -1);
  CHECK(caption().y == 0);
  CHECK(caption().name == 0);
  CHECK(caption().suffix == " 6 0.5");
  detection.bbox_xyxy[1] = 23;
  CHECK(caption().y == 1);
  detection.bbox_xyxy[1] = 0;
  CHECK(caption().y == 0);
  for (const float bad :
       {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(),
        2147483648.0F, -std::numeric_limits<float>::max()}) {
    detection.bbox_xyxy[0] = bad;
    CHECK_THROWS_WITH(caption(), "prediction caption coordinate is invalid");
  }
}

TEST_CASE("prediction saving and preview admit the model slot width even without foreground names",
          "[controller][prediction][output][gpu]") {
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  test::ScopedTempDir directory("prediction-raw-slot");
  PredictionRunOutput options{.directory = directory.path()};
  options.preview.boxes = options.preview.masks = false;
  options.preview.confidence_threshold = 0.5F;
  rfdetr::PredictionRunResult summary{
    .class_catalog = std::make_shared<const categories::ClassCatalog>(),
    .class_domain = categories::ClassReferenceDomain::RawOutputSlot};
  summary.artifacts.config.num_classes = 7;
  detail::PredictionOutput preview({execution}, rfdetr::PredictSourceKind::VideoFile, {}, {});
  CHECK_FALSE(preview.FullVideo());
  CHECK(preview.Begin(summary) == 7);
  detail::PredictionOutput output({execution}, rfdetr::PredictSourceKind::ImageFiles, options, {});
  CHECK_THROWS_WITH(output.Begin({}), "prediction saving class catalog is unavailable");
  CHECK(output.Begin(summary) == 7);
  rfdetr::Prediction detection{.class_reference = 6,
                               .class_domain = summary.class_domain,
                               .score = 0.5F,
                               .bbox_xyxy = {0, 22, 58, 40}};
  auto source =
      PredictionSource::Device(execution, {160, 48}, std::vector<float>(160 * 48 * 3, 0.25F),
                               {detection}, summary.class_catalog);
  auto raw = output.Capture({.dataset_index = 0, .detections = {detection}}, source.pixels(0),
                            source.annotations());
  REQUIRE(raw);
  CHECK(raw->class_count() == 7);
  CHECK(raw->classes().empty());
  output.Finish(true);
  auto [width, height, saved] = test::read_rgba_image(directory / "sample.png");
  REQUIRE(width == 160);
  REQUIRE(height == 48);
  CHECK(saved.get()[0] == 255U);
  CHECK(saved.get()[1] == 0U);
  CHECK(saved.get()[2] == 218U);
  CHECK(saved.get()[22U * 160U * 4U] == 64U);
}

TEST_CASE(
    "prediction samples capture native pixels independently of browser and inference population",
    "[controller][prediction][output][gpu]") {
  // CLEANUP-IGNORE: The hardware admission guard and device selection precede independent prediction-output scenarios.
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  test::ScopedTempDir directory("prediction-samples");
  const auto kind =
      GENERATE(rfdetr::PredictSourceKind::ImageFiles, rfdetr::PredictSourceKind::CompiledDataset,
               rfdetr::PredictSourceKind::VideoFile);
  const bool enabled = GENERATE(false, true);
  const bool empty = GENERATE(false, true);
  PredictionRunOutput options{.directory = directory.path(), .population = 8};
  options.saving.single_enabled = enabled;
  options.saving.compiled_enabled = enabled;
  options.saving.video_enabled = enabled;
  options.saving.compiled_percent = 25;
  options.saving.video_mode = contracts::PredictionVideoSaving::Samples;
  options.saving.video_samples = 2;
  contracts::WorkflowOutputFacts facts;
  options.progress = [&](const auto& value) {
    facts = value;
  };
  detail::PredictionOutput output({execution}, kind, options, {});
  auto catalog = std::make_shared<const categories::ClassCatalog>(
      empty ? std::vector<std::string>{} : std::vector<std::string>{"café"});
  output.Begin({.class_catalog = catalog,
                .class_domain = categories::ClassReferenceDomain::Foreground,
                .source_images = 8});
  const auto total = kind == rfdetr::PredictSourceKind::ImageFiles ? 1U : 8U;
  for (unsigned index = 0; index < total; ++index) {
    const bool selected = output.Wants(index);
    CHECK(output.Wants(index) == selected);
    if (!selected)
      continue;
    rfdetr::Prediction detection;
    detection.class_reference = 0;
    detection.score = 0.75F;
    detection.bbox_xyxy = {4, 24, 40, 44};
    std::vector<float> pixels(64U * 48U * 3U, 0.25F);
    const auto detections =
        empty ? std::vector<rfdetr::Prediction>{} : std::vector<rfdetr::Prediction>{detection};
    auto source = PredictionSource::Device(execution, {64, 48}, pixels, detections, catalog);
    auto raw = output.Capture({.dataset_index = index, .detections = detections}, source.pixels(0),
                              source.annotations());
    REQUIRE(raw);
    MMLTK_REQUIRE_CUDA(
        cudaMemset(const_cast<float*>(source.pixels().chw), 0, pixels.size() * sizeof(float)));
  }
  output.Finish(true);
  CHECK(facts.directory == directory.path().string());
  CHECK(facts.completed_samples == (enabled ? (total == 1 ? 1U : 2U) : 0U));
  if (!enabled)
    return;
  auto [width, height, saved] = test::read_rgba_image(facts.recent_sample);
  REQUIRE(width == 64);
  REQUIRE(height == 48);
  CHECK(saved.get()[(47U * 64U + 63U) * 4U] == 64U);
  bool annotated = false;
  for (unsigned pixel = 0; pixel < 64U * 48U; ++pixel)
    annotated |= saved.get()[pixel * 4U] != 64U || saved.get()[pixel * 4U + 1U] != 64U ||
                 saved.get()[pixel * 4U + 2U] != 64U;
  CHECK(annotated == !empty);
  unsigned pngs = 0;
  for (const auto& item : std::filesystem::recursive_directory_iterator(directory.path())) {
    CHECK(item.path().extension() != ".json");
    pngs += item.path().extension() == ".png";
  }
  CHECK(pngs == facts.completed_samples);
}

TEST_CASE("video reservoir shortfall retains completed disk samples",
          "[controller][prediction][output][gpu]") {
  // CLEANUP-IGNORE: The hardware admission guard and device selection precede independent prediction-output scenarios.
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  test::ScopedTempDir directory("prediction-shortfall");
  PredictionRunOutput options{.directory = directory.path()};
  options.saving.video_mode = contracts::PredictionVideoSaving::Samples;
  options.saving.video_samples = 100;
  contracts::WorkflowOutputFacts facts;
  options.progress = [&](const auto& value) {
    facts = value;
  };
  detail::PredictionOutput output({execution}, rfdetr::PredictSourceKind::VideoFile, options, {});
  CHECK_FALSE(output.FullVideo());
  auto catalog = begin_video_samples(output);
  for (int index = 0; index < 3; ++index) {
    REQUIRE(output.Wants(index));
    capture_decoded_sample(output, index, catalog);
  }
  CHECK_THROWS_WITH(output.Finish(true),
                    "Requested 100 samples; the video contained 3 frames. Saved 3.");
  CHECK(facts.completed_samples == 3);
  for (int index = 0; index < 3; ++index)
    CHECK(std::filesystem::exists(directory / "samples" /
                                  ("frame-" + std::to_string(index) + ".png")));
}

TEST_CASE("failed reservoir replacement preserves the published incumbent",
          "[controller][prediction][output][gpu]") {
  // CLEANUP-IGNORE: The hardware admission guard and device selection precede independent prediction-output scenarios.
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  test::ScopedTempDir directory("prediction-replacement-failure");
  PredictionRunOutput options{.directory = directory.path()};
  options.saving.video_mode = contracts::PredictionVideoSaving::Samples;
  options.saving.video_samples = 1;
  contracts::WorkflowOutputFacts facts;
  options.progress = [&](const auto& value) {
    facts = value;
  };
  unsigned writes = 0;
  detail::PredictionOutput output(
      {execution}, rfdetr::PredictSourceKind::VideoFile, options, {},
      [&](const char* path, int width, int height, int channels, const void* pixels, int stride) {
        return ++writes == 1U ? stbi_write_png(path, width, height, channels, pixels, stride) : 0;
      },
      0U);
  auto catalog = begin_video_samples(output);
  REQUIRE(output.Wants(0));
  capture_decoded_sample(output, 0, catalog);
  int replacement = 1;
  while (replacement < 10000 && !output.Wants(replacement))
    ++replacement;
  REQUIRE(replacement < 10000);
  capture_decoded_sample(output, replacement, catalog);
  CHECK_THROWS(output.Finish(false));
  CHECK(facts.completed_samples == 1);
  CHECK(writes == 2U);
  CHECK(facts.recent_sample == (directory / "samples" / "frame-0.png").string());
  CHECK(std::filesystem::exists(directory / "samples" / "frame-0.png"));
  CHECK_FALSE(std::filesystem::exists(directory / "samples" /
                                      ("frame-" + std::to_string(replacement) + ".png")));
}

TEST_CASE("compiled samples select actual processing order under an unchanged limit",
          "[controller][prediction][output][gpu]") {
  // CLEANUP-IGNORE: The hardware admission guard and device selection precede independent prediction-output scenarios.
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  test::ScopedTempDir directory("prediction-limited");
  PredictionRunOutput options{
    .directory = directory.path(), .population = 100, .processing_population = 10};
  contracts::WorkflowOutputFacts facts;
  options.progress = [&](const auto& value) {
    facts = value;
  };
  detail::PredictionOutput output({execution}, rfdetr::PredictSourceKind::CompiledDataset, options,
                                  {}, {}, 13U);
  auto catalog =
      std::make_shared<const categories::ClassCatalog>(std::vector<std::string>{"frame"});
  output.Begin({.class_catalog = catalog,
                .class_domain = categories::ClassReferenceDomain::Foreground,
                .source_images = 100});
  const std::array<int, 10> order{97, 4, 81, 0, 9, 53, 10, 86, 22, 78};
  for (const auto index : order) {
    REQUIRE(output.Wants(index));
    CHECK(output.Wants(index));
    capture_decoded_sample(output, index, catalog);
  }
  output.Finish(true);
  CHECK(facts.completed_samples == order.size());
  for (const auto index : order)
    CHECK(std::filesystem::exists(directory / "samples" /
                                  ("sample-" + std::to_string(index) + ".png")));
}

void read_video_pixels(const float* source, std::vector<float>& destination,
                       std::uintptr_t stream) {
  // Next publishes conversion on this nonblocking stream. Settle it before a
  // synchronous host read; both callers retain and reuse their bounded vectors.
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(stream)));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(destination.data(), source, destination.size() * sizeof(float),
                                cudaMemcpyDeviceToHost));
}

void prediction_video_fixture(const std::filesystem::path& directory) {
  std::vector<std::uint8_t> pixels(95U * 63U * 3U, 128U);
  for (unsigned y = 0; y < 8; ++y)
    for (unsigned x = 0; x < 8; ++x)
      for (unsigned channel = 0; channel < 3; ++channel)
        pixels[(y * 95U + x) * 3U + channel] = 0;
  REQUIRE(stbi_write_png((directory / "source.png").c_str(), 95, 63, 3, pixels.data(), 95 * 3) !=
          0);
  auto made = test::run_subprocess_capture_output(
      {"ffmpeg", "-v", "error", "-loop", "1", "-framerate", "4", "-i",
       (directory / "source.png").string(), "-frames:v", "8", "-c:v", "png",
       (directory / "source.mov").string()});
  REQUIRE(made.exit_code == 0);
  made = test::run_subprocess_capture_output({"ffmpeg", "-v", "error", "-display_rotation", "90",
                                              "-i", (directory / "source.mov").string(), "-c",
                                              "copy", (directory / "rotated.mov").string()});
  REQUIRE(made.exit_code == 0);
}

TEST_CASE("prediction composition reaches decoded rotated annotated video without a browser",
          "[controller][prediction][output][video][gpu]") {
  enum class Settlement {
    Complete,
    Cancelled,
    Failed
  };
  const auto settlement = GENERATE(Settlement::Complete, Settlement::Cancelled, Settlement::Failed);
  const bool complete = settlement == Settlement::Complete;
  // CLEANUP-IGNORE: Shared device fixture owns construction; stream and media source lifetimes remain local to this scenario.
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  gpu::test_support::IsolatedTestDevice device;
  const auto& execution = device.execution;
  auto& context = device.context;
  context.Bind();
  gpu::ImageStream stream(context);
  test::ScopedTempDir temporary("prediction-video-composition");
  prediction_video_fixture(temporary.path());
  auto catalog = std::make_shared<const categories::ClassCatalog>(std::vector<std::string>{"café"});
  // Isolate each semantic layer as well as the complete saved composition.
  for (unsigned layer = 0; layer < 4; ++layer) {
    CAPTURE(settlement, layer);
    const auto directory = temporary / std::to_string(layer);
    std::filesystem::create_directory(directory);
    PredictionRunOutput options{.directory = directory};
    options.preview.boxes = layer == 0 || layer == 3;
    options.preview.masks = layer == 1 || layer == 3;
    options.preview.labels = layer == 2 || layer == 3;
    contracts::WorkflowOutputFacts facts;
    options.progress = [&](const auto& value) {
      facts = value;
    };
    context.Bind();
    media::VideoFileSource source(temporary / "rotated.mov", {95U * 63U}, 0, stream.native_handle(),
                                  {});
    const auto info = source.media_info();
    REQUIRE(info);
    REQUIRE(info->width == 63U);
    REQUIRE(info->height == 95U);
    std::atomic_uint png_writes{};
    detail::PredictionOutput output({execution}, rfdetr::PredictSourceKind::VideoFile, options,
                                    context, [&](const char*, int, int, int, const void*, int) {
                                      ++png_writes;
                                      return 0;
                                    });
    REQUIRE(output.FullVideo());
    output.Media(*info);
    output.Begin(
        {.class_catalog = catalog, .class_domain = categories::ClassReferenceDomain::Foreground});
    std::vector<float> original(63U * 95U * 3U);
    std::size_t processed = 0;
    while (auto frame = source.Next()) {
      if (settlement == Settlement::Failed && processed == 4U) {
        CHECK_THROWS_WITH(
            output.Capture({.dataset_index = static_cast<std::int64_t>(frame->index)},
                           {.preview_failure = "injected source preparation failure"}, {}),
            "prediction saving pixels unavailable: injected source preparation failure");
        break;
      }
      context.Bind();
      read_video_pixels(frame->chw, original, stream.native_handle());
      rfdetr::Prediction detection{
        .class_reference = 0, .score = .75F, .bbox_xyxy = {4, 30, 42, 72}};
      std::vector<std::uint8_t> masks(63U * 95U, 0U);
      for (unsigned y = 45; y < 65; ++y)
        for (unsigned x = 14; x < 34; ++x)
          masks[y * 63U + x] = 1;
      auto annotated =
          PredictionSource::Device(execution, {63, 95}, original, {detection}, catalog, masks);
      auto pixels = annotated.pixels(0);
      pixels.timing = frame->timing;
      REQUIRE(output.Capture(
          {.dataset_index = static_cast<std::int64_t>(frame->index), .detections = {detection}},
          std::move(pixels), annotated.annotations()));
      ++processed;
      context.Bind();
      if (settlement == Settlement::Cancelled && processed == 4U)
        break;
    }
    output.Finish(complete);
    CHECK(png_writes.load() == 0U);
    REQUIRE(processed == (complete ? 8U : 4U));
    REQUIRE(facts.partial_video.empty() == complete);
    REQUIRE(facts.artifacts.size() == (complete ? 1U : 0U));
    if (complete)
      CHECK(facts.artifacts.front() == directory / "prediction.mkv");
    else
      CHECK(facts.partial_video == (directory / "prediction.partial.mkv").string());
    CHECK_FALSE(std::filesystem::exists(directory / "predictions.json"));
    context.Bind();
    media::VideoFileSource decoded(
        directory / (complete ? "prediction.mkv" : "prediction.partial.mkv"), {64U * 96U}, 0,
        stream.native_handle(), {});
    std::vector<float> pixels(64U * 96U * 3U);
    std::size_t frames = 0;
    while (auto frame = decoded.Next()) {
      REQUIRE(frame->width == 64U);
      REQUIRE(frame->height == 96U);
      REQUIRE(frame->timing.pts);
      CHECK(std::abs(double(*frame->timing.pts) * frame->timing.time_base_numerator /
                         frame->timing.time_base_denominator -
                     double(frames) / 4.0) < .001);
      read_video_pixels(frame->chw, pixels, stream.native_handle());
      const auto changed = [&](unsigned x, unsigned y) {
        float difference = 0;
        for (unsigned channel = 0; channel < 3; ++channel)
          difference = std::max(difference, std::abs(pixels[channel * 64U * 96U + y * 64U + x] -
                                                     original[channel * 63U * 95U + y * 63U + x]));
        return difference;
      };
      // Outlines occupy exterior pixels; x=4 is inside this box and only
      // receives incidental H.264 chroma bleed from the border at x=3.
      CAPTURE(frames, changed(3, 40));
      CHECK((changed(3, 40) > .12F) == options.preview.boxes);
      CHECK((changed(24, 55) > .08F) == options.preview.masks);
      bool caption = false;
      for (unsigned y = 10; y < 28; ++y)
        for (unsigned x = 6; x < 59; ++x)
          caption |= changed(x, y) > .18F;
      CHECK(caption == options.preview.labels);
      // The rotated source remains aligned; the one-pixel edge padding replicates.
      CHECK(changed(56, 80) < .08F);
      for (unsigned channel = 0; channel < 3; ++channel)
        CHECK(std::abs(pixels[channel * 64U * 96U + 95U * 64U + 63U] -
                       original[channel * 63U * 95U + 94U * 63U + 62U]) < .08F);
      ++frames;
    }
    CHECK(frames == processed);
  }
}

TEST_CASE("video samples use actual decoded population despite AVI count metadata",
          "[controller][prediction][output][video][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  gpu::test_support::IsolatedTestDevice device;
  const auto& execution = device.execution;
  auto& context = device.context;
  // PredictionSession decodes on its primary CUDA context; the output receiver
  // retains its own isolated context and copies from that producer stream.
  gpu::DeviceContext source_context(0, gpu::cuda_image_copy_backend(),
                                    gpu::DeviceContextMode::PrimaryInterop,
                                    execution.placement.numa_node, execution);
  source_context.Bind();
  gpu::ImageStream stream(source_context);
  test::ScopedTempDir temporary("prediction-video-count");
  prediction_video_fixture(temporary.path());
  const auto made = test::run_subprocess_capture_output(
      {"ffmpeg", "-v", "error", "-i", (temporary / "source.mov").string(), "-c:v", "ffv1",
       (temporary / "source.avi").string()});
  REQUIRE(made.exit_code == 0);
  std::ifstream input(temporary / "source.avi", std::ios::binary);
  const std::string original{std::istreambuf_iterator<char>{input},
                             std::istreambuf_iterator<char>{}};
  for (const unsigned declared : {0U, 1U, 99U}) {
    const auto directory = temporary / std::to_string(declared);
    std::filesystem::create_directory(directory);
    auto bytes = original;
    for (const auto& [tag, offset] : {std::pair{"avih", 16U}, std::pair{"strh", 32U}}) {
      const auto position = bytes.find(tag);
      REQUIRE(position != std::string::npos);
      REQUIRE(position + 8U + offset + 4U <= bytes.size());
      for (unsigned byte = 0; byte < 4; ++byte)
        bytes[position + 8U + offset + byte] = static_cast<char>((declared >> (byte * 8U)) & 255U);
    }
    const auto path = directory / "source.avi";
    {
      std::ofstream file(path, std::ios::binary);
      file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      REQUIRE(file.good());
    }
    source_context.Bind();
    auto source = std::make_shared<media::VideoFileSource>(
        path, media::VideoFrameCapacity{95U * 63U}, 0, stream.native_handle(), std::stop_token{});
    CHECK(source->frame_count() != 8U);
    PredictionRunOutput options{.directory = directory};
    options.saving.video_mode = contracts::PredictionVideoSaving::Samples;
    options.saving.video_samples = 2;
    contracts::WorkflowOutputFacts facts;
    options.progress = [&](const auto& value) {
      facts = value;
    };
    detail::PredictionOutput output({execution}, rfdetr::PredictSourceKind::VideoFile, options,
                                    context, {}, 91U);
    auto catalog = begin_video_samples(output);
    std::size_t processed = 0;
    while (auto frame = source->Next()) {
      if (output.Wants(frame->index))
        REQUIRE(output.Capture({.dataset_index = static_cast<std::int64_t>(frame->index)},
                               {.chw = frame->chw,
                                .width = frame->width,
                                .height = frame->height,
                                .device = 0,
                                .stream = stream.native_handle(),
                                .custody = source,
                                .timing = frame->timing},
                               {}));
      ++processed;
    }
    output.Finish(true);
    CHECK(processed == 8U);
    CHECK(facts.completed_samples == 2U);
    unsigned saved = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory / "samples")) {
      CHECK(entry.path().filename().string().starts_with("frame-"));
      ++saved;
    }
    CHECK(saved == 2U);
  }
}

TEST_CASE("Saved prediction samples retain named joints and render their skeleton from one result",
          "[controller][prediction][output][keypoints][gpu]") {
  REQUIRE(test::checked_cuda_device_count() > 0);
  const auto execution =
      gpu::resolve_device_execution(0, mmltk::common::system::NumaTopology::Capture());
  const test::ScopedTempDir directory("prediction-joint-samples");
  categories::OrderedClassCatalog names;
  names.names = {{"marker"}};
  names.keypoints =
      std::vector{categories::ClassKeypointSchema{{"left", "right"}, {{0, 1}}, {1, 0}, {.1, .1}}};
  const auto schema = std::make_shared<const categories::ClassCatalog>(names);
  PredictionRunOutput options{.directory = directory.path(), .population = 1};
  options.saving.single_enabled = true;
  contracts::WorkflowOutputFacts facts;
  options.progress = [&](const auto& value) {
    facts = value;
  };
  detail::PredictionOutput output({execution}, rfdetr::PredictSourceKind::ImageFiles, options, {});
  output.Begin({.class_catalog = schema,
                .class_domain = categories::ClassReferenceDomain::Foreground,
                .source_images = 1});
  rfdetr::Prediction detection;
  detection.class_reference = 0;
  detection.score = .9F;
  detection.bbox_xyxy = {4, 4, 60, 44};
  detection.keypoints = {{16, 30, .9F, {}}, {48, 30, .9F, {}}};
  const std::vector<rfdetr::Prediction> predictions{detection};
  std::vector<float> pixels(64U * 48U * 3U, .25F);
  auto source = PredictionSource::Device(execution, {64, 48}, pixels, predictions, schema);
  const auto frame =
      output.Capture({.detections = predictions}, source.pixels(0), source.annotations());
  REQUIRE(frame);
  REQUIRE(frame->predictions().size() == 1);
  REQUIRE(frame->predictions()[0].keypoints.size() == 2);
  CHECK(frame->predictions()[0].keypoints[1].x == 48.0F);
  output.Finish(true);
  REQUIRE(facts.completed_samples == 1);
  auto [width, height, saved] = test::read_rgba_image(facts.recent_sample);
  REQUIRE(width == 64);
  REQUIRE(height == 48);
  const auto pixel = [&](unsigned x, unsigned y) {
    const auto* rgb = saved.get() + (y * 64U + x) * 4U;
    return rgb[0] != 64U || rgb[1] != 64U || rgb[2] != 64U;
  };
  CHECK(pixel(16, 30));
  CHECK(pixel(32, 30));
  CHECK(pixel(48, 30));
  CHECK_FALSE(pixel(32, 36));
}
}  // namespace
