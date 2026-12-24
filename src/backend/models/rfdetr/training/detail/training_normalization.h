#pragma once
#include <cstdint>
#include <functional>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/backend/models/rfdetr/core/batch_norm_layer.h"
#include "src/backend/models/rfdetr/core/batch_moments.h"
#include "src/backend/models/rfdetr/core/detail/synchronized_batch_norm.h"
#include "training_normalization_state.h"
#include "training_distributed.h"
#include <torch/types.h>
namespace mmltk::backend::models::rfdetr::detail {
// One owner per trajectory, bound only to the ordinary module. A window
// consists of one ordered forward followed by its reverse-mode reductions.
class TrainingNormalizationOwner final : private BatchNormExchange {
public:
 TrainingNormalizationOwner(std::vector<BatchNormLayer>, const TrainRequest&, const TrainingBatchPartition&, const DistributedContext&, std::size_t contributions);
 ~TrainingNormalizationOwner();
 TrainingNormalizationOwner(const TrainingNormalizationOwner&) = delete;
 [[nodiscard]] std::size_t size() const noexcept { return active_.size(); }
 [[nodiscard]] bool has_banks() const noexcept { return !layers_.empty(); }
 void admit(const NormalizationContinuation&, std::uint64_t epoch) const;
 [[nodiscard]] bool owns_buffer(const std::string&) const;
 void start(const NormalizationContinuation* resume);
 void begin_epoch(std::uint64_t epoch);
 void begin_window(std::optional<std::uint64_t> card_images = std::nullopt);
 void empty_window();
 void finish_window();
 void finalize_attempt();
 // Called by all ranks while drained. Evaluation recalibration uses only
 // forward windows and never mutates any saved training bank.
 void capture(NormalizationContinuation&);
 [[nodiscard]] bool needs_recalibration() const noexcept { return size() && banks_.card_scope; }
 void recalibrate(std::function_ref<void()> forward);
 void begin_recalibration();
 void finish_recalibration();

private:
 BatchMoments forward_statistics(SynchronizedBatchNormImpl&, const torch::Tensor&) override;
 torch::Tensor backward_statistics(SynchronizedBatchNormImpl&, const torch::Tensor&, const torch::Tensor&) override;
 void exchange(const torch::Tensor&);
 void install();
 void capture_running_state();
 [[nodiscard]] bool local_statistics() const noexcept { return banks_.card_scope && !calibrating_; }
 void require_drained() const;
 void refresh_active();
 void restore_momentum();
 std::vector<BatchNormLayer> layers_;
 std::vector<std::size_t> active_;
 DistributedContext group_;
 TrainingWorkerRole role_;
 bool calibrating_{}, open_{}, started_{}, single_global_{}, single_card_{};
 std::vector<std::optional<double>> momentum_;
 std::size_t forward_{}, backward_{}, windows_{};
 NormalizationContinuation banks_;
 NormalizationBankLayout layout_;
 std::vector<torch::Tensor> packets_, derivatives_;
 std::unique_ptr<TrainingCollectiveWork> work_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
