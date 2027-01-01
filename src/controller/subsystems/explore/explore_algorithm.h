#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string_view>
#include <utility>
#include <vector>
#include "explore_render_facts.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/imaging/explore/compiled_explore_export.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/models/rfdetr/contract/augmentation_config.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/runtime/system_image_model.h"

namespace mmltk::controller {
struct VisualDocument;
/// Determines which direction receives priority when anticipating gallery reads.
enum class ExploreScrollDirection : std::uint8_t {
  /// Favors rows after the visible portion of the order.
  Forward,
  /// Favors rows preceding the current viewport.
  Backward
};

/// Freezes all demand, selection and display inputs for one Explore render.
struct ExploreRenderPlan final {
  /// Specifies the gallery row window and output resolution in pixels.
  ExploreViewport viewport{};
  /// Supplies the preferred direction for scheduling nearby thumbnail work.
  ExploreScrollDirection scroll_direction = ExploreScrollDirection::Forward;
  /// Controls class visibility and the rendering of annotation layers.
  ExploreOverlay overlay{};
  /// Chooses gallery publication or detail rendering for a selected image.
  ExploreMode mode = ExploreMode::Gallery;
  /// Identifies the compiled slot required for detail mode.
  std::optional<std::uint32_t> selected_image{};
  /// Carries the GPU transformation policy installed for augmentation preview.
  mmltk::backend::models::rfdetr::GpuAugmentationConfig augmentation_config{};
  /// Selects whether to transform images and which random seed to use.
  ExploreAugmentationPreview augmentation{};
  /// Provides display preferences for the selected detail image.
  ExploreDetailView detail{};
  /// Distinguishes images belonging to different compiled datasets.
  std::uint64_t dataset_identity = 0U;
  /// Associates this rendering with a supersedable demand request.
  std::uint64_t generation = 0U;
  /// Tracks native class, box and mask changes independently of demand and presentation-only
  /// settings.
  std::uint64_t semantic_identity = 0U;
};

/// Stages an ordered dataset selection independently of the committed browsing order.
struct ExploreOrderCandidate final {
  /// Shares dataset and ordered index storage with consumers such as export.
  backend::imaging::explore::CompiledExploreSelection selection{};
  /// Summarizes matching population and shuffle seed for this proposal.
  ExploreOrderFacts order{};
  /// Identifies the prepared order required for acceptance.
  std::uint64_t generation = 0U;
};

/// Reports atlas placement and progressive tile availability for one demand.
struct ExploreGalleryPublication final {
  /// Associates tile progress with the originating render request.
  std::uint64_t generation = 0U;
  /// Maps visible dataset rows onto physical atlas positions.
  ExploreAtlasLayout layout{};
  /// Marks individual slots whose pixels are ready for display.
  std::vector<bool> ready_slots{};
  /// Counts tiles completed so far for this publication.
  std::size_t cumulative_tiles = 0U;
  /// Counts tiles supplied by existing rendered content.
  std::size_t reused_tiles = 0U;
  /// Reports the number of requested tiles still outstanding.
  std::size_t remaining_tiles = 0U;
  /// Measures active pinned host storage in bytes.
  std::size_t active_pinned_bytes = 0U;
  /// Counts obsolete results discarded during gallery progress.
  std::size_t stale_discarded = 0U;
};

/// Publishes the latest generation and interrupts waits for superseded demand.
class ExploreDemand final {
public:
  /// Starts tracking the supplied generation with a fresh cancellation source.
  explicit ExploreDemand(std::uint64_t initial) : generation(initial) {}

  /// Replaces the stop source whenever the generation changes and interrupts old capacity and disk
  /// waits after unlocking.
  void publish(std::uint64_t next) {
    std::stop_source previous{std::nostopstate};
    {
      std::lock_guard lock(mutex_);
      if (generation.load(std::memory_order_relaxed) == next)
        return;
      previous = std::exchange(active_, std::stop_source{});
      generation.store(next, std::memory_order_release);
    }
    // Only source-capacity wakes and the disk event descriptor subscribe.
    previous.request_stop();
  }

  /// Returns a cancellation token already stopped if the expected generation is stale.
  [[nodiscard]] std::stop_token token(std::uint64_t expected) const {
    std::lock_guard lock(mutex_);
    if (generation.load(std::memory_order_acquire) == expected)
      return active_.get_token();
    std::stop_source stale;
    stale.request_stop();
    return stale.get_token();
  }

  /// Provides lock-free observation of current demand to asynchronous workers.
  std::atomic<std::uint64_t> generation;

private:
  /// Serializes token acquisition with cancellation source replacement.
  mutable std::mutex mutex_;
  /// Signals subscribers waiting on behalf of the current generation.
  std::stop_source active_;
};

/// Shares demand observation without extending controller lifetime.
class ExploreDemandCheck final {
public:
  /// Creates an unrestricted check that accepts every generation.
  ExploreDemandCheck() noexcept = default;

  /// Retains only the supplied demand state for subsequent checks.
  explicit ExploreDemandCheck(std::shared_ptr<const ExploreDemand> generation) noexcept
      : generation_(std::move(generation)) {}

  /// Accepts the requested generation when current or when checking is disabled.
  [[nodiscard]] bool operator()(std::uint64_t generation) const noexcept {
    return !generation_ || generation_->generation.load(std::memory_order_acquire) == generation;
  }

  /// Borrows the shared atomic counter or returns null for unrestricted demand.
  [[nodiscard]] const std::atomic<std::uint64_t>* generation() const noexcept {
    return generation_ ? &generation_->generation : nullptr;
  }

  /// Observes supersession for the expected generation or returns an inert token.
  [[nodiscard]] std::stop_token token(std::uint64_t expected) const {
    return generation_ ? generation_->token(expected) : std::stop_token{};
  }

private:
  /// Keeps the demand state alive independently of its originating system.
  std::shared_ptr<const ExploreDemand> generation_;
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
/// Classifies the pixel work required for a proposed output.
enum class ExploreOutputChange : std::uint8_t {
  /// Requires initialization of clean and semantic content.
  Initialize,
  /// Allows clean pixels to survive while semantic rendering changes.
  Semantic,
  /// Allows reuse of the existing image without pixel changes.
  Unchanged
};

/// Summarizes renderer high-water storage with cache and descriptor subsets included in totals.
/// Host totals include retained cache contents and renderer and scheduler metadata only.
struct ExploreStorageFootprint final {
  /// Counts cache, render and scheduling metadata bytes, excluding dataset, order, presentation,
  /// worker and allocator storage.
  std::size_t host_bytes = 0U;
  /// Measures total renderer-owned device capacity in bytes.
  std::size_t device_bytes = 0U;
  /// Measures total page-locked renderer host capacity in bytes.
  std::size_t pinned_bytes = 0U;
  /// Identifies device bytes devoted to retained thumbnail pixels.
  std::size_t cache_device_bytes = 0U;
  /// Accounts for descriptor buffer capacity within device and pinned totals.
  std::size_t descriptor_bytes = 0U;
  /// Identifies GPU bytes reserved for augmentation work.
  std::size_t augmentation_device_bytes = 0U;
  /// Identifies pinned host bytes reserved for augmentation transfers.
  std::size_t augmentation_pinned_bytes = 0U;
  /// Counts cards supported by retained cache storage.
  std::size_t cache_cards = 0U;
};

/// Coordinates dataset ordering and transactional publication of detail and gallery products.
class ExploreAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
  /// Shares a completion wakeup that is safe to copy along CUDA callback paths.
  class GalleryReadySink final {
  public:
    /// Creates an empty sink whose invocation has no effect.
    GalleryReadySink() noexcept = default;

    /// Shares an immutable callback target among completion observers.
    explicit GalleryReadySink(std::function<void()> callback)
        : callback_(std::make_shared<const std::function<void()>>(std::move(callback))) {}

    /// Reports whether a callback target was installed.
    [[nodiscard]] explicit operator bool() const noexcept { return callback_ != nullptr; }

    /// Invokes the wakeup if present and contains callback exceptions.
    void operator()() const noexcept {
      if (!callback_)
        return;
      try {
        (*callback_)();
      } catch (...) {
      }
    }

  private:
    /// Allows completion-path copies to retain the target without allocating.
    std::shared_ptr<const std::function<void()>> callback_;
  };

  /// Permits destruction through the image runtime after resource retirement.
  ~ExploreAlgorithm() override = default;

  /// Reports whether the renderer accepts loading options without reconstruction.
  [[nodiscard]] virtual bool UsesLoadingOptions(
      const mmltk::backend::data::DataLoadingOptions&) const {
    return true;
  }

  /// Stages a compiled dataset subject to cancellation and returns browsing facts.
  [[nodiscard]] virtual ExploreDatasetFacts Open(std::string_view, std::stop_token) = 0;
  /// Builds an independent filtered order with requested seed, worker count and cancellation.
  [[nodiscard]] virtual ExploreOrderCandidate PrepareFilter(const ExploreFilter&, std::uint64_t,
                                                            std::size_t, std::stop_token) = 0;
  /// Installs a prepared order after successful output publication.
  virtual void Commit(ExploreOrderCandidate) noexcept = 0;
  /// Quiesces work associated with the abandoned render generation.
  virtual void AbortRenderGeneration() = 0;
  /// Drops proposed dataset and order state after checked output rollback.
  virtual void DiscardCandidate() = 0;
  /// Clears dataset and rendering state for a fresh session.
  virtual void Reset() = 0;
  /// Reports visible compiled indices using the supplied candidate or committed order.
  [[nodiscard]] virtual ExploreOrderFacts Visible(ExploreViewport,
                                                  const ExploreOrderCandidate* = nullptr) const = 0;
  /// Tests membership of a compiled index in the active order.
  [[nodiscard]] virtual bool Contains(std::uint32_t) const = 0;

  /// Returns the requested detail image dimensions in pixels, defaulting to viewport size.
  [[nodiscard]] virtual VisualExtent DetailExtent(const ExploreRenderPlan& plan) const {
    return plan.viewport.extent;
  }

  /// Reports original image dimensions when available for detail presentation.
  [[nodiscard]] virtual VisualExtent DetailSourceExtent(const ExploreRenderPlan&) const {
    return {};
  }

  /// Exposes the dataset resize rule when supported by the renderer.
  [[nodiscard]] virtual std::optional<mmltk::backend::imaging::resample::ImageResizeMode>
  DetailResizeMode(const ExploreRenderPlan&) const {
    return {};
  }

  /// Identifies the content rectangle within the compiled detail image.
  [[nodiscard]] virtual VisualRegion DetailContent(const ExploreRenderPlan&) const { return {}; }

  /// Shares current visual document content when the renderer provides it.
  [[nodiscard]] virtual std::shared_ptr<const VisualDocument> Document() const { return {}; }

  /// Copies projected annotation labels for presentation when available.
  [[nodiscard]] virtual std::vector<ExploreLabel> Labels() const { return {}; }

  /// Resolves a signed relative step from an index in the current order.
  [[nodiscard]] virtual std::optional<std::uint32_t> Adjacent(std::uint32_t,
                                                              std::int64_t offset) const = 0;
  /// Installs a completion callback to wake progressive gallery publication.
  virtual void SetGalleryReadySink(GalleryReadySink) = 0;
  /// Binds demand observation once before the runtime admits image work.
  virtual void SetCurrentDemand(ExploreDemandCheck) = 0;
  /// Classifies required pixel updates for a plan and optional proposed order.
  [[nodiscard]] virtual ExploreOutputChange OutputChange(const ExploreRenderPlan&,
                                                         const ExploreOrderCandidate*) const = 0;

  /// Reports renderer capacity observations when implemented.
  [[nodiscard]] virtual ExploreStorageFootprint StorageFootprint() const { return {}; }

  /// Associates an acquired allocation with the next detail output.
  virtual void PrepareDetailOutput(mmltk::frameworks::gpu::ImageAllocation) noexcept = 0;
  /// Stages logical rendering state for the prepared GPU output and requested mode.
  virtual void PrepareOutputPublication(ExploreOutputChange,
                                        ExploreMode = ExploreMode::Gallery) = 0;
  /// Commits prepared image meaning before the associated order is installed.
  virtual void CommitOutputPublication() noexcept = 0;

  /// Reports touched regions against the supplied output baseline.
  [[nodiscard]] virtual mmltk::frameworks::gpu::ImageWorkspaceCoverage WorkspaceCoverage(
      const mmltk::frameworks::gpu::ImageWorkspaceObservation&) {
    return {};
  }

  /// Restores prior publication state or returns false when physical completion requires
  /// retirement.
  [[nodiscard]] virtual bool RollbackOutputPublication() noexcept = 0;
  /// Starts progressive atlas rendering into supplied image planes on the given stream.
  [[nodiscard]] virtual ExploreGalleryPublication BeginGallery(
      const ExploreRenderPlan&, const ExploreOrderCandidate*, std::size_t,
      mmltk::frameworks::gpu::ImagePlaneView, mmltk::frameworks::gpu::ImagePlaneView,
      std::uintptr_t) = 0;
  /// Processes gallery completions and returns updated readiness and storage observations.
  [[nodiscard]] virtual ExploreGalleryPublication AdvanceGallery() = 0;
  /// Reports whether completed tiles are available for publication.
  [[nodiscard]] virtual bool HasGalleryTiles() const = 0;
  /// Draws completed tiles into receiver planes and returns their current layout.
  [[nodiscard]] virtual ExploreGalleryPublication PublishGalleryTiles(
      mmltk::frameworks::gpu::ImagePlaneView, mmltk::frameworks::gpu::ImagePlaneView,
      std::uintptr_t) = 0;
  /// Renders the selected compiled image and semantic layer using the requested parallelism.
  virtual void RenderDetail(
      const ExploreRenderPlan&, std::size_t, mmltk::frameworks::gpu::ImagePlaneView,
      // CLEANUP-IGNORE: Explore rendering and its typed events are distinct from Upscale's snapshot and events.
      mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;
  // CLEANUP-IGNORE: ExploreAlgorithm is a sealed domain interface despite matching another class terminator.
};
}  // namespace mmltk::controller
