#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <string>
#include <string_view>
#include "common/types/strong_id.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::controller::contracts {
/// Subsystem credited with a trace event, independently of the thread that emitted it.
enum class DiagnosticOwner : std::uint8_t {
  /// Host startup, runtime coordination and shutdown.
  BrowserRuntime,
  /// Local browser connection and request handling.
  BrowserServer,
  /// Launch and lifecycle of the managed Firefox child.
  FirefoxProcess,
  /// Dataset browsing and gallery reads.
  Explore,
  /// Annotation editing and document activity.
  Annotation,
  /// Image enlargement and result publication.
  Upscale,
  /// Live source capture and inference.
  Live,
  /// Workspace rendering and display handoff.
  Presentation,
  /// Resources backing an annotation document.
  AnnotationResource,
  /// Training jobs and their progress.
  Training,
  /// Evaluation jobs and sample inspection.
  Validation,
  /// Model conversion and artifact publication.
  Export,
  /// Inference on a selected input.
  Prediction,
  // CLEANUP-IGNORE: Closing the diagnostic-owner enum before the source schema is a canonical reflected boundary,
  // not a reusable scalar record shared with kernel ABIs.
};

// Copies of identities owned elsewhere. None of these facts participates in
// ordering, resource release, or source matching.
// CLEANUP-IGNORE: DiagnosticSource is the canonical trace source schema, not a common ABI shared with CUDA records.
/// Copies of observed source identities and geometry for tracing only. They confer no ownership or
/// ordering.
struct DiagnosticSource final {
  // CLEANUP-IGNORE: Trace source identity scalars cannot share storage with unrelated physical geometry records.
  /// Static browser session number assigned to the presentation source kind, or zero for an unknown
  /// kind.
  std::uint64_t source_session = 0U;
  /// Specific source observed within the session.
  std::uint64_t source_instance = 0U;
  // CLEANUP-IGNORE: Source revision and adjacent source/demand fields are canonical trace facts, not physical layout storage.
  /// Content version attached to the source frame.
  std::uint64_t source_revision = 0U;
  /// Revision identifying the clean frame content, falling back to the frame revision when
  /// unspecified.
  std::uint64_t clean_revision = 0U;
  /// Version at which the source was observed.
  std::uint64_t source_observation_revision = 0U;
  /// Full source width in pixels.
  std::uint64_t source_width = 0U;
  /// Full source height in pixels.
  std::uint64_t source_height = 0U;
  /// Horizontal pixel offset of the content within the source.
  std::uint64_t content_x = 0U;
  /// Vertical pixel offset of the content within the source.
  std::uint64_t content_y = 0U;
  /// Width of the content rectangle in pixels.
  std::uint64_t content_width = 0U;
  /// Height of the content rectangle in pixels.
  std::uint64_t content_height = 0U;
};

/// Presentation demand associated with a trace event.
struct DiagnosticDemand final {
  /// Generation of the request observed by the presenter.
  std::uint64_t demand_generation = 0U;
};

/// Published presentation state observed by diagnostics.
struct DiagnosticPublication final {
  /// Version of the presentation exposed to the consumer.
  std::uint64_t presentation_revision = 0U;
};

/// Storage provenance copied into an event without retaining the allocation.
struct DiagnosticAllocation final {
  // CLEANUP-IGNORE: Allocation identity and the following workspace schema are independent reflected records, not a repeated
  // implementation.
  /// Generation distinguishing allocation replacements in the trace.
  std::uint64_t allocation_generation = 0U;
  // CLEANUP-IGNORE: Adjacent allocation and workspace schemas are not a repeated progress record.
};

// CLEANUP-IGNORE: Workspace storage fields differ from requested and observed admission progress.
/// Workspace source and arena provenance with observed storage geometry. Pointer values are local
/// to the named process.
struct DiagnosticWorkspace final {
  // CLEANUP-IGNORE: Workspace provenance is its canonical reflected schema; ABI and acceptance inventories retain separate ownership.
  /// Upper half of the observed workspace source identity.
  std::uint64_t workspace_source_high = 0U;
  // CLEANUP-IGNORE: Source and allocation identities are not requested or observed product state.
  /// Lower half of the observed workspace source identity.
  std::uint64_t workspace_source_low = 0U;
  /// Allocation identifier reported by the workspace provider.
  std::uint64_t workspace_allocation = 0U;
  /// Upper half of the backing arena identity.
  std::uint64_t workspace_arena_high = 0U;
  // CLEANUP-IGNORE: Workspace arena identity and byte layout are unrelated to the CUDA probe ABI and admission demand fields.
  /// Lower half of the backing arena identity.
  std::uint64_t workspace_arena_low = 0U;
  // CLEANUP-IGNORE: Workspace byte geometry and admission priority have distinct meanings from pixel evidence and trace capacity.
  /// Reported byte extent of workspace storage.
  std::uint64_t workspace_bytes = 0U;
  /// Byte stride between successive workspace rows.
  std::uint64_t workspace_pitch = 0U;
  /// Horizontal extent of the workspace in pixels.
  std::uint64_t workspace_width = 0U;
  /// Vertical extent of the workspace in pixels.
  std::uint64_t workspace_height = 0U;
  /// Process in whose address space the recorded plane pointer is meaningful. Pointer values are
  /// meaningful only in that process.
  std::uint64_t native_process_id = 0U;
  /// Process-local plane address for tracing. It grants no access to GPU storage.
  std::uint64_t workspace_plane = 0U;
  /// Whether the recorded presentation sampled the workspace directly.
  bool direct_sampling = false;
};

/// Observations explaining whether a requested workspace product can be admitted, written and
/// displayed.
struct DiagnosticWorkspaceProgress final {
  // CLEANUP-IGNORE: Progress observations are independent of graphics ABI fields and trace capacities.
  /// Owner identity carried by the incoming product request.
  std::uint64_t requested_product_owner = 0U;
  /// Product version the presentation request asks to display.
  std::uint64_t requested_product_revision = 0U;
  /// Owner identity attached to the product actually observed.
  std::uint64_t observed_product_owner = 0U;
  /// Product version available at the observation point.
  std::uint64_t observed_product_revision = 0U;
  /// Owner whose redundant or blocked request was suppressed.
  std::uint64_t suppressed_request_owner = 0U;
  // CLEANUP-IGNORE: Admission state differs from the acceptance viewer's rendered-grid evidence.
  /// Allocation selected for the current presentation.
  std::uint64_t admitted_allocation = 0U;
  /// Access state word sampled from the admitted workspace's shared signal.
  std::uint64_t admitted_access = 0U;
  /// Generation sampled from the same workspace access signal.
  std::uint64_t admitted_generation = 0U;
  /// Alternative allocation under consideration for the next write.
  std::uint64_t candidate_allocation = 0U;
  /// Product owner associated with the candidate allocation.
  std::uint64_t candidate_product_owner = 0U;
  /// Required destination row stride in bytes.
  std::uint64_t expected_workspace_pitch = 0U;
  /// Required extent of destination storage in bytes.
  std::uint64_t expected_workspace_bytes = 0U;
  /// Device lifetime expected by the incoming request.
  std::uint64_t expected_device_incarnation = 0U;
  /// Number of workspace sources still live at observation time.
  std::uint64_t live_source_count = 0U;
  /// Whether the candidate passed admission at the sampled instant.
  bool candidate_admitted = false;
  /// Whether the candidate had a writable destination.
  bool candidate_write_available = false;
  /// Whether workspace geometry agreed with the destination requirements.
  bool workspace_layout_matches = false;
  /// Whether a workspace had already been accepted for presentation.
  bool workspace_admitted = false;
  /// Whether the observed workspace could accept a write.
  bool workspace_write_available = false;
  /// Whether synchronization with the source timeline had been imported.
  bool source_timeline_imported = false;
  /// Whether source access had been acquired by the consumer.
  bool source_acquired = false;
  /// Whether the source release had reached submission.
  bool source_release_submitted = false;
  /// Whether the source was in the process of being withdrawn.
  bool source_withdrawing = false;
  /// Whether display still held the admitted allocation.
  bool admitted_display_held = false;
  /// Whether a writer had reserved the admitted workspace.
  bool admitted_write_reserved = false;
  /// Whether completion of work on the admitted allocation was outstanding.
  bool admitted_completion_pending = false;
};

/// Gallery viewport and queue eligibility observed when admitting a read.
struct DiagnosticExploreAdmission final {
  /// Position in gallery order of the selected item.
  std::uint64_t admission_position = 0U;
  /// First row of the visible gallery window.
  std::uint64_t admission_first_row = 0U;
  /// Number of rows covered by the viewport.
  std::uint64_t admission_row_count = 0U;
  /// Grid width in items used to convert positions to rows.
  std::uint64_t admission_columns = 0U;
  /// Zero for visible work, one for prefetch along the scroll direction, two for the opposite side.
  std::uint64_t admission_tier = 0U;
  /// Whether the scheduler was prioritizing movement toward later rows.
  bool admission_forward = true;
  /// Visible uncached candidates still eligible for scheduling.
  std::uint64_t admission_immediate_eligible = 0U;
  /// Eligible prefetch candidates ahead in the scroll direction.
  std::uint64_t admission_forward_eligible = 0U;
  /// Eligible prefetch candidates behind the scroll direction.
  std::uint64_t admission_backward_eligible = 0U;
};

/// Observed transfer identity and synchronization point.
struct DiagnosticTransfer final {
  /// Sequence assigned to this transfer by its producer.
  std::uint64_t transfer_sequence = 0U;
  /// Source timeline value marking the transfer ready for consumption.
  std::uint64_t timeline_ready = 0U;
};
/// Distinguish trace identifiers from individual span identifiers at compile time.
struct DiagnosticTraceTag;
/// Typed identity shared by spans in one diagnostic trace.
using DiagnosticTraceId = mmltk::common::types::StrongId<DiagnosticTraceTag>;
/// Keep span identifiers separate from other numeric correlation values.
struct DiagnosticSpanTag;
/// Typed identity of one timed operation in a trace.
using DiagnosticSpanId = mmltk::common::types::StrongId<DiagnosticSpanTag>;

/// Trace ancestry carried between related diagnostic events.
struct DiagnosticLink final {
  /// Correlation shared across the operation and its nested work.
  DiagnosticTraceId trace_id{};
  /// Identity of the current observed operation.
  DiagnosticSpanId span_id{};
  /// Enclosing span from which this work was initiated.
  DiagnosticSpanId parent_span_id{};
};
/// Reason a diagnostic timing interval ended.
enum class DiagnosticSpanOutcome : std::uint8_t {
  /// No completion reason was recorded.
  Unspecified,
  /// The timed scope ended without an explicit disposition.
  ScopeExit,
  /// The observed operation reported successful completion.
  Success,
  /// The observed operation stopped on cancellation.
  Cancelled,
  /// The observed scope exited through exception handling.
  Exception
};

/// Elapsed time and disposition recorded when a span closes.
struct DiagnosticSpanTiming final {
  /// Duration of the observed interval in nanoseconds.
  std::uint64_t duration_ns = 0U;
  /// How the timing interval ended.
  DiagnosticSpanOutcome span_outcome = DiagnosticSpanOutcome::Unspecified;
};

/// One observed pixel used to compare diagnostic samples.
struct DiagnosticPixel final {
  /// Ordinal distinguishing this sample within the probe.
  std::uint32_t sample_index = 0U;
  /// Horizontal pixel coordinate sampled.
  std::uint32_t sample_x = 0U;
  /// Vertical pixel coordinate sampled.
  std::uint32_t sample_y = 0U;
  // CLEANUP-IGNORE: Pixel color followed by the trace envelope is not workspace admission state.
  /// Packed red, green, blue and alpha sample.
  std::uint32_t sample_rgba = 0U;
  // CLEANUP-IGNORE: Closing the pixel evidence record before the trace envelope is a reflected schema boundary.
};

// CLEANUP-IGNORE: DiagnosticContext is the canonical heterogeneous trace envelope, not a kernel ABI.
/// Optional diagnostic observations for one event. Keep borrowed text alive through consumption.
/// These facts never control product state.
struct DiagnosticContext final {
  // CLEANUP-IGNORE: The diagnostic capacity envelope is not interchangeable with a scheduler lane or an external image ABI.
  /// Horizontal capacity of the reported image storage in pixels.
  std::uint64_t capacity_width = 0U;
  // CLEANUP-IGNORE: Trace capacity fields are not interchangeable with source or crop geometry.
  /// Vertical capacity of the reported image storage in pixels.
  std::uint64_t capacity_height = 0U;
  /// Bytes attributed to intermediate transfer storage.
  std::uint64_t staging_bytes = 0U;
  /// Bytes attributed to cached data.
  std::uint64_t cache_bytes = 0U;
  /// Bytes used for the associated descriptors.
  std::uint64_t descriptor_bytes = 0U;
  // CLEANUP-IGNORE: Metadata size and following observations are effect-only diagnostics, not gallery lane scheduling state.
  /// Size of the observed metadata in bytes.
  std::uint64_t metadata_bytes = 0U;
  // CLEANUP-IGNORE: Diagnostic observations are neither physical graphics ABI fields nor the separately owned source-geometry facts.
  /// Borrowed fingerprint text for correlating metadata observations.
  std::string_view metadata_fingerprint{};
  /// Bytes attributed to device storage in this event.
  std::uint64_t gpu_bytes = 0U;
  // CLEANUP-IGNORE: Augmentation capacity and source selection are diagnostic facts, not a physical source admission record.
  /// GPU storage reported for augmentation in bytes.
  std::uint64_t augmentation_device_bytes = 0U;
  /// Page-locked host storage reported for augmentation in bytes.
  std::uint64_t augmentation_pinned_bytes = 0U;
  /// Upper half of the presentation surface identity.
  std::uint64_t surface_high = 0U;
  /// Lower half of the presentation surface identity.
  std::uint64_t surface_low = 0U;
  /// Selection version associated with the observed request.
  std::uint64_t selection_generation = 0U;
  /// Version of the frame being processed.
  std::uint64_t frame_revision = 0U;
  /// Owner-specific condition code observed at the trace point.
  std::uint64_t condition = 0U;
  /// Owner-specific result code associated with the event.
  std::uint64_t outcome = 0U;
  /// Version of the state seen by the observer.
  std::uint64_t observation_revision = 0U;
  /// Borrowed name of the document resource involved in this event.
  std::string_view document_resource{};
  /// Version of the document at the observation point.
  std::uint64_t document_revision = 0U;
  /// Identity capturing the document's interpreted content.
  std::uint64_t document_meaning_identity = 0U;
  /// Source identities and pixel geometry copied from the producing subsystem.
  DiagnosticSource source{};
  /// Request generation associated with the observed presentation work.
  DiagnosticDemand demand{};
  /// Version exposed when presentation state was published.
  DiagnosticPublication publication{};
  /// Generation copied from the backing storage owner.
  DiagnosticAllocation allocation{};
  /// Producer sequence and timeline evidence for this handoff.
  DiagnosticTransfer transfer{};
  /// Workspace provenance and layout at the event site.
  DiagnosticWorkspace workspace{};
  /// Admission, writer and display observations explaining workspace progress.
  DiagnosticWorkspaceProgress workspace_progress{};
  /// Gallery priority and outstanding eligible work at read admission.
  DiagnosticExploreAdmission admission{};
  /// Ancestry connecting this event to related diagnostics.
  DiagnosticLink link{};
  /// Timing evidence for an observed scope.
  DiagnosticSpanTiming span{};
  /// Sampled coordinates and color for pixel comparisons.
  DiagnosticPixel pixel{};
};
MMLTK_REFLECT_ENUM(DiagnosticOwner)

/// Compile-time construction of stable labels for trace owners.
namespace detail {
/// Ordinal-indexed static labels. Compilation rejects gaps, duplicate labels and nonalphabetic
/// identifiers.
inline constexpr auto kDiagnosticOwnerNames = [] consteval {
  constexpr auto entries = mmltk::frameworks::reflection::enum_entries<DiagnosticOwner>();
  std::array<std::string_view, entries.size()> names{};
  for (const auto& entry : entries) {
    const auto index = static_cast<std::size_t>(entry.value);
    if (index >= names.size() || !names[index].empty())
      throw "diagnostic owners must have dense unique ordinals";
    std::string label;
    for (const char character : entry.name) {
      if (character >= 'A' && character <= 'Z') {
        if (!label.empty())
          label += '_';
        label += static_cast<char>(character - 'A' + 'a');
      } else if (character >= 'a' && character <= 'z') {
        label += character;
      } else {
        throw "diagnostic owner identifiers must use alphabetic words";
      }
    }
    if (label.empty())
      throw "diagnostic owner labels must not be empty";
    for (const auto existing : names) {
      if (existing == label)
        throw "diagnostic owner labels must be unique";
    }
    names[index] = std::define_static_string(label);
  }
  return names;
}();
}  // namespace detail

/// Return the owner's static snake-case label or an empty view for an unknown ordinal.
[[nodiscard]] constexpr std::string_view diagnostic_owner_name(
    const DiagnosticOwner owner) noexcept {
  const auto index = static_cast<std::size_t>(owner);
  return index < detail::kDiagnosticOwnerNames.size() ? detail::kDiagnosticOwnerNames[index]
                                                      : std::string_view{};
}
MMLTK_REFLECT_ENUM(DiagnosticSpanOutcome)
MMLTK_REFLECT_FIELDS(DiagnosticSource)
MMLTK_REFLECT_FIELDS(DiagnosticDemand)
MMLTK_REFLECT_FIELDS(DiagnosticPublication)
MMLTK_REFLECT_FIELDS(DiagnosticAllocation)
MMLTK_REFLECT_FIELDS(DiagnosticWorkspace)
MMLTK_REFLECT_FIELDS(DiagnosticWorkspaceProgress)
MMLTK_REFLECT_FIELDS(DiagnosticExploreAdmission)
MMLTK_REFLECT_FIELDS(DiagnosticTransfer)
MMLTK_REFLECT_FIELDS(DiagnosticLink)
MMLTK_REFLECT_FIELDS(DiagnosticSpanTiming)
MMLTK_REFLECT_FIELDS(DiagnosticPixel)
MMLTK_REFLECT_FIELDS(DiagnosticContext)
}  // namespace mmltk::controller::contracts
