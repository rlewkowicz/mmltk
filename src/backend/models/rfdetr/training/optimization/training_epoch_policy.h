#pragma once
#include <algorithm>
#include <stdexcept>
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::models::rfdetr {
/// Persists epoch-triggered policy changes that remain active after resuming training.
struct TrainingEpochPolicyState final {
  /// Records whether final-epoch encoder unfreezing has taken effect.
  bool encoder_unfrozen = false;
  /// Records whether final-epoch augmentation shutdown has taken effect.
  bool augmentation_disabled = false;
  /// Compares the two latched epoch transitions for continuation agreement.
  bool operator==(const TrainingEpochPolicyState&) const = default;
};

/// Applies independent final-epoch thresholds without undoing transitions restored from a
/// checkpoint.
class TrainingEpochPolicy final {
public:
  /// Accepts nonnegative final-epoch window lengths and an optional saved policy state.
  TrainingEpochPolicy(int unfreeze, int disable, TrainingEpochPolicyState saved = {})
      : unfreeze_(unfreeze), disable_(disable), state_(saved) {
    if (unfreeze < 0 || disable < 0)
      throw std::invalid_argument("final epoch policies must be nonnegative");
  }

  /// Latches thresholds for a nonnegative zero-based epoch and rejects a nonpositive epoch total.
  [[nodiscard]] TrainingEpochPolicyState enter(int epoch, int epochs) {
    if (epoch < 0 || epochs <= 0)
      throw std::invalid_argument("invalid training epoch");
    state_.encoder_unfrozen |= unfreeze_ > 0 && epoch >= std::max(0, epochs - unfreeze_);
    state_.augmentation_disabled |= disable_ > 0 && epoch >= std::max(0, epochs - disable_);
    return state_;
  }

  /// Borrows the cumulative policy state for application or persistence.
  [[nodiscard]] const TrainingEpochPolicyState& state() const noexcept { return state_; }

private:
  /// Counts final epochs with encoder unfreezing requested, with zero disabling the trigger.
  int unfreeze_;
  /// Counts final epochs with augmentation disabled, with zero leaving it unchanged.
  int disable_;
  /// Accumulates the saved and newly triggered transitions across epoch entries.
  TrainingEpochPolicyState state_;
};
MMLTK_REFLECT_FIELDS(TrainingEpochPolicyState)
}  // namespace mmltk::backend::models::rfdetr
