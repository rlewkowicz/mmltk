#pragma once
#include "backend/media/capture/video_device_link.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/media/live/live_display_settings.h"
#include "backend/media/live/live_dispatch.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/capture/source_rate.h"
#include "backend/media/capture/capture_types.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/media/capture/status.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <atomic>
#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace mmltk::backend::media::live {
/// Uses the imaging subsystem's pixel dimensions for source and receiver bounds.
using imaging::VisualExtent;
/// Uses the shared pixel rectangle for crop locations and sampled extents.
using imaging::VisualRegion;
/// Describes provider readiness for a model slot or the active configuration.
enum class LiveModelPhase : std::uint8_t {
  /// Indicates that no provider is currently requested or enabled.
  Disabled,
  /// Marks provider installation or reconfiguration in progress.
  Preparing,
  /// Permits analysis by an installed provider or compatible routed subset.
  Ready,
  /// Reports a configuration or execution error preventing normal model use.
  Failed
};

/// Combines latest and windowed intervals with explicit counts so zero-duration samples remain
/// observable.
struct LiveTimingValue final {
  /// Gives the latest interval in milliseconds when available.
  std::optional<double> latest_ms{};
  /// Gives the mean interval of the reported window in milliseconds.
  double average_ms{};
  /// Counts observations contributing to the mean, including completed zero-length intervals.
  std::uint64_t samples{};
  /// Marks a latest value derived from an estimated timing boundary.
  bool latest_estimated{};
  /// Indicates that the interval average includes estimated observations.
  bool average_estimated{};
  /// Compare interval values, sample count and both timing quality indicators.
  bool operator==(const LiveTimingValue&) const = default;
};
/// Describes the display feedback available for a Live presentation.
enum class LivePresentationStatus : std::uint8_t {
  /// Awaits usable feedback on the active surface.
  Waiting,
  /// Identifies a directly timed display presentation.
  Presented,
  /// Reports presentation using an estimated time.
  Estimated,
  /// Marks an output discarded before confirmed presentation.
  Discarded,
  /// Indicates feedback that cannot be paired with a known product.
  Unmatched,
  /// Reports a presentation timestamp on an unsupported clock.
  UnsupportedClock,
  /// Marks a surface that is no longer visible.
  Hidden,
  /// Indicates missing presentation evidence that can invalidate timing windows.
  Lost
};

/// Correlates a display event or observation gap with a capture session and output.
struct LivePresentationFeedback final {
  /// Identifies the source session to which the feedback belongs.
  std::uint64_t capture_session{};
  /// Links feedback to the receiver product submitted for display.
  std::uint64_t product_revision{};
  /// Carries presentation time on the monotonic timeline in nanoseconds when available.
  std::uint64_t monotonic_ns{};
  /// Distinguishes measured or estimated presentation from discard, loss or unavailable timing.
  LivePresentationStatus status{};
  /// Identifies the presentation peer generation used to correlate observations.
  std::uint64_t peer_epoch{};
  /// Orders texture updates within the active display surface.
  std::uint64_t texture{};
  /// Marks the start of a potentially missing feedback range in monotonic nanoseconds.
  std::uint64_t first_observed_ns{};
  /// Marks the end of the observed loss range in monotonic nanoseconds.
  std::uint64_t last_observed_ns{};
  /// Distinguishes display surface generations across replacements.
  std::uint32_t surface{};
  /// Links the display feedback to the associated presentation publication.
  std::uint64_t publication{};
};
MMLTK_REFLECT_FIELDS(LivePresentationFeedback)

/// Measures delay at frame selection while preserving the selected image's own timestamps.
struct LivePacing final {
  /// Counts processed decision intervals between the newest and selected frames.
  std::uint32_t frames{};
  /// Gives the desired delay in processed frames for currently visible tracked objects.
  std::uint32_t requested_frames{};
  /// Counts intervening source arrivals, which may exceed the processed delay.
  std::uint64_t source_frames{};
  /// Measures elapsed time in milliseconds between the selected and selecting decisions.
  double delay_ms{};
  /// Marks a requested history depth constrained by retention capacity or refusal.
  bool limited{};
  /// Compare actual and requested depth, source gap, elapsed delay and capacity status.
  bool operator==(const LivePacing&) const = default;
};
MMLTK_REFLECT_FIELDS(LivePacing)

/// Combines interval measurements with current display freshness and presentation quality.
struct LiveTiming final {
  /// Measures consecutive validated source arrival intervals.
  LiveTimingValue between{};
  /// Measures elapsed time from source arrival to detector start.
  LiveTimingValue before{};
  /// Measures the physical detector interval across crop executions.
  LiveTimingValue detector{};
  /// Measures detector completion to receiver product readiness while following.
  LiveTimingValue post{};
  /// Measures receiver product readiness to first presentation.
  LiveTimingValue screen{};
  /// Measures source arrival to the end of detector execution.
  LiveTimingValue source_to_detector{};
  /// Measures arrival to the first committed product for that source.
  LiveTimingValue source_to_product{};
  /// Measures arrival to the first observed display of the source.
  LiveTimingValue source_to_display{};
  /// Marks the reported timing window's end in steady-clock nanoseconds.
  std::uint64_t window_end_ns{};
  /// Identifies the session owning the current arrival timeline.
  std::uint64_t source_session{};
  /// Records the most recent validated source arrival ordinal.
  std::uint64_t newest_ordinal{};
  /// Averages consecutive arrival gaps in milliseconds since interval tracking reset.
  std::optional<double> mean_interval_ms{};
  /// Identifies a model with display evidence in the reported window or zero if unavailable.
  std::uint64_t displayed_model_generation{};
  /// Marks feedback loss that invalidates display sample counts for this window.
  bool screen_window_incomplete{};
  /// Reports how many arrivals separate the currently displayed source from the newest.
  std::optional<std::uint64_t> display_frames_behind{};
  /// Carries selection delay for the currently observed display generation.
  LivePacing pacing{};
  /// Reports the current surface's presentation feedback state.
  LivePresentationStatus presentation = LivePresentationStatus::Waiting;
  /// Compare interval evidence, display freshness and playback state.
  bool operator==(const LiveTiming&) const = default;
};

/// Combines rolling latency and rate measurements with drop counters and presentation timing.
struct LivePerformance final {
  /// Sets the 15-observation capacity for rolling latency averages and completion rates.
  std::uint32_t window_size = 15;
  /// Counts strictly positive production-to-ready spans in the rolling capture window.
  std::uint32_t capture_samples{};
  /// Counts positive production-to-receipt intervals when a receipt clock is supplied.
  std::uint32_t source_samples{};
  /// Counts positive receipt-to-ready intervals retained for transfer timing.
  std::uint32_t upload_samples{};
  /// Counts positive host-observed provider execution intervals.
  std::uint32_t inference_samples{};
  /// Counts positive production-to-decision intervals contributing to total latency.
  std::uint32_t total_samples{};
  /// Reports mean production-to-GPU-readiness time in milliseconds.
  double capture_ms{};
  /// Reports mean production-to-receipt latency in milliseconds.
  double source_ms{};
  /// Reports mean receipt-to-GPU-readiness time in milliseconds.
  double upload_ms{};
  /// Reports mean host-observed provider duration in milliseconds.
  double inference_ms{};
  /// Reports mean elapsed milliseconds from source production through decision readiness.
  double total_ms{};
  /// Measures completed capture readiness events per second.
  double capture_fps{};
  /// Measures completed decision cadence in frames per second.
  double detection_fps{};
  /// Records the latest cumulative drop count reported by the capture source.
  std::uint64_t capture_dropped{};
  /// Counts frames lost while entering the processing pipeline.
  std::uint64_t ingress_dropped{};
  /// Counts analysis inputs lost to replacement, staleness, capacity pressure, interrupted
  /// preparation or abandoned dispatch.
  std::uint64_t model_dropped{};
  /// Reports fresh analyzed source commits per second, excluding held selections and repeated
  /// frames.
  double producer_fps{};
  /// Reports mean age in milliseconds from production to commit of a fresh analyzed source.
  double producer_ms{};
  /// Counts measured ages of newly committed producer frames.
  std::uint32_t producer_samples{};
  /// Carries source, detector and display interval evidence for this snapshot.
  LiveTiming timing{};
  /// Compare rolling metrics, drop totals and presentation evidence.
  bool operator==(const LivePerformance&) const = default;
};

/// Defines source freshness independently of timing collection or retained Hold access.
struct LiveSourceOrder {
  /// Identifies the current arrival session or zero before any source is installed.
  std::uint64_t session{};
  /// Marks the highest validated source ordinal within the session.
  std::uint64_t ordinal{};

  /// Allow up to ten arrivals of residual lag after subtracting only a valid selected playback gap,
  /// accepting uninitialized order.
  [[nodiscard]] bool admits(capture::SourceArrival input, LivePacing pacing = {}) const noexcept {
    if (!session)
      return true;
    if (session != input.session || !input.ordinal || input.ordinal > ordinal)
      return false;
    const auto age = ordinal - input.ordinal;
    // A playback frame was admitted unadjusted. Only its actual distance to
    // the fresh decision selecting it can be removed at downstream gates.
    if (!pacing.frames)
      return !pacing.source_frames && age <= kMaximumLiveFrameLag;
    return pacing.frames <= kLiveTrackingHistory && pacing.source_frames >= pacing.frames &&
           pacing.source_frames <= age && age - pacing.source_frames <= kMaximumLiveFrameLag;
  }

  /// Compare the session and newest ordinal as one freshness marker.
  bool operator==(const LiveSourceOrder&) const = default;
};

/// Lets a capture writer advance freshness and an analyzer withdraw its generation while native
/// commit reads without either owner's lock. Report validated arrivals even when no image is
/// available for delivery.
class LiveSourceProgress final {
  /// Publishes the active source session across worker threads.
  std::atomic_uint64_t session_{};
  /// Tracks the greatest validated arrival ordinal since the session changed.
  std::atomic_uint64_t newest_{};
  /// Identifies the installed model admission or zero after withdrawal.
  std::atomic_uint64_t generation_{};

public:
  /// Advance freshness for every validated arrival even if no image is offered, resetting on
  /// session change.
  void arrived(capture::SourceArrival arrival) noexcept {
    if (session_.load() != arrival.session) {
      newest_.store(0);
      session_.store(arrival.session);
    }
    newest_.fetch_max(arrival.ordinal);
  }

  /// Publish an eligible model generation or withdraw admission with zero.
  void install(std::uint64_t generation) noexcept { generation_.store(generation); }

  /// Snapshot arrival order and return a zero ordinal when a concurrent session change is observed.
  [[nodiscard]] LiveSourceOrder latest() const noexcept {
    const auto session = session_.load();
    const auto ordinal = newest_.load();
    const auto current = session_.load();
    return {current, session == current ? ordinal : 0};
  }

  /// Require a known source session and the same nonzero model generation before and after the
  /// playback-adjusted freshness check.
  [[nodiscard]] bool admits(capture::SourceArrival input, std::uint64_t generation,
                            LivePacing pacing = {}) const noexcept {
    if (!generation || generation_.load() != generation)
      return false;
    const auto order = latest();
    return order.session && order.admits(input, pacing) && generation_.load() == generation;
  }
};

/// Reports independent readiness and output capabilities for one model position.
struct LiveModelSlotState {
  /// Marks this provider as disabled, preparing, ready or failed.
  LiveModelPhase phase = LiveModelPhase::Disabled;
  /// Describes a preparation, routing or execution problem specific to this slot.
  std::string error{};
  /// Indicates available mask output for this provider.
  bool has_masks{};
  /// Indicates that the provider supports joint predictions.
  bool has_keypoints{};
  /// Retains the slot's original class meaning and artifact evidence.
  ml::runtime::AnalysisCatalog catalog{};
  /// Compare provider availability, diagnostics, heads and catalog.
  bool operator==(const LiveModelSlotState&) const = default;
};

/// Reports aggregate analyzer readiness alongside individual slot and dispatch evidence.
struct LiveModelState {
  /// Describes whether the current model configuration can accept input.
  LiveModelPhase phase = LiveModelPhase::Disabled;
  /// Reports a configuration failure or refusal for the active generation.
  std::string error{};
  /// Marks mask support across active ready routes.
  bool has_masks{};
  /// Marks joint support across active ready routes.
  bool has_keypoints{};
  /// Identifies the ready model admission used to validate completed frames.
  std::uint64_t generation{};
  /// Supplies the latest capture, analysis and display metrics.
  LivePerformance performance{};
  /// Defines class meaning after routing compatible active models.
  ml::runtime::AnalysisCatalog catalog{};
  /// Describes selected tensor preprocessing and graph launch eligibility.
  LiveDispatch dispatch{};
  /// Shares current source freshness and generation checks with commit consumers.
  std::shared_ptr<const LiveSourceProgress> progress{};
  /// Preserves individual provider outcomes when only part of the configuration can run.
  std::array<LiveModelSlotState, kLiveModelSlots> slots{};
  /// Compare model facts including shared progress identity, per-slot state and performance.
  bool operator==(const LiveModelState&) const = default;
};
/// Governs source selection, preview editing and active processing.
enum class LiveCaptureMode : std::uint8_t {
  /// Awaits the user's choice of a screen source.
  Selecting,
  /// Displays full-source preview for adjusting crop placements.
  Editing,
  /// Uses the committed source layout for analysis and presentation.
  Processing,
  /// Awaits usable geometry or reconnection from an authorized source.
  WaitingForSource,
  /// Marks a capture error that prevents normal processing.
  Failed
};

/// Requests a geometry-bound layout with optional model and class assignments.
struct LiveCrop final {
  /// Must match the currently editable source coordinate revision.
  LiveGeometryIdentity identity{};
  /// Supplies positive source-space rectangles, empty for full source, with overlap permitted only
  /// across different model slots.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<VisualRegion> regions {};
  /// Optionally assigns each crop to a model and class subset in rectangle order.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<LiveCropRoute> routes {};
  /// Binds requested model slots to the settings membership version checked during reservation.
  std::uint64_t live_membership_version{};
};

/// Request transition from active processing to full-source crop editing.
struct BeginLiveCrop {};

/// Leave editing or suppress initial editing before the first session, refusing cancellation while
/// a crop refusal persists.
struct CancelLiveCrop {};

/// Restore the single previous layout for a matching processing geometry.
struct UndoLiveCrop {
  /// Prevents applying a saved undo to a different coordinate revision.
  LiveGeometryIdentity identity{};
};

/// Carries one begin, commit, cancel or undo operation for the capture owner.
using LiveCropCommand = std::variant<BeginLiveCrop, LiveCrop, CancelLiveCrop, UndoLiveCrop>;

/// Snapshots transport, source geometry and current, default or rejected crop choices.
struct LiveCaptureFacts final {
  /// Identifies screen, phone or video-device input.
  LiveSource source = LiveSource::Screen;
  /// Determines which crop operations and presentation path are currently available.
  LiveCaptureMode mode = LiveCaptureMode::Selecting;
  /// Identifies the source session and pixel coordinate revision.
  LiveGeometryIdentity identity{};
  /// Gives the full source dimensions in pixels.
  VisualExtent source_extent{};
  /// Limits the dimensions of the enclosing sampled rectangle to source and receiver capacity.
  VisualExtent maximum_crop{};
  /// Describes the source-space rectangle enclosing all admitted crops.
  VisualRegion committed{};
  /// Provides the preferred centered crop clipped to the available pixel dimensions.
  VisualRegion default_crop{};
  /// Retains a single previous sampling rectangle for undo.
  std::optional<VisualRegion> previous_crop{};
  /// Describes negotiated and effective source rates.
  capture::SourceCadence cadence{};
  /// Reports connection details for an attached video device.
  capture::VideoDeviceLink link{};
  /// Names the selected camera transport when one has been established.
  std::optional<capture::CaptureTransport> transport{};
  /// Identifies the selected screen transfer path.
  std::optional<capture::DesktopTransport> desktop_transport{};
  /// Reports the most recently observed desktop frame backing kind.
  std::optional<capture::ScreenStorage> desktop_storage{};
  /// Distinguishes an explicit transport qualification run from ordinary capture.
  bool qualification_run{};
  /// Marks an active verified transport independently of a qualification attempt.
  bool route_verified{};
  /// Reports whether the capture source has an active HDMI signal.
  bool active_hdmi{};
  /// Keeps up to 512 bytes explaining a declined transport choice.
  MMLTK_MAX_BYTES(512U) std::string transport_refusal {};
  /// Publish desktop transfer facts, marking direct DMA-BUF storage verified outside qualification
  /// and retaining ordinary-route refusal details.
  void desktop_route(bool direct, bool qualifying, std::optional<capture::ScreenStorage> storage,
                     std::string refusal);
  /// Names the negotiated or observed source pixel format.
  MMLTK_MAX_NAME_BYTES std::string pixel_format{};
  /// Carries up to 96 bytes of phone pairing information while available.
  MMLTK_MAX_BYTES(96U) std::string phone_pairing {};
  /// Carries the phone peer fingerprint within a 64-byte bound.
  MMLTK_MAX_BYTES(64U) std::string phone_fingerprint {};
  /// Gives the encoded phone image dimensions in pixels.
  VisualExtent phone_encoded{};
  /// Lists admitted source rectangles including the explicit bounds of a full-source selection.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<VisualRegion> regions {};
  /// Stores the resolved saved layout for the current source dimensions.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions)
  std::vector<VisualRegion> default_regions{};
  /// Retains the prior rectangle list for one undo operation.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions)
  std::vector<VisualRegion> previous_regions{};
  /// Pairs admitted rectangles with model filters, empty for the unrestricted first slot.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<LiveCropRoute> routes {};
  /// Supplies the normalized assignments of the resolved default layout.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions)
  std::vector<LiveCropRoute> default_routes{};
  /// Preserves assignments belonging to the undo layout.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions)
  std::vector<LiveCropRoute> previous_routes{};
  /// Bounds the number of crops accepted in one command.
  std::uint32_t maximum_regions = ml::runtime::kMaximumAnalysisRegions;
  /// Distinguishes implicit full-source sampling from explicitly placed rectangles.
  bool full_source{};
  /// Restores implicit full-source selection when undoing an edit.
  bool previous_full_source{};
  /// Retains unresolved center-relative placements for correction or a geometry change.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions)
  std::vector<LiveCropPlacement> rejected_placements{};
  /// Explains why the current source cannot admit a requested layout.
  MMLTK_MAX_NAME_BYTES std::optional<std::string> crop_refusal{};
  /// Protects model positions referenced by retained layouts including unavailable defaults.
  LiveProtectedSlots protected_slots{};
  /// Compare capture geometry, transport evidence, pairing and crop state.
  bool operator==(const LiveCaptureFacts&) const = default;
  /// Choose the source's initial mode and protect saved model references, rejecting unknown source
  /// kinds.
  static LiveCaptureFacts initial(LiveSource, std::span<const LiveCropPlacement> placements = {});
  /// Recover center-relative placements or an empty full-source selection, throwing on refusal,
  /// missing regions, mismatched routes or explicit crops outside the source.
  [[nodiscard]] std::vector<LiveCropPlacement> admitted_placements() const;
  /// Validate a prospective crop command against current facts without applying it.
  [[nodiscard]] capture::Status check(const LiveCropCommand&) const;
};

/// Return the smallest enclosing pixel rectangle, rejecting empty input or unrepresentable
/// dimensions.
[[nodiscard]] VisualRegion live_crop_bounds(std::span<const VisualRegion>);

/// Carries the visible extent, source mapping and presentation context of a Live output.
struct LiveOutputGeometry final {
  /// Gives output dimensions in pixels after any preview scaling.
  VisualExtent extent{};
  /// Maps output content back to the sampled source and configured crops.
  LiveFrameGeometry capture{};
  /// Identifies the detector generation associated with the output when present.
  std::uint64_t model_generation{};
  /// Preserves the visual settings applied during composition.
  LiveDisplaySettings display{};
  /// Retains original source order and timing for display admission.
  mmltk::backend::media::capture::SourceArrival arrival{};
  /// Preserves source production time in nanoseconds for latency accounting.
  std::uint64_t produced_ns{};
  /// Keeps direct image access and its conversion operations available to a receiver.
  frameworks::gpu::ImageSourceBinding binding{};
  /// Marks direct source frames eligible for transport qualification when committed outside
  /// preview.
  bool physical_capture{};
  /// Describes the selected frame's intentional presentation delay.
  LivePacing pacing{};
};
MMLTK_REFLECT_ENUM(LiveModelPhase)
MMLTK_REFLECT_ENUM(LivePresentationStatus)
MMLTK_REFLECT_FIELDS(LiveTimingValue)
MMLTK_REFLECT_FIELDS(LiveTiming)
MMLTK_REFLECT_FIELDS(LivePerformance)
MMLTK_REFLECT_ENUM(LiveCaptureMode)
MMLTK_REFLECT_FIELDS(LiveCrop)
MMLTK_REFLECT_FIELDS(LiveCaptureFacts)
}  // namespace mmltk::backend::media::live
