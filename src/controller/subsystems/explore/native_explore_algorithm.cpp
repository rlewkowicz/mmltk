#include "controller/presentation/visual/annotation_palette.h"
#include "common/math/deterministic_sampling.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "explore_system.h"
#include "explore_algorithm.h"
#include "controller/services/diagnostics/runtime_diagnostic_span.h"
#include "common/types/cancellation_observation.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "gallery/detail/gallery_stream.h"
#include "gallery/detail/gallery_thumbnail_cache.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include "backend/data/compiled/compiled_format.h"
#include "backend/models/rfdetr/augmentation/gpu_augment.h"
#include "common/concurrency/worker_pool.h"
#include "common/system/execution_policy.h"
#include "backend/imaging/raster/class_palette.h"
import mmltk.backend.imaging.explore.compiled_explore_store;
import mmltk.backend.imaging.explore.explore_render_core;
import mmltk.backend.models.rfdetr.augmentation.augmentation_metadata;

namespace mmltk::controller {
namespace explore_detail {
/// Names compiled dataset storage and loading options used by native browsing.
namespace data = mmltk::backend::data;
/// Provides image summaries and ordering algorithms for the native renderer.
namespace explore = mmltk::backend::imaging::explore;
/// Identifies the model augmentation vocabulary available to Explore rendering.
namespace rfdetr = mmltk::backend::models::rfdetr;

/// Combines source name, dataset dimensions and per-image summaries into browsing identity.
[[nodiscard]] std::uint64_t explore_dataset_identity(
    const std::string_view source, const data::FileHeader& header,
    const std::span<const explore::ExploreImageSummary> summaries) noexcept {
  std::uint64_t value = 1469598103934665603ULL;
  const auto mix = [&value](const auto& item) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&item);
    for (std::size_t index = 0U; index != sizeof(item); ++index) {
      value ^= bytes[index];
      value *= 1099511628211ULL;
    }
  };
  for (const char character : source) {
    value ^= static_cast<std::uint8_t>(character);
    value *= 1099511628211ULL;
  }
  mix(header.image_width);
  mix(header.image_height);
  mix(header.num_images);
  mix(header.num_slots);
  mix(header.num_classes);
  for (const auto& summary : summaries) {
    mix(summary.classes);
    mix(summary.original_width);
    mix(summary.original_height);
    mix(summary.instance_count);
    mix(summary.has_masks);
  }
  return mmltk::common::math::deterministic_mix64(value);
}

/// Binds compiled dataset selection to streaming gallery and detail rendering.
class NativeExploreAlgorithm final : public ExploreAlgorithm {
  /// Keeps compiled data, render classes and ordered indices together for browsing.
  struct DatasetState final {
    /// Shares immutable compiled storage independently with exported selections.
    std::shared_ptr<const data::CompiledDataset> store;
    /// Indexes class, geometry and annotation evidence by physical slot.
    std::vector<explore::ExploreImageSummary> summaries;
    /// Stores default drawing descriptors in compiled category order.
    std::vector<explore::ExploreRenderClassDescriptor> classes;
    /// Identifies eligible slots with noncrowd annotations for augmentation donors.
    std::vector<std::uint32_t> annotated_indices;
    /// Shares the current ordered compiled indices with active readers.
    std::shared_ptr<std::vector<std::uint32_t>> order;
    /// Maps compiled slots to positions, marking excluded slots with the unsigned maximum.
    std::vector<std::uint32_t> inverse{};
    /// Records the permutation seed associated with this order.
    std::uint64_t shuffle_seed = 0U;
  };

public:
  /// Creates a gallery stream with fixed parallelism, execution placement and maximum height.
  NativeExploreAlgorithm(ExploreNativeConfiguration configuration, const std::size_t nproc,
                         const mmltk::frameworks::gpu::DeviceExecution& execution,
                         const std::uint32_t maximum_height)
      : configuration_(configuration),
        nproc_(nproc),
        gallery_(nproc, execution, configuration, maximum_height) {}

  /// Requires loading options to match those used at construction.
  [[nodiscard]] bool UsesLoadingOptions(const data::DataLoadingOptions& options) const override {
    return configuration_.loading == options;
  }

  /// Destroys the gallery and joins readers before releasing borrowed dataset state.
  ~NativeExploreAlgorithm() override = default;

  /// Binds gallery work to the selected GPU context and shared stream.
  void BindExecutionContext(const mmltk::frameworks::gpu::DeviceContext& context,
                            std::shared_ptr<mmltk::frameworks::gpu::ImageStream> stream) override {
    gallery_.BindExecutionContext(context, std::move(stream));
  }

  /// Stops admission of new gallery reads before receiver retirement.
  void StopIngress() noexcept override { gallery_.StopIngress(); }

  /// Releases gallery storage after runtime work settles and reports residual ownership.
  [[nodiscard]] mmltk::frameworks::gpu::SystemImageModel::Release ReleaseResources() noexcept
      override {
    return gallery_.ReleaseAfterRuntimeSettlement();
  }

  /// Suspends streaming while staging compiled data and returns empty on observed cancellation.
  [[nodiscard]] ExploreDatasetFacts Open(const std::string_view source,
                                         const std::stop_token stop) override {
    gallery_.Suspend();
    open_candidate_.reset();
    std::atomic_bool cancelled = false;
    std::stop_callback cancellation{
      stop, [&cancelled] { cancelled.store(true, std::memory_order_release); }};
    data::CompiledDatasetOpenOptions options{
      .workers = &gallery_.workers(),
      .cancellation = mmltk::common::concurrency::CancellationObservation::Atomic(cancelled)};
    if (configuration_.diagnostics.valid()) {
      options.progress = [diagnostics = configuration_.diagnostics](std::size_t completed,
                                                                    std::size_t total) {
        diagnostics.Emit([&] {
          return VisualDiagnosticFact{
            .operation = VisualDiagnosticOperation::ExploreDatasetAdmission,
            .value = completed,
            .detail = total};
        });
      };
    }
    std::expected<data::CompiledDataset, std::error_code> opened;
    services::RuntimeDiagnosticSpan opening{
      configuration_.diagnostics, [] {
        return visual_diagnostic_boundary(
            {.operation = VisualDiagnosticOperation::ExploreDatasetOpenStarted},
            VisualDiagnosticOperation::ExploreDatasetOpenCompleted);
      }};
    try {
      opened = data::CompiledDataset::open_source(std::filesystem::path{source},
                                                  configuration_.image_limit, options);
      if (!opened)
        throw std::system_error(opened.error(), "Explore compiled source could not be opened");
      opening.Finish();
    } catch (...) {
      if (stop.stop_requested()) {
        opening.Finish(contracts::DiagnosticSpanOutcome::Cancelled);
        return {};
      }
      throw;
    }
    if (opened->header().num_images == 0U)
      throw contracts::InvalidIntentError("Explore compiled source contains no images");
    if (opened->image_entries().size() > std::numeric_limits<std::uint32_t>::max())
      throw contracts::InvalidIntentError("Explore image catalog exceeds the application boundary");
    if (opened->class_names().size() > kExploreClassCapacity)
      throw contracts::InvalidIntentError("Explore class catalog exceeds the application boundary");
    if (std::ranges::any_of(opened->class_names(), [](const auto& name) {
          return name.size() > mmltk::backend::data::catalog::kClassNameCapacity;
        }))
      throw contracts::InvalidIntentError("Explore class name exceeds the application boundary");
    auto candidate = std::make_shared<DatasetState>();
    candidate->store = std::make_shared<const data::CompiledDataset>(std::move(*opened));
    const auto& store = *candidate->store;
    services::RuntimeDiagnosticSpan summarizing{
      configuration_.diagnostics, [] {
        return visual_diagnostic_boundary(
            {.operation = VisualDiagnosticOperation::ExploreDatasetSummariesStarted},
            VisualDiagnosticOperation::ExploreDatasetSummariesCompleted);
      }};
    try {
      candidate->summaries =
          explore::build_explore_summaries(store, &cancelled, &gallery_.workers());
      summarizing.Finish();
    } catch (...) {
      if (stop.stop_requested()) {
        summarizing.Finish(contracts::DiagnosticSpanOutcome::Cancelled);
        return {};
      }
      throw;
    }
    if (stop.stop_requested())
      return {};
    auto& classes = candidate->classes;
    classes.resize(std::max<std::size_t>(store.header().num_classes, 1U));
    for (std::size_t index = 0U; index != store.header().num_classes; ++index) {
      const auto name = store.class_names()[index];
      auto& target = classes[index];
      target.length = static_cast<std::uint8_t>(std::min<std::size_t>(name.size(), 31U));
      std::memcpy(target.name, name.data(), target.length);
      target.visible = 1U;
      mmltk::backend::imaging::raster::color::class_color(
          static_cast<int>(index), static_cast<int>(classes.size()), target.color[0],
          target.color[1], target.color[2]);
    }
    ExploreDatasetFacts dataset{
      .image_count = store.header().num_images,
      .slot_count = store.header().num_slots,
      .image_width = store.header().image_width,
      .image_height = store.header().image_height,
    };
    dataset.class_names.reserve(store.class_names().size());
    dataset.palette = mmltk::controller::annotation_class_palette(store.class_names().size());
    for (const auto& name : store.class_names())
      dataset.class_names.push_back({.value = name});
    dataset.keypoint_schemas = store.class_catalog()->record().keypoints.value_or(
        std::vector<mmltk::backend::data::catalog::ClassKeypointSchema>{});
    if (stop.stop_requested())
      return {};
    candidate->annotated_indices.reserve(store.header().num_images);
    for (const auto index : store.eligible_slots()) {
      if ((index & 4095U) == 0U && stop.stop_requested())
        return {};
      if (candidate->summaries[index].has_non_crowd)
        candidate->annotated_indices.push_back(index);
    }
    dataset.identity = explore_dataset_identity(source, store.header(), candidate->summaries);
    if (stop.stop_requested())
      return {};
    open_candidate_ = std::move(candidate);
    return dataset;
  }

  /// Filters immutable summaries into a separate order while existing readers retain dataset
  /// leases.
  [[nodiscard]] ExploreOrderCandidate PrepareFilter(const ExploreFilter& filter,
                                                    const std::uint64_t shuffle_seed,
                                                    const std::size_t nproc,
                                                    const std::stop_token stop) override {
    // Filtering builds a separate order over immutable summaries. Existing
    // physical inputs keep their dataset leases until the new demand can
    // adopt them by compiled identity or their callbacks settle.
    const auto& dataset = *DatasetFor(true);
    if (nproc != nproc_)
      throw std::logic_error("Explore nproc changed after runtime construction");
    const auto generation = ++candidate_generation_;
    std::atomic_bool cancelled = false;
    std::stop_callback cancellation{
      stop, [&cancelled] { cancelled.store(true, std::memory_order_release); }};
    if (candidate_order_.use_count() != 1)
      candidate_order_ = std::make_shared<std::vector<std::uint32_t>>();
    if (!RebuildOrder(dataset, filter, shuffle_seed != 0U, shuffle_seed, *candidate_order_,
                      candidate_scratch_, &cancelled))
      return {};
    candidate_inverse_.assign(dataset.summaries.size(), std::numeric_limits<std::uint32_t>::max());
    for (std::size_t position = 0; position < candidate_order_->size(); ++position)
      candidate_inverse_[(*candidate_order_)[position]] = static_cast<std::uint32_t>(position);
    prepared_generation_ = generation;
    return {
      .selection = {dataset.store, candidate_order_},
      .order = {.matching_count = static_cast<std::uint32_t>(candidate_order_->size()),
                .shuffle_seed = shuffle_seed},
      .generation = generation,
    };
  }

  /// Installs the staged order and inverse together, terminating on a zero or mismatched candidate
  /// generation.
  void Commit(ExploreOrderCandidate candidate) noexcept override {
    if (candidate.generation == 0U || candidate.generation != prepared_generation_)
      std::terminate();
    if (open_candidate_)
      committed_ = std::move(open_candidate_);
    committed_->order.swap(candidate_order_);
    committed_->shuffle_seed = candidate.order.shuffle_seed;
    committed_->inverse.swap(candidate_inverse_);
    candidate_inverse_.clear();
    candidate_scratch_.clear();
    prepared_generation_ = 0U;
  }

  /// Quiesces physical readers and clears logical rendering state.
  void AbortRenderGeneration() override {
    gallery_.Quiesce();
    gallery_.ClearLogicalState();
    render_classes_.clear();
  }

  /// Invalidates the staged source and order without replacing the committed dataset.
  void DiscardCandidate() override {
    open_candidate_.reset();
    candidate_inverse_.clear();
    candidate_scratch_.clear();
    prepared_generation_ = 0U;
  }

  /// Stops current rendering and clears staged and admitted browsing state.
  void Reset() override {
    AbortRenderGeneration();
    committed_.reset();
    open_candidate_.reset();
    candidate_inverse_.clear();
    candidate_scratch_.clear();
    candidate_generation_ = 0U;
    prepared_generation_ = 0U;
  }

  /// Copies the bounded visible indices and corresponding order statistics.
  [[nodiscard]] ExploreOrderFacts Visible(
      const ExploreViewport viewport,
      const ExploreOrderCandidate* candidate = nullptr) const override {
    const auto& order = CandidateOrder(candidate);
    ExploreOrderFacts facts{
      .matching_count = static_cast<std::uint32_t>(order.size()),
      .shuffle_seed =
          candidate == nullptr ? committed_->shuffle_seed : candidate->order.shuffle_seed,
    };
    const auto visible = VisibleRange(viewport, candidate);
    facts.visible_indices.assign(visible.begin(), visible.end());
    return facts;
  }

  /// Borrows a clipped order slice, defaulting invalid viewports to the initial bounded range.
  [[nodiscard]] std::span<const std::uint32_t> VisibleRange(
      const ExploreViewport viewport, const ExploreOrderCandidate* candidate) const {
    const auto& order = CandidateOrder(candidate);
    const bool bounded = viewport.valid();
    const std::size_t first = bounded ? std::min(viewport.FirstPosition(), order.size()) : 0U;
    const std::size_t requested =
        bounded ? viewport.VisibleCapacity() : kExploreVisibleItemCapacity;
    const std::size_t count =
        std::min({requested, order.size() - first, kExploreVisibleItemCapacity});
    return std::span{order}.subspan(first, count);
  }

  /// Checks membership through the inverse index of an open dataset.
  [[nodiscard]] bool Contains(const std::uint32_t index) const override {
    RequireOpen();
    return index < committed_->inverse.size() &&
           committed_->inverse[index] != std::numeric_limits<std::uint32_t>::max();
  }

  /// Requires a selected matching image and returns its compiled pixel dimensions.
  [[nodiscard]] VisualExtent DetailExtent(const ExploreRenderPlan& plan) const override {
    RequireOpen();
    if (!plan.selected_image || !Contains(*plan.selected_image))
      throw contracts::InvalidIntentError("Explore detail selection is unavailable");
    return {.width = committed_->store->header().image_width,
            .height = committed_->store->header().image_height};
  }

  /// Wraps signed offsets through the filtered order or returns empty for an excluded selection.
  [[nodiscard]] std::optional<std::uint32_t> Adjacent(const std::uint32_t selected,
                                                      const std::int64_t offset) const override {
    RequireOpen();
    const auto& order = *committed_->order;
    if (!Contains(selected))
      return {};
    const auto count = static_cast<std::int64_t>(order.size());
    const auto position = static_cast<std::int64_t>(committed_->inverse[selected]);
    return order[static_cast<std::size_t>((position + offset % count + count) % count)];
  }

  /// Returns empty without a selection. A selected physical index must belong to the open dataset.
  [[nodiscard]] VisualExtent DetailSourceExtent(const ExploreRenderPlan& plan) const override {
    if (!plan.selected_image)
      return {};
    const auto& entry = committed_->store->image_entries()[*plan.selected_image];
    return {entry.original_width, entry.original_height};
  }

  /// Returns the dataset resize mode when a detail image is selected.
  [[nodiscard]] std::optional<mmltk::backend::imaging::resample::ImageResizeMode> DetailResizeMode(
      const ExploreRenderPlan& plan) const override {
    if (!plan.selected_image)
      return {};
    return committed_->store->header().resize_mode;
  }

  /// Returns the selected image's resized content rectangle including its padding offset.
  [[nodiscard]] VisualRegion DetailContent(const ExploreRenderPlan& plan) const override {
    if (!plan.selected_image)
      return {};
    const auto crop = committed_->store->geometry(*plan.selected_image);
    return {crop.offset_x, crop.offset_y, crop.resized_width, crop.resized_height};
  }

  /// Shares the gallery stream's document for the current publication.
  [[nodiscard]] std::shared_ptr<const VisualDocument> Document() const override {
    return gallery_.Document();
  }

  /// Copies visible gallery labels and returns an empty list in detail mode.
  [[nodiscard]] std::vector<ExploreLabel> Labels() const override { return gallery_.Labels(); }

  /// Routes gallery readiness notifications to the installed controller wakeup.
  void SetGalleryReadySink(GalleryReadySink sink) override {
    gallery_.SetReadySink(std::move(sink));
  }

  /// Shares demand checks with the underlying gallery stream.
  void SetCurrentDemand(ExploreDemandCheck check) override {
    gallery_.SetCurrentDemand(std::move(check));
  }

  /// Compares requested visible and cached windows with the current rendering.
  [[nodiscard]] ExploreOutputChange OutputChange(
      const ExploreRenderPlan& plan, const ExploreOrderCandidate* candidate) const override {
    const auto& dataset = DatasetFor(candidate != nullptr);
    const auto& order = CandidateOrder(candidate);
    const auto first = GalleryThumbnailCache::WindowFirst(order.size(), plan.viewport);
    const auto count = GalleryThumbnailCache::WindowCount(order.size(), plan.viewport);
    return gallery_.OutputChange(plan,
                                 plan.mode == ExploreMode::Gallery
                                     ? VisibleRange(plan.viewport, candidate)
                                     : std::span<const std::uint32_t>{},
                                 dataset->store.get(), std::span{order}.subspan(first, count));
  }

  /// Supplies physical detail allocation identity to stream publication preparation.
  void PrepareDetailOutput(mmltk::frameworks::gpu::ImageAllocation allocation) noexcept override {
    gallery_.PrepareDetailOutput(allocation);
  }

  /// Prepares stream metadata for the requested pixel change and display mode.
  void PrepareOutputPublication(ExploreOutputChange change, ExploreMode mode) override {
    gallery_.PrepareOutputPublication(change, mode);
  }

  /// Promotes staged gallery or detail meaning after successful GPU preparation.
  void CommitOutputPublication() noexcept override { gallery_.CommitOutputPublication(); }

  /// Obtains stream damage information for the observed workspace baseline.
  mmltk::frameworks::gpu::ImageWorkspaceCoverage WorkspaceCoverage(
      const mmltk::frameworks::gpu::ImageWorkspaceObservation& output) override {
    return gallery_.WorkspaceCoverage(output);
  }

  /// Reports whether the gallery stream safely restored its previous publication.
  [[nodiscard]] bool RollbackOutputPublication() noexcept override {
    return gallery_.RollbackOutputPublication();
  }

  /// Validates parallelism and grid, then schedules visible and neighboring compiled slots.
  [[nodiscard]] ExploreGalleryPublication BeginGallery(
      const ExploreRenderPlan& plan, const ExploreOrderCandidate* candidate,
      const std::size_t nproc, const mmltk::frameworks::gpu::ImagePlaneView clean,
      const mmltk::frameworks::gpu::ImagePlaneView semantic, const std::uintptr_t stream) override {
    const auto& dataset = DatasetFor(candidate != nullptr);
    if (nproc != nproc_ || !plan.viewport.valid() || plan.mode != ExploreMode::Gallery)
      throw contracts::InvalidIntentError("Explore gallery plan is invalid");
    const auto visible = VisibleRange(plan.viewport, candidate);
    const auto& order = CandidateOrder(candidate);
    const auto window_first =
        explore_detail::GalleryThumbnailCache::WindowFirst(order.size(), plan.viewport);
    const auto count =
        explore_detail::GalleryThumbnailCache::WindowCount(order.size(), plan.viewport);
    const auto window = std::span{order}.subspan(window_first, count);
    if (gallery_.OutputChange(plan, visible, dataset->store.get(), window) !=
        ExploreOutputChange::Unchanged)
      ConfigureClasses(dataset->classes, plan.overlay, render_classes_);
    auto store = std::shared_ptr<const data::CompiledDataset>{dataset, dataset->store.get()};
    return gallery_.Begin(plan, visible, window, window_first, std::move(store),
                          dataset->annotated_indices, render_classes_, clean, semantic, stream);
  }

  /// Advances asynchronous gallery work and returns the resulting tile observations.
  [[nodiscard]] ExploreGalleryPublication AdvanceGallery() override { return gallery_.Advance(); }

  /// Includes retained render class capacity in the stream's host storage estimate.
  [[nodiscard]] ExploreStorageFootprint StorageFootprint() const override {
    auto footprint = gallery_.StorageFootprint();
    footprint.host_bytes +=
        render_classes_.capacity() * sizeof(decltype(render_classes_)::value_type);
    return footprint;
  }

  /// Checks whether the stream has tiles available for the next receiver update.
  [[nodiscard]] bool HasGalleryTiles() const override { return gallery_.HasReadyTiles(); }

  /// Publishes available stream tiles into supplied clean and semantic image planes.
  [[nodiscard]] ExploreGalleryPublication PublishGalleryTiles(
      const mmltk::frameworks::gpu::ImagePlaneView clean,
      const mmltk::frameworks::gpu::ImagePlaneView semantic, const std::uintptr_t stream) override {
    return gallery_.PublishTiles(clean, semantic, stream);
  }

  /// Rejects excluded selections and renders detail while retaining the donor dataset.
  void RenderDetail(const ExploreRenderPlan& plan, const std::size_t nproc,
                    const mmltk::frameworks::gpu::ImagePlaneView clean,
                    const mmltk::frameworks::gpu::ImagePlaneView semantic,
                    const std::uintptr_t stream) override {
    RequireOpen();
    if (nproc != nproc_ || !plan.selected_image || !Contains(*plan.selected_image))
      throw contracts::InvalidIntentError("Explore detail selection is unavailable");
    if (gallery_.OutputChange(plan, {}, committed_->store.get(), {}) !=
        ExploreOutputChange::Unchanged)
      ConfigureClasses(committed_->classes, plan.overlay, render_classes_);
    gallery_.RenderDetail(
        plan, std::shared_ptr<const data::CompiledDataset>{committed_, committed_->store.get()},
        committed_->annotated_indices, render_classes_, clean, semantic, stream);
  }

private:
  /// Borrows committed order or rejects a stale proposed generation.
  [[nodiscard]] const std::vector<std::uint32_t>& CandidateOrder(
      const ExploreOrderCandidate* candidate) const {
    if (candidate == nullptr)
      return *committed_->order;
    if (candidate->generation == 0U || candidate->generation != prepared_generation_)
      throw std::logic_error("Explore render candidate is stale");
    return *candidate_order_;
  }

  /// Selects staged data when requested and otherwise requires an open source.
  [[nodiscard]] const std::shared_ptr<DatasetState>& DatasetFor(const bool use_candidate) const {
    if (use_candidate && open_candidate_)
      return open_candidate_;
    RequireOpen();
    return committed_;
  }

  /// Builds a cancellable class and instance filter with optional seeded permutation.
  [[nodiscard]] bool RebuildOrder(const DatasetState& dataset, const ExploreFilter& requested,
                                  const bool shuffled, const std::uint64_t seed,
                                  std::vector<std::uint32_t>& order,
                                  std::vector<std::uint32_t>& scratch,
                                  const std::atomic_bool* cancelled) {
    std::array<bool, data::MAX_CLASSES> enabled{};
    for (const auto index : requested.class_selection.classes)
      if (index < dataset.store->header().num_classes)
        enabled[index] = true;
    explore::ExploreSampleFilter filter{
      .classes = explore::explore_class_mask(enabled),
      .min_instances = requested.minimum_instances,
      .max_instances = requested.maximum_instances,
      .min_compiled_index = requested.minimum_compiled_index,
      .max_compiled_index = requested.maximum_compiled_index,
      .require_boxes = requested.require_boxes,
      .require_masks = requested.require_masks,
      .restrict_classes = requested.class_selection.mode != ExploreClassSelectionMode::All,
    };
    return explore::rebuild_explore_order(dataset.summaries, filter, shuffled, seed, order, scratch,
                                          cancelled, 0U, nullptr, &gallery_.workers());
  }

  /// Projects overlay visibility into render descriptors and rejects unknown subset classes.
  static void ConfigureClasses(const std::span<const explore::ExploreRenderClassDescriptor> source,
                               const ExploreOverlay& overlay,
                               std::vector<explore::ExploreRenderClassDescriptor>& classes) {
    classes.assign(source.begin(), source.end());
    const auto visible =
        overlay.class_selection.Project(classes.size(), [&](std::size_t id, bool enabled) {
          classes[id].visible = static_cast<std::uint8_t>(enabled);
        });
    if (overlay.class_selection.mode == ExploreClassSelectionMode::Subset &&
        visible != overlay.class_selection.classes.size())
      throw contracts::InvalidIntentError("Explore overlay class is outside the dataset");
  }

  /// Throws when a committed dataset is required but unavailable.
  void RequireOpen() const {
    if (!committed_)
      throw contracts::UnavailableError("Explore compiled source is not open");
  }

  /// Preserves the native source limits, loading policy and diagnostics.
  ExploreNativeConfiguration configuration_;
  /// Retains active browsing state for streams borrowing augmentation donor indices. Exports retain
  /// separate leases on the store and its order.
  std::shared_ptr<DatasetState> committed_;
  /// Holds newly opened dataset facts until the corresponding order commits.
  std::shared_ptr<DatasetState> open_candidate_;
  /// Stages a filtered permutation independently of any leased export order.
  std::shared_ptr<std::vector<std::uint32_t>> candidate_order_;
  /// Builds reverse lookup positions before the proposed order becomes visible.
  std::vector<std::uint32_t> candidate_inverse_;
  /// Reuses transient indices during filtering and shuffling.
  std::vector<std::uint32_t> candidate_scratch_;
  /// Sequences candidate preparations during the current dataset session.
  std::uint64_t candidate_generation_ = 0U;
  /// Names the only proposed order eligible for commit.
  std::uint64_t prepared_generation_ = 0U;
  /// Fixes worker parallelism for the lifetime of this runtime.
  std::size_t nproc_ = 1U;
  /// Reuses class descriptors with visibility projected from the active overlay.
  std::vector<explore::ExploreRenderClassDescriptor> render_classes_;
  /// Joins physical readers before borrowed dataset and catalog backing is destroyed.
  GalleryStream gallery_;
};
}  // namespace explore_detail

VisualRuntimeFactory make_native_explore_runtime_factory(
    const VisualDeviceSettings settings, const std::size_t nproc,
    ExploreNativeConfiguration configuration,
    std::optional<mmltk::frameworks::gpu::DeviceExecution> resolved_execution) {
  if (!settings.valid() || configuration.image_limit == 0U || nproc == 0U ||
      nproc > kExploreMaximumParallelism)
    throw contracts::InvalidIntentError("Explore native configuration is invalid");
  if (resolved_execution &&
      (resolved_execution->device != settings.device ||
       resolved_execution->placement.cpus.empty() ||
       (settings.numa_node >= 0 && resolved_execution->placement.numa_node != settings.numa_node)))
    throw contracts::InvalidIntentError(
        "Explore resolved placement contradicts selected device settings");
  return [settings, nproc,
          execution = resolved_execution ? std::move(*resolved_execution)
                                         : resolve_visual_device_execution(settings),
          configuration = std::move(configuration)](auto revisions) {
    mmltk::common::system::ScopedExecutionPolicy construction(
        {execution.placement.cpus, {}, 0, execution.placement.numa_node, -10, false});
    return make_visual_runtime(settings, execution, std::move(revisions), 3U,
                               std::make_unique<explore_detail::NativeExploreAlgorithm>(
                                   configuration, nproc, execution, settings.maximum_height),
                               frameworks::gpu::DeviceContextMode::Isolated);
  };
}
}  // namespace mmltk::controller
