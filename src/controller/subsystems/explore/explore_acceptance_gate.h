#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include "controller/contracts/integration_control.h"

namespace mmltk::controller {
namespace services {
class RuntimeDiagnosticTarget;
}

/// Provides deterministic read, rendering and presentation boundaries for explicit integration
/// runs.
class ExploreAcceptanceGate final {
public:
  /// Selects a publication preparation boundary for one-shot failure injection.
  enum class PublicationStage : std::uint8_t {
    /// Leaves normal publication preparation unarmed.
    None,
    /// Targets publication after descriptor preparation completes.
    DescriptorsPrepared,
    /// Targets publication after the logical image product has been prepared.
    ProductPrepared
  };

  /// Reports retained product lifetime, capacity reuse and copied entries.
  struct ProductObservation final {
    /// Indicates that the observed product has relinquished its logical state.
    bool released = false;
    /// Permits checking dataset lifetime without keeping the compiled store alive.
    std::weak_ptr<const void> artifact;
    /// Reports the occupied logical size of the observed product.
    std::size_t logical_size = 0U;
    /// Captures retained capacity before the observed operation.
    std::size_t capacity_before = 0U;
    /// Captures retained capacity after the operation for reuse checks.
    std::size_t capacity_after = 0U;
    /// Counts entries copied during the observed product update.
    std::size_t copied_entries = 0U;
  };

  /// Installs a product callback and borrowed context before native runtime construction.
  void SetProductObserver(void*, void (*)(void*, ProductObservation) noexcept) noexcept;
  /// Delivers product evidence to the configured nonthrowing observer when installed.
  void ObserveProduct(ProductObservation) const noexcept;
  /// Identifies the submission boundary reached by a monitored GPU stream.
  enum class SubmissionStage : std::uint8_t {
    /// Marks foreground image work on the rendering path.
    Foreground,
    /// Marks background image work scheduled outside the foreground path.
    Background,
    /// Identifies a diagnostic stream submission.
    Probe,
    /// Intercepts a cache write before admission.
    BeforeCacheAdmission,
    /// Signals submission of clean pixels to the cache.
    CacheCleanSubmitted
  };
  /// Registers a fixture callback for stream submission boundaries before execution.
  void SetSubmissionObserver(void*, void (*)(void*, std::uintptr_t, SubmissionStage)) noexcept;
  /// Forwards the stream handle and stage to any registered submission observer.
  void ObserveSubmission(std::uintptr_t, SubmissionStage) const;
  /// Installs a read observer before admission with caller-managed context lifetime.
  void SetReadObserver(void*, void (*)(void*, std::uint64_t, std::uint32_t)) noexcept;
  /// Reports generation and compiled index outside the lane control mutex.
  void ObserveRead(std::uint64_t, std::uint32_t) const;
  /// Waits for the selected image hold and requires subsequent demand revalidation.
  void AwaitVisibleRead(std::uint64_t, std::uint32_t);
  /// Registers a construction-time callback invoked before waiting outside both control locks.
  void SetInitialWaitObserver(void*, void (*)(void*, std::uint64_t)) noexcept;
  /// Arms the next visit to the specified publication boundary for failure.
  void FailNextPublicationAt(PublicationStage) noexcept;
  /// Throws once when the checked stage matches the armed publication failure.
  void CheckPublication(PublicationStage) const;
  /// Requests failure on the next diagnostic probe check.
  void FailNextProbe() noexcept;
  /// Consumes an armed probe failure by throwing a runtime error.
  void CheckProbe() const;
  /// Tells a blocked worker whether its admitted demand still permits progress.
  enum class WaitResult : std::uint8_t {
    /// Allows work to resume for the current generation.
    Proceed,
    /// Requires discarding work invalidated by shutdown or changed demand.
    Stale,
  };
  /// Identifies evidence sent from the integration host to the parent.
  enum class ControlEvent : std::uint8_t {
    /// Announces the first blocked initial read with a single event byte.
    InitialWait = 0x80U,
    /// Reports the physical slot and image of a held completion.
    HeldWait = 0x81U,
    /// Indicates that a held completion was released while current.
    HeldProceed = 0x82U,
    /// Identifies a completion discarded after supersession or termination.
    HeldStale = 0x83U,
    /// Carries a validated frontend receipt with optional failure evidence.
    Frontend = 0x84U,
    /// Reports a native presentation completion paused by the fixture.
    NativeCompletionHeld = 0x85U,
    /// Signals available native presentation capacity.
    NativeCapacityAvailable = 0x86U,
    /// Reports suspension of the requested visible compiled image.
    VisibleReadHeld = 0x87U,
    /// Signals that replacement of a pending presentation is held.
    PendingSupersessionHeld = 0x88U,
    /// Acknowledges scenario reset before the frontend is restarted.
    FrontendRestartPrepared = 0x89U,
  };
  /// Defines single-byte instructions received on the parent command socket.
  enum class ControlCommand : std::uint8_t {
    /// Releases one initial wait for the current generation.
    InitialRelease = 1U,
    /// Allows all initial readers through for this scenario.
    ReleaseAll = 2U,
    /// Arms the visible hold requested by the frontend.
    ArmVisibleRead = 3U,
    /// Lets the reserved physical completion resume if still current.
    HeldRelease = 4U,
    /// Releases the exact visible read requested by the active frontend.
    ReleaseVisibleRead = 5U,
    /// Starts the next scenario after settlement and completion of outstanding waits.
    Advance = 8U,
    /// Requests one redraw while initial reads remain blocked.
    Redraw = 16U,
    /// Requests suspension of a native presentation completion.
    ArmNativeCompletion = 32U,
    /// Releases previously held native presentation work.
    ReleaseNativeCompletion = 64U,
    /// Allows blocked presentation supersession to continue.
    ReleasePendingSupersession = 65U,
    /// Acknowledges completion of the next ordered artifact mutation.
    ArtifactMutationReady = 66U,
    /// Prepares frontend restart while retaining the existing scenario sequence.
    RestartFrontend = 67U,
    /// Requests additional failure context from the frontend.
    ReportFrontendFailure = 68U,
  };
  /// Returns the current scenario identity for correlating frontend receipts.
  [[nodiscard]] std::uint64_t FrontendSequence() const noexcept;
  /// Installs the integration host's native presentation command handler.
  void SetCompletionCommand(std::function<bool(ControlCommand)>);
  struct ControlObservation;
  /// Attempts nonblocking delivery of the supplied control evidence.
  [[nodiscard]] bool ObserveControl(const ControlObservation&) noexcept;
  /// Returns whether the integration frontend accepted a control receipt.
  using FrontendCommand = std::function<bool(contracts::IntegrationControlReceipt)>;
  /// Connects explicit integration dispatch while preserving the descriptor reader's sole receive
  /// role.
  void SetFrontendCommand(FrontendCommand);
  /// Enables optional runtime diagnostics for rejected frontend observations.
  void SetDiagnostics(services::RuntimeDiagnosticTarget);
  /// Registers the single redraw available before initial read release.
  void SetRedrawCommand(std::function<bool()>);
  /// Validates and forwards a client receipt, returning false on rejection or transport failure.
  [[nodiscard]] bool ObserveFrontend(const contracts::IntegrationControlReceipt&) noexcept;

  /// Carries structured observations with bounded failure text appended only for frontend failures.
  /// Initial waits use just the event byte.
  struct ControlObservation final {
    /// Identifies the boundary or receipt encoded by this observation.
    ControlEvent event = ControlEvent::InitialWait;
    /// Carries the demand generation or frontend scenario sequence.
    std::uint64_t generation = 0U;
    /// Identifies a physical reader slot or frontend receipt kind.
    std::uint64_t slot = 0U;
    /// Provides the compiled image index, mutation ordinal or frontend progress.
    std::uint64_t compiled_index = 0U;
    /// Measures worker staging bytes or identifies the frontend failure source line.
    std::uint64_t staging_bytes = 0U;
    /// Carries the upper portion of the observed presentation source identity.
    std::uint64_t source_high = 0U;
    /// Carries the lower portion of the observed presentation source identity.
    std::uint64_t source_low = 0U;
    /// Correlates native completion evidence with the presentation transfer.
    std::uint64_t transfer = 0U;
    /// Identifies the presentation publication reported by the native gate.
    std::uint64_t publication = 0U;
  };

  /// Takes ownership of a valid control descriptor and starts receiving commands.
  explicit ExploreAcceptanceGate(int command_descriptor);
  /// Stops the gate and waits for control callbacks to finish.
  ~ExploreAcceptanceGate();
  /// Prevents duplicate descriptor readers for one acceptance session.
  ExploreAcceptanceGate(const ExploreAcceptanceGate&) = delete;
  /// Forbids replacing a gate with outstanding waits or callbacks.
  ExploreAcceptanceGate& operator=(const ExploreAcceptanceGate&) = delete;
  /// Updates current demand and wakes readers belonging to a superseded generation.
  void AdvanceGeneration(std::uint64_t generation) noexcept;
  /// Blocks a reader until granted initial admission or its generation becomes stale.
  [[nodiscard]] WaitResult AwaitInitialRelease(std::uint64_t generation);
  /// Reports physical staging bytes and waits for the claimed completion's disposition.
  [[nodiscard]] WaitResult AwaitHeldCompletion(std::uint64_t generation, std::uint64_t slot,
                                               std::uint64_t compiled_index,
                                               std::uint64_t staging_bytes);
  /// Claims the one completion hold available before scenario reset.
  [[nodiscard]] bool ClaimHeldCompletion();
  /// Returns true to only the first caller observing terminal closure.
  [[nodiscard]] bool ClaimTerminalReport();
  /// Wakes blocked users without waiting for command callbacks to return.
  void Stop() noexcept;
  /// Joins callbacks during host teardown and must run outside descriptor-reader callbacks.
  void StopAndJoin() noexcept;

private:
  class Impl;
  /// Owns the control channel, callback state and synchronization for one session.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller
