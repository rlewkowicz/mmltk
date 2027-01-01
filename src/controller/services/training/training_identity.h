#pragma once
#include <string_view>
#include "backend/models/rfdetr/contract/training_metrics.h"

namespace mmltk::controller::services {
/// Require both session and attempt identifiers to match a training record.
[[nodiscard]] inline bool same_training_attempt(
    const backend::models::rfdetr::TrainingRecord& record, std::string_view run,
    std::string_view attempt) noexcept {
  return record.run_id == run && record.attempt_id == attempt;
}

/// Accept checkpoints from the same session’s current or recorded checkpoint attempt, including an
/// earlier attempt.
[[nodiscard]] bool owns_checkpoint_attempt(const backend::models::rfdetr::TrainingRun& run,
                                           const auto& checkpoint) noexcept {
  return checkpoint.session_id == run.run_id &&
         (checkpoint.attempt_id == run.attempt_id ||
          checkpoint.attempt_id == run.checkpoint_attempt_id);
}
}  // namespace mmltk::controller::services
