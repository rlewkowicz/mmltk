#pragma once
#include <cstdint>
#include <cstddef>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include "training_data_plan.h"
#include <cuda_runtime_api.h>
#include "backend/data/loading/dataset_loader.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/image/device_context.h"
#include <torch/types.h>
#include "backend/models/rfdetr/augmentation/gpu_augment.h"
#include "backend/models/rfdetr/contract/augmentation_config.h"

namespace mmltk::backend::models::rfdetr {
namespace test_support {
/// Allows tests to inspect donor cache state and inject CUDA settlement failures.
struct GpuBatchAugmenterTestAccess;
}  // namespace test_support

/// Plans training augmentation and owns reusable model input and copy-paste resources for one
/// device.
class GpuBatchAugmenter {
public:
  /// Retains the device context and allocates float RGB output for positive batch and pixel
  /// dimensions under a valid configuration.
  GpuBatchAugmenter(const GpuAugmentationConfig& config, std::int64_t batch_capacity, int height,
                    int width, mmltk::frameworks::gpu::DeviceContext context);
  /// Releases settled cache resources and preserves allocations retained after a terminal CUDA
  /// failure.
  ~GpuBatchAugmenter();
  /// Forbids sharing ownership of the executor and its pending stream work by copying.
  GpuBatchAugmenter(const GpuBatchAugmenter&) = delete;
  /// Prevents replacing the active augmentation resources by copy assignment.
  GpuBatchAugmenter& operator=(const GpuBatchAugmenter&) = delete;
  /// Requires a finished batch, drains the cache and invalidates any prepared plan before applying
  /// new settings.
  void reconfigure(const GpuAugmentationConfig& config);
  /// Plans and submits a batch into reusable normalized output. Finish the batch before planning
  /// another.
  [[nodiscard]] torch::Tensor run(const mmltk::backend::data::Batch& batch, std::uint64_t seed,
                                  int epoch, int rank, std::uint64_t sequence,
                                  const mmltk::backend::data::DatasetLoader* source = nullptr,
                                  std::span<const TrainingDonorDescriptor> donors = {});
  /// Plans from image identities and optional aligned donors without reading pixels, accepting
  /// annotation-only batches.
  void prepare(const mmltk::backend::data::Batch&, std::uint64_t seed, int epoch, int rank,
               std::uint64_t sequence, const mmltk::backend::data::DatasetLoader* source = nullptr,
               std::span<const TrainingDonorDescriptor> donors = {});
  /// Consumes the matching prepared plan on the current Torch stream and returns the active prefix
  /// of reusable output.
  [[nodiscard]] torch::Tensor run_prepared(
      const mmltk::backend::data::Batch&,
      const mmltk::backend::data::DatasetLoader* source = nullptr,
      std::span<const TrainingDonorDescriptor> donors = {});

  /// Borrows the mutable target projection plan. Finish reading donor support before batch
  /// completion can replace it.
  [[nodiscard]] inline AugmentationBatchPlan& batch_plan() {
    RequireActive();
    return batch_plan_;
  }

  /// Orders the donor cache stream after image reads for active copy-paste batches or returns the
  /// current Torch stream.
  [[nodiscard]] cudaStream_t prepare_batch_consumer();
  /// Closes the submitted batch and returns the stream covering any original-image reads needed to
  /// refresh the prepared cache.
  [[nodiscard]] cudaStream_t finish_batch(const mmltk::backend::data::Batch& batch);

  /// Reports whether augmentation is active under the current settings and rejects retired
  /// resources.
  [[nodiscard]] inline bool enabled() const {
    RequireActive();
    return executor_->enabled();
  }

  /// Reports whether configured operations can alter target geometry and rejects retired resources.
  [[nodiscard]] inline bool transforms_geometry() const {
    RequireActive();
    return executor_->transforms_geometry();
  }

private:
  /// Throws once shared CUDA retirement has closed admission or execution resources are
  /// unavailable.
  void RequireActive() const;
  /// Transfers unsettled resources to terminal custody and releases the executor to preserve its
  /// pending allocations separately.
  void Retire(cudaError_t) noexcept;
  /// Retires resources before reporting a failed CUDA synchronization or ordering operation.
  void CheckSettlement(cudaError_t, const char*);
  /// Waits for pending DMA reads before pinned donor upload storage can be reused.
  void SettleUpload(const char*);
  /// Drains the transfer stream and clears its readiness and staging flags only on success.
  [[nodiscard]] cudaError_t SettleCache() noexcept;
  /// Provides the asynchronous copy operation used to upload cache metadata and support.
  cudaError_t (*copy_)(void*, const void*, std::size_t, cudaMemcpyKind,
                       cudaStream_t) = &cudaMemcpyAsync;
  /// Waits for a pinned staging completion event and allows injection of synchronization errors.
  decltype(&cudaEventSynchronize) event_wait_ = &cudaEventSynchronize;
  /// Drains the cache stream through a replaceable CUDA synchronization function.
  decltype(&cudaStreamSynchronize) stream_wait_ = &cudaStreamSynchronize;
  friend struct test_support::GpuBatchAugmenterTestAccess;
  /// Updates only changed selected donors after prior reads and invalidates partial cache
  /// publication on failure.
  void materialize_donors(const mmltk::backend::data::DatasetLoader&,
                          std::span<const TrainingDonorDescriptor>);
  /// Allocates missing donor support, staging and synchronization resources under the owning device
  /// guard.
  void ensure_copy_paste_resources();
  /// Shares custody of the output and any retained input storage while borrowing batch indices and
  /// the range reader.
  [[nodiscard]] GpuAugmentationBatchView batch_view(const mmltk::backend::data::Batch&) const;
  /// Settles outstanding transfers before destroying cache events and stream, returning the first
  /// CUDA failure.
  [[nodiscard]] cudaError_t release_copy_paste_resources() noexcept;
  /// Retains active augmentation settings for planning and batch diagnostics.
  GpuAugmentationConfig config_;

  /// Groups the context, tensors and CUDA handles that must survive unsettled asynchronous
  /// operations.
  struct Resources final {
    /// Takes ownership of the context used for lane binding and device allocation.
    explicit Resources(mmltk::frameworks::gpu::DeviceContext value) : context(std::move(value)) {}

    /// Keeps the selected CUDA context alive for cache and output storage.
    mmltk::frameworks::gpu::DeviceContext context;
    /// Stores reusable float RGB images in batch, channel, height and width order.
    torch::Tensor output_;
    /// Caches unmodified device pixels when donors come from earlier local batches.
    torch::Tensor donor_images_;
    /// Stores packed device support with one fixed word stride per donor.
    torch::Tensor donor_masks_;
    /// Stages packed donor masks in pinned host memory for asynchronous upload.
    torch::Tensor donor_masks_cpu_;
    /// Stages four source box coordinates per donor in pinned host memory.
    torch::Tensor donor_boxes_cpu_;
    /// Stores source boxes on the GPU for donors that use rectangular support.
    torch::Tensor donor_boxes_gpu_;
    /// Stages the per-image replacement map with negative entries for unchanged slots.
    torch::Tensor replacement_indices_cpu_;
    /// Supplies the uploaded replacement map to the device cache update.
    torch::Tensor replacement_indices_gpu_;
    /// Orders donor transfers and cache writes on a low-priority nonblocking stream.
    cudaStream_t cache_stream_ = nullptr;
    /// Marks the last augmentation read before cache replacement may begin.
    cudaEvent_t image_read_complete_ = nullptr;
    /// Signals that published cache writes are visible to the next augmentation stream.
    cudaEvent_t cache_ready_ = nullptr;
    /// Marks completion of device reads from reusable pinned staging tensors.
    cudaEvent_t cache_upload_complete_ = nullptr;
  };

  /// Shares terminal failure handling and admission state with the augmentation executor.
  mmltk::frameworks::gpu::TerminalCudaRetirementOwner retirement_{3U};
  /// Reserves a retirement slot for the context, tensors and stream handles before submission.
  mmltk::frameworks::gpu::TerminalCudaRetirementLease resources_retirement_{
    mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement_)};
  /// Shares the active resource bundle with submitted work until settlement or terminal retirement.
  std::shared_ptr<Resources> resources_;
  /// Retains per-image transforms and donor bindings for the target builder and cache publication.
  AugmentationBatchPlan batch_plan_;
  /// Tracks the class, support type and source identity currently available in each cache slot.
  std::vector<GpuAugmentationDonor> donor_metadata_;
  /// Holds metadata for aligned logical donors before any device transfer.
  std::vector<GpuAugmentationDonor> planned_donor_metadata_;
  /// Identifies the last logical donor uploaded to each slot to avoid repeated transfers.
  std::vector<TrainingDonorDescriptor> materialized_donors_;
  /// Keeps resolved source annotations available for planning and deferred donor publication.
  std::vector<TrainingDonorAnnotations> planned_sources_;
  /// Copies explicit draw keys to reject a different batch at submission.
  std::vector<std::uint64_t> planned_keys_;
  /// Copies the supplied donor sequence for exact matching at execution.
  std::vector<TrainingDonorDescriptor> planned_donors_;
  /// Borrows the expected loader through execution or holds null for local cache selection.
  const mmltk::backend::data::DatasetLoader* planned_source_ = nullptr;
  /// Identifies the prepared microbatch independently of its per-image draw keys.
  std::uint64_t planned_microbatch_key_ = 0;
  /// Permits execution only after successful planning and until the matching submission starts.
  bool plan_prepared_ = false;
  /// Alternates between two executor staging slots after successful launches.
  std::size_t next_staging_slot_ = 0;
  /// Selects aligned loader donors instead of replacing cached images from the local batch.
  bool logical_donors_ = false;
  /// Owns run-length support referenced by locally cached donor plans.
  std::vector<std::vector<mmltk::backend::data::RLEPair>> donor_support_;
  /// Owns source joint records for each available donor slot.
  std::vector<std::vector<mmltk::backend::data::PackedKeypoint>> donor_joints_;
  /// Owns device augmentation planning and launches under the shared retirement policy.
  std::unique_ptr<GpuAugmentationExecutor> executor_;
  /// Blocks reuse of pinned upload tensors until their completion event settles.
  bool cache_upload_pending_ = false;
  /// Bounds active images, donor slots and output rows allocated at construction.
  std::int64_t batch_capacity_ = 0;
  /// Counts active rows in the most recently submitted output view.
  std::int64_t current_batch_size_ = 0;
  /// Identifies the planned batch sequence for launch diagnostics.
  std::uint64_t current_sequence_ = 0;
  /// Records the epoch associated with the current plan.
  int current_epoch_ = 0;
  /// Records the training rank associated with the current plan.
  int current_rank_ = 0;
  /// Fixes the source and output height in pixels.
  int height_ = 0;
  /// Fixes the source and output width in pixels.
  int width_ = 0;
  /// Selects the CUDA device retained by the resource bundle.
  int device_id_ = -1;
  /// Specifies the number of 64-bit support words allocated per donor.
  unsigned mask_words_ = 0;
  /// Requires the next augmentation stream to wait for cache publication.
  bool cache_ready_pending_ = false;
  /// Requires batch completion before another plan or configuration change.
  bool batch_run_pending_ = false;
  /// Confirms that the cache stream has been ordered after the current image reads.
  bool cache_consumer_prepared_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
