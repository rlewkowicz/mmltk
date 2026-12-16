#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/controller/contracts/workspace_input.h"
#include "src/controller/presentation/visual_source_projection.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/annotation.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/data/loading/data_loading_options.h"
#include "src/controller/contracts/explore_filter.h"
#include "src/backend/imaging/explore/compiled_explore_export.h"
#include "src/backend/imaging/resample/image_resize.h"
#include "src/controller/contracts/integration_control.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/controller/presentation/visual_runtime.h"
#include "src/controller/presentation/visual_diagnostics.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/frameworks/gpu/image/image_workspace.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/frameworks/gpu/runtime/system_image_model.h"
#include "src/common/system/execution_policy.h"
#include "src/controller/presentation/visual_document.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::controller {
namespace services {
class RuntimeDiagnosticTarget;
}
class SettingsSystem;
inline constexpr std::size_t kExploreVisibleItemCapacity = 256U;
inline constexpr std::size_t kExploreLabelCapacity = kExploreVisibleItemCapacity * contracts::kAnnotationObjectCapacity;
inline constexpr std::size_t kExploreMaximumParallelism = 64U;
[[nodiscard]] std::size_t normalize_explore_parallelism(std::size_t requested);
[[nodiscard]] std::size_t normalize_explore_parallelism(std::size_t requested, const mmltk::common::system::ExecutionPlacement&);
enum class ExploreFailureKind : std::uint8_t { None, Operation, RuntimeInitialization, SelectedTransportUnavailable };
enum class ExploreViewportOutcome : std::uint8_t { Ready, VisibleCapacityExceeded, AtlasExtentExceeded };
enum class ExploreMode : std::uint8_t { Gallery, Detail };
enum class ExploreScrollDirection : std::uint8_t { Forward, Backward };
enum class ExploreNavigation : std::uint8_t { Previous, Next };
struct ExploreViewport final {
 bool operator==(const ExploreViewport&) const = default;
 VisualExtent extent{};
 std::uint32_t first_row = 0U;
 std::uint32_t row_count = 1U;
 std::uint32_t columns = 1U;
 [[nodiscard]] bool square_geometry() const noexcept {
  return extent.valid() && row_count != 0U && columns != 0U && extent.width % columns == 0U && extent.height % row_count == 0U && extent.width / columns == extent.height / row_count;
 }
 [[nodiscard]] bool valid() const noexcept { return square_geometry() && static_cast<std::uint64_t>(row_count) * columns <= kExploreVisibleItemCapacity; }
};
[[nodiscard]] constexpr std::uint32_t explore_atlas_card_extent(const ExploreViewport& viewport) noexcept {
 return std::max(1U, std::min(viewport.extent.width / std::max(1U, viewport.columns), viewport.extent.height / std::max(1U, viewport.row_count)));
}
struct ExploreOpen final {
 ExploreViewport viewport{};
 MMLTK_MAX_BYTES(4096U) std::string compiled_source;
 contracts::ExploreDatasetSource selection = contracts::ExploreDatasetSource::Custom;
};
struct ExploreViewportUpdate final {
 ExploreViewport viewport{};
 [[nodiscard]] bool valid() const noexcept { return viewport.square_geometry(); }
};
struct ExploreViewportResult final {
 ExploreViewportUpdate request{};
 ExploreViewportOutcome outcome = ExploreViewportOutcome::Ready;
};
struct ExploreSelect final {
 std::uint32_t compiled_index = 0U;
};
struct ExploreNavigate final {
 ExploreNavigation direction = ExploreNavigation::Next;
};
struct ExploreDatasetFacts final {
 std::uint64_t identity = 0U;
 // Population counts eligible images; compiled indices address physical slots.
 std::uint32_t image_count = 0U;
 std::uint32_t slot_count = 0U;
 std::uint32_t image_width = 0U;
 std::uint32_t image_height = 0U;
 ExploreClassCatalogIdentity class_catalog_identity = 0U;
 MMLTK_MAX_ITEMS(kExploreClassCapacity) std::vector<mmltk::backend::data::catalog::ClassName> class_names {};
 MMLTK_MAX_ITEMS(kExploreClassCapacity) std::vector<contracts::AnnotationColor> palette {};
 MMLTK_MAX_ITEMS(kExploreClassCapacity) std::vector<mmltk::backend::data::catalog::ClassKeypointSchema> keypoint_schemas {};
};
struct ExploreLabel final {
 contracts::AnnotationBox box{};
 std::uint16_t category = 0U;
 std::uint32_t compiled_index = 0U;
};
struct ExploreOrderFacts final {
 std::uint32_t matching_count = 0U;
 std::uint64_t shuffle_seed = 0U;
 MMLTK_MAX_ITEMS(kExploreVisibleItemCapacity) std::vector<std::uint32_t> visible_indices {};
};
[[nodiscard]] constexpr std::uint64_t explore_visible_indices_digest(const std::span<const std::uint32_t> visible_indices) noexcept {
 constexpr std::uint64_t offset = 14'695'981'039'346'656'037ULL;
 constexpr std::uint64_t prime = 1'099'511'628'211ULL;
 std::uint64_t digest = offset;
 const auto append = [&](const std::uint32_t value) {
  for (unsigned shift = 0U; shift != 32U; shift += 8U) {
   digest ^= (value >> shift) & 0xffU;
   digest *= prime;
  }
 };
 for (const auto compiled_index : visible_indices) append(compiled_index);
 append(static_cast<std::uint32_t>(visible_indices.size()));
 return digest;
}
struct ExploreAugmentationPreview final {
 bool operator==(const ExploreAugmentationPreview&) const = default;
 bool enabled = false;
 std::uint64_t seed = 0U;
};
struct ExploreDetailView final {
 bool show_original_dimensions = false;
};
struct ExploreAugmentationUpdate final {
 bool enabled = false;
};
struct ExploreDetailUpdate final {
 bool show_original_dimensions = false;
};
struct ExploreAtlasLayout final {
 std::uint32_t first_row = 0U;
 std::uint32_t row_count = 0U;
 std::uint32_t row_capacity = 0U;
 std::uint32_t row_origin = 0U;
 std::uint32_t columns = 0U;
 std::uint32_t card_extent = 0U;
 bool operator==(const ExploreAtlasLayout&) const = default;
};
struct ExploreGalleryReadiness final {
 std::uint64_t generation = 0U;
 ExploreAtlasLayout layout{};
 MMLTK_MAX_ITEMS(kExploreVisibleItemCapacity) std::vector<bool> slots {};
};
struct ExploreImageMetadata final {
 std::uint64_t revision = 0U;
 ExploreDatasetFacts dataset{};
 ExploreOrderFacts order{};
 // CLEANUP-IGNORE: Immutable completed-image metadata and mutable logical snapshots carry independently timed facts and different field
 // sets.
 ExploreGalleryReadiness gallery{};
 ExploreViewport viewport{};
 ExploreOverlay overlay{};
 ExploreDetailView detail{};
 ExploreAugmentationPreview augmentation{};
 // CLEANUP-IGNORE: Logical state and completed-image metadata are distinct reflection roots; project_record derives their mapping while their revisions settle independently.
 ExploreMode mode = ExploreMode::Gallery;
 std::optional<std::uint32_t> selected_image{};
 VisualFrame frame{};
 VisualDocumentFacts document{};
 contracts::AnnotationSceneContent scene{};
 MMLTK_MAX_ITEMS(kExploreLabelCapacity) std::vector<ExploreLabel> labels {};
};
enum class ExploreExportStatus : std::uint8_t { Idle, Running, Cancelling, Succeeded, Empty, Cancelled, Failed };
struct ExploreExportState final : backend::imaging::explore::ExploreExportProgress {
 std::uint64_t revision = 0U;
 ExploreExportStatus status = ExploreExportStatus::Idle;
 std::uint32_t total = 0;
 MMLTK_MAX_PATH_BYTES std::string dataset_path;
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string failure;
};
namespace control {
struct ExploreSnapshot {
 ExploreExportState dataset_export{};
 std::uint64_t revision = 0U;
 bool busy = false;
 // Replaceable display work remains admissible while its current product
 // is retained. Consumers must distinguish that retention from settlement.
 bool render_pending = false;
 bool cancellation_requested = false;
 bool ready = false;
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string failure {};
 ExploreFailureKind failure_kind = ExploreFailureKind::None;
 std::size_t nproc = 1U;
 VisualExtent maximum_atlas_extent{};
 ExploreDatasetFacts dataset{};
 ExploreOrderFacts order{};
 ExploreGalleryReadiness gallery{};
 ExploreViewport viewport{};
 std::optional<ExploreViewportResult> viewport_result{};
 ExploreFilter filter{};
 ExploreOverlay overlay{};
 ExploreAugmentationPreview augmentation{};
 ExploreDetailView detail{};
 ExploreMode mode = ExploreMode::Gallery;
 std::optional<std::uint32_t> selected_image{};
};
MMLTK_REFLECT_FIELDS(ExploreSnapshot)
}  // namespace control
struct ExploreSnapshot final : control::ExploreSnapshot {
 using control_type = control::ExploreSnapshot;
 VisualFrame frame{};
 VisualDocumentFacts document{};
 contracts::AnnotationSceneContent scene{};
 MMLTK_MAX_ITEMS(kExploreLabelCapacity) std::vector<ExploreLabel> labels {};
};
struct ExploreRenderPlan final {
 ExploreViewport viewport{};
 ExploreScrollDirection scroll_direction = ExploreScrollDirection::Forward;
 ExploreOverlay overlay{};
 ExploreMode mode = ExploreMode::Gallery;
 std::optional<std::uint32_t> selected_image{};
 mmltk::backend::models::rfdetr::GpuAugmentationConfig augmentation_config{};
 ExploreAugmentationPreview augmentation{};
 ExploreDetailView detail{};
 std::uint64_t dataset_identity = 0U;
 std::uint64_t generation = 0U;
 // Issued by ExploreSystem for native class/box/mask pixels, independently
 // of demand generations and presentation-only overlay fields.
 std::uint64_t semantic_identity = 0U;
};
struct ExploreOrderCandidate final {
 backend::imaging::explore::CompiledExploreSelection selection{};
 ExploreOrderFacts order{};
 std::uint64_t generation = 0U;
};
struct ExploreGalleryPublication final {
 std::uint64_t generation = 0U;
 ExploreAtlasLayout layout{};
 std::vector<bool> ready_slots{};
 std::size_t cumulative_tiles = 0U;
 std::size_t reused_tiles = 0U;
 std::size_t remaining_tiles = 0U;
 std::size_t active_pinned_bytes = 0U;
 std::size_t stale_discarded = 0U;
};
class ExploreDemand final {
public:
 explicit ExploreDemand(std::uint64_t initial) : generation(initial) {}
 void publish(std::uint64_t next) {
  std::stop_source previous{std::nostopstate};
  {
   std::lock_guard lock(mutex_);
   if (generation.load(std::memory_order_relaxed) == next) return;
   previous = std::exchange(active_, std::stop_source{});
   generation.store(next, std::memory_order_release);
  }
  // Only source-capacity wakes and the disk event descriptor subscribe.
  previous.request_stop();
 }
 [[nodiscard]] std::stop_token token(std::uint64_t expected) const {
  std::lock_guard lock(mutex_);
  if (generation.load(std::memory_order_acquire) == expected) return active_.get_token();
  std::stop_source stale;
  stale.request_stop();
  return stale.get_token();
 }
 std::atomic<std::uint64_t> generation;

private:
 mutable std::mutex mutex_;
 std::stop_source active_;
};
class ExploreDemandCheck final {
public:
 ExploreDemandCheck() noexcept = default;
 explicit ExploreDemandCheck(std::shared_ptr<const ExploreDemand> generation) noexcept : generation_(std::move(generation)) {}
 [[nodiscard]] bool operator()(std::uint64_t generation) const noexcept { return !generation_ || generation_->generation.load(std::memory_order_acquire) == generation; }
 [[nodiscard]] const std::atomic<std::uint64_t>* generation() const noexcept { return generation_ ? &generation_->generation : nullptr; }
 [[nodiscard]] std::stop_token token(std::uint64_t expected) const { return generation_ ? generation_->token(expected) : std::stop_token{}; }

private:
 // Never retain the system owner.
 std::shared_ptr<const ExploreDemand> generation_;
};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
enum class ExploreOutputChange : std::uint8_t { Initialize, Semantic, Unchanged };
// Renderer-owned physical high-water capacities. Host bytes cover retained
// cache meaning and render/scheduler metadata, not the compiled dataset, order,
// presentation documents, worker infrastructure, or allocator bookkeeping.
// Cache and descriptor bytes are subsets, not additions to device/pinned bytes.
struct ExploreStorageFootprint final {
 std::size_t host_bytes = 0U;
 std::size_t device_bytes = 0U;
 std::size_t pinned_bytes = 0U;
 std::size_t cache_device_bytes = 0U;
 std::size_t descriptor_bytes = 0U;
 std::size_t augmentation_device_bytes = 0U;
 std::size_t augmentation_pinned_bytes = 0U;
 std::size_t cache_cards = 0U;
};
class ExploreAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
 class GalleryReadySink final {
 public:
  GalleryReadySink() noexcept = default;
  explicit GalleryReadySink(std::function<void()> callback) : callback_(std::make_shared<const std::function<void()>>(std::move(callback))) {}
  [[nodiscard]] explicit operator bool() const noexcept { return callback_ != nullptr; }
  void operator()() const noexcept {
   if (!callback_) return;
   try {
    (*callback_)();
   } catch (...) {}
  }

 private:
  // CUDA completion-path copies retain only this shared immutable target
  // and therefore cannot allocate.
  std::shared_ptr<const std::function<void()>> callback_;
 };
 ~ExploreAlgorithm() override = default;
 [[nodiscard]] virtual bool UsesLoadingOptions(const mmltk::backend::data::DataLoadingOptions&) const { return true; }
 [[nodiscard]] virtual ExploreDatasetFacts Open(std::string_view, std::stop_token) = 0;
 [[nodiscard]] virtual ExploreOrderCandidate PrepareFilter(const ExploreFilter&, std::uint64_t, std::size_t, std::stop_token) = 0;
 virtual void Commit(ExploreOrderCandidate) noexcept = 0;
 virtual void AbortRenderGeneration() = 0;
 virtual void DiscardCandidate() = 0;
 virtual void Reset() = 0;
 [[nodiscard]] virtual ExploreOrderFacts Visible(ExploreViewport, const ExploreOrderCandidate* = nullptr) const = 0;
 [[nodiscard]] virtual bool Contains(std::uint32_t) const = 0;
 [[nodiscard]] virtual VisualExtent DetailExtent(const ExploreRenderPlan& plan) const { return plan.viewport.extent; }
 [[nodiscard]] virtual VisualExtent DetailSourceExtent(const ExploreRenderPlan&) const { return {}; }
 [[nodiscard]] virtual std::optional<mmltk::backend::imaging::resample::ImageResizeMode> DetailResizeMode(const ExploreRenderPlan&) const { return {}; }
 [[nodiscard]] virtual VisualRegion DetailContent(const ExploreRenderPlan&) const { return {}; }
 [[nodiscard]] virtual std::shared_ptr<const VisualDocument> Document() const { return {}; }
 [[nodiscard]] virtual std::vector<ExploreLabel> Labels() const { return {}; }
 [[nodiscard]] virtual std::optional<std::uint32_t> Adjacent(std::uint32_t, std::int64_t offset) const = 0;
 virtual void SetGalleryReadySink(GalleryReadySink) = 0;
 // Bind once during runtime construction, before any image ingress.
 virtual void SetCurrentDemand(ExploreDemandCheck) = 0;
 [[nodiscard]] virtual ExploreOutputChange OutputChange(const ExploreRenderPlan&, const ExploreOrderCandidate*) const = 0;
 [[nodiscard]] virtual ExploreStorageFootprint StorageFootprint() const { return {}; }
 // Logical candidate meaning follows the prepared GPU output. Commit this
 // publication before committing its order; discard an order only after
 // checked rollback. False means physical completion requires retirement.
 virtual void PrepareDetailOutput(mmltk::frameworks::gpu::ImageAllocation) noexcept = 0;
 virtual void PrepareOutputPublication(ExploreOutputChange, ExploreMode = ExploreMode::Gallery) = 0;
 virtual void CommitOutputPublication() noexcept = 0;
 [[nodiscard]] virtual mmltk::frameworks::gpu::ImageWorkspaceCoverage WorkspaceCoverage(const mmltk::frameworks::gpu::ImageWorkspaceObservation&) { return {}; }
 [[nodiscard]] virtual bool RollbackOutputPublication() noexcept = 0;
 [[nodiscard]] virtual ExploreGalleryPublication BeginGallery(
  const ExploreRenderPlan&, const ExploreOrderCandidate*, std::size_t, mmltk::frameworks::gpu::ImagePlaneView, mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;
 [[nodiscard]] virtual ExploreGalleryPublication AdvanceGallery() = 0;
 [[nodiscard]] virtual bool HasGalleryTiles() const = 0;
 [[nodiscard]] virtual ExploreGalleryPublication PublishGalleryTiles(mmltk::frameworks::gpu::ImagePlaneView, mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;
 virtual void RenderDetail(const ExploreRenderPlan&, std::size_t, mmltk::frameworks::gpu::ImagePlaneView,
  // CLEANUP-IGNORE: Explore rendering and its typed events are distinct from Upscale's snapshot and events.
  mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;
 // CLEANUP-IGNORE: ExploreAlgorithm is a sealed domain interface despite matching another class terminator.
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::LatestState}]] ExploreChanged final {
 control::ExploreSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::LatestState}]] ExploreExportChanged final {
 ExploreExportState snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] ExploreFailed final {
 control::ExploreSnapshot snapshot{};
 // CLEANUP-IGNORE: Explore failure fields and its direct source registration are canonical domain declarations, independent of Upscale.
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
 // CLEANUP-IGNORE: Explore source projection and direct input API retain their own canonical identity; execution is already shared.
};
class ExploreSystem final {
public:
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void Input(WorkspaceMouse);
 void SetInputPeer(std::uint64_t);
 using visual_source = VisualSourceProjection<ExploreSnapshot, PresentationSourceKind::Explore, mmltk::frameworks::reflection::member_path<&ExploreSnapshot::frame>,
  mmltk::frameworks::reflection::member_path<&ExploreSnapshot::revision>, ExploreImageMetadata>;
 using event_type = std::variant<ExploreChanged, ExploreExportChanged, ExploreFailed>;
 // CLEANUP-IGNORE: Explore construction retains its own generated system identity and runtime dependencies.
 ExploreSystem(SettingsSystem&, VisualDeviceSettings, std::size_t nproc, VisualRuntimeFactory, SystemEventSink<event_type> = {}, VisualDiagnosticSink = {});
 ~ExploreSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot Open(ExploreOpen);
 [[= contracts::reflection::direct::InteractionEndpoint{true}]] void UpdateViewport(ExploreViewportUpdate);
 // CLEANUP-IGNORE: Interaction-generation observation is not part of the later reflected intent sequence.
 [[nodiscard]] std::uint64_t LastInteractionGeneration() const;
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot UpdateFilter(ExploreFilterUpdate);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot UpdateOverlay(ExploreOverlay);
 // CLEANUP-IGNORE: Reroll is an independently identified reflected domain endpoint.
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot Reroll();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot UpdateAugmentation(ExploreAugmentationUpdate);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot RerollAugmentation();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot UpdateDetail(ExploreDetailUpdate);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot Select(ExploreSelect);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot Navigate(ExploreNavigate);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot CloseDetail();
 // CLEANUP-IGNORE: Stop is an independently identified Explore endpoint on the sealed facade.
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreExportState StartExport();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreExportState CancelExport();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ExploreSnapshot Stop() noexcept;
 void ExecutionSettingsChanged() noexcept;
 void Shutdown() noexcept;
 [[nodiscard]] bool stopped() const noexcept;
 [[= contracts::reflection::Snapshot{contracts::kAnnotationUiStateByteBudget}]] [[nodiscard]] ExploreSnapshot snapshot() const;
 [[nodiscard]] VisualSourceObservation ObserveSource() const;
 [[nodiscard]] bool VisitImageMetadata(const VisualSourceObservation&, std::function_ref<bool(const ExploreImageMetadata&)>) const;
 // CLEANUP-IGNORE: Explore owns its sealed image and workspace API; common behavior is supplied by the existing private runtime.
 [[nodiscard]] std::optional<ExploreImageMetadata> ImageSnapshot(const VisualFrame&) const;
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const;
 [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const;
 void RequestWorkspace(VisualWorkspaceRequest);
 [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
class ExploreAcceptanceGate final {
public:
 enum class PublicationStage : std::uint8_t { None, DescriptorsPrepared, ProductPrepared };
 struct ProductObservation final {
  bool released = false;
  std::weak_ptr<const void> artifact;
  std::size_t logical_size = 0U;
  std::size_t capacity_before = 0U;
  std::size_t capacity_after = 0U;
  std::size_t copied_entries = 0U;
 };
 // Test controls are installed before constructing the native runtime.
 void SetProductObserver(void*, void (*)(void*, ProductObservation) noexcept) noexcept;
 void ObserveProduct(ProductObservation) const noexcept;
 enum class SubmissionStage : std::uint8_t { Foreground, Background, Probe, BeforeCacheAdmission, CacheCleanSubmitted };
 void SetSubmissionObserver(void*, void (*)(void*, std::uintptr_t, SubmissionStage)) noexcept;
 void ObserveSubmission(std::uintptr_t, SubmissionStage) const;
 // Install before admitting reads; invoked outside the lane control mutex.
 void SetReadObserver(void*, void (*)(void*, std::uint64_t, std::uint32_t)) noexcept;
 void ObserveRead(std::uint64_t, std::uint32_t) const;
 void AwaitVisibleRead(std::uint64_t, std::uint32_t);
 // Construction-only acceptance receipt, invoked before the initial wait
 // without holding either the physical lane or gate control mutex.
 void SetInitialWaitObserver(void*, void (*)(void*, std::uint64_t)) noexcept;
 void FailNextPublicationAt(PublicationStage) noexcept;
 void CheckPublication(PublicationStage) const;
 void FailNextProbe() noexcept;
 void CheckProbe() const;
 enum class WaitResult : std::uint8_t {
  Proceed,
  Stale,
 };
 enum class ControlEvent : std::uint8_t {
  InitialWait = 0x80U,
  HeldWait = 0x81U,
  HeldProceed = 0x82U,
  HeldStale = 0x83U,
  Frontend = 0x84U,
  NativeCompletionHeld = 0x85U,
  NativeCapacityAvailable = 0x86U,
  VisibleReadHeld = 0x87U,
  PendingSupersessionHeld = 0x88U,
  FrontendRestartPrepared = 0x89U,
 };
 enum class ControlCommand : std::uint8_t {
  InitialRelease = 1U,
  ReleaseAll = 2U,
  ArmVisibleRead = 3U,
  HeldRelease = 4U,
  ReleaseVisibleRead = 5U,
  Advance = 8U,
  Redraw = 16U,
  ArmNativeCompletion = 32U,
  ReleaseNativeCompletion = 64U,
  ReleasePendingSupersession = 65U,
  ArtifactMutationReady = 66U,
  RestartFrontend = 67U,
  ReportFrontendFailure = 68U,
 };
 [[nodiscard]] std::uint64_t FrontendSequence() const noexcept;
 void SetCompletionCommand(std::function<bool(ControlCommand)>);
 struct ControlObservation;
 [[nodiscard]] bool ObserveControl(const ControlObservation&) noexcept;
 using FrontendCommand = std::function<bool(contracts::IntegrationControlReceipt)>;
 // Installed only by the explicit integration host. The descriptor reader
 // remains the sole receiver of parent commands throughout the session.
 void SetFrontendCommand(FrontendCommand);
 void SetDiagnostics(services::RuntimeDiagnosticTarget);
 // One acceptance-only redraw while initial reads remain held.
 void SetRedrawCommand(std::function<bool()>);
 [[nodiscard]] bool ObserveFrontend(const contracts::IntegrationControlReceipt&) noexcept;
 // Failed frontend observations append the canonical bounded failure text to this
 // header in the same socket packet. All other observations contain only the header.
 struct ControlObservation final {
  ControlEvent event = ControlEvent::InitialWait;
  std::uint64_t generation = 0U;
  std::uint64_t slot = 0U;
  std::uint64_t compiled_index = 0U;
  // Frontend observations carry the static failure source line here;
  // worker observations carry physical staging capacity.
  std::uint64_t staging_bytes = 0U;
  std::uint64_t source_high = 0U;
  std::uint64_t source_low = 0U;
  std::uint64_t transfer = 0U;
  std::uint64_t publication = 0U;
 };
 explicit ExploreAcceptanceGate(int command_descriptor);
 ~ExploreAcceptanceGate();
 ExploreAcceptanceGate(const ExploreAcceptanceGate&) = delete;
 ExploreAcceptanceGate& operator=(const ExploreAcceptanceGate&) = delete;
 void AdvanceGeneration(std::uint64_t generation) noexcept;
 [[nodiscard]] WaitResult AwaitInitialRelease(std::uint64_t generation);
 [[nodiscard]] WaitResult AwaitHeldCompletion(std::uint64_t generation, std::uint64_t slot, std::uint64_t compiled_index, std::uint64_t staging_bytes);
 [[nodiscard]] bool ClaimHeldCompletion();
 [[nodiscard]] bool ClaimTerminalReport();
 void Stop() noexcept;
 // Host teardown only; never call from a descriptor-reader callback.
 // Settles callbacks before their application systems may be destroyed.
 void StopAndJoin() noexcept;

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
struct ExploreNativeConfiguration final {
 std::size_t image_limit = 1'000'000U;
 mmltk::backend::data::DataLoadingOptions loading{};
 std::shared_ptr<ExploreAcceptanceGate> acceptance{};
 VisualDiagnosticSink diagnostics{};
};
[[nodiscard]] VisualRuntimeFactory make_native_explore_runtime_factory(VisualDeviceSettings, std::size_t,
 // CLEANUP-IGNORE: This native factory and canonical Explore registrations do not duplicate provider schemas.
 ExploreNativeConfiguration, std::optional<mmltk::frameworks::gpu::DeviceExecution> execution = {});
// CLEANUP-IGNORE: Explore's separately identified canonical types are not Annotation's reflection declarations.
MMLTK_REFLECT_ENUM(ExploreFailureKind)
MMLTK_REFLECT_ENUM(ExploreViewportOutcome)
MMLTK_REFLECT_ENUM(ExploreMode)
MMLTK_REFLECT_ENUM(ExploreNavigation)
MMLTK_REFLECT_FIELDS(ExploreViewport)
MMLTK_REFLECT_FIELDS(ExploreOpen)
MMLTK_REFLECT_FIELDS(ExploreViewportUpdate)
MMLTK_REFLECT_FIELDS(ExploreViewportResult)
MMLTK_REFLECT_FIELDS(ExploreSelect)
MMLTK_REFLECT_FIELDS(ExploreNavigate)
MMLTK_REFLECT_FIELDS(ExploreDatasetFacts)
MMLTK_REFLECT_FIELDS(ExploreLabel)
MMLTK_REFLECT_FIELDS(ExploreOrderFacts)
MMLTK_REFLECT_FIELDS(ExploreAugmentationPreview)
MMLTK_REFLECT_FIELDS(ExploreDetailView)
MMLTK_REFLECT_FIELDS(ExploreAugmentationUpdate)
MMLTK_REFLECT_FIELDS(ExploreDetailUpdate)
MMLTK_REFLECT_FIELDS(ExploreAtlasLayout)
MMLTK_REFLECT_FIELDS(ExploreGalleryReadiness)
MMLTK_REFLECT_FIELDS(ExploreImageMetadata)
MMLTK_REFLECT_ENUM(ExploreExportStatus)
MMLTK_REFLECT_FIELDS(ExploreExportState)
MMLTK_REFLECT_FIELDS(ExploreSnapshot)
MMLTK_REFLECT_FIELDS(ExploreChanged)
MMLTK_REFLECT_FIELDS(ExploreExportChanged)
MMLTK_REFLECT_FIELDS(ExploreFailed)
}  // namespace mmltk::controller
