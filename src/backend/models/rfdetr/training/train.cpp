#include "backend/data/loading/compiled_transfer.h"
#include <stop_token>
#include "input/detail/training_sources.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "checkpoint/detail/training_artifact.h"
#include "train.h"
#include "training_observation.h"
#include "checkpoint.h"
#include "telemetry_writer.h"
#include "training_partition.h"
#include "detail/training_model.h"
#include "checkpoint/detail/training_continuation.h"
#include "backend/models/rfdetr/core/artifacts/model_state_load.h"
#include "distributed/detail/training_batch_balance.h"
#include "checkpoint/detail/model_merging.h"
#include "checkpoint/detail/training_session_checkpoint.h"
#include "checkpoint/detail/training_snapshot.h"
#include "detail/training_lanes.h"
#include "input/detail/training_data_plan.h"
#include "distributed/detail/training_distributed.h"
#include "evaluation/evaluation_runtime.h"
#include "backend/models/rfdetr/contract/cli.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/core/runtime.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/detection_ops.h"
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/evaluation.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/layers/detail/synchronized_batch_norm.h"
#include "backend/models/rfdetr/core/artifacts/encoder_pretraining.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "common/concurrency/worker_pool.h"
#include "common/system/execution_policy.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/serialization/reflected_json.h"
#include <torch/types.h>
#include <torch/utils.h>
#include <torch/version.h>
#include "telemetry/training_metrics.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <spdlog/spdlog.h>
#include "spdmon/spdmon.hpp"
import mmltk.backend.models.rfdetr.core.dataset_limit_resolution; // CLEANUP-IGNORE: Training directly imports its dataset policy owner.
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.backend.models.rfdetr.model_export;

namespace mmltk::backend::models::rfdetr {
/// Selects CUDA device, stream and tensor utilities for the training session.
namespace torch_cuda = mmltk::backend::ml::cuda;
/// Checks narrowing conversions for training dimensions and counters.
using mmltk::common::math::checked_cast;

namespace {
/// Adds the background output to the compiled dataset’s object class count.
int rfdetr_output_class_count(uint32_t dataset_class_count) {
  return static_cast<int>(dataset_class_count) + 1;
}

/// Promotes zero inference capacity to one image and rejects sizes exceeding signed int range.
int checked_inference_batch_size(size_t batch_size) {
  const size_t effective_batch_size = std::max<size_t>(1, batch_size);
  if (effective_batch_size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    throw std::runtime_error("batch_size exceeds supported inference compilation range");
  }
  return static_cast<int>(effective_batch_size);
}

/// Formats a phase with the one-based epoch position and requested total.
std::string phase_progress_label(const char* phase, int epoch, int total_epochs) {
  return std::format("{} {}/{}", phase, epoch + 1, total_epochs);
}

/// Identifies the rank responsible for session artifact and progress publication.
bool is_rank_zero(const DistributedContext& distributed) {
  return distributed.rank == 0;
}

/// Averages model states on rank zero weighted by successful images, skips all-zero cohorts and
/// broadcasts updated ordinary weights.
void apply_periodic_average(const DistributedContext& group, NativeModelAverage& average,
                            std::span<const std::unique_ptr<TrainingModel>> models,
                            std::span<const std::uint64_t> successful_images) {
  if (models.size() > kMaximumTrainingModels || models.size() != successful_images.size())
    throw std::logic_error("incomplete periodic training cohort");
  if (std::ranges::all_of(successful_images, [](auto count) { return count == 0; }))
    return;
  if (is_rank_zero(group)) {
    std::array<const std::vector<NormalizedModelStateEntry>*, kMaximumTrainingModels> inventory{};
    std::array<double, kMaximumTrainingModels> coefficients{};
    for (std::size_t index = 0; index < models.size(); ++index) {
      inventory[index] = &models[index]->merge_state();
      coefficients[index] = static_cast<double>(successful_images[index]);
    }
    const auto values = std::span(inventory).first(models.size());
    average.prepare(values, std::span(coefficients).first(models.size()));
    average.install(values);
  }
  for (auto& model : models) {
    if (model->active_batch_norm()) {
      std::vector<torch::Tensor> tensors;
      tensors.reserve(model->merge_state().size());
      for (const auto& entry : model->merge_state())
        tensors.push_back(entry.tensor);
      broadcast_training_tensors(group, tensors);
    } else
      broadcast_training_model(group, model->model());
    model->ordinary_changed();
  }
}

/// Formats epoch and step losses, images per second and optimizer step progress for the training
/// bar.
std::string train_progress_postfix(double average_class_loss, double average_box_loss,
                                   double average_loss, double step_class_loss,
                                   double step_box_loss, double step_loss, double images_per_second,
                                   int64_t optimizer_steps, int64_t steps_per_epoch) {
  return std::format(
      "cl={:.4f}, bl={:.4f}, l={:.4f}, scl={:.4f}, sbl={:.4f}, sl={:.4f}, img/s={:.2f}, step={}/{}",
      average_class_loss, average_box_loss, average_loss, step_class_loss, step_box_loss, step_loss,
      images_per_second, optimizer_steps, steps_per_epoch);
}

/// Formats mask average precision to four decimals or returns a null marker when unavailable.
std::string formatted_mask_ap(const EvalSummary& summary) {
  return summary.mask.has_value() ? std::format("{:.4f}", summary.mask->ap) : "null";
}

/// Scopes rank-local training resources through native selection and releases them before optional
/// deployment.
class TrainingRuntimeOwner final {
public:
  /// Copies the request and borrows an optional observation sink for the synchronous run.
  TrainingRuntimeOwner(const TrainRequest& options, TrainingRunObservation*);
  /// Releases session state after native training, leaving deployment evidence with the caller.
  ~TrainingRuntimeOwner();
  /// Keeps a single owner for rank-local training state.
  TrainingRuntimeOwner(const TrainingRuntimeOwner&) = delete;
  /// Prevents replacing the runtime owner through assignment.
  TrainingRuntimeOwner& operator=(const TrainingRuntimeOwner&) = delete;
  /// Runs the native session and leaves the writer and any retained calibration proof available for
  /// deployment.
  [[nodiscard]] TrainRunResult run(std::unique_ptr<TrainingTelemetryWriter>& writer,
                                   std::optional<TrainingSourceAdmission::Proof>& calibration_split,
                                   const std::stop_token& stop);

private:
  struct Impl;
  /// Owns the mutable request, measurement binding and last checkpoint path.
  std::unique_ptr<Impl> impl_;
};
}  // namespace

TrainRequest finalize_train_request(TrainRequest request) {
  if (request.preset_name.empty() && request.resume_path.empty()) {
    if (const auto* preset =
            find_model_preset_by_weight_filename(request.weights_path.filename().string()))
      request.preset_name = preset->preset_name;
  }
  if (!request.device_ids.empty()) {
    const auto partitions = select_distributed_training_partitions(request);
    const auto rank = static_cast<std::size_t>(request.distributed_rank);
    if (request.distributed_worker && rank < partitions.size()) {
      apply_training_partition(request, partitions[rank]);
    } else if (!request.distributed_worker && partitions.size() == 1U) {
      apply_training_partition(request, partitions.front());
    }
  }
  validate_train_request(request);
  return request;
}

namespace {
/// Coordinates source admission, model trajectories, evaluation, periodic merging and checkpoint
/// publication on one rank.
struct TrainingRuntimeOwner::Impl final {
  /// Retains independent request settings and the caller’s optional measurement destination.
  Impl(const TrainRequest& request, TrainingRunObservation* observation)
      : options(request), measurement(observation) {}

  /// Validates the request before training and coordinates cancellation across ranks, retaining the
  /// first failure for reporting.
  [[nodiscard]] TrainRunResult run(std::unique_ptr<TrainingTelemetryWriter>& writer,
                                   std::optional<TrainingSourceAdmission::Proof>& calibration_split,
                                   const std::stop_token& stop);
  /// Holds the rank-local request as model, dataset and execution settings are resolved.
  TrainRequest options;
  /// Borrows the optional run observation only during synchronous training.
  TrainingRunObservation* measurement;
  /// Tracks the latest admitted or published session checkpoint for terminal progress and
  /// continuation.
  std::filesystem::path last_checkpoint_path;
};

TrainRunResult TrainingRuntimeOwner::Impl::run(
    std::unique_ptr<TrainingTelemetryWriter>& writer,
    std::optional<TrainingSourceAdmission::Proof>& calibration_split, const std::stop_token& stop) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_train_total{"rfdetr.train.total"};
  // The public host vocabulary is available to this CUDA-linked target;
  // request-only admission remains in the runtime boundary.
  auto partition = validate_train_request(options);
  const auto check_stop = [&] {
    if (stop.stop_requested())
      throw TrainingCancelled{};
  };
  // An admitted rank must still join its peers, even if it received Stop
  // during exec. No rank may leave another waiting for its first collective.
  if (!options.distributed_worker)
    check_stop();
  TrainingPreparationWriter preparation(options);
  if (!options.distributed_worker && training_devices(options).size() > 1) {
    throw std::runtime_error(
        "multi-GPU RF-DETR training requires one materialized worker request per selected "
        "partition");
  }
  const int requested_train_lanes = training_execution_lanes(options);
  auto runtime_config =
      resolve_runtime_config(options.workers, requested_train_lanes, options.prefetch_factor,
                             options.cpu_affinity, options.device_id, options.numa_node);
  RuntimeContext train_runtime(runtime_config, ObjectiveWorkspaces::Required);
  const auto& placement = train_runtime.execution().placement;
  mmltk::common::system::ScopedExecutionPolicy boundary_policy(
      {train_runtime.lane_cpus(), {}, 0, placement.numa_node, -10, false});
  preparation.Stage(TrainingPreparationStage::Distributed);
  DistributedContext distributed = make_distributed_context(options);
  const bool main_process = is_rank_zero(distributed);
  /// Uses a monotonic clock for optional admission, training and publication measurements.
  using Clock = std::chrono::steady_clock;
  const auto stamp = [&] {
    return measurement ? Clock::now() : Clock::time_point{};
  };
  const auto elapsed = [](Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
  };
  torch::Tensor stop_vote;
  const auto barrier = [&](bool cancelled = false) {
    const auto before = stamp();
    cancelled = cancelled || stop.stop_requested();
    if (distributed.enabled) {
      if (!stop_vote.defined())
        stop_vote = torch::empty({1}, torch::TensorOptions()
                                          .dtype(torch::kInt32)
                                          .device(torch_cuda::cuda_device(options.device_id)));
      stop_vote.fill_(cancelled ? 1 : 0);
      distributed_all_reduce_tensor(distributed, stop_vote);
      cancelled = stop_vote.item<std::int32_t>() != 0;
    }
    if (measurement)
      measurement->barrier_seconds += elapsed(before);
    if (cancelled)
      throw TrainingCancelled{};
  };
  // A rank doing local admission, evaluation or publication drains its work
  // before announcing Stop. Every peer participates in the same decision.
  const auto local_turn = [&](bool participate, auto&& work) {
    bool cancelled = false;
    if (participate)
      try {
        check_stop();
        work();
      } catch (const TrainingCancelled&) {
        cancelled = true;
      } catch (const data::ReadCancelled&) {
        if (!stop.stop_requested())
          throw;
        cancelled = true;
      } catch (const ArtifactPublicationCancelled&) {
        if (!stop.stop_requested())
          throw;
        cancelled = true;
      }
    barrier(cancelled);
  };
  TrainingSessionManifest session;
  std::mutex failure_mutex;
  std::stop_source source_stop;
  std::stop_callback interrupt_reads(stop, [&] { source_stop.request_stop(); });
  std::optional<TrainingFailure> first_cause;
  const auto report_failure = [&](std::uint64_t model_id, std::exception_ptr failure) {
    std::lock_guard lock(failure_mutex);
    if (first_cause)
      return;
    std::string detail;
    try {
      std::rethrow_exception(failure);
    } catch (const std::exception& error) {
      detail = error.what();
    } catch (...) {
      detail = "unknown training model failure";
    }
    if (detail.size() > 65536)
      detail.resize(65536);
    TrainingFailure cause{session.session_id, model_id, 1, std::move(detail)};
    try {
      first_cause = claim_training_failure(distributed, cause);
    } catch (...) {
      first_cause = std::move(cause);
    }
    source_stop.request_stop();
  };
  bool abort_requested = false;
  const auto fail_attempt = [&](std::uint64_t model_id) {
    if (abort_requested)
      return;
    report_failure(model_id, std::current_exception());
    abort_requested = true;
    distributed_abort(distributed);
  };
  TrainingMetricProgress latest;
  const auto submit = [&](TrainingMetricProgress progress, TrainingRecordRole role,
                          EvaluatedWeights weights = EvaluatedWeights::Ordinary) {
    progress.full_checkpoint_path = last_checkpoint_path;
    writer->Submit(std::move(progress), role, weights);
  };
  TrainRunResult result;
  std::uint64_t active_model = 0;
  const auto activate = [&](std::uint64_t id) {
    active_model = id;
    distributed.SetOrigin(session.session_id, id);
  };
  try {
    if (options.from_scratch && options.encoder_weights_path.empty())
      throw std::invalid_argument("scratch training requires a resolved encoder path");
    agree_training_topology(distributed, options.device_id);
    if (distributed.enabled)
      mmltk::common::logging::log_if_enabled("rfdetr.training", spdlog::level::trace, [&](auto& log) {
        const auto& member = options.worker_plan.at(distributed.rank);
        log.trace(
            R"({{"event":"training.worker","rank":{},"local_rank":{},"world_size":{},"device":{},"uuid":"{}","numa_node":{},"affinity":"{}","workers":{},"transport":"{}"}})",
            member.rank, member.local_rank, member.world_size, member.device_id, member.gpu_uuid,
            member.numa_node, member.cpu_affinity, member.worker_budget,
            mmltk::frameworks::reflection::enum_name(options.transport));
      });
    agree_training_request(distributed, options);
    barrier();
    TrainingSourceAdmission sources(options, distributed);
    // Every trajectory turn launches collectives on this guarded session stream.
    torch_cuda::TorchCudaDeviceGuard device_guard(
        torch_cuda::checked_device_index(options.device_id));
    const int train_lane_count = train_runtime.split().lane_threads;
    // RF-DETR returns loss/K and Lightning's accumulation closure divides by K
    // again. Keep this common loop scale independent of criterion normalization.
    auto execution_facts = derive_execution_facts(options, 0);
    execution_facts.admitted_capacity = train_lane_count;
    const auto admitted_microbatches =
        static_cast<std::size_t>(execution_facts.microbatches_per_attempt);
    const std::size_t local_batch_size = partition.slice(distributed.rank).count;
    ScopedRuntimeContext worker_scope(&train_runtime);
    std::shared_ptr<mmltk::common::concurrency::WorkerPool> reader_pool;
    if (main_process && options.deployment && options.deployment->calibration &&
        options.deployment->calibration->source == CalibrationSource::TrainingSplit)
      calibration_split.emplace(sources.calibration());
    auto make_loader_config_for = [&](const std::filesystem::path& compiled_path,
                                      size_t loader_batch_size, int prefetch_factor,
                                      bool training) {
      auto config = make_loader_config(compiled_path.string(), loader_batch_size, false,
                                       prefetch_factor, train_runtime.split().gather_threads,
                                       train_runtime.loader_affinity_string(), options.device_id,
                                       static_cast<uint64_t>(options.seed));
      config.loading = options;
      config.stop = source_stop.get_token();
      config.operation_rank = static_cast<unsigned>(distributed.rank);
      config.execution = train_runtime.execution();
      config.execution->placement.cpus = train_runtime.loader_cpus();
      config.reader_pool = reader_pool;
      config.source = sources.open(config.compiled_path, *reader_pool);
      config.drop_last = training;
      config.stage_annotations = training;
      config.compatible_shards = training && distributed.enabled;
      return config;
    };
    const size_t val_batch_size =
        options.val_batch_size > 0 ? options.val_batch_size : options.batch_size;
    barrier();
    preparation.Stage(TrainingPreparationStage::Dataset);
    reader_pool = std::make_shared<mmltk::common::concurrency::WorkerPool>(
        std::max(1, train_runtime.split().gather_threads), train_runtime.loader_cpus(),
        "rfdetr-read",
        static_cast<std::size_t>(options.prefetch_factor) *
            (options.lane_configuration.models.size() + 3U),
        &placement, true);
    std::unique_ptr<data::DatasetLoader> admission_loader;
    local_turn(true, [&] {
      admission_loader = std::make_unique<data::DatasetLoader>(make_loader_config_for(
          options.train_compiled_path, std::max<std::size_t>(1, local_batch_size),
          options.prefetch_factor, true));
    });
    auto& train_loader = *admission_loader;
    const auto train_catalog = train_loader.class_catalog();
    preparation.Stage(TrainingPreparationStage::Sampling);
    // Exchange only immutable admission metadata, once before any training draw.
    // Each rank owns one disjoint SUM entry, including the full-width shard mask.
    std::vector<std::int64_t> storage(static_cast<std::size_t>(distributed.world_size));
    storage.at(distributed.rank) =
        std::bit_cast<std::int64_t>(train_loader.reader().admitted_shards());
    if (distributed.enabled) {
      auto admitted = torch::from_blob(storage.data(), {static_cast<std::int64_t>(storage.size())},
                                       torch::kInt64)
                          .to(torch_cuda::cuda_device(options.device_id));
      distributed_all_reduce_tensor(distributed, admitted);
      const auto host = admitted.to(torch::kCPU);
      std::copy_n(host.data_ptr<std::int64_t>(), storage.size(), storage.begin());
    }
    std::vector<std::uint64_t> rank_shards;
    rank_shards.reserve(storage.size());
    for (const auto mask : storage)
      rank_shards.push_back(std::bit_cast<std::uint64_t>(mask));
    TrainingDataPlan data_plan(train_loader, options, reader_pool.get(), rank_shards);
    // Admit every logical model before training publishes or updates any state.
    std::vector<std::shared_ptr<const TrainingEpochDraws>> schedules(data_plan.shards().size());
    const auto admit_schedule =
        [&](std::size_t index,
            std::uint64_t epoch) -> const std::shared_ptr<const TrainingEpochDraws>& {
      auto& draws = schedules.at(index);
      if (!draws || draws->epoch != epoch)
        draws = data_plan.epoch(index, epoch);
      return draws;
    };
    for (std::size_t index = 0; index < schedules.size(); ++index)
      admit_schedule(index, 0);
    const auto initial_microbatches = schedules.front()->microbatches;
    std::unique_ptr<mmltk::backend::data::DatasetLoader> val_loader;
    preparation.Stage(TrainingPreparationStage::Dataset);
    local_turn(main_process, [&] {
      val_loader = std::make_unique<data::DatasetLoader>(make_loader_config_for(
          options.val_compiled_path, val_batch_size, options.prefetch_factor, false));
    });
    const auto validation_info = sources.inspect(options.val_compiled_path);
    const std::uint32_t val_max_instances = validation_info.max_instances_per_image;
    std::optional<mmltk::backend::data::CompiledDatasetInfo> test_info;
    if (!options.test_compiled_path.empty()) {
      test_info = sources.inspect(options.test_compiled_path);
    }
    TrainingDatasetLimits dataset_limits;
    dataset_limits.train_max_instances = train_loader.max_instances_per_image();
    dataset_limits.val_max_instances = val_max_instances;
    if (test_info.has_value()) {
      dataset_limits.test_max_instances = test_info->max_instances_per_image;
    }
    dataset_limits.largest_max_instances =
        std::max(dataset_limits.train_max_instances, dataset_limits.val_max_instances);
    if (dataset_limits.test_max_instances.has_value()) {
      dataset_limits.largest_max_instances =
          std::max(dataset_limits.largest_max_instances, *dataset_limits.test_max_instances);
    }
    std::optional<TrainingSessionAdmission> resumed;
    barrier();
    if (!options.resume_path.empty()) {
      // Rank zero admits every referenced archive before peers receive the admission
      // turn. All ranks retain immutable generation leases while staging live state.
      const auto admit = [&] {
        resumed.emplace(options.resume_path, stop);
      };
      local_turn(main_process, admit);
      if (distributed.enabled)
        local_turn(!main_process, admit);
      if (resumed->plan().plan_hash != data_plan.hash() ||
          resumed->plan().shards != data_plan.shards())
        throw std::runtime_error("resume data plan differs from compiled membership");
    }
    preparation.Stage(TrainingPreparationStage::Checkpoint);
    const auto source_checkpoint =
        resumed ? std::filesystem::canonical(options.resume_path).parent_path() /
                      resumed->manifest().models.front().path
                : options.weights_path;
    if (train_loader.image_width() != train_loader.image_height())
      throw std::runtime_error("train compiled RF-DETR input must be square");
    std::optional<ResolvedModelState> transferred;
    ResolvedModelArtifacts artifacts;
    if (resumed) {
      local_turn(true, [&] {
        artifacts = resolve_admitted_model_artifacts(
            resumed->model(0), source_checkpoint, options.preset_name,
            static_cast<int>(train_loader.image_width()), {}, stop);
      });
    } else if (options.from_scratch) {
      const auto* preset = find_preset_catalog_entry(options.preset_name);
      if (!preset)
        throw std::invalid_argument("scratch training requires a known preset");
      artifacts.preset_name = std::string(preset->preset_name);
      artifacts.model_id = artifacts.preset_name;
      artifacts.input_kind = "encoder-pretraining";
      artifacts.config = native_config_from_preset(*preset);
      artifacts.config.resolution = static_cast<int>(train_loader.image_width());
      artifacts.automatic_num_queries_cap = artifacts.config.num_queries;
      artifacts.source_num_queries = artifacts.config.num_queries;
      artifacts.source_num_select = artifacts.config.num_select;
    } else {
      local_turn(true, [&] {
        transferred = resolve_model_state(source_checkpoint, options.preset_name,
                                          static_cast<int>(train_loader.image_width()),
                                          options.class_layout_path, {}, stop);
      });
      artifacts = transferred->artifacts;
    }
    auto original_descriptor =
        resumed
            ? std::filesystem::path(resumed->continuation(0).values.training_original_descriptor)
            : options.class_layout_path;
    if (!resumed)
      apply_stock_training_coefficients(artifacts.config);
    artifacts.config.training_supervision = options.training_supervision;
    dataset_limits.automatic_num_queries_cap = checked_cast<std::size_t>(
        artifacts.automatic_num_queries_cap, "RF-DETR automatic query cap exceeds size_t");
    const ResolvedDatasetLimit required_query_limit = resolve_dataset_query_limit(
        dataset_limits.largest_max_instances, 0U, dataset_limits.automatic_num_queries_cap);
    const ResolvedDatasetLimit requested_query_limit =
        resolve_dataset_query_limit(dataset_limits.largest_max_instances, options.num_queries,
                                    dataset_limits.automatic_num_queries_cap);
    dataset_limits.required_num_queries = required_query_limit.as_size;
    dataset_limits.requested_override = options.num_queries != 0U;
    if (training_supervision_enabled(artifacts.config.training_supervision) &&
        (train_loader.num_classes() == 0 ||
         train_loader.num_classes() >=
             static_cast<std::uint32_t>(std::numeric_limits<int>::max()))) {
      throw std::runtime_error(
          "feature-active RF-DETR supervision requires a representable nonempty object-class "
          "catalog");
    }
    const int dataset_output_classes = rfdetr_output_class_count(train_loader.num_classes());
    if (!options.resume_path.empty()) {
      const auto& resume_checkpoint = resumed->model(0);
      if (artifacts.class_layout != native_training_class_layout(*train_catalog))
        throw std::runtime_error("resume class layout does not match ordered compiled catalog");
      if (resume_checkpoint.metadata.num_classes > 0 &&
          resume_checkpoint.metadata.num_classes != static_cast<int64_t>(dataset_output_classes)) {
        throw std::runtime_error(
            "resume checkpoint class count does not match compiled dataset class count");
      }
      const std::size_t stored_queries = checked_cast<std::size_t>(
          resume_checkpoint.metadata.num_queries, "resume checkpoint query count exceeds size_t");
      if (dataset_limits.requested_override && requested_query_limit.as_size != stored_queries) {
        throw std::runtime_error("resume preserves checkpoint query count " +
                                 std::to_string(stored_queries) +
                                 "; requested query override resolves to " +
                                 std::to_string(requested_query_limit.as_size));
      }
      artifacts.config.num_queries =
          checked_cast<int>(stored_queries, "resume query count exceeds int");
      artifacts.config.num_select = checked_cast<int>(resume_checkpoint.metadata.num_select,
                                                      "resume selection count exceeds int");
      dataset_limits.resolved_num_queries = stored_queries;
      dataset_limits.query_source = "resume";
      dataset_limits.automatic = false;
    } else {
      artifacts.config.num_queries = requested_query_limit.as_int;
      artifacts.config.num_select = requested_query_limit.as_int;
      dataset_limits.resolved_num_queries = requested_query_limit.as_size;
      dataset_limits.query_source = requested_query_limit.automatic ? "automatic" : "explicit";
      dataset_limits.automatic = requested_query_limit.automatic;
    }
    artifacts.config.num_classes = dataset_output_classes;
    artifacts.class_layout = native_training_class_layout(*train_catalog);
    if (artifacts.config.has_keypoints()) {
      if (!train_catalog->has_keypoints())
        throw std::invalid_argument("keypoint training requires a dataset joint schema");
      auto counts = native_training_keypoint_counts(*train_catalog);
      if (resumed && counts != artifacts.config.keypoints_per_class)
        throw std::invalid_argument("Resume keypoint schema topology differs");
      artifacts.config.keypoints_per_class = std::move(counts);
    }
    if (!native_model_config_valid(artifacts.config))
      throw std::invalid_argument("resolved training model topology is invalid");
    if (!training_supervision_model_config_valid(artifacts.config)) {
      throw std::runtime_error(
          "resolved RF-DETR model is incompatible with the requested training supervision");
    }
    if (training_supervision_enabled(artifacts.config.training_supervision) &&
        !training_supervision_query_layout_valid(
            artifacts.config.training_supervision,
            static_cast<std::size_t>(artifacts.config.num_queries),
            static_cast<std::size_t>(artifacts.config.group_detr),
            static_cast<std::size_t>(dataset_limits.largest_max_instances))) {
      throw std::runtime_error("resolved RF-DETR training supervision query capacity is unsafe");
    }
    mmltk::common::logging::profile_set_value("rfdetr.train.dataset.train_max_instances",
                                              dataset_limits.train_max_instances);
    mmltk::common::logging::profile_set_value("rfdetr.train.dataset.val_max_instances",
                                              dataset_limits.val_max_instances);
    mmltk::common::logging::profile_set_value("rfdetr.train.dataset.test_max_instances",
                                              dataset_limits.test_max_instances.value_or(0U));
    mmltk::common::logging::profile_set_value("rfdetr.train.dataset.largest_max_instances",
                                              dataset_limits.largest_max_instances);
    mmltk::common::logging::profile_set_value("rfdetr.train.resolved_num_queries",
                                              dataset_limits.resolved_num_queries);
    mmltk::common::logging::profile_set_value("rfdetr.train.required_num_queries",
                                              dataset_limits.required_num_queries);
    mmltk::common::logging::profile_set_value("rfdetr.train.automatic_num_queries_cap",
                                              dataset_limits.automatic_num_queries_cap);
    mmltk::common::logging::profile_set_value("rfdetr.train.query_override",
                                              dataset_limits.requested_override ? 1U : 0U);
    const auto validate_loader = [train_catalog, &artifacts](
                                     const mmltk::backend::data::DatasetLoader& loader,
                                     const char* split) {
      if (loader.image_width() != static_cast<uint32_t>(artifacts.config.resolution) ||
          loader.image_height() != static_cast<uint32_t>(artifacts.config.resolution)) {
        throw std::runtime_error(std::string(split) +
                                 " compiled resolution does not match RF-DETR input size");
      }
      if (!loader.class_catalog()->ordered_equal(*train_catalog)) {
        throw std::runtime_error(
            "ordered compiled class catalog mismatch across train/val/test splits");
      }
    };
    if (!val_loader && !validation_info.class_catalog->ordered_equal(*train_catalog))
      throw std::runtime_error("ordered validation class catalog mismatch");
    validate_loader(train_loader, "train");
    if (val_loader) {
      validate_loader(*val_loader, "val");
    }
    if (test_info.has_value()) {
      if (test_info->width != static_cast<std::uint32_t>(artifacts.config.resolution) ||
          test_info->height != static_cast<std::uint32_t>(artifacts.config.resolution)) {
        throw std::runtime_error("test compiled resolution does not match RF-DETR input size");
      }
      if (!test_info->class_catalog->ordered_equal(*train_catalog)) {
        throw std::runtime_error(
            "ordered compiled class catalog mismatch across train/val/test splits");
      }
    }
    torch::manual_seed(static_cast<std::uint64_t>(options.seed));
    const auto resolved_signature =
        training_configuration_identity(artifacts.config, artifacts.class_layout, 2);
    const auto admitted_signature =
        resumed && resumed->manifest().identity_schema == 1
            ? training_configuration_identity(artifacts.config, artifacts.class_layout, 1)
            : resolved_signature;
    agree_training_text(distributed, "resolved-model", resolved_signature);
    agree_training_text(
        distributed, "data-plan",
        std::to_string(data_plan.hash()) + ":" + std::to_string(initial_microbatches));
    barrier();
    preparation.Stage(TrainingPreparationStage::Model);
    auto common = std::make_shared<NativeRfDetrModel>(artifacts.config, artifacts.class_layout);
    common->initialize_training_supervision(static_cast<std::uint64_t>(options.seed));
    agree_model_inventory(distributed, *common, "initialized-cpu-inventory");
    barrier();
    preparation.Stage(TrainingPreparationStage::Weights);
    if (options.from_scratch) {
      // Only rank zero decodes and adapts the agreed immutable source. Peers agree
      // the canonical lineage after admission and receive all model values below.
      const auto& asset = *find_encoder_pretraining_asset(artifacts.config.backbone.kind);
      artifacts.encoder_pretraining = encoder_pretraining_provenance(asset);
      std::exception_ptr import_failure;
      if (main_process)
        try {
          artifacts.encoder_pretraining =
              initialize_encoder_pretraining(*common, options.encoder_weights_path).provenance;
        } catch (...) {
          import_failure = std::current_exception();
          report_failure(active_model, import_failure);
        }
      if (distributed.enabled) {
        // Publish the admission outcome while rank zero still participates. Local
        // communicator abort alone cannot retire a peer's next unpaired collective.
        auto admitted = torch::tensor(import_failure ? 0 : 1,
                                      torch::TensorOptions()
                                          .dtype(torch::kInt32)
                                          .device(torch_cuda::cuda_device(options.device_id)));
        distributed_all_reduce_tensor(distributed, admitted);
        if (admitted.item<std::int32_t>() != distributed.world_size) {
          if (import_failure)
            std::rethrow_exception(import_failure);
          throw TrainingPeerCancelled{};
        }
      }
      if (import_failure)
        std::rethrow_exception(import_failure);
      std::array<std::byte, mmltk::frameworks::serialization::reflected_maximum_cbor_bytes<
                                EncoderPretrainingProvenance>()>
          scratch;
      const auto provenance = mmltk::frameworks::serialization::reflected_json(
                                  *artifacts.encoder_pretraining, scratch,
                                  {.max_bytes = scratch.size(), .max_items = 32, .max_depth = 4})
                                  .dump();
      agree_training_text(distributed, "encoder-pretraining", provenance);
    }
    common->to(mmltk::backend::ml::cuda::cuda_device(options.device_id));
    if (transferred) {
      const auto loaded = load_training_model_weights(
          *common, transferred->model_state, supervision_route(options.training_supervision));
      if (main_process) {
        mmltk::common::logging::info([&](auto& logger) {
          logger.info(
              "rfdetr weights: loaded={} initialized={} missing={} unexpected={} incompatible={} "
              "input={}",
              loaded.loaded_names.size(), loaded.initialized_names.size(),
              loaded.missing_names.size(), loaded.unexpected_names.size(),
              loaded.incompatible_names.size(), source_checkpoint.string());
        });
        mmltk::common::logging::warn([&](auto& logger) {
          for (const auto& name : loaded.missing_names)
            logger.warn("  missing: {}", name);
          for (const auto& name : loaded.unexpected_names)
            logger.warn("  unexpected: {}", name);
        });
      }
    }
    preparation.Stage(TrainingPreparationStage::Synchronization);
    barrier();
    broadcast_training_model(distributed, *common);
    const auto precision = agree_training_precision(distributed, options.device_id,
                                                    options.precision, options.fused_optimizer);
    if (main_process)
      mmltk::common::logging::info([&](auto& logger) {
        logger.info(
            "rfdetr train session runtime: torch={} autocast={} models={} logical_train_lanes={} "
            "admitted_train_workers={} requested_validation_lanes={} "
            "loader_threads={} gather_threads={} cpu_threads={} global_microbatch_images={} "
            "microbatches_per_model_attempt={} effective_batch_per_model={} "
            "aggregate_round_images={} "
            "train_max_instances={} val_max_instances={} test_max_instances={} query_source={} "
            "num_queries={} automatic_query_cap={} query_override={}",
            TORCH_VERSION, evaluation_precision_name(precision.autocast_dtype),
            data_plan.shards().size(), options.lanes, train_lane_count, options.validation_lanes,
            train_runtime.split().loader_threads, train_runtime.split().gather_threads,
            train_runtime.split().cpu_threads, options.batch_size,
            execution_facts.microbatches_per_attempt, execution_facts.effective_batch_per_model,
            execution_facts.aggregate_round_images, dataset_limits.train_max_instances,
            dataset_limits.val_max_instances, dataset_limits.test_max_instances.value_or(0U),
            dataset_limits.query_source, dataset_limits.resolved_num_queries,
            dataset_limits.automatic_num_queries_cap,
            dataset_limits.requested_override ? "true" : "false");
      });
    if (resumed && resumed->manifest().precision != options.precision)
      throw std::runtime_error(
          "Resume precision is incompatible with saved optimizer/scaler state");
    const auto share_identity = [&](std::string value, std::size_t bytes) {
      if (!main_process)
        value.assign(bytes, '0');
      if (value.size() != bytes)
        throw std::logic_error("training identity has an invalid extent");
      auto buffer =
          torch::from_blob(value.data(), {static_cast<std::int64_t>(bytes)}, torch::kUInt8)
              .clone()
              .to(mmltk::backend::ml::cuda::cuda_device(options.device_id));
      broadcast_training_tensors(distributed, {buffer});
      const auto host = buffer.cpu();
      return std::string(static_cast<const char*>(host.const_data_ptr()), bytes);
    };
    const auto initialization =
        resumed
            ? resumed->manifest().initialization
            : share_identity(main_process ? native_state_fingerprint(collect_module_state(*common))
                                          : std::string{},
                             64);
    const auto dataset_fingerprint = [&](const data::CompiledDataset& source, bool historical) {
      return training_dataset_identity(
          source.source_header(), sources.snapshot(source.path()),
          historical ? admitted_signature : resolved_signature,
          historical ? std::span<const std::byte>{} : source.source_metadata_bytes());
    };
    const auto source_fingerprint = [&](const data::DatasetLoader* loader, bool historical) {
      return main_process ? dataset_fingerprint(*loader->compiled_source(), historical)
                          : std::string{};
    };
    // The compiled header and admitted file generation already identify each
    // source. Starting training must not scan image or mask payloads for a hash.
    const auto configuration_fingerprint =
        share_identity(source_fingerprint(&train_loader, false), 64);
    const auto validation_fingerprint =
        options.val_compiled_path == options.train_compiled_path
            ? configuration_fingerprint
            : share_identity(source_fingerprint(val_loader.get(), false), 64);
    session = resumed ? resumed->manifest() : TrainingSessionManifest{};
    if (!resumed) {
      session.session_id =
          share_identity(main_process ? training_artifact_identity() : std::string{}, 32);
      distributed.SetOrigin(session.session_id, active_model);
      session.initialization = initialization;
      session.configuration = configuration_fingerprint;
      session.validation = validation_fingerprint;
      session.precision = options.precision;
    }
    session.request =
        reusable_train_request(options, resumed ? &resumed->manifest().request : nullptr);
    if (resumed) {
      const bool historical = session.identity_schema == 1;
      const auto admitted_configuration =
          historical ? share_identity(source_fingerprint(&train_loader, true), 64)
                     : configuration_fingerprint;
      const auto admitted_validation =
          historical ? (options.val_compiled_path == options.train_compiled_path
                            ? admitted_configuration
                            : share_identity(source_fingerprint(val_loader.get(), true), 64))
                     : validation_fingerprint;
      if (session.configuration != admitted_configuration)
        throw std::runtime_error("Resume training data/model configuration differs");
      if (session.validation != admitted_validation)
        throw std::runtime_error("Resume validation split/configuration differs");
      // Only verified identities normalize. Original immutable manifests and file
      // proofs remain retained by the session admission through publication.
      session.identity_schema = 2;
      session.configuration = configuration_fingerprint;
      session.validation = validation_fingerprint;
      for (auto& entry : session.models)
        if (entry.best) {
          entry.best->configuration = configuration_fingerprint;
          entry.best->validation = validation_fingerprint;
        }
    }
    latest.session_id = session.session_id;
    latest.scope = TrainingRecordScope::Session;
    result.artifacts = artifacts;
    result.gpu_augmentation = options.gpu_augmentation;
    result.output_dir = options.output_dir;
    result.checkpoint_path = options.output_dir / kTrainingSessionFile;
    barrier();
    preparation.Stage(TrainingPreparationStage::Optimizers);
    std::vector<std::unique_ptr<TrainingModel>> models;
    // Keep trajectories alive until their first failure is published and their
    // communicator is aborted. Their GPU retirement may otherwise wait behind
    // a peer collective that this failing rank will never enter.
    try {
      models.reserve(data_plan.shards().size());
      const auto detection = DetectionConfig::from_model(artifacts.config, distributed.world_size,
                                                         options.compilation_mode);
      auto physical_workers = std::make_shared<mmltk::common::concurrency::WorkerPool>(
          static_cast<std::size_t>(train_lane_count), train_runtime.lane_cpus(), "rfdtrtlane",
          static_cast<std::size_t>(train_lane_count), &train_runtime.execution().placement, false);
      const bool periodic = options.lane_configuration.mode == TrainLaneMode::PeriodicAveraging;
      // Scheduled evaluation uses the training owner. Selection and final test
      // consume the published architecture without training-only supervision.
      auto deployment_config = artifacts.config;
      deployment_config.training_supervision = {};
      const auto evaluation_runtime = [&](const TrainRequest& request, bool test,
                                          std::unique_ptr<data::DatasetLoader> loader = {}) {
        if (!loader) {
          const auto& path = test ? request.test_compiled_path : request.val_compiled_path;
          loader = std::make_unique<data::DatasetLoader>(
              make_loader_config_for(path, val_batch_size, request.prefetch_factor, false));
        }
        if (test)
          validate_loader(*loader, "test");
        return std::make_unique<TrainingValidationRuntime>(
            request, train_runtime, std::move(loader), val_batch_size,
            artifacts.config.has_keypoints() ? EvaluationMetricSet::BBoxAndKeypoint
            : detection.include_masks        ? EvaluationMetricSet::BBoxAndMask
                                             : EvaluationMetricSet::BBox,
            artifacts.config.num_select, dataset_limits.automatic);
      };
      const auto create_model = [&](const TrainRequest& request,
                                    const TrainingBatchPartition& batches, std::size_t index,
                                    std::shared_ptr<NativeRfDetrModel> native,
                                    std::shared_ptr<const TrainingEpochDraws> draws,
                                    bool isolated = false) {
        native->configure_supervision_timing(SupervisionTimingSetup{
          mmltk::backend::ml::cuda::cuda_device(options.device_id), admitted_microbatches,
          mmltk::common::logging::profile_enabled()});
        const auto count =
            data_plan.storage_capacities(batches, request.automatic_batches).at(distributed.rank);
        std::unique_ptr<data::DatasetLoader> loader;
        local_turn(true, [&] {
          loader = !isolated && admission_loader && count == local_batch_size
                       ? std::move(admission_loader)
                       : std::make_unique<data::DatasetLoader>(make_loader_config_for(
                             options.train_compiled_path, std::max<std::size_t>(1, count),
                             options.prefetch_factor, true));
        });
        return std::make_unique<TrainingModel>(
            request, batches, index, train_runtime, std::move(loader), std::move(native), data_plan,
            std::move(draws), distributed, precision, detection, report_failure);
      };
      const bool profile_batches = requires_training_grant(options);
      TrainingBatchGrant grant;
      std::uint64_t baseline_reserved{};
      if (resumed) {
        const auto& saved = resumed->continuation(0);
        if (options.automatic_batches && saved.configuration.automatic_batches) {
          options.rank_batches = saved.configuration.rank_batches;
          partition = TrainingBatchPartition(options);
        }
        if (requires_training_grant(saved.configuration) != profile_batches)
          throw std::invalid_argument("Resume cannot add or remove a physical placement policy");
        grant = saved.values.batch_grant;
      }
      std::string test_identity;
      if (profile_batches) {
        // Charge the full validation owner inside the trial. Its production
        // instance is constructed after the first remaining-demand check.
        val_loader.reset();
        if (!options.test_compiled_path.empty()) {
          if (main_process) {
            const auto config = make_loader_config_for(options.test_compiled_path, val_batch_size,
                                                       options.prefetch_factor, false);
            test_identity = dataset_fingerprint(*config.source, false);
          }
          test_identity = share_identity(std::move(test_identity), 64);
        }
      }
      const bool initial_grant = profile_batches && grant.card_peak_bytes.empty();
      if (initial_grant) {
        const auto calibration_start = stamp();
        mmltk::common::logging::ScopedProfile calibration{"rfdetr.train.batch_calibration"};
        // Reuse the admitted data and immutable common initialization. Everything
        // mutable (including trajectories, leases and prefetch) dies per vector.
        std::vector<std::shared_ptr<const TrainingEpochDraws>> trial_draws;
        for (const auto& schedule : schedules)
          trial_draws.push_back(detail::batch_trial_draws(*schedule, options.batch_size));
        auto admitted = detail::calibrate_training_batches(
            options, partition, distributed,
            [&](const TrainRequest& trial, const TrainingBatchPartition& trial_batches,
                detail::TrainingBatchTrial& probe) {
              std::vector<std::unique_ptr<TrainingModel>> trials;
              try {
                auto worst_case = trial;
                if (worst_case.unfreeze_encoder_last_epochs)
                  worst_case.freeze_encoder = false;
                for (std::size_t i = 0; i < schedules.size(); ++i) {
                  activate(data_plan.shards()[i].model_id);
                  trials.push_back(create_model(worst_case, trial_batches, i,
                                                make_train_lane_model(*common, options.device_id),
                                                trial_draws[i], true));
                  trials.back()->start(physical_workers, nullptr, &probe);
                  trials.back()->begin_epoch(trial_draws[i]);
                }
                NativeModelAverage trial_average;
                std::vector<std::uint64_t> trial_images(trials.size());
                std::unique_ptr<TrainingValidationRuntime> warmed, test;
                std::unique_ptr<NativeRfDetrModel> selected;
                auto probe_options = trial;
                probe_options.progress_bar = false;
                const auto evaluate_capacity = [&](TrainingValidationRuntime& runtime,
                                                   NativeRfDetrModel& model,
                                                   EvaluationPurpose purpose) {
                  (void)evaluate_model(
                      probe_options, runtime, model, purpose, EvaluatedWeights::Ordinary, 0,
                      std::nullopt, [&](const PhaseTiming&, std::size_t) { check_stop(); }, true);
                };
                probe.measure(
                    [&] {
                      for (std::size_t i = 0; i < trials.size(); ++i) {
                        activate(trials[i]->id());
                        trial_images[i] = trials[i]->attempt(stop);
                        if (!trial_images[i])
                          throw std::runtime_error(
                              "incomplete optimizer work in training batch calibration");
                      }
                    },
                    [&] {
                      // Exercise the true merge and broadcast with optimizer state resident.
                      // Keep the average and validation lanes through the following turns.
                      if (periodic)
                        apply_periodic_average(distributed, trial_average, trials, trial_images);
                      local_turn(main_process, [&] {
                        warmed = evaluation_runtime(probe_options, false);
                        evaluate_capacity(*warmed, trials.front()->model(),
                                          EvaluationPurpose::ScheduledValidation);
                      });
                    });
                for (auto& model : trials)
                  model->end_epoch();
                if (periodic)
                  apply_periodic_average(distributed, trial_average, trials, trial_images);
                for (auto& model : trials) {
                  model->capture_training_banks();
                  model->prepare_evaluation();
                }
                local_turn(main_process, [&] {
                  // A new version replaces clones while the previous ones still exist.
                  evaluate_capacity(*warmed, trials.front()->model(),
                                    EvaluationPurpose::ScheduledValidation);
                  const bool merge_selection =
                      effective_final_policy(options.lane_configuration) != TrainFinalPolicy::Off;
                  if (!options.test_compiled_path.empty())
                    test = evaluation_runtime(probe_options, true);
                  if (merge_selection || test) {
                    selected = std::make_unique<NativeRfDetrModel>(deployment_config,
                                                                   artifacts.class_layout);
                    selected->to(torch_cuda::cuda_device(options.device_id));
                    {
                      // Stage independent device tensors as a published CPU archive load
                      // does. No trial checkpoint, metric or rendered sample is written.
                      auto values = collect_module_state(trials.front()->model());
                      for (auto& value : values)
                        value.tensor = value.tensor.clone();
                      selected->commit_normalized_state(selected->stage_normalized_state(
                          values, detail::NormalizedModelStateAdmission::RequiredCore));
                    }
                    if (merge_selection && trials.front()->active_batch_norm()) {
                      auto loader = std::make_shared<data::DatasetLoader>(
                          make_loader_config_for(options.train_compiled_path, options.batch_size,
                                                 options.prefetch_factor, true));
                      auto values = collect_module_state(*selected);
                      trials.front()->calibrate_selection(*selected, std::move(loader), values);
                    }
                    selected->optimize_for_inference(checked_inference_batch_size(val_batch_size),
                                                     false, options.compilation_mode);
                    if (merge_selection)
                      evaluate_capacity(*warmed, *selected, EvaluationPurpose::SelectionValidation);
                    if (test)
                      evaluate_capacity(*test, *selected, EvaluationPurpose::FinalTest);
                  }
                });
                // Every rank samples here, before any of the overlapping owners retire.
                probe.finish(train_runtime.config().workers);
              } catch (const TrainingCancelled&) {
                source_stop.request_stop();
                throw;
              } catch (...) {
                fail_attempt(active_model);
                throw;
              }
            });
        options.rank_batches = std::move(admitted.counts);
        partition = TrainingBatchPartition(options);
        grant = std::move(admitted.grant);
        grant.test_identity = test_identity;
        if (measurement)
          measurement->calibration_seconds = elapsed(calibration_start);
      }
      if (profile_batches) {
        if (data_plan.storage_capacities(partition, options.automatic_batches)
                .at(distributed.rank) != local_batch_size)
          admission_loader.reset();
        agree_training_request(distributed, options);
        agree_training_grant(distributed, grant);
        detail::require_training_capacity(grant, distributed.rank, train_runtime.config().workers,
                                          test_identity);
        baseline_reserved = detail::training_allocator_residency(options.device_id);
        detail::require_training_memory_grant(options, distributed, grant, baseline_reserved);
        session.request =
            reusable_train_request(options, resumed ? &resumed->manifest().request : nullptr);
      }
      std::unique_ptr<TrainingValidationRuntime> validation;
      local_turn(main_process,
                 [&] { validation = evaluation_runtime(options, false, std::move(val_loader)); });
      const auto model_setup_start = stamp();
      for (std::size_t index = 0; index < data_plan.shards().size(); ++index) {
        barrier();
        activate(data_plan.shards()[index].model_id);
        // All trajectories start from the exact complete common state; stochastic
        // seeds are used only by each trajectory's immutable logical data identities.
        auto native = index == 0 ? common : make_train_lane_model(*common, options.device_id);
        models.push_back(
            create_model(options, partition, index, std::move(native), schedules[index]));
        if (resumed) {
          const auto& saved = resumed->continuation(index);
          models.back()->stage_resume(resumed->model(index), saved,
                                      admit_schedule(index, saved.values.epoch));
          if (const auto& best = session.models[index].best)
            models.back()->remember_candidate(
                TrainingArtifactCandidate{*best, resumed->best_admission(index)});
        }
        models.back()->admit_batch_grant(grant);
      }
      sources.require_unchanged();
      if (resumed)
        local_turn(true, [&] { resumed->require_unchanged(stop); });
      // No live model/optimizer commit occurs until every trajectory passed staging.
      for (auto& trajectory : models) {
        activate(trajectory->id());
        trajectory->commit_resume();
      }
      if (resumed)
        last_checkpoint_path = std::filesystem::absolute(options.resume_path);
      for (auto& trajectory : models) {
        activate(trajectory->id());
        trajectory->start(physical_workers, measurement);
      }
      if (measurement) {
        measurement->model_setup_seconds = elapsed(model_setup_start);
        measurement->admitted_lanes = models.front()->admitted_lanes();
      }
      if (transferred)
        transferred->model_state.release_admission();
      const int start_epoch = resumed ? static_cast<int>(session.epoch) : 0;
      const auto resume_attempt = resumed ? session.attempt_id : std::string{};
      result.last_epoch = start_epoch - 1;
      auto metadata = make_native_checkpoint_metadata(artifacts, dataset_output_classes);
      if (resumed) {
        metadata.source_path = resumed->model(0).metadata.source_path;
        metadata.source_kind = resumed->model(0).metadata.source_kind;
      }
      resumed.reset();
      if (main_process)
        std::filesystem::create_directories(options.output_dir);
      std::unique_ptr<TrainingSessionCheckpoint> checkpoint;
      if (main_process) {
        checkpoint = std::make_unique<TrainingSessionCheckpoint>(options.output_dir);
        TrainingRun run;
        run.run_id = session.session_id;
        run.configuration = session.request;
        run.encoder_pretraining = metadata.encoder_pretraining;
        run.original_weights = metadata.source_path;
        run.original_class_descriptor = original_descriptor;
        run.execution.training = execution_facts;
        run.execution.validation = validation->execution_facts();
        run.execution.dataset_limits = dataset_limits;
        run.execution.worker_plan = options.worker_plan;
        run.execution.rank_batches.assign_range(partition.counts());
        run.execution.card_batches.assign_range(partition.card_totals());
        static_cast<TrainingBatchGrant&>(run.execution) = grant;
        run.execution.active_batch_norm = models.front()->active_batch_norm();
        run.execution.normalization = options.normalization;
        run.execution.training.admitted_capacity = models.front()->admitted_lanes();
        run.class_layout = artifacts.class_layout;
        run.source_checkpoint_attempt_id = resume_attempt;
        run.resume_epoch = start_epoch - 1;
        run.resume_optimizer_step = models.front()->schedule().consumed_attempts;
        writer = std::make_unique<TrainingTelemetryWriter>(std::move(run), options.resume_path);
        session.attempt_id = writer->attempt_id();
        latest.session_id = session.session_id;
        latest.epoch = start_epoch;
        latest.total_epochs = options.epochs;
        latest.total_batches = initial_microbatches;
        latest.total_images = checked_training_product(initial_microbatches, options.batch_size);
        submit(latest, TrainingRecordRole::Boundary);
      }
      TrainingMergeSchedule merge_schedule(options.lane_configuration,
                                           {session.round, session.merge, session.interval_rounds});
      std::vector<std::uint64_t> successful_images(models.size());
      if (!session.models.empty())
        for (std::size_t i = 0; i < models.size(); ++i)
          successful_images[i] = session.models[i].successful_images;
      NativeModelAverage average;
      const auto merge = [&](TrainingMergeBoundary reason) {
        if (!periodic || !merge_schedule.pending())
          return;
        apply_periodic_average(distributed, average, models, successful_images);
        merge_schedule.retire_interval();
        std::ranges::fill(successful_images, 0);
        if (main_process) {
          TrainingMetricProgress event;
          event.phase = TrainingPhase::Merge;
          event.scope = TrainingRecordScope::SynchronizedSession;
          event.session_id = session.session_id;
          event.epoch = mmltk::common::math::checked_cast<int>(
              session.epoch, "training session epoch exceeds progress range");
          event.total_epochs = options.epochs;
          event.round = merge_schedule.state().round;
          event.merge = merge_schedule.state().merge;
          event.merge_boundary = reason;
          submit(std::move(event), TrainingRecordRole::Boundary);
        }
      };
      const auto evaluate_pass = [&](TrainingValidationRuntime& runtime, EvaluationPurpose purpose,
                                     TrainingMetricSource source, auto&& evaluate) {
        check_stop();
        TrainingMetricProgress pass;
        pass.phase = TrainingPhase::Validate;
        pass.evaluation_purpose = purpose;
        pass.session_id = session.session_id;
        pass.scope = source.scope;
        pass.model_id = source.model_id;
        pass.round = merge_schedule.state().round;
        pass.merge = merge_schedule.state().merge;
        // Retained observations still belong to this last epoch. The purpose identifies post-epoch work.
        pass.epoch = result.last_epoch;
        pass.total_epochs = options.epochs;
        pass.rank_local = false;
        pass.total_images = runtime.admitted_images();
        pass.total_batches = mmltk::common::math::checked_cast<std::int64_t>(
            runtime.loader().num_batches(), "evaluation batch count exceeds progress range");
        const auto started_at = std::chrono::steady_clock::now();
        submit(pass, TrainingRecordRole::Boundary, source.weights);
        const auto publish = [&](std::size_t images, std::size_t batches) {
          const auto timing = elapsed_timing(started_at, images);
          pass.completed_images = timing.images;
          pass.completed_batches = static_cast<std::int64_t>(batches);
          pass.elapsed_seconds = timing.seconds;
          pass.images_per_second = timing.img_per_s;
          pass.batches_per_second =
              timing.seconds > 0 ? static_cast<double>(batches) / timing.seconds : 0;
          submit(pass, TrainingRecordRole::Live, source.weights);
        };
        double next_report = 0;
        auto evaluated = evaluate([&](const PhaseTiming& timing, std::size_t batches) {
          check_stop();
          if (batches != 0 && std::cmp_less(batches, pass.total_batches) &&
              timing.seconds >= next_report) {
            publish(timing.images, batches);
            next_report = timing.seconds + 1.0;
          }
        });
        // Evaluation has joined matching, metrics, sample writes, lanes and the borrowed weight scope.
        publish(evaluated.timing.images, runtime.loader().num_batches());
        check_stop();
        return evaluated;
      };
      const TrainingPlanState immutable_plan{data_plan.hash(), data_plan.shards()};
      const auto publish_session = [&](std::vector<TrainingSnapshotPublication>& publications) {
        session.round = merge_schedule.state().round;
        session.merge = merge_schedule.state().merge;
        session.interval_rounds = merge_schedule.state().interval_rounds;
        session.models.clear();
        std::vector<std::shared_ptr<const TrainingArtifactAdmission>> candidate_admissions;
        candidate_admissions.reserve(models.size());
        for (std::size_t i = 0; i < models.size(); ++i) {
          const auto& best = models[i]->best();
          session.models.push_back({models[i]->id(),
                                    {},
                                    {},
                                    successful_images[i],
                                    best ? std::optional{best->artifact} : std::nullopt});
          if (best)
            candidate_admissions.push_back(best->admission);
        }
        checkpoint->publish(
            session, immutable_plan,
            [&](const std::filesystem::path& destination, std::size_t index) {
              models[index]->save_resume(destination, metadata, session.attempt_id,
                                         original_descriptor, session.request);
            },
            candidate_admissions);
        for (auto& publication : publications)
          publication.finish();
        last_checkpoint_path = checkpoint->path();
      };
      std::optional<TrainingWindowSampler> windows;
      if (measurement)
        windows.emplace(options.device_id, *measurement);
      std::uint64_t history_size = 0;
      const auto retain_epoch = [&](const TrainingMetricProgress& progress) {
        if (result.history.size() == result.history.capacity())
          result.history.erase(result.history.begin());
        result.history.push_back(progress);
        mmltk::common::logging::info([&](auto& logger) {
          logger.info(
              "epoch {} model {} weights {} stats: train_loss={:.6f} bbox_ap={:.4f} mask_ap={}",
              progress.epoch + 1, progress.model_id,
              progress.artifact->weights == EvaluatedWeights::Ema ? "ema" : "ordinary",
              progress.train_loss, progress.val->bbox.ap, formatted_mask_ap(*progress.val));
        });
        ++history_size;
      };
      for (int epoch = start_epoch; epoch < options.epochs; ++epoch) {
        barrier();
        mmltk::common::logging::ScopedProfile profile_epoch{"rfdetr.train.epoch"};
        result.last_epoch = epoch;
        session.epoch = epoch;
        // Admit every model's complete window before entering any model's epoch.
        for (std::size_t i = 0; i < models.size(); ++i)
          admit_schedule(i, epoch);
        for (std::size_t i = 0; i < models.size(); ++i) {
          activate(models[i]->id());
          agree_training_text(
              distributed, "epoch-model",
              std::to_string(active_model) + ":" + std::to_string(schedules[i]->microbatches));
          models[i]->begin_epoch(schedules[i], profile_batches && epoch == start_epoch);
        }
        if (initial_grant && epoch == start_epoch) {
          for (auto& model : models)
            model->capture_training_banks();
          barrier();
          local_turn(main_process, [&] {
            std::vector<TrainingSnapshotPublication> publications;
            publications.reserve(models.size());
            for (auto& model : models)
              publications.push_back(model->begin_publication());
            publish_session(publications);
          });
        }
        if (profile_batches && epoch == start_epoch) {
          detail::require_training_memory_grant(options, distributed, grant, baseline_reserved);
          for (auto& model : models)
            model->begin_draws();
        }
        std::unique_ptr<spdmon::ProgressBar> progress;
        if (main_process && options.progress_bar) {
          std::uint64_t total = 0, completed = 0;
          for (const auto& model : models) {
            const auto state = model->progress(TrainingPhase::Train);
            total = mmltk::common::math::checked_add(total, state.total_images,
                                                     "session progress image overflow");
            completed = mmltk::common::math::checked_add(completed, state.completed_images,
                                                         "session progress image overflow");
          }
          progress = std::make_unique<spdmon::ProgressBar>(
              phase_progress_label("train", epoch, options.epochs), total, "img");
          progress->add(completed);
          progress->set_postfix("cl=warming, bl=warming, l=warming");
        }
        if (windows)
          windows->start_epoch();
        const auto train_start = stamp();
        std::vector last_live(models.size(),
                              std::chrono::steady_clock::now() - std::chrono::seconds(1));
        for (;;) {
          bool attempted = false;
          // Current-turn capacity is exclusive: its P slots are reserved. There is
          // no speculative spare admission, so a peer can never starve its counts.
          for (std::size_t i = 0; i < models.size(); ++i) {
            activate(models[i]->id());
            if (models[i]->exhausted())
              continue;  // deterministic idle slot on every rank
            attempted = true;
            if (windows)
              windows->start_attempt();
            const auto images = models[i]->attempt(stop);
            if (windows)
              windows->complete_attempt(execution_facts.effective_batch_per_model, images != 0);
            successful_images[i] = mmltk::common::math::checked_add(
                successful_images[i], images, "merge successful-image counter overflow");
            if (progress) {
              progress->add(execution_facts.effective_batch_per_model);
              const auto state = models[i]->progress(TrainingPhase::Train);
              if (state.completed_batches % std::max(1, options.print_freq) == 0 ||
                  models[i]->exhausted())
                progress->set_postfix(
                    "model=" + std::to_string(models[i]->id()) + " " +
                    train_progress_postfix(state.class_loss, state.box_loss, state.train_loss,
                                           state.step_class_loss, state.step_box_loss,
                                           state.step_loss, state.images_per_second,
                                           state.optimizer_steps, state.steps_per_epoch));
            }
            if (main_process &&
                std::chrono::steady_clock::now() - last_live[i] >= std::chrono::seconds(1)) {
              latest = models[i]->progress(TrainingPhase::Train);
              latest.session_id = session.session_id;
              latest.round = merge_schedule.state().round;
              submit(latest, TrainingRecordRole::Live);
              last_live[i] = std::chrono::steady_clock::now();
            }
          }
          if (!attempted)
            break;
          if (merge_schedule.finish_round(true))
            merge(TrainingMergeBoundary::Rounds);
        }
        if (progress)
          progress->close();
        if (windows)
          windows->finish_epoch();
        for (auto& model : models)
          model->end_epoch();
        merge(TrainingMergeBoundary::Epoch);
        if (measurement)
          measurement->training_seconds += elapsed(train_start);
        for (auto& model : models) {
          activate(model->id());
          model->capture_training_banks();
          const auto evaluation_start = stamp();
          model->prepare_evaluation();
          if (measurement && model->active_batch_norm())
            measurement->recalibration_seconds += elapsed(evaluation_start);
        }
        barrier();
        local_turn(main_process, [&] {
          if (measurement && epoch + 1 == options.epochs)
            validation->held_out = &measurement->held_out;
          if (periodic && !options.use_ema) {
            // Each trajectory's settled optimizer facts need durable custody even
            // when Live updates coalesce. Only the synchronized record is evaluated.
            for (const auto& model : models) {
              latest = model->progress(TrainingPhase::EpochComplete);
              latest.session_id = session.session_id;
              submit(latest, TrainingRecordRole::Epoch);
            }
          }
          // These borrowed scopes finish after every archive callback. If validation
          // or publication throws, they release before any trajectory is destroyed.
          std::vector<TrainingSnapshotPublication> publications;
          publications.reserve(models.size());
          const auto& catalog = writer->scheduled_sources();
          const auto preferred = catalog.default_source.value().weights;
          std::optional<TrainingArtifactCandidate> synchronized;
          for (auto& model : models) {
            activate(model->id());
            publications.push_back(model->begin_publication());
            const auto record_evaluation = [&](TrainingMetricSource source) {
              const auto evaluated =
                  evaluate_pass(*validation, EvaluationPurpose::ScheduledValidation, source,
                                [&](const auto& report) {
                                  return model->evaluate(*validation, source.weights, report);
                                });
              auto artifact = model->save_candidate(
                  metadata, options.output_dir, session.session_id, initialization,
                  session.configuration, validation_fingerprint, merge_schedule.state().merge,
                  source.weights, evaluated.summary);
              latest = model->progress(TrainingPhase::EpochComplete);
              latest.session_id = session.session_id;
              latest.scope = source.scope;
              latest.model_id = source.model_id;
              latest.artifact = artifact.artifact;
              latest.val = evaluated.summary;
              if (source.scope == TrainingRecordScope::SynchronizedSession)
                synchronized = artifact;
              retain_epoch(latest);
              submit(latest, TrainingRecordRole::Epoch);
              if (source.weights == preferred)
                model->remember_candidate(std::move(artifact));
            };
            if (!periodic && options.use_ema)
              model->save_ordinary_epoch(metadata, options.output_dir);
            if (periodic) {
              if (!synchronized)
                record_evaluation(catalog.available.front());
              else if (!options.use_ema) {
                auto same = *synchronized;
                same.artifact.model_id = model->id();
                same.artifact.attempt = model->schedule().consumed_attempts;
                model->remember_candidate(std::move(same));
              }
            }
            if (!periodic || options.use_ema) {
              // The catalog preserves request order. Physical shards are sorted by ID.
              const auto source =
                  std::ranges::find_if(catalog.available, [&](const auto& identity) {
                    return identity.scope == TrainingRecordScope::Model &&
                           identity.model_id == model->id();
                  });
              if (source == catalog.available.end())
                throw std::logic_error("training model has no scheduled metric source");
              record_evaluation(*source);
            }
          }
          // Once publication starts, finish the complete generation before Stop.
          check_stop();
          session.epoch = epoch + 1;
          publish_session(publications);
          latest = {};
          latest.phase = TrainingPhase::EpochComplete;
          latest.epoch = epoch;
          latest.total_epochs = options.epochs;
          latest.session_id = session.session_id;
          latest.full_checkpoint_path = last_checkpoint_path;
          latest.scope = TrainingRecordScope::Session;
          latest.model_id = 0;
          submit(latest, TrainingRecordRole::Epoch);
          ++result.completed_epochs;
          validation->held_out = nullptr;
        });
      }
      merge(TrainingMergeBoundary::Terminal);
      local_turn(main_process, [&] {
        std::vector<TrainingSelectionCandidate> candidates;
        for (const auto& model : models) {
          if (!model->best())
            throw std::runtime_error(
                "final selection requires a completed scheduled-validation candidate for every "
                "model");
          double coefficient = 1;
          if (options.lane_configuration.mode != TrainLaneMode::SharedGradients)
            coefficient = std::ranges::find(options.lane_configuration.models, model->id(),
                                            &TrainModelSettings::model_id)
                              ->coefficient;
          candidates.push_back({model->best()->artifact, coefficient, model->best()->admission});
        }
        const auto evaluate_deployment = [&](TrainingValidationRuntime& runtime,
                                             EvaluationPurpose purpose, TrainingMetricSource source,
                                             const std::filesystem::path& path) {
          return evaluate_pass(
                     runtime, purpose, source,
                     [&](const auto& report) {
                       NativeRfDetrModel candidate(deployment_config, artifacts.class_layout);
                       candidate.to(mmltk::backend::ml::cuda::cuda_device(options.device_id));
                       load_model_weights(candidate, path, false);
                       candidate.optimize_for_inference(
                           checked_inference_batch_size(val_batch_size), false,
                           options.compilation_mode);
                       return evaluate_model(options, runtime, candidate, purpose, source.weights,
                                             std::nullopt, std::nullopt, report);
                     })
              .summary;
        };
        const auto evaluate_native = [&](const std::filesystem::path& path) {
          return evaluate_deployment(*validation, EvaluationPurpose::SelectionValidation,
                                     {TrainingRecordScope::Session, 0, EvaluatedWeights::Soup},
                                     path);
        };
        auto layers = models.front()->model().batch_norm_inventory();
        std::erase_if(layers, [](const auto& layer) { return !layer.module->active(); });
        SelectionNormalization normalization{
          layers, [&](auto& values) {
            const auto started = stamp();
            // All peers have retired training. Final selection has no group turns.
            detail::with_preserved_training_generators(options.device_id, [&] {
              NativeRfDetrModel trial(deployment_config, artifacts.class_layout);
              trial.to(torch_cuda::cuda_device(options.device_id));
              auto loader = std::make_shared<data::DatasetLoader>(make_loader_config_for(
                  options.train_compiled_path, options.batch_size, options.prefetch_factor, true));
              models.front()->calibrate_selection(trial, std::move(loader), values);
            });
            if (measurement)
              measurement->recalibration_seconds += elapsed(started);
          }};
        result.selected = select_training_artifact(
            candidates, effective_final_policy(options.lane_configuration), artifacts.config.task,
            options.output_dir, evaluate_native, std::move(normalization));
        check_stop();
        if (!options.test_compiled_path.empty()) {
          auto test = evaluation_runtime(options, true);
          const auto& artifact = result.selected->artifact;
          result.test_summary = evaluate_deployment(
              *test, EvaluationPurpose::FinalTest,
              {TrainingRecordScope::SelectedOutput, artifact.model_id, artifact.weights},
              artifact.path);
        }
        latest = models.front()->progress(TrainingPhase::Completed);
        latest.session_id = session.session_id;
        latest.phase = TrainingPhase::Completed;
        latest.scope = TrainingRecordScope::SelectedOutput;
        latest.model_id = result.selected->artifact.model_id;
        latest.artifact = result.selected->artifact;
        latest.val = result.selected->validation;
        latest.checkpoint_path = result.selected->artifact.path;
        latest.full_checkpoint_path = last_checkpoint_path;
        latest.test = result.test_summary;
      });
      if (main_process) {
        TrainingFinalFacts final;
        final.history_size = history_size;
        final.selected = result.selected;
        writer->Finish(latest, std::move(final));
        if (options.deployment)
          writer->Close();  // Join the terminal write before retiring the collective.
      }
      // After the native result commits, Stop belongs to optional deployment.
      distributed_barrier(distributed);
      distributed_shutdown(distributed);
      if (writer)
        writer->Close();
    } catch (const TrainingCancelled&) {
      source_stop.request_stop();
      throw;
    } catch (...) {
      fail_attempt(active_model);
      throw;
    }
  } catch (const TrainingCancelled&) {
    source_stop.request_stop();
    distributed_shutdown(distributed);
    if (writer) {
      TrainingMetricProgress cancelled;
      cancelled.phase = TrainingPhase::Cancelled;
      cancelled.scope = TrainingRecordScope::Session;
      cancelled.session_id = session.session_id;
      cancelled.epoch = static_cast<int>(session.epoch) - 1;
      cancelled.total_epochs = options.epochs;
      cancelled.full_checkpoint_path = last_checkpoint_path;
      writer->Fail(std::move(cancelled));
      writer->Close();
    }
    throw;
  } catch (...) {
    fail_attempt(active_model);
    if (writer) {
      latest = {};
      latest.phase = TrainingPhase::Error;
      latest.scope = TrainingRecordScope::Model;
      latest.model_id = first_cause->model_id;
      latest.session_id = first_cause->session_id;
      latest.failure = first_cause;
      latest.full_checkpoint_path = last_checkpoint_path;
      writer->Fail(latest);
      writer->Close();
    }
    if (!main_process)
      throw TrainingPeerCancelled{};
    throw std::runtime_error(first_cause->detail);
  }
  if (main_process)
    result.checkpoint_path = last_checkpoint_path;
  return result;
}

TrainingRuntimeOwner::TrainingRuntimeOwner(const TrainRequest& options,
                                           TrainingRunObservation* observation)
    : impl_(std::make_unique<Impl>(options, observation)) {
}

TrainingRuntimeOwner::~TrainingRuntimeOwner() = default;

TrainRunResult TrainingRuntimeOwner::run(
    std::unique_ptr<TrainingTelemetryWriter>& writer,
    std::optional<TrainingSourceAdmission::Proof>& calibration_split, const std::stop_token& stop) {
  return impl_->run(writer, calibration_split, stop);
}
}  // namespace

TrainRunResult run_training(const TrainRequest& options, std::stop_token stop,
                            TrainingRunObservation* observation) {
  std::unique_ptr<TrainingTelemetryWriter> writer;
  std::optional<TrainingSourceAdmission::Proof> calibration_split;
  auto result = TrainingRuntimeOwner(options, observation).run(writer, calibration_split, stop);
  if (!options.deployment || !writer || !result.selected)
    return result;
  auto& outcome = result.deployment.emplace();
  outcome.precision = options.deployment->precision;
  try {
    if (!writer->HasCommittedSelection(*result.selected))
      throw std::runtime_error("selected native training result was not committed");
    const auto manifest = options.output_dir / kTrainingSelectionFile;
    ArtifactEvidence selected;
    const auto published = read_training_selection(manifest, &selected, stop);
    if (published != *result.selected)
      throw std::runtime_error("published training selection changed before deployment");
    if (calibration_split) {
      selected.verify_sources = [manifest_verifier = std::move(selected.verify_sources),
                                 source = std::make_shared<const TrainingSourceAdmission::Proof>(
                                     std::move(*calibration_split))](std::stop_token token) {
        manifest_verifier(token);
        source->require_unchanged();
      };
    }
    ExportOnnxRequest request;
    request.weights_path = published.artifact.path;
    request.preset_name = result.artifacts.config.preset_name;
    request.resolution = result.artifacts.config.resolution;
    request.device_id = options.device_id;
    request.deployment = *options.deployment;
    const ml::runtime::BorrowedCommandStream stream{
      ml::cuda::current_torch_cuda_stream(options.device_id), true};
    const std::array names{options.output_dir / "selected.onnx",
                           options.output_dir / "selected.engine"};
    auto graph_destination = ArtifactDestination::Observe(names[0], stop);
    auto engine_destination = ArtifactDestination::Observe(names[1], stop);
    auto graph = DeploymentGraph::FromModel(request, std::move(selected), stream, stop,
                                            options.train_compiled_path);
    graph->RequireDestinations(names, {}, std::array{manifest});
    ClassArtifactPublication::InstalledBundle installed;
    graph->Publish(names[0], options.device_id, stream, stop, {}, std::move(graph_destination),
                   &installed);
    outcome.onnx_path = names[0];
    const auto named = std::move(installed).Admit(names[0], stop);
    outcome.artifact = graph->prepared_model().deployment;
    writer->PublishDeployment(outcome);
    auto engine = graph->Compile(
        names[1], options.device_id, stream, request.resolution, {}, stop,
        [&](const auto& path) {
          outcome.engine_path = path;
          writer->PublishDeployment(outcome);
        },
        {}, [&] { named->RequireNamedSourcesUnchanged(stop); }, std::move(engine_destination));
    if (const auto status = engine->Close(); status != ml::runtime::kRuntimeSuccess)
      throw ml::runtime::CudaOperationError(status, "retire selected deployment engine");
    if (outcome.engine_path.empty())
      throw std::runtime_error("training deployment engine did not publish");
    outcome.status = TrainingDeploymentStatus::Deployed;
  } catch (const ArtifactPublicationCancelled&) {
    outcome.status = TrainingDeploymentStatus::Cancelled;
  } catch (const std::exception& error) {
    outcome.status = TrainingDeploymentStatus::Failed;
    outcome.detail = std::string_view(error.what()).substr(0, 1024);
    std::fprintf(stderr, "selected-model deployment failed: %s\n", outcome.detail.c_str());
  }
  try {
    writer->PublishDeployment(outcome);
  } catch (const std::exception& error) {
    std::fprintf(stderr, "selected-model deployment result persistence failed: %s\n", error.what());
    if (outcome.status != TrainingDeploymentStatus::Failed) {
      outcome.status = TrainingDeploymentStatus::Failed;
      outcome.detail = std::string_view(error.what()).substr(0, 1024);
      try {
        writer->PublishDeployment(outcome);
      } catch (const std::exception& final_error) {
        std::fprintf(stderr, "selected-model deployment failure persistence failed: %s\n",
                     final_error.what());
      }
    }
  }
  return result;
}

void print_training_summary(const TrainRequest& options, const TrainRunResult& result) {
  if (options.distributed_worker && options.distributed_rank != 0) {
    return;
  }
  const char* source_label = options.from_scratch          ? "from-scratch"
                             : options.resume_path.empty() ? "weights"
                                                           : "resume";
  const auto best_path = result.selected ? result.selected->artifact.path.string() : "";
  const auto checkpoint_path = result.checkpoint_path.string();
  std::string summary = std::format(
      "rfdetr train[{}]: preset={} optimizer={} epochs={} selected={} checkpoint={}", source_label,
      result.artifacts.config.preset_name, cli_enum_spelling(options.recipe.optimizer),
      result.last_epoch + 1, best_path, checkpoint_path);
  if (result.deployment)
    summary +=
        std::format(" deployment={} onnx={} engine={}",
                    frameworks::reflection::enum_name(result.deployment->status),
                    result.deployment->onnx_path.string(), result.deployment->engine_path.string());
  if (result.selected) {
    const auto& selected = *result.selected;
    summary += std::format(
        " selected_val_bbox_ap={:.4f} selected_val_mask_ap={} selected_metric={:.4f} "
        "best_individual_metric={:.4f}",
        selected.validation.bbox.ap, formatted_mask_ap(selected.validation),
        *selected.artifact.selection_metric, selected.best_individual_metric);
  }
  if (!result.history.empty()) {
    const auto& observation = result.history.back();
    const auto model =
        observation.scope == TrainingRecordScope::SynchronizedSession && observation.artifact
            ? observation.artifact->model_id
            : observation.model_id;
    summary +=
        std::format(" last_observed_model={} train_loss={:.6f}", model, observation.train_loss);
  }
  if (mmltk::common::logging::enabled(spdlog::level::info)) {
    mmltk::common::logging::info([&](auto& logger) { logger.info("{}", summary); });
  } else {
    std::println("{}", summary);
  }
}
}  // namespace mmltk::backend::models::rfdetr
