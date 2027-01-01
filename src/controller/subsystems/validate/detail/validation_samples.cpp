#include "backend/imaging/sampling.h"
#include "controller/subsystems/system/detail/rendered_sample.h"
#include "backend/imaging/raster/image_containment.h"
#include "frameworks/reflection/record_projection.h"
#include "controller/subsystems/validate/validation_system.h"
#include "controller/subsystems/validate/validation_types.h"
#include "controller/presentation/visual/visual_document.h"
#include <meta>
#include <concepts>
#include "controller/presentation/visual/annotation_palette.h"
#include "controller/contracts/application_boundary.h"
#include "validation_samples.h"
#include "validation_capture.h"
#include "controller/subsystems/system/prediction/detail/prediction_preview.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "frameworks/gpu/image/image_failure.h"
#include <algorithm>
#include <array>
#include <format>
#include <mutex>
#include <stdexcept>
#include <limits>
#include <iterator>
#include <utility>
#include <cuda_runtime_api.h>

namespace mmltk::controller::detail {
/// Provides image runtime and device resources for validation preview.
namespace gpu = mmltk::frameworks::gpu;
/// Names the validation delivery records and fixed sample capacity.
namespace rfdetr = mmltk::backend::models::rfdetr;

/// Maintains current, displayed and rollback sample sets while drawing on the visual worker.
class ValidationSamples::Impl final {
  /// Describes the atlas geometry and sample metadata published together.
  using Atlas = ValidationImageMetadata;

public:
  /// Retains one immutable selected example and its visual interpretation.
  struct Sample final {
    /// Carries source geometry, label details and capture availability.
    ValidationSampleMetadata metadata;
    /// Preserves the resize policy used to map this image into model space.
    std::optional<mmltk::backend::imaging::resample::ImageResizeMode> resize_mode{};
    /// Identifies this sample independently of later overlay redraws.
    std::uint64_t content_identity = 0U;
    /// Identifies the underlying image before semantic compositing.
    std::uint64_t clean_revision = 0U;
    /// Pins captured pixels and annotations for future detail or atlas drawing.
    std::shared_ptr<const PredictionPreviewFrame> raw;
    /// Retains the sample's immutable annotation document for inspection.
    std::shared_ptr<const VisualDocument> document;
  };

  /// Groups selected sample membership and raw content for one validation generation.
  struct Set final {
    /// Holds one immutable sample per selected dataset index.
    std::array<std::shared_ptr<const Sample>, rfdetr::kValidationSampleCapacity> samples;
    /// Changes when the atlas gains new underlying pixels.
    std::uint64_t clean_revision = 0;
    /// Identifies the validation operation supplying these captures.
    std::uint64_t generation = 0;
    /// Identifies the combined view independently of selection and overlay changes.
    std::uint64_t atlas_identity = 0;

    /// Returns a borrowed matching sample only after its raw frame has arrived.
    [[nodiscard]] const Sample* Captured(ValidationSampleIdentity identity) const noexcept {
      for (const auto& sample : samples)
        if (sample && sample->raw && sample->metadata.identity == identity)
          return sample.get();
      return nullptr;
    }
  };

  /// Combines an evolving sample grid with an independently frozen detail selection.
  struct Composition final {
    /// Tracks the population available when returning to the grid.
    std::shared_ptr<Set> atlas;
    /// Pins displayed membership while newer captures continue arriving.
    std::shared_ptr<Set> detail_atlas;
    /// Identifies the selected sample when single-image inspection is active.
    std::optional<ValidationSampleIdentity> detail;
    /// Selects prediction and reference layers to composite.
    ValidationOverlays overlays;
    /// Controls confidence filtering and other validation display settings.
    contracts::ValidationDisplaySettings display;

    /// Chooses the frozen detail population or the current grid.
    [[nodiscard]] const std::shared_ptr<Set>& ActiveAtlas() const noexcept {
      return detail ? detail_atlas : atlas;
    }

    /// Releases the frozen population and returns selection to the grid.
    void ClearDetail() noexcept {
      detail.reset();
      detail_atlas.reset();
    }
  };

  /// Sets up capture dependencies and registers rendering and failure handling with the visual
  /// owner.
  Impl(VisualDeviceSettings visual, std::function<void()> changed,
       PredictionPreviewPool::TransferOperations transfers)
      : visual_(visual),
        changed_(std::move(changed)),
        transfers_(transfers),
        worker_(
            [this](auto revisions) {
              EnsurePool();
              return make_visual_runtime(visual_, *execution_, std::move(revisions), 2U, {},
                                         gpu::DeviceContextMode::Isolated, context_);
            },
            [this](std::exception_ptr) {
              {
                std::scoped_lock lock(mutex_);
                SelectOverlays(image_.overlays);
                if (current_)
                  RestoreIncumbent();
                render_requested_ = false;
              }
              Notify();
            }) {
    if (visual_.valid() && (visual_.maximum_width < Atlas::atlas_unit_width ||
                            visual_.maximum_height < Atlas::atlas_unit_height)) {
      throw contracts::InvalidIntentError(
          std::format("validation requires at least an {} by {} image envelope",
                      Atlas::atlas_unit_width, Atlas::atlas_unit_height));
    }
    worker_.RegisterContinuation([this](auto& runtime, auto stop) { return Render(runtime, stop); },
                                 {}, true);
  }

  /// Stops validation rendering before releasing sample generations.
  ~Impl() { Shutdown(); }

  /// Creates capture storage on the configured visual execution context as needed.
  void EnsurePool() {
    std::scoped_lock lock(pool_mutex_);
    if (!retirement_->admission_open())
      throw contracts::UnavailableError("validation sample custody is unobservable");
    if (pool_)
      return;
    if (!visual_.valid())
      throw contracts::UnavailableError("validation visual device is unavailable");
    execution_ = resolve_visual_device_execution(visual_);
    context_ = CreatePredictionPreviewContext(*execution_, retirement_);
    pool_ = std::make_unique<PredictionPreviewPool>(*execution_, *context_, transfers_, retirement_,
                                                    kValidationRawCapacity);
  }

  /// Reports sample changes without propagating observer exceptions.
  void Notify() noexcept {
    if (changed_) {
      try {
        changed_();
      } catch (...) {
      }
    }
  }

  /// Preserves the prior selection for rollback and accepts up to six indices, ignoring zero and
  /// superseded generations.
  void Begin(std::uint64_t generation, std::span<const std::uint32_t> indices) {
    if (indices.size() > rfdetr::kValidationSampleCapacity)
      throw contracts::InvalidIntentError("validation sample count exceeds six");
    auto next = std::make_shared<Set>();
    next->generation = generation;
    for (std::size_t index = 0; index < indices.size(); ++index) {
      auto sample = std::make_shared<Sample>();
      sample->metadata.identity = {generation, indices[index]};
      next->samples[index] = std::move(sample);
    }
    {
      std::scoped_lock lock(mutex_);
      if (generation == 0U || generation <= generation_frontier_)
        return;
      if (current_ && !settled_success_)
        RestoreIncumbent();
      else
        current_.reset();
      if (content_frontier_ >
          std::numeric_limits<std::uint64_t>::max() - (rfdetr::kValidationSampleCapacity + 2U))
        throw contracts::FailedError("validation content identities exhausted");
      if (!requested_.atlas) {
        requested_.atlas = std::make_shared<Set>();
        requested_.atlas->atlas_identity = ++content_frontier_;
        requested_.atlas->clean_revision = NextCleanRevision();
        RequestRender();
      }
      rollback_ = requested_;
      next->atlas_identity = ++content_frontier_;
      for (auto& sample : next->samples)
        if (sample) {
          auto identified = std::make_shared<Sample>(*sample);
          identified->content_identity = ++content_frontier_;
          sample = std::move(identified);
        }
      next->clean_revision = NextCleanRevision();
      generation_frontier_ = generation;
      current_ = std::move(next);
      settled_success_ = false;
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Requires the state lock. Restores retained source handles and schedules a fresh output
  /// revision after a failed replacement.
  void RestoreIncumbent() {
    if (rollback_.atlas) {
      requested_.atlas = rollback_.atlas;
      requested_.detail = rollback_.detail;
      requested_.detail_atlas = rollback_.detail_atlas;
      RequestRender();
    }
    current_.reset();
    rollback_ = {};
  }

  /// Checks that delivery targets the current unsettled validation generation.
  [[nodiscard]] bool PendingGenerationLocked(std::uint64_t generation) const noexcept {
    return current_ && current_->generation == generation && !settled_success_;
  }

  /// Retains useful successful captures or restores the prior selection on failure.
  void Settle(std::uint64_t generation, bool succeeded) {
    {
      std::scoped_lock lock(mutex_);
      if (!PendingGenerationLocked(generation))
        return;
      if (!succeeded)
        RestoreIncumbent();
      else {
        // Logical success retains all useful captures independently of the
        // frozen detail and of physical output completion.
        if (std::ranges::any_of(current_->samples,
                                [](const auto& sample) { return sample && bool(sample->raw); })) {
          requested_.atlas = current_;
          if (!requested_.detail)
            RequestRender();
        }
        if (requested_.atlas == current_)
          settled_success_ = true;
        else {
          current_.reset();
          rollback_ = {};
        }
      }
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Rolls back a failed sample delivery while preserving the initiating error.
  void Deliver(std::uint64_t generation, auto&& delivery) {
    try {
      delivery();
    } catch (...) {
      try {
        Settle(generation, false);
      } catch (...) {
        // Keep the original delivery failure even if rollback exhausts a revision.
      }
      throw;
    }
  }

  /// Checks sample dimensions against the visualization device's pixel limits.
  [[nodiscard]] bool Oversize(const rfdetr::ValidationSampleView& sample) const noexcept {
    return sample.pixels.width > visual_.maximum_width ||
           sample.pixels.height > visual_.maximum_height;
  }

  /// Ignores stale deliveries and rolls back the pending generation on missing, oversized or
  /// otherwise unavailable preview pixels.
  void Capture(std::uint64_t generation, rfdetr::ValidationSampleView sample) {
    {
      std::scoped_lock lock(mutex_);
      if (!PendingGenerationLocked(generation))
        return;
    }
    if (!sample.pixels.preview_failure.empty() || (!sample.pixels.chw && !sample.pixels.rgb8) ||
        Oversize(sample)) {
      Settle(generation, false);
      return;
    }
    const auto capture = prepare_validation_capture(sample);
    EnsurePool();
    std::shared_ptr<const PredictionPreviewFrame> raw;
    {
      std::scoped_lock lock(pool_mutex_);
      raw = capture(*pool_);
    }
    Adopt(generation, sample, std::move(raw));
  }

  /// Installs the first capture for a selected index with validated labels and a ground-truth
  /// document. Unselected indices throw.
  void Adopt(std::uint64_t generation, const rfdetr::ValidationSampleView& sample,
             std::shared_ptr<const PredictionPreviewFrame> raw) {
    if (!raw || Oversize(sample)) {
      Settle(generation, false);
      return;
    }
    ValidationSampleMetadata metadata;
    metadata.available = true;
    metadata.pixel_extent = {sample.pixels.width, sample.pixels.height};
    metadata.source_extent = {sample.source_width, sample.source_height};
    metadata.content = {sample.content.offset_x, sample.content.offset_y,
                        sample.content.resized_width, sample.content.resized_height};
    if (!metadata.content.valid())
      metadata.content = {0U, 0U, sample.pixels.width, sample.pixels.height};
    const auto palette = mmltk::controller::annotation_class_palette(raw->classes().size());
    const auto labels = [&](std::span<const rfdetr::Prediction> predictions, bool ground_truth) {
      for (const auto& prediction : predictions) {
        const auto category = validation_category(*raw, prediction.class_reference,
                                                  "validation sample category is absent");
        const auto rgb =
            RenderedSample::Color(category, static_cast<int>(raw->classes().size()), ground_truth);
        metadata.labels.push_back({{{prediction.bbox_xyxy[0], prediction.bbox_xyxy[1]},
                                    {prediction.bbox_xyxy[2], prediction.bbox_xyxy[3]}},
                                   palette[category],
                                   rgb,
                                   static_cast<std::uint32_t>(category),
                                   ground_truth,
                                   prediction.score,
                                   raw->classes()[category],
                                   raw->Skeleton(prediction, ground_truth)});
      }
    };
    labels(raw->predictions(), false);
    labels(raw->ground_truth(), true);
    {
      std::scoped_lock lock(mutex_);
      if (!PendingGenerationLocked(generation))
        return;
      auto found = std::ranges::find_if(current_->samples, [&](const auto& slot) {
        return slot && slot->metadata.identity.generation != 0U &&
               slot->metadata.identity.dataset_index == sample.prediction.dataset_index;
      });
      if (found == current_->samples.end())
        throw std::logic_error("validation captured an unselected sample");
      if ((*found)->raw)
        return;  // A delivery identity owns one immutable sample.
      metadata.identity = (*found)->metadata.identity;
      auto document = raw->Document(
          contracts::WorkspaceResource::From("validation://sample", (*found)->content_identity),
          metadata.identity.dataset_index, true);
      auto captured = std::make_shared<Sample>();
      captured->metadata = std::move(metadata);
      captured->resize_mode = sample.resize_mode;
      captured->content_identity = (*found)->content_identity;
      captured->clean_revision = NextCleanRevision();
      captured->document = std::move(document);
      captured->raw = std::move(raw);
      *found = std::move(captured);
      current_->clean_revision = NextCleanRevision();
      if (!requested_.detail) {
        requested_.atlas = current_;
        RequestRender();
      }
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Issues a fresh clean pixel revision and rejects wraparound.
  std::uint64_t NextCleanRevision() {
    if (clean_frontier_ == std::numeric_limits<std::uint64_t>::max())
      throw contracts::FailedError("validation clean revisions exhausted");
    return ++clean_frontier_;
  }

  /// Marks composition dirty and budgets two draw attempts under a new request revision.
  void RequestRender() {
    if (request_revision_ == std::numeric_limits<std::uint64_t>::max())
      throw contracts::FailedError("validation composition revision exhausted");
    ++request_revision_;
    dirty_ = render_requested_ = true;
    attempts_remaining_ = 2U;
  }

  /// Freezes the displayed generation for a captured sample and rejects stale identities.
  void Select(ValidationSampleIdentity identity) {
    {
      std::scoped_lock lock(mutex_);
      if (!displayed_)
        throw contracts::InvalidIntentError("validation sample is not displayed");
      if (!displayed_->Captured(identity))
        throw contracts::InvalidIntentError("validation sample identity is stale");
      requested_.detail_atlas = displayed_;
      // An active different generation must not replace the selected incumbent
      // with a partial population when detail closes. Same-run capture remains
      // reachable through current_; settled useful atlases remain in atlas.
      if (current_ && !settled_success_ && current_->generation != identity.generation)
        requested_.atlas = rollback_.atlas;
      requested_.detail = identity;
      if (rollback_.atlas && rollback_.atlas->generation == identity.generation) {
        rollback_.detail = identity;
        rollback_.detail_atlas = displayed_;
      }
      RequestRender();
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Returns to the latest eligible grid and permits retry after exhausted draw attempts.
  void CloseDetail() {
    {
      std::scoped_lock lock(mutex_);
      // A pending close remains admitted through output waits and both draw
      // attempts. Only exhausted ordinary refusal permits an explicit retry.
      if (!requested_.detail && (!dirty_ || !image_.detail || attempts_remaining_ != 0U))
        return;
      if (current_ && requested_.detail && current_->generation == requested_.detail->generation)
        requested_.atlas = current_;
      requested_.ClearDetail();
      rollback_.ClearDetail();
      if (!requested_.atlas)
        return;
      RequestRender();
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Advances overlay selection identity only when the requested layers change.
  void SelectOverlays(ValidationOverlays overlays) {
    if (requested_.overlays == overlays)
      return;
    if (overlay_revision_ == std::numeric_limits<std::uint64_t>::max())
      throw contracts::FailedError("validation overlay revision exhausted");
    ++overlay_revision_;
    requested_.overlays = overlays;
  }

  /// Requests recomposition when display settings differ from the desired or visible result.
  void SetDisplay(contracts::ValidationDisplaySettings display) {
    {
      std::scoped_lock lock(mutex_);
      if (requested_.display == display && (!dirty_ || image_.display == display))
        return;
      requested_.display = display;
      if (!requested_.atlas)
        return;
      RequestRender();
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Updates requested layers and schedules drawing when an atlas is available.
  void SetOverlays(ValidationOverlays overlays) {
    {
      std::scoped_lock lock(mutex_);
      if (!dirty_ && image_.overlays == overlays)
        return;
      SelectOverlays(overlays);
      if (requested_.atlas)
        RequestRender();
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Draws a snapshot of up to six samples or one detail view. Retries ordinary draw failures once,
  /// then reverts overlays and rolls back failed replacement content.
  VisualRuntimeOwner::Notification Render(gpu::SystemImageRuntime& runtime, std::stop_token stop) {
    if (stop.stop_requested())
      return {};
    std::uint64_t attempt = 0U;
    try {
      std::shared_ptr<Set> set;
      std::optional<ValidationSampleIdentity> selected;
      ValidationOverlays overlays;
      contracts::ValidationDisplaySettings display;
      {
        std::scoped_lock lock(mutex_);
        if (!dirty_ || !render_requested_)
          return {};
      }
      gpu::SystemImageRuntime::CompletedOutput baseline;
      auto candidate = worker_.TryAcquireOutput(runtime, baseline);
      if (!candidate.valid())
        return {};
      // Copy only six immutable sample handles/metadata under the owner lock.
      auto drawing = std::make_shared<Set>();
      {
        std::scoped_lock lock(mutex_);
        set = requested_.ActiveAtlas();
        if (!set || !render_requested_)
          return {};
        selected = requested_.detail;
        overlays = requested_.overlays;
        display = requested_.display;
        *drawing = *set;
        attempt = request_revision_;
        render_requested_ = false;
      }
      const auto unit = std::min({64U, visual_.maximum_width / Atlas::atlas_unit_width,
                                  visual_.maximum_height / Atlas::atlas_unit_height});
      const auto cell_width = unit * Atlas::cell_aspect_width,
                 cell_height = unit * Atlas::cell_aspect_height;
      VisualExtent extent{unit * Atlas::atlas_unit_width, unit * Atlas::atlas_unit_height};
      ValidationImageMetadata image;
      image.content_identity = drawing->atlas_identity;
      image.detail = selected.has_value();
      image.selected = selected;
      image.overlays = overlays;
      image.display = display;
      auto clean_revision = drawing->clean_revision;
      const auto* detail = selected ? drawing->Captured(*selected) : nullptr;
      if (selected) {
        if (!detail)
          return {};
        extent = detail->metadata.pixel_extent;
        image.content_identity = detail->content_identity;
        image.document = detail->document->facts();
        clean_revision = detail->clean_revision;
      }
      std::array<PredictionPreviewComposition::Region, rfdetr::kValidationSampleCapacity> regions;
      std::size_t region_count = 0U;
      for (std::size_t index = 0; index < drawing->samples.size(); ++index) {
        const auto& sample = drawing->samples[index];
        if (!sample)
          continue;
        auto& metadata = image.samples[index];
        metadata = sample->metadata;
        if (!sample->raw || (detail && sample.get() != detail))
          continue;
        const auto contained = mmltk::backend::imaging::raster::contain_image(
            metadata.pixel_extent.width, metadata.pixel_extent.height, cell_width, cell_height);
        metadata.crop =
            selected ? VisualRegion{0U, 0U, extent.width, extent.height}
                     : VisualRegion{
                         static_cast<std::uint32_t>(index % Atlas::atlas_columns) * cell_width +
                             contained.x,
                         static_cast<std::uint32_t>(index / Atlas::atlas_columns) * cell_height +
                             contained.y,
                         contained.width, contained.height};
        regions[region_count++] = {sample->raw, metadata.crop};
      }
      PredictionPreviewComposition::Draw(runtime, candidate, extent,
                                         std::span(regions).first(region_count),
                                         PredictionPreviewComposition::Options::Validation(
                                             overlays, display.confidence_threshold, !selected),
                                         &preparation_);
      image.frame =
          visual_frame(ValidationSystem::visual_source::identity, extent, candidate.revision());
      image.frame.content = {0U, 0U, extent.width, extent.height};
      image.frame.clean_revision = clean_revision;
      if (detail) {
        image.frame.content = detail->metadata.content;
        image.frame.source_extent = detail->metadata.source_extent;
        image.frame.resize_mode = detail->resize_mode;
      }
      if (!visual_metadata_admitted(image))
        throw contracts::InvalidIntentError(
            "Validation image metadata exceeds the aggregate publication capacity");
      {
        std::scoped_lock lock(mutex_);
        if (attempt != request_revision_)
          return {};
      }
      static_cast<void>(runtime.CommitOutput(std::move(candidate)));
      return [this, attempt, drawing = std::move(drawing), image = std::move(image)]() mutable {
        {
          std::scoped_lock lock(mutex_);
          if (attempt != request_revision_)
            return;
          displayed_ = std::move(drawing);
          image_ = std::move(image);
          sample_selection_revision_ = attempt;
          dirty_ = false;
          if (current_ && settled_success_ && !image_.detail && requested_.atlas == current_ &&
              displayed_->clean_revision == current_->clean_revision) {
            current_.reset();
            rollback_ = {};
          }
        }
        Notify();
      };
    } catch (...) {
      const auto failure = std::current_exception();
      const auto context_failure = gpu::find_image_failure<gpu::CudaContextFailure>(failure);
      bool terminal_context = false;
      if (context_failure) {
        try {
          std::rethrow_exception(context_failure);
        } catch (const gpu::CudaContextFailure& error) {
          terminal_context = error.terminal();
        }
      }
      if (terminal_context || !retirement_->admission_open() ||
          gpu::is_image_execution_failure(failure)) {
        static_cast<void>(runtime.Retire(failure));
        throw;
      }
      // Proved ordinary draw failure leaves candidate rollback and the last
      // selected image with its original metadata in the healthy runtime.
      bool retry = false;
      {
        std::scoped_lock lock(mutex_);
        if ((attempt == 0U || attempt == request_revision_) && dirty_) {
          if (attempts_remaining_ != 0U)
            --attempts_remaining_;
          retry = attempts_remaining_ != 0U;
          render_requested_ = retry;
          if (!retry) {
            SelectOverlays(image_.overlays);
            // Selection and layout changes reuse the displayed population even
            // when the selected image has its own clean revision. Only newly
            // captured population content can reject the current replacement.
            const auto& failed_set = requested_.ActiveAtlas();
            const bool replacement = failed_set && (!displayed_ || failed_set->clean_revision !=
                                                                       displayed_->clean_revision);
            if (current_ && failed_set && failed_set->generation == current_->generation &&
                replacement) {
              RestoreIncumbent();
              retry = true;
            }
          }
        }
      }
      // One automatic retry per request. Refused overlay selection returns
      // to applied state; refused progressive capture schedules rollback.
      return [this, retry] {
        if (retry)
          static_cast<void>(worker_.NotifyContinuation());
        Notify();
      };
    }
  }

  /// Drains the visual worker and relinquishes retained sample and capture resources.
  void Shutdown() noexcept {
    worker_.StopAndWait();
    {
      std::scoped_lock lock(mutex_);
      current_.reset();
      displayed_.reset();
      requested_ = {};
      rollback_ = {};
    }
    {
      std::scoped_lock lock(pool_mutex_);
      pool_.reset();
      context_.reset();
    }
    worker_.FinishStoppedRetirement();
  }

  /// Protects sample populations, selection requests and published image metadata.
  mutable std::mutex mutex_;
  /// Serializes access to shared context and capture pool resources.
  mutable std::mutex pool_mutex_;
  /// Determines visual placement and maximum drawable sample dimensions.
  VisualDeviceSettings visual_;
  /// Notifies the controller when sample presentation changes.
  std::function<void()> changed_;
  /// Supplies capture transfer primitives for the isolated receiver.
  PredictionPreviewPool::TransferOperations transfers_;
  /// Caches resolved placement for the visual worker.
  std::optional<gpu::DeviceExecution> execution_;
  /// Retains the CUDA receiver shared by capture and composition.
  std::optional<gpu::DeviceContext> context_;
  /// Covers raw frame slots plus context construction and aggregate submission custody. Rollback
  /// retains raw handles while issuing a new output revision.
  std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement_ =
      std::make_shared<gpu::TerminalCudaRetirementOwner>(kValidationRawCapacity + 2U);
  /// Reuses unborrowed frames across simultaneously retained generations.
  std::unique_ptr<PredictionPreviewPool> pool_;
  /// Tracks the validation generation receiving new sample deliveries.
  std::shared_ptr<Set> current_;
  /// Pins the population corresponding to the currently published image.
  std::shared_ptr<Set> displayed_;
  /// Holds desired grid, detail, overlays and display policy.
  Composition requested_;
  /// Keeps the prior source selection recoverable until validation settles.
  Composition rollback_;
  /// Describes the last successfully published visual image.
  ValidationImageMetadata image_;
  /// Orders requested overlay changes independently of rendered frame availability.
  std::uint64_t overlay_revision_ = 0U;
  /// Rejects stale or repeated attempts to start a sample generation.
  std::uint64_t generation_frontier_ = 0U;
  /// Issues logical identities for distinct grids and individual samples.
  std::uint64_t content_frontier_ = 0U;
  /// Allocates revisions for changes in underlying pixel content.
  std::uint64_t clean_frontier_ = 0U;
  /// Reuses prepared cells across compatible output allocations.
  PredictionPreviewComposition preparation_;
  /// Distinguishes superseded rendering requests from the current demand.
  std::uint64_t request_revision_ = 0U;
  /// Identifies the last rendering request committed to the displayed sample state.
  std::uint64_t sample_selection_revision_ = 0U;
  /// Bounds ordinary rendering retries for the active request.
  unsigned attempts_remaining_ = 0U;
  /// Indicates that requested composition differs from committed output.
  bool dirty_ = false;
  /// Records pending work for the visual continuation.
  bool render_requested_ = false;
  /// Closes sample delivery after successful generation settlement.
  bool settled_success_ = false;
  /// Owns asynchronous grid and detail drawing and workspace publication.
  VisualRuntimeOwner worker_;
};

ValidationSamples::ValidationSamples(VisualDeviceSettings visual, std::function<void()> changed,
                                     PredictionPreviewPool::TransferOperations transfers)
    : impl_(std::make_unique<Impl>(visual, std::move(changed), transfers)) {
}

ValidationSamples::~ValidationSamples() = default;

void ValidationSamples::Begin(std::uint64_t generation, std::span<const std::uint32_t> indices) {
  impl_->Begin(generation, indices);
}

void ValidationSamples::Capture(std::uint64_t generation, rfdetr::ValidationSampleView sample) {
  impl_->Deliver(generation, [&] { impl_->Capture(generation, std::move(sample)); });
}

gpu::DeviceContext ValidationSamples::CaptureContext() {
  impl_->EnsurePool();
  std::scoped_lock lock(impl_->pool_mutex_);
  return *impl_->context_;
}

void ValidationSamples::Adopt(std::uint64_t generation, const rfdetr::ValidationSampleView& sample,
                              std::shared_ptr<const PredictionPreviewFrame> raw) {
  impl_->Deliver(generation, [&] { impl_->Adopt(generation, sample, std::move(raw)); });
}

void ValidationSamples::Settle(std::uint64_t generation, bool succeeded) {
  impl_->Settle(generation, succeeded);
}

void ValidationSamples::Select(ValidationSampleIdentity identity) {
  impl_->Select(identity);
}

void ValidationSamples::CloseDetail() {
  impl_->CloseDetail();
}

void ValidationSamples::SetDisplay(contracts::ValidationDisplaySettings display) {
  impl_->SetDisplay(display);
}

void ValidationSamples::SetOverlays(ValidationOverlays overlays) {
  impl_->SetOverlays(overlays);
}

ValidationSnapshot ValidationSamples::snapshot() const {
  std::scoped_lock lock(impl_->mutex_);
  ValidationSnapshot result;
  result.sample_selection_revision = impl_->sample_selection_revision_;
  frameworks::reflection::visit_record_fields<ValidationImageMetadata>(
      [&]<class Field>(const auto&) {
        constexpr auto member = std::meta::reflect_constant(Field::pointer);
        if constexpr (member != std::meta::reflect_constant(&ValidationImageMetadata::display) &&
                      member != std::meta::reflect_constant(&ValidationImageMetadata::samples)) {
          /// Matches an image fact to its type-checked snapshot destination at compile time.
          using Target =
              frameworks::reflection::matching_record_field_t<ValidationSnapshot, Field::pointer>;
          static_assert(std::same_as<typename Field::member_type, typename Target::member_type>);
          result.*Target::pointer = impl_->image_.*Field::pointer;
        }
      });
  result.overlay_selection = {impl_->overlay_revision_, impl_->requested_.overlays};
  for (std::size_t index = 0; index < impl_->image_.samples.size(); ++index) {
    if (impl_->displayed_ && impl_->displayed_->samples[index]) {
      result.sample_identities[index] = impl_->displayed_->samples[index]->metadata.identity;
      result.sample_available[index] = impl_->displayed_->samples[index]->metadata.available;
    }
  }
  return result;
}

std::optional<ValidationImageMetadata> ValidationSamples::ImageSnapshot(
    const VisualFrame& frame) const {
  std::scoped_lock lock(impl_->mutex_);
  return impl_->image_.frame == frame ? std::optional{impl_->image_} : std::nullopt;
}

VisualSourceObservation ValidationSamples::ObserveSource() const {
  std::scoped_lock lock(impl_->mutex_);
  const auto& frame = impl_->image_.frame;
  return {frame, frame.revision};
}

gpu::BorrowedImageProductReadView ValidationSamples::BorrowFrame() const {
  const auto frame = ObserveSource().frame;
  return borrow_matching_visual_product(frame, impl_->worker_);
}

VisualDocumentRead ValidationSamples::BorrowDocument(const VisualFrame& frame) const {
  std::shared_ptr<const VisualDocument> document;
  ValidationImageMetadata metadata;
  {
    std::scoped_lock lock(impl_->mutex_);
    if (!impl_->image_.detail || impl_->image_.frame != frame || !impl_->displayed_)
      return {};
    metadata = impl_->image_;
    for (const auto& sample : impl_->displayed_->samples)
      if (sample && sample->document && sample->document->facts() == metadata.document)
        document = sample->document;
  }
  if (!document)
    return {};
  auto read = borrow_visual_document(metadata, std::move(document),
                                     [this] { return impl_->worker_.Borrow(); });
  if (!read.image_metadata)
    throw std::runtime_error("validation document metadata cannot be projected");
  return read;
}

VisualRuntimeOwner& ValidationSamples::WorkspaceOwner() const noexcept {
  return impl_->worker_;
}

void ValidationSamples::Shutdown() noexcept {
  impl_->Shutdown();
}
}  // namespace mmltk::controller::detail
