#include "pch_std.h"
#include <ATen/cuda/CUDAContext.h>
#include <ATen/cuda/CUDAEvent.h>
#include <catch2/generators/catch_generators.hpp>
#include "distributed/detail/training_distributed.h"
#include "backend/ml/torch/tests/catch_support.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/core/tests/model_config_fixture.h"
#include "backend/models/rfdetr/core/detection_ops.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/dataset_batch_lease.h"
#include "backend/models/rfdetr/core/sample_output.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "backend/models/rfdetr/core/keypoint_layout.h"
#include "backend/models/rfdetr/core/runtime.h"
#include "backend/models/rfdetr/core/tests/training_fixture.h"
#include <catch2/matchers/catch_matchers.hpp>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <cuda_runtime_api.h>
#include "common/io/file_digest.h"
#include "evaluation/evaluation_runtime.h"
#include "detail/training_lanes.h"
#include "backend/data/tests/test_fixture.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/gpu/cuda_test_gate.h"
#include "test_support/gpu/cuda_test_utils.hpp"
using namespace mmltk::backend::models::rfdetr;

namespace mmltk::backend::models::rfdetr::testsupport {
struct EvaluationSampleTestAccess {
  static void filter(TrainingValidationRuntime& runtime, decltype(&cudaStreamSynchronize) settle) {
    runtime.settle_filter_ = settle;
  }

  static void writer(EvaluationSampleWriter& writer, decltype(&cudaStreamSynchronize) settle) {
    writer.synchronize_ = settle;
  }

  static void devices(EvaluationSampleWriter& writer, mmltk::frameworks::gpu::CudaDeviceApi api) {
    writer.device_api_ = api;
  }

  static const at::Tensor& host(const EvaluationSampleWriter& writer) {
    return writer.host_storage();
  }
};
}  // namespace mmltk::backend::models::rfdetr::testsupport

namespace {
struct ForwardAdmissionObservation {
  std::promise<void> second;
  unsigned inputs = 0;
  static inline thread_local ForwardAdmissionObservation* active = nullptr;

  static cudaError_t Record(cudaEvent_t event, cudaStream_t stream) {
    const auto status = cudaEventRecord(event, stream);
    if (status == cudaSuccess && active && ++active->inputs == 2U)
      active->second.set_value();
    return status;
  }
};
}  // namespace

TEST_CASE("Training loader configuration preserves granted readers and scheduling inputs",
          "[rfdetr][evaluation][loader]") {
  for (const int prefetch : {1, 4})
    for (const int readers : {3, 0, -2}) {
      CAPTURE(readers, prefetch);
      const auto config = make_loader_config("compiled/train.bin", 17U, true, prefetch, readers,
                                             "2-5", 2, 91U, 1U, 3U);
      CHECK(config.compiled_path == std::filesystem::absolute("compiled/train.bin").string());
      CHECK(config.batch_size == 17U);
      CHECK(config.shuffle);
      CHECK(config.prefetch_factor == prefetch);
      CHECK(config.gather_workers == (readers > 0 ? readers : 1));
      CHECK(config.cpu_affinity == "2-5");
      CHECK(config.device_id == 2);
      CHECK(config.seed == 91U);
      CHECK(config.batch_shard_rank == 1U);
      CHECK(config.batch_shard_count == 3U);
      CHECK(config.drop_last);
      CHECK(config.stage_annotations);
      CHECK(config.limit_images == 0);
    }
}

static void check_validation_precision(std::optional<bool> backend) {
  namespace data = mmltk::backend::data;
  const mmltk::testsupport::ScopedTempDir root("validation-forward-lanes");
  const data::testsupport::FixtureSpec fixture{.root_dir = root.path().string(),
                                               .width = 64,
                                               .height = 64,
                                               .num_images = 7,
                                               .background_images = 1};
  data::testsupport::create_synthetic_dataset(fixture);
  // One missing mask admits bbox metrics, while sampled model predictions
  // still need dense masks for their retained overlays.
  std::ofstream(std::filesystem::path(data::testsupport::dataset_dir(fixture)) / fixture.split /
                "000002.jsonl")
      << R"({"class":"person","bbox_xyxy":[10,10,30,30],"image_size_wh":[64,64]})" << '\n';
  data::testsupport::compile_existing_fixture(fixture);
  std::optional<data::testsupport::PhysicalTargets> targets;
  auto path = data::testsupport::compiled_bin_path(fixture);
  if (backend) {
    targets.emplace(*backend, root.path());
    path = targets->publish(path, root / "physical").string();
  }
  const auto device = static_cast<c10::DeviceIndex>(
      backend ? data::testsupport::qualified_dma_pool(data::CompiledDataset::open(path))
                    .context()
                    .device()
              : 0);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(device));
  TrainRequest request;
  request.device_id = device;
  request.batch_size = request.val_batch_size = 1;
  request.lanes = 1;
  request.validation_lanes = 4;
  request.precision =
      GENERATE(ComputePrecision::Float32, ComputePrecision::Float16, ComputePrecision::BFloat16);
  if (!precision_supported(request.precision, at::cuda::getDeviceProperties(device)->major))
    SKIP("Requested precision unavailable on this GPU");
  const auto selected_precision =
      agree_training_precision(DistributedContext{}, device, request.precision, false);
  request.progress_bar = false;
  request.output_dir = root.path();
  request.compilation_mode = CompilationMode::kNone;
  auto runtime_config = resolve_runtime_config(12, 1, 2, {}, device);
  runtime_config.workers = 12;
  RuntimeContext training(runtime_config, ObjectiveWorkspaces::Required);
  ScopedRuntimeContext training_scope(&training);
  auto* const coordinator = &training.matcher_workspace();
  REQUIRE(active_matcher_workspace() == coordinator);
  auto loader_config = make_loader_config(path, 1U, false, 1, 3, {}, device, 42U);
  loader_config.loading = data::data_loading_options(backend ? data::SourceTransfer::DmaRequired
                                                             : data::SourceTransfer::H2d);
  loader_config.drop_last = false;
  loader_config.stage_annotations = false;
  if (request.precision == ComputePrecision::Float32) {
    auto sharded = loader_config;
    sharded.batch_size = 2;
    sharded.batch_shard_count = 2;
    sharded.batch_shard_rank = 1;
    data::DatasetLoader subset(sharded);
    REQUIRE(subset.num_batches() == 2);
    CHECK(subset.admitted_images() == 3);
    subset.begin_epoch();
    data::Batch slice{};
    std::size_t delivered = 0;
    while (subset.next_batch(slice)) {
      delivered += slice.num_images;
      subset.release_batch(slice);
    }
    CHECK(delivered == subset.admitted_images());
    auto profiled = request;
    profiled.validation_profile = true;
    for (std::uint32_t batches : {0U, 1U, 5U}) {
      CAPTURE(batches);
      auto limited = loader_config;
      limited.limit_images = batches;
      if (!batches) {
        limited.batch_shard_count = 8;
        limited.batch_shard_rank = 7;
      }
      TrainingValidationRuntime pass(profiled, training,
                                     std::make_unique<data::DatasetLoader>(limited), 1,
                                     EvaluationMetricSet::BBoxAndMask, 3, false);
      REQUIRE(pass.loader().num_batches() == batches);
      CHECK(pass.admitted_images() == batches);
      CHECK(pass.loader().num_images() == 7);
      const auto lanes = batches == 5 ? 4U : 1U;
      REQUIRE(pass.lane_capacity() == lanes);
      CHECK(pass.lane_pool().size() == lanes);
      auto& run = pass.evaluation_run();
      CHECK(run.encoding_capacity() == std::max(1U, batches));
      for (std::size_t lane = 0; lane < lanes; ++lane)
        CHECK(run.prediction_slot_capacity(lane) == (lane == 0 && batches == 5 ? 2U : 1U));
      pass.begin_pass();
      if (!batches) {
        data::Batch empty;
        CHECK_FALSE(pass.loader().next_batch(empty));
        pass.finish_pass({});
        REQUIRE(run.terminal());
        CHECK(run.terminal()->image_count == 0);
        CHECK_FALSE(run.terminal()->cancelled);
        run.begin();
      }
      if (batches == 1U) {
        run.submit(
            pass.lane_pool(), [](EvaluationPredictionLane&) { return StagedPredictionBatch{}; },
            run.acquire_timing());
        CHECK_THROWS_WITH(run.drain_lane(pass.lane_pool()),
                          "evaluation receipt requires at least one image");
        CHECK(run.pending_encoding_count() == 0);
        CHECK(run.progress().completed_images == 0);
        CHECK_THROWS_WITH(run.acquire_timing(), "validation CUDA timing pool exhausted");
        run.cancel();
        CHECK(run.pending_lane_count() == 0);
        REQUIRE(run.terminal());
        CHECK(run.terminal()->cancelled);
        run.begin();
      }
      for (std::size_t index = 0; index < std::max(1U, batches); ++index)
        REQUIRE(run.acquire_timing());
      CHECK_THROWS_WITH(run.acquire_timing(), "validation CUDA timing pool exhausted");
      run.cancel();
      run.begin();
      CHECK(run.acquire_timing());
    }
  }
  TrainingValidationRuntime validation(request, training,
                                       std::make_unique<data::DatasetLoader>(loader_config), 1,
                                       EvaluationMetricSet::BBoxAndMask, 3, false);
  CHECK(validation.inference_dtype() == selected_precision.autocast_dtype);
  CHECK(validation.amp_enabled() == (request.precision != ComputePrecision::Float32));
  REQUIRE(training.split().lane_threads == 1);
  REQUIRE(validation.lane_capacity() == 4);
  CHECK(validation.execution_facts().configured_capacity == 4);
  CHECK(validation.execution_facts().admitted_capacity == 4);
  {
    auto& evaluation = validation.runtime();
    const auto supervision = testsupport::one_image_targets(torch::full({1, 4}, 0.25F),
                                                            torch::zeros({1}, torch::kInt64));
    ModelOutputs output;
    output.main.pred_logits = torch::zeros({1, 1, 1});
    output.main.pred_boxes = torch::full({1, 1, 4}, 0.5F);
    DetectionConfig detection;
    detection.num_classes = 1;
    const auto criterion_loss = [&] {
      return detection_loss_terms(output, supervision, detection, true, 1.0)
          .at({CriterionTerm::l1})
          .item<float>();
    };
    {
      ScopedRuntimeContext standalone(nullptr);
      CHECK(criterion_loss() == 1.0F);
      CHECK(active_matcher_workspace() == nullptr);
    }
    ScopedRuntimeContext training_lane(&training, 1);
    auto* const lane_matcher = &training.matcher_workspace();
    REQUIRE(lane_matcher != coordinator);
    CHECK(active_matcher_workspace() == lane_matcher);
    CHECK(criterion_loss() == 1.0F);
    CHECK_THROWS_AS(training.solver_workspace(), std::logic_error);
    CHECK_THROWS_WITH(
        evaluation.cpu_pool().enqueue([&] { (void)evaluation.solver_workspace(); }).get(),
        "RF-DETR runtime has no objective workspaces");
    const auto criterion_in_evaluation = [&] {
      const auto last_lane = validation.lane_capacity() - 1;
      ScopedRuntimeContext evaluation_lane(&evaluation, last_lane);
      CHECK(active_runtime_context() == &evaluation);
      CHECK(active_matcher_workspace() == nullptr);
      CHECK_THROWS_WITH(evaluation.matcher_workspace(),
                        "RF-DETR runtime has no objective workspaces");
      {
        ScopedRuntimeContext supplied_matcher(&evaluation, last_lane, coordinator);
        CHECK(active_matcher_workspace() == coordinator);
        CHECK(criterion_loss() == 1.0F);
      }
      CHECK(active_matcher_workspace() == nullptr);
      return criterion_loss();
    };
    CHECK_THROWS_WITH(criterion_in_evaluation(),
                      "RF-DETR criterion requires an objective workspace in the active runtime");
    CHECK(active_runtime_context() == &training);
    CHECK(active_matcher_workspace() == lane_matcher);
  }
  CHECK(active_matcher_workspace() == coordinator);
  auto config = test_support::small_first_preset_config(ModelTask::Segmentation);
  config.num_classes = 7;
  NativeRfDetrModel master(config,
                           native_training_class_layout(data::catalog::ClassCatalog(
                               {"person", "ret", "scope", "iron_sight", "anchor_dot", "glint"})));
  master.to(torch::Device(torch::kCUDA, device));
  master.eval();
  {
    torch::NoGradGuard guard;
    master.named_parameters()["class_embed.bias"].fill_(4);
    master.named_parameters()["segmentation_head.bias"].fill_(1000);
  }
  validation.bind_model(master, 1, EvaluatedWeights::Ordinary);
  std::set<std::uintptr_t> streams;
  torch::Tensor first;
  for (std::size_t lane = 0; lane < 4; ++lane) {
    CHECK(validation.admit_lane() == lane);
    streams.insert(validation.active_stream());
    auto value = validation.active_model().named_parameters()["class_embed.bias"];
    if (!first.defined())
      first = value;
    CHECK(value.data_ptr() == first.data_ptr());
    CHECK(value.data_ptr() != master.named_parameters()["class_embed.bias"].data_ptr());
    validation.submitted();
  }
  {
    auto& inputs = validation.loader();
    data::Batch checked_out;
    inputs.begin_epoch();
    {
      auto guard = validation.loader_checkout();
      REQUIRE(inputs.next_batch(checked_out));
      guard.Adopt(checked_out);
      CHECK(checked_out.annotation_views == nullptr);
      CHECK_THROWS_AS(validation.admit_lane(), std::logic_error);
    }
    {
      namespace gpu = mmltk::frameworks::gpu;
      gpu::DeviceContext context(device, gpu::cuda_image_copy_backend(),
                                 gpu::DeviceContextMode::PrimaryInterop);
      auto replica = make_train_lane_model(master, device);
      const std::string leaf = "class_embed.bias";
      auto parameter = replica->named_parameters()[leaf];
      TrainingLanes lanes(request, training, inputs, replica, {leaf}, 1, 1, context);
      DistributedContext group;
      TrainingGradientReducer reducer(group, device, c10::cuda::getCurrentCUDAStream(device),
                                      {leaf}, {parameter}, lanes.gradient_leaves());
      auto counts = std::make_shared<TrainingTargetCounts>(1, 1, device, group);
      DetectionConfig detection;
      for (bool submit : {false, true}) {
        inputs.begin_epoch();
        auto checkout = validation.loader_checkout();
        REQUIRE(inputs.next_batch(checked_out));
        checkout.Adopt(checked_out);
        const auto enqueue = [&] {
          return lanes.enqueue(std::move(checkout), nullptr, 1, 1, 0, detection,
                               std::numeric_limits<int>::max(), 0, 0, 0, 0, false, at::kFloat,
                               TrainingSupervisionRoute::Hungarian, counts, reducer, submit ? 0 : 1,
                               {});
        };
        if (submit) {
          auto result = enqueue();
          CHECK_THROWS_WITH(result.get(), "device id exceeds c10::DeviceIndex range");
        } else {
          CHECK_THROWS_AS(enqueue(), std::out_of_range);
        }
        CHECK_NOTHROW(checkout.Release());
        CHECK_THROWS(inputs.release_batch(checked_out));
      }
    }
    inputs.begin_epoch();
    std::vector<PredictionBatchMetadata> metadata;
    for (std::uint32_t slot = 0; inputs.next_batch(checked_out); ++slot) {
      const mmltk::testsupport::ScopedTestCleanup release(
          [&] { inputs.release_batch(checked_out); });
      prepare_prediction_batch_metadata(metadata, checked_out);
      REQUIRE(metadata.size() == checked_out.num_images);
      CHECK(metadata.front().dataset_index == slot);
      CHECK(metadata.front().image_id == slot + 1U);
      auto invalid = checked_out;
      const auto outside = std::numeric_limits<std::uint32_t>::max();
      invalid.image_indices = &outside;
      CHECK_THROWS_AS(prepare_prediction_batch_metadata(metadata, invalid), std::out_of_range);
    }
  }
  CHECK(streams.size() == 4);
  validation.drain();
  validation.bind_model(master, 1, EvaluatedWeights::Ordinary);
  CHECK(validation.admit_lane() == 0);
  CHECK(validation.active_model().named_parameters()["class_embed.bias"].data_ptr() ==
        first.data_ptr());
  validation.drain();
  {
    torch::NoGradGuard guard;
    master.named_parameters()["class_embed.bias"].add_(2);
  }
  validation.bind_model(master, 2, EvaluatedWeights::Ordinary);
  CHECK(validation.admit_lane() == 0);
  const auto changed = validation.active_model().named_parameters()["class_embed.bias"];
  CHECK(torch::allclose(changed, first + 2));
  validation.drain();
  validation.bind_model(master, 2, EvaluatedWeights::Ema);
  CHECK(validation.admit_lane() == 0);
  CHECK(validation.active_model().named_parameters()["class_embed.bias"].data_ptr() !=
        changed.data_ptr());
  validation.drain();
  std::vector<PhaseTiming> updates;
  const auto observe = [&](const PhaseTiming& timing, std::size_t completed_batches) {
    CHECK(active_matcher_workspace() == nullptr);
    CHECK(completed_batches == updates.size());
    CHECK(timing.images == completed_batches);
    CHECK(timing.images <= validation.admitted_images());
    CHECK(std::isfinite(timing.seconds));
    CHECK(std::isfinite(timing.img_per_s));
    if (updates.empty()) {
      CHECK(timing.seconds == 0);
      CHECK(timing.img_per_s == 0);
    } else {
      CHECK(timing.seconds >= updates.back().seconds);
      CHECK(timing.img_per_s > 0);
    }
    if (timing.images == validation.admitted_images()) {
      REQUIRE(validation.evaluation_run().terminal());
      CHECK_FALSE(validation.evaluation_run().terminal()->cancelled);
      CHECK(std::filesystem::is_regular_file(request.output_dir / "eval_samples" / "epoch_1.png"));
    }
    updates.push_back(timing);
  };
  const auto evaluated =
      evaluate_model(request, validation, master, EvaluationPurpose::ScheduledValidation,
                     EvaluatedWeights::Ordinary, 0, 2, observe);
  CHECK(active_runtime_context() == &training);
  CHECK(active_matcher_workspace() == coordinator);
  REQUIRE(updates.size() == 8);
  CHECK(updates.back().images == 7);
  CHECK(evaluated.timing.images == 7);
  CHECK(validation.execution_facts().admitted_capacity == 4);
  REQUIRE_FALSE(evaluated.summary.mask);
  const auto sample = request.output_dir / "eval_samples" / "epoch_1.png";
  const auto with_masks = mmltk::common::io::sha256_file(sample);
  request.validation_lanes = 1;
  request.validation_profile = request.precision == ComputePrecision::Float32;
  auto serial_config = training.config();
  serial_config.workers = 6;
  RuntimeContext serial_context(serial_config, ObjectiveWorkspaces::Omitted);
  TrainingValidationRuntime serial(
      request, serial_context,
      std::make_unique<data::DatasetLoader>(loader_config, nullptr,
                                            &ForwardAdmissionObservation::Record),
      1, EvaluationMetricSet::BBoxAndMask, 3, false);
  serial.bind_model(master, 3, EvaluatedWeights::Ordinary);
  auto& workers = serial.runtime().cpu_pool();
  REQUIRE(workers.size() == 2);
  CHECK(serial.loader().num_batches() == 7);
  CHECK(serial.evaluation_run().prediction_slot_capacity(0) == 3);
  CHECK(serial.evaluation_run().encoding_capacity() == 2);
  mmltk::testsupport::TestGate held("validation match workers");
  std::vector<std::future<void>> blockers;
  for (std::size_t index = 0; index < workers.size(); ++index) {
    blockers.push_back(workers.enqueue([reader = held.receipt()] { reader.ArriveAndWait(); }));
  }
  mmltk::testsupport::AwaitedTestGate all_held(held, std::chrono::seconds(20), workers.size());
  ForwardAdmissionObservation admissions;
  updates.clear();
  auto pass = mmltk::testsupport::launch_async([&] {
    c10::cuda::CUDAGuard device_guard(device);
    ForwardAdmissionObservation::active = &admissions;
    return evaluate_model(
        request, serial, master, EvaluationPurpose::ScheduledValidation, EvaluatedWeights::Ordinary,
        0, 3, [&](const PhaseTiming& timing, std::size_t) { updates.push_back(timing); });
  });
  const auto unblock = release_on_exit(held);
  // The second real loader consumer has acquired the one forward lane while
  // every metric worker remains behind its gate. The deadline only unwinds a stuck fixture.
  mmltk::testsupport::await_test_promise(admissions.second, "second validation forward admission",
                                         std::chrono::seconds(30));
  held.Release();
  const auto reference = pass.get();
  for (auto& blocker : blockers)
    blocker.get();
  REQUIRE(updates.size() == 8);
  for (std::size_t index = 0; index < updates.size(); ++index)
    CHECK(updates[index].images == index);
  CHECK(reference.timing.images == evaluated.timing.images);
  CHECK_FALSE(reference.summary.mask);
  CHECK(mmltk::common::io::sha256_file(sample) == with_masks);
  CHECK(evaluated.summary == reference.summary);
  {
    torch::NoGradGuard guard;
    master.named_parameters()["segmentation_head.bias"].fill_(-1000);
  }
  request.validation_profile = false;
  request.val_batch_size = 2;
  loader_config.batch_size = 2;
  TrainingValidationRuntime batched(request, training,
                                    std::make_unique<data::DatasetLoader>(loader_config), 2,
                                    EvaluationMetricSet::BBoxAndMask, 3, false);
  std::vector<std::size_t> prefix;
  const auto tail = evaluate_model(request, batched, master, EvaluationPurpose::ScheduledValidation,
                                   EvaluatedWeights::Ordinary, 0, 4,
                                   [&](const PhaseTiming& timing, std::size_t batches) {
                                     CHECK(batches == prefix.size());
                                     prefix.push_back(timing.images);
                                   });
  CHECK(prefix == std::vector<std::size_t>{0, 2, 4, 6, 7});
  CHECK(tail.timing.images == 7);
  CHECK_FALSE(tail.summary.mask);
  CHECK(mmltk::common::io::sha256_file(sample) != with_masks);
  if (request.precision == ComputePrecision::Float32) {
    REQUIRE(std::filesystem::remove(sample));
    REQUIRE(std::filesystem::create_directory(sample));
    const auto rerun = [&] {
      return evaluate_model(request, batched, master, EvaluationPurpose::ScheduledValidation,
                            EvaluatedWeights::Ordinary, 0, 4,
                            [&](const PhaseTiming& timing, std::size_t) {
                              CHECK(timing.images < batched.admitted_images());
                            });
    };
    CHECK_THROWS_WITH(rerun(), "failed to write eval sample image: " + sample.string());
    REQUIRE(batched.evaluation_run().terminal());
    CHECK(batched.evaluation_run().terminal()->cancelled);
    CHECK(batched.evaluation_run().terminal()->image_count == 7U);
    testsupport::EvaluationSampleTestAccess::filter(
        batched, +[](cudaStream_t producer) {
          auto status = cudaStreamSynchronize(producer);
          return status == cudaSuccess ? cudaErrorInvalidResourceHandle : status;
        });
    CHECK_THROWS_WITH(rerun(), std::string("settle selected evaluation sample: ") +
                                   cudaGetErrorString(cudaErrorInvalidResourceHandle));
    REQUIRE(batched.evaluation_run().terminal());
    CHECK(batched.evaluation_run().terminal()->cancelled);
  }
}

TEST_CASE("Training validation owns independent capacity and versioned immutable lane weights",
          "[rfdetr][evaluation][precision][gpu]") {
  check_validation_precision(std::nullopt);
}

TEST_CASE("Training validation preserves immutable lane weights on physical storage",
          "[rfdetr][evaluation][dma_consumers][dma_inputs]") {
  SECTION("authorized file") {
    check_validation_precision(false);
  }
  SECTION("enrolled raw") {
    check_validation_precision(true);
  }
}

namespace {
struct SampleWriterFixture {
  explicit SampleWriterFixture(const std::filesystem::path& root)
      : options{.output_path = root / "sample.png", .class_catalog = {}} {}

  torch::Tensor Prime(EvaluationSampleWriter& writer) const {
    writer.Draw(image, boxes, labels, {}, options);
    writer.Flush();
    return testsupport::EvaluationSampleTestAccess::host(writer);
  }

  void CheckPartialFailure(EvaluationSampleWriter& writer) const {
    auto invalid = torch::zeros({1}, device);
    CHECK_THROWS_WITH(writer.Draw(image, boxes, labels, {}, options, &invalid),
                      "sample keypoints require their admitted class schema");
  }

  const c10::cuda::CUDAGuard device_guard{0};
  const torch::TensorOptions device = torch::TensorOptions().device(torch::kCUDA, 0);
  torch::Tensor image = torch::ones({3, 4, 4}, device);
  torch::Tensor boxes = torch::ones({1, 4}, device);
  torch::Tensor labels = torch::zeros({1}, device.dtype(torch::kInt64));
  RenderSampleOptions options;
};
}  // namespace

TEST_CASE("Sample writer retains the exact uncertain stream inputs and registered host transfer",
          "[rfdetr][evaluation][gpu][custody]") {
  const mmltk::testsupport::ScopedTempDir root("validation-sample-retirement");
  SampleWriterFixture fixture(root.path());
  static std::atomic<bool> reject{false};
  for (bool partial : {false, true}) {
    torch::Tensor host;
    const auto prior_readers = fixture.image.use_count();
    {
      EvaluationSampleWriter writer;
      reject = false;
      testsupport::EvaluationSampleTestAccess::writer(
          writer, +[](cudaStream_t stream) {
            const auto result = cudaStreamSynchronize(stream);
            return result == cudaSuccess && reject ? cudaErrorInvalidResourceHandle : result;
          });
      host = fixture.Prime(writer);
      CHECK(host.use_count() == 2);
      reject = true;
      if (partial) {
        fixture.CheckPartialFailure(writer);
      } else {
        writer.Draw(fixture.image, fixture.boxes, fixture.labels, {}, fixture.options);
        CHECK_THROWS_WITH(writer.Flush(), std::string("settle eval sample draw completion: ") +
                                              cudaGetErrorString(cudaErrorInvalidResourceHandle));
      }
      CHECK_THROWS_WITH(
          writer.Draw(fixture.image, fixture.boxes, fixture.labels, {}, fixture.options),
          "evaluation sample draw has terminal CUDA custody");
    }
    CHECK(fixture.image.use_count() > prior_readers);
    CHECK(host.use_count() == 2);
  }
}

TEST_CASE("Sample writer owns failed device selection and restoration on unbound callers",
          "[rfdetr][evaluation][gpu][custody]") {
  const mmltk::testsupport::ScopedTempDir root("validation-sample-device-custody");
  SampleWriterFixture fixture(root.path());
  enum class Boundary {
    Initialize,
    Worker,
    Destroy,
    Partial
  };
  for (auto boundary :
       {Boundary::Initialize, Boundary::Worker, Boundary::Destroy, Boundary::Partial})
    for (bool selection : {false, true}) {
      CAPTURE(boundary, selection);

      struct DeviceFailure {
        std::atomic<bool> armed{false};
        std::atomic<unsigned> selections{0};
        bool selection;
      } failure{{false}, {0}, selection};

      const mmltk::frameworks::gpu::CudaDeviceApi api{
        &failure,
        [](void* context, int* previous) noexcept {
          auto& state = *static_cast<DeviceFailure*>(context);
          const auto status = cudaGetDevice(previous);
          // Simulate a different caller device while keeping every real operation
          // on device zero, so injected failures leave the CUDA runtime healthy.
          if (status == cudaSuccess && state.armed.load())
            *previous = 1;
          return status;
        },
        [](void* context, int target) noexcept {
          auto& state = *static_cast<DeviceFailure*>(context);
          if (!state.armed.load())
            return cudaSetDevice(target);
          ++state.selections;
          if (target == 0)
            return state.selection ? cudaErrorInvalidDevice : cudaSetDevice(target);
          return state.selection ? cudaSuccess : cudaErrorInvalidValue;
        }};
      torch::Tensor host;
      const auto prior_readers = fixture.image.use_count();
      {
        EvaluationSampleWriter writer;
        testsupport::EvaluationSampleTestAccess::devices(writer, api);
        if (boundary != Boundary::Initialize) {
          host = fixture.Prime(writer);
        }
        failure.armed = true;
        const auto cause = std::string(
            cudaGetErrorString(selection ? cudaErrorInvalidDevice : cudaErrorInvalidValue));
        if (boundary == Boundary::Initialize) {
          CHECK_THROWS_WITH(
              writer.Draw(fixture.image, fixture.boxes, fixture.labels, {}, fixture.options),
              "create eval sample draw stream: " + cause);
        } else if (boundary == Boundary::Worker) {
          writer.Draw(fixture.image, fixture.boxes, fixture.labels, {}, fixture.options);
          CHECK_THROWS_WITH(writer.Flush(), "settle eval sample draw completion: " + cause);
        } else if (boundary == Boundary::Partial) {
          fixture.CheckPartialFailure(writer);
        }
        if (boundary != Boundary::Destroy)
          CHECK_THROWS_WITH(
              writer.Draw(fixture.image, fixture.boxes, fixture.labels, {}, fixture.options),
              "evaluation sample draw has terminal CUDA custody");
      }
      CHECK(failure.selections.load() == (selection ? 2U : 3U));
      if (host.defined())
        CHECK(host.use_count() == 2);
      if (boundary == Boundary::Worker || boundary == Boundary::Partial)
        CHECK(fixture.image.use_count() > prior_readers);
      MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    }
}

namespace {
EvaluationDatasetOwner staged_dataset() {
  namespace data = mmltk::backend::data;
  const mmltk::testsupport::ScopedTempDir root("staged-match-images");
  const data::testsupport::FixtureSpec spec{
    .root_dir = root.path().string(), .width = 32, .height = 32, .num_images = 2};
  data::testsupport::create_keypoint_dataset(spec);
  return EvaluationDatasetOwner(data::testsupport::compile_fixture_source(spec),
                                EvaluationMetricSet::BBoxAndKeypoint);
}

struct PredictionStagingFixture {
  const c10::cuda::CUDAGuard device_guard{0};
  const c10::cuda::CUDAStream stream = c10::cuda::getStreamFromPool(false, 0);
  const c10::cuda::CUDAStreamGuard stream_guard{stream};
  EvaluationDatasetOwner dataset = staged_dataset();
  const std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog =
      dataset.class_catalog();
  const std::int64_t joints = static_cast<std::int64_t>(catalog->keypoints(0).names.size());
};

void check_prediction_sources(const PinnedPredictionBuffers& buffers, const void* scores,
                              const void* keypoints) {
  CHECK(buffers.pending_gpu.scores.data_ptr() == scores);
  REQUIRE(buffers.pending_gpu.keypoints);
  CHECK(buffers.pending_gpu.keypoints->data_ptr() == keypoints);
}
}  // namespace

TEST_CASE("Evaluation staging preserves categories beyond the per-category evaluator cap",
          "[rfdetr][evaluation][gpu]") {
  PredictionStagingFixture fixture;
  auto& dataset = fixture.dataset;
  const auto stream = fixture.stream;
  auto slots =
      std::make_shared<PredictionBufferSlotPool>(1, PredictionBufferConfig{2, 4, std::nullopt, 0});
  auto lease = slots->acquire();
  lease.buffers->images.push_back({1, 2});
  const auto device = torch::TensorOptions().device(torch::kCUDA, 0);
  PostprocessedBatch batch{
    torch::tensor({.9F, .8F, .7F, .6F}, device).view({1, 4}),
    torch::tensor({0L, 1L, 2L, 0L}, device.dtype(torch::kInt64)).view({1, 4}),
    torch::tensor({2.F, 2.F, 30.F, 30.F}, device).repeat({4, 1}).view({1, 4, 4}), std::nullopt,
    torch::full({1}, 3, device.dtype(torch::kInt64))};
  const auto joints = static_cast<int64_t>(dataset.class_catalog()->keypoints(0).names.size());
  // A short final batch can borrow a full physical tensor. Only its first row is admitted.
  batch.scores = batch.scores.expand({2, 4});
  batch.labels = batch.labels.expand({2, 4});
  batch.boxes = batch.boxes.expand({2, 4, 4});
  batch.counts = batch.counts.expand({2});
  batch.keypoints = torch::full(
      {2, 4, joints, static_cast<int64_t>(KeypointPredictionPacket::size)}, -100.F, device);
  const auto offset = torch::arange(joints, device);
  KeypointPredictionPacket::select<^^KeypointPrediction::x>(*batch.keypoints, -1).copy_(offset + 4);
  KeypointPredictionPacket::select<^^KeypointPrediction::y>(*batch.keypoints, -1).copy_(offset + 6);
  const auto rejected = [&](const torch::Tensor& invalid, const char* reason) {
    auto malformed = batch;
    malformed.keypoints = invalid;
    CHECK_THROWS_WITH(
        stage_prediction_batch(std::move(malformed), dataset.category_count(), 1, std::move(lease),
                               0, stream.stream(), dataset.class_catalog()),
        reason);
    lease = slots->acquire();
  };
  rejected(batch.keypoints->narrow(-1, 0, 2), "invalid keypoint staging extent");
  const auto first_row = batch.keypoints->narrow(0, 0, 1);
  const auto excess_rows =
      static_cast<std::int64_t>(kMaximumPredictionTensorBytes / first_row.nbytes() + 1);
  rejected(first_row.expand({excess_rows, -1, -1, -1}),
           "RF-DETR prediction extent exceeds supported storage");
  auto staged =
      stage_prediction_batch(std::move(batch), dataset.category_count(), 1, std::move(lease), 0,
                             stream.stream(), dataset.class_catalog());
  REQUIRE(staged.keypoint_xy_cpu);
  CHECK(staged.keypoint_xy_cpu->sizes().vec() == std::vector<std::int64_t>{1, 4, joints, 2});
  CHECK(staged.keypoint_xy_cpu->is_contiguous());
  cudaPointerAttributes allocation{};
  MMLTK_REQUIRE_CUDA(cudaPointerGetAttributes(&allocation, staged.keypoint_xy_cpu->data_ptr()));
  CHECK(allocation.type == cudaMemoryTypeHost);
  EvaluationProfileRecord profile;
  mmltk::common::concurrency::WorkerPool workers(1);
  EvaluationMatchQueue queue(dataset, 1);
  enqueue_prediction_batch_matching(queue, workers, std::move(staged), &profile);
  CHECK(queue.reduce_oldest() == 1);
  const auto bbox_bytes = 4 * (5 * sizeof(float) + sizeof(std::int64_t)) + sizeof(std::int64_t);
  CHECK(profile.transferred_bytes == bbox_bytes + 4 * joints * 2 * sizeof(float));
  CHECK(profile.mask_transferred_bytes == 0);
  CHECK(dataset.facts().prediction_count == 3);
  const auto summary = dataset.evaluate(1, workers, EvaluationDetailRetention::Detailed);
  REQUIRE(summary.keypoint);
  CHECK(std::abs(summary.bbox.ap - 1) < 1e-9);
  CHECK(std::abs(summary.keypoint->ap - 1) < 1e-9);
  const auto details = dataset.take_details();
  std::size_t categories = 0;
  for (const auto& row : details) {
    if (row.area != EvaluationArea::All || !row.category)
      continue;
    const bool applicable = row.kind == EvaluationMetricKind::Box || *row.category != 2U;
    CHECK(row.available == applicable);
    CHECK(row.ground_truth_count == static_cast<unsigned>(applicable));
    if (applicable)
      CHECK(std::abs(row.average_precision.back() - 1) < 1e-9);
    ++categories;
  }
  CHECK(categories == 6);
}

TEST_CASE(
    "Independent readback retains device inputs and pinned slots through a delayed foreign stream",
    "[rfdetr][evaluation][gpu][custody]") {
  PredictionStagingFixture fixture;
  const auto producer = fixture.stream;
  const mmltk::testsupport::ScopedTestStream readback(0);
  const auto consumer = c10::cuda::getStreamFromExternal(readback.get(), 0);
  mmltk::common::concurrency::WorkerPool readers(1);
  auto pool =
      std::make_shared<PredictionBufferSlotPool>(2, PredictionBufferConfig{1, 1, std::nullopt, 0});
  auto first = pool->acquire();
  first.buffers->images.push_back({0, 1});
  const auto buffers = first.buffers;
  const auto* host = buffers->bbox.scores_cpu.data_ptr();
  const auto cuda = torch::TensorOptions().device(torch::kCUDA, 0);
  PostprocessedBatch values{torch::full({1, 1}, .75F, cuda),
                            torch::zeros({1, 1}, cuda.dtype(torch::kInt64)),
                            torch::ones({1, 1, 4}, cuda), std::nullopt};
  auto& dataset = fixture.dataset;
  const auto& catalog = fixture.catalog;
  const auto joints = fixture.joints;
  values.keypoints =
      torch::zeros({1, 1, joints, static_cast<std::int64_t>(KeypointPredictionPacket::size)}, cuda);
  KeypointPredictionPacket::select<^^KeypointPrediction::x>(*values.keypoints, -1).fill_(3);
  KeypointPredictionPacket::select<^^KeypointPrediction::y>(*values.keypoints, -1).fill_(7);
  const auto* source = values.scores.data_ptr();
  const auto* packets = values.keypoints->data_ptr();
  // Grow the slot before holding the CUDA stream, then reuse both allocations.
  static_cast<void>(stage_prediction_batch(values, dataset.category_count(), 1, std::move(first), 0,
                                           producer.stream(), catalog));
  first = pool->acquire();
  REQUIRE(first.buffers == buffers);
  const auto* coordinate_scratch = buffers->keypoint_xy_gpu.data_ptr();
  const auto* coordinate_host = buffers->keypoint_xy_cpu.data_ptr();
  at::cuda::CUDAEvent processed;
  processed.record(producer);
  processed.block(consumer);
  EvaluationProfileRecord profile;
  const bool profiled = GENERATE(false, true);
  EvaluationMatchQueue queue(dataset, 1);
  mmltk::testsupport::TestGate gate("foreign D2H");
  MMLTK_REQUIRE_CUDA(mmltk::testsupport::launch_test_gate(readback.get(), gate));
  mmltk::testsupport::ScopedTestCleanup settle([&] {
    gate.Release();
    CUDA_ASSERT_OK(cudaStreamSynchronize(readback.get()));
  });
  auto staged = stage_prediction_batch(std::move(values), dataset.category_count(), 1,
                                       std::move(first), 0, readback.get(), catalog);
  enqueue_prediction_batch_matching(queue, readers, std::move(staged),
                                    profiled ? &profile : nullptr);
  auto second = pool->acquire();
  CHECK(second.buffers != buffers);
  CHECK(cudaEventQuery(buffers->ready_event) == cudaErrorNotReady);
  check_prediction_sources(*buffers, source, packets);
  CHECK(buffers->keypoint_xy_gpu.data_ptr() == coordinate_scratch);
  CHECK(buffers->keypoint_xy_cpu.data_ptr() == coordinate_host);
  auto recycled = mmltk::testsupport::launch_async([&] { return pool->acquire(); });
  CHECK(gate.StatusBeforeRelease(recycled) != std::future_status::ready);
  CHECK(queue.reduce_oldest() == 1);
  CHECK(dataset.facts().prediction_count == 1);
  CHECK(queue.pending_images() == 0);
  const auto expected_bytes =
      (5 + 2 * static_cast<std::size_t>(joints)) * sizeof(float) + sizeof(std::int64_t);
  CHECK(profile.transferred_bytes == (profiled ? expected_bytes : 0U));
  CHECK(profile.mask_transferred_bytes == 0);
  CHECK(buffers->bbox.scores_cpu[0][0].item<float>() == .75F);
  auto reused = recycled.get();
  CHECK(reused.buffers == buffers);
  CHECK(reused.buffers->bbox.scores_cpu.data_ptr() == host);
  CHECK_FALSE(reused.buffers->pending_gpu.scores.defined());
  CHECK_FALSE(reused.buffers->pending_gpu.keypoints);
  CHECK(reused.buffers->keypoint_xy_cpu.data_ptr<float>()[0] == 3.F);
  CHECK(reused.buffers->keypoint_xy_cpu.data_ptr<float>()[1] == 7.F);
}

TEST_CASE("Prediction readback retains partial and unproved copies without recycling their slot",
          "[rfdetr][evaluation][gpu][custody]") {
  PredictionStagingFixture fixture;
  const auto stream = fixture.stream;
  auto& dataset = fixture.dataset;
  const auto& catalog = fixture.catalog;
  const auto joints = fixture.joints;
  enum class Failure {
    MissingCatalog,
    AfterCoordinateCopy,
    ReadbackEvent
  };
  for (auto failure :
       {Failure::MissingCatalog, Failure::AfterCoordinateCopy, Failure::ReadbackEvent}) {
    CAPTURE(static_cast<int>(failure));
    PredictionBufferConfig config{1, 1, std::nullopt, 0};
    if (failure != Failure::ReadbackEvent) {
      config.settlement.stream = +[](cudaStream_t pending) {
        const auto status = cudaStreamSynchronize(pending);
        return status == cudaSuccess ? cudaErrorUnknown : status;
      };
    } else {
      config.settlement.event = +[](cudaEvent_t pending) {
        const auto status = cudaEventSynchronize(pending);
        return status == cudaSuccess ? cudaErrorUnknown : status;
      };
    }
    auto pool = std::make_shared<PredictionBufferSlotPool>(1, config);
    auto lease = pool->acquire();
    lease.buffers->images.push_back({0, 1});
    const std::weak_ptr<PinnedPredictionBuffers> custody = lease.buffers;
    const auto cuda = torch::TensorOptions().device(torch::kCUDA, 0);
    PostprocessedBatch values{torch::ones({1, 1}, cuda),
                              torch::zeros({1, 1}, cuda.dtype(torch::kInt64)),
                              torch::ones({1, 1, 4}, cuda), std::nullopt};
    values.keypoints = torch::ones(
        {1, 1, joints, static_cast<std::int64_t>(KeypointPredictionPacket::size)}, cuda);
    const auto* device_scores = values.scores.data_ptr();
    const auto* device_keypoints = values.keypoints->data_ptr();
    if (failure == Failure::MissingCatalog) {
      CHECK_THROWS_WITH(stage_prediction_batch(std::move(values), dataset.category_count(), 1,
                                               std::move(lease), 0, stream.stream()),
                        "keypoint staging requires an admitted class catalog");
    } else if (failure == Failure::AfterCoordinateCopy) {
      // Mask validation follows the coordinate pack and its asynchronous copy.
      values.masks = values.scores;
      CHECK_THROWS_WITH(stage_prediction_batch(std::move(values), dataset.category_count(), 1,
                                               std::move(lease), 0, stream.stream(), catalog),
                        "predicted masks must be [batch,num_predictions,height,width]");
    } else {
      auto batch = stage_prediction_batch(std::move(values), dataset.category_count(), 1,
                                          std::move(lease), 0, stream.stream(), catalog);
      mmltk::common::concurrency::WorkerPool readers(1);
      EvaluationMatchQueue queue(dataset, 1);
      enqueue_prediction_batch_matching(queue, readers, std::move(batch), nullptr);
      CHECK_THROWS_WITH(queue.reduce_oldest(),
                        std::string("cudaEventSynchronize for prediction staging slot: ") +
                            cudaGetErrorString(cudaErrorUnknown));
      CHECK(dataset.facts().prediction_count == 0);
    }
    CHECK_THROWS(pool->acquire());
    pool.reset();
    auto retained = custody.lock();
    REQUIRE(retained);
    check_prediction_sources(*retained, device_scores, device_keypoints);
    if (failure != Failure::MissingCatalog) {
      CHECK(retained->keypoint_xy_gpu.numel() == joints * 2);
      CHECK(retained->keypoint_xy_cpu.numel() == joints * 2);
    }
    CHECK(retained->settlement_failure == cudaErrorUnknown);
  }
}
