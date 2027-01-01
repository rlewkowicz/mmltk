#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <meta>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include "controller/contracts/diagnostic_context.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "controller/services/diagnostics/runtime_diagnostic_span.h"
#include "frameworks/gpu/image/image_types.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::frameworks::gpu {
class ImageWorkspace;
}

namespace mmltk::controller {
/// Compile-time projections and shared worker machinery for visual producers.
namespace detail {
/// Checked annotation supplying the external event spelling for a visual operation.
struct VisualDiagnosticName final {
  /// Null-terminated storage for up to 96 bytes of event text.
  char value[97]{};

  /// Reject overlong names, missing terminators and embedded nulls at compile time.
  template <std::size_t Extent>
  consteval explicit VisualDiagnosticName(const char (&name)[Extent]) {
    static_assert(Extent > 0U);
    if (Extent - 1U >= sizeof(value))
      throw "visual diagnostic names allow at most 96 bytes";
    if (name[Extent - 1U] != '\0')
      throw "visual diagnostic names require a final null terminator";
    for (std::size_t index = 0U; index < Extent - 1U; ++index) {
      if (name[index] == '\0')
        throw "visual diagnostic names cannot contain embedded null bytes";
      value[index] = name[index];
    }
  }
};
}  // namespace detail
/// Dense operation keys with reflected diagnostic names shared across visual workers.
enum class VisualDiagnosticOperation : std::uint8_t {
  // CLEANUP-IGNORE: These distinct enum declarations and diagnostic aliases are the canonical reflected vocabulary,
  // not repeated mapping logic.
  /// A worker reported an exception with its owner and generation.
  WorkerFailure[[= detail::VisualDiagnosticName{"worker.failure"}]],
  /// Rendering finished for the observed product.
  RenderCompleted[[= detail::VisualDiagnosticName{"render.completed"}]],
  /// A visual document became available to its owner.
  DocumentOpened[[= detail::VisualDiagnosticName{"document.opened"}]],
  /// An edit changed the observed document state.
  DocumentEdited[[= detail::VisualDiagnosticName{"document.edited"}]],
  /// Model work reached its completion boundary.
  ModelCompleted[[= detail::VisualDiagnosticName{"model.completed"}]],
  /// A producer finished processing a frame.
  FrameCompleted[[= detail::VisualDiagnosticName{"frame.completed"}]],
  /// Output custody prevents immediate production of another frame.
  FrameOutputBusy[[= detail::VisualDiagnosticName{"frame.output_busy"}]],
  /// A published image carries a consumer timeline wait point.
  TimelineReady[[= detail::VisualDiagnosticName{"timeline.ready"}]],
  /// The observed image transfer finished on the reported copy path.
  CopyCompleted[[= detail::VisualDiagnosticName{"copy.completed"}]],
  /// A provisional image is available before final content arrives.
  PlaceholderPublished[[= detail::VisualDiagnosticName{"placeholder.published"}]],
  /// A tile batch entered the publication path.
  TileBatchPublishStarted[[= detail::VisualDiagnosticName{"tile.batch.publish.started"}]],
  /// Composition is beginning for a group of tiles.
  TileBatchComposeStarted[[= detail::VisualDiagnosticName{"tile.batch.compose.started"}]],
  /// Composition finished for the observed tile group.
  TileBatchComposeCompleted[[= detail::VisualDiagnosticName{"tile.batch.compose.completed"}]],
  /// Gallery device work reached successful settlement.
  GalleryGpuCompleted[[= detail::VisualDiagnosticName{"gallery.gpu.completed"}]],
  /// Gallery device processing reported a failure.
  GalleryGpuFailed[[= detail::VisualDiagnosticName{"gallery.gpu.failed"}]],
  /// A gallery image entered the read path.
  GalleryReadStarted[[= detail::VisualDiagnosticName{"gallery.read.started"}]],
  /// A gallery read was dispatched for asynchronous service.
  GalleryReadScheduled[[= detail::VisualDiagnosticName{"gallery.read.scheduled"}]],
  /// The gallery read returned to its consumer.
  GalleryReadCompleted[[= detail::VisualDiagnosticName{"gallery.read.completed"}]],
  /// Image data movement for a gallery request finished.
  GalleryTransferCompleted[[= detail::VisualDiagnosticName{"gallery.transfer.completed"}]],
  /// Composed tiles became available as a batch.
  TileBatchPublished[[= detail::VisualDiagnosticName{"tile.batch.published"}]],
  /// A new page destination was selected for browser negotiation.
  PresentationArenaAdvertised[[= detail::VisualDiagnosticName{"presentation.arena.advertised"}]],
  /// The host reserved a destination admission in its ledger.
  PresentationAdmissionEnqueued[
      [= detail::VisualDiagnosticName{"presentation.admission.enqueued"}]],
  /// The destination request reached the browser socket.
  PresentationAdmissionWritten[[= detail::VisualDiagnosticName{"presentation.admission.written"}]],
  /// The browser replied to a destination import request.
  PresentationImportOutcome[[= detail::VisualDiagnosticName{"presentation.import.outcome"}]],
  /// An active destination entered retirement after replacement or withdrawal.
  PresentationActiveWithdrawal[[= detail::VisualDiagnosticName{"presentation.active.withdrawal"}]],
  /// A pending destination entered retirement before promotion.
  PresentationCandidateWithdrawal[
      [= detail::VisualDiagnosticName{"presentation.candidate.withdrawal"}]],
  /// Producer read work was issued for the offered image.
  PresentationSourceReadSubmitted[
      [= detail::VisualDiagnosticName{"presentation.source.read_submitted"}]],
  /// The host reserved a producer allocation admission.
  PresentationSourceAdmissionEnqueued[
      [= detail::VisualDiagnosticName{"presentation.source.admission.enqueued"}]],
  /// The source request and accompanying handles reached the socket.
  PresentationSourceAdmissionWritten[
      [= detail::VisualDiagnosticName{"presentation.source.admission.written"}]],
  /// CUDA is about to import the browser’s synchronization handle.
  PresentationSourceTimelineImportStarted[
      [= detail::VisualDiagnosticName{"presentation.source.timeline_import.started"}]],
  /// The producer allocation has completed import setup.
  PresentationSourceReady[[= detail::VisualDiagnosticName{"presentation.source.ready"}]],
  /// The channel accepted a drop for a physical source.
  PresentationSourceWithdrawal[[= detail::VisualDiagnosticName{"presentation.source.withdrawal"}]],
  /// Local cleanup began for an acknowledged source retirement.
  PresentationSourceRetirementStarted[
      [= detail::VisualDiagnosticName{"presentation.source.retirement.started"}]],
  /// Local ownership resolved through release or handoff, with outcome recorded.
  PresentationSourceRetirement[[= detail::VisualDiagnosticName{"presentation.source.retirement"}]],
  /// Cleanup is waiting for remaining source callbacks and GPU work.
  PresentationSourceStreamSettlementStarted[
      [= detail::VisualDiagnosticName{"presentation.source.stream_settlement.started"}]],
  /// The source stream settlement step returned.
  PresentationSourceStreamSettlementCompleted[
      [= detail::VisualDiagnosticName{"presentation.source.stream_settlement.completed"}]],
  /// Cleanup entered release of device-side pixel scratch.
  PresentationSourceProbeDeviceReleaseStarted[
      [= detail::VisualDiagnosticName{"presentation.source.probe_device_release.started"}]],
  /// Device-side sample scratch cleanup returned.
  PresentationSourceProbeDeviceReleaseCompleted[
      [= detail::VisualDiagnosticName{"presentation.source.probe_device_release.completed"}]],
  /// Cleanup entered release of pinned sample storage.
  PresentationSourceProbeHostReleaseStarted[
      [= detail::VisualDiagnosticName{"presentation.source.probe_host_release.started"}]],
  /// Host-side sample storage cleanup returned.
  PresentationSourceProbeHostReleaseCompleted[
      [= detail::VisualDiagnosticName{"presentation.source.probe_host_release.completed"}]],
  /// Cleanup began destroying the source’s settled stream.
  PresentationSourceStreamDestructionStarted[
      [= detail::VisualDiagnosticName{"presentation.source.stream_destruction.started"}]],
  /// The source stream destruction step returned.
  PresentationSourceStreamDestructionCompleted[
      [= detail::VisualDiagnosticName{"presentation.source.stream_destruction.completed"}]],
  /// Cleanup began relinquishing shared publication storage and its event.
  PresentationSourceSignalReleaseStarted[
      [= detail::VisualDiagnosticName{"presentation.source.signal_release.started"}]],
  /// Frame notification resource cleanup returned.
  PresentationSourceSignalReleaseCompleted[
      [= detail::VisualDiagnosticName{"presentation.source.signal_release.completed"}]],
  /// Cleanup entered destruction of the imported semaphore owner.
  PresentationSourceTimelineDestructionStarted[
      [= detail::VisualDiagnosticName{"presentation.source.timeline_destruction.started"}]],
  /// Semaphore owner destruction returned.
  PresentationSourceTimelineDestructionCompleted[
      [= detail::VisualDiagnosticName{"presentation.source.timeline_destruction.completed"}]],
  /// The source is dropping its workspace reference and observing retirement.
  PresentationSourceWorkspaceReleaseStarted[
      [= detail::VisualDiagnosticName{"presentation.source.workspace_release.started"}]],
  /// Workspace cleanup resolved with success, failure or producer handoff.
  PresentationSourceWorkspaceReleaseCompleted[
      [= detail::VisualDiagnosticName{"presentation.source.workspace_release.completed"}]],
  /// The browser was signaled after publishing frame metadata.
  PresentationFrameEdge[[= detail::VisualDiagnosticName{"presentation.frame.edge"}]],
  /// A sampled pixel was observed at producer readiness.
  PresentationPixel[[= detail::VisualDiagnosticName{"presentation.pixel"}]],
  /// Diagnostic sampling began against the borrowed image plane.
  PresentationPixelProbeStarted[
      [= detail::VisualDiagnosticName{"presentation.pixel_probe.started"}]],
  /// Pixel observation work was queued on the source stream.
  PresentationPixelProbeSubmitted[
      [= detail::VisualDiagnosticName{"presentation.pixel_probe.submitted"}]],
  /// A sampled pixel was observed after browser release.
  PresentationPixelAfterRelease[
      [= detail::VisualDiagnosticName{"presentation.pixel_after_release"}]],
  /// Independent source bytes were sampled for comparison at readiness.
  PresentationPixelSourceCopyBeforeReady[
      [= detail::VisualDiagnosticName{"presentation.pixel_source_copy_before_ready"}]],
  /// Independent source bytes were sampled after browser use.
  PresentationPixelSourceCopyAfterRelease[
      [= detail::VisualDiagnosticName{"presentation.pixel_source_copy_after_release"}]],
  /// Cancellation was requested for the upscale worker.
  UpscaleStopRequested[[= detail::VisualDiagnosticName{"upscale.stop.requested"}]],
  /// A candidate became active after its first publication.
  PresentationReplacement[[= detail::VisualDiagnosticName{"presentation.replacement"}]],
  /// An arena’s physical lifetime reached retirement.
  PresentationRetirement[[= detail::VisualDiagnosticName{"presentation.retirement"}]],
  /// The presentation worker entered native progress processing.
  PresentationPumpStarted[[= detail::VisualDiagnosticName{"presentation.pump.started"}]],
  /// Native processing returned a progress disposition.
  PresentationPumpCompleted[[= detail::VisualDiagnosticName{"presentation.pump.completed"}]],
  /// The writer began servicing browser transport readiness.
  PresentationChannelPumpStarted[
      [= detail::VisualDiagnosticName{"presentation.channel.pump.started"}]],
  /// The browser transport service step returned.
  PresentationChannelPumpCompleted[
      [= detail::VisualDiagnosticName{"presentation.channel.pump.completed"}]],
  /// A changed destination or binding was reported to consumers.
  PresentationCapabilityPublished[
      [= detail::VisualDiagnosticName{"presentation.capability.published"}]],
  /// A submitted Vulkan release initiated native settlement tracking.
  PresentationReleaseWaitStarted[
      [= detail::VisualDiagnosticName{"presentation.release_wait.started"}]],
  /// The observed source release wait ended.
  PresentationReleaseWaitCompleted[
      [= detail::VisualDiagnosticName{"presentation.release_wait.completed"}]],
  /// Terminal browser evidence allowed an outstanding read to settle.
  PresentationTerminalReadCompleted[
      [= detail::VisualDiagnosticName{"presentation.terminal_read.completed"}]],
  /// An acquired read moved into terminal custody after peer loss.
  PresentationTerminalReadRetained[
      [= detail::VisualDiagnosticName{"presentation.terminal_read.retained"}]],
  /// Presentation began requesting a producer-owned image.
  PresentationSourceBorrowStarted[
      [= detail::VisualDiagnosticName{"presentation.source_borrow.started"}]],
  /// The producer access attempt ended, including deferred or superseded requests.
  PresentationSourceBorrowCompleted[
      [= detail::VisualDiagnosticName{"presentation.source_borrow.completed"}]],
  /// Asynchronous producer readiness entered completion tracking.
  PresentationReadySyncStarted[[= detail::VisualDiagnosticName{"presentation.ready_sync.started"}]],
  /// The readiness callback was observed by the writer.
  PresentationReadySyncCompleted[
      [= detail::VisualDiagnosticName{"presentation.ready_sync.completed"}]],
  /// A thumbnail no longer matched current demand and was dropped.
  StaleThumbnailDiscarded[[= detail::VisualDiagnosticName{"thumbnail.stale.discarded"}]],
  /// A controlled validation worker began servicing its lane.
  AcceptanceLaneStarted[[= detail::VisualDiagnosticName{"acceptance.lane.started"}]],
  /// Validation started reading compiled image data.
  AcceptanceCompiledRead[[= detail::VisualDiagnosticName{"acceptance.compiled.read.started"}]],
  /// The compiled image read returned to validation.
  AcceptanceCompiledReadCompleted[
      [= detail::VisualDiagnosticName{"acceptance.compiled.read.completed"}]],
  /// Validation entered the producer readiness update.
  AcceptanceReadyStateStarted[[= detail::VisualDiagnosticName{"acceptance.ready_state.started"}]],
  /// The observed readiness update returned.
  AcceptanceReadyStateCompleted[
      [= detail::VisualDiagnosticName{"acceptance.ready_state.completed"}]],
  /// The acceptance fixture began dispatching a readiness notice.
  AcceptanceReadySinkStarted[[= detail::VisualDiagnosticName{"acceptance.ready_sink.started"}]],
  /// The readiness notification callback returned.
  AcceptanceReadySinkCompleted[[= detail::VisualDiagnosticName{"acceptance.ready_sink.completed"}]],
  /// A controlled hold prevented immediate completion consumption.
  AcceptanceCompletionHeld[[= detail::VisualDiagnosticName{"acceptance.completion.held"}]],
  /// Validation lifted a held completion.
  AcceptanceCompletionReleased[[= detail::VisualDiagnosticName{"acceptance.completion.released"}]],
  /// The acceptance gate reached its final disposition.
  AcceptanceGateTerminal[[= detail::VisualDiagnosticName{"acceptance.gate.terminal"}]],
  /// Validation discarded a read invalidated by newer demand.
  AcceptanceStaleReadDiscarded[[= detail::VisualDiagnosticName{"acceptance.stale.read.discarded"}]],
  /// Validation identified a provisional image position.
  AcceptancePlaceholderSlot[[= detail::VisualDiagnosticName{"acceptance.placeholder.slot"}]],
  /// Validation observed completion of provisional content.
  AcceptancePlaceholderComplete[
      [= detail::VisualDiagnosticName{"acceptance.placeholder.complete"}]],
  /// Validation observed replacement of a provisional position.
  AcceptanceSlotPatched[[= detail::VisualDiagnosticName{"acceptance.slot.patched"}]],
  /// Augmentation inputs were prepared for a group of gallery items.
  ExploreAugmentationBatchPrepared[
      [= detail::VisualDiagnosticName{"explore.augmentation.batch.prepared"}]],
  /// One gallery image was prepared for augmentation.
  ExploreAugmentationImagePrepared[
      [= detail::VisualDiagnosticName{"explore.augmentation.image.prepared"}]],
  /// Overlay drawing inputs were prepared for gallery rendering.
  ExploreOverlayDescriptorsPrepared[
      [= detail::VisualDiagnosticName{"explore.overlay.descriptors.prepared"}]],
  /// Observed overlay bounds after applying image transforms.
  ExploreTransformedBounds[[= detail::VisualDiagnosticName{"explore.overlay.transformed_bounds"}]],
  /// Count of nonzero pixels in the observed semantic plane.
  ExploreSemanticPixels[[= detail::VisualDiagnosticName{"explore.semantic.nonzero_pixels"}]],
  /// Checksum of observed gallery image pixels.
  ExploreImagePixels[[= detail::VisualDiagnosticName{"explore.image.pixel_checksum"}]],
  /// Observed card dimensions and placement for layout diagnostics.
  ExploreCardGeometryProbe[[= detail::VisualDiagnosticName{"explore.card.geometry_probe"}]],
  /// Sampled pixel values from the observed gallery card.
  ExploreCardPixelSamples[[= detail::VisualDiagnosticName{"explore.card.pixel_samples"}]],
  /// Observed which overlays were chosen for a card.
  ExploreOverlaySelectionProbe[[= detail::VisualDiagnosticName{"explore.overlay.selection_probe"}]],
  /// Inspected a gallery card after rendering.
  ExploreRenderedCardProbe[[= detail::VisualDiagnosticName{"explore.card.rendered_probe"}]],
  /// Inspected rendered content across a card transition.
  ExploreRenderedTransitionProbe[[= detail::VisualDiagnosticName{"explore.card.transition_probe"}]],
  /// An Explore image was published with its frame revision, extent and demand generation.
  ExploreFramePublished[[= detail::VisualDiagnosticName{"explore.frame.published"}]],
  /// Prepared donor image descriptors for augmentation.
  ExploreDonorDescriptorsPrepared[
      [= detail::VisualDiagnosticName{"explore.donor.descriptors.prepared"}]],
  /// Follow-up work was scheduled on the gallery worker.
  ExploreContinuationSubmitted[[= detail::VisualDiagnosticName{"explore.continuation.submitted"}]],
  /// The gallery worker began the scheduled continuation.
  ExploreContinuationStarted[[= detail::VisualDiagnosticName{"explore.continuation.started"}]],
  /// Admission began for preparatory upscale work.
  UpscaleWarmAdmissionStarted[[= detail::VisualDiagnosticName{"upscale.warm.admission.started"}]],
  /// The upscale worker began preparing its runtime.
  UpscaleWarmRuntimeStarted[[= detail::VisualDiagnosticName{"upscale.warm.runtime.started"}]],
  /// The runtime preparation step returned.
  UpscaleWarmRuntimeCompleted[[= detail::VisualDiagnosticName{"upscale.warm.runtime.completed"}]],
  /// Observed progress at a selected stage of upscale execution.
  UpscaleExecutionCheckpoint[[= detail::VisualDiagnosticName{"upscale.execution.checkpoint"}]],
  /// Prefetched gallery data became available for consumption.
  ExplorePrefetchReady[[= detail::VisualDiagnosticName{"explore.prefetch.ready"}]],
  /// Record host, pinned and device storage in bytes, including cache and augmentation allocations.
  ExploreCacheStorage[[= detail::VisualDiagnosticName{"explore.cache.storage"}]],
  /// Recorded admission of a dataset for gallery use.
  ExploreDatasetAdmission[[= detail::VisualDiagnosticName{"explore.dataset.admission"}]],
  /// The gallery worker began opening the requested dataset.
  ExploreDatasetOpenStarted[[= detail::VisualDiagnosticName{"explore.dataset.open.started"}]],
  /// The dataset open operation returned.
  ExploreDatasetOpenCompleted[[= detail::VisualDiagnosticName{"explore.dataset.open.completed"}]],
  /// The gallery worker began collecting dataset summaries.
  ExploreDatasetSummariesStarted[
      [= detail::VisualDiagnosticName{"explore.dataset.summaries.started"}]],
  /// Collection of dataset summary information returned.
  ExploreDatasetSummariesCompleted[
      [= detail::VisualDiagnosticName{"explore.dataset.summaries.completed"}]],
  /// Reusable gallery storage expanded to meet demand.
  ExploreStorageGrown[[= detail::VisualDiagnosticName{"explore.storage.grown"}]],
  /// Observed image movement involving a cached entry.
  ExploreCacheTransfer[[= detail::VisualDiagnosticName{"explore.cache.transfer"}]],
  /// A gallery render was dispatched for execution.
  ExploreRenderSubmitted[[= detail::VisualDiagnosticName{"explore.render.submitted"}]],
  /// A diagnostic gallery observation encountered an error.
  ExploreProbeFailed[[= detail::VisualDiagnosticName{"explore.probe.failed"}]],
  /// A group of diagnostic observations entered device processing.
  ExploreProbeBatchSubmitted[[= detail::VisualDiagnosticName{"explore.probe.batch_submitted"}]],
  /// The gallery relinquished diagnostic sampling resources.
  ExploreProbeResourcesReleased[
      [= detail::VisualDiagnosticName{"explore.probe.resources_released"}]],
  /// The upscale owner accepted a new product request.
  UpscaleRequestAdmitted[[= detail::VisualDiagnosticName{"upscale.request.admitted"}]],
  /// The worker began servicing accepted upscale demand.
  UpscaleWorkerStarted[[= detail::VisualDiagnosticName{"upscale.worker.started"}]],
  /// An existing result satisfied the upscale request.
  UpscaleResultReused[[= detail::VisualDiagnosticName{"upscale.result.reused"}]],
  /// Inference was dispatched to the upscale model.
  UpscaleModelSubmitted[[= detail::VisualDiagnosticName{"upscale.model.submitted"}]],
  /// The upscale worker began transferring image data.
  UpscaleCopyStarted[[= detail::VisualDiagnosticName{"upscale.copy.started"}]],
  /// Observed dimensions of the image supplied to upscaling.
  UpscaleInputGeometry[[= detail::VisualDiagnosticName{"upscale.input.geometry"}]],
  /// Observed backing storage for the model input.
  UpscaleInputAllocation[[= detail::VisualDiagnosticName{"upscale.input.allocation"}]],
  /// Observed backing storage for the model result.
  UpscaleOutputAllocation[[= detail::VisualDiagnosticName{"upscale.output.allocation"}]],
  /// The upscale worker began acquiring output capacity.
  UpscaleOutputAdmissionStarted[
      [= detail::VisualDiagnosticName{"upscale.output.admission.started"}]],
  /// The output admission attempt returned its disposition.
  UpscaleOutputAdmissionCompleted[
      [= detail::VisualDiagnosticName{"upscale.output.admission.completed"}]],
  /// A synchronization dependency was queued for source access.
  PresentationSourceWaitSubmitted[
      [= detail::VisualDiagnosticName{"presentation.source.wait_submitted"}]],
  /// A workspace condition deferred publication until another wake.
  PresentationWorkspaceWait[[= detail::VisualDiagnosticName{"presentation.workspace.wait"}]],
  /// A producer reported progress servicing a display workspace request.
  PresentationWorkspaceService[[= detail::VisualDiagnosticName{"presentation.workspace.service"}]],
  /// An annotation redraw entered the worker queue.
  AnnotationRenderQueued[[= detail::VisualDiagnosticName{"annotation.render.queued"}]],
  /// The annotation worker began requesting a writable output.
  AnnotationOutputAcquireStarted[
      [= detail::VisualDiagnosticName{"annotation.output.acquire.started"}]],
  /// An annotation redraw could not acquire output storage.
  AnnotationOutputUnavailable[[= detail::VisualDiagnosticName{"annotation.output.unavailable"}]],
  /// Writable storage was obtained for annotation rendering.
  AnnotationOutputAcquired[[= detail::VisualDiagnosticName{"annotation.output.acquired"}]],
  /// An annotation result became available to readers.
  AnnotationRenderPublished[[= detail::VisualDiagnosticName{"annotation.render.published"}]],
};
MMLTK_REFLECT_ENUM(VisualDiagnosticOperation)
static_assert(frameworks::reflection::enum_values_match_positions<VisualDiagnosticOperation>(),
              "visual diagnostic operations require dense unique values starting at zero");

namespace detail {
/// Builds the unique operation-name table from checked enumerator annotations.
struct VisualDiagnosticNameMaterializer final {
  /// Require one unique nonempty event spelling per operation using ASCII letters, digits, periods
  /// or underscores.
  template <class Enum, class Reflection>
    requires std::is_same_v<Enum, VisualDiagnosticOperation>
  [[nodiscard]] consteval auto operator()() const {
    std::array<std::string_view, Reflection::enumerators.size()> names{};
    std::size_t index = 0U;
    template for (constexpr auto enumerator : Reflection::enumerators) {
      static_assert(mmltk::frameworks::reflection::reflected_annotation_count<enumerator>(
                        []<class Annotation> {
                          return std::is_same_v<Annotation, VisualDiagnosticName>;
                        }) == 1U,
                    "each visual diagnostic operation requires exactly one name annotation");
      template for (constexpr auto annotation :
                    mmltk::frameworks::reflection::reflected_annotations<enumerator>()) {
        /// Unqualified annotation type used to select the event spelling.
        using Annotation = std::remove_cvref_t<typename[:std::meta::type_of(annotation):]>;
        if constexpr (std::is_same_v<Annotation, VisualDiagnosticName>) {
          constexpr auto name = std::meta::extract<Annotation>(annotation);
          const std::string_view alias{name.value};
          if (alias.empty() || !std::all_of(alias.begin(), alias.end(), [](const char character) {
                return (character >= 'a' && character <= 'z') ||
                       (character >= 'A' && character <= 'Z') ||
                       (character >= '0' && character <= '9') || character == '.' ||
                       character == '_';
              }))
            throw "visual diagnostic names require nonempty alphanumeric, dot, or underscore text";
          names[index] = std::define_static_string(std::string_view{name.value});
        }
      }
      ++index;
    }
    auto sorted_names = names;
    std::sort(sorted_names.begin(), sorted_names.end());
    if (std::adjacent_find(sorted_names.begin(), sorted_names.end()) != sorted_names.end())
      throw "visual diagnostic names must be unique";
    return names;
  }
};

/// Static names indexed by the dense visual operation values.
inline constexpr auto kVisualDiagnosticNames =
    mmltk::frameworks::reflection::materialize<VisualDiagnosticOperation>(
        VisualDiagnosticNameMaterializer{});
}  // namespace detail

/// Borrow the reflected spelling or return empty for an unknown operation.
[[nodiscard]] constexpr std::string_view visual_diagnostic_event_name(
    const VisualDiagnosticOperation operation) noexcept {
  const auto index = static_cast<std::size_t>(operation);
  return index < detail::kVisualDiagnosticNames.size() ? detail::kVisualDiagnosticNames[index]
                                                       : std::string_view{};
}

/// One typed observation passed synchronously to visual diagnostics.
struct VisualDiagnosticFact final {
  /// Domain responsible for the observed work.
  contracts::DiagnosticOwner system = contracts::DiagnosticOwner::Explore;
  /// Reflected action selecting the external event name.
  VisualDiagnosticOperation operation = VisualDiagnosticOperation::WorkerFailure;
  /// CUDA ordinal for the observation, negative when unspecified.
  int device = -1;
  /// Operation-specific identity mapped to the runtime sequence.
  std::uint64_t generation = 0U;
  /// Primary numeric observation interpreted by the operation.
  std::uint64_t value = 0U;
  /// Secondary numeric observation, falling back to the copy path when zero.
  std::uint64_t detail = 0U;
  /// Transfer route used when no explicit detail is supplied.
  mmltk::frameworks::gpu::ImageCopyPath copy_path =
      mmltk::frameworks::gpu::ImageCopyPath::SameDevice;
  /// Structured provenance for source, workspace and related observations.
  contracts::DiagnosticContext context{};
  /// Borrowed message valid through synchronous diagnostic delivery.
  std::string_view failure_detail{};
};

/// Pair a starting observation with an identical context under the ending operation.
[[nodiscard]] inline auto visual_diagnostic_boundary(VisualDiagnosticFact begin,
                                                     const VisualDiagnosticOperation end) noexcept {
  auto completed = begin;
  completed.operation = end;
  return std::pair{begin, completed};
}

/// Borrowed synchronous callbacks with dynamic enablement and separate pixel-probe consent.
struct VisualDiagnosticSink final {
  /// Caller-owned callback state required throughout worker use.
  void* context = nullptr;
  /// Required nonthrowing receiver of individual observations.
  void (*write)(void*, VisualDiagnosticFact) noexcept = nullptr;
  /// Optional nonthrowing receiver borrowing an ordered span during delivery.
  void (*write_batch)(void*, std::span<const VisualDiagnosticFact>) noexcept = nullptr;
  /// Optional dynamic check invoked before collection and delivery.
  bool (*enabled)(void*) noexcept = nullptr;
  /// Allows additional GPU sampling when the sink is active.
  bool pixel_probes = false;

  /// Require callback storage, a receiver and any dynamic enablement check.
  [[nodiscard]] bool valid() const noexcept {
    return context != nullptr && write != nullptr && (!enabled || enabled(context));
  }

  /// Require explicit sampling permission and a currently active receiver.
  [[nodiscard]] bool pixel_probes_enabled() const noexcept { return pixel_probes && valid(); }

  /// Deliver a single observation only while enabled.
  void operator()(const VisualDiagnosticFact fact) const noexcept {
    if (valid())
      write(context, fact);
  }

  /// Borrow facts for one batch callback or deliver them individually in order.
  void WriteBatch(const std::span<const VisualDiagnosticFact> facts) const noexcept {
    if (!valid())
      return;
    if (write_batch != nullptr) {
      write_batch(context, facts);
      return;
    }
    for (const auto& fact : facts)
      write(context, fact);
  }

  /// Build an observation lazily when enabled and isolate collection exceptions.
  template <class Factory>
  void Emit(Factory&& factory) const noexcept {
    if (!valid())
      return;
    try {
      write(context, std::forward<Factory>(factory)());
    } catch (...) {
    }
  }
};

/// Project source identity, revisions and pixel geometry from an observation.
[[nodiscard]] contracts::DiagnosticSource visual_diagnostic_source(
    const VisualSourceObservation&) noexcept;
/// Attach observed GPU storage facts to an existing diagnostic context.
void observe_workspace_storage(contracts::DiagnosticContext&,
                               const mmltk::frameworks::gpu::ImageWorkspace&) noexcept;
/// Map typed visual evidence to a runtime event while retaining borrowed text.
[[nodiscard]] services::RuntimeDiagnosticFact visual_runtime_diagnostic(
    VisualDiagnosticFact) noexcept;

/// Carries diagnostic callbacks and provenance alongside a workspace request.
struct VisualWorkspaceDiagnostics final {
  /// Optional borrowed receiver for producer service observations.
  VisualDiagnosticSink sink{};
  /// Submission facts retained for correlation across workers.
  contracts::DiagnosticContext context{};
};

/// Borrow an active target through worker shutdown, retaining dynamic enablement and its initial
/// pixel sampling permission.
[[nodiscard]] inline VisualDiagnosticSink visual_diagnostic_sink(
    services::RuntimeDiagnosticTarget& target) noexcept {
  if (!target.valid())
    return {};
  return {
    .context = &target,
    .write =
        [](void* context, VisualDiagnosticFact fact) noexcept {
          static_cast<services::RuntimeDiagnosticTarget*>(context)->write(
              visual_runtime_diagnostic(fact));
        },
    .write_batch =
        [](void* context, const std::span<const VisualDiagnosticFact> facts) noexcept {
          constexpr std::size_t capacity = 25U;
          auto& runtime_target = *static_cast<services::RuntimeDiagnosticTarget*>(context);
          if (facts.size() > capacity) {
            for (const auto& fact : facts)
              runtime_target.write(visual_runtime_diagnostic(fact));
            return;
          }
          std::array<services::RuntimeDiagnosticFact, capacity> runtime_facts;
          std::ranges::transform(facts, runtime_facts.begin(), visual_runtime_diagnostic);
          runtime_target.write_batch({runtime_facts.data(), facts.size()});
        },
    .enabled =
        [](void* context) noexcept {
          return static_cast<services::RuntimeDiagnosticTarget*>(context)->valid();
        },
    .pixel_probes = target.pixel_probes_enabled(),
  };
}

/// Emit a gated worker error with borrowed detail and optional generation.
void report_visual_worker_failure(VisualDiagnosticSink, contracts::DiagnosticOwner, int,
                                  std::string_view, std::uint64_t generation = 0U) noexcept;
/// Maximum encoded bytes retained in a visual failure message.
inline constexpr std::size_t kVisualFailureByteCapacity = 1024U;
/// Use fallback text when needed, replace invalid UTF-8 bytes and truncate at a complete code
/// point.
[[nodiscard]] std::string visual_failure_detail(std::exception_ptr, std::string_view fallback);

/// Move an event into the receiver and disable that receiver if delivery throws.
template <class Sink, class Event>
void publish_visual_event_noexcept(Sink& sink, Event event) noexcept {
  if (!sink)
    return;
  try {
    sink(std::move(event));
  } catch (...) {
    sink = {};
  }
}
}  // namespace mmltk::controller
