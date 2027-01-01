#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <sys/types.h>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <span>
#include <string>
#include <variant>
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/diagnostic_context.h"
#include "controller/contracts/visual_source.h"
#include "visual/visual_source_reader.h"
#include "visual/visual_system_types.h"
#include "runtime/visual_runtime.h"
#include "runtime/visual_diagnostics.h"

namespace mmltk::controller {
/// How far the browser destination has progressed toward accepting images.
enum class PresentationCapabilityCondition : std::uint8_t {
  /// No usable destination is currently advertised.
  Unavailable,
  /// The request is claimable while device negotiation continues.
  Admitted,
  /// The browser has confirmed destination layout and device.
  Ready,
};
MMLTK_REFLECT_ENUM(PresentationCapabilityCondition)

/// Describes an admitted arena independently of any completed image.
struct PresentationCapability final {
  /// Upper word of the browser destination key.
  std::uint64_t surface_high = 0U;
  /// Lower word of the browser destination key.
  std::uint64_t surface_low = 0U;
  /// Image capacity in pixels along each axis.
  VisualExtent extent{};
  /// Nonzero native lifetime of the advertised destination.
  std::uint64_t generation = 0U;
  /// Negotiation state governing whether publication is possible.
  PresentationCapabilityCondition condition = PresentationCapabilityCondition::Unavailable;

  /// Require a nonzero key, valid dimensions and generation, and at least admission.
  [[nodiscard]] bool valid() const noexcept {
    return (surface_high != 0U || surface_low != 0U) && extent.valid() && generation != 0U &&
           condition != PresentationCapabilityCondition::Unavailable;
  }

  /// Compare destination identity, extent, lifetime and readiness.
  bool operator==(const PresentationCapability&) const = default;
};

/// Identifies a browser graphics binding even before the first image allocation.
struct PresentationGraphicsIdentity final {
  /// Upper word of the native writer session key.
  std::uint64_t session_high{};
  /// Lower word of the native writer session key.
  std::uint64_t session_low{};
  /// Nonzero peer-reported binding lifetime within this session.
  std::uint64_t generation{};

  /// Require an identified session and a bound generation.
  [[nodiscard]] bool valid() const noexcept {
    return (session_high != 0U || session_low != 0U) && generation != 0U;
  }

  /// Match the complete writer session and binding lifetime.
  bool operator==(const PresentationGraphicsIdentity&) const = default;
};

/// Coherent selection, most recent completed image and current graphics binding.
struct PresentationSnapshot final {
  /// Monotonic public state version including capability changes.
  std::uint64_t revision = 0U;
  /// Producer currently requested by the application.
  PresentationSourceIdentity selected{};
  /// Last accepted frame, which may precede the latest selection.
  VisualFrame completed{};
  /// Producer snapshot revision observed for the completed frame.
  std::uint64_t completed_source_revision = 0U;
  /// Producer timeline point associated with the completed image.
  std::uint64_t timeline_ready = 0U;
  /// Arena publication number associated with the accepted frame.
  std::uint64_t presentation_revision = 0U;
  /// Current destination availability, independently of image completion.
  PresentationCapability capability{};
  /// Current browser session and binding generation.
  PresentationGraphicsIdentity graphics{};
  /// Observe this cancellation token before reusing the paired graphics identity.
  std::stop_token withdrawn;
};

/// Application-facing projection of selection without physical graphics handles.
struct PresentationState final {
  /// Version of the underlying presentation snapshot.
  std::uint64_t revision = 0U;
  /// Current application choice of visual producer.
  PresentationSourceIdentity selected{};
  /// Compare both version and selected producer.
  bool operator==(const PresentationState&) const = default;
};

/// Physical offer handed to the browser for timeline-ordered sampling.
struct PresentationPublication final {
  /// Ready destination carrying the offered frame.
  PresentationCapability capability{};
  /// Nonzero producer timeline point the consumer must await.
  std::uint64_t timeline_ready = 0U;
  /// Nonzero publication identity within the arena lifetime.
  std::uint64_t presentation_revision = 0U;
  /// Physical transfer paired with the release timeline point.
  std::uint64_t transfer_sequence = 0U;

  /// Require a ready capability, a timeline point and a publication number.
  [[nodiscard]] bool valid() const noexcept {
    return capability.valid() && capability.condition == PresentationCapabilityCondition::Ready &&
           timeline_ready != 0U && presentation_revision != 0U;
  }
};

/// Producer observation paired with the selection that requested it.
struct PresentationSubmittedSource final {
  /// Immutable frame and snapshot facts supplied to the writer.
  VisualSourceObservation observation{};
  /// Nonzero lifetime of the selection at submission.
  std::uint64_t selection_generation = 0U;

  /// Require a usable observation and a selection lifetime.
  [[nodiscard]] bool valid() const noexcept {
    return observation.valid() && selection_generation != 0U;
  }

  /// Match all observed facts and the originating selection generation.
  bool operator==(const PresentationSubmittedSource&) const = default;
};

/// Pair a submission and destination capability with exact transfer facts only when a physical
/// publication exists.
struct PresentationDiagnosticRecord final {
  /// Original observation and selection associated with the operation.
  PresentationSubmittedSource submitted{};
  /// Available destination and any physical publication evidence.
  PresentationPublication publication{};
  /// Optional correlation shared with producer and graphics observations.
  contracts::DiagnosticLink link{};
};

/// Project submission and physical transfer facts into a device-specific observation without
/// changing publication state.
[[nodiscard]] VisualDiagnosticFact presentation_diagnostic_fact(
    VisualDiagnosticOperation, const PresentationDiagnosticRecord&, int device,
    std::uint64_t outcome = 0U) noexcept;
/// Result of advancing native work once.
enum class PresentationNativeProgress : std::uint8_t {
  /// Additional producer, browser or GPU readiness is required.
  Waiting,
  /// The submitted observation can no longer be published.
  Superseded,
  /// The exact offer reached the browser notification boundary.
  Published,
  /// The graphics destination detached and current demand needs resubmission.
  BindingRetired,
};

/// Progress report carrying the identities required to reconcile work with selection.
struct PresentationNativeOutcome final {
  /// Determines which submission and capability fields are actionable.
  PresentationNativeProgress progress = PresentationNativeProgress::Waiting;
  /// Original demand completed or superseded by this step.
  PresentationSubmittedSource submitted{};
  /// Physical offer returned on successful publication.
  PresentationPublication publication{};
  /// Expose the current destination even on a step that produces no new frame.
  PresentationCapability capability{};
  /// Optional trace association for completion observations.
  contracts::DiagnosticLink diagnostic_link{};
};
/// Indicates whether terminal browser evidence permits presentation teardown.
enum class PresentationShutdownResult : std::uint8_t {
  /// Shutdown was accepted or had already begun.
  Stopped,
  /// Confirm browser termination before retrying shutdown.
  BrowserTerminalRequired,
};

/// Worker-owned boundary for browser allocation, publication and physical release.
class PresentationNativeWriter {
public:
  /// Disposition of GPU resources after browser termination.
  enum class Retirement : std::uint8_t {
    /// Physical ownership is safely discharged.
    Released,
    /// A browser read must remain in terminal custody.
    RetainedBrowserRead,
    /// Safe release cannot be proven and the writer must be retained.
    UnsafeFailure,
    /// Destruction is safe but cleanup reported an error.
    ReleasedWithFailure,
  };
  /// Destroy through the writer interface after resolving resource custody.
  virtual ~PresentationNativeWriter() = default;
  /// Accept one observation and borrow its reader until the writer no longer needs producer
  /// callbacks.
  virtual void Submit(PresentationSubmittedSource, const VisualSourceReader&) = 0;
  /// Withdraw visible products through an inclusive cutoff and optionally retire destinations.
  virtual void WithdrawDisplay(PresentationSourceIdentity, std::uint64_t withdrawn_product_revision,
                               bool retire_arenas) = 0;
  /// Advance nonblocking work against the current selection and return any resulting publication.
  [[nodiscard]] virtual PresentationNativeOutcome Pump(
      std::uint64_t current_selection_generation) = 0;
  /// Report the bound graphics lifetime or an empty identity.
  [[nodiscard]] virtual PresentationGraphicsIdentity graphics() const noexcept = 0;
  /// Borrow a browser readiness descriptor until the connection changes.
  [[nodiscard]] virtual int poll_fd() const noexcept = 0;
  /// Borrow the wake descriptor for asynchronous native completion.
  [[nodiscard]] virtual int completion_fd() const noexcept = 0;
  /// Indicate whether polling should include socket write readiness.
  [[nodiscard]] virtual bool wants_write() const noexcept = 0;
  /// Restrict accepted connections to the designated browser process group.
  virtual void SetExpectedBrowserProcessGroup(pid_t) = 0;
  /// Settle physical ownership after confirmed browser exit and describe any retained work.
  [[nodiscard]] virtual Retirement BrowserPeerLost() noexcept = 0;

  /// Observe installation of terminal ownership for an unresolved browser read.
  virtual void TerminalCustodyInstalled() noexcept {}
};

/// Creates a separately owned writer for startup or browser replacement.
using PresentationNativeWriterFactory = std::function<std::unique_ptr<PresentationNativeWriter>()>;
class PresentationAcceptanceGate;

/// Import transport and optional acceptance controls for each writer.
struct PresentationNativeConfiguration final {
  /// Unix socket address at which the writer accepts Firefox.
  std::filesystem::path import_socket;
  /// Lower bound in bytes applied to the negotiated allocation size.
  std::size_t minimum_allocation_bytes = 0U;
  /// Exercise pending upscale supersession once while preserving the existing arena extent.
  bool pending_supersession_acceptance = false;
  /// Optional shared gate deferring observed release completion during acceptance.
  std::shared_ptr<PresentationAcceptanceGate> completion_acceptance{};
};

/// Validate settings and socket path, resolve device execution and return a factory restoring the
/// caller’s CUDA context.
[[nodiscard]] PresentationNativeWriterFactory make_native_presentation_writer_factory(
    VisualDeviceSettings, PresentationNativeConfiguration, VisualDiagnosticSink = {});

/// A publication for the current selection was accepted.
struct PresentationCompleted final {
  // CLEANUP-IGNORE: Presentation completion has its own reflected identity and durable state-delivery contract.
  /// State including the newly accepted frame and exact timeline point.
  PresentationSnapshot snapshot{};
};  // CLEANUP-IGNORE: Presentation event identities are distinct from Annotation's frame and failure events.

/// Destination availability or the graphics binding changed independently of frame delivery.
struct PresentationCapabilityChanged final {
  /// State observed when the destination or binding changed.
  PresentationSnapshot snapshot{};
};

/// Critical terminal failure closing further presentation admission.
struct MMLTK_EVENT(Critical) PresentationFailed final {
  /// Selection and revision captured when failure was first published.
  PresentationState snapshot{};
  /// Bounded explanation of the terminal writer failure.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
};

/// Coordinates producer selection, native publication and browser-dependent shutdown.
class PresentationSystem final {
public:
  /// Events delivered to the application for completed images, binding changes and terminal
  /// failures.
  using event_type =
      std::variant<PresentationCompleted, PresentationCapabilityChanged, PresentationFailed>;
  /// Borrow one to eight distinct readers with observation and borrowing callbacks through
  /// shutdown, throwing on invalid setup.
  PresentationSystem(VisualDeviceSettings, PresentationNativeWriterFactory,
                     std::span<const VisualSourceReader>, SystemEventSink<event_type> = {},
                     VisualDiagnosticSink = {});
  /// Terminate if destruction begins before worker shutdown and writer retirement have finished.
  ~PresentationSystem();
  /// Select a registered producer or throw for unknown sources, closed admission, disconnected
  /// peers or terminal failure.
  /// @return The selected presentation state. Image availability follows the producer.
  MMLTK_INTENT [[nodiscard]] PresentationState Select(PresentationSourceIdentity);
  /// Notify readiness or changed visibility without waiting for a frame.
  void SourceChanged(PresentationSourceIdentity) noexcept;
  /// Allow new selection requests only while the application peer is connected.
  void SetApplicationPeerConnected(bool) noexcept;
  /// Schedule the permitted browser group on the worker and throw if notification fails.
  void SetExpectedBrowserProcessGroup(pid_t);
  /// Wait for the one permitted writer replacement, returning false when unavailable or
  /// interrupted.
  [[nodiscard]] bool RestartBrowser() noexcept;
  /// Acknowledge terminal browser state before requesting shutdown.
  void BrowserPeerLost() noexcept;
  /// Reject new publication while leaving graphics withdrawal for shutdown.
  void CloseAdmission() noexcept;
  /// Request shutdown and report missing browser termination evidence.
  [[nodiscard]] PresentationShutdownResult Stop() noexcept;
  /// Require terminal browser evidence before initiating graphics withdrawal, worker join and
  /// writer retirement.
  [[nodiscard]] PresentationShutdownResult Shutdown() noexcept;
  /// Check whether worker shutdown and retirement have completed.
  [[nodiscard]] bool stopped() const noexcept;
  /// Copy current physical and logical state with its graphics withdrawal token.
  [[nodiscard]] PresentationSnapshot snapshot() const;
  /// Return the current producer choice and public revision for application consumers.
  MMLTK_SNAPSHOT(64U * 1024U) [[nodiscard]] PresentationState selection() const;

private:
  class Impl;
  /// Owns the worker, borrowed registry and coordinated shutdown state.
  std::unique_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(PresentationCapability)
MMLTK_REFLECT_FIELDS(PresentationState)
MMLTK_REFLECT_FIELDS(PresentationFailed)
}  // namespace mmltk::controller
