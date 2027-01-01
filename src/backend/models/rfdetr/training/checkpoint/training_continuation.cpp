#include "frameworks/reflection/reflected_field_policy.h"
#include "backend/models/rfdetr/contract/training_request_json.h"
#include "detail/training_continuation.h"
#include "distributed/detail/training_normalization_state.h"
#include "common/io/file_digest.h"
#include "frameworks/serialization/reflected_json.h"
#include "pch_std.h"
#include "backend/ml/torch/archive.h"
#include "backend/ml/torch/archive_cbor.h"
#include "detail/checkpoint_private.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::backend::models::rfdetr {
void validate_resume_continuation_manifest(const ResumeContinuationManifest& manifest) {
  if (manifest.ema_requested != manifest.ema_present) {
    throw std::runtime_error(
        manifest.ema_requested
            ? "native RF-DETR resume checkpoint is missing required EMA state"
            : "native RF-DETR resume checkpoint contains EMA state while EMA is disabled");
  }
  if (manifest.scaler_scale.has_value() != manifest.scaler_growth_tracker.has_value()) {
    throw std::runtime_error(
        "native RF-DETR resume checkpoint gradient scaler state is incomplete");
  }
  const auto valid_scale = [](double value) {
    if (!std::isfinite(value) || value <= 0.0 || value > std::numeric_limits<float>::max())
      return false;
    const auto scale = static_cast<float>(value);
    if (!std::isfinite(scale) || scale <= 0.F)
      return false;
    const float inverse = 1.F / scale;
    return std::isfinite(inverse) && inverse > 0.F;
  };
  if ((manifest.scaler_scale.has_value() && !valid_scale(*manifest.scaler_scale)) ||
      (manifest.scaler_growth_tracker.has_value() &&
       (*manifest.scaler_growth_tracker < 0 ||
        *manifest.scaler_growth_tracker > static_cast<int64_t>(std::numeric_limits<int>::max())))) {
    throw std::runtime_error("native RF-DETR resume checkpoint gradient scaler state is invalid");
  }
}

namespace detail {
/// Uses bounded reflected CBOR for structured training request conversion.
namespace serialization = mmltk::frameworks::serialization;
/// Uses the ML archive codec for tensor-backed checkpoint records.
namespace archive_serialization = mmltk::backend::ml::serialization;

namespace {
/// Restricts nested continuation records to 32 levels within reflected byte limits.
constexpr archive_serialization::CborArchiveBudget kContinuationCborBudget{
  .max_items = std::numeric_limits<std::uint64_t>::max(), .max_depth = 32};
/// Bounds saved training requests to 4096 items and 32 levels of nesting.
constexpr archive_serialization::CborArchiveBudget kTrainingConfigurationCborBudget{
  .max_items = 4096, .max_depth = 32};

/// Visits continuation fields in reflected order using their member names as archive keys.
template <class Values, class Visitor>
void visit_continuation_values(Values& values, Visitor&& visitor) {
  frameworks::reflection::visit_materialized_members<TrainingContinuationValues>(
      [&]<class Field>(const auto& fact) {
        visitor.template operator()<Field>(fact.member_name.data(), values.*Field::pointer);
      });
}
/// Uses double precision and signed 64-bit archive scalars to preserve comparisons before
/// narrowing.
template <class T>
using ArchiveScalar = std::conditional_t<
    std::is_floating_point_v<T>, double,
    std::conditional_t<std::is_integral_v<T> && !std::is_same_v<T, bool>, int64_t, T>>;

/// Writes a native scalar or a bounded CBOR record according to the reflected field type.
template <class T>
void write_scalar(torch::serialize::OutputArchive& archive, const char* key, const T& value) {
  if constexpr (std::is_same_v<T, std::string>)
    mmltk::backend::ml::serialization::write_string(archive, key, value);
  else if constexpr (std::is_same_v<T, bool>)
    mmltk::backend::ml::serialization::write_bool(archive, key, value);
  else if constexpr (std::is_integral_v<T>)
    mmltk::backend::ml::serialization::write_int(archive, key, static_cast<int64_t>(value));
  else if constexpr (std::is_floating_point_v<T>)
    mmltk::backend::ml::serialization::write_double(archive, key, static_cast<double>(value));
  else {
    archive_serialization::write_cbor_record(archive, key, value, kContinuationCborBudget,
                                             "invalid continuation structure");
  }
}

/// Requires the named continuation field and decodes its scalar or structured archive
/// representation.
template <class T>
auto read_scalar(torch::serialize::InputArchive& archive, const char* key) {
  /// Selects the stored numeric width before validating any conversion to runtime types.
  using Scalar = ArchiveScalar<T>;
  if constexpr (std::is_arithmetic_v<Scalar> || std::same_as<Scalar, std::string>) {
    const auto value = mmltk::backend::ml::serialization::read_optional_value<Scalar>(archive, key);
    if (!value)
      throw std::runtime_error(std::string("full training checkpoint is missing ") + key);
    return *value;
  } else {
    return archive_serialization::read_cbor_record<T>(
        archive_serialization::require_tensor(archive, key), kContinuationCborBudget,
        "invalid continuation structure", "invalid continuation values",
        {.require_contiguous = true, .allow_empty = true});
  }
}

/// Cross-checks scalar ranges, request products, capacity, data cursors, partial metrics and
/// scheduler clocks.
void validate_values(const TrainingContinuationValues& values, const TrainRequest& request,
                     bool present_ema, bool legacy = false) {
  const bool requested_ema = request.use_ema;
  visit_continuation_values(values, [&]<class Field, class T>(const char*, const T& value) {
    if constexpr (std::same_as<T, int64_t>) {
      if constexpr (Field::pointer == &TrainingContinuationValues::epoch) {
        if (value < 0 || value >= std::numeric_limits<int>::max())
          throw std::runtime_error("invalid checkpoint epoch");
      } else if constexpr (Field::pointer == &TrainingContinuationValues::ema_completed_updates) {
        if (value < 0 || value == std::numeric_limits<int64_t>::max() ||
            (!requested_ema && value != 0))
          throw std::runtime_error("invalid checkpoint EMA completed update count");
      } else
        static_assert(Field::pointer == &TrainingContinuationValues::grad_scaler_growth_tracker);
    } else if constexpr (std::same_as<T, std::string>) {
      constexpr auto limit =
          frameworks::reflection::policy_of_member<Field::pointer>().maximum_bytes;
      if constexpr (Field::pointer == &TrainingContinuationValues::training_attempt_id) {
        if (value.empty() || value.size() > limit)
          throw std::runtime_error("invalid checkpoint attempt identity");
      } else if (value.size() > limit)
        throw std::runtime_error("invalid original checkpoint descriptor provenance");
    }
  });
  validate_resume_continuation_manifest(
      {requested_ema, present_ema, values.grad_scaler_scale, values.grad_scaler_growth_tracker});
  const auto expected = derive_execution_facts(request, values.execution.settings_revision);
  if (values.execution.logical_models != expected.logical_models ||
      values.execution.microbatches_per_attempt != expected.microbatches_per_attempt ||
      values.execution.effective_batch_per_model != expected.effective_batch_per_model ||
      values.execution.aggregate_round_images != expected.aggregate_round_images ||
      values.execution.configured_capacity != expected.configured_capacity)
    throw std::runtime_error("checkpoint execution products differ from saved request");
  const auto& normalization = values.normalization;
  const auto role = TrainingWorkerRole(request, request.distributed_rank);
  const auto& peaks = values.batch_grant.card_peak_bytes;
  const auto& baseline = values.batch_grant.card_baseline_bytes;
  if ((!legacy && requires_training_grant(request)) != !peaks.empty() ||
      peaks.size() != baseline.size() ||
      (!peaks.empty() && (peaks.size() != static_cast<std::size_t>(role.card_count()) ||
                          request.rank_batches.empty())))
    throw std::runtime_error("missing or inconsistent training memory grant");
  const auto& grant = values.batch_grant;
  if (peaks.empty()) {
    if (!grant.rank_workers.empty() || !grant.test_identity.empty())
      throw std::runtime_error("capacity without a training memory grant");
  } else {
    if (grant.rank_workers.size() != static_cast<std::size_t>(role.world_size()) ||
        std::ranges::any_of(grant.rank_workers, [](int n) { return n <= 0; }))
      throw std::runtime_error("invalid training worker capacity");
    if (!request.test_compiled_path.empty() && grant.test_identity.empty())
      throw std::runtime_error("missing training test capacity");
    if (!grant.test_identity.empty())
      (void)common::io::parse_sha256_hex(grant.test_identity);
  }
  for (std::size_t card = 0; card < peaks.size(); ++card)
    if (!baseline[card] || peaks[card] <= baseline[card])
      throw std::runtime_error("invalid training memory grant");
  const NormalizationBankLayout layout(request.normalization, role, normalization.layers);
  layout.validate(normalization, training_devices(request),
                  static_cast<std::uint64_t>(values.epoch));
  const auto donor_streams =
      request.lane_configuration.mode == TrainLaneMode::SharedGradients ? request.lanes : 1;
  if (!values.data.plan_hash ||
      values.data.donors.size() != checked_training_product(request.batch_size, donor_streams) ||
      values.data.epoch < static_cast<std::uint64_t>(values.epoch) ||
      values.data.epoch > static_cast<std::uint64_t>(values.epoch) + 1 ||
      (values.data.epoch > static_cast<std::uint64_t>(values.epoch) &&
       values.data.next_microbatch != 0) ||
      values.data.next_microbatch % expected.microbatches_per_attempt)
    throw std::runtime_error("invalid checkpoint logical data continuation");
  if (values.data.next_microbatch &&
      (values.epoch_metrics.microbatches != values.data.next_microbatch ||
       !std::isfinite(values.epoch_metrics.loss_sum) ||
       !std::isfinite(values.epoch_metrics.class_loss_sum) ||
       !std::isfinite(values.epoch_metrics.box_loss_sum)))
    throw std::runtime_error("checkpoint epoch metric accumulation differs from data cursor");
  const auto& clock = values.schedule;
  if (!clock.epoch_event_applied || clock.epoch != static_cast<std::uint64_t>(values.epoch))
    throw std::runtime_error("inconsistent checkpoint scheduler clocks");
  TrainingSchedule schedule(
      request.recipe, clock.absolute_lrs,
      std::vector<TrainingGroupRole>(clock.absolute_lrs.size(), TrainingGroupRole::Ordinary),
      request.epochs, clock.nb_ref, expected.microbatches_per_attempt);
  schedule.restore(clock);
}

/// Detects restart markers that preclude treating an optimizer-free archive as weights only.
bool has_continuation_fields(torch::serialize::InputArchive& archive) {
  bool present = false;
  const auto probe = [&](const char* key) {
    c10::IValue value;
    present = archive.try_read(key, value) || present;
  };
  TrainingContinuationValues values;
  visit_continuation_values(values, [&]<class>(const char* key, const auto&) { probe(key); });
  probe("optimizer");
  probe("ema_state");
  probe("training_configuration_cbor");
  probe("training_supervision_config_cbor");
  return present;
}
}  // namespace

void write_training_configuration(torch::serialize::OutputArchive& archive,
                                  const TrainRequest& request) {
  archive_serialization::write_cbor_record(
      archive, "training_configuration_cbor", reusable_train_request(request),
      kTrainingConfigurationCborBudget, "training configuration violates its checkpoint schema");
}

/// Admits bounded request variants, allowing the extra retired boolean and rejecting partial
/// placement policy before migration.
static TrainRequest read_configuration(torch::serialize::InputArchive& archive, bool& legacy) {
  torch::Tensor configuration;
  if (!archive.try_read("training_configuration_cbor", configuration))
    throw std::runtime_error("full checkpoint is missing current saved training configuration");
  constexpr auto limits =
      archive_serialization::cbor_archive_limits<TrainRequest>(kTrainingConfigurationCborBudget);
  // The historical request used the same map header and item/depth budgets.
  // Its extra CBOR member is a short text key followed by one boolean byte.
  constexpr std::string_view retired_field = "validation_loss";
  constexpr auto members = serialization::reflected_cbor_member_count<TrainRequest>();
  static_assert(serialization::wire::head_size(members) ==
                serialization::wire::head_size(members + 1U));
  constexpr auto input_limits = serialization::wire::Limits{
    .max_bytes = limits.max_bytes + serialization::wire::head_size(retired_field.size()) +
                 retired_field.size() + 1U,
    .max_items = limits.max_items,
    .max_depth = limits.max_depth};
  configuration =
      archive_serialization::admit_cbor_tensor(std::move(configuration), input_limits.max_bytes,
                                               "invalid checkpoint training configuration");
  const auto bytes_in =
      std::span(reinterpret_cast<const std::byte*>(configuration.const_data_ptr()),
                static_cast<std::size_t>(configuration.numel()));
  auto document = serialization::json_from_cbor({bytes_in, {}}, input_limits);
  if (bytes_in.size() > limits.max_bytes && !document.contains(retired_field))
    throw std::runtime_error("invalid checkpoint training configuration");
  bool present = false, absent = false;
  frameworks::reflection::visit_materialized_members<TrainingBatchPolicy>(
      [&]<class Field>(const auto& field) {
        (document.contains(field.member_name) ? present : absent) = true;
      });
  if (present && absent)
    throw std::runtime_error("incomplete checkpoint placement policy");
  legacy = absent;
  migrate_train_request_record(document);
  auto migration_limits = limits;
  migration_limits.max_bytes *= 6U;
  const auto bytes = serialization::json_to_cbor(document.dump(), migration_limits);
  auto request = serialization::decode<TrainRequest>({bytes, {}}, limits);
  if (!request)
    throw std::runtime_error("invalid checkpoint training configuration values");
  validate_train_request(*request);
  return *request;
}

TrainRequest read_training_configuration(torch::serialize::InputArchive& archive) {
  bool legacy{};
  return read_configuration(archive, legacy);
}

void write_training_continuation(torch::serialize::OutputArchive& archive,
                                 const TrainRequest& request,
                                 const TrainingContinuationValues& values) {
  validate_train_request(request);
  validate_values(values, request, request.use_ema);
  write_training_configuration(archive, request);
  write_training_supervision_config(archive, request.training_supervision);
  visit_continuation_values(values, [&]<class>(const char* key, const auto& value) {
    write_scalar(archive, key, value);
  });
}

std::optional<TrainingContinuation> read_training_continuation(
    torch::serialize::InputArchive& archive) {
  torch::serialize::InputArchive optimizer;
  if (!archive.try_read("optimizer", optimizer)) {
    if (has_continuation_fields(archive))
      throw std::runtime_error("full training checkpoint is missing optimizer continuation");
    return std::nullopt;
  }
  TrainingContinuation result;
  bool legacy{};
  result.configuration = read_configuration(archive, legacy);
  visit_continuation_values(result.values, [&]<class, class T>(const char* key, T& value) {
    if constexpr (std::same_as<T, NormalizationContinuation> ||
                  std::same_as<T, TrainingBatchGrant>) {
      if (legacy) {
        c10::IValue unexpected;
        if (archive.try_read(key, unexpected))
          throw std::runtime_error("mixed checkpoint physical schemas");
        return;
      }
    }
    value = read_scalar<T>(archive, key);
  });
  require_resume_training_supervision_config(archive, result.configuration.training_supervision);
  c10::IValue ema_value;
  const bool has_ema = archive.try_read("ema_state", ema_value);
  torch::serialize::InputArchive ema;
  if (has_ema && !archive.try_read("ema_state", ema))
    throw std::runtime_error("checkpoint EMA continuation is not an archive");
  validate_values(result.values, result.configuration, has_ema, legacy);
  return result;
}

void require_training_capacity(const TrainingBatchGrant& grant, int rank, int workers,
                               std::string_view test_identity) {
  // The requested lanes and prefetch settings are pinned by continuation
  // admission. The resolved worker budget also bounds actual lane and matching
  // capacity, even for a lone worker with automatically selected CPU affinity.
  if (rank < 0 || static_cast<std::size_t>(rank) >= grant.rank_workers.size() || workers <= 0 ||
      workers > grant.rank_workers[rank])
    throw std::runtime_error("training memory grant does not cover the active worker capacity");
  if (!test_identity.empty() && grant.test_identity != test_identity)
    throw std::runtime_error("training memory grant does not cover the active final test");
}

void require_active_training_continuation(const TrainingContinuation& saved,
                                          const TrainRequest& active,
                                          const TrainingBatchPartition& partition) {
  if (active.epochs < saved.configuration.epochs)
    throw std::runtime_error("Resume cannot shorten the epoch horizon");
  const auto& prior = saved.configuration;
  if (!saved.values.batch_grant.card_peak_bytes.empty() &&
      ((!active.test_compiled_path.empty() && saved.values.batch_grant.test_identity.empty()) ||
       prior.prefetch_factor != active.prefetch_factor ||
       prior.eval_max_dets != active.eval_max_dets ||
       prior.source_transfer != active.source_transfer ||
       prior.comparison() != active.comparison() ||
       (!prior.validation_profile && active.validation_profile)))
    throw std::runtime_error("Resume capacity differs from the profiled training memory grant");
  const bool profiled = requires_training_grant(prior);
  constexpr auto mismatch =
      "Resume batch grant or normalization policy differs from saved configuration";
  if (profiled != requires_training_grant(active) || prior.normalization != active.normalization ||
      prior.automatic_batches != active.automatic_batches)
    throw std::runtime_error(mismatch);
  if (profiled || !saved.values.normalization.members.empty()) {
    const TrainingBatchPartition previous(prior);
    if (prior.rank_caps != active.rank_caps ||
        !std::ranges::equal(previous.counts(), partition.counts()) ||
        prior.worker_devices != active.worker_devices ||
        prior.val_batch_size != active.val_batch_size ||
        prior.validation_lanes != active.validation_lanes ||
        prior.compilation_mode != active.compilation_mode ||
        prior.worker_plan != active.worker_plan ||
        prior.desktop_reserve_mib != active.desktop_reserve_mib ||
        prior.execution_lanes != active.execution_lanes || prior.transport != active.transport)
      throw std::runtime_error(mismatch);
  }
  if (prior.recipe != active.recipe || prior.lane_configuration != active.lane_configuration ||
      prior.data_policy != active.data_policy || prior.batch_size != active.batch_size ||
      prior.grad_accum_steps != active.grad_accum_steps || prior.lanes != active.lanes ||
      prior.seed != active.seed ||
      prior.unfreeze_encoder_last_epochs != active.unfreeze_encoder_last_epochs ||
      prior.disable_augmentation_last_epochs != active.disable_augmentation_last_epochs ||
      prior.freeze_encoder != active.freeze_encoder ||
      prior.gpu_augmentation != active.gpu_augmentation)
    throw std::runtime_error(
        "Resume recipe, logical data, or final epoch policy differs from saved configuration");
  if (saved.configuration.use_ema != active.use_ema)
    throw std::runtime_error("resume EMA selection differs from the saved training configuration");
  if (saved.configuration.training_supervision != active.training_supervision)
    throw std::runtime_error(
        "native RF-DETR resume checkpoint training supervision configuration does not match");
}
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
