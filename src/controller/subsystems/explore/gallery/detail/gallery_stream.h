#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <cuda_runtime_api.h>
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/imaging/explore/detail/explore_render_cuda_abi.h"
#include "common/concurrency/worker_pool.h"
#include "controller/subsystems/explore/explore_render_facts.h"
#include "controller/subsystems/explore/explore_algorithm.h"
#include "gallery_thumbnail_cache.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/runtime/system_image_model.h"

namespace mmltk::frameworks::gpu {
class DeviceContext;
class ImageStream;
}  // namespace mmltk::frameworks::gpu

namespace mmltk::controller {
struct ExploreNativeConfiguration;
struct VisualDocument;
}  // namespace mmltk::controller

namespace mmltk::controller::explore_detail {
/// Allows gallery fixtures to exercise checked stream settlement boundaries.
struct GalleryStreamTestAccess;

/// Retains logical image meaning and cache mappings for one browsing product.
struct GalleryProductState final {
  /// Pins compiled storage and the backing of borrowed augmentation donor indices.
  std::shared_ptr<const mmltk::backend::data::CompiledDataset> store;
  /// Records the grid used for visible and neighboring image placement.
  ExploreViewport viewport{};
  /// Maps logical viewport rows to the physical output allocation.
  ExploreAtlasLayout atlas{};
  /// Freezes rendering settings and the product's demand generation.
  ExploreRenderPlan plan{};
  /// Shares projected editable geometry for a detail selection.
  std::shared_ptr<const VisualDocument> document;
  /// Retains the selected image's descriptors for repeated detail drawing.
  std::shared_ptr<const GalleryTileMeaning> detail_meaning;
  /// Preserves detail raster geometry for semantic refreshes.
  mmltk::backend::imaging::explore::detail::ExploreRenderDetailViewAbi detail_view{};
  /// Lists physical image slots in logical viewport order.
  std::vector<std::uint32_t> visible_indices;
  /// Includes neighboring entries admitted for prefetch and reuse.
  std::vector<std::uint32_t> window_indices;
  /// Offsets window indices into the complete filtered order.
  std::size_t window_first = 0U;
  /// Identifies the originating order slice for exact reuse comparisons.
  const std::uint32_t* source_window = nullptr;
  /// Maps ordered images to retained clean and semantic thumbnail banks.
  GalleryThumbnailCache cache;
  /// Borrows eligible donor slots through the lifetime of the retained dataset owner.
  std::span<const std::uint32_t> annotated_indices;
  /// Stores projected category descriptors with current overlay visibility.
  std::vector<mmltk::backend::imaging::explore::detail::ExploreRenderClassDescriptorAbi>
      active_classes;
  /// Orders relative window positions for visible work and directional prefetch.
  std::vector<std::uint32_t> priority_slots;
  /// Marks cards with installed pixels in logical viewport order.
  std::vector<bool> completed_slots;
  /// Counts visible tiles placed so far in this product.
  std::size_t cumulative_tiles = 0U;
  /// Accumulates restored card hits until the next reuse report.
  std::size_t reused_tiles = 0U;
  /// Selects the physical cache allocation set used by this product.
  std::size_t cache_active = 0U;
  /// Retains per-card annotations for label generation across progressive batches.
  std::vector<std::shared_ptr<const GalleryTileMeaning>> tile_meanings;

  /// Distinguishes a visible atlas destination from a neighboring cache position.
  struct Destination final {
    /// Identifies a visible card offset or physical cache slot.
    std::uint32_t slot;
    /// Selects placement in the visible grid when true.
    bool visible;

    /// Returns a cache pixel row for prefetch work and empty for visible cards.
    [[nodiscard]] std::optional<std::uint32_t> PrefetchRow(const GalleryThumbnailCache& cache,
                                                           std::uint8_t bank) const noexcept {
      if (visible)
        return std::nullopt;
      return static_cast<std::uint32_t>(cache.PhysicalRow(slot, bank));
    }
  };

  /// Maps a position inside the admitted demand window to a visible card or physical cache slot.
  [[nodiscard]] Destination DestinationFor(std::size_t position) const noexcept {
    const auto first = viewport.FirstPosition();
    if (position >= first && position - first < visible_indices.size())
      return {static_cast<std::uint32_t>(position - first), true};
    return {static_cast<std::uint32_t>(cache.Slot(position)), false};
  }

  /// Builds thumbnail pixel identity from source, augmentation settings and card dimensions.
  [[nodiscard]] static GalleryThumbnailCache::Identity CacheIdentity(
      const mmltk::backend::data::CompiledDataset* source, const ExploreRenderPlan& requested,
      const ExploreViewport& placement) {
    return {.incarnation = source,
            .dataset = requested.dataset_identity,
            .seed = requested.augmentation.seed,
            .augmentation = requested.augmentation_config,
            .extent = explore_atlas_card_extent(placement),
            .augmented = requested.augmentation.enabled};
  }

  /// Sums reserved entry counts across reusable product containers.
  [[nodiscard]] std::size_t Capacity() const noexcept;
  /// Measures retained vector storage in bytes with cache metadata accounted separately.
  [[nodiscard]] std::size_t MetadataBytes() const noexcept;
  /// Counts logical records and retained references for lifetime observations.
  [[nodiscard]] std::size_t Size() const noexcept;
  /// Drops product references and resets logical contents while preserving reusable capacity.
  void Clear() noexcept;
  /// Reserves containers for another product's logical sizes before publication.
  void ReserveFor(const GalleryProductState&);
};

/// Owns progressive image work and separate committed and staged browsing products. Prepare
/// publication before beginning or rendering detail. The shared dataset must retain the annotated
/// index behind its span.
class GalleryStream final {
public:
  /// Creates the physical gallery owner with worker count, execution placement and pixel height
  /// limit.
  GalleryStream(std::size_t nproc, const mmltk::frameworks::gpu::DeviceExecution&,
                const ExploreNativeConfiguration&, std::uint32_t maximum_height);
  /// Stops ingress and retains terminal custody if checked release cannot finish.
  ~GalleryStream();
  /// Retains the selected device context and shared image stream for physical work.
  void BindExecutionContext(const mmltk::frameworks::gpu::DeviceContext&,
                            std::shared_ptr<mmltk::frameworks::gpu::ImageStream>);
  /// Borrows the compiled reader worker pool for dataset and ordering tasks.
  [[nodiscard]] mmltk::common::concurrency::WorkerPool& workers();
  /// Supplies the callback awakened by gallery input readiness.
  void SetReadySink(ExploreAlgorithm::GalleryReadySink);
  /// Installs the construction-time demand check retained through native retirement.
  void SetCurrentDemand(ExploreDemandCheck);
  /// Reports retained host, device and pinned capacities including cache and augmentation
  /// accounting.
  [[nodiscard]] ExploreStorageFootprint StorageFootprint() const;
  /// Classifies required rendering by comparing the requested mode with retained products.
  [[nodiscard]] ExploreOutputChange OutputChange(const ExploreRenderPlan&,
                                                 std::span<const std::uint32_t>,
                                                 const mmltk::backend::data::CompiledDataset*,
                                                 std::span<const std::uint32_t>) const;
  /// Invalidates local demand and cancels new image reads during teardown.
  void StopIngress() noexcept;
  /// Begins a prepared gallery publication. Keep the donor-index span backed by the shared dataset
  /// owner through all physical reads.
  [[nodiscard]] ExploreGalleryPublication Begin(
      const ExploreRenderPlan&, std::span<const std::uint32_t>, std::span<const std::uint32_t>,
      std::size_t, std::shared_ptr<const mmltk::backend::data::CompiledDataset>,
      std::span<const std::uint32_t>,
      std::span<const mmltk::backend::imaging::explore::detail::ExploreRenderClassDescriptorAbi>,
      mmltk::frameworks::gpu::ImagePlaneView,
      // CLEANUP-IGNORE: The public facade mirrors this declaration tail at its one private pimpl boundary.
      mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t);
  /// Advances read and transfer completions and propagates current generation failures.
  [[nodiscard]] ExploreGalleryPublication Advance();
  /// Checks for completed visible input ready for the next drawing batch.
  [[nodiscard]] bool HasReadyTiles() const;
  /// Invalidates atlas knowledge before reusing its allocation for a detail image.
  void PrepareDetailOutput(mmltk::frameworks::gpu::ImageAllocation) noexcept;
  /// Begins staged publication for initialization, semantic refresh or exact reuse.
  void PrepareOutputPublication(ExploreOutputChange, ExploreMode = ExploreMode::Gallery);
  /// Installs prepared image meaning and releases rollback references after settlement.
  void CommitOutputPublication() noexcept;
  /// Borrows damage coverage for finalizing the observed output workspace.
  [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceCoverage WorkspaceCoverage(
      const mmltk::frameworks::gpu::ImageWorkspaceObservation&);
  // CLEANUP-IGNORE: The public gallery API and its private implementation declare one boundary, not duplicated execution.
  /// Returns false when safe restoration of the previous publication cannot be established.
  [[nodiscard]] bool RollbackOutputPublication() noexcept;
  /// Submits available tiles to clean and semantic targets on the supplied stream.
  [[nodiscard]] ExploreGalleryPublication PublishTiles(mmltk::frameworks::gpu::ImagePlaneView,
                                                       mmltk::frameworks::gpu::ImagePlaneView,
                                                       std::uintptr_t);
  /// Requires prepared publication and retains donor backing while rendering the selected image.
  void RenderDetail(
      const ExploreRenderPlan&, std::shared_ptr<const mmltk::backend::data::CompiledDataset>,
      std::span<const std::uint32_t>,
      std::span<const mmltk::backend::imaging::explore::detail::ExploreRenderClassDescriptorAbi>,
      mmltk::frameworks::gpu::ImagePlaneView, mmltk::frameworks::gpu::ImagePlaneView,
      std::uintptr_t);
  /// Suspends GPU consumers and cancels and synchronizes remaining physical reads.
  void Quiesce();
  /// Settles rendering and transfer consumers while keeping useful input available for reuse.
  void Suspend();
  /// Shares the visual document associated with the current logical product.
  [[nodiscard]] std::shared_ptr<const VisualDocument> Document() const;
  /// Returns labels only for gallery mode and rejects aggregate annotation counts beyond the
  /// visible-item budget.
  [[nodiscard]] std::vector<ExploreLabel> Labels() const;
  /// Drops logical products after quiescence while leaving reusable physical buffers allocated.
  void ClearLogicalState();
  /// Quiesces and releases checked resources after the runtime establishes completion.
  [[nodiscard]] mmltk::frameworks::gpu::SystemImageModel::Release
  ReleaseAfterRuntimeSettlement() noexcept;
  /// Requires settled runtime and lanes before releasing staging, probes and cache buffers.
  [[nodiscard]] mmltk::frameworks::gpu::SystemImageModel::Release ResetBuffersChecked() noexcept;

private:
  class Impl;
  /// Returns the live physical owner and rejects terminal or missing custody.
  [[nodiscard]] Impl& Active() const;
  /// Installs the stream synchronization operation used for checked settlement.
  void SetStreamSettlement(decltype(&cudaStreamSynchronize));
  friend struct GalleryStreamTestAccess;
  /// Retains physical resources when CUDA completion can no longer be established.
  mmltk::frameworks::gpu::TerminalCudaRetirementOwner terminal_{3U};
  /// Reserves terminal retention before constructing the physical gallery owner.
  mmltk::frameworks::gpu::TerminalCudaRetirementLease lease_{
    mmltk::frameworks::gpu::ReserveTerminalCudaLease(terminal_)};
  /// Keeps the execution state shareable with terminal retirement on synchronization failure.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::explore_detail
