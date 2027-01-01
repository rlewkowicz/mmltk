#pragma once
#include <cstdint>
#include <cstddef>
#include <cuda_runtime.h>
#include <span>
#include <memory>
#include "backend/ml/cuda/numa_host_tensor.h"
#include <string>
#include <string_view>
#include <vector>
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "backend/models/rfdetr/augmentation/augmentation_plan.h"
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr {
namespace test_support {
/// Allows tests to inspect staging reuse and inject CUDA event wait failures.
struct TargetScratchTestAccess;
}  // namespace test_support

/// Rounds the pixel count up to 64-bit mask words with a minimum of one.
[[nodiscard]] std::int64_t packed_mask_words_for_shape(int height, int width) noexcept;
/// Clears the destination and packs pixel runs whose bounds the caller must validate against the
/// available words.
void pack_compiled_rle_pairs(std::span<const mmltk::backend::data::RLEPair> pairs,
                             std::span<std::int64_t> words);

/// Caches constant image sizes and padding masks for batches of uniform geometry.
struct BatchStaticTensors {
  /// Stores height and width in pixels as two signed 64-bit integers per image.
  torch::Tensor sizes;
  /// Stores a boolean padding plane per image with all pixels initially valid.
  torch::Tensor nested_mask;
  /// Identifies the CUDA device containing both tensors.
  int device_id = -1;
  /// Fixes the row count of each unpadded image.
  int image_height = 0;
  /// Fixes the column count of each unpadded image.
  int image_width = 0;
  /// Counts image rows provisioned across both tensors.
  int64_t batch_capacity = 0;
  /// Reuses compatible device tensors or replaces both before publishing the new shape and
  /// capacity.
  void ensure(int64_t batch_size, int height, int width, int target_device_id);
  /// Returns an alias of the first requested height and width pairs within capacity.
  [[nodiscard]] torch::Tensor sizes_view(int64_t batch_size) const;
  /// Returns the requested prefix of the cached boolean padding planes.
  [[nodiscard]] torch::Tensor nested_mask_view(int64_t batch_size) const;
};

/// Pairs pinned target staging with reusable device storage and separate transfer and consumer
/// fences.
struct TargetStagingSlot {
  /// Keeps the NUMA-local pinned allocation backing contiguous metadata views alive.
  std::shared_ptr<mmltk::backend::ml::cuda::NumaHostTensor> metadata_owner;
  /// Retains independent pinned storage for packed masks across metadata layout changes.
  std::shared_ptr<mmltk::backend::ml::cuda::NumaHostTensor> mask_owner;
  /// Spans the aligned host fields in a single byte tensor for bulk upload.
  torch::Tensor metadata;
  /// Mirrors the host field layout on the target device.
  torch::Tensor device_metadata;
  /// Holds flat 64-bit mask words independently of the metadata allocation.
  torch::Tensor device_masks;
  /// Provides same-stream workspace for per-instance CUDA support reductions on direct input.
  torch::Tensor projection_scratch;
  /// Fences final device consumers separately from the pinned source transfer.
  std::uintptr_t consumers_retired_event = 0;
  /// Requires the copy stream to wait for previous device readers before reuse.
  bool consumers_pending = false;
  /// Allows device storage reuse after the final consumer has recorded its stream.
  bool device_reusable = false;
  /// Stages deterministic per-instance draw keys as signed 64-bit bit patterns.
  torch::Tensor sampling_keys;
  /// Stages normalized center x, center y, width and height per target.
  torch::Tensor boxes;
  /// Stages class IDs for upload or source ordinals with negative donor markers for direct
  /// projection.
  torch::Tensor labels;
  /// Stages projected instance areas in square pixels for the host packing route.
  torch::Tensor area;
  /// Provides a zero crowd flag for each retained non-crowd target.
  torch::Tensor iscrowd;
  /// Stores normalized x and y coordinates and visibility in padded triples per target.
  torch::Tensor keypoints;
  /// Records how many joint triples belong to each target’s class schema.
  torch::Tensor keypoint_counts;
  /// Maps output mask samples back into each instance’s source coordinates.
  torch::Tensor inverse_transforms;
  /// Selects the pasted target row that occludes each original mask or minus one for none.
  torch::Tensor occluder_mask_indices;
  /// Maps output samples to occluding donor support for the original target rows.
  torch::Tensor occluder_inverse_transforms;
  /// Stages the spatial erasure record as bytes per mask-bearing row.
  torch::Tensor erasure;
  /// Stores source masks with a fixed 64-bit word stride per instance.
  torch::Tensor packed_masks;
  /// Stages compiled image identifiers in batch order.
  torch::Tensor image_ids;
  /// Stages the first retained target row for each image.
  torch::Tensor offsets;
  /// Stages the number of retained original and donor targets per image.
  torch::Tensor counts;
  /// Marks completion of transfers reading this slot’s pinned data.
  std::uintptr_t copy_complete_event = 0U;
  /// Tracks the largest requested number of images for this slot.
  int64_t batch_capacity = 0;
  /// Tracks the largest requested number of target rows with a minimum of one once acquired.
  int64_t instance_capacity = 0;
  /// Specifies source mask height in pixels for checking reuse.
  int mask_height = 0;
  /// Specifies source mask width in pixels for checking reuse.
  int mask_width = 0;
  /// Gives the stride in 64-bit words between adjacent packed masks.
  int64_t mask_words_per_instance = 0;
  /// Prevents overwriting pinned staging until its copy event completes.
  bool copy_pending = false;
};

// CLEANUP-IGNORE: TargetScratch is mutable GPU-build storage, not a duplicate of the immutable preset catalog row.
/// Owns reusable GPU target storage, pinned staging slots and stream ordering for one preparation
/// pipeline.
struct TargetScratch {
  // CLEANUP-IGNORE: Scratch construction is intentionally trivial while every tensor retains distinct storage
  // meaning.
  /// Creates at least one staging slot even when the requested depth is zero.
  explicit TargetScratch(std::size_t staging_depth = 1);
  /// Caches uniform image geometry and unpadded nested masks.
  BatchStaticTensors batch;
  /// Provides device offsets into the current flattened target tensors.
  torch::Tensor offsets_gpu;
  /// Provides device target counts in batch order.
  torch::Tensor counts_gpu;
  /// Caches consecutive zero-based device indices for the flattened target rows.
  torch::Tensor target_indices_gpu;
  /// Builds the first target row per image for publication with prepared tensors.
  std::vector<int64_t> offsets;
  /// Counts visible non-crowd targets and any retained paste per image.
  std::vector<int64_t> counts;
  /// Selects the CUDA device for active batch and instance tensors.
  int device_id = -1;
  /// Records the active batch height in pixels.
  int image_height = 0;
  /// Records the active batch width in pixels.
  int image_width = 0;
  /// Bounds the cached sequence of device target indices.
  int64_t instance_capacity = 0;
  /// Records the source height in pixels for packed target masks.
  int mask_height = 0;
  /// Records the source width in pixels for packed target masks.
  int mask_width = 0;
  /// Gives the current packed mask stride in 64-bit words per target.
  int64_t mask_words_per_instance = 0;
  /// Settles copy and consumer events before release and terminates on an unsafe teardown.
  ~TargetScratch() noexcept;
  /// Forbids copying ownership of CUDA events and pending staging transfers.
  TargetScratch(const TargetScratch&) = delete;
  /// Prevents overwriting event ownership through copy assignment.
  TargetScratch& operator=(const TargetScratch&) = delete;
  /// Keeps the scratch address stable for borrowed consumer leases.
  TargetScratch(TargetScratch&&) = delete;
  /// Prevents relocating in-flight target storage through move assignment.
  TargetScratch& operator=(TargetScratch&&) = delete;
  /// Ensures static device tensors and sizes the host offset and count arrays for a uniform batch.
  void ensure_batch(size_t batch_size, int height, int width, int target_device_id);
  /// Grows or recreates consecutive target indices on the active CUDA device as needed.
  void ensure_instance_capacity(int64_t instances);
  /// Records mask geometry and word stride while leaving allocation to staging acquisition.
  void ensure_packed_mask_capacity(int64_t instances, int height, int width);
  /// Configures a high-priority copy stream and events, retiring previous device resources on
  /// replacement.
  void ensure_copy_resources(int target_device_id);
  /// Borrows one slot after copy setup and waits for its pinned source only when every slot is
  /// busy.
  TargetStagingSlot& acquire_staging_slot(std::size_t batch_size, int64_t instances,
                                          bool include_masks, int height, int width,
                                          int64_t joint_capacity = 0);
  /// Orders device reuse after consumers and uploads metadata plus optional masks or only control
  /// fields for direct projection.
  void upload_staging(const TargetStagingSlot& staging, int64_t instances, bool include_masks,
                      bool direct = false);
  /// Aliases the active device bytes at a host metadata field’s offset with identical type and
  /// shape.
  [[nodiscard]] torch::Tensor device_view(const TargetStagingSlot& staging,
                                          const torch::Tensor& host) const;
  /// Views the requested prefix of device masks as one fixed-stride row per instance.
  [[nodiscard]] torch::Tensor device_masks(int64_t instances) const;
  /// Records pinned source completion on a nonzero stream and releases the active staging
  /// reservation.
  void record_staging_copy_on_stream(std::uintptr_t stream);
  /// Blocks the host until the latest recorded batch transfer completes, if pending.
  void wait_for_pending_copy();
  /// Orders the current Torch stream after the slot or batch transfer and rejects a mismatched
  /// device.
  void handoff_pending_copy_to_current_stream(
      int target_device_id, std::size_t slot = static_cast<std::size_t>(-1)) const;
  /// Records batch transfer completion on a nonzero stream using initialized copy resources.
  void record_pending_copy_on_stream(std::uintptr_t stream);
  /// Chains final readers and records shared tensor use before publishing a retirement event.
  void retire_consumer_on_stream(std::uintptr_t stream);
  /// Finds the slot by box storage alias, checking the current slot first and returning the slot
  /// count on a miss.
  [[nodiscard]] std::size_t consumer_slot(const PreparedTargets& targets) const;
  /// Retires shared readers and marks a slot reusable only if its metadata still aliases the
  /// supplied boxes.
  void retire_consumer_slot_on_stream(std::size_t slot, const torch::Tensor& boxes,
                                      std::uintptr_t stream);

  /// Returns the borrowed CUDA copy stream handle or zero before setup.
  [[nodiscard]] inline std::uintptr_t copy_stream_handle() const noexcept { return copy_stream_; }

private:
  friend struct test_support::TargetScratchTestAccess;
  /// Waits for pinned source completion when all slots are busy and permits failure injection.
  decltype(&cudaEventSynchronize) staging_wait_ = &cudaEventSynchronize;
  /// Settles outstanding transfers and consumers before destroying events and releasing pinned
  /// storage.
  void release_copy_resources();
  /// Selects per-slot device reuse once metadata has been uploaded through the staging ring.
  bool device_slots_used_ = false;
  /// Owns the bounded pool of paired pinned and device target buffers.
  std::vector<TargetStagingSlot> staging_slots_;
  /// Starts the next availability search after the most recently acquired slot.
  std::size_t next_staging_slot_ = 0;
  /// Identifies the slot backing current upload and device views.
  std::size_t active_staging_slot_ = 0;
  /// Prevents a second acquisition before recording the current staging transfer.
  bool staging_slot_acquired_ = false;
  /// Identifies the CUDA device owning the current copy stream and events.
  int copy_stream_device_id_ = -1;
  /// Holds the borrowed high-priority stream used to upload or project targets.
  std::uintptr_t copy_stream_ = 0U;
  /// Fences the latest batch transfer for host waits and stream handoff.
  std::uintptr_t copy_complete_event_ = 0U;
  /// Chains final use of shared tensors across consumer streams.
  std::uintptr_t consumers_retired_event_ = 0U;
  /// Indicates that the batch copy fence has been recorded since the last host wait.
  bool copy_pending_ = false;
  /// Requires prior shared consumers to be ordered before later retirement or resource release.
  bool consumers_pending_ = false;
};

/// Tracks one prepared batch’s stream handoff and final use against a longer-lived scratch owner.
class TargetConsumerLease final {
public:
  /// Records prepared tensors on the current stream and captures their owning slot and box storage.
  TargetConsumerLease(TargetScratch& scratch, const PreparedTargets& targets, int device_id);
  /// Retires remaining readers and terminates if CUDA retirement fails during destruction.
  ~TargetConsumerLease() noexcept;
  /// Restricts responsibility for recording final use to one lease.
  TargetConsumerLease(const TargetConsumerLease&) = delete;
  /// Prevents replacing a live consumer obligation by copying.
  TargetConsumerLease& operator=(const TargetConsumerLease&) = delete;
  /// Orders the current Torch stream after the matching upload at most once before consumption.
  void handoff();
  /// Records final use on the current device stream and releases the lease on success.
  void retire();

private:
  /// Borrows the scratch owner until explicit retirement or destruction.
  TargetScratch* scratch_;
  /// Selects the CUDA device whose current stream consumes these targets.
  int device_id_;
  /// Identifies the retained staging slot even if another batch is prepared first.
  std::size_t slot_;
  /// Keeps the original box storage alive for the alias check at retirement.
  torch::Tensor boxes_;
  /// Suppresses duplicate transfer waits after the first successful handoff.
  bool handed_off_ = false;
};

/// Allocates signed 64-bit height and width pairs in pixels for each image on the requested device.
torch::Tensor make_size_tensor(int64_t batch_size, int64_t image_height, int64_t image_width,
                               const torch::Device& device);
/// Wraps loader-owned CUDA float RGB pixels as a batch-first channel-first tensor without extending
/// their lifetime.
torch::Tensor make_device_batch_tensor(const mmltk::backend::data::Batch& batch, int device_id,
                                       int64_t image_height, int64_t image_width);
/// Requires a valid class index, finite centers from zero through one and finite positive extents
/// no greater than one.
void validate_feature_active_target(int64_t label, std::span<const float, 4> normalized_cxcywh,
                                    int64_t object_classes);
/// Enqueues targets for a named split and positive query count, rejecting missing required masks or
/// inconsistent joints. Hand off the copy before consumption.
PreparedTargets build_targets(const mmltk::backend::data::Batch& batch, int image_height,
                              int image_width, bool include_masks, bool require_masks,
                              int device_id, TargetScratch& scratch, std::string_view split,
                              int64_t resolved_query_count,
                              const TrainingSupervisionConfig& supervision, int64_t object_classes,
                              AugmentationBatchPlan* augmentation_plan = nullptr);
}  // namespace mmltk::backend::models::rfdetr
