#include "backend/data/loading/compiled_transfer.h"
#include "detail/training_model.h"
#include "train.h"
#include "distributed/detail/training_batch_balance.h"
#include "training_observation.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "distributed/detail/training_normalization.h"
#include "checkpoint/detail/training_continuation.h"
#include "backend/models/rfdetr/core/layers/detail/synchronized_batch_norm.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "checkpoint/detail/training_snapshot.h"
#include "input/detail/training_data_plan.h"
#include "distributed/detail/training_distributed.h"
#include "evaluation/evaluation_runtime.h"
#include "optimization/native_optimizer_private.h"
#include "backend/data/loading/dataset_index_schedule.h"
#include "backend/data/loading/dataset_loader.h"
#include "detail/training_lanes.h"
#include "distributed/detail/training_gradient_reducer.h"
#include "telemetry/training_metrics.h"
#include "checkpoint/detail/training_artifact.h"
#include "backend/ml/cuda/shared_cuda_event.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/core/dataset_batch_lease.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "common/math/checked_arithmetic.h"
#include "common/io/file_digest.h"
#include <span>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <utility>
#include <stdexcept>
#include <vector>
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
namespace {
/// Selects the shard's training recipe for independent models and rejects a missing recipe.
TrainRequest model_request(TrainRequest value, const TrainingShard& shard) {
  if (value.lane_configuration.mode != TrainLaneMode::SharedGradients) {
    const auto found = std::ranges::find(value.lane_configuration.models, shard.model_id,
                                         &TrainModelSettings::model_id);
    if (found == value.lane_configuration.models.end())
      throw std::logic_error("training shard has no model recipe");
    value.recipe = found->recipe;
  }
  return value;
}

/// Sizes donor history by logical lane count for shared gradients or one stream per independent
/// model.
TrainingDonorHistory make_donors(const TrainRequest& options) {
  return {static_cast<std::size_t>(options.lane_configuration.mode == TrainLaneMode::SharedGradients
                                       ? options.lanes
                                       : 1),
          static_cast<std::size_t>(options.batch_size)};
}

/// Writes named CPU parameter and available gradient values for an opted-in optimizer trace.
void write_update_trace(const NativeOptimizer& optimizer, const std::filesystem::path& path) {
  torch::serialize::OutputArchive archive;
  const auto& parameters = optimizer.parameters();
  const auto& names = optimizer.parameter_names();
  for (std::size_t i = 0; i < parameters.size(); ++i) {
    torch::serialize::OutputArchive entry;
    entry.write("name", c10::IValue(names[i]));
    entry.write("value", parameters[i].detach().cpu());
    if (parameters[i].grad().defined())
      entry.write("gradient", parameters[i].grad().detach().cpu());
    archive.write("entry_" + std::to_string(i), entry);
  }
  std::filesystem::create_directories(path.parent_path());
  archive.save_to(path.string());
}
}  // namespace

/// Collects all mutable state for a single training trajectory under session communication
/// ordering.
struct TrainingModel::Impl final {
  /// Resolves the shard, optimizer, normalization, lane capacity and clock, requiring matching
  /// epoch-zero draws.
  Impl(TrainRequest request, const TrainingBatchPartition& batches, std::size_t index,
       RuntimeContext& context, std::unique_ptr<mmltk::backend::data::DatasetLoader> data,
       std::shared_ptr<NativeRfDetrModel> native, const TrainingDataPlan& plan,
       std::shared_ptr<const TrainingEpochDraws> admitted, DistributedContext group,
       TrainingPrecision selected_precision, DetectionConfig criterion,
       std::function<void(std::uint64_t, std::exception_ptr)> report_failure)
      : options(model_request(std::move(request), plan.shards().at(index))),
        shard(plan.shards().at(index)),
        runtime(context),
        loader(std::move(data)),
        owner(std::move(native)),
        data_plan(plan),
        draws(std::move(admitted)),
        distributed(std::move(group)),
        precision(selected_precision),
        detection(std::move(criterion)),
        failure(std::move(report_failure)),
        contributions(derive_execution_facts(options, 0).microbatches_per_attempt),
        lane_capacity(static_cast<int>(
            std::min(contributions, static_cast<std::size_t>(runtime.split().lane_threads)))),
        partition(batches),
        rank_slice(partition.slice(distributed.rank)),
        rank_capacity(data_plan.storage_capacities(partition, options.automatic_batches)
                          .at(distributed.rank)),
        events(options.device_id, lane_capacity + 1),
        scaler(precision.autocast_dtype == torch::kFloat16),
        donors(make_donors(options)),
        epoch_policy(options.unfreeze_encoder_last_epochs,
                     options.disable_augmentation_last_epochs),
        metrics(options.device_id),
        augmentation_context(options.device_id, mmltk::frameworks::gpu::cuda_image_copy_backend(),
                             mmltk::frameworks::gpu::DeviceContextMode::PrimaryInterop) {
    if (distributed.rank == 0)
      mmltk::common::logging::warn([&](auto& logger) {
        if (options.recipe.optimizer == TrainOptimizerKind::Muon && options.fused_optimizer)
          logger.warn(
              "rfdetr train runtime: model={} optimizer=muon ignores --fused-optimizer and runs "
              "with the eager backend only",
              shard.model_id);
      });
    // Each physical lane can have one pixel checkout through worker submission.
    if (rank_capacity) {
      checkout_retirement.reserve(lane_capacity);
      for (int lane = 0; lane < lane_capacity; ++lane)
        checkout_retirement.push_back(
            std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(1U));
    }
    options.fused_optimizer = precision.fused_optimizer;
    owner->train();
    for (auto& item : owner->named_parameters(true))
      if (options.freeze_encoder && is_encoder_param(item.key()))
        item.value().set_requires_grad(false);
    normalization = std::make_unique<detail::TrainingNormalizationOwner>(
        owner->batch_norm_inventory(), options, partition, distributed, contributions);
    if (normalization->has_banks())
      lane_capacity = 1;
    optimizer_build =
        build_optimizer(owner->named_optimizer_parameters(), options, owner->config().backbone);
    if (!draws || draws->model_id != shard.model_id || draws->epoch != 0)
      throw std::logic_error("training schedule requires the admitted initial epoch");
    clock = std::make_unique<TrainingSchedule>(options.recipe, optimizer_build.base_lrs,
                                               optimizer_build.roles, options.epochs,
                                               draws->microbatches, contributions);
    continuation.data.model_id = shard.model_id;
    continuation.data.plan_hash = plan.hash();
    continuation.execution = derive_execution_facts(options, 0);
    owner->optimize_for_inference(static_cast<int>(std::max<std::uint64_t>(1, rank_capacity)), true,
                                  options.compilation_mode);
    ordinary = collect_module_state(*owner);
    if (normalization->has_banks()) {
      for (const auto& entry : ordinary)
        if (!normalization->owns_buffer(entry.name))
          merge_state.push_back(entry);
    }
  }

  /// Per-model request resolved against the admitted recipe and available optimizer backend.
  TrainRequest options;
  /// Borrowed dataset membership and logical model identity from the session plan.
  const TrainingShard& shard;
  /// Borrowed session runtime supplying device placement and worker capacity.
  RuntimeContext& runtime;
  /// Retained input loader for training draws and running-statistics calibration.
  std::shared_ptr<mmltk::backend::data::DatasetLoader> loader;
  /// Native model receiving optimizer updates, broadcasts and periodic averaging.
  std::shared_ptr<NativeRfDetrModel> owner;
  /// Borrowed source of deterministic schedules, partitions and placement bounds.
  const TrainingDataPlan& data_plan;
  /// Shared immutable logical draw order for the active epoch.
  std::shared_ptr<const TrainingEpochDraws> draws;
  /// Rank context participating in this trajectory's assigned communication turn.
  DistributedContext distributed;
  /// Resolved autocast type and fused optimizer capability.
  TrainingPrecision precision;
  /// Criterion settings passed to each admitted microbatch.
  DetectionConfig detection;
  /// Reports exceptions with the originating logical model identifier.
  std::function<void(std::uint64_t, std::exception_ptr)> failure;
  /// Number of logical microbatches forming one optimizer attempt.
  std::size_t contributions;
  /// Limits concurrent lanes by contributions and worker threads, with one lane for models that own
  /// running statistics.
  int lane_capacity;
  /// Session-approved split of global images across ranks.
  const TrainingBatchPartition partition;
  /// This worker's ordinary offset and image count within a global draw.
  const TrainingRankSlice rank_slice;
  /// Storage-aware maximum number of images admitted locally per draw.
  const std::size_t rank_capacity;
  /// One terminal retirement owner per physical lane for a submitted pixel checkout.
  std::vector<std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>>
      checkout_retirement;
  /// Reusable stream event pool for parameter handoff.
  ml::cuda::CudaEventPool events;
  /// Optimizer and named parameter groups with base rates and schedule roles.
  OptimizerBuildResult optimizer_build;
  /// Gradient scaling state enabled for half-precision training.
  GradScaler scaler;
  /// Advances the optional moving average on each consumed attempt, including updates skipped for
  /// gradient overflow.
  std::optional<ModelEma> ema;
  /// Committed logical donor history for deterministic copy-paste replay.
  TrainingDonorHistory donors;
  /// Optional rank-local schedule and donor assignments constrained by storage locality.
  std::optional<TrainingPlacedEpoch> placement;
  /// Tracks epoch-boundary encoder activation and augmentation shutdown.
  TrainingEpochPolicy epoch_policy;
  /// Effective image effects after applying current epoch policy.
  GpuAugmentationConfig augmentation;
  /// Owns learning-rate and optimizer attempt clocks.
  std::unique_ptr<TrainingSchedule> clock;
  /// Collects lane contributions and hands off numerical decisions and epoch aggregates.
  TrainingMetricHandoff metrics;
  /// Retained CUDA context for image preparation interoperating with Torch.
  mmltk::frameworks::gpu::DeviceContext augmentation_context;
  /// Manages active running statistics and any per-member normalization banks.
  std::unique_ptr<detail::TrainingNormalizationOwner> normalization;
  /// Physical streams and workers created after session admission.
  std::unique_ptr<TrainingLanes> lanes;
  /// Collects gradient contributions in ordered buckets for optimizer use.
  std::unique_ptr<TrainingGradientReducer> reducer;
  /// Shared target-count publication across admitted worker contributions.
  std::shared_ptr<TrainingTargetCounts> counts;
  /// Readback owner shared across this trajectory's synchronous archive callbacks.
  TrainingSnapshot snapshot;
  /// Retains the ordinary model's named tensor handles so publications and averaging observe
  /// current values.
  std::vector<NormalizedModelStateEntry> ordinary;
  /// Ordinary entries eligible for averaging when running buffers have independent owners.
  std::vector<NormalizedModelStateEntry> merge_state;
  /// Preserved ordinary normalization values restored after temporary EMA selection.
  std::vector<NormalizedModelStateEntry> ordinary_buffers;
  /// Separately recalibrated normalization values for EMA evaluation and publication.
  std::vector<NormalizedModelStateEntry> ema_buffers;
  /// Records whether a staged checkpoint has been installed.
  bool resumed{};
  /// Enables optional distributed publication timing on contributing observed ranks.
  bool time_publications{};
  /// Borrowed capacity trial for an isolated calibration trajectory.
  detail::TrainingBatchTrial* calibration{};
  /// Borrowed diagnostic sink for the synchronous run.
  TrainingRunObservation* observation{};
  /// Checkpoint facts updated at attempt, epoch and publication boundaries.
  detail::TrainingContinuationValues continuation;

  /// Holds validated restart candidates until the session can install them together.
  struct StagedResume final {
    /// Staged normalized tensor values awaiting model installation.
    detail::NormalizedModelStateCandidate model;
    /// Optimizer candidate, scaler facts and any admitted CPU EMA shadows.
    ResumeState state;
    /// Saved scalar, normalization and data state pending installation.
    detail::TrainingContinuationValues continuation;
    /// Restored logical donor streams for the saved microbatch cursor.
    TrainingDonorHistory donors;
    /// Validated schedule with saved counters and rates.
    TrainingSchedule clock;
    /// Restored epoch policy including prior encoder activation.
    TrainingEpochPolicy policy;
    /// Shared admitted draws for the saved model and epoch.
    std::shared_ptr<const TrainingEpochDraws> draws;
    /// Saved policy epoch used to distinguish a closed epoch from a partial one.
    int epoch;
  };

  /// Pending restart that must be committed before workers start.
  std::optional<StagedResume> staged_resume;
  /// Highest-scoring admitted validation artifact retained for final selection.
  std::optional<TrainingArtifactCandidate> best;
  /// Per-epoch shard coverage, exposure and unused draw counts.
  TrainingDistributionFacts distribution;
  /// Latest reduced attempt losses and numerical control decisions.
  TrainingMetricSnapshot last_metrics;
  /// Detached criterion evidence retained for nonfinite loss or gradient reports.
  TrainingLossReport losses;
  /// Current model epoch used by scheduling, augmentation and publication.
  int epoch = 0;
  /// Next logical microbatch position in the active epoch.
  std::uint64_t cursor = 0;
  /// Starting microbatch offset excluded from resumed throughput calculations.
  std::uint64_t resume_cursor = 0;
  /// Number of physical worker waves completed this epoch.
  std::uint64_t waves = 0;
  /// Version used to refresh replicas after attempts or external weight changes.
  std::uint64_t parameter_version = 0;
  /// Monotonic origin for reporting elapsed time and throughput.
  std::chrono::steady_clock::time_point epoch_started;
  /// Marks a drained epoch eligible for running-statistics recalibration.
  bool epoch_closed = false;
  /// Tracks whether the current policy has been applied to lane configuration.
  bool policy_installed = false;

  /// Returns this rank's image count from placement offsets or the ordinary fixed slice.
  [[nodiscard]] std::size_t draw_count(std::uint64_t microbatch) const {
    if (!placement)
      return rank_slice.count;
    const auto& offsets = placement->schedule->batch_offsets;
    return offsets.at(microbatch + 1) - offsets.at(microbatch);
  }

  /// Borrows donor descriptors for a placed draw, returning empty when none were precomputed.
  [[nodiscard]] std::span<const TrainingDonorDescriptor> draw_donors(
      std::uint64_t microbatch) const {
    if (!placement || placement->donors.empty())
      return {};
    return std::span(placement->donors)
        .subspan(placement->schedule->batch_offsets.at(microbatch), draw_count(microbatch));
  }
};

TrainingModel::TrainingModel(TrainRequest request, const TrainingBatchPartition& partition,
                             std::size_t index, RuntimeContext& runtime,
                             std::unique_ptr<mmltk::backend::data::DatasetLoader> loader,
                             std::shared_ptr<NativeRfDetrModel> model, const TrainingDataPlan& plan,
                             std::shared_ptr<const TrainingEpochDraws> admitted,
                             DistributedContext group, TrainingPrecision precision,
                             DetectionConfig criterion,
                             std::function<void(std::uint64_t, std::exception_ptr)> failure)
    : impl_(std::make_unique<Impl>(std::move(request), partition, index, runtime, std::move(loader),
                                   std::move(model), plan, std::move(admitted), std::move(group),
                                   precision, std::move(criterion), std::move(failure))) {
}

TrainingModel::~TrainingModel() = default;

TrainingLanes& TrainingModel::test_lanes() {
  return *impl_->lanes;
}

void TrainingModel::stage_resume(const DecodedNativeModelState& state,
                                 const detail::TrainingContinuation& saved,
                                 std::shared_ptr<const TrainingEpochDraws> admitted) {
  auto& p = *impl_;
  p.snapshot.require_inactive();
  if (p.lanes)
    p.lanes->discard_prepared();
  p.staged_resume.reset();
  detail::require_active_training_continuation(saved, p.options, p.partition);
  // Both values here are resolved against the ranks' shared capability.
  // The manifest still records the requested preference before fallback.
  if (!saved.values.batch_grant.card_peak_bytes.empty() &&
      saved.configuration.fused_optimizer != p.options.fused_optimizer)
    throw std::invalid_argument("Resume optimizer differs from the profiled training memory grant");
  p.normalization->admit(saved.values.normalization,
                         static_cast<std::uint64_t>(saved.values.epoch));
  if (saved.values.data.model_id != p.shard.model_id ||
      saved.values.data.plan_hash != p.data_plan.hash())
    throw std::invalid_argument("resume model/data identity differs");
  if (!admitted || admitted->model_id != p.shard.model_id ||
      !std::cmp_equal(admitted->epoch, saved.values.epoch))
    throw std::invalid_argument("resume schedule epoch differs");
  const auto epoch = mmltk::common::math::checked_cast<int>(
      saved.values.epoch, "checkpoint epoch exceeds request range");
  if (saved.values.data.next_microbatch % p.contributions ||
      saved.values.data.next_microbatch > admitted->microbatches)
    throw std::runtime_error("Resume cursor is outside a complete model attempt");
  auto donors = make_donors(p.options);
  donors.restore(*p.loader, saved.values.data.donors);
  auto clock = *p.clock;
  clock.restore(saved.values.schedule);
  TrainingEpochPolicy policy(p.options.unfreeze_encoder_last_epochs,
                             p.options.disable_augmentation_last_epochs, saved.values.epoch_policy);
  const auto& optimizer = p.optimizer_build.optimizer;
  std::vector<std::uint8_t> active;
  active.reserve(optimizer.eligible_parameter_names().size());
  for (std::size_t i = 0; i < optimizer.eligible_parameter_names().size(); ++i)
    active.push_back(optimizer.eligible_parameters()[i].requires_grad() ||
                     (saved.values.epoch_policy.encoder_unfrozen &&
                      is_encoder_param(optimizer.eligible_parameter_names()[i])));
  if (p.owner->class_layout()->record() != state.metadata.class_layout)
    throw std::invalid_argument("Resume ordered class/joint schema differs");
  require_checkpoint_model_topology(p.owner->config(), state.metadata);
  auto model = p.owner->stage_normalized_state(state.entries(),
                                               detail::NormalizedModelStateAdmission::Exact);
  auto resumed = load_resume_checkpoint_state({}, state, saved, p.optimizer_build.optimizer,
                                              optimizer.eligible_parameter_names(),
                                              optimizer.eligible_parameters(), active);
  if (p.distributed.rank == 0)
    mmltk::common::logging::info([&](auto& logger) {
      const auto& loaded = model.summary;
      logger.info(
          "rfdetr resume weights: model={} loaded={} missing={} unexpected={} incompatible={} "
          "input={}",
          p.shard.model_id, loaded.loaded_names.size(), loaded.missing_names.size(),
          loaded.unexpected_names.size(), loaded.incompatible_names.size(),
          state.class_artifact->artifact_path().string());
    });
  resumed.optimizer_candidate->admit_continuation(saved.values.schedule);
  if (p.options.use_ema && static_cast<std::uint64_t>(saved.values.ema_completed_updates) !=
                               saved.values.schedule.consumed_attempts)
    throw std::invalid_argument("saved EMA age differs from consumed model attempts");
  if (p.precision.autocast_dtype != torch::kFloat16 &&
      (saved.values.grad_scaler_scale != p.scaler.current_scale() ||
       saved.values.grad_scaler_growth_tracker != 0))
    throw std::invalid_argument("saved gradient scaler requires the admitted FP16 precision");
  Impl::StagedResume candidate{
    std::move(model), std::move(resumed), saved.values,        std::move(donors),
    std::move(clock), std::move(policy),  std::move(admitted), epoch};
  agree_training_continuation(p.distributed, candidate.continuation);
  p.staged_resume.emplace(std::move(candidate));
}

void TrainingModel::commit_resume() {
  auto& p = *impl_;
  p.snapshot.require_inactive();
  if (!p.staged_resume)
    return;
  auto staged = std::move(*p.staged_resume);
  p.staged_resume.reset();
  p.owner->commit_normalized_state(std::move(staged.model));
  broadcast_training_model(p.distributed, *p.owner);
  p.optimizer_build.optimizer.commit(std::move(*staged.state.optimizer_candidate));
  if (staged.policy.state().encoder_unfrozen) {
    for (auto& item : p.owner->named_parameters(true))
      if (is_encoder_param(item.key()))
        item.value().set_requires_grad(true);
    p.optimizer_build.optimizer.activate();
  }
  p.optimizer_build.optimizer.broadcast_state(p.distributed);
  p.scaler.load_state(*staged.state.scaler_scale, *staged.state.scaler_growth_tracker);
  if (staged.state.ema_cpu_shadow)
    p.ema = ModelEma::from_cpu_shadow(p.optimizer_build.optimizer.eligible_parameters(),
                                      *staged.state.ema_cpu_shadow, p.options.ema_decay,
                                      p.options.ema_tau, staged.continuation.ema_completed_updates);
  p.donors = std::move(staged.donors);
  *p.clock = std::move(staged.clock);
  p.epoch_policy = std::move(staged.policy);
  p.draws = std::move(staged.draws);
  p.continuation = std::move(staged.continuation);
  p.epoch = staged.epoch;
  p.epoch_closed = p.continuation.data.epoch > static_cast<std::uint64_t>(p.epoch);
  p.cursor = p.epoch_closed ? p.draws->microbatches : p.continuation.data.next_microbatch;
  p.resume_cursor = p.cursor;
  p.metrics.restore_epoch(p.continuation.epoch_metrics);
  p.epoch_started = std::chrono::steady_clock::now();
  p.resumed = true;
}

void TrainingModel::start(std::shared_ptr<mmltk::common::concurrency::WorkerPool> workers,
                          TrainingRunObservation* observation, detail::TrainingBatchTrial* trial) {
  auto& p = *impl_;
  // Isolated probes need representative optimizer kernels in each scored
  // window. Do not time repeated startup loss-scale backoffs as faster work.
  if (trial) {
    p.calibration = trial;
    if (p.resumed || p.lanes)
      throw std::logic_error("calibration requires an isolated trajectory");
    p.scaler.load_state(1.F, 0);
  }
  p.observation = observation;
  p.time_publications = observation && p.rank_capacity && p.distributed.enabled;
  p.snapshot.require_inactive();
  if (p.staged_resume)
    throw std::logic_error("trajectory cannot start before complete session admission");
  p.continuation.execution.admitted_capacity = p.lane_capacity;
  if (!p.ema && p.options.use_ema)
    p.ema.emplace(p.optimizer_build.optimizer.eligible_parameters(), p.options.ema_decay,
                  p.options.ema_tau);
  if (p.ema) {
    broadcast_training_tensors(p.distributed, p.ema->shadow_params());
    // Scheduled EMA validation retains this backup on rank zero for every
    // trajectory. Active normalization also selects EMA on the contributors.
    if (trial && (p.distributed.rank == 0 || p.normalization->size()))
      p.ema->reserve_selection();
  }
  agree_training_text(p.distributed, "trajectory-precision",
                      std::string(p.optimizer_build.optimizer.backend_name()) + ":" +
                          std::to_string(static_cast<int>(p.precision.autocast_dtype)) + ":" +
                          std::to_string(p.scaler.current_scale()));
  if (p.distributed.rank == 0)
    mmltk::common::logging::info([&](auto& logger) {
      logger.info(
          "rfdetr train model runtime: model={} autocast={} optimizer={} optimizer_backend={} "
          "scaler={} scaler_scale={} scaler_growth_tracker={} effective_batch_per_model={}",
          p.shard.model_id, evaluation_precision_name(p.precision.autocast_dtype),
          p.optimizer_build.optimizer.kind_name(), p.optimizer_build.optimizer.backend_name(),
          p.scaler.enabled() ? "on" : "off", p.scaler.current_scale(), p.scaler.growth_tracker(),
          p.continuation.execution.effective_batch_per_model);
    });
  p.normalization->start(p.resumed ? &p.continuation.normalization : nullptr);
  ensure_train_lane_model_supported(*p.owner, p.lane_capacity);
  p.lanes = std::make_unique<TrainingLanes>(
      p.options, p.runtime, *p.loader, p.owner, p.optimizer_build.optimizer.parameter_names(),
      p.lane_capacity, p.rank_capacity, p.augmentation_context,
      [&p](std::exception_ptr failure) { p.failure(p.shard.model_id, std::move(failure)); },
      std::move(workers), observation);
  p.reducer = std::make_unique<TrainingGradientReducer>(
      p.distributed, p.options.device_id,
      mmltk::backend::ml::cuda::getCurrentCUDAStream(
          mmltk::backend::ml::cuda::checked_device_index(p.options.device_id)),
      p.optimizer_build.optimizer.parameter_names(), p.optimizer_build.optimizer.parameters(),
      p.lanes->gradient_leaves());
  p.counts = std::make_shared<TrainingTargetCounts>(p.lane_capacity, p.contributions,
                                                    p.options.device_id, p.distributed);
}

void TrainingModel::begin_epoch(std::shared_ptr<const TrainingEpochDraws> draws, bool defer_draws) {
  if (!draws || draws->model_id != impl_->shard.model_id)
    throw std::invalid_argument("training epoch requires its model's admitted schedule");
  const auto epoch = draws->epoch;
  auto& p = *impl_;
  p.snapshot.require_inactive();
  p.lanes->discard_prepared();
  p.epoch = mmltk::common::math::checked_cast<int>(epoch, "training epoch exceeds request range");
  p.draws = std::move(draws);
  if (p.observation) {
    common::io::Sha256Hasher hash;
    const auto add = [&](const auto& values) {
      const auto bytes = std::as_bytes(std::span(values));
      hash.Update({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
    };
    const auto& admitted = *p.draws->schedule;
    add(admitted.image_indices);
    add(admitted.draw_keys);
    add(admitted.microbatch_keys);
    p.observation->schedules.push_back({epoch, p.shard.model_id, admitted.image_indices.size(),
                                        p.draws->unused_tail,
                                        common::io::sha256_hex(hash.Finish())});
  }
  p.epoch_closed = false;
  p.distribution = {.model_id = p.shard.model_id,
                    .epoch = epoch,
                    .unique_images = p.shard.images.size(),
                    .scheduled_draws = mmltk::common::math::checked_add(
                        static_cast<std::uint64_t>(p.draws->schedule->image_indices.size()),
                        p.draws->unused_tail, "training draw count overflow"),
                    .missing_classes = p.shard.missing_classes.size(),
                    .unused_tail = p.draws->unused_tail};
  for (const auto support : p.shard.unique_support)
    p.distribution.unique_class_support = mmltk::common::math::checked_add(
        p.distribution.unique_class_support, support, "training class support overflow");
  for (const auto exposure : p.draws->repeated_exposure)
    p.distribution.repeated_class_exposure = mmltk::common::math::checked_add(
        p.distribution.repeated_class_exposure, exposure, "training class exposure overflow");
  const auto previous = p.epoch_policy.state();
  const auto policy = p.epoch_policy.enter(p.epoch, p.options.epochs);
  p.augmentation = p.options.gpu_augmentation;
  if (policy.augmentation_disabled)
    p.augmentation.enabled = false;
  auto& optimizer = p.optimizer_build.optimizer;
  if (policy.encoder_unfrozen && !previous.encoder_unfrozen) {
    for (auto& item : p.owner->named_parameters(true))
      if (is_encoder_param(item.key()))
        item.value().set_requires_grad(true);
    optimizer.zero_grad(true);
    optimizer.activate();
  }
  if (policy != previous ||
      (!p.policy_installed && (policy.encoder_unfrozen || policy.augmentation_disabled))) {
    p.owner->invalidate_compilation();
    p.owner->optimize_for_inference(static_cast<int>(std::max<std::uint64_t>(1, p.rank_capacity)),
                                    true, p.options.compilation_mode);
    p.lanes->reconfigure(*p.owner, optimizer.parameter_names(), p.augmentation,
                         static_cast<int>(std::max<std::uint64_t>(1, p.rank_capacity)),
                         p.options.compilation_mode);
    agree_model_inventory(p.distributed, *p.owner, "epoch-activation");
    p.reducer->rebuild(optimizer.parameter_names(), optimizer.parameters(),
                       p.lanes->gradient_leaves());
  }
  p.policy_installed = true;
  p.normalization->begin_epoch(epoch);
  p.clock->begin_epoch(epoch);
  p.cursor = p.continuation.data.epoch == epoch ? p.continuation.data.next_microbatch : 0;
  p.resume_cursor = p.cursor;
  p.waves = 0;
  if (p.cursor % p.contributions || p.cursor > p.draws->microbatches)
    throw std::runtime_error("Resume cursor is outside a complete model attempt");
  if (p.cursor)
    p.metrics.restore_epoch(p.continuation.epoch_metrics);
  else
    p.metrics.reset_epoch();
  p.owner->train();
  optimizer.zero_grad(true);
  if (!defer_draws)
    begin_draws();
}

void TrainingModel::begin_draws() {
  auto& p = *impl_;
  p.snapshot.require_inactive();
  if (p.data_plan.storage_constrained()) {
    p.placement =
        p.data_plan.place(*p.draws, *p.loader, p.partition, p.distributed.rank,
                          p.options.automatic_batches, p.donors, p.cursor, p.augmentation);
    p.loader->begin_epoch(p.placement->schedule);
  } else {
    p.loader->begin_epoch(p.data_plan.rank_schedule(*p.draws, p.rank_slice),
                          checked_training_product(p.cursor, p.rank_slice.count));
  }
  p.epoch_started = std::chrono::steady_clock::now();
}

bool TrainingModel::exhausted() const {
  return impl_->cursor == impl_->draws->microbatches;
}

std::uint64_t TrainingModel::attempt(const std::stop_token& stop) {
  auto& p = *impl_;
  try {
    p.snapshot.require_inactive();
    if (exhausted())
      return 0;
    auto& optimizer = p.optimizer_build.optimizer;
    const bool timing =
        p.time_publications && p.observation->attempts >= TrainingRunObservation::warmup;
    p.reducer->begin_attempt(p.contributions, timing ? p.observation : nullptr);
    p.counts->begin_attempt();
    p.metrics.begin_attempt(p.contributions);
    auto ready =
        record_current_stream_event(p.events, p.options.device_id, "record trajectory parameters");
    if (!ready)
      throw std::runtime_error("training event capacity exhausted");
    auto& losses = p.losses;
    losses.begin_attempt();
    const bool uses_donors = p.augmentation.copy_paste_enabled();
    std::size_t contributed = 0;
    while (contributed < p.contributions) {
      const auto wave_size =
          std::min(static_cast<std::size_t>(p.lane_capacity), p.contributions - contributed);
      ParallelTrainingWave<TrainLaneResult> wave(wave_size, p.counts);
      const bool synchronize = p.normalization->size() != 0;
      if (synchronize)
        p.normalization->begin_window(
            p.placement ? std::optional(p.placement->card_images.at(p.cursor)) : std::nullopt);
      bool empty_wave = true;
      const auto empty = [&] {
        wave.add_empty();
        p.reducer->contribute_empty();
      };
      try {
        for (std::size_t lane = 0; lane < wave_size; ++lane) {
          const auto microbatch = p.cursor;
          try {
            if (stop.stop_requested())
              throw data::ReadCancelled{};
            const auto local_count = p.draw_count(microbatch);
            std::span<const TrainingDonorDescriptor> current_donors;
            if (p.lanes->has_prepared())
              p.lanes->await_preparation();
            else if (uses_donors)
              current_donors =
                  p.placement ? p.draw_donors(microbatch)
                              : p.donors.prepare_draw(*p.loader, *p.draws->schedule, p.rank_slice,
                                                      microbatch, p.augmentation);
            if (local_count) {
              DatasetBatchLease checkout(p.loader, p.checkout_retirement[lane]);
              mmltk::backend::data::Batch batch;
              const auto waiting = p.observation ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
              if (!p.loader->next_batch(batch)) {
                if (p.loader->stop_requested())
                  throw data::ReadCancelled{};
                throw std::runtime_error(
                    "global training plan ended before its admitted microbatch");
              }
              if (p.observation)
                p.observation->input_wait_seconds +=
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - waiting)
                        .count();
              checkout.Adopt(std::move(batch));
              if (checkout.batch(*p.loader).num_images != local_count)
                throw std::runtime_error("rank batch differs from admitted slice");
              wave.add(p.lanes->enqueue(
                  std::move(checkout), &*ready, p.contributions,
                  p.scaler.enabled() ? p.scaler.current_scale() : 1.0, p.parameter_version,
                  p.detection, p.options.device_id, p.shard.seed, p.epoch, p.distributed.rank,
                  microbatch, p.precision.autocast_dtype != torch::kFloat32,
                  p.precision.autocast_dtype, supervision_route(p.options.training_supervision),
                  p.counts, *p.reducer, lane, current_donors, synchronize));
              empty_wave = false;
            } else
              empty();
            if (uses_donors) {
              if (p.placement) {
                const auto offset = checked_training_product(
                    microbatch - p.placement->first_microbatch, p.options.batch_size);
                const auto stream = microbatch % (p.donors.state().size() / p.options.batch_size);
                p.donors.replace(
                    stream,
                    std::span(p.placement->replacements).subspan(offset, p.options.batch_size));
              } else
                p.donors.commit();
            }
          } catch (const data::ReadCancelled&) {
            if (!stop.stop_requested())
              throw;
            if (p.lanes->has_prepared())
              p.lanes->discard_prepared();
            p.donors.discard();
            empty();
          }
          p.clock->consume_microbatch();
          ++p.cursor;
        }
        contributed += wave_size;
        // Every admitted job, including each count publisher, precedes the
        // prospective job in the shared pool. The first draw of each wave uses
        // physical lane zero, even after a partial final wave.
        const bool owns_next_wave =
            contributed < p.contributions ||
            p.options.lane_configuration.mode == TrainLaneMode::SharedGradients;
        if (!stop.stop_requested() && owns_next_wave && p.cursor < p.draws->microbatches &&
            p.draw_count(p.cursor))
          p.lanes->prepare_next(
              0, p.donors, p.placement ? p.placement->schedule : p.draws->schedule,
              p.placement ? TrainingRankSlice{0, p.draw_count(p.cursor)} : p.rank_slice,
              p.shard.seed, p.epoch, p.distributed.rank, p.cursor, p.detection.include_masks,
              p.placement ? std::optional(p.draw_donors(p.cursor)) : std::nullopt);
        wave.resolve_counts();
        if (synchronize && empty_wave)
          p.normalization->empty_window();
        if (!synchronize && contributed == p.contributions)
          p.reducer->enable_gradient_launch_after_counts();
        wave.settle([&](std::optional<TrainLaneResult>& slot) {
          if (!slot || slot->read_cancelled) {
            if (slot) {
              // A cancelled worker has already published its zero target count.
              if (!stop.stop_requested())
                throw data::ReadCancelled{};
              if (synchronize)
                p.normalization->empty_window();
              p.reducer->contribute_empty();
            }
            p.metrics.accumulate_empty();
            return;
          }
          auto& value = *slot;
          p.lanes->settle(value, p.options.device_id);
          losses.accumulate(std::move(value.loss_terms));
          p.metrics.accumulate(value.loss, value.class_loss, value.box_loss, value.scalars,
                               value.statistics);
        });
        if (synchronize) {
          p.normalization->finish_window();
          if (contributed == p.contributions)
            p.reducer->enable_gradient_launch_after_counts();
        }
      } catch (...) {
        // Claim a submission/admission error before the wave cancels its peers.
        p.failure(p.shard.model_id, std::current_exception());
        throw;
      }
      ++p.waves;
    }
    p.counts->finish_attempt();
    if (p.calibration)
      p.calibration->local_ready();
    const auto& gradients = p.reducer->finish_attempt();
    mmltk::common::logging::ScopedProfile profile_optimizer{"rfdetr.train.optimizer"};
    const auto found_inf =
        p.scaler.check_and_unscale_gradients_(gradients, optimizer.parameters().front().device());
    const auto waiting =
        p.observation ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    p.last_metrics = p.metrics.complete_step(found_inf, p.contributions, p.cursor, p.distributed,
                                             stop.stop_requested());
    if (p.observation)
      p.observation->completion_wait_seconds +=
          std::chrono::duration<double>(std::chrono::steady_clock::now() - waiting).count();
    p.counts->finalize_attempt();
    if (p.normalization->size())
      p.normalization->finalize_attempt();
    p.reducer->finalize_attempt();
    const bool overflow = !p.last_metrics.gradients_finite;
    if (!p.last_metrics.loss_finite || (overflow && !p.scaler.enabled())) {
      const auto failure = losses.failure(optimizer.parameters(), optimizer.parameter_names());
      if (!losses.details(optimizer.parameters(), optimizer.parameter_names()).empty())
        p.failure(p.shard.model_id, std::make_exception_ptr(failure));
      // Every rank reached the agreed fatal numerical decision. Settle its turn
      // before a healthy rank reports only the generic peer symptom.
      distributed_barrier(p.distributed);
      p.scaler.update(overflow);
      optimizer.zero_grad(true);
      throw failure;
    }
    if (p.last_metrics.stop_requested) {
      ready->retire();
      p.lanes->settle_targets();
      throw TrainingCancelled{};
    }
    p.clock->prepare_attempt();
    optimizer.set_lrs(p.clock->state().absolute_lrs, 1.0);
    optimizer.set_momentum(p.clock->state().held_momentum);
    const bool trace_update =
        p.observation && !p.observation->update_trace_directory.empty() &&
        p.clock->state().consumed_attempts < p.observation->update_trace_limit;
    const auto trace = [&](const char* stage) {
      const auto name = std::to_string(p.distributed.rank) + "-" +
                        std::to_string(p.shard.model_id) + "-" +
                        std::to_string(p.clock->state().consumed_attempts) + "-" + stage + ".pt";
      write_update_trace(optimizer,
                         std::filesystem::path(p.observation->update_trace_directory) / name);
    };
    if (trace_update)
      trace("before");
    if (!overflow && p.options.clip_max_norm > 0)
      optimizer.clip_grad_norm_(p.options.clip_max_norm);
    p.scaler.step(optimizer, overflow);
    if (trace_update)
      trace("after");
    p.scaler.update(overflow);
    optimizer.zero_grad(true);
    p.clock->finish_attempt(!overflow);
    if (p.ema)
      p.ema->update();
    if (p.observation) {
      const auto& clock = p.clock->state();
      p.observation->attempt_losses.push_back(p.last_metrics.step_loss);
      p.observation->chronology.push_back(
          {p.shard.model_id, clock.epoch, clock.consumed_attempts, clock.consumed_microbatches,
           clock.successful_updates,
           static_cast<std::int64_t>(p.ema ? p.ema->completed_updates() : 0),
           p.scaler.current_scale(), clock.held_momentum, p.scaler.growth_tracker(),
           clock.absolute_lrs});
    }
    if (overflow)
      mmltk::common::logging::warn([&](auto& logger) {
        logger.warn("model {} skipped optimizer update{}", p.shard.model_id,
                    losses.details(optimizer.parameters(), optimizer.parameter_names()));
      });
    ++p.parameter_version;
    ready->retire();
    p.lanes->harvest_timing();
    p.continuation.data.epoch = p.epoch;
    p.continuation.data.next_microbatch = p.cursor;
    return overflow ? 0 : checked_training_product(p.contributions, p.options.batch_size);
  } catch (const TrainingCancelled&) {
    throw;
  } catch (...) {
    const auto error = std::current_exception();
    p.failure(p.shard.model_id, error);
    try {
      p.lanes->discard_prepared();
    } catch (...) {
    }
    p.donors.discard();
    std::rethrow_exception(error);
  }
}

void TrainingModel::end_epoch() {
  mmltk::common::logging::ScopedProfile profile_drain{"rfdetr.train.drain_loader"};
  auto& p = *impl_;
  p.snapshot.require_inactive();
  if (!exhausted() || p.cursor == 0 || p.cursor % p.contributions)
    throw std::logic_error("incomplete training epoch");
  mmltk::backend::data::Batch batch{};
  while (p.loader->next_batch(batch))
    p.loader->release_batch(batch);
  p.lanes->settle_targets();
  p.epoch_closed = true;
  p.continuation.data.epoch = static_cast<std::uint64_t>(p.epoch) + 1;
  p.continuation.data.next_microbatch = 0;
}

std::size_t TrainingModel::admitted_lanes() const {
  return impl_->lane_capacity;
}

std::size_t TrainingModel::active_batch_norm() const {
  return impl_->normalization->size();
}

void TrainingModel::admit_batch_grant(const TrainingBatchGrant& grant) {
  auto& target = impl_->staged_resume ? impl_->staged_resume->continuation : impl_->continuation;
  target.batch_grant = grant;
}

void TrainingModel::capture_training_banks() {
  auto& p = *impl_;
  p.snapshot.require_inactive();
  p.normalization->capture(p.continuation.normalization);
}

namespace {
/// Named normalization buffer values for evaluation and checkpoint selection.
using RunningBuffers = std::vector<NormalizedModelStateEntry>;

/// Copies managed running buffers to CPU and rejects nonfinite calibration results.
RunningBuffers selected_buffers(NativeRfDetrModel& model,
                                const detail::TrainingNormalizationOwner& norm) {
  RunningBuffers result;
  for (const auto& entry : model.named_buffers(true))
    if (norm.owns_buffer(entry.key())) {
      auto value = entry.value().detach().to(torch::kCPU, entry.value().scalar_type(), false, true);
      if (!torch::isfinite(value).all().item<bool>())
        throw std::runtime_error("nonfinite calibrated running buffer");
      result.push_back({entry.key(), std::move(value)});
    }
  return result;
}

/// Rebuilds statistics from up to eight evenly spaced whole training draws while preserving
/// validation membership, augmentation draws and donor history.
void recalibrate(NativeRfDetrModel& model, detail::TrainingNormalizationOwner& norm,
                 const TrainingEpochDraws& draws, const TrainRequest& options,
                 const TrainingDataPlan& plan, const TrainingBatchPartition& partition,
                 const std::shared_ptr<data::DatasetLoader>& loader,
                 const std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner>& retirement,
                 bool physical_placement = true) {
  mmltk::common::logging::ScopedProfile profile{"rfdetr.train.recalibrate_batch_norm"};
  torch::NoGradGuard guard;
  model.train();
  norm.recalibrate([&] {
    // Evenly spaced whole draws from this trajectory's admitted membership.
    // The validation split, augmentation RNG, sampler and donor history are untouched.
    const auto rounds = std::min<std::uint64_t>(8, draws.microbatches);
    auto subset = std::make_shared<data::DatasetIndexSchedule>();
    for (std::uint64_t i = 0; i < rounds; ++i) {
      const auto index = checked_training_product(draws.microbatches, i) / rounds;
      const auto draw =
          draws.schedule->draw_range(index, options.batch_size, 0, options.batch_size);
      if (!draw)
        throw std::invalid_argument("incomplete BatchNorm calibration draw");
      subset->image_indices.append_range(draw->global.image_indices);
      subset->draw_keys.append_range(draw->global.draw_keys);
      if (!draws.schedule->microbatch_keys.empty())
        subset->microbatch_keys.push_back(draws.schedule->microbatch_keys.at(index));
    }
    auto representative = draws;
    representative.schedule = subset;
    representative.microbatches = rounds;
    const auto slice = partition.slice(options.distributed_rank);
    auto capacity = slice.count;
    std::optional<TrainingPlacedEpoch> placed;
    std::shared_ptr<const data::DatasetIndexSchedule> local;
    if (physical_placement && plan.storage_constrained()) {
      TrainingDonorHistory unused(1, options.batch_size);
      GpuAugmentationConfig clean;
      clean.enabled = false;
      placed = plan.place(representative, *loader, partition, options.distributed_rank,
                          options.automatic_batches, unused, 0, clean);
      local = placed->schedule;
      capacity = plan.storage_capacities(partition, options.automatic_batches)
                     .at(options.distributed_rank);
    } else
      local = plan.rank_schedule(representative, slice);
    std::unique_ptr<GpuBatchPreprocessor> pixels;
    torch::Tensor mask;
    if (capacity) {
      loader->begin_epoch(local);
      pixels = std::make_unique<GpuBatchPreprocessor>(
          capacity, loader->image_height(), loader->image_width(), options.device_id, at::kFloat);
      mask = torch::zeros(
          {static_cast<int64_t>(capacity), loader->image_height(), loader->image_width()},
          torch::TensorOptions()
              .device(ml::cuda::cuda_device(options.device_id))
              .dtype(torch::kBool));
    }
    const auto stream =
        ml::cuda::getCurrentCUDAStream(ml::cuda::checked_device_index(options.device_id)).stream();
    for (std::uint64_t i = 0; i < rounds; ++i) {
      const auto count =
          placed ? local->batch_offsets.at(i + 1) - local->batch_offsets.at(i) : slice.count;
      norm.begin_window(placed ? std::optional(placed->card_images.at(i)) : std::nullopt);
      if (!count)
        norm.empty_window();
      else
        try {
          DatasetBatchLease checkout(loader, retirement);
          data::Batch batch;
          if (!loader->next_batch(batch)) {
            if (loader->stop_requested())
              throw data::ReadCancelled{};
            throw std::runtime_error("incomplete BatchNorm recalibration input");
          }
          checkout.Adopt(std::move(batch));
          checkout.Handoff(reinterpret_cast<std::uintptr_t>(stream));
          const auto normalized = pixels->run(checkout.batch(*loader));
          checkout.Release();
          (void)model.forward(
              NestedTensor{normalized, mask.narrow(0, 0, static_cast<std::int64_t>(count))}, false);
          pixels->record_consumer(stream);
        } catch (const data::ReadCancelled&) {
          if (!loader->stop_requested() || !physical_placement)
            throw;
          norm.empty_window();
        }
      norm.finish_window();
    }
    if (capacity) {
      data::Batch tail;
      while (loader->next_batch(tail))
        loader->release_batch(tail);
    }
  });
}
}  // namespace

void TrainingModel::prepare_evaluation() {
  auto& p = *impl_;
  auto& norm = *p.normalization;
  if (!norm.size())
    return;
  if (!p.epoch_closed)
    throw std::logic_error("BatchNorm recalibration requires drained training");
  const auto retirement = p.checkout_retirement.empty() ? nullptr : p.checkout_retirement.front();
  const auto run = [&] {
    recalibrate(*p.owner, norm, *p.draws, p.options, p.data_plan, p.partition, p.loader,
                retirement);
  };
  p.ema_buffers.clear();
  // The ordinary snapshot owns the canonical ordinary bank. Preserve it
  // while deriving a separate bank on all contributors with EMA selected.
  if (norm.needs_recalibration() ||
      p.options.lane_configuration.mode == TrainLaneMode::PeriodicAveraging)
    detail::with_preserved_training_generators(p.options.device_id, run);
  if (!p.ema)
    return;
  p.ordinary_buffers = selected_buffers(*p.owner, norm);
  ModelEma::Selection selection(*p.ema, *p.owner, p.ordinary_buffers);
  detail::with_preserved_training_generators(p.options.device_id, run);
  p.ema_buffers = selected_buffers(*p.owner, norm);
  selection.restore();
}

void TrainingModel::calibrate_selection(NativeRfDetrModel& model,
                                        std::shared_ptr<data::DatasetLoader> loader,
                                        RunningBuffers& values) {
  auto& p = *impl_;
  TrainRequest local;
  local.device_id = p.options.device_id;
  local.batch_size = p.options.batch_size;
  DistributedContext solo;
  solo.device_id = local.device_id;
  (void)model.load_normalized_state(values, true);
  const auto original = p.owner->batch_norm_inventory();
  auto candidate = model.batch_norm_inventory();
  for (const auto& layer : candidate) {
    const auto found = std::ranges::find(original, layer.name, &detail::BatchNormLayer::name);
    if (found == original.end())
      throw std::invalid_argument("selection normalization inventory differs");
    if (!found->module->active())
      for (auto& parameter : layer.module->parameters())
        parameter.set_requires_grad(false);
  }
  const TrainingBatchPartition partition(local);
  detail::TrainingNormalizationOwner norm(std::move(candidate), local, partition, solo, 1);
  norm.start(nullptr);
  norm.begin_epoch(0);
  auto retirement = std::make_shared<frameworks::gpu::TerminalCudaRetirementOwner>(1U);
  recalibrate(model, norm, *p.draws, local, p.data_plan, partition, loader, retirement, false);
  for (auto& buffer : selected_buffers(model, norm)) {
    auto found = std::ranges::find(values, buffer.name, &NormalizedModelStateEntry::name);
    if (found == values.end())
      throw std::invalid_argument("missing native selection running buffer");
    found->tensor = std::move(buffer.tensor);
  }
}

TrainingSnapshotPublication TrainingModel::begin_publication() {
  auto& p = *impl_;
  p.snapshot.require_inactive();
  p.continuation.schedule = p.clock->state();
  p.continuation.epoch_policy = p.epoch_policy.state();
  p.continuation.epoch_metrics = p.metrics.state();
  p.continuation.data.donors = p.donors.state();
  return p.snapshot.begin(p.ordinary, p.optimizer_build.optimizer.eligible_parameter_names(),
                          p.ema ? &*p.ema : nullptr, p.ema_buffers);
}

TrainingMetricProgress TrainingModel::progress(TrainingPhase phase) const {
  const auto& p = *impl_;
  TrainingMetricProgress value;
  value.phase = phase;
  value.model_id = p.shard.model_id;
  value.scope = TrainingRecordScope::Model;
  value.epoch = p.epoch;
  value.total_epochs = p.options.epochs;
  value.distribution = p.distribution;
  value.completed_batches = p.cursor;
  value.total_batches = p.draws->microbatches;
  value.completed_images = checked_training_product(p.cursor, p.options.batch_size);
  value.total_images = checked_training_product(p.draws->microbatches, p.options.batch_size);
  value.completed_waves = p.waves;
  value.optimizer_steps = p.cursor / p.contributions;
  value.global_optimizer_step = p.clock->state().consumed_attempts;
  value.steps_per_epoch = p.draws->attempts;
  value.train_lanes = p.lane_capacity;
  value.rank_local = false;
  value.elapsed_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - p.epoch_started).count();
  value.batches_per_second =
      value.elapsed_seconds > 0
          ? static_cast<double>(p.cursor - p.resume_cursor) / value.elapsed_seconds
          : 0;
  value.images_per_second = value.batches_per_second * static_cast<double>(p.options.batch_size);
  value.scalars = p.metrics.state().scalar_means();
  const auto denominator =
      static_cast<double>(std::max<std::uint64_t>(1, p.metrics.state().microbatches));
  value.train_loss = p.metrics.state().loss_sum / denominator;
  value.class_loss = p.metrics.state().class_loss_sum / denominator;
  value.box_loss = p.metrics.state().box_loss_sum / denominator;
  value.step_loss = p.last_metrics.step_loss;
  value.step_class_loss = p.last_metrics.step_class_loss;
  value.step_box_loss = p.last_metrics.step_box_loss;
  value.scalars.total =
      p.metrics.state().microbatches ? std::optional{value.train_loss} : std::nullopt;
  value.scalars.images_per_second = value.images_per_second;
  const auto& lrs = p.clock->state().absolute_lrs;
  if (!lrs.empty()) {
    const auto [low, high] = std::minmax_element(lrs.begin(), lrs.end());
    value.scalars.learning_rate = lrs.front();
    value.scalars.learning_rate_min = *low;
    value.scalars.learning_rate_max = *high;
  }
  if (p.epoch_closed)
    value.epoch_global_loss = p.metrics.epoch_average();
  return value;
}

EvalPassResult TrainingModel::evaluate(
    TrainingValidationRuntime& validation, EvaluatedWeights kind,
    const std::function<void(const PhaseTiming&, std::size_t)>& report_progress) {
  auto& p = *impl_;
  validation.drain();
  std::optional<ModelEma::Selection> selection;
  if (kind == EvaluatedWeights::Ema) {
    if (!p.ema)
      throw std::logic_error("EMA evaluation was not admitted");
    selection.emplace(*p.ema, *p.owner, p.ordinary_buffers);
    selection->install_buffers(p.ema_buffers);
  }
  auto evaluation_options = p.options;
  if (p.options.lane_configuration.mode != TrainLaneMode::SharedGradients)
    evaluation_options.output_dir /= "model-" + std::to_string(p.shard.model_id) +
                                     (kind == EvaluatedWeights::Ema ? "/ema" : "/ordinary");
  auto result = evaluate_model(evaluation_options, validation, *p.owner,
                               EvaluationPurpose::ScheduledValidation, kind, p.epoch,
                               p.parameter_version, report_progress);
  validation.drain();
  if (selection)
    selection->restore();
  p.owner->train();
  return result;
}

TrainingArtifactCandidate TrainingModel::save_candidate(
    const NativeCheckpointMetadata& metadata, const std::filesystem::path& directory,
    std::string_view session, std::string_view initialization, std::string_view configuration,
    std::string_view validation, std::uint64_t merge, EvaluatedWeights weights,
    const EvalSummary& summary) {
  auto& p = *impl_;
  const auto metric = training_selection_metric(summary, p.owner->config().task);
  TrainingArtifact value;
  value.session_id = session;
  value.model_id = p.shard.model_id;
  value.initialization = initialization;
  value.configuration = configuration;
  value.validation = validation;
  value.epoch = p.epoch;
  value.attempt = p.clock->state().consumed_attempts;
  value.merge = merge;
  value.weights = weights;
  value.selection_metric = metric;
  value.evaluation = summary;
  value.path =
      std::filesystem::absolute(directory) /
      ("model-" + std::to_string(value.model_id) + "-epoch-" + std::to_string(value.epoch) + "-" +
       (weights == EvaluatedWeights::Ema ? "ema-" : "ordinary-") + training_artifact_identity() +
       ".pt");
  p.snapshot.save_weights(value.path, metadata, weights == EvaluatedWeights::Ema,
                          p.options.class_layout_path);
  auto admission = std::make_shared<TrainingArtifactAdmission>(value.path);
  value = admission->describe(std::move(value));
  admission->release_decoded_state();
  return {std::move(value), std::move(admission)};
}

void TrainingModel::remember_candidate(TrainingArtifactCandidate value) {
  if (value.artifact.model_id != id() || !value.admission)
    throw std::invalid_argument("invalid model validation candidate");
  value.admission->require_matches(value.artifact);
  if (!impl_->best || *value.artifact.selection_metric > *impl_->best->artifact.selection_metric)
    impl_->best = std::move(value);
}

void TrainingModel::save_ordinary_epoch(const NativeCheckpointMetadata& metadata,
                                        const std::filesystem::path& directory) {
  auto& p = *impl_;
  p.snapshot.save_weights(
      directory / ("model-" + std::to_string(id()) + "-epoch-" + std::to_string(p.epoch) +
                   "-ordinary-" + training_artifact_identity() + ".pt"),
      metadata, false, p.options.class_layout_path);
}

const std::optional<TrainingArtifactCandidate>& TrainingModel::best() const {
  return impl_->best;
}

void TrainingModel::save_resume(const std::filesystem::path& path,
                                const NativeCheckpointMetadata& metadata, std::string_view attempt,
                                const std::filesystem::path& original_descriptor,
                                const TrainRequest& original_request) {
  mmltk::common::logging::ScopedProfile profile_resume{"rfdetr.train.save.resume"};
  auto& p = *impl_;
  p.snapshot.save_resume(path, metadata, p.optimizer_build.optimizer, p.scaler,
                         reusable_train_request(p.options, &original_request), p.epoch,
                         p.ema ? p.ema->completed_updates() : 0, attempt, original_descriptor,
                         p.options.class_layout_path, p.continuation);
}

NativeRfDetrModel& TrainingModel::model() {
  impl_->snapshot.require_inactive();
  return *impl_->owner;
}

const std::vector<NormalizedModelStateEntry>& TrainingModel::merge_state() const {
  return impl_->normalization->has_banks() ? impl_->merge_state : impl_->ordinary;
}

std::uint64_t TrainingModel::id() const {
  return impl_->shard.model_id;
}

const TrainingScheduleState& TrainingModel::schedule() const {
  return impl_->clock->state();
}

void TrainingModel::ordinary_changed() {
  impl_->snapshot.require_inactive();
  ++impl_->parameter_version;
}
}  // namespace mmltk::backend::models::rfdetr
