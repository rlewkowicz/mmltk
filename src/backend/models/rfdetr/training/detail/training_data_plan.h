#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "training_data_state.h"
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/models/rfdetr/augmentation/augmentation_plan.h"
#include "src/backend/models/rfdetr/augmentation/gpu_augmentation_donor_index.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
namespace mmltk::common::concurrency {
class WorkerPool;
}
namespace mmltk::backend::data {
class DatasetLoader;
struct DatasetIndexSchedule;
}  // namespace mmltk::backend::data
namespace mmltk::backend::models::rfdetr {
struct TrainingImageClasses final {
 std::vector<std::uint32_t> classes;
 bool eligible = true;
 std::uint64_t required_shards{};
};
struct TrainingEpochDraws final {
 std::uint64_t model_id;
 std::uint64_t epoch;
 std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> schedule;
 std::vector<std::uint64_t> repeated_exposure;
 std::uint64_t unused_tail = 0;
 std::uint64_t microbatches = 0;
 std::uint64_t attempts = 0;
};
struct TrainingDonorSource final {
 GpuAugmentationDonor metadata;
 // File spans borrow the selected dataset. A raw control row owns its bytes.
 std::shared_ptr<const void> custody{};
 std::span<const mmltk::backend::data::RLEPair> support;
 std::span<const mmltk::backend::data::PackedKeypoint> joints;
};
class TrainingDonorHistory;
struct TrainingPlacedEpoch final {
 std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> schedule{};
 std::vector<TrainingDonorDescriptor> donors{}, replacements{};
 std::vector<std::uint64_t> card_images{};
 std::uint64_t first_microbatch{};
};
[[nodiscard]] TrainingDonorSource resolve_training_donor(const mmltk::backend::data::DatasetLoader&, const TrainingDonorDescriptor&);
class TrainingDataPlan final {
public:
 TrainingDataPlan(std::vector<TrainingImageClasses>, std::uint32_t classes, const TrainRequest&, std::span<const std::uint64_t> rank_shards = {});
 explicit TrainingDataPlan(const mmltk::backend::data::DatasetLoader&, const TrainRequest&, mmltk::common::concurrency::WorkerPool* = nullptr, std::span<const std::uint64_t> rank_shards = {});
 [[nodiscard]] const std::vector<TrainingShard>& shards() const noexcept { return shards_; }
 [[nodiscard]] std::shared_ptr<const TrainingEpochDraws> epoch(std::size_t model, std::uint64_t epoch) const;
 [[nodiscard]] std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> rank_schedule(const TrainingEpochDraws&, TrainingRankSlice) const;
 [[nodiscard]] std::uint64_t hash() const noexcept { return hash_; }
 [[nodiscard]] std::uint64_t microbatch_images() const noexcept { return batch_; }
 [[nodiscard]] bool storage_constrained() const noexcept { return constrained_; }
 [[nodiscard]] std::vector<std::size_t> storage_capacities(const TrainingBatchPartition&, bool automatic) const;
 [[nodiscard]] TrainingPlacedEpoch place(const TrainingEpochDraws&, const mmltk::backend::data::DatasetLoader&, const TrainingBatchPartition&, int rank, bool automatic, const TrainingDonorHistory&,
  std::uint64_t first_microbatch, const GpuAugmentationConfig&) const;

private:
 std::vector<TrainingImageClasses> membership_;
 std::vector<std::uint64_t> support_;
 std::vector<TrainingShard> shards_;
 TrainDataPolicy policy_;
 std::uint64_t batch_;
 std::uint64_t contributions_;
 std::uint64_t hash_ = 0;
 std::size_t image_count_ = 0;
 std::vector<std::uint64_t> rank_shards_;
 std::vector<int> rank_caps_;
 bool constrained_{};
 [[nodiscard]] std::uint64_t reachable(std::uint32_t image) const;
};
// Logical history owns descriptors; physical caches only materialize them.
class TrainingDonorHistory final {
public:
 TrainingDonorHistory(std::size_t streams, std::size_t global_batch);
 // Planning changes reusable scratch only; state() remains admitted history.
 // The returned span stays valid until the next plan/prepare on this owner.
 [[nodiscard]] std::span<const TrainingDonorDescriptor> plan(std::size_t stream, std::span<const std::uint64_t> image_keys, std::span<const std::uint32_t> images);
 [[nodiscard]] std::span<const TrainingDonorDescriptor> prepare(
  const mmltk::backend::data::DatasetLoader&, std::size_t stream, std::span<const std::uint64_t> keys, std::span<const std::uint32_t> images, const GpuAugmentationConfig&);
 [[nodiscard]] std::span<const TrainingDonorDescriptor> prepare_draw(
  const mmltk::backend::data::DatasetLoader&, const mmltk::backend::data::DatasetIndexSchedule&, TrainingRankSlice, std::uint64_t microbatch, const GpuAugmentationConfig&);
 void commit();
 void discard() noexcept { prepared_stream_.reset(); }
 void replace(std::size_t stream, std::span<const TrainingDonorDescriptor>);
 void restore(const mmltk::backend::data::DatasetLoader&, std::span<const TrainingDonorDescriptor>);
 [[nodiscard]] const std::vector<TrainingDonorDescriptor>& state() const noexcept { return slots_; }
 [[nodiscard]] std::span<const TrainingDonorDescriptor> replacements() const;

private:
 std::size_t batch_;
 std::vector<TrainingDonorDescriptor> slots_;
 std::vector<TrainingDonorDescriptor> planned_;
 std::vector<TrainingDonorDescriptor> replacements_;
 std::vector<GpuAugmentationDonor> metadata_;
 CachedAugmentationDonorIndex index_;
 std::optional<std::size_t> prepared_stream_;
};
}  // namespace mmltk::backend::models::rfdetr
