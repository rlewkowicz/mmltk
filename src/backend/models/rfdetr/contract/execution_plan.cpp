#include "execution_plan.h"
#include "workflow_requests.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <algorithm>
#include "common/math/deterministic_sampling.h"
#include <cmath>
#include <limits>
#include <stdexcept>

namespace mmltk::backend::models::rfdetr {
std::uint64_t checked_training_product(const std::uint64_t left, const std::uint64_t right) {
  if (right && left > std::numeric_limits<std::uint64_t>::max() / right)
    throw std::invalid_argument("training logical count overflows");
  return left * right;
}

std::uint64_t training_stochastic_key(std::uint64_t seed, const std::uint64_t model,
                                      const std::uint64_t epoch, const std::uint64_t occurrence,
                                      const std::uint64_t purpose) noexcept {
  /// Mix model and sample coordinates into reproducible training seeds.
  using mmltk::common::math::deterministic_mix64;
  for (const auto value : {model, epoch, occurrence, purpose})
    seed = deterministic_mix64(seed ^ deterministic_mix64(value));
  return seed;
}

void resize_training_models(TrainLaneConfiguration& configuration, const std::size_t count,
                            const TrainRecipeSettings& recipe, const std::uint64_t session_seed) {
  if (count == 0 || count > kMaximumTrainingModels)
    throw std::invalid_argument("model count must be between one and sixteen");
  if (configuration.next_model_id == 0 ||
      count - std::min(count, configuration.models.size()) >
          std::numeric_limits<std::uint64_t>::max() - configuration.next_model_id)
    throw std::invalid_argument("training model identity exhausted");
  configuration.models.resize(std::min(count, configuration.models.size()));
  while (configuration.models.size() < count) {
    const auto id = configuration.next_model_id++;
    configuration.models.push_back(
        {id, training_stochastic_key(session_seed, id, 0, 0), recipe, 1});
  }
}

void validate_training_configuration(const TrainRequest& request) {
  if (!train_recipe_valid(request.recipe))
    throw std::invalid_argument(
        "invalid training recipe: UltralyticsLinear requires SGD; Nesterov requires SGD with "
        "positive momentum");
  if (request.data_policy.rare_threshold <= 0 ||
      mmltk::frameworks::reflection::validate_reflected_fields(request.data_policy))
    throw std::invalid_argument("invalid training data policy");
  const auto& config = request.lane_configuration;
  if (mmltk::frameworks::reflection::validate_reflected_fields(config) || request.lanes < 1 ||
      request.grad_accum_steps < 1 || request.batch_size == 0)
    throw std::invalid_argument("invalid training lane configuration");
  if (config.mode != TrainLaneMode::SharedGradients &&
      config.models.size() != static_cast<std::size_t>(request.lanes))
    throw std::invalid_argument("independent training lane count must match model entries");
  double coefficients = 0;
  for (std::size_t index = 0; index < config.models.size(); ++index) {
    const auto& model = config.models[index];
    if (model.model_id >= config.next_model_id || !train_recipe_valid(model.recipe))
      throw std::invalid_argument("invalid training model identity or recipe");
    for (std::size_t prior = 0; prior < index; ++prior)
      if (config.models[prior].model_id == model.model_id)
        throw std::invalid_argument("duplicate training model identity");
    coefficients += model.coefficient;
  }
  if (effective_final_policy(config) == TrainFinalPolicy::Explicit &&
      (!(coefficients > 0) || !std::isfinite(coefficients)))
    throw std::invalid_argument("explicit final coefficients require a finite positive sum");
}

std::span<const int> training_devices(const TrainRequest& request) noexcept {
  if (!request.worker_devices.empty())
    return request.worker_devices;
  if (!request.device_ids.empty())
    return request.device_ids;
  return {&request.device_id, 1U};
}

TrainingWorkerRole::TrainingWorkerRole(const TrainRequest& request, int rank)
    : rank_(rank), per_card_(request.worker_devices.empty() ? 1 : kWorkersPerCard) {
  // Rank requests retain membership and any explicit worker order. Their
  // physical device selection and NUMA overrides were cleared at launch.
  const auto devices = training_devices(request);
  if (devices.size() > kMaximumTrainingDevices ||
      !frameworks::reflection::enum_contains(request.transport))
    throw std::invalid_argument("invalid training device set or transport");
  world_ = request.distributed_worker ? request.distributed_world_size
                                      : static_cast<int>(devices.size());
  if (rank < 0 || rank >= world_ || world_ > static_cast<int>(kMaximumTrainingDevices) ||
      (request.distributed_worker &&
       (world_ < 2 || request.distributed_rank < 0 || request.distributed_rank >= world_)))
    throw std::invalid_argument("inconsistent training worker coordinates");
  if (!request.worker_plan.empty() &&
      request.worker_plan.size() != static_cast<std::size_t>(world_))
    throw std::invalid_argument("incomplete worker placement");
  if (paired() && (world_ != kPublicationCards * kWorkersPerCard ||
                   request.worker_devices.size() != static_cast<std::size_t>(world_) ||
                   (!request.distributed_worker && request.device_ids.size() != kPublicationCards)))
    throw std::invalid_argument("the worker hierarchy requires two workers per selected GPU");
  const auto cards = static_cast<std::size_t>(card_count());
  if (!request.device_ids.empty() && request.device_ids.size() != cards)
    throw std::invalid_argument("inconsistent training device count");
  transport_ = training_transport(request.transport, cards, paired());
  if (transport_ != request.transport) {
    if (!paired())
      throw std::invalid_argument("transport is incompatible with the selected training placement");
    if (request.distributed_worker)
      throw std::invalid_argument("unbound paired worker transport");
  }
}

std::optional<TrainingWorkerRole::Communicator> TrainingWorkerRole::communicator() const noexcept {
  if (world_ == 1)
    return {};
  if (!local_exchange())
    return Communicator{rank_, world_};
  if (local_rank() != 0)
    return {};
  return Communicator{card(), card_count()};
}

bool requires_training_grant(const TrainRequest& request) {
  return !request.worker_devices.empty() ||
         static_cast<const TrainingBatchPolicy&>(request) != TrainingBatchPolicy{};
}

int training_execution_lanes(const TrainRequest& request) {
  const TrainingWorkerRole role(request, request.distributed_rank);
  if (request.lanes < 1 || request.execution_lanes < 0 || request.execution_lanes > request.lanes ||
      request.desktop_reserve_mib < 0)
    throw std::invalid_argument(
        "execution lanes must fit logical lanes and desktop reserve must be nonnegative");
  return request.execution_lanes ? request.execution_lanes : role.paired() ? 1 : request.lanes;
}

TrainingBatchPartition::TrainingBatchPartition(const TrainRequest& request)
    : role_(request, request.distributed_rank) {
  const auto world = static_cast<std::size_t>(role_.world_size());
  const auto& caps = request.rank_caps;
  const auto& manual = request.rank_batches;
  if (!request.batch_size || request.batch_size > std::numeric_limits<int>::max() ||
      (!manual.empty() && manual.size() != world) || (!caps.empty() && caps.size() != world) ||
      std::ranges::any_of(caps, [](int n) { return n < 0; }))
    throw std::invalid_argument(
        "training requires a positive global batch and one nonnegative count or cap per worker");
  const int batch = static_cast<int>(request.batch_size);
  const auto cap = [&](std::size_t i) {
    return caps.empty() ? batch : std::min(caps[i], batch);
  };
  // Allocate equal shares with deterministic front remainder. Each capped
  // round removes at least one worker, independent of the number of images.
  int remaining = manual.empty() ? batch : 0;
  while (remaining) {
    int available = 0;
    for (std::size_t i = 0; i < world; ++i)
      available += counts_[i] < cap(i);
    if (!available)
      throw std::invalid_argument("worker caps cannot admit the global training batch");
    const int quota = remaining / available;
    int extra = remaining % available;
    for (std::size_t i = 0; i < world; ++i) {
      const int room = cap(i) - counts_[i];
      if (!room)
        continue;
      const int offered = std::min(room, quota + (extra > 0));
      if (extra)
        --extra;
      counts_[i] += offered;
      remaining -= offered;
    }
  }
  int prefix = 0, minimum = batch, maximum = 0;
  for (std::size_t i = 0; i < world; ++i) {
    if (!manual.empty())
      counts_[i] = manual[i];
    const int count = counts_[i];
    if (count < 0 || count > cap(i))
      throw std::invalid_argument("local training batch outside worker cap");
    // The checked global prefix also bounds every nonnegative card subtotal.
    if (count > batch - prefix)
      throw std::invalid_argument("worker counts must sum to the global training batch");
    offsets_[i] = prefix;
    prefix += count;
    card_totals_[TrainingWorkerRole(request, static_cast<int>(i)).card()] += count;
    minimum = std::min(minimum, count);
    maximum = std::max(maximum, count);
  }
  if (prefix != batch)
    throw std::invalid_argument("worker counts must sum to the global training batch");
  distribution_ = {world, static_cast<std::uint64_t>(minimum), static_cast<std::uint64_t>(maximum)};
}

TrainingRankSlice TrainingBatchPartition::slice(int rank) const {
  if (rank < 0 || rank >= role_.world_size())
    throw std::invalid_argument("invalid training rank slice");
  return {static_cast<std::uint64_t>(offsets_[rank]), static_cast<std::uint64_t>(counts_[rank])};
}

ExecutionFacts derive_execution_facts(const TrainRequest& request, const std::uint64_t revision) {
  validate_training_configuration(request);
  const bool shared = request.lane_configuration.mode == TrainLaneMode::SharedGradients;
  const auto k = checked_training_product(request.grad_accum_steps, shared ? request.lanes : 1);
  const auto effective = checked_training_product(request.batch_size, k);
  return {
    .settings_revision = revision,
    .logical_models = shared ? 1U : static_cast<std::uint64_t>(request.lanes),
    .microbatches_per_attempt = k,
    .effective_batch_per_model = effective,
    .aggregate_round_images = checked_training_product(
        checked_training_product(request.batch_size, request.grad_accum_steps), request.lanes),
    .configured_capacity = static_cast<std::uint64_t>(request.lanes),
    .limitation = shared ? ExecutionLimitation::None
                  : request.lane_configuration.mode == TrainLaneMode::Independent
                      ? ExecutionLimitation::ExperimentalIndependentModels
                      : ExecutionLimitation::ExperimentalPeriodicAveraging};
}

namespace {
/// Derive planned image capacity from positive batch and lane counts, rejecting overflow.
ExecutionFacts inference_facts(std::size_t batch, int lanes, std::uint64_t revision) {
  if (!batch || lanes < 1)
    throw std::invalid_argument("inference batch and lanes must be positive");
  const auto effective = checked_training_product(batch, lanes);
  return {.settings_revision = revision,
          .effective_batch_per_model = effective,
          .aggregate_round_images = effective,
          .configured_capacity = static_cast<std::uint64_t>(lanes)};
}
}  // namespace

ExecutionFacts derive_training_validation_facts(const TrainRequest& request,
                                                std::uint64_t revision) {
  return inference_facts(request.val_batch_size ? request.val_batch_size : request.batch_size,
                         request.validation_lanes, revision);
}

ExecutionFacts derive_execution_facts(const ValidateRequest& request, std::uint64_t revision) {
  return inference_facts(request.batch_size, request.lanes, revision);
}

ExecutionFacts derive_execution_facts(const PredictRequest& request, std::uint64_t revision) {
  return inference_facts(request.batch_size, request.lanes, revision);
}
}  // namespace mmltk::backend::models::rfdetr
