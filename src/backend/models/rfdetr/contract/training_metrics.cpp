#include "src/frameworks/reflection/reflected_field_policy.h"
#include "training_metrics.h"
#include <algorithm>
#include <stdexcept>
#include "src/frameworks/serialization/reflected_json.h"
namespace mmltk::backend::models::rfdetr {
namespace {
void migrate_training_execution(nlohmann::json& parent) {
 auto entry = parent.find("execution");
 if (entry == parent.end() || !entry->is_object()) return;
 using frameworks::reflection::materialized_member_name;
 const auto complete = [&]<auto Field>(auto value) {
  constexpr auto key = materialized_member_name<Field>();
  if (!entry->contains(key)) (*entry)[key] = std::move(value);
 };
 complete.operator()<&TrainingExecutionFacts::worker_plan>(nlohmann::json::array());
 complete.operator()<&TrainingExecutionFacts::rank_batches>(nlohmann::json::array());
 complete.operator()<&TrainingExecutionFacts::card_batches>(nlohmann::json::array());
 const TrainingBatchGrant empty_grant;
 frameworks::reflection::visit_materialized_members<TrainingBatchGrant>([&]<class Field>(const auto&) { complete.operator()<Field::pointer>(empty_grant.*Field::pointer); });
 complete.operator()<&TrainingExecutionFacts::active_batch_norm>(0U);
 complete.operator()<&TrainingExecutionFacts::normalization>(frameworks::reflection::enum_name(TrainingExecutionFacts{}.normalization));
}
void migrate_attempt_configuration(nlohmann::json& record) {
 if (auto config = record.find("attempt_configuration"); config != record.end() && !config->is_null()) migrate_train_request_record(*config);
}
}  // namespace
TrainingRun decode_training_run_json(std::string_view text) {
 namespace serial = mmltk::frameworks::serialization;
 constexpr serial::wire::Limits limits{.max_bytes = kTrainingManifestBytes, .max_items = 65536, .max_depth = 32};
 auto document = serial::parse_bounded_json(text, limits);
 migrate_train_request_record(document.at("configuration"));
 migrate_training_execution(document);
 auto result = serial::decode_reflected_json<TrainingRun>(document.dump(), limits);
 if (result.encoder_pretraining && !encoder_pretraining_provenance_valid(*result.encoder_pretraining)) throw std::invalid_argument("invalid training run encoder provenance");
 return result;
}
TrainingRecord decode_training_record_json(std::string_view text) {
 namespace serial = mmltk::frameworks::serialization;
 constexpr serial::wire::Limits limits{.max_bytes = kTrainingRecordBytes, .max_items = 8192, .max_depth = 32};
 auto document = serial::parse_bounded_json(text, limits);
 migrate_attempt_configuration(document);
 return serial::decode_reflected_json<TrainingRecord>(document.dump(), limits);
}
std::optional<TrainingProgressDocument> decode_training_progress_document_json(std::string_view text) {
 namespace serial = mmltk::frameworks::serialization;
 constexpr serial::wire::Limits limits{.max_bytes = kTrainingProgressDocumentBytes, .max_items = 131072, .max_depth = 32};
 if (text.empty()) return std::nullopt;
 nlohmann::json document;
 try {
  document = serial::parse_bounded_json(text, limits);
 } catch (const nlohmann::json::parse_error&) { return std::nullopt; }
 if (!document.is_object()) return std::nullopt;
 migrate_attempt_configuration(document.at("record"));
 auto& sources = document.at("sources");
 migrate_training_execution(sources);
 if (!sources.contains("deployment")) sources["deployment"] = nullptr;
 return serial::decode_reflected_json<TrainingProgressDocument>(document.dump(), limits);
}
TrainingSourceCatalog training_source_catalog(const TrainRequest& request) {
 TrainingSourceCatalog result;
 const auto weights = request.use_ema ? EvaluatedWeights::Ema : EvaluatedWeights::Ordinary;
 const auto& configuration = request.lane_configuration;
 if (configuration.mode == TrainLaneMode::SharedGradients)
  result.available.push_back({TrainingRecordScope::Model, 0, weights});
 else {
  if (configuration.mode == TrainLaneMode::PeriodicAveraging) result.available.push_back({TrainingRecordScope::SynchronizedSession, 0, EvaluatedWeights::Ordinary});
  for (const auto& model : configuration.models) result.available.push_back({TrainingRecordScope::Model, model.model_id, weights});
 }
 if (!result.available.empty()) {
  const auto preferred = std::ranges::min_element(result.available, [&](const auto& left, const auto& right) {
   if ((left.weights == weights) != (right.weights == weights)) return left.weights == weights;
   return left.model_id < right.model_id;
  });
  result.default_source = *preferred;
 }
 return result;
}
TrainingMetricSource training_metric_source(const TrainingRecord& record) noexcept {
 TrainingMetricSource source;
 TrainingMetricSourceRelation::Project(record, source);
 return source;
}
namespace {
void require(bool valid) {
 if (!valid) throw std::invalid_argument("invalid retained training sources");
}
void validate_observation(const TrainingRecord& observation, const TrainingRecord& current, const TrainingSourceCatalog& catalog) {
 const auto& progress = observation.progress;
 require(observation.format_version == kTrainingRunFormat && observation.run_id == current.run_id && observation.attempt_id == current.attempt_id && observation.sequence <= current.sequence &&
         observation.role == TrainingRecordRole::Epoch && progress.phase == TrainingPhase::EpochComplete && !observation.attempt_configuration && !progress.failure && !progress.test &&
         progress.artifact && progress.val && progress.session_id == current.progress.session_id && progress.epoch >= 0 &&
         (current.role == TrainingRecordRole::Terminal || progress.epoch <= current.progress.epoch));
 require(std::ranges::find(catalog.available, training_metric_source(observation)) != catalog.available.end());
 const auto& artifact = *progress.artifact;
 require(artifact.weights == observation.evaluated_weights && artifact.session_id == progress.session_id && artifact.epoch == static_cast<std::uint64_t>(progress.epoch) &&
         (!artifact.evaluation || artifact.evaluation == progress.val) && (progress.scope != TrainingRecordScope::Model || artifact.model_id == progress.model_id) &&
         (progress.scope != TrainingRecordScope::SynchronizedSession || (progress.model_id == 0 && artifact.weights == EvaluatedWeights::Ordinary)));
}
}  // namespace
void validate_training_sources(const TrainingSources& sources, const TrainingRecord& current) {
 require(sources.catalog.available.size() <= kTrainingSourceCapacity && sources.observations.size() <= sources.catalog.available.size() && sources.failures.size() <= kMaximumTrainingModels + 1);
 require(sources.catalog.available.empty() == !sources.catalog.default_source);
 if (sources.catalog.default_source) require(std::ranges::find(sources.catalog.available, *sources.catalog.default_source) != sources.catalog.available.end());
 for (std::size_t index = 0; index < sources.catalog.available.size(); ++index) {
  const auto& source = sources.catalog.available[index];
  require((source.scope == TrainingRecordScope::Model && source.weights != EvaluatedWeights::Soup) ||
          (source.scope == TrainingRecordScope::SynchronizedSession && source.model_id == 0 && source.weights == EvaluatedWeights::Ordinary));
  require(std::find(sources.catalog.available.begin(), sources.catalog.available.begin() + index, source) == sources.catalog.available.begin() + index);
 }
 for (std::size_t index = 0; index < sources.observations.size(); ++index) {
  const auto& observation = sources.observations[index];
  validate_observation(observation, current, sources.catalog);
  for (std::size_t prior = 0; prior < index; ++prior)
   require(training_metric_source(sources.observations[prior]) != training_metric_source(observation) && sources.observations[prior].sequence != observation.sequence);
 }
 for (std::size_t index = 0; index < sources.failures.size(); ++index) {
  const auto& failure = sources.failures[index];
  require(failure.session_id == current.progress.session_id && failure.first_cause != 0 && !failure.detail.empty());
  require(
   failure.model_id == 0 || std::ranges::any_of(sources.catalog.available, [&](const auto& source) { return source.scope == TrainingRecordScope::Model && source.model_id == failure.model_id; }));
  for (std::size_t prior = 0; prior < index; ++prior) require(sources.failures[prior].model_id != failure.model_id);
 }
 require(sources.distributions.size() <= kMaximumTrainingModels);
 for (std::size_t index = 0; index < sources.distributions.size(); ++index) {
  const auto& distribution = sources.distributions[index];
  require(distribution.scheduled_draws >= distribution.unique_images && distribution.unused_tail <= distribution.scheduled_draws &&
          (current.role == TrainingRecordRole::Terminal || (current.progress.epoch >= 0 && distribution.epoch <= static_cast<std::uint64_t>(current.progress.epoch))));
  require(std::ranges::any_of(sources.catalog.available, [&](const auto& source) { return source.scope == TrainingRecordScope::Model && source.model_id == distribution.model_id; }));
  for (std::size_t prior = 0; prior < index; ++prior) require(sources.distributions[prior].model_id != distribution.model_id);
 }
 if (sources.deployment) {
  const auto& outcome = *sources.deployment;
  require(sources.selected.has_value() && current.role == TrainingRecordRole::Terminal && current.progress.phase == TrainingPhase::Completed);
  if (outcome.artifact) {
   outcome.artifact->validate();
   require(!outcome.onnx_path.empty() && outcome.artifact->precision == outcome.precision);
  }
  if (outcome.status == TrainingDeploymentStatus::Deployed) require(outcome.artifact.has_value() && !outcome.engine_path.empty());
  if (!outcome.engine_path.empty()) require(!outcome.onnx_path.empty());
 }
 if (sources.selected) {
  validate_training_selection(*sources.selected);
  require(sources.selected->artifact.session_id == current.progress.session_id);
 }
}
void validate_training_progress_document(const TrainingProgressDocument& document, const TrainingSourceCatalog& catalog, std::optional<DeploymentPrecision> requested_precision) {
 const auto& current = document.record;
 require(document.format_version == kTrainingRunFormat && current.format_version == kTrainingRunFormat && !current.run_id.empty() && !current.attempt_id.empty() &&
         current.progress.session_id == current.run_id && document.sources.catalog == catalog);
 if (const auto purpose = current.progress.evaluation_purpose) {
  const auto& pass = current.progress;
  require(pass.phase == TrainingPhase::Validate && (current.role == TrainingRecordRole::Live || current.role == TrainingRecordRole::Boundary) && !pass.val_loss && !pass.distribution &&
          !pass.scalars.total && pass.completed_batches >= 0 && pass.total_batches >= 0 && (!pass.total_batches || pass.completed_batches <= pass.total_batches) &&
          (!pass.total_images || pass.completed_images <= pass.total_images));
  const auto source = training_metric_source(current);
  switch (*purpose) {
   case EvaluationPurpose::ScheduledValidation: require(std::ranges::find(catalog.available, source) != catalog.available.end()); break;
   case EvaluationPurpose::SelectionValidation: require(source == TrainingMetricSource{TrainingRecordScope::Session, 0, EvaluatedWeights::Soup}); break;
   case EvaluationPurpose::FinalTest: require(source.scope == TrainingRecordScope::SelectedOutput); break;
  }
 }
 validate_training_sources(document.sources, current);
 if (document.sources.deployment && document.sources.deployment->precision != requested_precision) throw std::invalid_argument("training deployment differs from the attempt configuration");
 if (document.final) { require(current.role == TrainingRecordRole::Terminal && current.progress.phase == TrainingPhase::Completed && document.final->selected == document.sources.selected); }
 if (document.sources.selected) {
  require(document.final.has_value() && current.role == TrainingRecordRole::Terminal && current.progress.phase == TrainingPhase::Completed &&
          current.progress.scope == TrainingRecordScope::SelectedOutput && current.progress.artifact == document.sources.selected->artifact &&
          current.progress.model_id == document.sources.selected->artifact.model_id && current.evaluated_weights == document.sources.selected->artifact.weights &&
          current.progress.val == document.sources.selected->validation);
 }
}
void retain_training_source(TrainingSources& sources, const TrainingRecord& record) {
 if (record.role == TrainingRecordRole::Epoch && record.progress.val && record.progress.artifact &&
     (record.progress.scope == TrainingRecordScope::Model || record.progress.scope == TrainingRecordScope::SynchronizedSession)) {
  validate_observation(record, record, sources.catalog);
  const auto identity = training_metric_source(record);
  auto found = std::ranges::find_if(sources.observations, [&](const auto& prior) { return training_metric_source(prior) == identity; });
  if (found == sources.observations.end()) {
   require(sources.observations.size() < kTrainingSourceCapacity);
   sources.observations.push_back(record);
  } else {
   require(found->run_id == record.run_id && found->attempt_id == record.attempt_id && found->sequence < record.sequence);
   *found = record;
  }
 }
 if (record.progress.distribution) {
  const auto& distribution = *record.progress.distribution;
  auto found = std::ranges::find(sources.distributions, distribution.model_id, &TrainingDistributionFacts::model_id);
  if (found == sources.distributions.end()) {
   require(sources.distributions.size() < kMaximumTrainingModels);
   sources.distributions.push_back(distribution);
  } else if (*found != distribution)
   *found = distribution;
 }
 if (record.progress.failure) {
  const auto& failure = *record.progress.failure;
  require(failure.session_id == record.progress.session_id && failure.first_cause != 0 && !failure.detail.empty());
  const auto found = std::ranges::find(sources.failures, failure.model_id, &TrainingFailure::model_id);
  if (found == sources.failures.end()) {
   require(sources.failures.size() < kMaximumTrainingModels + 1);
   sources.failures.push_back(failure);
  } else
   require(*found == failure);
 }
}
}  // namespace mmltk::backend::models::rfdetr
