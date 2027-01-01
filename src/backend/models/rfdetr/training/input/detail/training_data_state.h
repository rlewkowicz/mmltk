#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <limits>
#include <vector>
#include "backend/data/compiled/compiled_format_limits.h"
#include "backend/models/rfdetr/contract/execution_plan.h"

namespace mmltk::backend::models::rfdetr {
/// Persists the distinct training image assignment and per-class coverage of one model.
struct TrainingShard final {
  /// Identifies the trajectory owning this image partition.
  std::uint64_t model_id = 0;
  /// Seeds per-epoch shuffles and sampling keys for the trajectory.
  std::uint64_t seed = 42;
  /// Lists assigned dataset indices before repeats and incomplete-window trimming.
  MMLTK_MAX_ITEMS(std::numeric_limits<std::uint32_t>::max()) std::vector<std::uint32_t> images;
  /// Counts distinct assigned images containing each catalog class.
  MMLTK_MAX_ITEMS(mmltk::backend::data::MAX_CLASSES) std::vector<std::uint64_t> unique_support;
  /// Lists catalog classes with no supporting image in this partition.
  MMLTK_MAX_ITEMS(mmltk::backend::data::MAX_CLASSES) std::vector<std::uint32_t> missing_classes {};
  /// Compares model identity, seed, ordered membership and class coverage for exact agreement.
  bool operator==(const TrainingShard&) const = default;
};

/// Identifies a copy-paste source independently of physical device cache placement.
struct TrainingDonorDescriptor final {
  /// Selects the source image by compiled dataset slot.
  std::uint32_t image_index = 0;
  /// Selects a non-crowd annotation by its position within the source image.
  std::uint32_t annotation_index = 0;
  /// Marks an occupied slot whose image and annotation indices must resolve.
  bool valid = false;
  /// Compares both source indices and occupancy when determining cache reuse.
  bool operator==(const TrainingDonorDescriptor&) const = default;
};

/// Caps donor history at sixteen times the maximum 32-bit unsigned image count.
inline constexpr std::uint64_t kMaximumTrainingDonorSlots =
    std::uint64_t{std::numeric_limits<std::uint32_t>::max()} * 16U;

/// Captures a model’s logical sampling cursor and donor history for checkpoint continuation.
struct TrainingDataContinuation final {
  /// Identifies the model to resume at the saved draw position.
  std::uint64_t model_id = 0;
  /// Binds the cursor to its sharding and sampling policy fingerprint.
  std::uint64_t plan_hash = 0;
  /// Selects the epoch whose seeded schedule must be reconstructed.
  std::uint64_t epoch = 0;
  /// Locates the first unconsumed global microbatch within that epoch.
  std::uint64_t next_microbatch = 0;
  /// Persists admitted source descriptors in logical stream and global image order.
  MMLTK_MAX_ITEMS(kMaximumTrainingDonorSlots) std::vector<TrainingDonorDescriptor> donors;
  /// Compares the complete cursor, plan identity and ordered donor history.
  bool operator==(const TrainingDataContinuation&) const = default;
};

/// Records the logical training plan used to validate continuation across runs.
struct TrainingPlanState final {
  /// Identifies the seeded membership, sampling policy and accumulation geometry.
  std::uint64_t plan_hash = 0;
  /// Persists per-model image partitions up to the training model limit.
  MMLTK_MAX_ITEMS(kMaximumTrainingModels) std::vector<TrainingShard> shards;
  /// Checks both the fingerprint and the full ordered shard inventory.
  bool operator==(const TrainingPlanState&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingShard)
MMLTK_REFLECT_FIELDS(TrainingDonorDescriptor)
MMLTK_REFLECT_FIELDS(TrainingDataContinuation)
MMLTK_REFLECT_FIELDS(TrainingPlanState)
}  // namespace mmltk::backend::models::rfdetr
