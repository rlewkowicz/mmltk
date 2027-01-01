#pragma once
#include <filesystem>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include "training_continuation.h"
#include "backend/models/rfdetr/training/input/detail/training_data_state.h"
#include "training_artifact.h"
#include <span>
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/data/compiled/compiled_format.h"
#include "common/io/file_digest.h"
#include "common/io/scoped_fd.h"

namespace mmltk::backend::models::rfdetr {
/// Hashes source metadata or the fallback header with file size, modification time and model
/// identity, preserving the result across moves that retain those facts.
[[nodiscard]] std::string training_dataset_identity(
    const mmltk::backend::data::FileHeader&, const mmltk::common::io::FileSnapshot&,
    std::string_view configuration, std::span<const std::byte> source_metadata = {});
/// Encodes model and class layout for the requested schema, rejecting unsupported versions and
/// features absent from version one.
[[nodiscard]] std::string training_configuration_identity(const NativeRfDetrConfig&,
                                                          const ModelClassLayout&,
                                                          std::uint32_t schema);
/// Classifies a path by its JSON extension without opening or validating the document.
[[nodiscard]] bool is_training_session_manifest(const std::filesystem::path&);
/// Identifies synchronous observation points during generation publication and retirement.
enum class TrainingPublicationStep {
  /// A fresh generation directory and its exclusive lease are ready.
  Created,
  /// The immutable plan has been staged and its checksum recorded.
  PlanWritten,
  /// One model serialization callback has returned before archive reinspection.
  ModelWritten,
  /// One reopened model has passed admission, data sync and evidence checks.
  ModelValidated,
  /// Every model has been written and individually admitted.
  Serialized,
  /// The combined manifest and referenced best candidates passed validation.
  Validated,
  /// Generation metadata and containing directories have been synchronized.
  Synced,
  /// The public manifest now selects the new generation.
  Published,
  /// The generation lease has been released and old generation retirement attempted.
  Retained
};

/// Holds a bounded reader slot and shared generation lease until admission ends, including after
/// decoded state is released.
class TrainingSessionAdmission final {
public:
  /// Opens and verifies a session, plan, models and best candidates, rejecting inconsistent
  /// generations or exhausted reader slots.
  explicit TrainingSessionAdmission(const std::filesystem::path&, std::stop_token = {});
  /// Releases decoded readers before relinquishing the physical generation lease.
  ~TrainingSessionAdmission();
  /// Transfers the reader lease and all decoded session state to a new owner.
  TrainingSessionAdmission(TrainingSessionAdmission&&) noexcept;
  /// Releases existing decoded readers before taking the incoming lease and state.
  TrainingSessionAdmission& operator=(TrainingSessionAdmission&&) noexcept;
  /// Prevents copying a bounded physical reader lease.
  TrainingSessionAdmission(const TrainingSessionAdmission&) = delete;
  /// Forbids duplicating another admission's leased archive state.
  TrainingSessionAdmission& operator=(const TrainingSessionAdmission&) = delete;

  /// Borrows the selected manifest even after decoded state has been released.
  [[nodiscard]] const TrainingSessionManifest& manifest() const noexcept { return manifest_; }

  /// Borrows the verified immutable plan and throws if its decoded state was released.
  [[nodiscard]] const TrainingPlanState& plan() const;

  /// Returns the manifest's logical model count independently of retained tensor storage.
  [[nodiscard]] std::size_t model_count() const noexcept { return manifest_.models.size(); }

  /// Borrows a decoded model by manifest position and throws for a missing or released entry.
  [[nodiscard]] const DecodedNativeModelState& model(std::size_t index) const {
    return models_.at(index);
  }

  /// Borrows validated continuation by manifest position and throws for a missing or released
  /// entry.
  [[nodiscard]] const detail::TrainingContinuation& continuation(std::size_t index) const {
    return continuations_.at(index);
  }

  /// Shares the indexed best candidate proof, which may be empty for an unselected model.
  [[nodiscard]] std::shared_ptr<const TrainingArtifactAdmission> best_admission(
      std::size_t index) const;
  /// Rechecks the public pointer, immutable plan, model and candidate evidence against admission.
  void require_unchanged(std::stop_token stop = {}) const;
  /// Releases archives, continuations and plan allocations while retaining exact evidence and the
  /// generation lease.
  void release_decoded_state();

private:
  struct Lease;
  /// Owns the reader and generation locks until all later-declared readers have been destroyed.
  std::unique_ptr<Lease> lease_;
  /// Selected session metadata retained through lightweight inspection.
  TrainingSessionManifest manifest_;
  /// Shared decoded plan available until explicit release.
  std::shared_ptr<const TrainingPlanState> plan_;
  /// Native archives and model tensors in manifest order.
  std::vector<DecodedNativeModelState> models_;
  /// Validated restart facts corresponding to each admitted model.
  std::vector<detail::TrainingContinuation> continuations_;
};

/// Publishes complete training generations under an anchored directory and retires only exclusively
/// leased older generations.
class TrainingSessionCheckpoint final {
public:
  /// Creates the output and generation directories and retains a descriptor to the selected
  /// directory.
  explicit TrainingSessionCheckpoint(std::filesystem::path directory);

  /// Borrows the absolute public session pointer path.
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  /// Runs serializers synchronously at a drained boundary, reopens and validates each member and
  /// publishes the pointer last. Post-publication failures leave the committed generation selected.
  void publish(
      TrainingSessionManifest&, const TrainingPlanState&,
      std::function_ref<void(const std::filesystem::path&, std::size_t)> serialize,
      std::span<const std::shared_ptr<const TrainingArtifactAdmission>> candidates = {},
      std::function_ref<void(TrainingPublicationStep)> observe = [](TrainingPublicationStep) {});

private:
  /// Retains the physical output directory across pathname changes.
  common::io::ScopedFd directory_fd_;
  /// Descriptor-relative root for every private generation and lock file.
  std::filesystem::path directory_;
  /// User-selected absolute name for the current manifest.
  std::filesystem::path path_;
  /// Retained proofs for best candidates that can recur in subsequent publications.
  std::vector<std::shared_ptr<const TrainingArtifactAdmission>> candidates_;
  /// Rejects a public path whose parent no longer refers to the retained directory.
  void require_selected_directory() const;
  /// Deletes exclusively locked old generations while preserving current, previous and actively
  /// leased directories.
  void retire(const TrainingSessionManifest&);
};
}  // namespace mmltk::backend::models::rfdetr
