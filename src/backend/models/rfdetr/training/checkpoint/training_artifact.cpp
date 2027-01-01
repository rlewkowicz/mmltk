#include "detail/training_artifact.h"
#include "detail/training_document.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/training_document_limits.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/io/path_publication.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_json.h"
#include "pch_std.h"
#include <nlohmann/json.hpp>

namespace mmltk::backend::models::rfdetr {
/// Uses shared file snapshots, digest and atomic publication operations for training artifacts.
namespace io = mmltk::common::io;
/// Projects training documents through the bounded reflected serialization codec.
namespace serial = mmltk::frameworks::serialization;

std::string read_training_document(const std::filesystem::path& path, std::size_t bound) {
  const auto file = io::FileHandle::open_readonly(path.string());
  try {
    const auto bytes = file.size();
    if (bytes > bound)
      throw std::runtime_error("training artifact exceeds byte limit");
    std::string value(bytes, '\0');
    file.pread_all(value.data(), value.size(), 0);
    return value;
  } catch (const std::runtime_error& error) {
    throw std::runtime_error(path.string() + ": " + error.what());
  }
}

namespace {
/// Stages bounded reflected JSON beside its destination, publishing atomically and cleaning up on
/// failure.
template <class T>
void write_json(const std::filesystem::path& path, const T& value, serial::wire::Limits limits) {
  std::vector<std::byte> scratch(limits.max_bytes);
  const auto text = serial::reflected_json(value, scratch, limits).dump();
  const auto staged = path.string() + ".staging";
  try {
    const auto file = stage_artifact_bytes(staged, std::as_bytes(std::span{text}));
    io::publish_staged_path_atomically(staged, path);
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(staged, ignored);
    throw;
  }
}

/// Requires the recorded score to equal the evaluation metric for the admitted model's task.
void require_metric(const TrainingArtifact& artifact, const NativeCheckpointMetadata& metadata) {
  const auto* preset = find_preset_catalog_entry(metadata.preset_name);
  if (!artifact.selection_metric || !artifact.evaluation || !preset ||
      training_selection_metric(*artifact.evaluation, preset->task) != *artifact.selection_metric)
    throw std::invalid_argument("native training artifact metric differs");
}
}  // namespace

std::string native_state_fingerprint(std::span<const NormalizedModelStateEntry> state) {
  io::Sha256Hasher hash;
  const auto bytes = [&](const void* data, std::size_t size) {
    hash.Update({static_cast<const std::uint8_t*>(data), size});
  };
  for (const auto& entry : state) {
    const auto name_size = static_cast<std::uint64_t>(entry.name.size());
    bytes(&name_size, sizeof(name_size));
    bytes(entry.name.data(), entry.name.size());
    const auto dtype = entry.tensor.scalar_type();
    bytes(&dtype, sizeof(dtype));
    const auto dimensions = static_cast<std::uint64_t>(entry.tensor.dim());
    bytes(&dimensions, sizeof(dimensions));
    bytes(entry.tensor.sizes().data(), entry.tensor.dim() * sizeof(std::int64_t));
    const auto value = entry.tensor.detach().to(torch::kCPU).contiguous();
    bytes(value.const_data_ptr(), value.nbytes());
  }
  return io::sha256_hex(hash.Finish());
}

TrainingArtifactAdmission::TrainingArtifactAdmission(const std::filesystem::path& path,
                                                     std::stop_token stop) {
  auto state =
      std::make_shared<const DecodedNativeModelState>(decode_native_model_state(path, stop));
  if (state->entries().empty())
    throw std::invalid_argument("native training artifact has no values");
  for (const auto& entry : state->entries()) {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    if (entry.tensor.is_floating_point() && !torch::isfinite(entry.tensor).all().item<bool>())
      throw std::invalid_argument("native training artifact contains nonfinite values");
  }
  metadata_ = state->metadata;
  evidence_ = state->class_artifact;
  sha256_ = io::sha256_hex(evidence_->file()->sha256);
  content_ = native_state_fingerprint(state->entries());
  require_unchanged(stop);
  decoded_ = std::move(state);
}

TrainingArtifactAdmission::TrainingArtifactAdmission(const TrainingArtifact& artifact,
                                                     std::stop_token stop)
    : TrainingArtifactAdmission(artifact.path, stop) {
  require_matches(artifact, stop);
}

TrainingArtifact TrainingArtifactAdmission::describe(TrainingArtifact artifact) const {
  artifact.sha256 = sha256_;
  artifact.content = content_;
  require_matches(artifact);
  return artifact;
}

void TrainingArtifactAdmission::require_matches(const TrainingArtifact& artifact,
                                                std::stop_token stop) const {
  if (io::resolved_file_entry(artifact.path) !=
          io::resolved_file_entry(evidence_->artifact_path()) ||
      artifact.sha256 != sha256_ || artifact.content != content_)
    throw std::invalid_argument("native training artifact identity differs");
  require_metric(artifact, metadata_);
  require_unchanged(stop);
}

void TrainingArtifactAdmission::require_unchanged(std::stop_token stop) const {
  evidence_->RequireUnchanged(stop);
}

std::shared_ptr<const DecodedNativeModelState> TrainingArtifactAdmission::decode(
    std::stop_token stop) const {
  require_unchanged(stop);
  if (decoded_)
    return decoded_;
  // The retained proof supplies the existing digest; decoding is needed only
  // when a later consumer actually needs values after their release.
  return std::make_shared<const DecodedNativeModelState>(
      decode_model_state(evidence_->artifact_path(), evidence_, {}, stop));
}

void publish_training_selection(const std::filesystem::path& path,
                                const TrainingSelection& selected,
                                const TrainingArtifactAdmission& admission) {
  validate_training_selection(selected);
  admission.require_matches(selected.artifact);
  write_json(path, selected, kTrainingSelectionLimits);
}

TrainingSelection read_training_selection(const std::filesystem::path& path,
                                          ArtifactEvidence* evidence, std::stop_token stop) {
  const auto identity = io::FileSnapshot::Read(path);
  auto selected = serial::decode_reflected_json<TrainingSelection>(
      read_training_document(path, kTrainingSelectionLimits.max_bytes), kTrainingSelectionLimits);
  validate_training_selection(selected);
  TrainingArtifactAdmission admission(selected.artifact, stop);
  identity.RequireUnchanged(path);
  if (evidence)
    *evidence = {admission.evidence(),
                 [path, identity](std::stop_token) { identity.RequireUnchanged(path); }};
  return selected;
}

void write_training_manifest(const std::filesystem::path& path,
                             const TrainingSessionManifest& value) {
  auto saved = value;
  saved.request = reusable_train_request(saved.request);
  write_json(path, saved, kTrainingManifestLimits);
}

TrainingSessionManifest read_training_manifest(const std::filesystem::path& path) {
  return decode_training_session_json(
      read_training_document(path, kTrainingManifestLimits.max_bytes));
}
}  // namespace mmltk::backend::models::rfdetr
