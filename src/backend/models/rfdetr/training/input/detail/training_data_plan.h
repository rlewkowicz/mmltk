#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "training_data_state.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/models/rfdetr/augmentation/augmentation_plan.h"
#include "backend/models/rfdetr/augmentation/gpu_augmentation_donor_index.h"
#include "backend/models/rfdetr/contract/execution_plan.h"

namespace mmltk::common::concurrency {
class WorkerPool;
}

namespace mmltk::backend::data {
class DatasetLoader;
struct DatasetIndexSchedule;
}  // namespace mmltk::backend::data

namespace mmltk::backend::models::rfdetr {
/// Describes one dataset slot for class balancing and physical reader assignment.
struct TrainingImageClasses final {
  /// Lists non-crowd class IDs, deduplicated per eligible image when constructing the plan.
  std::vector<std::uint32_t> classes;
  /// Admits this slot to model sharding and class support counts.
  bool eligible = true;
  /// Selects all storage shards a rank must read to load this image.
  std::uint64_t required_shards{};
};

/// Captures a model’s seeded epoch schedule trimmed to complete accumulation windows.
struct TrainingEpochDraws final {
  /// Identifies the model that owns these draws across worker partitions.
  std::uint64_t model_id;
  /// Selects the epoch used to derive shuffle and sampling keys.
  std::uint64_t epoch;
  /// Shares immutable global image indices, occurrence keys and microbatch keys.
  std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> schedule;
  /// Counts retained image occurrences per class, including repeated draws.
  std::vector<std::uint64_t> repeated_exposure;
  /// Counts shuffled occurrences dropped to complete the last full accumulation window.
  std::uint64_t unused_tail = 0;
  /// Counts complete global batches of images in the retained schedule.
  std::uint64_t microbatches = 0;
  /// Counts optimizer attempts after grouping retained microbatches into accumulation windows.
  std::uint64_t attempts = 0;
};

/// Exposes source mask runs and joints to copy-paste planning without copying them.
struct TrainingDonorAnnotations {
  /// Retains raw annotation bytes while file-backed spans borrow the selected dataset.
  std::shared_ptr<const void> custody{};
  /// Views the source instance’s run-length encoded pixel support.
  std::span<const mmltk::backend::data::RLEPair> support;
  /// Views source keypoints in the class schema’s joint order.
  std::span<const mmltk::backend::data::PackedKeypoint> joints;

  /// Binds borrowed pointers and counts to a plan whose use must stay within source storage
  /// lifetime.
  void bind(AugmentationImagePlan& plan) const noexcept {
    plan.paste_support = support.data();
    plan.paste_support_count = support.size();
    plan.paste_joints = joints.data();
    plan.paste_joint_count = joints.size();
  }
};

/// Pairs a resolved logical donor’s source annotations with its sampling metadata.
struct TrainingDonorSource final : TrainingDonorAnnotations {
  /// Describes the donor’s class, source identity, normalized box and area in pixels.
  GpuAugmentationDonor metadata;
};
class TrainingDonorHistory;

/// Describes rank-local image assignment and global donor updates for a remaining epoch.
struct TrainingPlacedEpoch final {
  /// Shares per-rank indices and draw keys grouped by physical batch offsets.
  std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> schedule{};
  /// Aligns selected donors with local draws when copy-paste is active.
  std::vector<TrainingDonorDescriptor> donors{};
  /// Preserves global replacement rows for replay from the first placed microbatch.
  std::vector<TrainingDonorDescriptor> replacements{};
  /// Counts images assigned to workers on the local card per global microbatch.
  std::vector<std::uint64_t> card_images{};
  /// Marks the first global microbatch included in the placement and replacement history.
  std::uint64_t first_microbatch{};
};

/// Returns empty metadata for a vacant descriptor and rejects inaccessible, out-of-range or crowd
/// donors.
[[nodiscard]] TrainingDonorSource resolve_training_donor(const mmltk::backend::data::DatasetLoader&,
                                                         const TrainingDonorDescriptor&);

/// Owns deterministic model shards, class support and the constraints for placing epoch draws on
/// physical readers.
class TrainingDataPlan final {
public:
  /// Builds model shards from eligible membership, rejecting invalid catalog IDs, inventory bounds
  /// and excessive reader counts.
  TrainingDataPlan(std::vector<TrainingImageClasses>, std::uint32_t classes, const TrainRequest&,
                   std::span<const std::uint64_t> rank_shards = {});
  /// Collects loader membership with optional parallel workers before assigning eligible images to
  /// model shards.
  explicit TrainingDataPlan(const mmltk::backend::data::DatasetLoader&, const TrainRequest&,
                            mmltk::common::concurrency::WorkerPool* = nullptr,
                            std::span<const std::uint64_t> rank_shards = {});

  /// Borrows the model shards sorted by model ID for the plan lifetime.
  [[nodiscard]] const std::vector<TrainingShard>& shards() const noexcept { return shards_; }

  /// Builds a seeded epoch by shard index, thinning only extra repeats to the draw budget and
  /// requiring a complete accumulation window.
  [[nodiscard]] std::shared_ptr<const TrainingEpochDraws> epoch(std::size_t model,
                                                                std::uint64_t epoch) const;
  /// Extracts a contiguous slice of each global batch, rejecting bounds violations and sharing the
  /// schedule for a full slice.
  [[nodiscard]] std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> rank_schedule(
      const TrainingEpochDraws&, TrainingRankSlice) const;

  /// Returns the continuation fingerprint of sharding, sampling policy, seeds and batch geometry.
  [[nodiscard]] std::uint64_t hash() const noexcept { return hash_; }

  /// Reports whether any eligible image requires a storage shard unavailable to some reader.
  [[nodiscard]] bool storage_constrained() const noexcept { return constrained_; }

  /// Sizes rank batches for reachable image and donor combinations under automatic placement,
  /// applying configured rank caps.
  [[nodiscard]] std::vector<std::size_t> storage_capacities(const TrainingBatchPartition&,
                                                            bool automatic) const;
  /// Assigns remaining draws to compatible readers without changing global keys or history and
  /// rejects infeasible assignments.
  [[nodiscard]] TrainingPlacedEpoch place(const TrainingEpochDraws&,
                                          const mmltk::backend::data::DatasetLoader&,
                                          const TrainingBatchPartition&, int rank, bool automatic,
                                          const TrainingDonorHistory&,
                                          std::uint64_t first_microbatch,
                                          const GpuAugmentationConfig&) const;

private:
  /// Retains slot eligibility, normalized class membership and source storage requirements.
  std::vector<TrainingImageClasses> membership_;
  /// Counts distinct eligible images containing each class across the full dataset.
  std::vector<std::uint64_t> support_;
  /// Holds the balanced image assignment and class coverage for each model.
  std::vector<TrainingShard> shards_;
  /// Controls stratification, rare-class repetition and the epoch draw budget.
  TrainDataPolicy policy_;
  /// Counts image occurrences in one global microbatch.
  std::uint64_t batch_;
  /// Counts global microbatches contributing to each optimizer attempt.
  std::uint64_t contributions_;
  /// Caches the logical plan fingerprint independently of physical rank placement.
  std::uint64_t hash_ = 0;
  /// Counts eligible slots before repeated sampling.
  std::size_t image_count_ = 0;
  /// Specifies the storage shard mask accessible from each physical reader.
  std::vector<std::uint64_t> rank_shards_;
  /// Limits automatically provisioned image capacity per reader when supplied.
  std::vector<int> rank_caps_;
  /// Enables storage-aware assignment when any reader lacks a shard required by an eligible image.
  bool constrained_{};
  /// Returns the rank bitmask whose readers cover all shards required by a dataset slot.
  [[nodiscard]] std::uint64_t reachable(std::uint32_t image) const;
};

/// Owns admitted donor descriptors per logical stream independently of physical cache residency.
class TrainingDonorHistory final {
public:
  /// Allocates one slot per global image position and stream, rejecting zero dimensions and format
  /// overflow.
  TrainingDonorHistory(std::size_t streams, std::size_t global_batch);
  /// Borrows donor selections until the next plan or preparation without mutating admitted history,
  /// requiring full global keys and images.
  [[nodiscard]] std::span<const TrainingDonorDescriptor> plan(
      std::size_t stream, std::span<const std::uint64_t> image_keys,
      std::span<const std::uint32_t> images);
  /// Stages visible non-crowd replacements and borrows donor choices, checking sources even for a
  /// NaN paste probability when augmentation is enabled.
  [[nodiscard]] std::span<const TrainingDonorDescriptor> prepare(
      const mmltk::backend::data::DatasetLoader&, std::size_t stream,
      std::span<const std::uint64_t> keys, std::span<const std::uint32_t> images,
      const GpuAugmentationConfig&);
  /// Prepares the complete global draw on its rotating stream and borrows just the requested rank
  /// slice.
  [[nodiscard]] std::span<const TrainingDonorDescriptor> prepare_draw(
      const mmltk::backend::data::DatasetLoader&, const mmltk::backend::data::DatasetIndexSchedule&,
      TrainingRankSlice, std::uint64_t microbatch, const GpuAugmentationConfig&);
  /// Applies valid pending replacements once and throws when no prepared draw is available.
  void commit();

  /// Cancels pending replacement admission without changing committed descriptors.
  void discard() noexcept { prepared_stream_.reset(); }

  /// Applies only valid entries of a full global replacement row to an existing stream.
  void replace(std::size_t stream, std::span<const TrainingDonorDescriptor>);
  /// Validates the complete saved inventory and all occupied source annotations before replacing
  /// admitted history.
  void restore(const mmltk::backend::data::DatasetLoader&,
               std::span<const TrainingDonorDescriptor>);

  /// Borrows committed descriptors in stream order, excluding any uncommitted replacement draw.
  [[nodiscard]] const std::vector<TrainingDonorDescriptor>& state() const noexcept {
    return slots_;
  }

  /// Borrows the global pending replacement row or throws if no draw is prepared.
  [[nodiscard]] std::span<const TrainingDonorDescriptor> replacements() const;

private:
  /// Fixes the descriptor stride per logical stream to the global image batch size.
  std::size_t batch_;
  /// Holds admitted source identities in stream-major order for checkpointing.
  std::vector<TrainingDonorDescriptor> slots_;
  /// Stores borrowed-result selections overwritten on each new planning pass.
  std::vector<TrainingDonorDescriptor> planned_;
  /// Stages one optional replacement per global source image until admission or discard.
  std::vector<TrainingDonorDescriptor> replacements_;
  /// Adapts committed image identities and slot occupancy for exclusion during donor selection.
  std::vector<GpuAugmentationDonor> metadata_;
  /// Indexes occupied slots for deterministic selection excluding the current source image.
  CachedAugmentationDonorIndex index_;
  /// Identifies the stream with a committable replacement row, if any.
  std::optional<std::size_t> prepared_stream_;
};
}  // namespace mmltk::backend::models::rfdetr
