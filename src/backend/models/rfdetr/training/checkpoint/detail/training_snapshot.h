#pragma once
#include <span>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <limits>
#include <optional>
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/ml/cuda/tensor_readback.h"
#include "backend/models/rfdetr/training/optimization/native_optimizer_private.h"
#include "backend/models/rfdetr/training/optimization/model_ema.h"
#include "training_continuation.h"
#include "backend/models/rfdetr/training/optimization/training_ops_private.h"

namespace mmltk::backend::models::rfdetr {
/// Collects named detached model tensor handles whose storage remains shared with the model.
[[nodiscard]] std::vector<NormalizedModelStateEntry> collect_module_state(const NativeRfDetrModel&);

/// Stages optimizer, scaler and optional EMA values before committing a training restart.
struct ResumeState {
  /// Identifier of the prior checkpoint publication attempt.
  std::string attempt_id;
  /// Epoch of the next logical data cursor, including mid-epoch restarts.
  int start_epoch = 0;
  /// Validated CPU shadow tensors to materialize only after the full model broadcast.
  std::optional<std::vector<torch::Tensor>> ema_cpu_shadow;
  /// Staged optimizer state awaiting installation after complete admission.
  std::optional<NativeOptimizer> optimizer_candidate;
  /// Optional single-precision gradient loss multiplier for restoration.
  std::optional<float> scaler_scale;
  /// Optional saved counter toward the next scaler growth event.
  std::optional<int> scaler_growth_tracker;
};

/// Stages and commits a fresh transfer using source classes and route-dependent query retention.
ModelStateLoadSummary load_training_model_weights(NativeRfDetrModel&,
                                                  const DecodedNativeModelState&,
                                                  TrainingSupervisionRoute);
/// Validates an admitted archive and matching optimizer kind, stages optimizer and ordered CPU EMA
/// state and rechecks file evidence.
ResumeState load_resume_checkpoint_state(const std::filesystem::path&,
                                         const DecodedNativeModelState&,
                                         const detail::TrainingContinuation&, NativeOptimizer&,
                                         const std::vector<std::string>&,
                                         const std::vector<torch::Tensor>&,
                                         std::span<const std::uint8_t> active = {});
class TrainingSnapshot;

namespace testsupport {
/// Grants fixtures access to inspect snapshot lifecycle and retained readback storage.
struct TrainingSnapshotTestAccess;
}  // namespace testsupport

/// Borrows a longer-lived snapshot for one publication scope without duplicating tensor ownership.
class TrainingSnapshotPublication final {
public:
  /// Attempts release during unwinding without replacing the original failure.
  ~TrainingSnapshotPublication() noexcept;
  /// Transfers the obligation to close the borrowed publication scope.
  TrainingSnapshotPublication(TrainingSnapshotPublication&&) noexcept;
  /// Prevents two guards from independently finishing the same publication.
  TrainingSnapshotPublication(const TrainingSnapshotPublication&) = delete;
  /// Disallows copying a guard over another active publication.
  TrainingSnapshotPublication& operator=(const TrainingSnapshotPublication&) = delete;
  /// Settles readback and releases borrowed sources, propagating errors and keeping failed
  /// admission sealed.
  void finish();

private:
  /// Binds the scope to the snapshot responsible for its tensor lifetime.
  explicit TrainingSnapshotPublication(TrainingSnapshot& snapshot) : snapshot_(&snapshot) {}

  /// Borrowed snapshot to release, null after a successful finish or move.
  TrainingSnapshot* snapshot_;
  friend class TrainingSnapshot;
};

/// Freezes one readback inventory for publishing multiple weights and continuation archives.
class TrainingSnapshot final {
public:
  /// Starts an exclusive publication, validates EMA and calibration slots and freezes ordinary and
  /// shadow values before temporary selection can overwrite them.
  [[nodiscard]] TrainingSnapshotPublication begin(
      std::span<const NormalizedModelStateEntry> ordinary, const std::vector<std::string>& names,
      const ModelEma*, std::span<const NormalizedModelStateEntry> calibrated_ema = {});
  /// Throws if another publication still owns the snapshot.
  void require_inactive() const;
  /// Saves ordinary or admitted EMA-selected weights through completed CPU views retained until
  /// serialization returns.
  void save_weights(const std::filesystem::path&, const NativeCheckpointMetadata&, bool selected,
                    const std::filesystem::path&);
  /// Publishes a full continuation, requiring consistent EMA selection and the same optimizer
  /// throughout the active scope.
  void save_resume(const std::filesystem::path&, const NativeCheckpointMetadata&,
                   const NativeOptimizer&, const GradScaler&, const TrainRequest&, int epoch,
                   int64_t ema_completed_updates, std::string_view attempt_id,
                   const std::filesystem::path& original_descriptor,
                   const std::filesystem::path& publication_descriptor,
                   detail::TrainingContinuationValues& continuation);

private:
  friend class TrainingSnapshotPublication;
  friend struct testsupport::TrainingSnapshotTestAccess;
  /// Throws if an archive operation lacks an active publication.
  void require_active() const;
  /// Settles readback and clears borrowed tensor references before reopening admission.
  void release();
  /// Reusable CPU transfer slots for ordinary, shadow and optimizer tensors.
  mmltk::backend::ml::cuda::TensorReadbackBuffers readback_;
  /// Ordered model inventory whose handles remain live during publication.
  std::vector<NormalizedModelStateEntry> ordinary_;
  /// Parameter-only EMA inventory following the ordinary readback slots.
  std::vector<NormalizedModelStateEntry> ema_;
  /// Maps each ordinary entry to its selected ordinary, shadow or calibrated value.
  std::vector<std::size_t> selected_slots_;
  /// Recalibrated running buffers held outside the optimizer readback prefix.
  std::vector<torch::Tensor> calibrated_ema_;
  /// Borrowed optimizer fixed by the first resume save in this scope.
  const NativeOptimizer* optimizer_ = nullptr;
  /// Blocks nested publication and stays set if settlement fails.
  bool active_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
