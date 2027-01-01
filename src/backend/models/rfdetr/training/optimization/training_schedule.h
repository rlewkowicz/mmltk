#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <vector>
#include "backend/models/rfdetr/contract/train_recipe.h"

namespace mmltk::backend::models::rfdetr {
/// Selects the learning rate at the start of linear microbatch warmup.
enum class TrainingGroupRole : std::uint8_t {
  /// Begins warmup at zero for a regular parameter group.
  Ordinary,
  /// Begins warmup at the recipe’s bias learning rate.
  Bias
};

/// Persists the reference epoch geometry, progress counters and effective optimizer settings.
struct TrainingScheduleState final {
  /// Counts finished optimizer attempts including skipped updates.
  std::uint64_t consumed_attempts = 0;
  /// Counts attempts that actually applied a parameter update.
  std::uint64_t successful_updates = 0;
  /// Counts global microbatches consumed across all entered epochs.
  std::uint64_t consumed_microbatches = 0;
  /// Sets the reference number of complete optimizer attempts per epoch.
  std::uint64_t steps_ref = 0;
  /// Sets the reference number of global microbatches per epoch.
  std::uint64_t nb_ref = 0;
  /// Retains the initial epoch budget for linear decay across continued runs.
  std::uint64_t original_epochs = 0;
  /// Counts warmup microbatches rounded to nearest even on ties after capping warmup before the
  /// final epoch.
  std::uint64_t warmup_microbatches = 0;
  /// Identifies the zero-based epoch associated with the effective settings.
  std::uint64_t epoch = 0;
  /// Distinguishes the first epoch entry from a repeated call at the same epoch.
  bool epoch_event_applied = false;
  /// Holds the effective momentum between schedule events.
  double held_momentum = 0;
  /// Stores one finite nonnegative effective learning rate for each of at most 65,536 groups.
  MMLTK_MAX_ITEMS(65536) std::vector<double> absolute_lrs;
  /// Compares all scheduling clocks, reference geometry and held optimizer settings.
  bool operator==(const TrainingScheduleState&) const = default;
};

/// Computes the attempt-based multiplier using truncated linear warmup followed by cosine decay or
/// a tenfold step drop.
[[nodiscard]] double compute_lr_scale(const TrainRecipeSettings&, std::uint64_t current_attempt,
                                      std::uint64_t reference_attempts,
                                      std::uint64_t total_attempts);
/// Interpolates positive warmup momentum toward the target by attempt and returns the target
/// outside warmup.
[[nodiscard]] double compute_warmup_momentum(const TrainRecipeSettings&,
                                             std::uint64_t current_attempt,
                                             std::uint64_t reference_attempts, double target);

/// Advances optimizer settings using separate epoch, microbatch, attempt and successful update
/// counters.
class TrainingSchedule final {
public:
  /// Requires valid settings, positive whole accumulation windows and one role per finite
  /// nonnegative base rate across 1–65,536 groups.
  TrainingSchedule(TrainRecipeSettings, std::vector<double> base_lrs,
                   std::vector<TrainingGroupRole>, std::uint64_t epochs,
                   std::uint64_t first_epoch_microbatches, std::uint64_t microbatches_per_attempt);
  /// Checks saved clock consistency, reference warmup, epoch budget and group settings before
  /// replacing schedule state.
  void restore(TrainingScheduleState);
  /// Applies linear epoch decay once per epoch and rejects moving backward after entry.
  void begin_epoch(std::uint64_t epoch);
  /// Applies any linear warmup using the current microbatch position and advances it after epoch
  /// entry.
  void consume_microbatch();
  /// Updates native attempt-based rates and momentum after epoch entry, preserving
  /// microbatch-driven settings for the linear recipe.
  void prepare_attempt();
  /// Counts every attempt and only successful updates, throwing on counter exhaustion.
  void finish_attempt(bool successful);

  /// Borrows the current clocks and optimizer settings for application or checkpointing.
  [[nodiscard]] const TrainingScheduleState& state() const noexcept { return state_; }

private:
  /// Interpolates the linear multiplier down to its floor over the original epoch budget.
  [[nodiscard]] double epoch_factor() const noexcept;
  /// Retains the validated scheduler, decay and warmup settings.
  TrainRecipeSettings recipe_;
  /// Stores the starting absolute learning rate for each optimizer group.
  std::vector<double> base_lrs_;
  /// Identifies bias groups requiring a separate linear warmup origin.
  std::vector<TrainingGroupRole> roles_;
  /// Defines the current run’s epoch horizon and bounds the original budget on restore.
  std::uint64_t requested_epochs_;
  /// Specifies how many consumed global microbatches constitute one optimizer attempt.
  std::uint64_t contributions_;
  /// Holds reference counts and current optimizer values across scheduling events.
  TrainingScheduleState state_;
};
MMLTK_REFLECT_ENUM(TrainingGroupRole)
MMLTK_REFLECT_FIELDS(TrainingScheduleState)
}  // namespace mmltk::backend::models::rfdetr
