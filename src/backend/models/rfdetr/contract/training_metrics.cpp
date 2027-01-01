#include "training_metrics.h"
#include "training_artifacts.h"
#include "training_document_limits.h"
#include "training_json_migration.h"
#include "training_request_json.h"
#include "workflow_requests.h"
#include <algorithm>
#include <array>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_json.h"

namespace mmltk::backend::models::rfdetr {
/// Bounded serialization used by run metadata and training progress.
namespace serial = mmltk::frameworks::serialization;
/// Use the reflected wire spelling for migration lookups.
using frameworks::reflection::materialized_member_name;

namespace {
/// Fill absent worker placement, grant and normalization fields on an existing execution object.
template <auto Execution>
void migrate_training_execution(nlohmann::json& parent) {
  auto entry = parent.find(materialized_member_name<Execution>());
  if (entry == parent.end() || !entry->is_object())
    return;
  /// Insert only absent execution fields during document completion.
  using detail::complete_missing_field;
  complete_missing_field<&TrainingExecutionFacts::worker_plan>(*entry, nlohmann::json::array());
  complete_missing_field<&TrainingExecutionFacts::rank_batches>(*entry, nlohmann::json::array());
  complete_missing_field<&TrainingExecutionFacts::card_batches>(*entry, nlohmann::json::array());
  detail::complete_missing_fields<TrainingBatchGrant>(*entry);
  complete_missing_field<&TrainingExecutionFacts::active_batch_norm>(*entry, 0U);
  complete_missing_field<&TrainingExecutionFacts::normalization>(
      *entry, TrainingExecutionFacts{}.normalization);
}

/// Migrate an embedded training request only when the attempt carries one.
void migrate_attempt_configuration(nlohmann::json& record) {
  if (auto config = record.find(materialized_member_name<&TrainingRecord::attempt_configuration>());
      config != record.end() && !config->is_null())
    migrate_train_request_record(*config);
}

/// Parse within limits, apply missing-field defaults and strictly decode the result.
template <class Document>
Document decode_training_document(std::string_view text, serial::wire::Limits limits,
                                  auto migrate) {
  auto document = serial::parse_bounded_json(text, limits);
  migrate(document);
  return serial::decode_reflected_json<Document>(document.dump(), limits);
}
}  // namespace

TrainingSessionManifest decode_training_session_json(std::string_view text) {
  auto value = decode_training_document<TrainingSessionManifest>(
      text, kTrainingManifestLimits, [](nlohmann::json& document) {
        auto& request = document.at(materialized_member_name<&TrainingSessionManifest::request>());
        if (request.contains("amp") && request.at("amp").get<bool>())
          request[materialized_member_name<&TrainRequest::precision>()] =
              document.at(materialized_member_name<&TrainingSessionManifest::precision>());
        migrate_train_request_record(request);
        detail::complete_missing_field<&TrainingSessionManifest::identity_schema>(document, 1);
      });
  validate_training_session_manifest(value);
  return value;
}

TrainingRun decode_training_run_json(std::string_view text) {
  auto result = decode_training_document<TrainingRun>(
      text, kTrainingManifestLimits, [](nlohmann::json& document) {
        migrate_train_request_record(
            document.at(materialized_member_name<&TrainingRun::configuration>()));
        migrate_training_execution<&TrainingRun::execution>(document);
      });
  if (result.encoder_pretraining &&
      !encoder_pretraining_provenance_valid(*result.encoder_pretraining))
    throw std::invalid_argument("invalid training run encoder provenance");
  return result;
}

TrainingRecord decode_training_record_json(std::string_view text) {
  return decode_training_document<TrainingRecord>(text, kTrainingRecordLimits,
                                                  migrate_attempt_configuration);
}

std::optional<TrainingProgressDocument> decode_training_progress_document_json(
    std::string_view text) {
  if (text.empty())
    return std::nullopt;
  nlohmann::json document;
  try {
    document = serial::parse_bounded_json(text, kTrainingProgressDocumentLimits);
  } catch (const nlohmann::json::parse_error&) {
    return std::nullopt;
  }
  if (!document.is_object())
    return std::nullopt;
  migrate_attempt_configuration(
      document.at(materialized_member_name<&TrainingProgressDocument::record>()));
  auto& sources = document.at(materialized_member_name<&TrainingProgressDocument::sources>());
  migrate_training_execution<&TrainingSources::execution>(sources);
  detail::complete_missing_field<&TrainingSources::deployment>(sources, nullptr);
  return serial::decode_reflected_json<TrainingProgressDocument>(document.dump(),
                                                                 kTrainingProgressDocumentLimits);
}

namespace {
/// Ordinary-weight source for observations of the synchronized session.
constexpr TrainingMetricSource kSynchronizedSource{TrainingRecordScope::SynchronizedSession, 0,
                                                   EvaluatedWeights::Ordinary};

/// Check for an exact scope, model and weight match among published sources.
bool has_source(const TrainingSourceCatalog& catalog, const TrainingMetricSource& source) {
  return std::ranges::find(catalog.available, source) != catalog.available.end();
}

/// Look for a model-scoped source with the specified identity regardless of weights.
bool has_model(const TrainingSourceCatalog& catalog, std::uint64_t id) {
  return std::ranges::any_of(catalog.available, [&](const auto& source) {
    return source.scope == TrainingRecordScope::Model && source.model_id == id;
  });
}
}  // namespace

TrainingSourceCatalog training_source_catalog(const TrainRequest& request) {
  TrainingSourceCatalog result;
  const auto weights = request.use_ema ? EvaluatedWeights::Ema : EvaluatedWeights::Ordinary;
  const auto& configuration = request.lane_configuration;
  result.available.reserve(configuration.models.size() + 1);
  const auto add = [&](TrainingMetricSource source) {
    result.available.push_back(source);
    const auto& preferred = result.default_source;
    if (!preferred || (source.weights == weights &&
                       (preferred->weights != weights || source.model_id < preferred->model_id)))
      result.default_source = source;
  };
  if (configuration.mode == TrainLaneMode::SharedGradients)
    add({TrainingRecordScope::Model, 0, weights});
  else {
    if (configuration.mode == TrainLaneMode::PeriodicAveraging)
      add(kSynchronizedSource);
    for (const auto& model : configuration.models)
      add({TrainingRecordScope::Model, model.model_id, weights});
  }
  return result;
}

TrainingMetricSource training_metric_source(const TrainingRecord& record) noexcept {
  TrainingMetricSource source;
  TrainingMetricSourceRelation::Project(record, source);
  return source;
}

namespace {
/// Throw invalid_argument when retained source invariants fail.
void require(bool valid) {
  if (!valid)
    throw std::invalid_argument("invalid retained training sources");
}

/// Verify an epoch observation against the current attempt, catalog and artifact before returning
/// its source.
TrainingMetricSource validate_observation(const TrainingRecord& observation,
                                          const TrainingRecord& current,
                                          const TrainingSourceCatalog& catalog) {
  const auto& progress = observation.progress;
  require(
      observation.format_version == kTrainingRunFormat && observation.run_id == current.run_id &&
      observation.attempt_id == current.attempt_id && observation.sequence <= current.sequence &&
      observation.role == TrainingRecordRole::Epoch &&
      progress.phase == TrainingPhase::EpochComplete && !observation.attempt_configuration &&
      !progress.failure && !progress.test && progress.artifact && progress.val &&
      progress.session_id == current.progress.session_id && progress.epoch >= 0 &&
      (current.role == TrainingRecordRole::Terminal || progress.epoch <= current.progress.epoch));
  const auto source = training_metric_source(observation);
  require(has_source(catalog, source));
  const auto& artifact = *progress.artifact;
  require(
      artifact.weights == observation.evaluated_weights &&
      artifact.session_id == progress.session_id &&
      artifact.epoch == static_cast<std::uint64_t>(progress.epoch) &&
      (!artifact.evaluation || artifact.evaluation == progress.val) &&
      (progress.scope != TrainingRecordScope::Model || artifact.model_id == progress.model_id) &&
      (progress.scope != TrainingRecordScope::SynchronizedSession ||
       source == kSynchronizedSource));
  return source;
}
}  // namespace

void validate_training_sources(const TrainingSources& sources, const TrainingRecord& current) {
  require(sources.catalog.available.size() <= kTrainingSourceCapacity &&
          sources.observations.size() <= sources.catalog.available.size() &&
          sources.failures.size() <= kMaximumTrainingModels + 1);
  require(sources.catalog.available.empty() == !sources.catalog.default_source);
  if (sources.catalog.default_source)
    require(has_source(sources.catalog, *sources.catalog.default_source));
  for (std::size_t index = 0; index < sources.catalog.available.size(); ++index) {
    const auto& source = sources.catalog.available[index];
    require(
        (source.scope == TrainingRecordScope::Model && source.weights != EvaluatedWeights::Soup) ||
        source == kSynchronizedSource);
    require(std::find(sources.catalog.available.begin(), sources.catalog.available.begin() + index,
                      source) == sources.catalog.available.begin() + index);
  }
  std::array<TrainingMetricSource, kTrainingSourceCapacity> identities;
  for (std::size_t index = 0; index < sources.observations.size(); ++index) {
    const auto& observation = sources.observations[index];
    identities[index] = validate_observation(observation, current, sources.catalog);
    for (std::size_t prior = 0; prior < index; ++prior)
      require(identities[prior] != identities[index] &&
              sources.observations[prior].sequence != observation.sequence);
  }
  for (std::size_t index = 0; index < sources.failures.size(); ++index) {
    const auto& failure = sources.failures[index];
    require(failure.session_id == current.progress.session_id && failure.first_cause != 0 &&
            !failure.detail.empty());
    require(failure.model_id == 0 || has_model(sources.catalog, failure.model_id));
    for (std::size_t prior = 0; prior < index; ++prior)
      require(sources.failures[prior].model_id != failure.model_id);
  }
  require(sources.distributions.size() <= kMaximumTrainingModels);
  for (std::size_t index = 0; index < sources.distributions.size(); ++index) {
    const auto& distribution = sources.distributions[index];
    require(distribution.scheduled_draws >= distribution.unique_images &&
            distribution.unused_tail <= distribution.scheduled_draws &&
            (current.role == TrainingRecordRole::Terminal ||
             (current.progress.epoch >= 0 &&
              distribution.epoch <= static_cast<std::uint64_t>(current.progress.epoch))));
    require(has_model(sources.catalog, distribution.model_id));
    for (std::size_t prior = 0; prior < index; ++prior)
      require(sources.distributions[prior].model_id != distribution.model_id);
  }
  if (sources.deployment) {
    const auto& outcome = *sources.deployment;
    require(sources.selected.has_value() && current.role == TrainingRecordRole::Terminal &&
            current.progress.phase == TrainingPhase::Completed);
    if (outcome.artifact) {
      outcome.artifact->validate();
      require(!outcome.onnx_path.empty() && outcome.artifact->precision == outcome.precision);
    }
    if (outcome.status == TrainingDeploymentStatus::Deployed)
      require(outcome.artifact.has_value() && !outcome.engine_path.empty());
    if (!outcome.engine_path.empty())
      require(!outcome.onnx_path.empty());
  }
  if (sources.selected) {
    validate_training_selection(*sources.selected);
    require(sources.selected->artifact.session_id == current.progress.session_id);
  }
}

void validate_training_progress_document(const TrainingProgressDocument& document,
                                         const TrainingSourceCatalog& catalog,
                                         std::optional<DeploymentPrecision> requested_precision) {
  const auto& current = document.record;
  require(document.format_version == kTrainingRunFormat &&
          current.format_version == kTrainingRunFormat && !current.run_id.empty() &&
          !current.attempt_id.empty() && current.progress.session_id == current.run_id &&
          document.sources.catalog == catalog);
  if (const auto purpose = current.progress.evaluation_purpose) {
    const auto& pass = current.progress;
    require(pass.phase == TrainingPhase::Validate &&
            (current.role == TrainingRecordRole::Live ||
             current.role == TrainingRecordRole::Boundary) &&
            !pass.val_loss && !pass.distribution && !pass.scalars.total &&
            pass.completed_batches >= 0 && pass.total_batches >= 0 &&
            (!pass.total_batches || pass.completed_batches <= pass.total_batches) &&
            (!pass.total_images || pass.completed_images <= pass.total_images));
    const auto source = training_metric_source(current);
    switch (*purpose) {
      case EvaluationPurpose::ScheduledValidation:
        require(has_source(catalog, source));
        break;
      case EvaluationPurpose::SelectionValidation:
        require(source ==
                TrainingMetricSource{TrainingRecordScope::Session, 0, EvaluatedWeights::Soup});
        break;
      case EvaluationPurpose::FinalTest:
        require(source.scope == TrainingRecordScope::SelectedOutput);
        break;
    }
  }
  validate_training_sources(document.sources, current);
  if (document.sources.deployment && document.sources.deployment->precision != requested_precision)
    throw std::invalid_argument("training deployment differs from the attempt configuration");
  if (document.final) {
    require(current.role == TrainingRecordRole::Terminal &&
            current.progress.phase == TrainingPhase::Completed &&
            document.final->selected == document.sources.selected);
  }
  if (document.sources.selected) {
    require(document.final.has_value() && current.role == TrainingRecordRole::Terminal &&
            current.progress.phase == TrainingPhase::Completed &&
            current.progress.scope == TrainingRecordScope::SelectedOutput &&
            current.progress.artifact == document.sources.selected->artifact &&
            current.progress.model_id == document.sources.selected->artifact.model_id &&
            current.evaluated_weights == document.sources.selected->artifact.weights &&
            current.progress.val == document.sources.selected->validation);
  }
}

void retain_training_source(TrainingSources& sources, const TrainingRecord& record) {
  if (record.role == TrainingRecordRole::Epoch && record.progress.val && record.progress.artifact &&
      (record.progress.scope == TrainingRecordScope::Model ||
       record.progress.scope == TrainingRecordScope::SynchronizedSession)) {
    const auto identity = validate_observation(record, record, sources.catalog);
    auto found = std::ranges::find_if(sources.observations, [&](const auto& prior) {
      return training_metric_source(prior) == identity;
    });
    if (found == sources.observations.end()) {
      require(sources.observations.size() < kTrainingSourceCapacity);
      sources.observations.push_back(record);
    } else {
      require(found->run_id == record.run_id && found->attempt_id == record.attempt_id &&
              found->sequence < record.sequence);
      *found = record;
    }
  }
  if (record.progress.distribution) {
    const auto& distribution = *record.progress.distribution;
    auto found = std::ranges::find(sources.distributions, distribution.model_id,
                                   &TrainingDistributionFacts::model_id);
    if (found == sources.distributions.end()) {
      require(sources.distributions.size() < kMaximumTrainingModels);
      sources.distributions.push_back(distribution);
    } else if (*found != distribution)
      *found = distribution;
  }
  if (record.progress.failure) {
    const auto& failure = *record.progress.failure;
    require(failure.session_id == record.progress.session_id && failure.first_cause != 0 &&
            !failure.detail.empty());
    const auto found =
        std::ranges::find(sources.failures, failure.model_id, &TrainingFailure::model_id);
    if (found == sources.failures.end()) {
      require(sources.failures.size() < kMaximumTrainingModels + 1);
      sources.failures.push_back(failure);
    } else
      require(*found == failure);
  }
}
}  // namespace mmltk::backend::models::rfdetr
