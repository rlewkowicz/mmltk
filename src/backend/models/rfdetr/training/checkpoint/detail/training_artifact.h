#pragma once
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/model_state.h"

namespace mmltk::backend::models::rfdetr {
/// Retains exact native file and companion evidence independently of decoded tensor lifetime and
/// logical model identity.
class TrainingArtifactAdmission final {
public:
  /// Decodes native weights, rejecting empty or nonfinite state and recording both file and tensor
  /// digests.
  explicit TrainingArtifactAdmission(const std::filesystem::path&, std::stop_token = {});
  /// Admits the named file and verifies the candidate's digests and task-specific metric.
  explicit TrainingArtifactAdmission(const TrainingArtifact&, std::stop_token = {});

  /// Borrows decoded topology and provenance retained after tensor release.
  [[nodiscard]] const NativeCheckpointMetadata& metadata() const noexcept { return metadata_; }

  /// Borrows the shared proof covering the named artifact and companions.
  [[nodiscard]] const std::shared_ptr<const ClassArtifactAdmission>& evidence() const noexcept {
    return evidence_;
  }

  /// Borrows the hexadecimal SHA-256 digest of the admitted file bytes.
  [[nodiscard]] const std::string& sha256() const noexcept { return sha256_; }

  /// Borrows the fingerprint of ordered tensor identities and values.
  [[nodiscard]] const std::string& content() const noexcept { return content_; }

  /// Fills both digests on a candidate copy and checks its path, metric and current evidence.
  [[nodiscard]] TrainingArtifact describe(TrainingArtifact) const;
  /// Checks the resolved artifact path, both digests, current evidence and agreement between the
  /// candidate score and its task-specific evaluation.
  void require_matches(const TrainingArtifact&, std::stop_token = {}) const;
  /// Rechecks artifact and companion evidence with cancellation support.
  void require_unchanged(std::stop_token = {}) const;
  /// Returns shared decoded state, reopening against retained evidence when needed. Keep it through
  /// all tensor and archive reads.
  [[nodiscard]] std::shared_ptr<const DecodedNativeModelState> decode(std::stop_token = {}) const;

  /// Drops this admission's heavy archive reference while preserving existing shared readers and
  /// file evidence.
  void release_decoded_state() noexcept { decoded_.reset(); }

private:
  /// Model configuration and provenance retained independently of decoded values.
  NativeCheckpointMetadata metadata_;
  /// Shared admission of the exact file and associated class metadata.
  std::shared_ptr<const ClassArtifactAdmission> evidence_;
  /// Digest identifying the specific serialized checkpoint bytes.
  std::string sha256_;
  /// Digest identifying equivalent ordered native tensor content across archives.
  std::string content_;
  /// Optional retained archive and tensor inventory for subsequent readers.
  std::shared_ptr<const DecodedNativeModelState> decoded_;
};

/// Keeps logical candidate identity alongside a shareable proof of its physical file.
struct TrainingArtifactCandidate final {
  /// Session, model, metric and weight facts identifying the candidate.
  TrainingArtifact artifact;
  /// Shared file evidence that can outlive the decoded tensors.
  std::shared_ptr<const TrainingArtifactAdmission> admission;
};

/// Hashes ordered names, element types, dimensions and contiguous CPU tensor bytes to identify
/// native state.
[[nodiscard]] std::string native_state_fingerprint(std::span<const NormalizedModelStateEntry>);
/// Validates the selection and its admitted artifact before atomically publishing the bounded
/// descriptor.
void publish_training_selection(const std::filesystem::path&, const TrainingSelection&,
                                const TrainingArtifactAdmission&);
/// Reads a bounded selection, verifies its referenced artifact and optionally returns evidence for
/// both artifact and descriptor.
[[nodiscard]] TrainingSelection read_training_selection(const std::filesystem::path&,
                                                        ArtifactEvidence* selected = nullptr,
                                                        std::stop_token = {});
}  // namespace mmltk::backend::models::rfdetr
