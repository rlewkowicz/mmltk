#pragma once
#include <cstdint>
#include <functional>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/core/layers/batch_norm_layer.h"
#include "backend/models/rfdetr/core/layers/batch_moments.h"
#include "backend/models/rfdetr/core/layers/detail/synchronized_batch_norm.h"
#include "training_normalization_state.h"
#include "training_distributed.h"
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr::detail {
/// Owns one ordinary model's normalization banks and orders each forward window with its
/// reverse-mode reductions.
class TrainingNormalizationOwner final : private BatchNormExchange {
public:
  /// Checks layer geometry and launch membership and sizes collective storage for all
  /// contributions.
  TrainingNormalizationOwner(std::vector<BatchNormLayer>, const TrainRequest&,
                             const TrainingBatchPartition&, const DistributedContext&,
                             std::size_t contributions);
  /// Restores original momentum and detaches the exchange from each bound layer.
  ~TrainingNormalizationOwner();
  /// Disallows copying a normalization owner and its module bindings.
  TrainingNormalizationOwner(const TrainingNormalizationOwner&) = delete;

  /// Number of layers active in the current training policy.
  [[nodiscard]] std::size_t size() const noexcept { return active_.size(); }

  /// Reports whether the layer inventory has running buffers to preserve.
  [[nodiscard]] bool has_banks() const noexcept { return !layers_.empty(); }

  /// Checks saved layer order, membership, version and bank values against the requested epoch.
  void admit(const NormalizationContinuation&, std::uint64_t epoch) const;
  /// Identifies named running buffers handled separately from ordinary parameter averaging.
  [[nodiscard]] bool owns_buffer(const std::string&) const;
  /// Agrees on layer order and binds modules once, restoring admitted banks or seeding all scopes
  /// from common pretrained values.
  void start(const NormalizationContinuation* resume);
  /// Agrees on active layer order and installs the selected epoch bank after all prior windows
  /// drain.
  void begin_epoch(std::uint64_t epoch);
  /// Opens an ordered active-layer pass with optional card image count for singleton checks.
  void begin_window(std::optional<std::uint64_t> card_images = std::nullopt);
  /// Participates with neutral statistics for every active layer on a rank without local input.
  void empty_window();
  /// Requires complete layer traversal, records stream completion and settles forward-only
  /// calibration immediately.
  void finish_window();
  /// Reclaims completed window work after metric settlement, rejecting premature calls.
  void finalize_attempt();
  /// Collectively copies running statistics into continuation at a drained training boundary.
  void capture(NormalizationContinuation&);

  /// Reports whether active card-local statistics need global evaluation calibration.
  [[nodiscard]] bool needs_recalibration() const noexcept { return size() && banks_.card_scope; }

  /// Runs forward-only calibration without modifying saved banks, preserving the original exception
  /// if a window fails.
  void recalibrate(std::function_ref<void()> forward);
  /// Requires drained active layers, clears running statistics and selects cumulative averaging for
  /// representative draws.
  void begin_recalibration();
  /// Restores training momentum after all recalibration windows drain.
  void finish_recalibration();

private:
  /// Enforces forward order and merges channel moments across the active scope, including neutral
  /// contributions from empty ranks.
  BatchMoments forward_statistics(SynchronizedBatchNormImpl&, const torch::Tensor&) override;
  /// Enforces reverse layer order and reduces summed and projected channel derivatives for
  /// training.
  torch::Tensor backward_statistics(SynchronizedBatchNormImpl&, const torch::Tensor&,
                                    const torch::Tensor&) override;
  /// Submits and joins a card-local or global sum for the active statistics scope.
  void exchange(const torch::Tensor&);
  /// Copies saved counters, means and variances from the selected bank into bound modules.
  void install();
  /// Publishes one contributor per scope and updates saved banks from the collectively assembled
  /// rows.
  void capture_running_state();

  /// Selects card-local statistics only during a card-scoped training epoch outside calibration.
  [[nodiscard]] bool local_statistics() const noexcept {
    return banks_.card_scope && !calibrating_;
  }

  /// Rejects changes of scope while a window is open or awaiting collective retirement.
  void require_drained() const;
  /// Rebuilds ordered active layer indices after model policy changes.
  void refresh_active();
  /// Restores each active layer's original momentum and leaves calibration mode.
  void restore_momentum();
  /// Ordered ordinary-model layer handles whose modules must outlive this owner.
  std::vector<BatchNormLayer> layers_;
  /// Indices of currently participating layers in forward order.
  std::vector<std::size_t> active_;
  /// Shared rank transport used by normalization reductions.
  DistributedContext group_;
  /// Rank and card membership determining which statistics to publish.
  TrainingWorkerRole role_;
  /// Enables forward-only global exchange for evaluation draws.
  bool calibrating_{};
  /// Marks an incomplete ordered traversal of the active layers.
  bool open_{};
  /// Guards one-time module binding and bank initialization.
  bool started_{};
  /// Indicates a single-image global batch requiring singleton checks on empty peers.
  bool single_global_{};
  /// Indicates a single-image card scope for the current draw.
  bool single_card_{};
  /// Original optional running-average factor retained per layer.
  std::vector<std::optional<double>> momentum_;
  /// Number of forward statistics exchanges issued in this window.
  std::size_t forward_{};
  /// Number of reverse-order derivative exchanges issued in this window.
  std::size_t backward_{};
  /// Completed training windows still awaiting attempt settlement.
  std::size_t windows_{};
  /// Saved global and optional per-card running statistics for continuation.
  NormalizationContinuation banks_;
  /// Validated offsets relating transfer rows to the persisted banks.
  NormalizationBankLayout layout_;
  /// Reusable per-layer moment packets with rank or hierarchical rows.
  std::vector<torch::Tensor> packets_;
  /// Reusable per-layer two-row derivative sums.
  std::vector<torch::Tensor> derivatives_;
  /// Owns collective submissions through stream ordering and physical retirement.
  std::unique_ptr<TrainingCollectiveWork> work_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
