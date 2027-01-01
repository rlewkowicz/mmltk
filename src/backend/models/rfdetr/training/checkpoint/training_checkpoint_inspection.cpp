#include "checkpoint.h"
#include "detail/checkpoint_private.h"
#include "detail/training_artifact.h"
#include "detail/training_document.h"
#include "detail/training_session_checkpoint.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "common/math/checked_arithmetic.h"
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr {
TrainingCheckpointAdmission::TrainingCheckpointAdmission(
    TrainingCheckpoint checkpoint, std::shared_ptr<const ClassArtifactAdmission> evidence)
    : checkpoint_(std::move(checkpoint)), evidence_(std::move(evidence)) {
  if (!std::get<0>(evidence_))
    throw std::invalid_argument("missing checkpoint artifact evidence");
}

TrainingCheckpointAdmission::TrainingCheckpointAdmission(TrainingCheckpoint checkpoint,
                                                         mmltk::common::io::FileSnapshot evidence)
    : checkpoint_(std::move(checkpoint)), evidence_(evidence) {
}

TrainingCheckpointAdmission::TrainingCheckpointAdmission(
    TrainingCheckpoint checkpoint, std::shared_ptr<const TrainingSessionAdmission> evidence,
    std::shared_ptr<const ClassArtifactAdmission> selected_artifact)
    : checkpoint_(std::move(checkpoint)),
      evidence_(std::move(evidence)),
      selected_artifact_(std::move(selected_artifact)) {
}

void TrainingCheckpointAdmission::RequireUnchanged(std::stop_token stop) const {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  if (const auto* native = std::get_if<0>(&evidence_)) {
    (*native)->RequireUnchanged(stop);
    // Restoration uses the canonical path; also retain its identity when
    // the selected artifact was reached through a symlink or another name.
    (*native)->file()->snapshot.RequireUnchanged(checkpoint_.path);
  } else if (const auto* file = std::get_if<1>(&evidence_)) {
    file->RequireUnchanged(checkpoint_.path);
  } else {
    std::get<2>(evidence_)->require_unchanged(stop);
  }
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  if (selected_artifact_)
    selected_artifact_->RequireUnchanged(stop);
}

namespace {
/// Admits the complete session, checks any selected transfer weights against its classes and
/// topology and retains lightweight evidence only.
TrainingCheckpointAdmission inspect_session(
    const std::filesystem::path& path, std::stop_token stop,
    const NativeCheckpointMetadata* selected = nullptr,
    std::shared_ptr<const ClassArtifactAdmission> selected_artifact = {}) {
  auto admission = std::make_shared<TrainingSessionAdmission>(path, stop);
  const auto& metadata = admission->model(0).metadata;
  const auto& continuation = admission->continuation(0).values;
  if (selected) {
    if (selected->class_layout != metadata.class_layout)
      throw std::invalid_argument("saved session does not match the selected weights' classes");
    require_checkpoint_model_topology(checkpoint_configuration(metadata), *selected);
  }
  TrainingCheckpoint result;
  result.path = std::filesystem::canonical(path);
  result.session_id = admission->manifest().session_id;
  result.attempt_id = admission->manifest().attempt_id;
  result.configuration = admission->manifest().request;
  result.class_layout = metadata.class_layout;
  result.original_weights = metadata.source_path;
  result.encoder_pretraining = metadata.encoder_pretraining;
  result.original_class_descriptor = continuation.training_original_descriptor;
  result.epoch = mmltk::common::math::checked_cast<int>(continuation.epoch,
                                                        "checkpoint epoch exceeds request range");
  result.evaluated_weights =
      result.configuration->use_ema ? EvaluatedWeights::Ema : EvaluatedWeights::Ordinary;
  result.resumable = true;
  result.transferable = selected != nullptr;
  admission->require_unchanged(stop);
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  admission->release_decoded_state();
  return {std::move(result), std::move(admission), std::move(selected_artifact)};
}
}  // namespace

TrainingCheckpointAdmission inspect_training_checkpoint(const std::filesystem::path& path,
                                                        std::stop_token stop) {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  if (std::filesystem::is_directory(path))
    return inspect_session(path / kTrainingSessionFile, stop);
  if (is_training_session_manifest(path))
    return inspect_session(path, stop);
  const auto [identity, container] = inspect_model_state_file(path);
  if (container == ModelStateContainer::Python) {
    // External import remains a container capability; ModelSystem owns transfer admission.
    TrainingCheckpoint result;
    result.path = std::filesystem::canonical(path);
    result.transferable = true;
    identity.RequireUnchanged(path);
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    return {std::move(result), identity};
  }
  TrainingCheckpoint result;
  NativeCheckpointMetadata metadata;
  std::shared_ptr<const ClassArtifactAdmission> evidence;
  {
    auto decoded = decode_native_model_state(path, stop);
    result = detail::inspect_training_model_checkpoint(decoded, path, stop);
    metadata = std::move(decoded.metadata);
    evidence = std::move(decoded.class_artifact);
  }
  // Transfer retains the selected weights. Resume resolves the containing run's
  // complete session, including when an immutable generation model was selected.
  result.resumable = false;
  result.transferable = true;
  result.configuration.reset();
  auto directory = result.path.parent_path();
  if (directory.parent_path().filename() == kTrainingGenerationsDirectory)
    directory = directory.parent_path().parent_path();
  const auto session = directory / kTrainingSessionFile;
  try {
    if (std::filesystem::exists(session))
      return inspect_session(session, stop, &metadata, evidence);
    result.resume_error = "This directory has no saved training session. Transfer is available.";
  } catch (const std::exception& error) {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    result.resume_error = std::string_view{error.what()}.substr(0, 1024);
  }
  evidence->RequireUnchanged(stop);
  identity.RequireUnchanged(path);
  return {std::move(result), std::move(evidence)};
}

std::filesystem::path published_training_session(const std::filesystem::path& output,
                                                 const TrainingRecord& record) {
  if (output.empty() || record.run_id.empty() || record.attempt_id.empty())
    return {};
  // A resumed worker can report its source session before publishing anything.
  // A Stop can also arrive after publication but before the next metrics update.
  const auto path = output / kTrainingSessionFile;
  const auto identity = common::io::FileSnapshot::ReadIfRegular(path);
  if (!identity)
    return {};
  const auto manifest = read_training_manifest(path);
  identity->RequireUnchanged(path);
  if (manifest.session_id != record.run_id || manifest.attempt_id != record.attempt_id)
    return {};
  return path;
}
}  // namespace mmltk::backend::models::rfdetr
