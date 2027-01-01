#pragma once
#include <stop_token>
#include <cuda_runtime.h>
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include "augmentation_plan.h"
#include "gpu_augment_cuda.h"
#include "gpu_augment_types.h"
#include "backend/models/rfdetr/contract/augmentation_config.h"

namespace mmltk::backend::data {
class CompiledSourceReader;
}

namespace mmltk::backend::models::rfdetr {
/// Provides controlled fixture access to augmentation executor internals.
namespace test_support {
/// Allows fixtures to substitute CUDA synchronization operations for failure-path checks.
struct GpuAugmentationTestAccess;
}  // namespace test_support
/// Selects the device layout supplied to the augmentation executor.
enum class GpuAugmentationInputFormat : std::uint8_t {
  /// Reads three unit-range float planes in RGB order.
  PlanarFloat32,
  /// Reads four interleaved bytes per pixel and discards alpha during conversion.
  Rgba8,
};

/// Borrows image identities, device buffers and optional compiled ranges for one logical batch.
struct GpuAugmentationBatchView {
  /// Contiguous device source when slots or a compiled reader do not supply images.
  const void* input = nullptr;
  /// Writable planar RGB float device batch retained through stream completion.
  float* output = nullptr;
  /// Host sample indices in logical order, defining the active batch size.
  std::span<const std::uint32_t> image_indices;
  /// Image rows in pixels, required to match the executor.
  int height = 0;
  /// Image columns in pixels, required to match the executor.
  int width = 0;
  /// Specifies whether a conversion pass is needed before effects.
  GpuAugmentationInputFormat input_format = GpuAugmentationInputFormat::PlanarFloat32;
  /// Requests standardized training pixels or unit-range preview colors.
  GpuAugmentationOutputDomain output_domain = GpuAugmentationOutputDomain::ModelNormalized;
  /// Optional host list of one nonnull planar device pointer per image in row order.
  std::span<const float* const> input_slots{};
  /// Exact source owner retained during device consumption and required for perceptual reduction.
  std::shared_ptr<const void> input_custody{};
  /// Exact output owner retained through remapping and required for perceptual reduction.
  std::shared_ptr<const void> output_custody{};
  /// Logical source bytes per pointer slot or across the contiguous batch.
  std::size_t input_capacity_bytes = 0;
  /// Logical bytes available for all planar float outputs.
  std::size_t output_capacity_bytes = 0;
  /// Borrows a compiled reader for source images and any selected donors, taking precedence over
  /// the donor reader.
  data::CompiledSourceReader* ranges{};
  /// Cancellation request forwarded to compiled image range acquisition.
  std::stop_token stop{};
};
/// Determines how source rows choose among donor metadata.
enum class GpuAugmentationDonorSelection : std::uint8_t {
  /// Pairs each active image with the candidate at its own row.
  Aligned,
  /// Searches a full-capacity donor catalog circularly from a keyed starting slot.
  Cached,
};

/// Supplies device images and coverage data corresponding to the prepared donor catalog.
struct GpuAugmentationDonorBatchView {
  /// Contiguous device batch of planar RGB floats in donor slot order.
  const float* images = nullptr;
  /// Device mask bits packed into 64-bit words for masked candidates.
  const std::int64_t* masks = nullptr;
  /// Device table of four normalized XYXY floats per box candidate.
  const float* boxes = nullptr;
  /// Positive stride in 64-bit words between masks when mask pasting is active.
  std::int64_t mask_words = 0;
  /// Addressing policy that must match the prepared metadata.
  GpuAugmentationDonorSelection selection = GpuAugmentationDonorSelection::Aligned;
  /// Optional host list of device image pointers corresponding to metadata slots.
  std::span<const float* const> image_slots{};
  /// Exact donor image owner retained for device use and required for perceptual reduction.
  std::shared_ptr<const void> image_custody;
  /// Available bytes per donor pointer or across contiguous donor images.
  std::size_t image_capacity_bytes = 0;
  /// Borrows the reader for selected donor images when the batch does not supply its own reader.
  data::CompiledSourceReader* ranges{};
};

/// Owns plans and reusable CUDA workspaces while callers supply the context, stream and pixel
/// buffers.
class GpuAugmentationExecutor final {
public:
  /// Requires valid settings, positive bounded dimensions and capacity, the exact current CUDA
  /// context and a longer-lived retirement authority.
  GpuAugmentationExecutor(const GpuAugmentationConfig& config, std::size_t batch_capacity,
                          int height, int width, mmltk::frameworks::gpu::DeviceContext context,
                          mmltk::frameworks::gpu::TerminalCudaRetirementAuthority& retirement);
  /// Settles work under the retained context or transfers unsettled resources to terminal custody.
  ~GpuAugmentationExecutor();
  /// Disallows sharing executor event and plan ownership by copying.
  GpuAugmentationExecutor(const GpuAugmentationExecutor&) = delete;
  /// Prevents replacement of the executor through copy assignment.
  GpuAugmentationExecutor& operator=(const GpuAugmentationExecutor&) = delete;
  /// Keeps prepared plans and event ownership attached to one executor.
  GpuAugmentationExecutor(GpuAugmentationExecutor&&) = delete;
  /// Forbids transferring active staging state by move assignment.
  GpuAugmentationExecutor& operator=(GpuAugmentationExecutor&&) = delete;
  /// Waits for execution and downscaling before releasing retained batch owners, retiring the
  /// executor on settlement failure.
  void Finish();
  /// Invalidates pending preparation and settles work before applying changed, validated effect
  /// settings.
  void Reconfigure(const GpuAugmentationConfig& config);
  /// Prepares one key per image and enqueues the batch, returning a borrowed plan valid until the
  /// next preparation.
  [[nodiscard]] const AugmentationBatchPlan& Run(const GpuAugmentationBatchView& batch,
                                                 std::span<const std::uint64_t> image_keys,
                                                 std::span<const GpuAugmentationDonor> donors,
                                                 const GpuAugmentationDonorBatchView& donor_batch,
                                                 cudaStream_t stream,
                                                 std::size_t staging_slot = 0U);
  /// Derives training keys and enqueues the batch, returning a borrowed plan valid until the next
  /// preparation.
  [[nodiscard]] const AugmentationBatchPlan& RunTraining(
      const GpuAugmentationBatchView& batch, std::uint64_t seed, int epoch, int rank,
      std::uint64_t sequence, std::span<const GpuAugmentationDonor> donors,
      const GpuAugmentationDonorBatchView& donor_batch, cudaStream_t stream,
      std::size_t staging_slot = 0U);
  /// Plans from identities, dimensions and one key per image in slot zero or one. Supply selected
  /// pixels to one subsequent prepared launch. The prepared launch consumes the plan without taking
  /// additional random draws.
  [[nodiscard]] const AugmentationBatchPlan& Prepare(const GpuAugmentationBatchView& batch,
                                                     std::span<const std::uint64_t> image_keys,
                                                     std::span<const GpuAugmentationDonor> donors,
                                                     GpuAugmentationDonorSelection selection,
                                                     std::size_t staging_slot);
  /// Plans without pixels from training coordinates, requiring aligned active-row or full cached
  /// metadata when pasting is enabled.
  [[nodiscard]] const AugmentationBatchPlan& PrepareTraining(
      const GpuAugmentationBatchView& batch, std::uint64_t seed, int epoch, int rank,
      std::uint64_t sequence, std::span<const GpuAugmentationDonor> donors,
      GpuAugmentationDonorSelection selection, std::size_t staging_slot);
  /// Consumes one prepared plan with matching dimensions, identities and donor selection. Keep all
  /// borrowed device buffers alive through completion on the supplied or default stream.
  void RunPrepared(const GpuAugmentationBatchView& batch,
                   const GpuAugmentationDonorBatchView& donors, cudaStream_t stream);
  /// Borrows the executor's latest geometry and erasure decisions until another preparation
  /// replaces them.
  [[nodiscard]] const AugmentationBatchPlan& plan() const;
  /// Returns host-only JSON for an active image and its run's staging slot before reconfiguration
  /// or another run. Inspect the slot after the run returns. No device read is required.
  [[nodiscard]] std::string prepared_image_diagnostic(std::size_t image,
                                                      std::size_t staging_slot) const;
  /// Reports whether the master augmentation switch is active.
  [[nodiscard]] bool enabled() const;
  /// Reports whether configured geometry or resize probabilities can change target coordinates.
  [[nodiscard]] bool transforms_geometry() const;
  /// Reports whether donor selection and pasting are enabled.
  [[nodiscard]] bool copy_paste_enabled() const;
  /// Reports whether the executor uses the inverse sampling kernel.
  [[nodiscard]] bool remaps_pixels() const;
  /// Maximum logical image count accepted by a preparation.
  [[nodiscard]] std::size_t batch_capacity() const;
  /// Combined reserved device and pinned staging bytes reported by the executor.
  [[nodiscard]] std::size_t workspace_capacity_bytes() const;
  /// Reserved launch, conversion and prepared image buffers on the device in bytes.
  [[nodiscard]] std::size_t device_capacity_bytes() const;
  /// Page-locked bytes reserved for keys, parameters, pointers and prepared views.
  [[nodiscard]] std::size_t pinned_capacity_bytes() const;

private:
  /// Checks shape, key and donor counts and slot bounds, waits for staging reuse and publishes one
  /// plan.
  [[nodiscard]] const AugmentationBatchPlan& PrepareImpl(
      const GpuAugmentationBatchView& batch, std::span<const std::uint64_t> image_keys,
      std::span<const GpuAugmentationDonor> donors, GpuAugmentationDonorSelection selection,
      std::size_t staging_slot, bool explicit_keys, std::uint64_t seed, int epoch, int rank,
      std::uint64_t sequence);
  /// Throws when terminal custody or closed admission prevents further executor use.
  void RequireActive() const;
  /// Transfers shared implementation state and failure status to the reserved retirement lease.
  void Retire(cudaError_t) noexcept;
  /// Waits only for pending events, retiring before propagating a failed wait.
  void CompletePending(bool&, cudaEvent_t, const char*);
  /// CUDA recording operation used to fence host staging reuse.
  decltype(&cudaEventRecord) staging_record_ = &cudaEventRecord;
  /// Synchronization operation used to settle recorded events.
  decltype(&cudaEventSynchronize) event_wait_ = &cudaEventSynchronize;
  /// Stream settlement operation used after a failed submission.
  decltype(&cudaStreamSynchronize) stream_wait_ = &cudaStreamSynchronize;
  friend struct test_support::GpuAugmentationTestAccess;
  struct Impl;
  /// Owns executor state until normal release or transfer to terminal custody.
  std::shared_ptr<Impl> impl_;
  /// Reserved destination for resources whose CUDA completion cannot be established.
  mmltk::frameworks::gpu::TerminalCudaRetirementLease retirement_;
};
}  // namespace mmltk::backend::models::rfdetr
