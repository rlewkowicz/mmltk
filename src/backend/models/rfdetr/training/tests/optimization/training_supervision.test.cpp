#include "backend/data/catalog/class_catalog.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "backend/data/catalog/keypoint_visibility.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_file_layout.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/data/mask_run.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include <cstddef>
#include <functional>
#include <stdexcept>
#include <stop_token>
#include "backend/data/loading/dataset_loader.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/process/subprocess_utils.h"
#include <optional>
#include "backend/ml/torch/tests/catch_support.h"
#include "checkpoint/detail/training_artifact.h"
#include "checkpoint/detail/training_session_checkpoint.h"
#include "checkpoint/detail/model_merging.h"
#include "distributed/distributed_launch.h"
#include "distributed/training_gradient_fixture.h"
#include "distributed/detail/training_distributed.h"
#include "telemetry/training_metrics.h"
#include <sys/wait.h>
#include <torch/csrc/distributed/c10d/Backend.hpp>
#include "backend/models/rfdetr/augmentation/annotation_support.h"
#include "backend/models/rfdetr/core/reflected_tensor_packet.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/tests/training_fixture.h"
#include "backend/models/rfdetr/core/supervision/training_mask_loss.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/core/tests/model_config_fixture.h"
#include "frameworks/serialization/reflected_json.h"
#include "frameworks/serialization/reflected_cbor.h"
#include "backend/ml/torch/tests/tensor_fixture.h"
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <ATen/cuda/CUDAContext.h>
#include <ATen/cuda/CUDAGeneratorImpl.h>
#include "backend/models/rfdetr/core/matching/matcher_workspace.h"
#include "backend/models/rfdetr/core/runtime.h"
#include "common/system/execution_policy.h"
#include "common/system/numa_topology.h"
#include "common/io/scoped_fd.h"
#include "backend/models/rfdetr/augmentation/sampling.h"
#include <cuda_runtime.h>
#include <catch2/matchers/catch_matchers.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <unistd.h>
#include <spdlog/common.h>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <tuple>
#include "test_support/async/async_test_utils.hpp"
#include "test_support/profile/profile_runner_common.h"
#include "profile/train_profile_options.h"
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>
#include <system_error>
#include <vector>
#include "backend/ml/torch/archive.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/models/rfdetr/core/tests/checkpoint_fixture_support/checkpoint_fixture_support.h"
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
#include "backend/models/rfdetr/core/tests/checkpoint_fixture_support/upstream_oracle_fixture.h"
#endif
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/gpu/cuda_test_gate.h"
#include "test_support/filesystem_test_utils.hpp"
#include "backend/models/rfdetr/augmentation/gpu_augment.h"
#include "backend/models/rfdetr/augmentation/tests/gpu_augment_test_support.h"
#include "backend/models/rfdetr/augmentation/tests/copy_paste_fixture.h"
#include "checkpoint/detail/checkpoint_private.h"
#include "checkpoint.h"
#include "optimization/native_optimizer_private.h"
#include "optimization/training_ops_private.h"
#include "detail/training_step.h"
#include "optimization/model_ema.h"
#include "checkpoint/detail/training_continuation.h"
#include "checkpoint/training_continuation_fixture.h"
#include "input/detail/target_builder_private.h"
#include "detail/training_lanes.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "model_state_fixture.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "train.h"
#include "backend/data/tests/test_fixture.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include "backend/models/rfdetr/core/supervision/training_supervision.h"
#include "backend/models/rfdetr/core/detection_ops.h"
#include "input/detail/gpu_augment_private.h"
import mmltk.backend.models.rfdetr.augmentation.augmentation_metadata;
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::models::rfdetr::test_support {
struct TargetScratchTestAccess final {
  static void BeforeStagingWait(TargetScratch& owner, decltype(&cudaEventSynchronize) wait) {
    owner.staging_wait_ = wait;
  }

  static auto CopyState(const TargetScratch& owner) {
    return std::tuple{owner.active_staging_slot_, owner.device_slots_used_,
                      owner.consumers_pending_,
                      owner.staging_slots_[owner.active_staging_slot_].consumers_pending};
  }

  static cudaError_t ConsumerStatus(const TargetScratch& owner, std::size_t slot) {
    return cudaEventQuery(
        reinterpret_cast<cudaEvent_t>(owner.staging_slots_.at(slot).consumers_retired_event));
  }
};

struct GpuBatchAugmenterTestAccess final {
  static inline std::size_t image_uploads = 0, metadata_uploads = 0, image_bytes = 0;

  static void CountCopies(GpuBatchAugmenter& owner, std::size_t bytes) {
    image_bytes = bytes;
    image_uploads = metadata_uploads = 0;
    owner.copy_ = +[](void* destination, const void* source, std::size_t count, cudaMemcpyKind kind,
                      cudaStream_t stream) {
      if (kind == cudaMemcpyHostToDevice) {
        if (count == image_bytes)
          ++image_uploads;
        else
          ++metadata_uploads;
      }
      return cudaMemcpyAsync(destination, source, count, kind, stream);
    };
  }

  static std::size_t NextSlot(const GpuBatchAugmenter& owner) { return owner.next_staging_slot_; }

  static const auto& Materialized(const GpuBatchAugmenter& owner) {
    return owner.materialized_donors_;
  }

  static torch::Tensor Originals(const GpuBatchAugmenter& owner) {
    return owner.resources_->donor_images_;
  }

  static void FailCacheWait(GpuBatchAugmenter& owner) {
    owner.stream_wait_ = +[](cudaStream_t) {
      return cudaErrorLaunchFailure;
    };
  }

  static void FailUploadWait(GpuBatchAugmenter& owner) {
    owner.event_wait_ = +[](cudaEvent_t) {
      return cudaErrorLaunchFailure;
    };
  }

  static std::weak_ptr<const void> Custody(const GpuBatchAugmenter& owner) {
    return owner.resources_;
  }

  static auto Fact(const GpuBatchAugmenter& owner) { return owner.retirement_.fact(); }
};
}  // namespace mmltk::backend::models::rfdetr::test_support

namespace {
namespace test = mmltk::testsupport;
namespace data = mmltk::backend::data;
namespace rf = mmltk::backend::models::rfdetr;
namespace ml = mmltk::backend::ml;
namespace wire = mmltk::frameworks::serialization;
namespace serial = mmltk::backend::ml::serialization;
using data::PackedInstance;
using data::RLEPair;
using Access = rf::test_support::GpuBatchAugmenterTestAccess;
constexpr char kSupervisionTags[] = "[model][rfdetr][training][supervision][training_supervision]";
constexpr char kUnverifiedGpu[] = "CUDA device unavailable; GPU coverage remains unverified";

auto perceptual_augmentation_config() {
  auto config = rf::test_support::isolated_augmentation_config();
  config.resize = {.probability = 1.F, .min_strength = 1.F, .max_strength = 1.F};
  config.perceptual_downscale = true;
  return config;
}

rf::TrainingProgressDocument read_training_progress(const std::filesystem::path& directory) {
  std::ifstream input(directory / "progress.json");
  return wire::decode_reflected_json<rf::TrainingProgressDocument>(
      nlohmann::json::parse(input).dump(),
      {.max_bytes = rf::kTrainingProgressDocumentBytes, .max_items = 24576, .max_depth = 32});
}

rf::NativeRfDetrConfig tiny_native_training_config() {
  auto config = rf::test_support::two_layer_config();
  config.two_stage = true;
  return config;
}

rf::DetectionConfig training_detection_fixture(const rf::NativeRfDetrConfig& config) {
  auto detection = rf::testsupport::detection_fixture_base(config);
  detection.include_masks = config.has_masks();
  detection.mask_point_sample_ratio = config.mask_point_sample_ratio;
  rf::populate_default_detection_weights(detection);
  return detection;
}

rf::TrainRequest gradient_update_request(double learning_rate = 1e-3) {
  rf::TrainRequest request;
  request.recipe.optimizer = rf::TrainOptimizerKind::AdamW;
  request.recipe.lr = learning_rate;
  // Zero decay separates inactive gradients from legitimate AdamW decay.
  request.recipe.weight_decay = 0.0;
  return request;
}

using TrainingParameters = torch::OrderedDict<std::string, torch::Tensor>;
using ParameterValues = std::unordered_map<std::string, torch::Tensor>;

torch::Tensor capture_update_parameter(const TrainingParameters& parameters,
                                       const rf::NativeOptimizer& optimizer,
                                       const std::string& name, bool active) {
  const auto* parameter = parameters.find(name);
  REQUIRE(parameter);
  ml::testsupport::require_finite_gradient(*parameter);
  REQUIRE((parameter->grad().abs().sum().item<float>() > 0.F) == active);
  REQUIRE(std::find(optimizer.parameter_names().begin(), optimizer.parameter_names().end(), name) !=
          optimizer.parameter_names().end());
  return parameter->detach().clone();
}

void check_parameter_update(rf::NativeOptimizer& optimizer, const TrainingParameters& parameters,
                            const ParameterValues& before_update,
                            std::function_ref<bool(std::string_view)> active) {
  optimizer.step();
  for (const auto& [name, before] : before_update) {
    const auto* parameter = parameters.find(name);
    REQUIRE(parameter);
    REQUIRE(torch::isfinite(*parameter).all().item<bool>());
    REQUIRE(torch::equal(before, *parameter) == !active(name));
  }
}

[[nodiscard]] c10::cuda::CUDAStream training_test_stream(int device = 0) {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(device));
  return c10::cuda::getStreamFromPool(false, static_cast<c10::DeviceIndex>(device));
}

[[nodiscard]] auto training_stream_or_skip(const char* reason) {
  MMLTK_SKIP_IF_NO_CUDA(reason);
  return c10::cuda::CUDAStreamGuard(training_test_stream());
}
#if defined(USE_C10D_NCCL)
class FailingCollectiveWork final : public c10d::Work {
public:
  explicit FailingCollectiveWork(std::atomic<int>& waits)
      : c10d::Work(0, c10d::OpType::ALLREDUCE), waits_(&waits) {}

  bool wait(std::chrono::milliseconds = kNoTimeout) override {
    ++*waits_;
    throw std::runtime_error("deterministic collective wait failure");
  }

private:
  std::atomic<int>* waits_;
};

class FailingCollectiveBackend final : public c10d::Backend {
public:
  FailingCollectiveBackend() : c10d::Backend(0, 2) {}

  const std::string getBackendName() const override { return "failing-test-collective"; }

  c10::intrusive_ptr<c10d::Work> allreduce(
      std::vector<at::Tensor>&, const c10d::AllreduceOptions& = c10d::AllreduceOptions()) override {
    ++allreduces;
    return c10::make_intrusive<FailingCollectiveWork>(waits);
  }

  void abort() override { ++aborts; }

  std::atomic<int> allreduces = 0;
  std::atomic<int> waits = 0;
  std::atomic<int> aborts = 0;
};
#endif
rf::NativeRfDetrConfig supervision_config() {
  rf::NativeRfDetrConfig config;
  config.num_classes = 3;
  config.num_queries = 2;
  config.num_select = 2;
  config.dec_layers = 1;
  config.group_detr = 1;
  config.hidden_dim = 8;
  config.training_supervision.assignment = rf::TrainAssignmentKind::MatchFree;
  return config;
}

void check_copy_paste_targets(const rf::PreparedTargets& targets,
                              const std::span<const std::uint64_t> support_by_class,
                              const std::vector<rf::AugmentationPreviewAnnotation>& preview,
                              const torch::Tensor& points) {
  const auto boxes = targets.all_boxes.cpu(), areas = targets.all_area.cpu(),
             ids = targets.all_labels.cpu();
  const auto box = boxes.accessor<float, 2>();
  const auto area = areas.accessor<float, 1>();
  const auto id = ids.accessor<std::int64_t, 1>();
  const auto expected_count =
      std::ranges::count_if(support_by_class, [](auto bits) { return bits != 0; });
  REQUIRE(boxes.size(0) == expected_count);
  REQUIRE(preview.size() == static_cast<std::size_t>(expected_count));
  torch::Tensor sampled;
  if (targets.packed_masks && expected_count != 0)
    sampled = rf::sample_target_masks(
                  *targets.packed_masks,
                  torch::arange(expected_count, points.options().dtype(torch::kInt64)), points,
                  "ring support")
                  .cpu();
  for (std::int64_t i = 0; i < expected_count; ++i) {
    REQUIRE(id[i] >= 0);
    REQUIRE(static_cast<std::size_t>(id[i]) < support_by_class.size());
    const auto support = support_by_class[static_cast<std::size_t>(id[i])];
    int x0 = 8, y0 = 8, x1 = 0, y1 = 0, count = 0;
    for (int p = 0; p < 64; ++p) {
      const bool present = (support & (1ULL << p)) != 0;
      if (sampled.defined())
        CHECK((sampled.accessor<float, 2>()[i][p] > .5F) == present);
      if (!present)
        continue;
      ++count;
      x0 = std::min(x0, p % 8);
      y0 = std::min(y0, p / 8);
      x1 = std::max(x1, p % 8 + 1);
      y1 = std::max(y1, p / 8 + 1);
    }
    REQUIRE(count != 0);
    CHECK(area[i] == static_cast<float>(count));
    CHECK(box[i][0] == static_cast<float>(x0 + x1) / 16.F);
    CHECK(box[i][1] == static_cast<float>(y0 + y1) / 16.F);
    CHECK(box[i][2] == static_cast<float>(x1 - x0) / 8.F);
    CHECK(box[i][3] == static_cast<float>(y1 - y0) / 8.F);
    const auto& annotation = preview[static_cast<std::size_t>(i)];
    CHECK(annotation.class_id == id[i]);
    CHECK(annotation.box_xyxy ==
          std::array<float, 4>{static_cast<float>(x0) / 8.F, static_cast<float>(y0) / 8.F,
                               static_cast<float>(x1) / 8.F, static_cast<float>(y1) / 8.F});
    CHECK(annotation.visible_area_pixels == static_cast<float>(count));
  }
}

void require_lane_refresh(rf::NativeRfDetrModel& seed, const std::string& compiled_path) {
  c10::cuda::CUDAGuard device_guard(c10::DeviceIndex{0});
  rf::TrainRequest request;
  request.device_id = 0;
  request.compilation_mode = rf::CompilationMode::kNone;
  request.lanes = 2;
  request.batch_size = 1;
  request.grad_accum_steps = 2;
  rf::RuntimeContext runtime(rf::resolve_runtime_config(4, request.lanes, 2, {}, 0),
                             rf::ObjectiveWorkspaces::Omitted);
  data::DatasetLoader::Config loader_config;
  loader_config.compiled_path = compiled_path;
  loader_config.batch_size = 1;
  data::DatasetLoader loader(loader_config);
  rf::test_support::AugmentationExecution execution;
  auto source = rf::make_train_lane_model(seed, 0);
  const std::vector<std::string> names{"class_embed.bias"};
  rf::TrainingLanes lanes(request, runtime, loader, source, names, request.lanes, 1,
                          execution.context);
  const auto initial = lanes.gradient_leaves();
  REQUIRE(initial.size() == 2);
  REQUIRE(initial[0].size() == 1);
  REQUIRE(initial[1].size() == 1);
  REQUIRE_FALSE(initial[0][0].is_alias_of(initial[1][0]));
  for (const bool replace : {false, true}) {
    // A move assignment replaces every registered tensor at the same model address.
    if (replace)
      *source = std::move(*rf::make_train_lane_model(seed, 0));
    auto parameter = source->named_parameters()[names.front()];
    {
      torch::NoGradGuard guard;
      parameter.fill_(replace ? 7.F : 3.F);
      parameter.requires_grad_(replace);
    }
    lanes.reconfigure(*source, names, request.gpu_augmentation, 1, request.compilation_mode);
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    const auto refreshed = lanes.gradient_leaves();
    REQUIRE(refreshed.size() == initial.size());
    for (std::size_t lane = 0; lane < refreshed.size(); ++lane) {
      REQUIRE(refreshed[lane].size() == 1);
      const auto& leaf = refreshed[lane].front();
      CHECK(leaf.is_same(initial[lane].front()));
      CHECK_FALSE(leaf.is_alias_of(parameter));
      CHECK(leaf.requires_grad() == replace);
      CHECK(torch::equal(leaf, parameter));
    }
  }
}

void check_train_profile_options() {
  using mmltk::testsupport::parse_profile_options;
  using rf::test_support::kTrainProfileOptions;
  const auto defaults =
      parse_profile_options(std::array{"--weights-path", "base.pt"}, kTrainProfileOptions);
  REQUIRE(defaults);
  CHECK(defaults->workers == 16);
  CHECK(defaults->assignment == "hungarian");
  CHECK_FALSE(defaults->denoising);
  CHECK(defaults->num_images == 24);
  CHECK(defaults->compile_workers == -1);
  const auto selected = parse_profile_options(std::array{"--weights-path",
                                                         "base.pt",
                                                         "--dn",
                                                         "--keep-artifacts",
                                                         "--dn",
                                                         "--assignment",
                                                         "match-free",
                                                         "--workers",
                                                         "2",
                                                         "--workers",
                                                         "0",
                                                         "--device-id",
                                                         "1",
                                                         "--batch-size",
                                                         "4",
                                                         "--cpu-affinity",
                                                         "2-5",
                                                         "--repetitions",
                                                         "3",
                                                         "--warmup-runs",
                                                         "2",
                                                         "--seed",
                                                         "-1"},
                                              kTrainProfileOptions);
  REQUIRE(selected);
  CHECK(selected->denoising);
  CHECK(selected->keep_artifacts);
  CHECK(selected->assignment == "match-free");
  CHECK(selected->workers == 0);
  CHECK(selected->device_id == 1);
  CHECK(selected->batch_size == 4);
  CHECK(selected->cpu_affinity == "2-5");
  CHECK(selected->repetitions == 3);
  CHECK(selected->warmup_runs == 2);
  CHECK(selected->seed == -1);
  CHECK_FALSE(parse_profile_options(std::array{"--weights-path"}, kTrainProfileOptions));
  CHECK_FALSE(parse_profile_options(std::array{"--weights-path=base.pt"}, kTrainProfileOptions));
  CHECK_FALSE(parse_profile_options(std::array{"--denoising"}, kTrainProfileOptions));
  CHECK_THROWS_WITH(parse_profile_options(std::array{"--weights-path", "base.pt", "--seed", "12x"},
                                          kTrainProfileOptions),
                    "invalid integer for --seed: 12x");
  CHECK_THROWS_WITH(
      parse_profile_options(std::array{"--weights-path", "base.pt", "--assignment", "MatchFree"},
                            kTrainProfileOptions),
      "assignment must use the canonical spelling 'hungarian' or 'match-free'");
  CHECK_THROWS_WITH(
      parse_profile_options(std::array{"--weights-path", "base.pt", "--num-images", "23"},
                            kTrainProfileOptions),
      "RF-DETR matcher-route profile requires the complete 24-image fixture");
}

void test_all_supervision_routes_execute_fixture_backed_training(std::optional<bool> backend = {}) {
  MMLTK_SKIP_IF_NO_CUDA(kUnverifiedGpu);
  const test::ScopedTempDir directory("mmltk_rfdetr_supervision_routes");
  const auto& root = directory.path();
  data::testsupport::FixtureSpec fixture;
  fixture.root_dir = root.string();
  fixture.width = 64;
  fixture.height = 64;
  fixture.num_images = 12;
  data::testsupport::create_synthetic_dataset(fixture);
  {
    const auto annotated = std::filesystem::path(data::testsupport::dataset_dir(fixture)) /
                           fixture.split / "000011.jsonl";
    std::ifstream input(annotated);
    std::string annotation;
    REQUIRE(static_cast<bool>(std::getline(input, annotation)));
    input.close();
    std::ofstream output(annotated, std::ios::app);
    REQUIRE(output.good());
    for (int additional = 0; additional < 3; ++additional)
      output << annotation << '\n';
    // Distinct source identities keep both lane caches populated and permit
    // deterministic copy-paste between over-capacity images. Images 9, 10,
    // and 12 remain empty so all routes still exercise mixed batches.
    for (int image_index = 1; image_index <= 8; ++image_index) {
      const auto destination =
          annotated.parent_path() / ("00000" + std::to_string(image_index) + ".jsonl");
      std::ofstream annotations(destination, std::ios::trunc);
      REQUIRE(annotations.good());
      for (int instance = 0; instance < 4; ++instance)
        annotations << annotation << '\n';
    }
  }
  {
    const auto second_annotated = std::filesystem::path(data::testsupport::dataset_dir(fixture)) /
                                  fixture.split / "000012.jsonl";
    std::ofstream clear_annotations(second_annotated, std::ios::trunc);
    REQUIRE(clear_annotations.good());
  }
  auto compiler = data::testsupport::compiler_config(fixture);
  compiler.target_width = 64;
  compiler.target_height = 64;
  const auto compile_plan = data::DatasetCompiler::prepare(compiler, {fixture.split});
  data::DatasetCompiler::compile(compile_plan, 0U);
  std::optional<data::testsupport::PhysicalTargets> targets;
  auto compiled_path = data::testsupport::compiled_bin_path(fixture);
  if (backend) {
    targets.emplace(*backend, root);
    compiled_path = targets->publish(compiled_path, root / "physical").string();
  }
  const int source_device =
      backend ? data::testsupport::qualified_dma_pool(data::CompiledDataset::open(compiled_path))
                    .context()
                    .device()
              : 0;
  const auto transfer_choice =
      backend ? data::SourceTransfer::DmaRequired : data::SourceTransfer::H2d;
  auto config = rf::native_config_from_preset(rf::model_presets().front());
  config.resolution = 64;
  config.num_classes = static_cast<int>(compile_plan.class_catalog.size()) + 1;
  config.num_queries = 2;
  config.num_select = 2;
  config.task = rf::ModelTask::Detection;
  rf::NativeRfDetrModel seed_model(config,
                                   rf::native_training_class_layout(compile_plan.class_catalog));
  rf::DecodedNativeModelState checkpoint;
  checkpoint.metadata = rf::testsupport::model_checkpoint_metadata(
      seed_model, "training-route-test", (root / "seed.pt").string());
  const auto& seed_module = (seed_model);
  rf::testsupport::set_synthetic_model_state(
      checkpoint, rf::testsupport::clone_normalized_model_state(seed_module));
  const auto weights = root / "seed.pt";
  rf::save_native_checkpoint(weights, checkpoint);
  if (!backend)
    require_lane_refresh(seed_model, compiled_path);
  const std::array routes{
    rf::TrainingSupervisionConfig{},
    [] {
      rf::TrainingSupervisionConfig value;
      value.assignment = rf::TrainAssignmentKind::MatchFree;
      return value;
    }(),
    [] {
      rf::TrainingSupervisionConfig value;
      value.denoising.enabled = true;
      return value;
    }(),
    [] {
      rf::TrainingSupervisionConfig value;
      value.assignment = rf::TrainAssignmentKind::MatchFree;
      value.denoising.enabled = true;
      return value;
    }(),
  };
  const auto require_selected_evaluation = [&fixture](const rf::TrainRequest& request,
                                                      const rf::TrainRunResult& result) {
    std::ifstream metrics(request.output_dir / "metrics.jsonl");
    REQUIRE(metrics.good());
    std::string line;
    bool starting = false;
    bool completed = false;
    std::array<bool, 3> pass_started{}, pass_completed{};
    // The fixture has one rank; usable full microbatches exclude its tail.
    const auto expected_images = (fixture.num_images / request.batch_size) * request.batch_size;
    while (std::getline(metrics, line)) {
      const auto record = wire::decode_reflected_json<rf::TrainingRecord>(
          line, {.max_bytes = rf::kTrainingRecordBytes, .max_items = 8192, .max_depth = 32});
      const auto& progress = record.progress;
      REQUIRE(record.format_version == 3);
      if (progress.phase == rf::TrainingPhase::Validate) {
        REQUIRE(progress.evaluation_purpose);
        const auto purpose = *progress.evaluation_purpose;
        const auto index = static_cast<std::size_t>(purpose);
        const auto identity = rf::training_metric_source(record);
        const auto& selected = result.selected->artifact;
        switch (purpose) {
          case rf::EvaluationPurpose::ScheduledValidation:
            REQUIRE(identity == rf::TrainingMetricSource{
                                  rf::TrainingRecordScope::Model, result.history.front().model_id,
                                  request.use_ema ? rf::EvaluatedWeights::Ema
                                                  : rf::EvaluatedWeights::Ordinary});
            break;
          case rf::EvaluationPurpose::SelectionValidation:
            REQUIRE(identity == rf::TrainingMetricSource{rf::TrainingRecordScope::Session, 0,
                                                         rf::EvaluatedWeights::Soup});
            break;
          case rf::EvaluationPurpose::FinalTest:
            REQUIRE(identity == rf::TrainingMetricSource{rf::TrainingRecordScope::SelectedOutput,
                                                         selected.model_id, selected.weights});
            break;
        }
        REQUIRE_FALSE(progress.val_loss);
        REQUIRE_FALSE(progress.distribution);
        REQUIRE(progress.global_optimizer_step == 0);
        REQUIRE(progress.train_loss == 0);
        REQUIRE(std::cmp_equal(progress.total_images, fixture.num_images));
        REQUIRE(progress.completed_images <= progress.total_images);
        REQUIRE(std::cmp_equal(
            progress.total_batches,
            (fixture.num_images + request.val_batch_size - 1) / request.val_batch_size));
        REQUIRE_FALSE(progress.scalars.total.has_value());
        if (progress.completed_images == 0) {
          pass_started[index] = true;
          REQUIRE(record.role == rf::TrainingRecordRole::Boundary);
          REQUIRE(progress.elapsed_seconds == 0);
          REQUIRE(progress.images_per_second == 0);
        } else {
          REQUIRE(pass_started[index]);
          REQUIRE(progress.elapsed_seconds > 0);
          REQUIRE(progress.images_per_second > 0);
        }
        pass_completed[index] |= progress.completed_images == progress.total_images;
        continue;
      }
      REQUIRE_FALSE(progress.evaluation_purpose);
      if (progress.scope == rf::TrainingRecordScope::Session &&
          progress.phase != rf::TrainingPhase::Starting)
        continue;
      REQUIRE(progress.total_images == expected_images);
      REQUIRE(progress.total_images == progress.total_batches * request.batch_size);
      REQUIRE(progress.completed_images == progress.completed_batches * request.batch_size);
      REQUIRE(progress.completed_images <= progress.total_images);
      REQUIRE(progress.epoch == result.last_epoch);
      if (progress.phase == rf::TrainingPhase::Starting) {
        starting = true;
        REQUIRE(progress.completed_images == 0);
        REQUIRE_FALSE(progress.scalars.total.has_value());
      }
      if (progress.phase == rf::TrainingPhase::Completed) {
        completed = true;
        REQUIRE(progress.completed_images == expected_images);
        REQUIRE(progress.completed_images > 0);
      }
    }
    REQUIRE(starting);
    REQUIRE(completed);
    const std::array expected_passes{
      true, rf::effective_final_policy(request.lane_configuration) == rf::TrainFinalPolicy::Uniform,
      !request.test_compiled_path.empty()};
    REQUIRE(pass_started == expected_passes);
    REQUIRE(pass_completed == expected_passes);
    REQUIRE(result.history.size() == 1);
    const auto& epoch = result.history.front();
    REQUIRE((epoch.artifact->weights == rf::EvaluatedWeights::Ema) == request.use_ema);
    REQUIRE_FALSE(epoch.val_loss);
    REQUIRE(epoch.val->bbox.available);
    const auto expected_selection =
        rf::effective_final_policy(request.lane_configuration) == rf::TrainFinalPolicy::Uniform
            ? rf::EvaluatedWeights::Soup
        : request.use_ema ? rf::EvaluatedWeights::Ema
                          : rf::EvaluatedWeights::Ordinary;
    REQUIRE(result.selected->artifact.weights == expected_selection);
    REQUIRE(result.test_summary.has_value() == !request.test_compiled_path.empty());
    const auto samples = request.output_dir / "eval_samples";
    const auto sample = samples / ("epoch_" + std::to_string(epoch.epoch + 1) + ".png");
    // A completed run has flushed a real PNG with the compiled image geometry.
    // The final test must not publish an additional sample.
    const std::array<unsigned char, 24> expected_header{
      137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 0, 64, 0, 0, 0, 64};
    std::array<unsigned char, 24> header{};
    std::ifstream image(sample, std::ios::binary);
    REQUIRE(image.read(reinterpret_cast<char*>(header.data()), header.size()).good());
    REQUIRE(header == expected_header);
    REQUIRE(std::filesystem::file_size(sample) > header.size());
    std::size_t sample_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(samples)) {
      REQUIRE(entry.path() == sample);
      ++sample_count;
    }
    REQUIRE(sample_count == 1);
  };
  const auto supervision_request = [&](std::size_t route_index, int lanes) {
    rf::TrainRequest request;
    request.device_id = source_device;
    request.source_transfer = transfer_choice;
    request.train_compiled_path =
        std::filesystem::path(compiled_path).lexically_relative(std::filesystem::current_path());
    request.val_compiled_path = std::filesystem::path(".") / request.train_compiled_path;
    request.weights_path = weights;
    request.preset_name = config.preset_name;
    request.val_batch_size = 12;
    request.num_queries = static_cast<std::size_t>(config.num_queries);
    request.epochs = 1;
    request.workers = 4;
    request.lanes = lanes;
    request.compilation_mode =
        lanes > 1 ? rf::CompilationMode::kSelective : rf::CompilationMode::kNone;
    request.precision = rf::ComputePrecision::Float32;
    request.progress_bar = false;
    if (route_index == 0 && lanes > 1)
      request.gpu_augmentation = rf::test_support::isolated_augmentation_config(1.0F);
    request.training_supervision = routes[route_index];
    return request;
  };
  for (std::size_t route_index = 0; route_index < routes.size(); ++route_index) {
    for (const int lanes : {1, 2}) {
      CAPTURE(route_index, lanes);
      auto request = supervision_request(route_index, lanes);
      request.output_dir =
          root / ("route-" + std::to_string(route_index) + "-lanes-" + std::to_string(lanes));
      request.batch_size = lanes == 1 ? 5 : 2;
      request.recipe.optimizer = route_index == 0 && lanes == 1 ? rf::TrainOptimizerKind::Muon
                                                                : rf::TrainOptimizerKind::AdamW;
      request.use_ema = route_index == routes.size() - 1 && lanes == 2;
      if ((route_index == 0 && lanes == 1) || request.use_ema)
        request.test_compiled_path = request.val_compiled_path;
      if (route_index == routes.size() - 1 && lanes == 2) {
        request.gpu_augmentation.enabled = true;
        request.gpu_augmentation.copy_paste_probability = 1.0F;
        // Exercise both selection evaluation and final test from a pruned artifact
        // after training with Match-Free, denoising, and EMA enabled.
        request.lane_configuration.final_policy = rf::TrainFinalPolicy::Uniform;
      }
      rf::TrainRunResult result;
      if (route_index == 0 && lanes == 1) {
        std::stop_source cancelled;
        cancelled.request_stop();
        REQUIRE_THROWS_AS(rf::run_training(request, cancelled.get_token()), rf::TrainingCancelled);
        CHECK_FALSE(std::filesystem::exists(request.output_dir / "session.json"));
        CHECK_FALSE(std::filesystem::exists(request.output_dir / "results.json"));
      }
      if (!backend && route_index == 0 && lanes == 1) {
        // Hold the first session commit at its real pointer lock. An admitted
        // generation must finish before Stop, and Resume must consume it intact.
        auto interrupted = request;
        interrupted.output_dir = root / "stop-at-publication";
        interrupted.epochs = 2;
        std::filesystem::create_directories(interrupted.output_dir);
        const auto lock = interrupted.output_dir / ".session.lock";
        test::write_text_file(lock, "");
        const auto train = [&](std::stop_token stop) {
          (void)rf::run_training(interrupted, stop);
        };
        REQUIRE_THROWS_AS(test::cancel_at_file_lock(lock, train, test::LockRelease::AtStop,
                                                    "finish admitted training checkpoint",
                                                    std::chrono::seconds(30)),
                          rf::TrainingCancelled);
        const auto stopped = read_training_progress(interrupted.output_dir);
        REQUIRE(stopped.record.role == rf::TrainingRecordRole::Terminal);
        const auto& terminal = stopped.record.progress;
        REQUIRE(terminal.phase == rf::TrainingPhase::Cancelled);
        CHECK(terminal.epoch == 0);
        CHECK(terminal.total_epochs == interrupted.epochs);
        CHECK_FALSE(terminal.failure);
        CHECK_FALSE(std::filesystem::exists(interrupted.output_dir / "results.json"));
        REQUIRE(terminal.full_checkpoint_path == interrupted.output_dir / "session.json");
        interrupted.weights_path.clear();
        interrupted.resume_path = terminal.full_checkpoint_path;
        REQUIRE_THROWS_AS(
            test::cancel_at_file_lock(lock, train, test::LockRelease::AfterSettlement,
                                      "cancel blocked session admission", std::chrono::seconds(5)),
            rf::TrainingCancelled);
        const auto continued = rf::run_training(interrupted);
        CHECK(continued.completed_epochs == 1);
        CHECK(continued.last_epoch == 1);
        REQUIRE(continued.selected);
      }
      REQUIRE_NOTHROW(result = rf::run_training(request));
      if (backend && route_index == 0 && lanes == 1) {
        auto reference = request;
        reference.source_transfer = data::SourceTransfer::H2d;
        reference.output_dir = root / "matched-compatibility";
        const auto matched = rf::run_training(reference);
        REQUIRE(matched.history.size() == result.history.size());
        REQUIRE_FALSE(matched.history.empty());
        CHECK(matched.history.front().train_loss == result.history.front().train_loss);
      }
      require_selected_evaluation(request, result);
      if (route_index == 0 && lanes == 1) {
        auto failed_publication = request;
        failed_publication.output_dir = root / "failed-session-publication";
        std::filesystem::create_directories(failed_publication.output_dir / "session.json.staging");
        // CLEANUP-IGNORE: Session publication and selected-model publication independently verify error terminals with different retained checkpoint requirements.
        REQUIRE_THROWS(rf::run_training(failed_publication));
        const auto failed_document = read_training_progress(failed_publication.output_dir);
        CHECK(failed_document.record.progress.phase == rf::TrainingPhase::Error);
        CHECK(failed_document.record.progress.full_checkpoint_path.empty());
        CHECK_FALSE(std::filesystem::exists(failed_publication.output_dir / "session.json"));
        // Finite classifier logits overflow the real criterion's scalar sum.
        // Initialization remains finite, so this reaches lane result settlement
        // and the optimizer attempt's loss-failure path, not admission rejection.
        {
          torch::NoGradGuard no_grad;
          seed_model.named_parameters(true)["class_embed.bias"].fill_(
              std::numeric_limits<float>::max() / 2);
        }
        rf::testsupport::set_synthetic_model_state(
            checkpoint, rf::testsupport::clone_normalized_model_state(seed_model));
        const auto failure_weights = root / "nonfinite-criterion.pt";
        rf::save_native_checkpoint(failure_weights, checkpoint);
        auto failing = request;
        failing.weights_path = failure_weights;
        failing.output_dir = root / "nonfinite-criterion";
        std::string failure;
        try {
          static_cast<void>(rf::run_training(failing));
        } catch (const std::runtime_error& error) {
          failure = error.what();
        }
        INFO(failure);
        REQUIRE(failure.contains(
            "non-finite RF-DETR loss or gradients encountered during native training"));
        REQUIRE(failure.contains("nonfinite_losses=["));
        REQUIRE(failure.contains("loss_ce=inf"));
      }
      if (result.test_summary)
        REQUIRE(*result.test_summary == result.selected->validation);
      std::stop_source cancelled_inspection;
      cancelled_inspection.request_stop();
      REQUIRE_THROWS(rf::inspect_training_checkpoint(result.checkpoint_path,
                                                     cancelled_inspection.get_token()));
      const auto admission = rf::inspect_training_checkpoint(result.checkpoint_path);
      const auto& inspection = admission.checkpoint();
      REQUIRE_NOTHROW(admission.RequireUnchanged());
      REQUIRE(inspection.resumable);
      REQUIRE(inspection.configuration.has_value());
      REQUIRE(inspection.configuration->use_ema == request.use_ema);
      REQUIRE_FALSE(inspection.attempt_id.empty());
      REQUIRE(result.history.size() == 1);
      REQUIRE(std::isfinite(result.history.front().train_loss));
      REQUIRE_FALSE(result.history.front().val_loss);
      REQUIRE(result.selected.has_value());
      const auto selected_inspection =
          rf::inspect_training_checkpoint(result.selected->artifact.path).checkpoint();
      REQUIRE(selected_inspection.resumable);
      REQUIRE(selected_inspection.path == std::filesystem::canonical(result.checkpoint_path));
      auto deployment_config = result.artifacts.config;
      deployment_config.training_supervision = {};
      rf::NativeRfDetrModel deployment_model(
          deployment_config,
          rf::testsupport::synthetic_training_layout(deployment_config.num_classes - 1));
      const auto deployment_summary =
          rf::load_model_weights(deployment_model, result.selected->artifact.path, false);
      REQUIRE(deployment_summary.unexpected_names.empty());
      REQUIRE(deployment_summary.incompatible_names.empty());
      const auto deployment_state = rf::decode_model_state(result.selected->artifact.path);
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
      if (route_index == 0 && lanes == 1) {
        const auto upstream = request.output_dir / "transfer.pth";
        rf::write_upstream_model_state(upstream, deployment_state);
        const auto transfer_admission = rf::inspect_training_checkpoint(upstream);
        const auto& transfer = transfer_admission.checkpoint();
        REQUIRE_FALSE(transfer.resumable);
        REQUIRE_FALSE(transfer.configuration.has_value());
        std::ofstream(upstream, std::ios::app) << "replacement";
        REQUIRE_THROWS(transfer_admission.RequireUnchanged());
      }
#endif
      rf::TrainingSessionAdmission saved_session(result.checkpoint_path);
      const auto archive_path = std::filesystem::canonical(result.checkpoint_path).parent_path() /
                                saved_session.manifest().models.front().path;
      const auto& full_state = saved_session.model(0);
      std::unordered_map<std::string, torch::Tensor> expected_best;
      for (const auto& entry : full_state.entries())
        expected_best.emplace(entry.name, entry.tensor);
      if (request.use_ema) {
        torch::serialize::InputArchive source, shadows;
        source.load_from(archive_path.string(), torch::Device(torch::kCPU));
        source.read("ema_state", shadows);
        const auto count = serial::require_int(shadows, "entry_count");
        REQUIRE(count > 0);
        for (int64_t index = 0; index < count; ++index) {
          torch::serialize::InputArchive entry;
          shadows.read(serial::archive_entry_name(static_cast<std::size_t>(index)), entry);
          expected_best.at(serial::require_string(entry, "name")) =
              serial::require_tensor(entry, "tensor");
        }
      }
      for (const auto& entry : deployment_state.entries()) {
        REQUIRE_FALSE(entry.name.starts_with("training_supervision."));
        REQUIRE(torch::equal(entry.tensor, expected_best.at(entry.name)));
      }
      if ((route_index == 0 && lanes == 1) || request.use_ema) {
        // These use a genuinely saved checkpoint, not a scalar-only
        // fixture. Neither entry point may publish a resumed epoch.
        const auto reject_checkpoint = [&](torch::serialize::OutputArchive& malformed_archive,
                                           std::string_view fault) {
          const auto malformed =
              request.output_dir / (std::string("malformed-") + std::string(fault) + ".pt");
          ml::cuda::TensorReadbackBuffers readback;
          readback.Begin();
          rf::detail::publish_native_checkpoint_archive(malformed_archive, readback, malformed);
          REQUIRE_THROWS(rf::inspect_training_checkpoint(malformed));
          auto rejected = request;
          rejected.weights_path.clear();
          rejected.resume_path = malformed;
          rejected.output_dir =
              request.output_dir / (std::string("rejected-") + std::string(fault));
          rejected.epochs = 2;
          REQUIRE_THROWS(rf::run_training(rejected));
          REQUIRE_FALSE(std::filesystem::exists(rejected.output_dir / "session.json"));
          REQUIRE_FALSE(std::filesystem::exists(rejected.output_dir / "checkpoint_epoch_2.pt"));
        };
        for (const auto* missing :
             {"epoch", "training_configuration_cbor", "training_original_descriptor",
              "grad_scaler_scale", "optimizer"}) {
          torch::serialize::InputArchive source;
          source.load_from(archive_path.string(), torch::Device(torch::kCPU));
          torch::serialize::OutputArchive incomplete;
          rf::testsupport::copy_checkpoint_archive(source, incomplete, missing);
          reject_checkpoint(incomplete, missing);
        }
        const std::array<std::pair<const char*, c10::IValue>, 4> invalid{
          {{"epoch", std::string("wrong-type")},
           {"grad_scaler_scale", 0.0},
           {"training_configuration_cbor", int64_t{1}},
           {"training_original_descriptor",
            std::string(mmltk::frameworks::reflection::kMaximumPathBytes + 1, 'x')}}};
        for (const auto& [key, value] : invalid) {
          torch::serialize::InputArchive source;
          source.load_from(archive_path.string(), torch::Device(torch::kCPU));
          torch::serialize::OutputArchive inconsistent;
          rf::testsupport::copy_checkpoint_archive(source, inconsistent, key);
          inconsistent.write(key, value);
          reject_checkpoint(inconsistent, std::string("invalid-") + key);
        }
        if (request.use_ema) {
          torch::serialize::InputArchive source;
          source.load_from(archive_path.string(), torch::Device(torch::kCPU));
          torch::serialize::OutputArchive malformed;
          rf::testsupport::copy_checkpoint_archive(source, malformed, "ema_state");
          torch::serialize::InputArchive shadow, first;
          source.read("ema_state", shadow);
          shadow.read("entry_000000", first);
          torch::serialize::OutputArchive wrong_shadow, wrong_first;
          rf::testsupport::copy_checkpoint_archive(shadow, wrong_shadow, "entry_000000");
          rf::testsupport::copy_checkpoint_archive(first, wrong_first, "name");
          serial::write_string(wrong_first, "name", "wrong-ordered-parameter");
          wrong_shadow.write("entry_000000", wrong_first);
          malformed.write("ema_state", wrong_shadow);
          reject_checkpoint(malformed, "ordered-ema");
        }
        auto resume_request = request;
        resume_request.weights_path.clear();
        resume_request.resume_path = result.checkpoint_path;
        resume_request.output_dir =
            root / (request.use_ema ? "active-ema-resume" : "active-ordinary-resume");
        resume_request.epochs = 2;
        resume_request.progress_bar = true;
        const auto resumed = rf::run_training(resume_request);
        require_selected_evaluation(resume_request, resumed);
        REQUIRE(resumed.history.size() == 1);
        REQUIRE(resumed.last_epoch == 1);
        REQUIRE(std::isfinite(resumed.history.front().train_loss));
        if (backend) {
          auto compatibility = resume_request;
          compatibility.output_dir =
              root / (request.use_ema ? "matched-ema-resume" : "matched-ordinary-resume");
          compatibility.source_transfer = data::SourceTransfer::H2d;
          const auto matched = rf::run_training(compatibility);
          REQUIRE(matched.history.size() == 1);
          CHECK(matched.history.front().train_loss == resumed.history.front().train_loss);
          CHECK(matched.last_epoch == resumed.last_epoch);
        }
        REQUIRE(resumed.artifacts.config.num_queries == config.num_queries);
        resume_request.num_queries = static_cast<std::size_t>(config.num_queries + 1);
        REQUIRE_THROWS(rf::run_training(resume_request));
      }
    }
  }
  for (const auto mode : {rf::TrainLaneMode::Independent, rf::TrainLaneMode::PeriodicAveraging}) {
    CAPTURE(mode);
    rf::TrainRequest mixed;
    mixed.device_id = source_device;
    mixed.source_transfer = transfer_choice;
    mixed.train_compiled_path = compiled_path;
    mixed.val_compiled_path = mixed.train_compiled_path;
    mixed.weights_path = weights;
    mixed.preset_name = config.preset_name;
    mixed.output_dir =
        root / (mode == rf::TrainLaneMode::Independent ? "mixed-independent" : "mixed-periodic");
    mixed.batch_size = 1;
    mixed.val_batch_size = 12;
    mixed.num_queries = config.num_queries;
    mixed.epochs = 1;
    mixed.lanes = 5;
    mixed.workers = 4;
    mixed.use_ema = mode == rf::TrainLaneMode::PeriodicAveraging;
    mixed.precision = rf::ComputePrecision::Float32;
    mixed.progress_bar = false;
    mixed.compilation_mode = rf::CompilationMode::kNone;
    mixed.lane_configuration.mode = mode;
    mixed.lane_configuration.merge_cadence = rf::TrainMergeCadence::Rounds;
    mixed.lane_configuration.merge_rounds = 3;
    mixed.lane_configuration.final_policy = rf::TrainFinalPolicy::Off;
    rf::resize_training_models(mixed.lane_configuration, 5, mixed.recipe, mixed.seed);
    const std::array optimizers{rf::TrainOptimizerKind::AdamW, rf::TrainOptimizerKind::Muon,
                                rf::TrainOptimizerKind::SGD, rf::TrainOptimizerKind::AdamW,
                                rf::TrainOptimizerKind::Muon};
    for (std::size_t i = 0; i < optimizers.size(); ++i) {
      auto& recipe = mixed.lane_configuration.models[i].recipe;
      recipe.optimizer = optimizers[i];
      recipe.lr_scheduler = rf::TrainLrSchedulerKind::Step;
    }
    const auto trained = rf::run_training(mixed);
    if (mode == rf::TrainLaneMode::Independent) {
      auto greedy = mixed;
      greedy.output_dir = root / "greedy-pass-counts";
      greedy.lane_configuration.final_policy = rf::TrainFinalPolicy::ValidationGreedy;
      greedy.lanes = 3;
      rf::resize_training_models(greedy.lane_configuration, greedy.lanes, greedy.recipe,
                                 greedy.seed);
      const auto selected = rf::run_training(greedy);
      REQUIRE(selected.selected);
      std::ifstream history(greedy.output_dir / "metrics.jsonl");
      std::string line;
      std::size_t beginnings = 0, finishes = 0;
      while (std::getline(history, line)) {
        const auto record = rf::decode_training_record_json(line);
        const auto& pass = record.progress;
        if (pass.evaluation_purpose != rf::EvaluationPurpose::SelectionValidation)
          continue;
        REQUIRE(rf::training_metric_source(record) ==
                rf::TrainingMetricSource{rf::TrainingRecordScope::Session, 0,
                                         rf::EvaluatedWeights::Soup});
        REQUIRE(std::cmp_equal(pass.total_images, fixture.num_images));
        if (pass.completed_images == 0) {
          CHECK(beginnings == finishes);
          CHECK(pass.elapsed_seconds == 0);
          CHECK(pass.completed_batches == 0);
          ++beginnings;
        } else if (pass.completed_images == pass.total_images) {
          CHECK(pass.completed_batches == pass.total_batches);
          CHECK(pass.elapsed_seconds > 0);
          ++finishes;
        }
      }
      CHECK(beginnings == 2);
      CHECK(finishes == beginnings);
    }
    {
      const auto expected_sources = rf::training_source_catalog(mixed);
      std::vector<rf::TrainingMetricSource> starts;
      std::ifstream history(mixed.output_dir / "metrics.jsonl");
      std::string line;
      while (std::getline(history, line)) {
        const auto record = rf::decode_training_record_json(line);
        if (record.progress.evaluation_purpose != rf::EvaluationPurpose::ScheduledValidation)
          continue;
        const auto source = rf::training_metric_source(record);
        REQUIRE(std::ranges::find(expected_sources.available, source) !=
                expected_sources.available.end());
        if (record.progress.completed_images == 0)
          starts.push_back(source);
      }
      CHECK(std::ranges::is_permutation(starts, expected_sources.available));
    }
    rf::TrainingSessionAdmission saved(trained.checkpoint_path);
    REQUIRE(saved.model_count() == 5);
    REQUIRE(saved.manifest().models.size() == 5);
    for (std::size_t i = 0; i < saved.model_count(); ++i) {
      CHECK(saved.continuation(i).configuration.recipe.optimizer == optimizers[i]);
      CHECK(saved.continuation(i).values.execution.admitted_capacity == 1);
      CHECK(saved.continuation(i).values.schedule.consumed_attempts > 0);
      CHECK(saved.manifest().models[i].best.has_value());
      CHECK(saved.manifest().models[i].best->weights ==
            (mixed.use_ema ? rf::EvaluatedWeights::Ema : rf::EvaluatedWeights::Ordinary));
      if (mixed.use_ema)
        CHECK(std::cmp_equal(saved.continuation(i).values.ema_completed_updates,
                             saved.continuation(i).values.schedule.consumed_attempts));
    }
    std::vector<std::uint64_t> attempts;
    for (std::size_t i = 0; i < saved.model_count(); ++i)
      attempts.push_back(saved.continuation(i).values.schedule.consumed_attempts);
    const auto [shortest, longest] = std::minmax_element(attempts.begin(), attempts.end());
    CHECK(*shortest < *longest);
    if (mode == rf::TrainLaneMode::PeriodicAveraging) {
      CHECK(saved.manifest().merge >= 1);
      CHECK(trained.history.size() == saved.model_count() + 1);
      CHECK(std::ranges::count_if(trained.history, [](const auto& row) {
              return row.scope == rf::TrainingRecordScope::SynchronizedSession;
            }) == 1);
      for (std::size_t i = 1; i < saved.model_count(); ++i)
        for (std::size_t tensor = 0; tensor < saved.model(0).entries().size(); ++tensor)
          CHECK(torch::equal(saved.model(0).entries()[tensor].tensor,
                             saved.model(i).entries()[tensor].tensor));
    }
    auto extended = mixed;
    extended.resume_path = trained.checkpoint_path;
    extended.weights_path.clear();
    extended.epochs = 2;
    const auto resumed_mixed = rf::run_training(extended);
    {
      std::ifstream history(extended.output_dir / "metrics.jsonl");
      std::string line;
      bool published = false, later_model = false;
      while (std::getline(history, line)) {
        const auto record = wire::decode_reflected_json<rf::TrainingRecord>(
            line, {.max_bytes = rf::kTrainingRecordBytes, .max_items = 8192, .max_depth = 32});
        if (published) {
          CHECK(record.progress.full_checkpoint_path == trained.checkpoint_path);
          later_model |= record.progress.scope == rf::TrainingRecordScope::Model &&
                         record.role != rf::TrainingRecordRole::Terminal;
        }
        if (record.progress.scope == rf::TrainingRecordScope::Session &&
            record.role == rf::TrainingRecordRole::Epoch)
          published = true;
      }
      CHECK(published);
      CHECK(later_model);
    }
    rf::TrainingSessionAdmission resumed_state(resumed_mixed.checkpoint_path);
    for (std::size_t i = 0; i < saved.model_count(); ++i)
      CHECK(resumed_state.continuation(i).values.schedule.consumed_attempts >
            saved.continuation(i).values.schedule.consumed_attempts);
    auto no_op = extended;
    no_op.resume_path = resumed_mixed.checkpoint_path;
    const auto selected_again = rf::run_training(no_op);
    CHECK(selected_again.completed_epochs == 0);
    CHECK(selected_again.last_epoch == 1);
    REQUIRE(selected_again.selected);
    CHECK(selected_again.selected->artifact == resumed_mixed.selected->artifact);
    if (mode == rf::TrainLaneMode::Independent) {
      // Fail final descriptor publication after an admitted Resume. Existing
      // complete session generations remain usable and the terminal names them.
      const auto previous_descriptor = no_op.output_dir / "selected.json";
      std::filesystem::create_directory(no_op.output_dir / "selected.json.staging");
      // CLEANUP-IGNORE: Session publication and selected-model publication independently verify error terminals with different retained checkpoint requirements.
      REQUIRE_THROWS(rf::run_training(no_op));
      const auto terminal = read_training_progress(no_op.output_dir);
      CHECK(terminal.record.progress.phase == rf::TrainingPhase::Error);
      CHECK(terminal.record.progress.full_checkpoint_path == resumed_mixed.checkpoint_path);
      CHECK(rf::read_training_selection(previous_descriptor) == *selected_again.selected);
    }
  }
#if defined(USE_C10D_NCCL)
  if (test::checked_cuda_device_count() >= 2) {
    for (std::size_t route_index = 0; route_index < routes.size(); ++route_index) {
      CAPTURE(route_index, backend);
      auto request = supervision_request(route_index, route_index < 2 ? 3 : 2);
      request.output_dir = root / ("distributed-route-" + std::to_string(route_index));
      std::filesystem::create_directories(request.output_dir);
      request.device_ids = {1, 0};
      request.batch_size = 1;  // Rank one has a neutral contribution to every global draw.
      request.rank_batches = {1, 0};
      if (route_index < 2) {
        request.lane_configuration.mode = route_index == 0 ? rf::TrainLaneMode::Independent
                                                           : rf::TrainLaneMode::PeriodicAveraging;
        request.lane_configuration.merge_cadence = rf::TrainMergeCadence::Rounds;
        request.lane_configuration.merge_rounds = 1;
        request.lane_configuration.final_policy = rf::TrainFinalPolicy::Off;
        rf::resize_training_models(request.lane_configuration, 3, request.recipe, request.seed);
        request.lane_configuration.models[1].recipe.optimizer = rf::TrainOptimizerKind::Muon;
        request.lane_configuration.models[2].recipe.optimizer = rf::TrainOptimizerKind::SGD;
        if (route_index == 1)
          std::ranges::reverse(request.lane_configuration.models);
      }
      const auto order = route_index % 2 ? std::array{1, 0} : std::array{0, 1};
      auto workers = rf::testsupport::start_distributed_workers(
          request.output_dir / "rendezvous", request, rf::testsupport::kSupervisionRun, order);
      rf::testsupport::require_successful_workers(workers, request.device_ids);
      if (route_index < 2) {
        // Rank zero checked its returned path before exit. Reopen the complete
        // generation only once both authenticated borrowers have retired.
        const rf::TrainingSessionAdmission distributed_state(request.output_dir / "session.json");
        REQUIRE(distributed_state.model_count() == 3);
        CHECK(distributed_state.manifest().request.rank_batches == request.rank_batches);
        CHECK(distributed_state.continuation(0).values.batch_grant.card_peak_bytes.size() == 2);
        const auto& models = distributed_state.manifest().models;
        CHECK(models[0].model_id < models[1].model_id);
        CHECK(models[1].model_id < models[2].model_id);
        if (route_index == 1) {
          const auto fingerprint =
              rf::native_state_fingerprint(distributed_state.model(0).entries());
          for (std::size_t i = 1; i < distributed_state.model_count(); ++i)
            CHECK(rf::native_state_fingerprint(distributed_state.model(i).entries()) ==
                  fingerprint);
        }
      }
    }
  }
#endif
}

TEST_CASE("test_training_supervision_runtime_replication_is_one_shot", kSupervisionTags) {
  auto config = supervision_config();
  config.task = rf::ModelTask::Segmentation;
  rf::TrainingSupervisionImpl source(config, config.num_classes - 1);
  rf::TrainingSupervisionImpl replica(config, config.num_classes - 1);
  source.initialize(71U);
  replica.install_replicated_initialized_runtime(config.training_supervision);
  REQUIRE((source.initialized()));
  REQUIRE((replica.initialized()));
  REQUIRE_THROWS(replica.install_replicated_initialized_runtime(config.training_supervision));
  auto incompatible_config = config;
  incompatible_config.training_supervision.match_free.rho = 0.75F;
  rf::TrainingSupervisionImpl incompatible(incompatible_config,
                                           incompatible_config.num_classes - 1);
  REQUIRE_THROWS(incompatible.install_replicated_initialized_runtime(config.training_supervision));
}

TEST_CASE("test_checkpoint_supervision_config_and_deployment_pruning", kSupervisionTags) {
  const auto path =
      std::filesystem::temp_directory_path() / "mmltk_rfdetr_training_supervision_archive.pt";
  auto config = supervision_config().training_supervision;
  config.denoising.enabled = true;
  config.denoising.groups = 7U;
  ml::cuda::TensorReadbackBuffers readback;
  readback.Begin();
  const std::vector<rf::NormalizedModelStateEntry> entries{
    {"backbone.weight", torch::ones({1})},
    {"training_supervision.query_projection.weight", torch::ones({1})},
    {"training_supervision.mask_projection.weight", torch::ones({2, 2})}};
  rf::detail::reserve_state_archive(entries, readback, 0);
  torch::serialize::OutputArchive output;
  rf::detail::write_training_supervision_config(output, config);
  rf::detail::write_state_archive(output, "state", entries, rf::detail::StateInventory::Ordinary,
                                  readback, 0);
  readback.Complete();
  // CLEANUP-IGNORE: The archive reload helper is shared; active and inactive configurations retain independent round-trip equality assertions.
  auto input = rf::testsupport::reload_archive(output, path);
  REQUIRE((rf::detail::read_training_supervision_config(input) == config));
  torch::serialize::InputArchive resume_archive;
  resume_archive.load_from(path.string(), torch::Device(torch::kCPU));
  rf::detail::require_resume_training_supervision_config(resume_archive, config);
  REQUIRE_THROWS(rf::detail::require_resume_training_supervision_config(
      resume_archive, rf::TrainingSupervisionConfig{}));
  torch::serialize::InputArchive state;
  input.read("state", state);
  REQUIRE((serial::require_int(state, "entry_count") == 1));
  torch::serialize::OutputArchive legacy_output;
  rf::detail::write_training_supervision_config(legacy_output, {});
  rf::detail::write_state_archive(legacy_output, "state", {}, rf::detail::StateInventory::Ordinary,
                                  readback, 0);
  auto legacy_input = rf::testsupport::reload_archive(legacy_output, path);
  c10::IValue omitted;
  REQUIRE_FALSE(legacy_input.try_read("training_supervision_config_cbor", omitted));
  REQUIRE((rf::detail::read_training_supervision_config(legacy_input) ==
           rf::TrainingSupervisionConfig{}));
  rf::TrainingSupervisionConfig inactive_nondefault;
  inactive_nondefault.match_free.rho = 0.75F;
  torch::serialize::OutputArchive inactive_output;
  rf::detail::write_training_supervision_config(inactive_output, inactive_nondefault);
  // CLEANUP-IGNORE: The archive reload helper is shared; active and inactive configurations retain independent round-trip equality assertions.
  auto inactive_input = rf::testsupport::reload_archive(inactive_output, path);
  REQUIRE((rf::detail::read_training_supervision_config(inactive_input) == inactive_nondefault));
  const auto original = serial::require_tensor(input, "training_supervision_config_cbor");
  auto strided = rf::testsupport::strided_checkpoint_bytes(original);
  torch::serialize::OutputArchive strided_output;
  strided_output.write("training_supervision_config_cbor", strided);
  auto strided_input = rf::testsupport::checkpoint_input(strided_output);
  REQUIRE_FALSE(
      serial::require_tensor(strided_input, "training_supervision_config_cbor").is_contiguous());
  CHECK(rf::detail::read_training_supervision_config(strided_input) == config);
  constexpr auto capacity = wire::reflected_maximum_cbor_bytes<rf::TrainingSupervisionConfig>();
  for (const auto& invalid :
       {original.to(torch::kInt64), original.unsqueeze(0), torch::empty({0}, torch::kUInt8),
        torch::zeros({static_cast<int64_t>(capacity + 1)}, torch::kUInt8)}) {
    torch::serialize::OutputArchive malformed;
    malformed.write("training_supervision_config_cbor", invalid);
    auto malformed_input = rf::testsupport::checkpoint_input(malformed);
    REQUIRE_THROWS_WITH(rf::detail::read_training_supervision_config(malformed_input),
                        "invalid RF-DETR training supervision CBOR blob");
  }
  torch::serialize::OutputArchive malformed_cbor;
  malformed_cbor.write("training_supervision_config_cbor",
                       torch::zeros({static_cast<int64_t>(capacity)}, torch::kUInt8));
  auto malformed_input = rf::testsupport::checkpoint_input(malformed_cbor);
  REQUIRE_THROWS_WITH(rf::detail::read_training_supervision_config(malformed_input),
                      "invalid RF-DETR training supervision CBOR configuration");
  auto invalid_config = config;
  invalid_config.match_free.correspondence_weight = invalid_config.match_free.query_weight = 0.0F;
  torch::serialize::OutputArchive invalid_output;
  rf::detail::write_training_supervision_config(invalid_output, invalid_config);
  auto invalid_input = rf::testsupport::checkpoint_input(invalid_output);
  REQUIRE_THROWS_WITH(rf::detail::read_training_supervision_config(invalid_input),
                      "invalid RF-DETR training supervision CBOR configuration");
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
}

TEST_CASE("test_feature_active_host_target_invariants", kSupervisionTags) {
  const std::array<float, 4> valid{0.5F, 0.5F, 0.25F, 0.25F};
  rf::validate_feature_active_target(0, valid, 2);
  REQUIRE_THROWS(rf::validate_feature_active_target(2, valid, 2));
  auto invalid = valid;
  invalid[2] = 0.0F;
  REQUIRE_THROWS(rf::validate_feature_active_target(0, invalid, 2));
  invalid = valid;
  invalid[0] = std::numeric_limits<float>::quiet_NaN();
  REQUIRE_THROWS(rf::validate_feature_active_target(0, invalid, 2));
}

TEST_CASE("test_ema_shadow_admission_is_transactional", kSupervisionTags) {
  std::vector<torch::Tensor> parameters{torch::ones({2, 3}), torch::ones({4})};
  rf::ModelEma ema(parameters, 0.99, 100.0);
  const auto original_first = ema.shadow_params().front().clone();
  const auto original_second = ema.shadow_params().back().clone();
  std::vector<torch::Tensor> malformed{torch::full({2, 3}, 7.0F), torch::zeros({5})};
  REQUIRE_THROWS(ema.stage_shadow_params(malformed));
  REQUIRE(torch::equal(ema.shadow_params().front(), original_first));
  REQUIRE(torch::equal(ema.shadow_params().back(), original_second));
  std::vector<torch::Tensor> valid{torch::full({2, 3}, 7.0F), torch::full({4}, 9.0F)};
  auto candidate = ema.stage_shadow_params(valid);
  ema.commit_shadow_params(std::move(candidate));
  REQUIRE(torch::equal(ema.shadow_params().front(), valid.front()));
  REQUIRE(torch::equal(ema.shadow_params().back(), valid.back()));
  valid.front().fill_(0);
  REQUIRE(ema.shadow_params().front().eq(7).all().item<bool>());
  valid.back().fill_(std::numeric_limits<float>::infinity());
  REQUIRE_THROWS(ema.load_shadow_params(valid));
  REQUIRE(ema.shadow_params().front().eq(7).all().item<bool>());
}

TEST_CASE("test_native_optimizer_late_failure_preserves_live_state", kSupervisionTags) {
  using AdamW = rf::NativeAdamW;
  std::vector<AdamW::Group> groups{{rf::NativeAdamWGroupConfig{0.01, 0.0, false}, {0, 1}}};
  const auto trainable = torch::TensorOptions().requires_grad(true);
  std::vector<AdamW::NamedParameter> parameters{{"first.weight", torch::ones({2}, trainable)},
                                                {"second.weight", torch::ones({2}, trainable)}};
  AdamW optimizer(std::move(groups), std::move(parameters), rf::NativeOptimizerBackend::eager);
  const auto root = std::filesystem::temp_directory_path() / "mmltk_rfdetr_optimizer_atomicity";
  std::filesystem::create_directories(root);
  const auto write_archive = [&](const std::filesystem::path& path, const float first_value,
                                 const bool malformed_last) {
    torch::serialize::OutputArchive archive;
    serial::write_string(archive, "format", "mmltk.rfdetr.native_adamw");
    serial::write_int(archive, "format_version", 2);
    serial::write_string(archive, "backend", "eager");
    serial::write_double(archive, "beta1", 0.9);
    serial::write_double(archive, "beta2", 0.999);
    serial::write_double(archive, "eps", 1.0e-8);
    serial::write_int(archive, "group_count", 1);
    serial::write_int(archive, "param_count", 2);
    torch::serialize::OutputArchive group;
    serial::write_double(group, "lr", 0.01);
    serial::write_double(group, "weight_decay", 0.0);
    serial::write_int(group, "amsgrad", 0);
    serial::write_int(group, "param_index_count", 2);
    serial::write_int(group, "param_index_000000", 0);
    serial::write_int(group, "param_index_000001", 1);
    archive.write("group_000000", group);
    for (std::size_t index = 0; index < 2; ++index) {
      torch::serialize::OutputArchive parameter;
      serial::write_string(parameter, "name", index == 0 ? "first.weight" : "second.weight");
      serial::write_int(parameter, "initialized", 1);
      parameter.write("step", torch::tensor(2.0F));
      const auto shape =
          malformed_last && index == 1 ? std::vector<int64_t>{3} : std::vector<int64_t>{2};
      parameter.write("exp_avg", torch::full(shape, index == 0 ? first_value : 4.0F));
      parameter.write("exp_avg_sq", torch::ones(shape));
      serial::write_int(parameter, "has_max_exp_avg_sq", 0);
      archive.write(serial::archive_entry_name("param", index), parameter);
    }
    archive.save_to(path.string());
  };
  const auto valid_path = root / "valid.pt";
  write_archive(valid_path, 3.0F, false);
  torch::serialize::InputArchive valid;
  valid.load_from(valid_path.string());
  std::unordered_map<std::string, torch::Tensor> tensors;
  for (std::size_t index = 0; index < optimizer.parameters().size(); ++index)
    tensors.emplace(optimizer.parameter_names()[index], optimizer.parameters()[index]);
  const auto inspect = [&](auto& input, std::stop_token stop = {}) {
    return rf::NativeOptimizer::InspectCheckpoint(rf::TrainOptimizerKind::AdamW, input, tensors,
                                                  stop);
  };
  REQUIRE(inspect(valid) == optimizer.parameter_names());
  std::stop_source stopped;
  stopped.request_stop();
  REQUIRE_THROWS_AS(inspect(valid, stopped.get_token()), rf::ArtifactPublicationCancelled);
  REQUIRE_THROWS_AS(optimizer.load(valid, stopped.get_token()), rf::ArtifactPublicationCancelled);
  optimizer.load(valid);
  // The admitted archive remains a borrower: a loaded optimizer owns separate
  // moments and scalar step storage even when both source and target are CPU.
  torch::serialize::InputArchive source_parameter;
  valid.read("param_000000", source_parameter);
  serial::require_tensor(source_parameter, "step").fill_(99.0F);
  serial::require_tensor(source_parameter, "exp_avg").fill_(99.0F);
  const auto malformed_path = root / "malformed.pt";
  write_archive(malformed_path, 7.0F, true);
  torch::serialize::InputArchive malformed;
  malformed.load_from(malformed_path.string());
  REQUIRE_THROWS(inspect(malformed));
  REQUIRE_THROWS(optimizer.load(malformed));
  const auto retained_path = root / "retained.pt";
  rf::testsupport::with_optimizer_checkpoint(
      optimizer, [&](auto& retained) { retained.save_to(retained_path.string()); });
  torch::serialize::InputArchive retained_input;
  retained_input.load_from(retained_path.string());
  torch::serialize::InputArchive first_parameter;
  retained_input.read("param_000000", first_parameter);
  const auto retained_average = serial::require_tensor(first_parameter, "exp_avg");
  REQUIRE(torch::equal(retained_average, torch::full({2}, 3.0F)));
  REQUIRE(serial::require_tensor(first_parameter, "step").item<float>() == 2.0F);
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
}

TEST_CASE("test_resume_continuation_manifest_is_exact", kSupervisionTags) {
  rf::validate_resume_continuation_manifest({false, false, std::nullopt, std::nullopt});
  rf::validate_resume_continuation_manifest({true, true, 1024.0, 17});
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest({true, false, 1024.0, 17}));
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest({false, true, 1024.0, 17}));
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest({false, false, 1024.0, std::nullopt}));
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest({false, false, std::nullopt, 17}));
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest({false, false, 0.0, 17}));
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest(
      {false, false, std::numeric_limits<double>::infinity(), 17}));
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest({false, false, 1024.0, -1}));
  rf::GradScaler scaler(true, 128.0F);
  const auto original_scale = scaler.current_scale();
  const auto original_growth = scaler.growth_tracker();
  REQUIRE_THROWS(rf::validate_resume_continuation_manifest({true, false, 2048.0, 9}));
  REQUIRE(scaler.current_scale() == original_scale);
  REQUIRE(scaler.growth_tracker() == original_growth);
}

TEST_CASE("test_target_scratch_reuse_waits_for_consumer_retirement", kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA(kUnverifiedGpu);
  constexpr int device_id = 0;
  rf::TargetScratch scratch;
  scratch.ensure_batch(2, 8, 8, device_id);
  scratch.ensure_instance_capacity(3);
  scratch.ensure_copy_resources(device_id);
  const c10::DeviceIndex device_index = device_id;
  c10::cuda::CUDAGuard device_guard(device_index);
  const auto consumer = c10::cuda::getStreamFromPool(false, device_index);
  const auto releaser = c10::cuda::getStreamFromPool(false, device_index);
  REQUIRE(releaser.stream() != consumer.stream());
  const auto producer = c10::cuda::getStreamFromExternal(
      reinterpret_cast<cudaStream_t>(scratch.copy_stream_handle()), device_index);
  auto observed =
      torch::empty({2}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA));
  auto gate_word =
      torch::zeros({1}, torch::TensorOptions().dtype(torch::kInt32).device(torch::kCUDA));
  MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
  test::ScopedTestEvent replacement_done;
  {
    c10::cuda::CUDAStreamGuard producer_guard(producer);
    scratch.offsets_gpu.narrow(0, 0, 2).copy_(
        torch::tensor({3, 7}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA)));
    scratch.record_pending_copy_on_stream(scratch.copy_stream_handle());
  }
  rf::PreparedTargets published;
  published.batch_size = 2;
  {
    // CLEANUP-IGNORE: Producer-stream custody and float/index options are setup for target publication, unlike augmentation execution.
    c10::cuda::CUDAStreamGuard producer_guard(producer);
    const auto floating = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
    const auto integer = torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA);
    published.all_image_ids = torch::tensor({13, 17}, integer);
    published.orig_sizes = torch::full({2, 2}, 19, integer);
    published.nested_mask =
        torch::zeros({2, 8, 8}, torch::TensorOptions().dtype(torch::kBool).device(torch::kCUDA));
    published.all_boxes = torch::full({3, 4}, 2.0F, floating);
    published.all_labels = torch::full({3}, 3, integer);
    published.all_area = torch::full({3}, 5.0F, floating);
    published.all_iscrowd = torch::full({3}, 7, integer);
    published.target_offsets = scratch.offsets_gpu.narrow(0, 0, 2);
    published.target_counts = torch::tensor({1, 2}, integer);
    published.target_indices = torch::tensor({0, 1, 2}, integer);
    published.packed_masks = rf::PackedTargetMasks{torch::full({3, 1}, 11, integer),
                                                   8,
                                                   8,
                                                   torch::full({3, 6}, 13.0F, floating),
                                                   torch::full({3}, 17, integer),
                                                   torch::full({3, 6}, 19.0F, floating)};
    scratch.record_pending_copy_on_stream(scratch.copy_stream_handle());
  }
  {
    c10::cuda::CUDAStreamGuard consumer_guard(consumer);
    rf::TargetConsumerLease lease(scratch, published, device_id);
    REQUIRE(cuStreamWaitValue32(reinterpret_cast<CUstream>(consumer.stream()),
                                reinterpret_cast<CUdeviceptr>(gate_word.data_ptr()), 1U,
                                CU_STREAM_WAIT_VALUE_EQ) == CUDA_SUCCESS);
    lease.handoff();
    lease.handoff();
    observed.copy_(scratch.offsets_gpu.narrow(0, 0, 2));
    lease.retire();
  }
  published = {};
  scratch.ensure_batch(2, 8, 8, device_id);
  scratch.ensure_copy_resources(device_id);
  {
    c10::cuda::CUDAStreamGuard producer_guard(producer);
    scratch.offsets_gpu.narrow(0, 0, 2).fill_(11);
    MMLTK_REQUIRE_CUDA(cudaEventRecord(replacement_done.get(), producer.stream()));
  }
  REQUIRE(cudaEventQuery(replacement_done.get()) == cudaErrorNotReady);
  REQUIRE(cuStreamWriteValue32(reinterpret_cast<CUstream>(releaser.stream()),
                               reinterpret_cast<CUdeviceptr>(gate_word.data_ptr()), 1U,
                               CU_STREAM_WRITE_VALUE_DEFAULT) == CUDA_SUCCESS);
  MMLTK_REQUIRE_CUDA(cudaEventSynchronize(replacement_done.get()));
  REQUIRE(torch::equal(observed.cpu(),
                       torch::tensor({3, 7}, torch::TensorOptions().dtype(torch::kInt64))));
  MMLTK_REQUIRE_CUDA(replacement_done.close());
  rf::PreparedTargets exception_target;
  exception_target.batch_size = 1;
  exception_target.all_boxes =
      torch::ones({1, 4}, torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA));
  try {
    rf::TargetConsumerLease lease(scratch, exception_target, device_id);
    lease.handoff();
    exception_target.all_boxes.add_(1.0F);
    throw std::runtime_error("exercise target consumer exception retirement");
  } catch (const std::runtime_error&) {
  }
  REQUIRE(torch::equal(exception_target.all_boxes.cpu(), torch::full({1, 4}, 2.0F)));
}

TEST_CASE("test_target_staging_ring_recycles_completed_slots_without_host_wait", kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA(kUnverifiedGpu);
  constexpr int device_id = 0;
  rf::TargetScratch scratch(2);
  scratch.ensure_batch(1, 8, 8, device_id);
  scratch.ensure_copy_resources(device_id);
  const auto configured_copy_stream = scratch.copy_stream_handle();
  scratch.ensure_copy_resources(device_id);
  REQUIRE(scratch.copy_stream_handle() == configured_copy_stream);
  auto copied_boxes =
      torch::empty({16}, torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA));
  using mmltk::testsupport::TestGate;
  TestGate gate("first target staging copy");
  TestGate second_gate("second target staging copy");
  auto* copy_stream = reinterpret_cast<cudaStream_t>(scratch.copy_stream_handle());
  const test::ScopedTestCleanup settle([&] {
    gate.Release();
    second_gate.Release();
    (void)cudaStreamSynchronize(copy_stream);
  });
  MMLTK_REQUIRE_CUDA(mmltk::testsupport::launch_test_gate(copy_stream, gate));
  auto& first = scratch.acquire_staging_slot(1, 1, true, 8, 8);
  REQUIRE(first.batch_capacity == 1);
  REQUIRE(first.instance_capacity == 1);
  unsigned int registration_flags = 0U;
  REQUIRE(cuMemHostGetFlags(&registration_flags, first.boxes.data_ptr()) == CUDA_SUCCESS);
  REQUIRE(cuMemHostGetFlags(&registration_flags, first.labels.data_ptr()) == CUDA_SUCCESS);
  REQUIRE(cuMemHostGetFlags(&registration_flags, first.packed_masks.data_ptr()) == CUDA_SUCCESS);
  const auto* first_boxes = first.boxes.data_ptr();
  const auto copy_event = first.copy_complete_event;
  const auto consumer_event = first.consumers_retired_event;
  CHECK(copy_event != consumer_event);
  first.boxes.fill_(3.F);
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(copied_boxes.data_ptr<float>(), first_boxes, 4 * sizeof(float),
                                     cudaMemcpyHostToDevice, copy_stream));
  scratch.record_staging_copy_on_stream(scratch.copy_stream_handle());
  auto& second = scratch.acquire_staging_slot(2, 3, true, 16, 16);
  REQUIRE(second.batch_capacity == 2);
  REQUIRE(second.instance_capacity == 3);
  REQUIRE(second.mask_height == 16);
  second.boxes.fill_(7.F);
  MMLTK_REQUIRE_CUDA(mmltk::testsupport::launch_test_gate(copy_stream, second_gate));
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(copied_boxes.data_ptr<float>() + 4, second.boxes.data_ptr(),
                                     12 * sizeof(float), cudaMemcpyHostToDevice, copy_stream));
  scratch.record_staging_copy_on_stream(scratch.copy_stream_handle());
  static thread_local TestGate* pending_gate;
  static thread_local cudaEvent_t chosen_event;
  static thread_local unsigned waits;
  pending_gate = &gate;
  chosen_event = reinterpret_cast<cudaEvent_t>(first.copy_complete_event);
  waits = 0;
  const test::ScopedTestCleanup detach([&] {
    rf::test_support::TargetScratchTestAccess::BeforeStagingWait(scratch, &cudaEventSynchronize);
    pending_gate = nullptr;
    chosen_event = nullptr;
  });
  rf::test_support::TargetScratchTestAccess::BeforeStagingWait(
      scratch, +[](cudaEvent_t event) {
        REQUIRE(event == chosen_event);
        CHECK(cudaEventQuery(event) == cudaErrorNotReady);
        ++waits;
        pending_gate->Release();
        return cudaEventSynchronize(event);
      });
  auto& recycled = scratch.acquire_staging_slot(1, 1, false, 8, 8);
  REQUIRE(waits == 1);
  REQUIRE(recycled.batch_capacity >= 1);
  REQUIRE(recycled.boxes.data_ptr() == first_boxes);
  CHECK(recycled.copy_complete_event == copy_event);
  CHECK(recycled.consumers_retired_event == consumer_event);
  REQUIRE(cudaEventQuery(reinterpret_cast<cudaEvent_t>(second.copy_complete_event)) ==
          cudaErrorNotReady);
  recycled.boxes.fill_(11.F);
  scratch.record_staging_copy_on_stream(scratch.copy_stream_handle());
  second_gate.Release();
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(copy_stream));
  REQUIRE(torch::equal(copied_boxes.cpu(),
                       torch::cat({torch::full({4}, 3.F), torch::full({12}, 7.F)})));
}

TEST_CASE("test_target_scratch_retires_cross_device_events_on_their_owner", kSupervisionTags) {
  if (test::checked_cuda_device_count() < 2) {
    SKIP("Two CUDA devices required; peer coverage remains unverified");
  }
  c10::cuda::CUDAGuard ambient_device(static_cast<c10::DeviceIndex>(0));
  auto scratch = std::make_unique<rf::TargetScratch>(1);
  scratch->ensure_batch(1, 8, 8, 0);
  scratch->ensure_instance_capacity(1);
  scratch->ensure_copy_resources(0);
  const auto stage_pending_copy = [&] {
    static_cast<void>(scratch->acquire_staging_slot(1, 1, false, 8, 8));
    scratch->record_staging_copy_on_stream(scratch->copy_stream_handle());
    scratch->record_pending_copy_on_stream(scratch->copy_stream_handle());
  };
  stage_pending_copy();
  scratch->ensure_batch(1, 8, 8, 1);
  scratch->ensure_instance_capacity(1);
  scratch->ensure_copy_resources(1);
  REQUIRE(scratch->copy_stream_handle() != 0U);
  stage_pending_copy();
  scratch->retire_consumer_on_stream(scratch->copy_stream_handle());
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  scratch.reset();
  int ambient_after_destruction = -1;
  MMLTK_REQUIRE_CUDA(cudaGetDevice(&ambient_after_destruction));
  REQUIRE(ambient_after_destruction == 0);
}

TEST_CASE("test_build_targets_recovers_after_staging_growth_and_failure", kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA(kUnverifiedGpu);
  constexpr int device_id = 0;
  using mmltk::backend::data::Batch;
  using mmltk::backend::data::ImageAnnotations;
  const std::array indices{std::uint32_t{0}, std::uint32_t{1}};
  std::array labels{
    PackedInstance{0, data::kAnnotationMask, 1, 1, 5, 5, 0, 1},
    PackedInstance{1, data::kAnnotationMask, 2, 2, 6, 6, 0, 1},
    PackedInstance{0, data::kAnnotationMask, 3, 3, 7, 7, sizeof(RLEPair), 1},
  };
  const std::array rle_pairs{
    RLEPair{0, 16},
    RLEPair{8, 12},
    RLEPair{16, 8},
  };
  const std::array annotation_views{
    ImageAnnotations{std::span{labels}.first(1), std::span{rle_pairs}.first(1)},
    ImageAnnotations{std::span{labels}.subspan(1), std::span{rle_pairs}.subspan(1)}};
  auto supervision = rf::TrainingSupervisionConfig{};
  supervision.assignment = rf::TrainAssignmentKind::MatchFree;
  rf::TargetScratch scratch(2);
  scratch.ensure_batch(1, 8, 8, device_id);
  scratch.ensure_copy_resources(device_id);
  const auto build = [&](std::size_t images) {
    const Batch batch{.num_images = images,
                      .annotation_views = annotation_views.data(),
                      .image_indices = indices.data()};
    return rf::build_targets(batch, 8, 8, true, true, device_id, scratch, "train", 8, supervision,
                             2);
  };
  auto first = build(1);
  auto grown = build(2);
  REQUIRE(first.packed_masks.has_value());
  REQUIRE(grown.packed_masks.has_value());
  REQUIRE(grown.all_boxes.size(0) == 3);
  REQUIRE(grown.packed_masks->bits.size(0) == 3);
  scratch.wait_for_pending_copy();
  labels.front().class_id = 2;
  REQUIRE_THROWS_WITH(build(1),
                      "feature-active RF-DETR target label is outside the object-class catalog");
  labels.front().class_id = 0;
  auto recovered = build(1);
  {
    c10::cuda::CUDAStreamGuard consumer_guard(c10::cuda::getStreamFromPool(false, device_id));
    rf::TargetConsumerLease lease(scratch, recovered, device_id);
    lease.handoff();
    REQUIRE(recovered.all_boxes.size(0) == 1);
  }
}

TEST_CASE("test_training_adapter_matches_raw_augmentation_executor", kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA(kUnverifiedGpu);
  constexpr int height = 8;
  constexpr int width = 8;
  constexpr std::uint64_t seed = 127U;
  constexpr int epoch = 3;
  constexpr int rank = 1;
  constexpr std::uint64_t sequence = 19U;
  constexpr std::uint32_t source_index = 5U;
  constexpr std::uint32_t donor_index = 11U;
  constexpr std::array<std::uint32_t, 1U> source_indices{source_index};
  constexpr std::array<std::uint32_t, 1U> donor_indices{donor_index};
  const int device_id = 0;
  MMLTK_REQUIRE_CUDA(cudaSetDevice(device_id));
  const c10::cuda::CUDAStream test_stream = c10::cuda::getStreamFromPool(false, device_id);
  c10::cuda::CUDAStreamGuard test_stream_guard(test_stream);
  const auto float_device = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
  const auto int64_device = torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA);
  auto source_pixels = torch::full({1, 3, height, width}, 0.1F, float_device);
  auto donor_pixels = torch::full({1, 3, height, width}, 0.9F, float_device);
  rf::test_support::AugmentationExecution source_execution(device_id);

  struct PixelCustody final {
    mmltk::frameworks::gpu::DeviceContext context;
    c10::cuda::CUDAStream stream;
    std::vector<torch::Tensor> tensors;
  };

  auto source_custody = std::make_shared<PixelCustody>(
      PixelCustody{source_execution.context, test_stream, {source_pixels, donor_pixels}});
  constexpr std::size_t image_bytes = 3U * height * width * sizeof(float);
  constexpr std::array donor_labels{
    data::PackedInstance{2U, data::kAnnotationMask, 1, 1, 7, 7, 0U, 1U},
  };
  constexpr std::array donor_rle{data::RLEPair{0U, height * width}};
  const std::array donor_annotations{data::ImageAnnotations{donor_labels, donor_rle}};
  const std::array empty_annotations{data::ImageAnnotations{}};
  const data::Batch donor_batch{
    .num_images = donor_indices.size(),
    .device_images = donor_pixels.data_ptr<float>(),
    .annotation_views = donor_annotations.data(),
    .image_indices = donor_indices.data(),
    .slot_index = 0U,
    .lease_id = 0U,
    .image_custody = source_custody,
    .image_capacity_bytes = image_bytes,
  };
  const data::Batch source_batch{
    .num_images = source_indices.size(),
    .device_images = source_pixels.data_ptr<float>(),
    .annotation_views = empty_annotations.data(),
    .image_indices = source_indices.data(),
    .slot_index = 0U,
    .lease_id = 0U,
    .image_custody = source_custody,
    .image_capacity_bytes = image_bytes,
  };
  auto config = rf::test_support::isolated_augmentation_config(1.0F);
  for (const bool perceptual : {false, true})
    for (const bool include_masks : {false, true}) {
      config.perceptual_downscale = perceptual;
      rf::test_support::AugmentationExecution execution_adapter(device_id);
      rf::GpuBatchAugmenter adapter(config, 1, height, width, execution_adapter.context);
      (void)adapter.run(donor_batch, seed, epoch, rank, sequence - 1U);
      rf::TargetScratch scratch(1);
      auto supervision = rf::TrainingSupervisionConfig{};
      supervision.assignment = rf::TrainAssignmentKind::MatchFree;
      const auto prepare_targets = [&](const data::Batch& batch) {
        auto targets =
            rf::build_targets(batch, width, height, include_masks, include_masks, device_id,
                              scratch, "train", 8, supervision, 3, &adapter.batch_plan());
        REQUIRE(adapter.prepare_batch_consumer() != nullptr);
        REQUIRE(adapter.finish_batch(batch) != nullptr);
        return targets;
      };
      auto targets = prepare_targets(donor_batch);
      {
        rf::TargetConsumerLease lease(scratch, targets, device_id);
        lease.handoff();
        // CLEANUP-IGNORE: The CPU tensor must outlive its borrowed accessor; each block inspects a different independent numeric box oracle.
        const auto identity_boxes = targets.all_boxes.cpu();
        const auto box = identity_boxes.accessor<float, 2>();
        CHECK(box[0][0] == 0.5F);
        CHECK(box[0][1] == 0.5F);
        CHECK(box[0][2] == 0.75F);
        CHECK(box[0][3] == 0.75F);
        CHECK(targets.all_area.cpu().item<float>() == static_cast<float>(height * width));
        std::vector<rf::AugmentationPreviewAnnotation> identity_preview;
        rf::build_augmentation_preview_annotations(donor_labels, nullptr, nullptr, width, height,
                                                   identity_preview, donor_rle);
        REQUIRE(identity_preview.size() == 1);
        CHECK(identity_preview[0].box_xyxy == std::array<float, 4>{.125F, .125F, .875F, .875F});
        CHECK(identity_preview[0].visible_area_pixels == static_cast<float>(height * width));
      }
      const torch::Tensor adapted = adapter.run(source_batch, seed, epoch, rank, sequence);
      const rf::AugmentationBatchPlan adapted_plan = adapter.batch_plan();
      REQUIRE(adapted_plan.images.front().paste_donor_slot == 0);
      rf::test_support::AugmentationExecution execution_raw(device_id);
      rf::GpuAugmentationExecutor raw(config, 1U, height, width, execution_raw.context,
                                      execution_raw.retirement);
      auto raw_output = torch::empty_like(source_pixels);
      auto raw_custody = std::make_shared<PixelCustody>(
          PixelCustody{execution_raw.context, test_stream, {raw_output}});
      std::array<std::uint64_t, source_indices.size()> keys{};
      for (std::size_t image = 0U; image < keys.size(); ++image) {
        keys[image] = rf::training_augmentation_image_key(seed, epoch, rank, sequence, image);
      }
      const auto stream = c10::cuda::getCurrentCUDAStream(device_id).stream();
      const rf::GpuAugmentationBatchView raw_batch{
        .input = source_pixels.data_ptr<float>(),
        .output = raw_output.data_ptr<float>(),
        .image_indices = source_indices,
        .height = height,
        .width = width,
        .input_custody = source_custody,
        .output_custody = raw_custody,
        .input_capacity_bytes = image_bytes,
        .output_capacity_bytes = image_bytes,
      };
      const std::array raw_donors{
        rf::GpuAugmentationDonor{
          .label = 2,
          .dataset_index = donor_index,
          .area = static_cast<float>(height * width),
          .box = {0.125F, 0.125F, 0.875F, 0.875F},
          .has_mask = true,
          .sampling_identity = static_cast<std::uint64_t>(donor_index) << 32U,
        },
      };
      auto donor_mask = torch::full({1, 1}, -1, int64_device);
      auto donor_box = torch::tensor({0.125F, 0.125F, 0.875F, 0.875F}, float_device).view({1, 4});
      raw_custody->tensors.insert(raw_custody->tensors.end(),
                                  {donor_pixels, donor_mask, donor_box});
      const rf::GpuAugmentationDonorBatchView raw_donor_batch{
        .images = donor_pixels.data_ptr<float>(),
        .masks = donor_mask.data_ptr<std::int64_t>(),
        .boxes = donor_box.data_ptr<float>(),
        .mask_words = 1,
        .selection = rf::GpuAugmentationDonorSelection::Cached,
        .image_custody = raw_custody,
        .image_capacity_bytes = image_bytes,
      };
      (void)raw.Run(raw_batch, keys, raw_donors, raw_donor_batch, stream);
      REQUIRE(torch::equal(adapted, raw_output));
      auto raw_image_plan = raw.plan().images.front();
      raw_image_plan.paste_support = adapted_plan.images.front().paste_support;
      raw_image_plan.paste_support_count = adapted_plan.images.front().paste_support_count;
      CAPTURE(include_masks, adapted_plan.images.front().paste_source_area,
              raw_image_plan.paste_source_area);
      CHECK(adapted_plan.images.front() == raw_image_plan);
      CHECK(raw.plan().images.front().paste_source_box == raw_donors.front().box);
      CHECK(raw.plan().images.front().paste_label == raw_donors.front().label);
      REQUIRE(adapted_plan.images.front().paste_support_count == donor_rle.size());
      CHECK(adapted_plan.images.front().paste_masked);
      std::vector<rf::AugmentationPreviewAnnotation> preview;
      rf::build_augmentation_preview_annotations(
          {}, &donor_labels.front(), &adapted_plan.images.front(), width, height, preview);
      auto pasted_targets = prepare_targets(source_batch);
      rf::TargetConsumerLease pasted_lease(scratch, pasted_targets, device_id);
      pasted_lease.handoff();
      REQUIRE(pasted_targets.all_boxes.size(0) == 1);
      REQUIRE(preview.size() == 1);
      if (!include_masks) {
        // Positive red values identify the bright donor in the normalized image.
        const auto image_cpu = adapted.cpu();
        const auto pixels = image_cpu.accessor<float, 4>();
        int xmin = width, ymin = height, xmax = -1, ymax = -1, count = 0;
        for (int y = 0; y < height; ++y)
          for (int x = 0; x < width; ++x) {
            if (pixels[0][0][y][x] <= 0)
              continue;
            ++count;
            xmin = std::min(xmin, x);
            ymin = std::min(ymin, y);
            xmax = std::max(xmax, x);
            ymax = std::max(ymax, y);
          }
        REQUIRE(count > 0);
        const std::array<float, 4> footprint{
          static_cast<float>(xmin) / width, static_cast<float>(ymin) / height,
          static_cast<float>(xmax + 1) / width, static_cast<float>(ymax + 1) / height};
        CHECK(preview[0].box_xyxy == footprint);
        CHECK(preview[0].visible_area_pixels == static_cast<float>(count));
        // CLEANUP-IGNORE: The CPU tensor must outlive its borrowed accessor; each block inspects a different independent numeric box oracle.
        const auto target_boxes = pasted_targets.all_boxes.cpu();
        const auto box = target_boxes.accessor<float, 2>();
        CHECK(box[0][0] == (footprint[0] + footprint[2]) / 2);
        CHECK(box[0][1] == (footprint[1] + footprint[3]) / 2);
        CHECK(box[0][2] == footprint[2] - footprint[0]);
        CHECK(box[0][3] == footprint[3] - footprint[1]);
        CHECK(pasted_targets.all_area.cpu().item<float>() == static_cast<float>(count));
      }
    }
}

TEST_CASE("test_training_mask_targets_follow_spatial_image_erasure", kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA(kUnverifiedGpu);
  constexpr std::size_t count = 64U;
  constexpr int extent = 8;
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const c10::cuda::CUDAStream test_stream = c10::cuda::getStreamFromPool(false, 0);
  c10::cuda::CUDAStreamGuard test_stream_guard(test_stream);
  const auto floats = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
  auto pixels = torch::full({static_cast<int64_t>(count), 3, extent, extent}, 0.9F, floats);
  std::array<std::uint32_t, count> indices{};
  std::array<data::ImageAnnotations, count> annotation_views{};
  for (std::size_t image = 0U; image < count; ++image) {
    indices[image] = static_cast<std::uint32_t>(image);
  }
  constexpr std::array labels{
    data::PackedInstance{0U, data::kAnnotationMask, 0, 0, extent, extent, 0U, 1U}};
  constexpr std::array rle{data::RLEPair{0U, extent * extent}};
  for (auto& view : annotation_views)
    view = {labels, rle};
  const data::Batch batch{.num_images = count,
                          .device_images = pixels.data_ptr<float>(),
                          .annotation_views = annotation_views.data(),
                          .image_indices = indices.data(),
                          .slot_index = 0U,
                          .lease_id = 0U};
  rf::test_support::AugmentationExecution execution_augmenter(0);
  rf::GpuBatchAugmenter augmenter(rf::test_support::spatial_occlusion_config(), count, extent,
                                  extent, execution_augmenter.context);
  const auto image = augmenter.run(batch, 53U, 0, 0, 0U);
  rf::TargetScratch scratch(count);
  auto supervision = rf::TrainingSupervisionConfig{};
  supervision.assignment = rf::TrainAssignmentKind::MatchFree;
  auto targets = rf::build_targets(batch, extent, extent, true, true, 0, scratch, "train", 8,
                                   supervision, 1, &augmenter.batch_plan());
  REQUIRE(augmenter.prepare_batch_consumer() != nullptr);
  REQUIRE(augmenter.finish_batch(batch) != nullptr);
  rf::TargetConsumerLease lease(scratch, targets, 0);
  lease.handoff();
  REQUIRE(targets.packed_masks.has_value());
  REQUIRE(targets.packed_masks->erasure.defined());
  std::vector<float> centers;
  for (int y = 0; y < extent; ++y) {
    for (int x = 0; x < extent; ++x) {
      centers.push_back((static_cast<float>(x) + 0.5F) / extent);
      centers.push_back((static_cast<float>(y) + 0.5F) / extent);
    }
  }
  const auto points = torch::tensor(centers, floats).view({1, extent * extent, 2});
  const auto sampled = rf::sample_target_masks(
      *targets.packed_masks,
      torch::arange(static_cast<int64_t>(count), floats.dtype(torch::kInt64)), points,
      "training erasure");
  const auto visible =
      image.ne(0.0F).any(1).reshape({static_cast<int64_t>(count), extent * extent});
  REQUIRE(torch::equal(sampled.to(torch::kBool), visible));
  CHECK(visible.any().item<bool>());
  CHECK(visible.logical_not().any().item<bool>());
}

TEST_CASE("test_parallel_wave_drains_failures_and_cancellation", kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA(kUnverifiedGpu);
  const c10::cuda::CUDAGuard device_guard(static_cast<c10::DeviceIndex>(0));
  const rf::DistributedContext distributed;
  const auto begin_two_lane_attempt = [](const rf::DistributedContext& context) {
    auto counts = std::make_shared<rf::TrainingTargetCounts>(2, 2, 0, context);
    counts->begin_attempt();
    return counts;
  };
  std::atomic<int> prepublication_drained = 0;
  {
    auto counts = begin_two_lane_attempt(distributed);
    rf::ParallelTrainingWave<int> wave(2, counts);
    const auto normalizer = wave.normalizer();
    wave.add(test::launch_async([normalizer, &prepublication_drained] {
      try {
        normalizer->publish(0, 1);
        ++prepublication_drained;
        return 1;
      } catch (...) {
        ++prepublication_drained;
        throw;
      }
    }));
    wave.add(test::launch_async([normalizer, &prepublication_drained]() -> int {
      try {
        throw std::runtime_error("lane failed before publication");
      } catch (...) {
        normalizer->fail(std::current_exception());
        ++prepublication_drained;
        throw;
      }
    }));
    REQUIRE_THROWS(wave.settle([](const std::optional<int>&) {}));
  }
  REQUIRE(prepublication_drained.load() == 2);
#if defined(USE_C10D_NCCL)
  std::atomic<int> collective_failure_drained = 0;
  auto failing_backend = c10::make_intrusive<FailingCollectiveBackend>();
  auto failing_distributed =
      rf::testsupport::TrainingDistributedTestAccess::backend(failing_backend);
  {
    auto counts = begin_two_lane_attempt(failing_distributed);
    rf::ParallelTrainingWave<int> wave(2, counts);
    const auto normalizer = wave.normalizer();
    for (std::size_t lane = 0; lane < 2; ++lane) {
      wave.add(test::launch_async([normalizer, lane, &collective_failure_drained]() -> int {
        try {
          c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(0));
          const auto stream = c10::cuda::getCurrentCUDAStream(static_cast<c10::DeviceIndex>(0));
          normalizer->publish(lane, static_cast<std::int64_t>(lane));
          static_cast<void>(normalizer->consume(lane, stream.stream()));
          return 0;
        } catch (...) {
          ++collective_failure_drained;
          throw;
        }
      }));
    }
    REQUIRE_THROWS(wave.settle([](const std::optional<int>&) {}));
  }
  REQUIRE(collective_failure_drained.load() == 2);
  REQUIRE(failing_backend->allreduces.load() == 1);
  REQUIRE(failing_backend->waits.load() == 1);
  REQUIRE(failing_backend->aborts.load() == 1);
#endif
  std::atomic<int> cancellation_drained = 0;
  {
    auto counts = begin_two_lane_attempt(distributed);
    rf::ParallelTrainingWave<int> wave(2, counts);
    const auto normalizer = wave.normalizer();
    for (std::size_t lane = 0; lane < 2; ++lane) {
      wave.add(test::launch_async([normalizer, lane, &cancellation_drained]() -> int {
        try {
          normalizer->publish(lane, 0);
          static_cast<void>(normalizer->consume(lane, nullptr));
          return 0;
        } catch (...) {
          ++cancellation_drained;
          throw;
        }
      }));
    }
  }
  REQUIRE(cancellation_drained.load() == 2);
  std::atomic<int> inactive_drained = 0;
  {
    rf::ParallelTrainingWave<int> wave(2);
    wave.add(test::launch_async([&inactive_drained] {
      ++inactive_drained;
      return 1;
    }));
    wave.add(test::launch_async([&inactive_drained]() -> int {
      ++inactive_drained;
      throw std::runtime_error("inactive lane failure");
    }));
    REQUIRE_THROWS(wave.settle([](const std::optional<int>&) {}));
  }
  REQUIRE(inactive_drained.load() == 2);
  // A standalone wave shares the explicitly admitted attempt owner. Closing
  // one wave must leave the remaining logical contribution slots available.
  auto counts = std::make_shared<rf::TrainingTargetCounts>(2, 3, 0, distributed);
  rf::TrainingMetricHandoff metrics(0);
  for (int attempt = 0; attempt < 4; ++attempt) {
    // Two fully populated attempts, then an empty first or second slice.
    const auto empty = attempt < 2 ? std::size_t{3} : static_cast<std::size_t>(attempt - 2);
    counts->begin_attempt();
    metrics.begin_attempt(3);
    int total = 0;
    for (std::size_t start = 0; start < 3; start += 2) {
      const auto slots = std::min<std::size_t>(2, 3 - start);
      rf::ParallelTrainingWave<int> wave(slots, counts);
      for (std::size_t lane = 0; lane < slots; ++lane) {
        if (start + lane == empty) {
          wave.add_empty();
          continue;
        }
        wave.add(test::launch_async([counts, lane] {
          counts->publish(lane, 0);
          return 1;
        }));
      }
      auto row = start;
      wave.settle([&](const std::optional<int>& value) {
        REQUIRE(value.has_value() == (row != empty));
        ++row;
        total += value.value_or(0);
        metrics.accumulate_empty();
      });
    }
    counts->finish_attempt();
    REQUIRE_THROWS(metrics.accumulate_empty());
    const auto finite = torch::zeros({}, torch::TensorOptions().device(torch::kCUDA));
    REQUIRE_THROWS(metrics.complete_step(finite, 2, 3 * (attempt + 1)));
    static_cast<void>(metrics.complete_step(finite, 3, 3 * (attempt + 1)));
    counts->finalize_attempt();
    REQUIRE(total == (empty == 3 ? 3 : 2));
  }
}
}  // namespace

TEST_CASE("Seeded supervision, validation, final tests and Resume on physical storage",
          "[rfdetr][training][dma_consumers][dma_inputs]") {
  SECTION("authorized file") {
    test_all_supervision_routes_execute_fixture_backed_training(false);
  }
  SECTION("enrolled raw") {
    test_all_supervision_routes_execute_fixture_backed_training(true);
  }
}

TEST_CASE(
    "Compiled training preserves flipped joint rows and aliased donor occlusion on physical "
    "storage",
    "[rfdetr][training][dma_inputs][keypoints]") {
  const test::ScopedTempDir root("compiled-training-joints");
  const auto compare = [&](bool raw) {
    data::testsupport::PhysicalTargets targets(raw, root.path());
    const data::testsupport::FixtureSpec spec{
      .root_dir = (root / "input").string(), .width = 64, .height = 64, .num_images = 4};
    data::testsupport::create_compiled_fixture(spec, true);
    const auto source = data::CompiledDataset::open(
        targets.publish(data::testsupport::compiled_bin_path(spec), root / "physical"));
    auto* pool = &data::testsupport::qualified_dma_pool(source);
    const int device = pool->context().device();
    c10::cuda::CUDAStreamGuard guard(training_test_stream(device));
    const std::array<std::uint32_t, 2> indices{1, 0};
    const std::array<std::uint64_t, 2> keys{77, 31};
    const auto donor = source.annotations(indices[0]);
    const auto points = donor.instance_joints(1);
    REQUIRE(points.size() == 2);
    const auto project = [&](data::SourceTransfer mode) {
      data::CompiledSourceReader reader(source, *pool, data::data_loading_options(mode));
      REQUIRE(reader.actual() == mode);
      data::Batch batch{.draw_keys = keys,
                        .num_images = indices.size(),
                        .ranges = &reader,
                        .source = &source,
                        .image_indices = indices.data()};
      rf::AugmentationBatchPlan plan;
      plan.active_size = indices.size();
      plan.images.resize(plan.active_size);
      plan.transforms_geometry = plan.copy_paste_enabled = true;
      auto& image = plan.images.front();
      image.horizontal_flip = true;
      rf::test_support::set_horizontal_flip_geometry(image);
      image.paste_donor_slot = 0;
      image.paste_sampling_identity = (std::uint64_t{indices[0]} << 32) | 1;
      image.paste_label = donor.labels[1].class_id;
      image.paste_joints = points.data();
      image.paste_joint_count = points.size();
      image.paste_source_box = rf::augmentation_instance_box(donor.labels[1], 64, 64);
      image.paste_inverse[2] = -.5F;
      image.paste_output_box = image.paste_source_box;
      image.paste_output_box[0] += .5F;
      image.paste_output_box[2] = 1.F;
      rf::TargetScratch scratch(1);
      const auto rows =
          rf::build_targets(batch, 64, 64, true, false, device, scratch, "train", 8, {}, 3, &plan);
      rf::TargetConsumerLease lease(scratch, rows, device);
      lease.handoff();
      REQUIRE(rows.counts == std::vector<std::int64_t>{4, 0});
      REQUIRE(rows.packed_masks);
      CHECK(rows.all_keypoint_counts.cpu().equal(torch::tensor({17, 2, 0, 2}, torch::kInt64)));
      CHECK(rows.packed_masks->occluder_mask_indices.cpu().equal(
          torch::tensor({3, 3, 3, -1}, torch::kInt64)));
      const auto values = rows.all_keypoints.cpu();
      const auto joints = values.accessor<float, 3>();
      CHECK(joints[1][1][0] == 60.F / 64.F);
      CHECK(joints[1][1][2] == 1.F);
      CHECK(joints[3][0][0] == 36.F / 64.F);
      CHECK(joints[3][0][2] == 2.F);
      std::vector<torch::Tensor> result;
      rf::visit_tensor_packet<false>(rows, [&](const torch::Tensor& value) {
        if (value.defined())
          result.push_back(value.cpu());
      });
      lease.retire();
      return result;
    };
    const auto expected = project(data::SourceTransfer::H2d);
    const auto actual = project(data::SourceTransfer::DmaRequired);
    REQUIRE(actual.size() == expected.size());
    for (std::size_t field = 0; field < actual.size(); ++field) {
      CAPTURE(field);
      CHECK(torch::equal(actual[field], expected[field]));
    }
  };
  SECTION("authorized file") {
    compare(false);
  }
  SECTION("enrolled raw") {
    compare(true);
  }
}

TEST_CASE("test_all_supervision_routes_execute_fixture_backed_training", kSupervisionTags) {
  check_train_profile_options();
  test_all_supervision_routes_execute_fixture_backed_training();
}

namespace {
TEST_CASE("test_native_augmentation_preview_target_support_parity",
          "[model][rfdetr][training][augmentation][support]") {
  const auto stream_guard = training_stream_or_skip(kUnverifiedGpu);
  const std::array runs{RLEPair{9, 3},  RLEPair{17, 3}, RLEPair{25, 3},
                        RLEPair{10, 2}, RLEPair{18, 2}, RLEPair{26, 2}};
  const PackedInstance source{2, data::kAnnotationMask, 0, 0, 5, 5, 0, 3};
  const PackedInstance donor{4, data::kAnnotationMask, 0, 0, 5, 5, 3 * sizeof(RLEPair), 3};
  const std::array entries{data::ImageAnnotations{{&source, 1}, runs}};
  const std::array<std::uint32_t, 1> indices{0};
  const data::Batch batch{.num_images = 1,
                          .device_images = nullptr,
                          .annotation_views = entries.data(),
                          .image_indices = indices.data(),
                          .slot_index = 0,
                          .lease_id = 0};
  for (const bool include_masks : {false, true})
    for (const bool erase_all : {false, true}) {
      rf::AugmentationBatchPlan plan;
      plan.active_size = 1;
      plan.copy_paste_enabled = true;
      plan.transforms_geometry = true;
      plan.erases_spatial_support = erase_all;
      plan.images.resize(1);
      auto& image = plan.images.front();
      image.paste_donor_slot = 0;
      image.paste_label = donor.class_id;
      image.paste_source_box = {0, 0, 0.625F, 0.625F};
      image.paste_output_box = image.paste_source_box;
      image.paste_support = runs.data() + 3;
      image.paste_support_count = 3;
      image.paste_masked = include_masks;
      image.erasure.dropout_probability = erase_all ? 1 : 0;
      std::vector<rf::AugmentationPreviewAnnotation> preview;
      rf::build_augmentation_preview_annotations(std::span{&source, 1U}, &donor, &image, 8, 8,
                                                 preview, runs);
      rf::TargetScratch scratch(1);
      auto targets = rf::build_targets(batch, 8, 8, include_masks, include_masks, 0, scratch,
                                       "train", 8, rf::TrainingSupervisionConfig{}, 5, &plan);
      rf::TargetConsumerLease lease(scratch, targets, 0);
      lease.handoff();
      REQUIRE(targets.all_boxes.size(0) == static_cast<std::int64_t>(preview.size()));
      const auto boxes = targets.all_boxes.cpu();
      const auto box = boxes.accessor<float, 2>();
      const auto areas = targets.all_area.cpu();
      const auto area = areas.accessor<float, 1>();
      const auto labels = targets.all_labels.cpu();
      const auto label = labels.accessor<std::int64_t, 1>();
      for (std::size_t i = 0; i < preview.size(); ++i) {
        const auto& expected = preview[i].box_xyxy;
        CHECK(box[i][0] == (expected[0] + expected[2]) / 2);
        CHECK(box[i][1] == (expected[1] + expected[3]) / 2);
        CHECK(box[i][2] == expected[2] - expected[0]);
        CHECK(box[i][3] == expected[3] - expected[1]);
        CHECK(area[i] == preview[i].visible_area_pixels);
        CHECK(label[i] == preview[i].class_id);
      }
      CHECK(preview.empty() == erase_all);
    }
}

TEST_CASE("test_tiny_mask_training_outer_edges",
          "[model][rfdetr][training][augmentation][support]") {
  const auto stream_guard = training_stream_or_skip(kUnverifiedGpu);
  const std::array<std::uint32_t, 1> indices{0};
  for (const auto run : {RLEPair{0, 1}, RLEPair{7, 1}, RLEPair{24, 1}, RLEPair{31, 1},
                         RLEPair{11, 1}, RLEPair{11, 2}, RLEPair{10, 4}}) {
    const PackedInstance source{0, data::kAnnotationMask, 0, 0, 8, 4, 0, 1};
    const std::array entries{data::ImageAnnotations{{&source, 1}, {&run, 1}}};
    const data::Batch batch{.num_images = 1,
                            .device_images = nullptr,
                            .annotation_views = entries.data(),
                            .image_indices = indices.data(),
                            .slot_index = 0,
                            .lease_id = 0};
    for (int geometry = 0; geometry < 4; ++geometry)
      for (const bool masks : {false, true}) {
        CAPTURE(run.start, run.length, geometry, masks);
        rf::AugmentationBatchPlan plan;
        plan.active_size = 1;
        plan.transforms_geometry = geometry != 0;
        plan.erases_spatial_support = geometry == 3;
        plan.images.resize(1);
        plan.images.front() = rf::test_support::small_object_plan(geometry);
        const int x = int(run.start % 8);
        const int y = int(run.start / 8);
        // Geometric transforms preserve the declared full-canvas box;
        // explicit erasure still trims the actual categorical support.
        const auto edges = geometry == 3 ? rf::test_support::small_object_edges(
                                               {x, y, x + int(run.length), y + 1}, geometry)
                                         : std::array<int, 4>{0, 0, 8, 4};
        const bool present = edges[0] < edges[2] && edges[1] < edges[3];
        const std::array<float, 4> expected{float(edges[0]) / 8, float(edges[1]) / 4,
                                            float(edges[2]) / 8, float(edges[3]) / 4};
        rf::TargetScratch scratch(1);
        auto targets = rf::build_targets(batch, 4, 8, masks, masks, 0, scratch, "train", 8,
                                         rf::TrainingSupervisionConfig{}, 1, &plan);
        rf::TargetConsumerLease lease(scratch, targets, 0);
        lease.handoff();
        REQUIRE(targets.all_boxes.size(0) == (present ? 1 : 0));
        if (!present)
          continue;
        const auto boxes = targets.all_boxes.cpu();
        const auto box = boxes.accessor<float, 2>();
        for (int axis = 0; axis < 2; ++axis) {
          CHECK(box[0][axis] - box[0][axis + 2] / 2 == expected[axis]);
          CHECK(box[0][axis] + box[0][axis + 2] / 2 == expected[axis + 2]);
        }
      }
  }
}

TEST_CASE("test_copy_paste_ring_support_and_cache_cycles",
          "[model][rfdetr][training_supervision][augmentation][copy_paste]") {
  const auto stream_guard = training_stream_or_skip(kUnverifiedGpu);
  using namespace rf::test_support;
  const auto options = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
  auto source_pixels = torch::full({1, 3, 8, 8}, .1F, options);
  auto donor_pixels = torch::full({1, 3, 8, 8}, .9F, options);
  std::vector<RLEPair> runs(dot_runs.begin(), dot_runs.end());
  runs.insert(runs.end(), ring_runs.begin(), ring_runs.end());
  std::array<PackedInstance, dot_runs.size() + 1> labels{};
  for (std::size_t i = 0; i < dot_runs.size(); ++i) {
    const auto x = static_cast<int>(dot_runs[i].start % 8);
    const auto y = static_cast<int>(dot_runs[i].start / 8);
    labels[i] = {static_cast<std::uint8_t>(i),
                 data::kAnnotationMask,
                 static_cast<float>(x),
                 static_cast<float>(y),
                 static_cast<float>(x + dot_runs[i].length),
                 static_cast<float>(y + 1),
                 static_cast<std::uint32_t>(i * sizeof(RLEPair)),
                 1};
  }
  labels.back() = {7,
                   data::kAnnotationMask,
                   1,
                   1,
                   7,
                   7,
                   dot_runs.size() * sizeof(RLEPair),
                   static_cast<std::uint16_t>(ring_runs.size())};
  const std::array entries{data::ImageAnnotations{std::span{labels}.first(dot_runs.size()), runs},
                           data::ImageAnnotations{std::span{labels}.last(1), runs},
                           data::ImageAnnotations{}};
  const std::array<std::uint32_t, 3> indices{0, 1, 2};
  const auto& [source_index, donor_index, empty_index] = indices;
  data::Batch batch{.num_images = 1};
  const auto select_image = [&](std::uint32_t index) {
    batch.device_images = (index == donor_index ? donor_pixels : source_pixels).data_ptr<float>();
    batch.image_indices = &indices[index];
    batch.annotation_views = &entries[index];
  };
  std::vector<float> centers;
  for (int y = 0; y < 8; ++y)
    for (int x = 0; x < 8; ++x) {
      centers.push_back((static_cast<float>(x) + .5F) / 8);
      centers.push_back((static_cast<float>(y) + .5F) / 8);
    }
  const auto points = torch::tensor(centers, options).view({1, 64, 2});
  std::array<torch::Tensor, 3> detection_images;
  for (const bool include_masks : {false, true}) {
    CAPTURE(include_masks);
    auto config = isolated_augmentation_config(1);
    config.geometry = {1.F, .4F, .4F};
    rf::test_support::AugmentationExecution execution_augmenter(0);
    rf::GpuBatchAugmenter augmenter(config, 1, 8, 8, execution_augmenter.context);
    rf::TargetScratch scratch(1);
    const auto build = [&](rf::AugmentationBatchPlan& plan, std::int64_t queries = 16) {
      return rf::build_targets(batch, 8, 8, include_masks, include_masks, 0, scratch, "train",
                               queries, {}, 8, &plan);
    };
    const auto publish_cache = [&] {
      (void)augmenter.prepare_batch_consumer();
      (void)augmenter.finish_batch(batch);
    };
    const auto consume_cached_batch = [&] {
      auto targets = build(augmenter.batch_plan());
      publish_cache();
      rf::TargetConsumerLease lease(scratch, targets, 0);
      lease.handoff();
      // This cache-only consumer has no readback to settle the single staging slot.
      MMLTK_REQUIRE_CUDA(
          cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(scratch.copy_stream_handle())));
    };
    // Warm the cache from original donor pixels and RLE, with no prior donor.
    select_image(donor_index);
    (void)augmenter.run(batch, 127, 0, 0, 0);
    CHECK(augmenter.batch_plan().images[0].paste_donor_slot == -1);
    consume_cached_batch();
    REQUIRE(augmenter.batch_plan().transforms_geometry);
    config = isolated_augmentation_config(1);
    augmenter.reconfigure(config);
    // Empty sources preserve the ring across cycles; the last image adds all explicit dots.
    for (std::uint64_t cycle = 1; cycle <= 3; ++cycle) {
      select_image(cycle == 3 ? source_index : empty_index);
      const auto pixels = augmenter.run(batch, 127, 0, 0, cycle);
      const auto plan = augmenter.batch_plan().images[0];
      REQUIRE(plan.paste_donor_slot == 0);
      REQUIRE(plan.paste_masked);
      REQUIRE(plan.paste_support_count == ring_runs.size());
      std::uint64_t footprint = 0;
      for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
          if (ring_paste_contains(plan.paste_inverse, true, x, y))
            footprint |= 1ULL << (y * 8 + x);
        }
      const auto observed = pixels.cpu();
      if (include_masks)
        REQUIRE(torch::equal(observed, detection_images[cycle - 1]));
      else
        detection_images[cycle - 1] = observed;
      const auto rgb = observed.accessor<float, 4>();
      for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
          const bool pasted = (footprint & (1ULL << (y * 8 + x))) != 0;
          const std::array means{.485F, .456F, .406F}, deviations{.229F, .224F, .225F};
          for (int c = 0; c < 3; ++c)
            CHECK(std::abs(rgb[0][c][y][x] - ((pasted ? .9F : .1F) - means[c]) / deviations[c]) <
                  1.e-5F);
        }
      auto targets = build(augmenter.batch_plan());
      std::array<std::uint64_t, 8> expected{};
      expected[7] = footprint;
      const auto sources =
          cycle == 3 ? std::span{labels.data(), dot_runs.size()} : std::span<PackedInstance>{};
      if (cycle == 3)
        for (std::size_t i = 0; i < dot_runs.size(); ++i)
          expected[i] = (((1ULL << dot_runs[i].length) - 1) << dot_runs[i].start) & ~footprint;
      std::vector<rf::AugmentationPreviewAnnotation> preview;
      rf::build_augmentation_preview_annotations(sources, &labels.back(), &plan, 8, 8, preview,
                                                 runs);
      // Targets are complete before cache publication as well as after it.
      {
        rf::TargetConsumerLease lease(scratch, targets, 0);
        lease.handoff();
        check_copy_paste_targets(targets, expected, preview, points);
      }
      publish_cache();
      rf::TargetConsumerLease lease(scratch, targets, 0);
      lease.handoff();
      CHECK(targets.packed_masks.has_value() == include_masks);
      check_copy_paste_targets(targets, expected, preview, points);
    }
    // A disabled interval preserves the donor cache for a subsequent enable.
    augmenter.reconfigure(isolated_augmentation_config(0));
    select_image(empty_index);
    (void)augmenter.run(batch, 127, 0, 0, 4);
    CHECK(augmenter.batch_plan().images[0].paste_donor_slot == -1);
    consume_cached_batch();
    augmenter.reconfigure(config);
    (void)augmenter.run(batch, 127, 0, 0, 5);
    CHECK(augmenter.batch_plan().images[0].paste_masked);
    consume_cached_batch();
    if (!include_masks) {
      // Replacing a masked donor with a genuinely box-only record clears
      // mask availability and keeps the original rectangular paste mode.
      labels.back().mask_rle_pairs = 0;
      labels.back().flags &= ~data::kAnnotationMask;
      select_image(donor_index);
      (void)augmenter.run(batch, 127, 0, 0, 6);
      auto replacement = build(augmenter.batch_plan());
      publish_cache();
      {
        rf::TargetConsumerLease lease(scratch, replacement, 0);
        lease.handoff();
      }
      select_image(empty_index);
      const auto rectangle = augmenter.run(batch, 127, 0, 0, 7);
      const auto box_plan = augmenter.batch_plan().images[0];
      REQUIRE(box_plan.paste_donor_slot == 0);
      CHECK_FALSE(box_plan.paste_masked);
      CHECK(box_plan.paste_support_count == 0);
      std::array<std::uint64_t, 8> expected{};
      const auto pixels_cpu = rectangle.cpu();
      const auto rgb = pixels_cpu.accessor<float, 4>();
      for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
          const bool present = ring_paste_contains(box_plan.paste_inverse, false, x, y);
          if (present)
            expected[7] |= 1ULL << (y * 8 + x);
          CHECK((rgb[0][0][y][x] > 0) == present);
        }
      auto targets = build(augmenter.batch_plan());
      std::vector<rf::AugmentationPreviewAnnotation> preview;
      rf::build_augmentation_preview_annotations({}, &labels.back(), &box_plan, 8, 8, preview);
      publish_cache();
      rf::TargetConsumerLease lease(scratch, targets, 0);
      lease.handoff();
      CHECK_FALSE(targets.packed_masks.has_value());
      check_copy_paste_targets(targets, expected, preview, points);
      labels.back().mask_rle_pairs = static_cast<std::uint16_t>(ring_runs.size());
      labels.back().flags |= data::kAnnotationMask;
    }
    // Exact identity placement isolates all prescribed partial-visibility boundaries.
    rf::AugmentationBatchPlan plan;
    plan.active_size = 1;
    plan.copy_paste_enabled = true;
    plan.images.resize(1);
    auto& image = plan.images[0];
    image.paste_donor_slot = 0;
    image.paste_label = 7;
    image.paste_masked = true;
    image.paste_source_box = {.125F, .125F, .875F, .875F};
    image.paste_output_box = image.paste_source_box;
    image.paste_support = ring_runs.data();
    image.paste_support_count = ring_runs.size();
    select_image(source_index);
    std::vector<rf::AugmentationPreviewAnnotation> preview;
    rf::build_augmentation_preview_annotations(std::span{labels.data(), dot_runs.size()},
                                               &labels.back(), &image, 8, 8, preview, runs);
    auto targets = build(plan);
    rf::TargetConsumerLease lease(scratch, targets, 0);
    lease.handoff();
    std::array<std::uint64_t, 8> expected{};
    std::ranges::copy(identity_survivors, expected.begin());
    for (int p = 0; p < 64; ++p)
      if (fixture_contains(ring_runs, p % 8, p / 8))
        expected[7] |= 1ULL << p;
    check_copy_paste_targets(targets, expected, preview, points);
    CHECK(targets.packed_masks.has_value() == include_masks);
    lease.retire();
    // The first source lies in the ring's hole and survives its pasted donor:
    // augmentation grows one admitted target into two with one ordinary query.
    const std::array one_source{data::ImageAnnotations{std::span{labels}.first(1), runs}};
    batch.annotation_views = one_source.data();
    auto grown = build(plan, 1);
    rf::TargetConsumerLease grown_lease(scratch, grown, 0);
    grown_lease.handoff();
    REQUIRE(grown.counts == std::vector<int64_t>{2});
    REQUIRE(torch::equal(grown.all_labels.cpu(),
                         torch::tensor({0, 7}, torch::TensorOptions().dtype(torch::kInt64))));
    batch.annotation_views = entries.data();
  }
}

TEST_CASE("test_copy_paste_cache_publication_recovers_without_targets",
          "[model][rfdetr][training_supervision][augmentation][copy_paste]") {
  const auto stream_guard = training_stream_or_skip(kUnverifiedGpu);
  const auto config = rf::test_support::isolated_augmentation_config(1);
  rf::test_support::AugmentationExecution execution_augmenter(0);
  rf::GpuBatchAugmenter augmenter(config, 1, 8, 8, execution_augmenter.context);
  const auto options = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
  const auto donor_pixels = torch::full({1, 3, 8, 8}, .9F, options);
  const auto source_pixels = torch::full({1, 3, 8, 8}, .1F, options);
  constexpr PackedInstance instance{0, data::kAnnotationMask, 0, 0, 8, 8, 0, 1};
  constexpr RLEPair run{0, 64};
  const std::array entries{data::ImageAnnotations{{&instance, 1}, {&run, 1}},
                           data::ImageAnnotations{}};
  const std::array<std::uint32_t, 1> donor_index{0}, source_index{1};
  const data::Batch donor{.num_images = 1,
                          .device_images = donor_pixels.data_ptr<float>(),
                          .annotation_views = entries.data(),
                          .image_indices = donor_index.data(),
                          .slot_index = 0,
                          .lease_id = 0};
  auto source = donor;
  source.device_images = source_pixels.data_ptr<float>();
  source.image_indices = source_index.data();
  source.annotation_views = &entries[1];
  REQUIRE_THROWS(augmenter.prepare_batch_consumer());
  REQUIRE_THROWS(augmenter.finish_batch(donor));
  // Cache input is the selected original instance. No target tensor, target
  // scratch, or target consumer is needed to publish physical source support.
  const auto select_original = [&] {
    auto& plan = augmenter.batch_plan().images.front();
    plan.cache_source_ordinal = 0;
    plan.cache_source = {
      .label = 0, .dataset_index = 0, .area = 64, .box = {0, 0, 1, 1}, .sampling_identity = 19};
  };
  for (std::uint64_t cycle = 0; cycle < 2; ++cycle) {
    (void)augmenter.run(donor, 127, 0, 0, cycle * 4);
    select_original();
    REQUIRE_THROWS(augmenter.finish_batch(donor));
    REQUIRE(augmenter.prepare_batch_consumer() != nullptr);
    REQUIRE(augmenter.finish_batch(donor) != nullptr);
    REQUIRE_THROWS(augmenter.finish_batch(donor));
    const auto pasted = augmenter.run(source, 127, 0, 0, cycle * 4 + 1);
    REQUIRE(augmenter.batch_plan().images[0].paste_donor_slot == 0);
    REQUIRE(augmenter.batch_plan().images[0].paste_masked);
    CHECK(augmenter.batch_plan().images[0].paste_sampling_identity == 0);
    CHECK(pasted.gt(0).any().item<bool>());
    (void)augmenter.prepare_batch_consumer();
    (void)augmenter.finish_batch(source);
    (void)augmenter.run(donor, 127, 0, 0, cycle * 4 + 2);
    select_original();
    (void)augmenter.prepare_batch_consumer();
    auto unavailable_support = donor;
    const data::ImageAnnotations missing{{&instance, 1}, {}};
    unavailable_support.annotation_views = &missing;
    REQUIRE_THROWS(augmenter.finish_batch(unavailable_support));
    REQUIRE_NOTHROW(augmenter.reconfigure(config));
    const auto recovered = augmenter.run(source, 127, 0, 0, cycle * 4 + 3);
    CHECK(augmenter.batch_plan().images[0].paste_donor_slot == -1);
    CHECK_FALSE(recovered.gt(0).any().item<bool>());
    (void)augmenter.prepare_batch_consumer();
    (void)augmenter.finish_batch(source);
  }
}

TEST_CASE("test_ema_tau_updates_continue_after_restore", "[model][rfdetr][training][ema]") {
  std::vector<torch::Tensor> parameters{torch::zeros({2}, torch::kFloat64)};
  constexpr double base_decay = 0.9;
  constexpr double tau = 3.0;
  rf::ModelEma ema(parameters, base_decay, tau);
  REQUIRE(ema.completed_updates() == 0);
  double expected = 0.0;
  const auto advance = [&](int64_t next) {
    parameters.front().fill_(static_cast<double>(next));
    const double decay = base_decay * (1.0 - std::exp(-static_cast<double>(next) / tau));
    expected = next == 1 ? 1.0 : decay * expected + (1.0 - decay) * static_cast<double>(next);
    ema.update();
    REQUIRE(ema.completed_updates() == next);
    REQUIRE(torch::allclose(ema.shadow_params().front(),
                            torch::full_like(parameters.front(), expected), 1e-12, 1e-12));
  };
  for (int64_t next = 1; next <= 3; ++next)
    advance(next);
  auto restored = rf::ModelEma::from_cpu_shadow(parameters, ema.shadow_params(), base_decay, tau,
                                                ema.completed_updates());
  REQUIRE(restored.completed_updates() == 3);
  REQUIRE(restored.shadow_params().front().data_ptr() != ema.shadow_params().front().data_ptr());
  for (int64_t next = 4; next <= 6; ++next) {
    advance(next);
    restored.update();
    REQUIRE(restored.completed_updates() == next);
    REQUIRE(torch::equal(restored.shadow_params().front(), ema.shadow_params().front()));
  }
  auto exhausted = rf::ModelEma::from_cpu_shadow(parameters, ema.shadow_params(), base_decay, tau,
                                                 std::numeric_limits<int64_t>::max() - 1);
  exhausted.update();
  const auto final_shadow = exhausted.shadow_params().front().clone();
  REQUIRE_THROWS(exhausted.update());
  REQUIRE(exhausted.completed_updates() == std::numeric_limits<int64_t>::max());
  REQUIRE(torch::equal(exhausted.shadow_params().front(), final_shadow));
}
}  // namespace

TEST_CASE("Fragmented physical image reduction matches the original contiguous perceptual sampler",
          "[rfdetr][training][dma_consumers][dma_inputs]") {
  const test::ScopedTempDir root("fragmented-perceptual");
  const data::testsupport::FixtureSpec fixture{.root_dir = root.path().string(),
                                               .width = 1024,
                                               .height = 1024,
                                               .num_images = 4,
                                               .background_images = 1,
                                               .pixel_evidence = true};
  data::testsupport::create_compiled_fixture(fixture, false);
  const auto original = data::CompiledDataset::open(data::testsupport::compiled_bin_path(fixture));
  const auto compare = [&](bool raw) {
    data::testsupport::PhysicalTargets targets(raw, root.path());
    const auto source =
        data::CompiledDataset::open(targets.publish(original.path(), root / "physical"));
    auto* pool = &data::testsupport::qualified_dma_pool(source);
    const auto stream = training_test_stream(pool->context().device());
    c10::cuda::CUDAStreamGuard guard(stream);
    auto reader = std::make_shared<data::CompiledSourceReader>(
        source, *pool, data::data_loading_options(data::SourceTransfer::DmaRequired));
    rf::test_support::AugmentationExecution execution(pool->context().device());
    auto config = perceptual_augmentation_config();
    const std::array<std::uint32_t, 1> indices{2};
    const auto pixels = std::make_shared<torch::Tensor>(
        torch::from_blob(const_cast<float*>(original.image_pixels(2)), {1, 3, 1024, 1024},
                         torch::kFloat32)
            .to(torch::kCUDA));
    const auto run = [&](bool direct) {
      rf::GpuAugmentationExecutor executor(config, 1, 1024, 1024, execution.context,
                                           execution.retirement);
      auto output = std::make_shared<torch::Tensor>(torch::empty_like(*pixels));
      const rf::GpuAugmentationBatchView view{
        .input = direct ? nullptr : pixels->data_ptr<float>(),
        .output = output->data_ptr<float>(),
        .image_indices = indices,
        .height = 1024,
        .width = 1024,
        .output_domain = rf::GpuAugmentationOutputDomain::UnitRgb,
        .input_custody =
            direct ? std::shared_ptr<const void>(reader) : std::shared_ptr<const void>(pixels),
        .output_custody = output,
        .input_capacity_bytes = pixels->nbytes(),
        .output_capacity_bytes = output->nbytes(),
        .ranges = direct ? reader.get() : nullptr};
      std::array<std::uint64_t, 1> keys{7};
      (void)executor.Run(view, keys, {}, {}, stream.stream());
      executor.Finish();
      return *output;
    };
    const auto expected = run(false);
    CHECK(torch::equal(expected, run(true)));
  };
  SECTION("authorized file") {
    compare(false);
  }
  SECTION("enrolled raw") {
    compare(true);
  }
}

TEST_CASE(
    "perceptual augmentation admits actual Torch suballocations and rejects logical overreads",
    "[model][rfdetr][training][augmentation][perceptual][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; Torch resampling custody unexecuted");
  const auto stream = training_test_stream();
  c10::cuda::CUDAStreamGuard stream_guard(stream);
  rf::test_support::AugmentationExecution execution;

  struct TensorImages final {
    mmltk::frameworks::gpu::DeviceContext context;
    c10::cuda::CUDAStream stream;
    torch::Tensor input, output;
  };

  auto images = std::make_shared<TensorImages>(
      TensorImages{execution.context, stream,
                   torch::full({20, 3, 9, 9}, .25F, torch::TensorOptions().device(torch::kCUDA)),
                   torch::full({20, 3, 9, 9}, -.75F, torch::TensorOptions().device(torch::kCUDA))});
  auto config = perceptual_augmentation_config();
  rf::GpuAugmentationExecutor executor(config, 20, 9, 9, execution.context, execution.retirement);
  std::array<std::uint32_t, 20> indices{};
  std::array<std::uint64_t, 20> keys{};
  for (std::size_t i = 0; i != keys.size(); ++i)
    keys[i] = i + 1;
  rf::GpuAugmentationBatchView batch{
    .input = images->input.data_ptr<float>(),
    .output = images->output.data_ptr<float>(),
    .image_indices = indices,
    .height = 9,
    .width = 9,
    .output_domain = rf::GpuAugmentationOutputDomain::UnitRgb,
    .input_custody = images,
    .output_custody = images,
    .input_capacity_bytes = static_cast<std::size_t>(images->input.numel()) * sizeof(float) - 1,
    .output_capacity_bytes = static_cast<std::size_t>(images->output.numel()) * sizeof(float)};
  REQUIRE_THROWS(executor.Run(batch, keys, {}, {}, stream.stream()));
  CHECK(images->output.eq(-.75F).all().item<bool>());
  ++batch.input_capacity_bytes;
  (void)executor.Run(batch, keys, {}, {}, stream.stream());
  std::weak_ptr<TensorImages> weak = images;
  batch.input_custody.reset();
  batch.output_custody.reset();
  images.reset();
  REQUIRE_FALSE(weak.expired());
  executor.Finish();
  CHECK(weak.expired());
}

TEST_CASE(
    "training cache failed settlement retains tensors stream and source and refuses another batch",
    "[model][rfdetr][augmentation][cuda][custody]") {
  const auto guard = training_stream_or_skip("CUDA unavailable; cache settlement case unexecuted");
  rf::test_support::AugmentationExecution execution;
  const auto config = rf::test_support::isolated_augmentation_config(1.F);
  for (int failure_path = 0; failure_path < 3; ++failure_path) {
    std::weak_ptr<const void> retained, retained_source;
    {
      rf::GpuBatchAugmenter owner(config, 1, 4, 4, execution.context);
      retained = Access::Custody(owner);
      auto pixels = std::make_shared<torch::Tensor>(
          torch::full({1, 3, 4, 4}, .25F, torch::TensorOptions().device(torch::kCUDA)));
      retained_source = pixels;
      std::array<std::uint32_t, 1> indices{0};
      data::Batch batch{.num_images = 1,
                        .device_images = pixels->data_ptr<float>(),
                        .image_indices = indices.data(),
                        .image_custody = pixels,
                        .image_capacity_bytes = 48U * sizeof(float)};
      if (failure_path == 0) {
        Access::FailCacheWait(owner);
        REQUIRE_THROWS(owner.reconfigure(config));
      } else {
        (void)owner.run(batch, 1, 0, 0, 0);
        (void)owner.prepare_batch_consumer();
        if (failure_path == 1) {
          owner.batch_plan().images[0].cache_source_ordinal = 0;
          Access::FailCacheWait(owner);
          REQUIRE_THROWS_WITH(owner.finish_batch(batch),
                              "donor cache replacement requires source labels and identities");
        } else {
          (void)owner.finish_batch(batch);
          (void)owner.run(batch, 1, 0, 0, 1);
          (void)owner.prepare_batch_consumer();
          Access::FailUploadWait(owner);
          REQUIRE_THROWS(owner.finish_batch(batch));
        }
      }
      CHECK(Access::Fact(owner).terminal);
      CHECK(Access::Fact(owner).first_failure == cudaErrorLaunchFailure);
      REQUIRE_THROWS(owner.run({}, 1, 0, 0, 0));
      REQUIRE_THROWS(owner.reconfigure(config));
      REQUIRE_THROWS(owner.finish_batch({}));
      REQUIRE_THROWS(owner.prepare_batch_consumer());
      REQUIRE_THROWS(owner.batch_plan());
      REQUIRE_THROWS(owner.enabled());
      pixels.reset();
      CHECK_FALSE(retained.expired());
      if (failure_path != 0)
        CHECK_FALSE(retained_source.expired());
    }
    CHECK_FALSE(retained.expired());
    if (failure_path != 0)
      CHECK_FALSE(retained_source.expired());
  }
}

TEST_CASE("checkpoint capability rejects unknown and damaged archive containers",
          "[rfdetr][training_supervision]") {
  test::ScopedTempDir root{"checkpoint-container-capability"};
  const auto path = root / "weights.pth";
  std::ofstream(path, std::ios::binary) << "not weights";
  REQUIRE_THROWS(rf::inspect_training_checkpoint(path));
  std::ofstream(path, std::ios::binary) << "PK\003\004damaged";
  REQUIRE_THROWS(rf::inspect_training_checkpoint(path));
}

namespace {
void require_single_foreground_target(const rf::PreparedTargets& targets, std::int64_t label) {
  REQUIRE(targets.counts == std::vector<std::int64_t>{1});
  CHECK(targets.all_labels.cpu().item<std::int64_t>() == label);
}
}  // namespace

TEST_CASE("training excludes crowds and retains continuous targets with known empty masks",
          "[rfdetr][training_supervision][cuda]") {
  const auto stream_guard = training_stream_or_skip("CUDA device unavailable");
  using namespace mmltk::backend::data;
  const std::array indices{std::uint32_t{0}};
  std::array labels{
    PackedInstance{.class_id = 0,
                   .flags = kAnnotationCrowd,
                   .bbox_x1 = 0,
                   .bbox_y1 = 0,
                   .bbox_x2 = 8,
                   .bbox_y2 = 8,
                   .mask_rle_offset = 0,
                   .mask_rle_pairs = 0},
    PackedInstance{.class_id = 1,
                   .flags = kAnnotationMask,
                   .bbox_x1 = 1.25F,
                   .bbox_y1 = 2.5F,
                   .bbox_x2 = 6.25F,
                   .bbox_y2 = 7.5F,
                   .mask_rle_offset = 0,
                   .mask_rle_pairs = 0},
  };
  const std::array entries{ImageAnnotations{labels, {}}};
  const Batch batch{
    .num_images = 1, .annotation_views = entries.data(), .image_indices = indices.data()};
  rf::TargetScratch scratch(1);
  for (const bool flipped : {false, true}) {
    rf::AugmentationBatchPlan plan;
    plan.active_size = 1;
    plan.images.resize(1);
    plan.transforms_geometry = flipped;
    if (flipped) {
      rf::test_support::set_horizontal_flip_geometry(plan.images[0]);
    }
    // CLEANUP-IGNORE: The shared builder and caller-scoped lease prepare independently mutated foreground and all-crowd batches; their outcome assertions differ.
    auto targets = rf::build_targets(batch, 8, 8, true, true, 0, scratch, "train", 8,
                                     rf::TrainingSupervisionConfig{}, 2, &plan);
    // CLEANUP-IGNORE: Each target set retains its own consumer lease through distinct assertions; target construction and lease handoff already have canonical owners.
    rf::TargetConsumerLease lease(scratch, targets, 0);
    lease.handoff();
    require_single_foreground_target(targets, 1);
    CHECK(targets.all_iscrowd.cpu().item<std::int64_t>() == 0);
    // CLEANUP-IGNORE: The CPU tensor must outlive its borrowed accessor; each block inspects a different independent numeric box oracle.
    const auto values = targets.all_boxes.cpu();
    const auto boxes = values.accessor<float, 2>();
    CHECK(boxes[0][0] == (flipped ? 4.25F : 3.75F) / 8);
    CHECK(boxes[0][1] == 5.F / 8);
    CHECK(boxes[0][2] == 5.F / 8);
    CHECK(boxes[0][3] == 5.F / 8);
    REQUIRE(targets.packed_masks);
    CHECK(targets.packed_masks->bits.cpu().sum().item<std::int64_t>() == 0);
    CHECK(targets.all_area.cpu().item<float>() == 0.0F);
    CHECK(plan.images[0].cache_source_ordinal == 1);
    CHECK(plan.images[0].cache_source.area == 0.0F);
    CHECK(plan.images[0].cache_source.has_mask);
    CHECK(plan.images[0].cache_source.sampling_identity == 1);
  }
  labels[1].flags = kAnnotationCrowd;
  rf::AugmentationBatchPlan plan;
  plan.active_size = 1;
  plan.images.resize(1);
  auto empty = rf::build_targets(batch, 8, 8, true, true, 0, scratch, "train", 8,
                                 rf::TrainingSupervisionConfig{}, 2, &plan);
  rf::TargetConsumerLease lease(scratch, empty, 0);
  lease.handoff();
  CHECK(empty.counts == std::vector<std::int64_t>{0});
  CHECK(plan.images[0].cache_source_ordinal == -1);
  labels[1].flags = 0;
  CHECK_THROWS_AS(rf::build_targets(batch, 8, 8, true, true, 0, scratch, "train", 8,
                                    rf::TrainingSupervisionConfig{}, 2),
                  std::runtime_error);
}

TEST_CASE("Production Match-Free masks retain AMP accumulation gradients and current state",
          "[rfdetr][training_supervision][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; segmentation training remains unverified");
  ml::testsupport::FullMatrixPrecision precision;
  rf::testsupport::MatcherExecutionFixture fixture;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &fixture.workspace);
  // CLEANUP-IGNORE: Tensor options are explicit numeric inputs to distinct AMP and compiled-training oracles.
  const auto floats = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat32);
  const auto integers = floats.dtype(torch::kInt64);
  for (const int mode : {0, 1, 2, 3, 4})
    for (const bool dn : {false, true})
      for (const auto dtype : {torch::kFloat32, torch::kFloat16, torch::kBFloat16}) {
        torch::manual_seed(910);
        CAPTURE(mode, dn, dtype);
        auto config = tiny_native_training_config();
        config.task = (mode != 0) ? rf::ModelTask::Segmentation : rf::ModelTask::Detection;
        config.mask_ce_loss_coef = mode == 2 || mode == 4 ? 1.7 : 0.0;
        config.mask_dice_loss_coef = mode == 3 || mode == 4 ? 2.3 : 0.0;
        config.training_supervision.assignment = rf::TrainAssignmentKind::MatchFree;
        // CLEANUP-IGNORE: AMP and compiled-training scenarios explicitly configure their independent denoising inputs and model owners.
        config.training_supervision.denoising.enabled = dn;
        config.training_supervision.denoising.groups = 2;
        rf::NativeRfDetrModel model(config, rf::testsupport::synthetic_training_layout(2));
        model.initialize_training_supervision(910);
        rf::testsupport::configure_cuda_training_model(model);
        model.configure_supervision_timing({torch::Device(torch::kCUDA), 2, false});
        model.optimize_for_inference(
            2, true,
            mode == 1 || mode == 4 ? rf::CompilationMode::kSelective : rf::CompilationMode::kNone);
        rf::PreparedTargets targets;
        targets.batch_size = 2;
        targets.all_boxes = torch::tensor({{0.5F, 0.5F, 0.4F, 0.4F},
                                           {0.5F, 0.5F, 0.4F, 0.4F},
                                           {0.2F, 0.3F, 0.1F, 0.2F},
                                           {0.7F, 0.6F, 0.2F, 0.1F}},
                                          floats);
        targets.all_labels = torch::tensor({0, 0, 1, 1}, integers);
        targets.counts = {4, 0};
        targets.offsets = {0, 4};
        targets.resolved_query_count = 3;
        targets.target_counts = torch::tensor({4, 0}, integers);
        targets.target_offsets = torch::tensor({0, 4}, integers);
        targets.packed_masks = rf::PackedTargetMasks{
          torch::tensor({{int64_t{0x3333}}, {int64_t{0xcccc}}, {int64_t{0xffff}}, {int64_t{0}}},
                        integers),
          4, 4};
        const auto image = torch::rand({2, 3, 64, 64}, floats);
        const rf::TrainingStep step(2, 1.0, dtype != torch::kFloat32, dtype);
        std::array<rf::TrainingLoss, 2> retained;
        std::array<std::vector<torch::Tensor>, 2> dn_mask_queries;
        for (std::size_t micro = 0; micro < retained.size(); ++micro)
          step.forward([&] {
            auto outputs = dn ? model.forward_with_denoising(
                                    rf::nested_tensor_from_tensor_list({image[0], image[1]}),
                                    targets, {910, 0, 0, micro})
                              : model.forward_for_match_free(
                                    rf::nested_tensor_from_tensor_list({image[0], image[1]}));
            REQUIRE(outputs.main.sparse_pred_masks.has_value() == config.has_masks());
            REQUIRE(outputs.aux_outputs.front().sparse_pred_masks.has_value() ==
                    config.has_masks());
            REQUIRE(outputs.enc_outputs->sparse_pred_masks.has_value() == config.has_masks());
            if (dn && config.has_masks()) {
              REQUIRE(outputs.denoising->main.sparse_pred_masks.has_value());
              REQUIRE(outputs.denoising->aux_outputs.front().sparse_pred_masks.has_value());
              dn_mask_queries[micro] = {
                outputs.denoising->main.sparse_pred_masks->query_features,
                outputs.denoising->aux_outputs.front().sparse_pred_masks->query_features};
              for (auto& query : dn_mask_queries[micro])
                query.retain_grad();
            }
            retained[micro] =
                model.supervision_loss(outputs, targets, {torch::tensor(4.F, floats)}, true);
            REQUIRE(torch::isfinite(retained[micro].total).item<bool>());
            REQUIRE((retained[micro].mask_ce.item<float>() > 0.F) ==
                    (config.mask_ce_loss_coef != 0));
            REQUIRE((retained[micro].mask_dice.item<float>() > 0.F) ==
                    (config.mask_dice_loss_coef != 0));
            REQUIRE(torch::allclose(retained[micro].total,
                                    retained[micro].classification + retained[micro].box +
                                        retained[micro].giou + retained[micro].mask_ce +
                                        retained[micro].mask_dice,
                                    1e-5, 1e-5));
          });
        for (const auto& loss : retained)
          step.backward(loss.total);
        for (const auto& layer_queries : dn_mask_queries)
          for (const auto& query : layer_queries) {
            ml::testsupport::require_finite_gradient(query);
            REQUIRE(query.grad()[1].count_nonzero().item<int64_t>() == 0);
            REQUIRE((query.grad()[0].abs().sum().item<float>() > 0.0F) == (mode >= 2));
          }
        auto parameters = model.named_parameters(true);
        auto optimizer_request = gradient_update_request();
        auto built = rf::build_optimizer(model.named_optimizer_parameters(), optimizer_request);
        ParameterValues before_update;
        const auto is_mask_parameter = [](std::string_view name) {
          return name.starts_with("segmentation_head.") ||
                 name == "training_supervision.mask_projection.weight";
        };
        for (const auto name :
             {"segmentation_head.bias", "segmentation_head.spatial_features_proj.weight",
              "segmentation_head.query_features_proj.weight",
              "training_supervision.mask_projection.weight",
              "training_supervision.ground_truth_mlp.linear1.weight", "class_embed.weight",
              "bbox_embed.layers.2.weight"}) {
          const bool mask_parameter = is_mask_parameter(name);
          if (!config.has_masks() && mask_parameter)
            continue;
          before_update.emplace(name, capture_update_parameter(parameters, built.optimizer, name,
                                                               !mask_parameter || mode >= 2));
        }
        check_parameter_update(
            built.optimizer, parameters, before_update,
            [&](std::string_view name) { return !is_mask_parameter(name) || mode >= 2; });
        const auto timing = model.harvest_supervision_timing();
        REQUIRE(timing.completed_leases == 0);
        REQUIRE(timing.outstanding_leases == 0);
        auto state = rf::testsupport::clone_normalized_model_state(model);
        rf::NativeRfDetrModel resumed(config, rf::testsupport::synthetic_training_layout(2));
        resumed.initialize_training_supervision(911);
        resumed.to(torch::Device(torch::kCUDA));
        auto candidate =
            resumed.stage_normalized_state(state, rf::detail::NormalizedModelStateAdmission::Exact);
        resumed.commit_normalized_state(std::move(candidate));
        const auto restored = resumed.named_parameters(true);
        const auto state_parameter = config.has_masks()
                                         ? "training_supervision.mask_projection.weight"
                                         : "training_supervision.ground_truth_mlp.linear1.weight";
        REQUIRE(torch::equal(*restored.find(state_parameter), *parameters.find(state_parameter)));
        if (dn && mode == 4) {
          resumed.train(true);
          resumed.set_force_pytorch_deformable_attn(true);
          resumed.optimize_for_inference(2, true, rf::CompilationMode::kSelective);
          step.forward([&] {
            const auto batch = rf::nested_tensor_from_tensor_list({image[0], image[1]});
            const auto random = at::cuda::detail::getDefaultCUDAGenerator().get_state();
            const auto continued = model.forward_with_denoising(batch, targets, {910, 1, 0, 0});
            const auto continued_loss =
                model.supervision_loss(continued, targets, {torch::tensor(4.F, floats)}, true);
            const auto after_continued = at::cuda::detail::getDefaultCUDAGenerator().get_state();
            auto generator = at::cuda::detail::getDefaultCUDAGenerator();
            generator.set_state(random);
            const auto restored_output =
                resumed.forward_with_denoising(batch, targets, {910, 1, 0, 0});
            const auto restored_loss = resumed.supervision_loss(restored_output, targets,
                                                                {torch::tensor(4.F, floats)}, true);
            REQUIRE(torch::equal(after_continued, generator.get_state()));
            REQUIRE(continued.denoising->mask_sampling_seed ==
                    restored_output.denoising->mask_sampling_seed);
            REQUIRE(
                torch::equal(continued.denoising->main.sparse_pred_masks->query_features,
                             restored_output.denoising->main.sparse_pred_masks->query_features));
            CAPTURE(mode, dtype, continued_loss.total, restored_loss.total);
            if (dtype == torch::kFloat32)
              REQUIRE(torch::equal(continued_loss.total, restored_loss.total));
            else {
              // A resumed model records its first real forward; the incumbent already
              // uses optimized AMP kernels. State and RNG are exact, arithmetic is not.
              const double tolerance = dtype == torch::kBFloat16 ? 0.02 : 0.004;
              REQUIRE(torch::allclose(continued_loss.total, restored_loss.total, tolerance,
                                      tolerance * 0.1));
            }
          });
        }
      }
}

TEST_CASE("Production Hungarian DN masks preserve stock draws and accumulated training updates",
          "[rfdetr][training_supervision][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; Hungarian DN mask training remains unverified");
  // CLEANUP-IGNORE: Precision, matcher and runtime owners are shared fixtures with independent lifetimes for different numerical training oracles.
  ml::testsupport::FullMatrixPrecision precision;
  rf::testsupport::MatcherExecutionFixture fixture;
  auto& workspace = fixture.workspace;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &workspace);
  const auto options = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat32);
  for (const auto dtype : {torch::kFloat32, torch::kFloat16, torch::kBFloat16}) {
    torch::manual_seed(815);
    const double tolerance = dtype == torch::kBFloat16 ? 0.03 : 0.002;
    auto config = tiny_native_training_config();
    config.task = rf::ModelTask::Segmentation;
    config.training_supervision.denoising.enabled = true;
    config.training_supervision.denoising.groups = 2;
    rf::NativeRfDetrModel active(config, rf::testsupport::synthetic_training_layout(2));
    active.initialize_training_supervision(815);
    rf::testsupport::configure_cuda_training_model(active);
    auto stock_config = config;
    stock_config.training_supervision = {};
    rf::NativeRfDetrModel stock(stock_config, rf::testsupport::synthetic_training_layout(2));
    std::vector<rf::NormalizedModelStateEntry> state;
    for (const auto& entry : rf::testsupport::clone_normalized_model_state(active))
      if (!entry.name.starts_with("training_supervision."))
        state.push_back(entry);
    static_cast<void>(stock.load_normalized_state(state, true));
    rf::testsupport::configure_cuda_training_model(stock);
    auto detection = training_detection_fixture(config);
    rf::PreparedTargets targets;
    targets.all_boxes = torch::tensor({{0.3F, 0.3F, 0.2F, 0.2F},
                                       {0.7F, 0.6F, 0.2F, 0.3F},
                                       {0.2F, 0.7F, 0.1F, 0.2F},
                                       {0.5F, 0.4F, 0.3F, 0.1F}},
                                      options);
    targets.all_labels = torch::tensor({0, 1, 0, 1}, options.dtype(torch::kInt64));
    targets.counts = {4, 0};
    targets.offsets = {0, 4};
    targets.target_counts = torch::tensor(targets.counts, options.dtype(torch::kInt64));
    targets.target_offsets = torch::tensor(targets.offsets, options.dtype(torch::kInt64));
    targets.batch_size = 2;
    targets.packed_masks = rf::PackedTargetMasks{
      torch::tensor({{int64_t{0x3333}}, {int64_t{0xcccc}}, {int64_t{0xffff}}, {int64_t{0}}},
                    options.dtype(torch::kInt64)),
      4, 4};
    const auto image = torch::rand({2, 3, 64, 64}, options);
    const rf::TrainingStep step(2, 1.0, dtype != torch::kFloat32, dtype);
    std::array<rf::ModelOutputs, 2> outputs;
    std::array<torch::Tensor, 2> losses;
    for (size_t micro = 0; micro < outputs.size(); ++micro)
      step.forward([&] {
        const auto batch = rf::nested_tensor_from_tensor_list({image[0], image[1]});
        auto model_generator = at::cuda::detail::getDefaultCUDAGenerator();
        const auto model_random = model_generator.get_state();
        outputs[micro] = active.forward_with_denoising(batch, targets, {815, 3, 0, micro});
        model_generator.set_state(model_random);
        const auto ordinary = stock.forward(batch, true);
        CAPTURE(dtype, micro);
        REQUIRE_FALSE(ordinary.denoising);
        const auto check_ordinary = [&](const rf::OutputLayer& actual,
                                        const rf::OutputLayer& expected) {
          CHECK(torch::allclose(actual.pred_logits, expected.pred_logits, tolerance, tolerance));
          CHECK(torch::allclose(actual.pred_boxes, expected.pred_boxes, tolerance, tolerance));
          REQUIRE(actual.sparse_pred_masks.has_value() == expected.sparse_pred_masks.has_value());
          if (actual.sparse_pred_masks)
            CHECK(torch::allclose(actual.sparse_pred_masks->query_features,
                                  expected.sparse_pred_masks->query_features, tolerance,
                                  tolerance));
        };
        check_ordinary(outputs[micro].main, ordinary.main);
        REQUIRE(outputs[micro].aux_outputs.size() == ordinary.aux_outputs.size());
        for (size_t layer = 0; layer < ordinary.aux_outputs.size(); ++layer)
          check_ordinary(outputs[micro].aux_outputs[layer], ordinary.aux_outputs[layer]);
        REQUIRE(outputs[micro].enc_outputs.has_value() == ordinary.enc_outputs.has_value());
        if (ordinary.enc_outputs)
          check_ordinary(*outputs[micro].enc_outputs, *ordinary.enc_outputs);
        const auto rng = at::cuda::detail::getDefaultCUDAGenerator().get_state();
        const auto routed = rf::compute_routed_training_loss(
            active, rf::TrainingSupervisionRoute::HungarianDenoising, outputs[micro], targets,
            {torch::tensor(4.F, options)}, detection);
        const auto after_dn = at::cuda::detail::getDefaultCUDAGenerator().get_state();
        auto generator = at::cuda::detail::getDefaultCUDAGenerator();
        generator.set_state(rng);
        // Routing must preserve the stock criterion exactly on identical predictions.
        // Separately rounded AMP forwards can change discrete assignments or metrics;
        // the model comparison above checks that distinct numerical boundary.
        auto stock_outputs = outputs[micro];
        stock_outputs.denoising.reset();
        const auto stock_loss = rf::compute_routed_training_loss(
            stock, rf::TrainingSupervisionRoute::Hungarian, stock_outputs, targets,
            {torch::tensor(4.F, options)}, detection);
        REQUIRE(torch::equal(after_dn, at::cuda::detail::getDefaultCUDAGenerator().get_state()));
        routed.ordinary_terms.for_each([&](rf::CriterionKey key, const torch::Tensor& value) {
          CAPTURE(rf::criterion_external_name(key), value, stock_loss.ordinary_terms.at(key));
          CHECK(torch::equal(value, stock_loss.ordinary_terms.at(key)));
        });
        REQUIRE(routed.total.item<float>() > stock_loss.total.item<float>());
        outputs[micro].denoising->main.sparse_pred_masks->query_features.retain_grad();
        outputs[micro]
            .denoising->aux_outputs.front()
            .sparse_pred_masks->query_features.retain_grad();
        losses[micro] = routed.total;
      });
    // K=2 uses the production K-squared scale after leaving forward autocast.
    for (const auto& loss : losses)
      step.backward(loss);
    for (const auto& output : outputs) {
      for (const auto* layer : {&output.denoising->main, &output.denoising->aux_outputs.front()}) {
        const auto gradient = layer->sparse_pred_masks->query_features.grad();
        REQUIRE(gradient.defined());
        REQUIRE(torch::isfinite(gradient).all().item<bool>());
        REQUIRE(gradient[0].abs().sum().item<float>() > 0.0F);
        REQUIRE(gradient[1].count_nonzero().item<int64_t>() == 0);
      }
    }
    const auto parameters = active.named_parameters(true);
    auto optimizer_request = gradient_update_request();
    auto built = rf::build_optimizer(active.named_optimizer_parameters(), optimizer_request);
    ParameterValues before_update;
    for (const auto name :
         {"segmentation_head.bias", "segmentation_head.spatial_features_proj.weight",
          "segmentation_head.query_features_proj.weight",
          "training_supervision.denoising_label_embedding.weight", "class_embed.weight",
          "bbox_embed.layers.2.weight"}) {
      before_update.emplace(name,
                            capture_update_parameter(parameters, built.optimizer, name, true));
    }
    check_parameter_update(built.optimizer, parameters, before_update,
                           [](std::string_view) { return true; });
  }
}

TEST_CASE("Native compiled training retains routed objectives gradients optimizer updates and RNG",
          "[rfdetr][training_supervision][compilation][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; compiled production training remains unverified");
  // Match the production runtime's matrix and convolution precision. Otherwise
  // this standalone fixture inherits cuDNN TF32 and test-order-dependent RNG.
  // CLEANUP-IGNORE: Precision, matcher and runtime owners are shared fixtures with independent lifetimes for different numerical training oracles.
  ml::testsupport::FullMatrixPrecision precision;
  rf::testsupport::MatcherExecutionFixture fixture;
  auto& workspace = fixture.workspace;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &workspace);
  // CLEANUP-IGNORE: Tensor options are explicit numeric inputs to distinct AMP and compiled-training oracles.
  const auto floats = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat32);
  const auto integers = floats.dtype(torch::kInt64);
  for (const bool reference_attention : {true, false})
    for (const auto compilation :
         {rf::CompilationMode::kSelective, rf::CompilationMode::kFullTrace})
      for (const bool segmentation : {false, true})
        for (const bool match_free : {false, true})
          for (const bool denoising : {false, true})
            for (const auto dtype : {torch::kFloat32, torch::kFloat16, torch::kBFloat16}) {
              if (compilation == rf::CompilationMode::kFullTrace &&
                  (reference_attention || match_free || denoising))
                continue;
              if (dtype == torch::kBFloat16 && at::cuda::getCurrentDeviceProperties()->major < 8)
                continue;
              CAPTURE(segmentation, match_free, denoising, dtype, reference_attention, compilation);
              torch::manual_seed(937);
              auto config = tiny_native_training_config();
              config.task = (segmentation) ? rf::ModelTask::Segmentation : rf::ModelTask::Detection;
              config.training_supervision.assignment = match_free
                                                           ? rf::TrainAssignmentKind::MatchFree
                                                           : rf::TrainAssignmentKind::Hungarian;
              // CLEANUP-IGNORE: AMP and compiled-training scenarios explicitly configure their independent denoising inputs and model owners.
              config.training_supervision.denoising.enabled = denoising;
              config.training_supervision.denoising.groups = 2;
              rf::NativeRfDetrModel eager(config, rf::testsupport::synthetic_training_layout(2));
              rf::NativeRfDetrModel selective(config,
                                              rf::testsupport::synthetic_training_layout(2));
              eager.initialize_training_supervision(937);
              selective.initialize_training_supervision(937);
              static_cast<void>(selective.load_normalized_state(
                  rf::testsupport::clone_normalized_model_state(eager), true));
              for (auto* model : {&eager, &selective}) {
                model->to(torch::Device(torch::kCUDA));
                model->train(true);
                model->set_force_pytorch_deformable_attn(reference_attention);
              }
              selective.optimize_for_inference(2, true, compilation);
              // Preparation precedes freeze exactly as in production; recording must observe
              // the final parameter policy, rather than a speculative dummy execution.
              const bool frozen_encoder = !denoising;
              if (frozen_encoder)
                for (auto* model : {&eager, &selective})
                  for (auto& item : model->named_parameters(true))
                    if (item.key().starts_with("backbone.0.encoder."))
                      item.value().set_requires_grad(false);
              auto detection = training_detection_fixture(config);
              rf::PreparedTargets targets;
              targets.all_boxes =
                  torch::tensor({{0.3F, 0.3F, 0.2F, 0.2F}, {0.7F, 0.6F, 0.2F, 0.3F}}, floats);
              targets.all_labels = torch::tensor({0, 1}, integers);
              targets.counts = {2, 0};
              targets.offsets = {0, 2};
              targets.resolved_query_count = 3;
              targets.target_counts = torch::tensor(targets.counts, integers);
              targets.target_offsets = torch::tensor(targets.offsets, integers);
              targets.batch_size = 2;
              if (segmentation)
                targets.packed_masks = rf::PackedTargetMasks{
                  torch::tensor({{int64_t{0x3333}}, {int64_t{0xcccc}}}, integers), 4, 4};
              auto input = torch::rand({2, 3, 64, 64}, floats).set_requires_grad(true);
              auto compiled_input = input.detach().clone().set_requires_grad(true);
              // CLEANUP-IGNORE: Independent eager and compiled optimizers must keep separate model parameters and state for numerical parity oracles.
              auto optimizer_request = gradient_update_request(1e-4);
              auto eager_optimizer =
                  rf::build_optimizer(eager.named_optimizer_parameters(), optimizer_request);
              auto selective_optimizer =
                  rf::build_optimizer(selective.named_optimizer_parameters(), optimizer_request);
              // Four accumulated microbatches cover recording, initial executor reuse and
              // the later optimized executor path where the installed payload supports it.
              // K includes accumulation and lanes; the production owner applies both divisions.
              const rf::TrainingStep step(2 * 2, 1.0, dtype != torch::kFloat32, dtype);
              std::array<torch::Tensor, 4> eager_losses, selective_losses;
              const auto route = match_free
                                     ? (denoising ? rf::TrainingSupervisionRoute::MatchFreeDenoising
                                                  : rf::TrainingSupervisionRoute::MatchFree)
                                     : (denoising ? rf::TrainingSupervisionRoute::HungarianDenoising
                                                  : rf::TrainingSupervisionRoute::Hungarian);
              for (size_t micro = 0; micro < eager_losses.size(); ++micro)
                step.forward([&] {
                  CAPTURE(micro);
                  const auto forward = [&](rf::NativeRfDetrModel& model,
                                           const torch::Tensor& images) {
                    const auto perturbed = images + static_cast<double>(micro) * .015;
                    const auto batch =
                        rf::nested_tensor_from_tensor_list({perturbed[0], perturbed[1]});
                    if (denoising)
                      return model.forward_with_denoising(batch, targets, {937, 0, 0, micro});
                    return match_free ? model.forward_for_match_free(batch)
                                      : model.forward(batch, segmentation);
                  };
                  auto generator = at::cuda::detail::getDefaultCUDAGenerator();
                  const auto state = generator.get_state();
                  const auto ordinary = forward(eager, input);
                  const auto after_forward = generator.get_state();
                  const auto eager_loss = rf::compute_routed_training_loss(
                      eager, route, ordinary, targets, {torch::tensor(2.F, floats)}, detection);
                  eager_losses[micro] = eager_loss.total;
                  const auto after = generator.get_state();
                  generator.set_state(state);
                  const auto compiled = forward(selective, compiled_input);
                  CAPTURE(torch::equal(after_forward, generator.get_state()));
                  const auto selective_loss = rf::compute_routed_training_loss(
                      selective, route, compiled, targets, {torch::tensor(2.F, floats)}, detection);
                  selective_losses[micro] = selective_loss.total;
                  REQUIRE(torch::equal(after, generator.get_state()));
                  rf::DetectionStatisticsPacket::visit([&]<auto Member, std::size_t Index>() {
                    const auto& eager_statistic = eager_loss.statistics[Index];
                    const auto& selective_statistic = selective_loss.statistics[Index];
                    REQUIRE(eager_statistic.defined() == !match_free);
                    REQUIRE(selective_statistic.defined() == !match_free);
                    if (!match_free) {
                      REQUIRE_FALSE(eager_statistic.requires_grad());
                      REQUIRE_FALSE(selective_statistic.requires_grad());
                    }
                  });
                  CHECK(torch::allclose(ordinary.main.pred_logits, compiled.main.pred_logits, 4e-3,
                                        4e-3));
                  CHECK(torch::allclose(ordinary.main.pred_boxes, compiled.main.pred_boxes, 4e-3,
                                        4e-3));
                  CHECK(torch::allclose(eager_losses[micro], selective_losses[micro], 4e-3, 4e-3));
                  if (segmentation) {
                    const auto& expected_spatial =
                        ordinary.main.sparse_pred_masks->spatial_features;
                    const auto& actual_spatial = compiled.main.sparse_pred_masks->spatial_features;
                    CAPTURE((expected_spatial - actual_spatial).abs().max().item<double>(),
                            expected_spatial.abs().max().item<double>());
                    // The mask-block oracle independently admits BF16 kernel contraction
                    // rounding. Keep the same bound for its composed spatial features.
                    const double spatial_tolerance = dtype == torch::kBFloat16 ? 0.02 : 4e-3;
                    CHECK(torch::allclose(expected_spatial, actual_spatial, spatial_tolerance,
                                          spatial_tolerance));
                    CHECK(torch::allclose(ordinary.main.sparse_pred_masks->query_features,
                                          compiled.main.sparse_pred_masks->query_features, 4e-3,
                                          4e-3));
                    if (denoising) {
                      REQUIRE(compiled.main.sparse_pred_masks->spatial_features.is_same(
                          compiled.denoising->main.sparse_pred_masks->spatial_features));
                      REQUIRE(compiled.main.sparse_pred_masks->bias.is_same(
                          compiled.denoising->main.sparse_pred_masks->bias));
                      REQUIRE(compiled.main.sparse_pred_masks->query_features.storage()
                                  .unsafeGetStorageImpl() ==
                              compiled.denoising->main.sparse_pred_masks->query_features.storage()
                                  .unsafeGetStorageImpl());
                    }
                  }
                });
              for (size_t micro = 0; micro < eager_losses.size(); ++micro) {
                step.backward(eager_losses[micro]);
                step.backward(selective_losses[micro]);
              }
              const auto check_gradient = [dtype](const torch::Tensor& expected,
                                                  const torch::Tensor& actual) {
                if (dtype == torch::kFloat32) {
                  CHECK(torch::allclose(expected, actual, 1e-2, 4e-3));
                  return;
                }
                // Individual near-zero derivatives reflect cancellation. Bound both the
                // complete AMP gradient error and its worst element against the tensor's
                // scale; the independent primitive/criterion fixtures keep elementwise
                // upstream equation checks with fixed samples.
                const auto difference = actual - expected;
                const double error_norm = difference.norm().item<double>();
                const double expected_norm = expected.norm().item<double>();
                const double maximum_error = difference.abs().max().item<double>();
                const double expected_maximum = expected.abs().max().item<double>();
                constexpr double relative = 0.02;
                CAPTURE(error_norm, expected_norm, maximum_error, expected_maximum, relative);
                REQUIRE(std::isfinite(error_norm));
                REQUIRE(std::isfinite(expected_norm));
                CHECK(error_norm <= relative * expected_norm + 4e-3);
                CHECK(maximum_error <= relative * expected_maximum + 4e-3);
              };
              check_gradient(input.grad(), compiled_input.grad());
              const auto compiled_parameters = selective.named_parameters(true);
              for (const auto& item : eager.named_parameters(true)) {
                CAPTURE(item.key());
                const auto& other = compiled_parameters[item.key()];
                REQUIRE(item.value().grad().defined() == other.grad().defined());
                if (item.value().grad().defined())
                  check_gradient(item.value().grad(), other.grad());
              }
              const auto before =
                  eager.named_parameters(true)["class_embed.weight"].detach().clone();
              eager_optimizer.optimizer.step();
              selective_optimizer.optimizer.step();
              REQUIRE_FALSE(
                  torch::equal(before, eager.named_parameters(true)["class_embed.weight"]));
              for (const auto& item : eager.named_parameters(true))
                CHECK(torch::allclose(item.value(), compiled_parameters[item.key()], 1e-3, 3e-4));
              // Current-format state copies must remain live in already-recorded regions.
              selective.commit_normalized_state(selective.stage_normalized_state(
                  rf::testsupport::clone_normalized_model_state(eager),
                  rf::detail::NormalizedModelStateAdmission::Exact));
              step.forward([&] {
                const auto expected = eager.forward({input, {}}, segmentation);
                const auto actual = selective.forward({compiled_input, {}}, segmentation);
                CHECK(torch::allclose(actual.main.pred_logits, expected.main.pred_logits, 4e-3,
                                      4e-3));
                CHECK(
                    torch::allclose(actual.main.pred_boxes, expected.main.pred_boxes, 4e-3, 4e-3));
              });
              for (auto* model : {&eager, &selective})
                model->eval();
              selective.optimize_for_inference(2, false, compilation);
              torch::NoGradGuard no_grad;
              const auto padded = torch::cat({input.detach().narrow(0, 0, 1),
                                              torch::zeros_like(input.detach().narrow(0, 0, 1))},
                                             0);
              const auto padded_expected = eager.forward({padded, {}}, segmentation);
              const auto padded_actual = selective.forward({padded, {}}, segmentation);
              CHECK(torch::allclose(padded_actual.main.pred_logits.narrow(0, 0, 1),
                                    padded_expected.main.pred_logits.narrow(0, 0, 1), 2e-4, 2e-4));
              CHECK(
                  torch::allclose(padded_actual.main.pred_logits.narrow(0, 0, 1),
                                  eager.forward({input.detach().narrow(0, 0, 1), {}}, segmentation)
                                      .main.pred_logits,
                                  2e-4, 2e-4));
              for (const auto count : {2, 1, 2}) {
                const auto image = input.detach().narrow(0, 0, count);
                const rf::NestedTensor batch{image, {}};
                const auto expected = eager.forward(batch, false);
                const auto actual = selective.forward(batch, false);
                REQUIRE_FALSE(actual.main.sparse_pred_masks);
                CAPTURE(count,
                        (actual.main.pred_logits - expected.main.pred_logits)
                            .abs()
                            .max()
                            .item<double>(),
                        expected.main.pred_logits.abs().max().item<double>());
                CHECK(torch::allclose(actual.main.pred_logits, expected.main.pred_logits, 2e-4,
                                      2e-4));
              }
              const auto changed_spatial = torch::zeros({2, 3, 96, 96}, floats);
              REQUIRE_THROWS(eager.forward({changed_spatial, {}}, false));
              REQUIRE_THROWS(selective.forward({changed_spatial, {}}, false));
              selective.optimize_for_inference(2, false, rf::CompilationMode::kNone);
              CHECK(torch::allclose(selective.forward({input.detach(), {}}, false).main.pred_boxes,
                                    eager.forward({input.detach(), {}}, false).main.pred_boxes));
            }
}
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
TEST_CASE("Pretrained Nano384 frozen encoder AMP Match-Free production compilation",
          "[rfdetr][training_supervision][compilation][upstream_oracle][cuda]") {
  using ComparisonPolicy = rf::testsupport::OracleComparisonPolicy;
  const auto requested = rf::testsupport::UpstreamOracle::requested();
  const rf::testsupport::UpstreamOracle oracle(requested);
  // CLEANUP-IGNORE: CUDA availability, device scope, and precision scope are separate prerequisites; model, training, and optimizer oracles retain independent setup.
  REQUIRE(test::checked_cuda_device_count() > 0);
  c10::cuda::CUDAGuard device_guard(0);
  ml::testsupport::FullMatrixPrecision precision;
  const auto found = std::ranges::find_if(oracle.cases(), [](const auto& entry) {
    return entry.preset == "rf-detr-nano" && entry.training && entry.batch == 2 &&
           entry.precision == "fp32";
  });
  REQUIRE(found != oracle.cases().end());
  const auto archive = oracle.archive(*found, 0);
  auto admitted =
      rf::resolve_model_state(oracle.official_checkpoint("rf-detr-nano"), "rf-detr-nano", 384);
  for (const auto dtype : {torch::kFloat16, torch::kBFloat16}) {
    if (dtype == torch::kBFloat16 && at::cuda::getCurrentDeviceProperties()->major < 8)
      continue;
    for (const auto mode : {rf::CompilationMode::kNone, rf::CompilationMode::kSelective}) {
      DYNAMIC_SECTION("precision " << static_cast<int>(dtype) << " compilation "
                                   << static_cast<int>(mode)) {
        auto config = admitted.artifacts.config;
        config.training_supervision.assignment = rf::TrainAssignmentKind::MatchFree;
        config.training_supervision.denoising.enabled = false;
        const auto layout = rf::testsupport::synthetic_training_layout(
            static_cast<std::size_t>(config.num_classes - 1));
        rf::NativeRfDetrModel eager(config, layout), compiled(config, layout);
        for (auto* model : {&eager, &compiled}) {
          model->commit_normalized_state(model->stage_normalized_state(
              admitted.model_state.entries(),
              rf::detail::NormalizedModelStateAdmission::RequiredCore));
          model->initialize_training_supervision(731);
          model->to(torch::Device(torch::kCUDA));
          model->train();
          model->set_force_pytorch_deformable_attn(false);
          model->set_force_math_attention(found->math_sdpa);
          for (const auto& parameter : model->named_parameters(true))
            if (rf::is_encoder_param(parameter.key()))
              parameter.value().set_requires_grad(false);
        }
        compiled.optimize_for_inference(2, true, mode);
        eager.optimize_for_inference(2, true, rf::CompilationMode::kNone);
        auto targets = rf::testsupport::oracle_targets(archive, *found, torch::kCUDA);
        targets.sampling_keys =
            torch::tensor({int64_t{9001}, int64_t{9002}},
                          torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA));
        targets.microbatch_key = 731;
        const auto input = archive.tensor("input", torch::kCUDA);
        const auto mask = archive.tensor("input_mask", torch::kCUDA);
        // CLEANUP-IGNORE: Independent eager and compiled optimizers must keep separate model parameters and state for numerical parity oracles.
        auto request = gradient_update_request(1e-4);
        auto eager_optimizer = rf::build_optimizer(eager.named_optimizer_parameters(), request);
        auto compiled_optimizer =
            rf::build_optimizer(compiled.named_optimizer_parameters(), request);
        const auto detection = training_detection_fixture(config);
        const rf::TrainingStep step(1, 1., true, dtype);
        const std::string comparison_name =
            std::string(dtype == torch::kFloat16 ? "matchfree-nano384-fp16"
                                                 : "matchfree-nano384-bf16") +
            (mode == rf::CompilationMode::kNone ? "-eager-repeat" : "");
        rf::testsupport::OracleComparison comparison(
            requested, comparison_name, dtype,
            mode == rf::CompilationMode::kNone
                ? "independent native Match-Free eager repetitions; compilation noise baseline"
                : "native Match-Free None/Selective compilation; independent equation/VJP coverage "
                  "is separate from stock upstream");
        comparison.fact(
            "representative recipe",
            {{"resolution", 384},
             {"groups", config.group_detr},
             {"frozen_encoder", true},
             {"denoising", false},
             {"semantic_draws", {9001, 9002}},
             {"objective_evidence",
              "existing independent Match-Free pair-objective and VJP tests; this case composes "
              "imported upstream weights with production TrainingStep/CUDA/AdamW"}});
        const auto compare_gradients = [&](const std::string& boundary) {
          const auto other = compiled.named_parameters(true);
          rf::TensorMap actual, expected;
          for (const auto& parameter : eager.named_parameters(true)) {
            actual.emplace(parameter.key(), other[parameter.key()].grad());
            expected.emplace(parameter.key(), parameter.value().grad());
          }
          comparison.derivatives(boundary, actual, expected);
        };
        comparison.compare_all([&] {
          // Record and exercise the retained path before the one observed update.
          for (int replay = 0; replay < 3; ++replay) {
            comparison.fact("replay", replay);
            eager_optimizer.optimizer.zero_grad(true);
            compiled_optimizer.optimizer.zero_grad(true);
            rf::ModelOutputs ordinary, retained;
            rf::RoutedTrainingLoss eager_loss, compiled_loss;
            step.forward([&] {
              comparison.fact(
                  "forward autocast",
                  {{"enabled", at::autocast::is_autocast_enabled(at::kCUDA)},
                   {"dtype", static_cast<int>(at::autocast::get_autocast_dtype(at::kCUDA))}});
              ordinary = eager.forward_for_match_free({input, mask});
              retained = compiled.forward_for_match_free({input, mask});
              const auto expected = rf::testsupport::oracle_output_tensors(ordinary),
                         actual = rf::testsupport::oracle_output_tensors(retained);
              REQUIRE(expected.size() == actual.size());
              for (const auto& [name, value] : expected)
                comparison.compare("output/" + name, actual.at(name), value,
                                   ComparisonPolicy::Value);
              const rf::DeviceLossNormalizer normalizer{torch::tensor(2.F, input.options())};
              eager_loss =
                  rf::compute_routed_training_loss(eager, rf::TrainingSupervisionRoute::MatchFree,
                                                   ordinary, targets, normalizer, detection);
              compiled_loss = rf::compute_routed_training_loss(
                  compiled, rf::TrainingSupervisionRoute::MatchFree, retained, targets, normalizer,
                  detection);
              const auto components = [&]<class Value>(this auto&& self, const Value& actual_value,
                                                       const Value& expected_value,
                                                       const std::string& path) -> void {
                if constexpr (std::is_same_v<Value, torch::Tensor>) {
                  comparison.compare(path, actual_value, expected_value, ComparisonPolicy::Value);
                } else if constexpr (std::is_same_v<Value, rf::CriterionTensors>) {
                  rf::CriterionSchema::visit(
                      [&]<rf::CriterionTerm Term>(rf::CriterionTermPolicy facts) {
                        self(actual_value[Term], expected_value[Term],
                             path + "/" + std::string(facts.external_name));
                      });
                } else if constexpr (std::is_same_v<Value, rf::TensorMap>) {
                  REQUIRE(actual_value.size() == expected_value.size());
                  for (const auto& [name, tensor] : expected_value)
                    self(actual_value.at(name), tensor, path + "/" + name);
                } else if constexpr (requires {
                                       actual_value.has_value();
                                       *actual_value;
                                     }) {
                  REQUIRE(actual_value.has_value() == expected_value.has_value());
                  if (expected_value)
                    self(*actual_value, *expected_value, path);
                } else if constexpr (requires {
                                       actual_value.begin();
                                       actual_value.end();
                                     }) {
                  REQUIRE(actual_value.size() == expected_value.size());
                  for (std::size_t index = 0; index < expected_value.size(); ++index)
                    self(actual_value[index], expected_value[index],
                         path + "/" + std::to_string(index));
                } else {
                  template for (constexpr auto member :
                                std::define_static_array(std::meta::nonstatic_data_members_of(
                                    ^^Value, std::meta::access_context::current()))) {
                    const auto member_path =
                        path + "/" + std::string(std::meta::identifier_of(member));
                    self(actual_value.[:member:], expected_value.[:member:], member_path);
                  }
                }
              };
              comparison.compare("loss/total", compiled_loss.total, eager_loss.total,
                                 ComparisonPolicy::Value);
              components(compiled_loss, eager_loss, "components");
            });
            step.backward(eager_loss.total);
            step.backward(compiled_loss.total);
            compare_gradients("gradient/");
          }
          const auto gradient_norm = [](const rf::NativeOptimizer& optimizer) {
            std::vector<torch::Tensor> norms;
            for (const auto& parameter : optimizer.parameters())
              if (parameter.grad().defined())
                norms.push_back(parameter.grad().norm());
            return torch::stack(norms).norm();
          };
          comparison.compare("clip_norm", gradient_norm(compiled_optimizer.optimizer),
                             gradient_norm(eager_optimizer.optimizer), ComparisonPolicy::Value);
          eager_optimizer.optimizer.clip_grad_norm_(.1);
          compiled_optimizer.optimizer.clip_grad_norm_(.1);
          compare_gradients("clipped/");
          rf::TensorMap ordinary_before, compiled_before;
          for (const auto& parameter : eager.named_parameters(true))
            ordinary_before.emplace(parameter.key(), parameter.value().detach().clone());
          for (const auto& parameter : compiled.named_parameters(true))
            compiled_before.emplace(parameter.key(), parameter.value().detach().clone());
          eager_optimizer.optimizer.step();
          compiled_optimizer.optimizer.step();
          const auto actual = compiled.named_parameters(true);
          comparison.fact("independent AdamW updates",
                          "measured after independent backwards; identical-gradient optimizer "
                          "correctness is checked against actual PyTorch in the stock oracle case");
          comparison.observe_values([&] {
            for (const auto& parameter : eager.named_parameters(true)) {
              comparison.compare("updated/" + parameter.key(), actual[parameter.key()],
                                 parameter.value(), ComparisonPolicy::Value);
              comparison.compare(
                  "update/" + parameter.key(),
                  actual[parameter.key()].detach() - compiled_before.at(parameter.key()),
                  parameter.value().detach() - ordinary_before.at(parameter.key()),
                  ComparisonPolicy::Derivative);
            }
          });
          REQUIRE_FALSE(torch::equal(ordinary_before.at("class_embed.weight"),
                                     eager.named_parameters(true)["class_embed.weight"]));
        });
      }
    }
  }
}
#endif
TEST_CASE("CLI training quality follows the frozen selection rather than last model history",
          "[model][rfdetr][training]") {
  struct Capture final {
    const spdlog::level::level_enum previous = mmltk::common::logging::level();
    std::unique_ptr<FILE, int (*)(FILE*)> file{std::tmpfile(), &std::fclose};
    mmltk::common::io::ScopedFd saved{::dup(STDOUT_FILENO)};

    Capture() {
      if (!file || saved.get() < 0)
        throw std::runtime_error("cannot capture training summary");
      std::fflush(stdout);
      if (::dup2(::fileno(file.get()), STDOUT_FILENO) < 0)
        throw std::runtime_error("cannot redirect training summary");
      mmltk::common::logging::set_level(spdlog::level::off);
    }

    ~Capture() {
      std::fflush(stdout);
      ::dup2(saved.get(), STDOUT_FILENO);
      mmltk::common::logging::set_level(previous);
    }

    std::string read() {
      std::fflush(stdout);
      std::rewind(file.get());
      std::string result;
      std::array<char, 4096> bytes{};
      for (auto count = std::fread(bytes.data(), 1, bytes.size(), file.get()); count;
           count = std::fread(bytes.data(), 1, bytes.size(), file.get()))
        result.append(bytes.data(), count);
      return result;
    }
  };

  for (const auto policy :
       {rf::TrainFinalPolicy::Off, rf::TrainFinalPolicy::Uniform, rf::TrainFinalPolicy::Explicit}) {
    rf::TrainRunResult result;
    result.selected.emplace();
    result.selected->method = policy;
    result.selected->artifact.model_id = policy == rf::TrainFinalPolicy::Off ? 1 : 0;
    result.selected->artifact.selection_metric = policy == rf::TrainFinalPolicy::Off ? .8 : .1;
    result.selected->validation.bbox.ap = *result.selected->artifact.selection_metric;
    result.selected->best_individual_metric = .8;
    rf::TrainingMetricProgress last;
    last.model_id = 9;
    last.train_loss = 7;
    last.val.emplace();
    last.val->bbox.ap = .6;
    result.history.push_back(last);
    std::string output;
    {
      Capture capture;
      rf::print_training_summary({}, result);
      output = capture.read();
    }
    CHECK(output.contains(policy == rf::TrainFinalPolicy::Off ? "selected_val_bbox_ap=0.8000"
                                                              : "selected_val_bbox_ap=0.1000"));
    CHECK(output.contains("best_individual_metric=0.8000"));
    CHECK(output.contains("last_observed_model=9 train_loss=7.000000"));
    CHECK_FALSE(output.contains("0.6000"));
  }
}

TEST_CASE(
    "Selected logical donors retain original pixels across annotation changes and skipped pastes",
    "[rfdetr][training_supervision][augmentation][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; donor uploads unexecuted");
  namespace fixture = data::testsupport;
  test::ScopedTempDir root("selected-logical-donors");
  fixture::FixtureSpec spec;
  spec.root_dir = root.path().string();
  spec.num_images = 3;
  spec.background_images = 0;
  spec.width = spec.height = 8;
  fixture::create_synthetic_dataset(spec);
  for (unsigned image = 1; image <= 3; ++image) {
    std::ofstream output(std::filesystem::path(fixture::dataset_dir(spec)) / spec.split /
                         ("00000" + std::to_string(image) + ".jsonl"));
    output << R"({"class":"person","bbox_xyxy":[1,1,7,7]})" << '\n';
    output << R"({"class":"person","bbox_xyxy":[2,2,6,6]})" << '\n';
  }
  fixture::compile_existing_fixture(spec);
  data::DatasetLoader::Config loader_config;
  loader_config.compiled_path = fixture::compiled_bin_path(spec);
  loader_config.batch_size = 1;
  data::DatasetLoader loader(loader_config);
  rf::test_support::AugmentationExecution execution;
  auto config = rf::test_support::isolated_augmentation_config(.5F);
  config.perceptual_downscale = false;
  rf::GpuBatchAugmenter owner(config, 1, 8, 8, execution.context);
  Access::CountCopies(owner, 3 * 8 * 8 * sizeof(float));
  const auto input = torch::full({1, 3, 8, 8}, .125F, torch::TensorOptions().device(torch::kCUDA));
  const auto original = [&](std::uint32_t image) {
    std::array<float, 3 * 8 * 8> pixels;
    const auto stream = c10::cuda::getCurrentCUDAStream().stream();
    loader.reader().images({&image, 1}, stream, [&](std::size_t, const data::CompiledSlice& slice) {
      REQUIRE(slice.bytes == sizeof(pixels));
      REQUIRE(slice.contiguous());
      MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(pixels.data(), slice.contiguous(), sizeof(pixels),
                                         cudaMemcpyDeviceToHost, stream));
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    });
    return pixels;
  };
  const auto originals = original(1);
  const std::array<std::uint32_t, 1> identities{0};
  std::array<std::uint64_t, 1> keys{};
  const data::Batch batch{.draw_keys = keys,
                          .num_images = 1,
                          .device_images = input.data_ptr<float>(),
                          .image_indices = identities.data()};
  std::uint64_t selected = 0, skipped = 0;
  while (!rf::augmentation_paste_admitted(config, selected))
    ++selected;
  while (rf::augmentation_paste_admitted(config, skipped))
    ++skipped;
  const auto run = [&](std::uint64_t key, rf::TrainingDonorDescriptor descriptor,
                       std::uint64_t sequence) {
    keys[0] = key;
    const auto image = owner.run(batch, 42, 0, 0, sequence, &loader, std::span{&descriptor, 1U});
    (void)owner.finish_batch(batch);
    return image;
  };
  (void)run(skipped, {1, 0, true}, 0);
  CHECK(Access::image_uploads == 0);
  CHECK_FALSE(Access::Materialized(owner)[0].valid);
  CHECK(Access::NextSlot(owner) == 1);
  (void)run(selected, {1, 0, true}, 2);
  CHECK(Access::image_uploads == 0);
  CHECK_FALSE(Access::Originals(owner).defined());
  CHECK(Access::NextSlot(owner) == 0);  // Global even sequences do not pin one host slot.
  REQUIRE(original(1) == originals);
  const auto metadata_before = Access::metadata_uploads;
  (void)run(skipped, {2, 0, true}, 4);
  CHECK(Access::image_uploads == 0);
  CHECK(Access::Materialized(owner)[0].image_index == 1);
  (void)run(selected, {1, 1, true}, 6);
  CHECK(Access::image_uploads == 0);
  CHECK(Access::metadata_uploads > metadata_before);
  CHECK(Access::Materialized(owner)[0].annotation_index == 1);
  CHECK_FALSE(Access::Originals(owner).defined());
  REQUIRE(original(1) == originals);
  (void)run(selected, {2, 0, true}, 8);
  CHECK(Access::image_uploads == 0);
  CHECK_FALSE(Access::Originals(owner).defined());
  CHECK(Access::Materialized(owner)[0].image_index == 2);
}

TEST_CASE("Target slots prime independent uploads and protect delayed backward inputs",
          "[rfdetr][training_supervision][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; target overlap unexecuted");
  c10::cuda::CUDAGuard device_guard(0);
  const auto consumer = c10::cuda::getStreamFromPool(false, 0);
  const auto second_consumer = c10::cuda::getStreamFromPool(false, 0);
  rf::TrainRequest request;
  request.grad_accum_steps = 1;
  REQUIRE(rf::TrainingLanes::target_staging_depth(request.grad_accum_steps) == 2);
  REQUIRE(rf::TrainingLanes::target_staging_depth(4) == 4);
  rf::TargetScratch scratch(rf::TrainingLanes::target_staging_depth(request.grad_accum_steps));
  const std::array<std::uint32_t, 1> identities{0};
  std::array<data::PackedInstance, 1> annotations{data::PackedInstance{0, 0, 1, 1, 5, 5, 0, 0}};
  const std::array entries{data::ImageAnnotations{annotations, {}}};
  const data::Batch batch{
    .num_images = 1, .annotation_views = entries.data(), .image_indices = identities.data()};
  const auto build = [&] {
    return rf::build_targets(batch, 8, 8, false, false, 0, scratch, "train", 8, {}, 1);
  };
  // Prime both pinned/device destinations before the overlap hold. CUDA's
  // first-use host allocation may synchronize otherwise independent streams.
  for (unsigned slot = 0; slot < 2; ++slot) {
    const auto targets = build();
    scratch.wait_for_pending_copy();
    rf::TargetConsumerLease lease(scratch, targets, 0);
    lease.handoff();
  }
  auto first = build();
  scratch.wait_for_pending_copy();
  const auto initial = first.all_boxes.cpu();
  const auto* first_storage = first.all_boxes.data_ptr();
  test::CudaTestGate gate;
  auto input =
      torch::ones({1, 4}, torch::TensorOptions().device(torch::kCUDA)).set_requires_grad(true);
  // CUDA may materialize a kernel synchronously on its first launch. Complete
  // this exact backward path before deliberately blocking a consumer stream.
  (input * first.all_boxes).sum().backward();
  input.mutable_grad() = torch::Tensor{};
  MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
  REQUIRE(rf::test_support::TargetScratchTestAccess::ConsumerStatus(scratch, 0) == cudaSuccess);
  REQUIRE(rf::test_support::TargetScratchTestAccess::ConsumerStatus(scratch, 1) == cudaSuccess);
  {
    c10::cuda::CUDAStreamGuard guard(consumer);
    rf::TargetConsumerLease lease(scratch, first, 0);
    lease.handoff();
    gate.hold(consumer.stream());
    (input * first.all_boxes).sum().backward();
    lease.retire();
  }
  annotations[0].bbox_x2 = 7;
  const auto copy_stream = reinterpret_cast<cudaStream_t>(scratch.copy_stream_handle());
  const auto ambient_stream = c10::cuda::getCurrentCUDAStream(0).stream();
  const auto prior_copy_status = cudaStreamQuery(copy_stream);
  const auto available_slot_status =
      rf::test_support::TargetScratchTestAccess::ConsumerStatus(scratch, 1);
  auto second = build();
  REQUIRE(second.all_boxes.data_ptr() != first_storage);
  // The second slot's DMA physically completes while backward still holds slot 0.
  const auto copy_state = rf::test_support::TargetScratchTestAccess::CopyState(scratch);
  CAPTURE(prior_copy_status, available_slot_status, std::get<0>(copy_state),
          std::get<1>(copy_state), std::get<2>(copy_state), std::get<3>(copy_state), copy_stream,
          ambient_stream, consumer.stream(), cudaStreamQuery(copy_stream));
  std::atomic<unsigned> wait_stage{0};
  auto pending_copy = test::launch_async([&] {
    wait_stage.store(1);
    c10::cuda::CUDAGuard guard(0);
    wait_stage.store(2);
    scratch.wait_for_pending_copy();
    wait_stage.store(3);
  });
  const test::ScopedTestCleanup release_pending([&] { gate.release(); });
  const bool independent_copy =
      pending_copy.wait_for(std::chrono::seconds{10}) == std::future_status::ready;
  CAPTURE(wait_stage.load(), cudaStreamQuery(copy_stream));
  if (!independent_copy)
    gate.release();
  pending_copy.get();
  REQUIRE(independent_copy);
  REQUIRE(second.all_boxes.cpu()[0][2].item<float>() == .75F);
  {
    c10::cuda::CUDAStreamGuard guard(second_consumer);
    rf::TargetConsumerLease lease(scratch, second, 0);
    lease.handoff();
    lease.retire();
  }
  auto third = build();
  REQUIRE(third.all_boxes.data_ptr() == first_storage);
  gate.release();
  scratch.wait_for_pending_copy();
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(consumer.stream()));
  REQUIRE(torch::equal(input.grad().cpu(), initial));
  {
    rf::TargetConsumerLease lease(scratch, third, 0);
    lease.handoff();
  }
}

TEST_CASE(
    "Shared training prepares the next draw with exact continuation and live parameter versions",
    "[rfdetr][training_supervision][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; shared training preparation unexecuted");
  SECTION("grouped contributions with a delayed count and one loader slot") {
    rf::testsupport::exercise_prepared_training({}, 0, {}, true);
  }
  for (const std::string_view preset :
       {"", "rf-detr-femto", "rf-detr-xlarge", "rf-detr-keypoint-preview"})
    DYNAMIC_SECTION((preset.empty() ? "default" : preset)) {
      rf::testsupport::exercise_prepared_training({}, 0, preset);
    }
}

TEST_CASE("Partial target DMA failure retains staging and permits bounded recovery",
          "[rfdetr][training_supervision][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; partial target upload unexecuted");
  c10::cuda::CUDAGuard device_guard(0);
  rf::TargetScratch scratch(1);
  scratch.ensure_batch(1, 8, 8, 0);
  scratch.ensure_instance_capacity(1);
  scratch.ensure_copy_resources(0);
  auto& staging = scratch.acquire_staging_slot(1, 1, true, 8, 8);
  auto old_host = staging.boxes;
  const auto stream = c10::cuda::getStreamFromExternal(
      reinterpret_cast<cudaStream_t>(scratch.copy_stream_handle()), 0);
  {
    c10::cuda::CUDAStreamGuard guard(stream);
    // Metadata is submitted first; the inconsistent mask extent then rejects the copy.
    REQUIRE_THROWS(scratch.upload_staging(staging, 2, true));
    scratch.record_pending_copy_on_stream(scratch.copy_stream_handle());
    scratch.record_staging_copy_on_stream(scratch.copy_stream_handle());
  }
  scratch.wait_for_pending_copy();
  const auto old_event = staging.copy_complete_event;
  REQUIRE_THROWS_AS(
      scratch.acquire_staging_slot(2, 128, true, 16, 16, std::numeric_limits<int64_t>::max()),
      std::overflow_error);
  CHECK(staging.copy_complete_event == old_event);
  CHECK(staging.boxes.is_same(old_host));
  auto& grown = scratch.acquire_staging_slot(2, 128, true, 16, 16);
  REQUIRE(grown.boxes.data_ptr() != old_host.data_ptr());
  // An escaped old CPU view remains valid across explicitly settled replacement.
  old_host.fill_(.25F);
  REQUIRE(old_host.sum().item<float>() == 1.F);
  {
    c10::cuda::CUDAStreamGuard guard(stream);
    grown.metadata.zero_();
    grown.packed_masks.zero_();
    scratch.upload_staging(grown, 128, true);
    scratch.record_pending_copy_on_stream(scratch.copy_stream_handle());
    scratch.record_staging_copy_on_stream(scratch.copy_stream_handle());
  }
  scratch.wait_for_pending_copy();
  REQUIRE(scratch.device_masks(128).cpu().sum().item<int64_t>() == 0);
}

TEST_CASE("Ordinary criterion telemetry projects raw main terms and detaches only published values",
          "[rfdetr][training_supervision][criterion]") {
  for (const auto& device : ml::testsupport::available_devices()) {
    const auto options = torch::TensorOptions().device(device);
    auto leaves = torch::tensor({2.F, 3.F, 5.F, 7.F}, options).set_requires_grad(true);
    rf::CriterionResult terms;
    terms.main[rf::CriterionTerm::classification] = leaves[0];
    terms.main[rf::CriterionTerm::mask_ce] = leaves[1];
    terms.main[rf::CriterionTerm::keypoint_l1] = leaves[2];
    terms.main[rf::CriterionTerm::keypoint_visible] = leaves[3];
    terms.main[rf::CriterionTerm::class_error] = torch::full({}, 25., options);
    terms.auxiliary.resize(1);
    terms.auxiliary.front()[rf::CriterionTerm::classification] = leaves[0] * 10;
    terms.encoder.emplace()[rf::CriterionTerm::keypoint_l1] = leaves[2] * 10;
    rf::DetectionConfig config;
    config.weights = {{{rf::CriterionTerm::classification}, 2.},
                      {{rf::CriterionTerm::mask_ce}, 3.},
                      {{rf::CriterionTerm::keypoint_l1}, 4.},
                      {{rf::CriterionTerm::keypoint_visible}, 5.},
                      {{rf::CriterionTerm::classification, rf::CriterionLayer::auxiliary(0)}, 2.},
                      {{rf::CriterionTerm::keypoint_l1, rf::CriterionLayer::encoder()}, 4.}};
    torch::Tensor auxiliary;
    const auto total = rf::weighted_detection_loss(terms, config, device, &auxiliary);
    const auto scalars = rf::ordinary_scalar_tensors(terms, total, auxiliary);
    using Packet = rf::TrainingScalarPacket;
    REQUIRE(Packet::get<^^rf::TrainingScalars::total>(scalars).item<float>() == 308.F);
    REQUIRE(Packet::get<^^rf::TrainingScalars::auxiliary_weighted>(scalars).item<float>() == 240.F);
    REQUIRE(Packet::get<^^rf::TrainingScalars::classification>(scalars).item<float>() == 2.F);
    REQUIRE(Packet::get<^^rf::TrainingScalars::mask_ce>(scalars).item<float>() == 3.F);
    REQUIRE(Packet::get<^^rf::TrainingScalars::keypoint_l1>(scalars).item<float>() == 5.F);
    REQUIRE(Packet::get<^^rf::TrainingScalars::keypoint_visible>(scalars).item<float>() == 7.F);
    REQUIRE(Packet::get<^^rf::TrainingScalars::class_error>(scalars).item<float>() == 25.F);
    CHECK_FALSE(Packet::get<^^rf::TrainingScalars::mask_dice>(scalars).defined());
    CHECK_FALSE(Packet::get<^^rf::TrainingScalars::keypoint_findable>(scalars).defined());
    CHECK_FALSE(Packet::get<^^rf::TrainingScalars::denoising_weighted>(scalars).defined());
    for (const auto& value : scalars)
      if (value.defined())
        CHECK_FALSE(value.requires_grad());
    total.backward();
    REQUIRE(torch::equal(leaves.grad(), torch::tensor({22.F, 3.F, 44.F, 5.F}, options)));
  }
}

TEST_CASE("Criterion failure reports retain first nonfinite terms and lexical external names",
          "[rfdetr][training_supervision][criterion]") {
  for (const auto& device : ml::testsupport::available_devices()) {
    const auto options = torch::TensorOptions().device(device);
    const auto infinity = std::numeric_limits<float>::infinity();
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    rf::CriterionResult terms;
    terms.main[rf::CriterionTerm::classification] = torch::full({}, infinity, options);
    terms.main[rf::CriterionTerm::class_error] = torch::full({}, nan, options);
    terms.auxiliary.resize(11);
    terms.auxiliary[2][rf::CriterionTerm::classification] = torch::full({}, infinity, options);
    terms.auxiliary[10][rf::CriterionTerm::classification] = torch::full({}, nan, options);
    terms.encoder.emplace()[rf::CriterionTerm::l1] = torch::full({}, -infinity, options);
    rf::TrainingLossReport report;
    report.begin_attempt();
    report.accumulate(terms);
    auto healthy = terms;
    healthy.for_each(
        [](rf::CriterionKey, torch::Tensor& value) { value = torch::zeros_like(value); });
    report.accumulate(healthy);
    CHECK(report.details({}, {}) ==
          " nonfinite_losses=[class_error=nan, loss_bbox_enc=-inf, loss_ce=inf, loss_ce_10=nan, "
          "loss_ce_2=inf]");
    auto changed = healthy;
    changed.main[rf::CriterionTerm::class_error] = torch::Tensor{};
    changed.main[rf::CriterionTerm::cardinality_error] = torch::zeros({}, options);
    REQUIRE_THROWS_WITH(report.accumulate(changed),
                        "training criterion report term changed within an attempt");
    changed.main[rf::CriterionTerm::cardinality_error] = torch::Tensor{};
    REQUIRE_THROWS_WITH(report.accumulate(changed),
                        "training criterion report schema changed within an attempt");
    report.begin_attempt();
    report.accumulate(healthy);
    CHECK(report.details({}, {}).empty());
    auto parameter = torch::zeros({1}, options).set_requires_grad(true);
    parameter.mutable_grad() = torch::full({1}, infinity, options);
    CHECK(report.details({parameter}, {"fixture.weight"}) == " nonfinite_grad=fixture.weight");
    parameter.detach().fill_(nan);
    CHECK(report.details({parameter}, {"fixture.weight"}) == " nonfinite_param=fixture.weight");
  }
}

TEST_CASE("prepared keypoints preserve mixed counts filtered identity and reusable target custody",
          "[rfdetr][training_supervision][keypoints][cuda]") {
  const auto stream_guard = training_stream_or_skip("CUDA device unavailable");
  using namespace mmltk::backend::data;
  auto record = catalog::ClassCatalog({"person", "marker", "object"}).record();
  record.keypoints =
      std::vector{catalog::coco_person_keypoint_schema(),
                  catalog::ClassKeypointSchema{{"left", "right"}, {{0, 1}}, {1, 0}, {.1, .1}},
                  catalog::ClassKeypointSchema{}};
  const auto schema = std::make_shared<const catalog::ClassCatalog>(record);
  std::array<PackedInstance, 3> labels{};
  labels[0].flags = kAnnotationCrowd;
  labels[1].class_id = 1;
  labels[2].class_id = 2;
  for (auto& label : labels)
    label.bbox_x2 = label.bbox_y2 = 8;
  std::array<PackedKeypoint, 19> joints{};
  joints[17] = {2, 4, catalog::KeypointVisibility::Visible};
  joints[18] = {6, 5, catalog::KeypointVisibility::Occluded};
  const std::array spans{PackedJointSpan{0, 17}, PackedJointSpan{17, 2}, PackedJointSpan{19, 0}};
  const std::array annotations{ImageAnnotations{labels, {}, spans, joints}};
  const std::array<std::uint32_t, 1> identities{0};
  Batch batch{.num_images = 1,
              .annotation_views = annotations.data(),
              .image_indices = identities.data(),
              .annotation_catalog = schema};
  rf::TargetScratch scratch(1);
  rf::AugmentationBatchPlan plan;
  plan.images.resize(1);
  plan.active_size = 1;
  plan.transforms_geometry = true;
  plan.images[0].horizontal_flip = true;
  rf::test_support::set_horizontal_flip_geometry(plan.images[0]);
  const void* allocation = nullptr;
  for (int step = 0; step < 2; ++step) {
    auto targets =
        rf::build_targets(batch, 8, 8, false, false, 0, scratch, "train", 8, {}, 3, &plan);
    // CLEANUP-IGNORE: Each target set retains its own consumer lease through distinct assertions; target construction and lease handoff already have canonical owners.
    rf::TargetConsumerLease lease(scratch, targets, 0);
    lease.handoff();
    REQUIRE(targets.counts == std::vector<std::int64_t>{2});
    CHECK(targets.class_catalog == schema);
    CHECK(targets.all_keypoint_counts.cpu().equal(torch::tensor({2, 0}, torch::kInt64)));
    REQUIRE(targets.all_keypoints.size(0) == 2);
    REQUIRE(targets.all_keypoints.size(1) == 2);
    // CLEANUP-OFF: The CPU tensor owns storage borrowed by this accessor through the following independent mixed-schema numeric assertions.
    const auto values = targets.all_keypoints.cpu();
    const auto coordinates = values.accessor<float, 3>();
    // CLEANUP-ON
    CHECK(coordinates[0][0][0] == .25F);
    CHECK(coordinates[0][0][1] == .625F);
    CHECK(coordinates[0][0][2] == 1.0F);
    CHECK(coordinates[0][1][0] == .75F);
    CHECK(coordinates[0][1][2] == 2.0F);
    CHECK(values.select(0, 1).count_nonzero().item<std::int64_t>() == 0);
    REQUIRE(targets.batch_size == 1);
    const auto image = targets.image(0);
    CHECK(image.image_id.is_alias_of(targets.all_image_ids));
    CHECK(image.orig_size.is_alias_of(targets.orig_sizes));
    CHECK(image.size.is_alias_of(targets.orig_sizes));
    CHECK(image.boxes.data_ptr() == targets.all_boxes.data_ptr());
    CHECK(image.labels.data_ptr() == targets.all_labels.data_ptr());
    CHECK(image.area.data_ptr() == targets.all_area.data_ptr());
    CHECK(image.iscrowd.data_ptr() == targets.all_iscrowd.data_ptr());
    CHECK(image.keypoints.is_alias_of(targets.all_keypoints));
    CHECK(image.keypoint_counts.data_ptr() == targets.all_keypoint_counts.data_ptr());
    CHECK(targets.all_keypoints.is_alias_of(targets.all_boxes));
    if (allocation)
      CHECK(allocation == targets.all_keypoints.data_ptr());
    allocation = targets.all_keypoints.data_ptr();
    targets.record_stream(c10::cuda::getCurrentCUDAStream());
    lease.retire();
  }
  const ImageAnnotations empty{};
  batch.annotation_views = &empty;
  auto targets = rf::build_targets(batch, 8, 8, false, false, 0, scratch, "train", 8, {}, 3);
  rf::TargetConsumerLease lease(scratch, targets, 0);
  lease.handoff();
  CHECK(targets.all_keypoints.numel() == 0);
  CHECK(targets.all_keypoint_counts.numel() == 0);
  CHECK(targets.image(0).keypoints.size(0) == 0);
  CHECK(targets.image(0).boxes.sizes() == c10::IntArrayRef({0, 4}));
  lease.retire();
  // Masked donors retain joint support outside their independent detection box.
  const std::array donor_mask{RLEPair{0, 1}};
  const std::array donor_joints{PackedKeypoint{.5F, .5F, catalog::KeypointVisibility::Visible},
                                PackedKeypoint{.25F, .25F, catalog::KeypointVisibility::Occluded}};
  plan.copy_paste_enabled = true;
  auto& image = plan.images[0];
  image = {};
  image.paste_donor_slot = 0;
  image.paste_label = 1;
  image.paste_masked = true;
  image.paste_source_box = {.5F, .5F, 1, 1};
  image.paste_output_box = image.paste_source_box;
  image.paste_support = donor_mask.data();
  image.paste_support_count = donor_mask.size();
  image.paste_joints = donor_joints.data();
  image.paste_joint_count = donor_joints.size();
  auto pasted = rf::build_targets(batch, 8, 8, true, true, 0, scratch, "train", 8, {}, 3, &plan);
  // CLEANUP-IGNORE: Each target set retains its own consumer lease through distinct assertions; target construction and lease handoff already have canonical owners.
  rf::TargetConsumerLease pasted_lease(scratch, pasted, 0);
  pasted_lease.handoff();
  require_single_foreground_target(pasted, 1);
  CHECK(pasted.all_keypoint_counts.cpu().item<std::int64_t>() == 2);
  // CLEANUP-OFF: The CPU tensor owns storage borrowed by this accessor through the following independent masked-donor numeric assertions.
  const auto pasted_values = pasted.all_keypoints.cpu();
  const auto pasted_coordinates = pasted_values.accessor<float, 3>();
  // CLEANUP-ON
  CHECK(pasted_coordinates[0][0][0] == .0625F);
  CHECK(pasted_coordinates[0][0][1] == .0625F);
  CHECK(pasted_coordinates[0][0][2] == 2.0F);
  CHECK(pasted_coordinates[0][1][0] == .03125F);
  CHECK(pasted_coordinates[0][1][1] == .03125F);
  CHECK(pasted_coordinates[0][1][2] == 1.0F);
  REQUIRE(pasted.packed_masks);
  CHECK(pasted.packed_masks->bits.cpu().sum().item<std::int64_t>() == 1);
}
