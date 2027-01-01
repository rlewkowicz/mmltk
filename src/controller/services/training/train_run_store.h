#pragma once
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "common/io/file_digest.h"
#include "backend/models/rfdetr/contract/training_metrics.h"

namespace mmltk::controller::services {
/// Training-owned history reader with byte-boundary cursors and bounded pages of complete records.
class TrainRunStore final {
public:
  /// Start a new generation for a canonical directory, allowing no history but rejecting incomplete
  /// or inconsistent run metadata.
  [[nodiscard]] mmltk::backend::models::rfdetr::TrainingOpenedRun Open(
      const std::filesystem::path&);
  /// Read 1 to 32 requested records from a byte boundary, rejecting stale or truncated streams and
  /// leaving incomplete appends for the next query.
  [[nodiscard]] mmltk::backend::models::rfdetr::TrainingHistoryPage Read(
      const mmltk::backend::models::rfdetr::TrainingHistoryQuery&);

  /// Return the current history generation required by page queries.
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

  /// Borrow the selected canonical directory until the next open.
  [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }

  /// Borrow any validated run metadata retained for the current selection.
  [[nodiscard]] const std::optional<mmltk::backend::models::rfdetr::TrainingRun>& run()
      const noexcept {
    return run_;
  }

  /// A usable profile checkpoint paired with its reusable training configuration.
  struct ProfileSession {
    /// Location of the persisted session to inspect for continuation.
    std::filesystem::path checkpoint;
    /// Recovered training inputs associated with the checkpoint.
    backend::models::rfdetr::TrainRequest request;
  };

  /// Find the newest compatible profile checkpoint by modification time, skipping partial
  /// publications and deferring tensor validation to the worker.
  [[nodiscard]] static std::optional<ProfileSession> LatestProfile(
      const std::filesystem::path& root,
      const backend::models::rfdetr::LearningProfileDefinition& profile,
      const std::filesystem::path& remembered = {});
  /// Reuse matching resumable history for manual or automatic profile runs, otherwise reserve fresh
  /// output and reject empty roots or invalid automatic profile keys.
  [[nodiscard]] static std::filesystem::path ResolveOutput(
      const std::filesystem::path&,
      const std::optional<mmltk::backend::models::rfdetr::TrainingCheckpoint>& resume = {},
      bool automatic = false, std::string_view profile = {});

private:
  /// Canonical location of the selected run.
  std::filesystem::path directory_;
  /// Validated metadata for the current history generation.
  std::optional<mmltk::backend::models::rfdetr::TrainingRun> run_;
  /// Open JSONL stream used for bounded cursor reads.
  std::ifstream metrics_;
  /// File identity and previous extent used to detect replacement or truncation.
  mmltk::common::io::FileSnapshot metrics_identity_;
  /// Monotonic selection lifetime invalidating stale history queries.
  std::uint64_t generation_ = 0;
  /// Reusable buffer for one bounded metrics record.
  std::string line_;
};
}  // namespace mmltk::controller::services
