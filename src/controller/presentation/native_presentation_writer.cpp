#include "presentation_system.h"
#include "presentation_acceptance_gate.h"
#include <sys/eventfd.h>
#include <poll.h>
#include <unistd.h>
#include <cuda_runtime_api.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>
#include "common/io/event_fd.h"
#include "common/io/poll.h"
#include "common/io/scoped_fd.h"
#include "common/types/generation.h"
#include <charconv>
#include "abi/workspace_frame_signal.h"
#include "detail/native_presentation_writer_test_access.h"
#include "detail/workspace_surface_import_channel.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/image/external_graphics_timeline.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/device_dma_buffer.h"
import mmltk.backend.imaging.raster;

namespace mmltk::controller {
namespace {
/// Device primitives used for workspace allocation and explicit stream settlement.
namespace gpu = mmltk::frameworks::gpu;
/// Imports and receipts associated with the browser’s workspace surface.
namespace native = mmltk::controller::presentation;
/// Frozen descriptors used when negotiating Vulkan allocations.
namespace abi = native::workspace_surface_import;
/// Close owned Linux handles on rollback or source destruction.
using mmltk::common::io::ScopedFd;

/// Owns a page destination from initial admission through exact retirement.
struct SampleArena final {
  /// Random capability used to route browser replies.
  native::WorkspaceSurfaceImportId id{};
  /// Native lifetime distinguishing successive destinations.
  std::uint64_t generation = 0U;
  /// Maximum image dimensions in pixels for this destination.
  VisualExtent extent{};
  /// Selection and product that triggered allocation.
  PresentationSubmittedSource submitted{};
  /// Device and memory requirements negotiated with Firefox.
  abi::Record layout{};
  /// Retains the browser-selected GPU through old arena retirement.
  std::optional<gpu::DeviceContext> context;
  /// The negotiated destination can accept producer allocations.
  bool ready = false;
  /// The binding or source withdrawal requires dropping this arena.
  bool withdrawal_requested = false;
};
struct AdmittedSource;

/// Retains the demand being resolved into a physical workspace write.
struct Pending final {
  /// Accepted selection and immutable source observation.
  PresentationSubmittedSource submitted{};
  /// Borrowed producer callbacks required throughout preparation.
  const VisualSourceReader* reader = nullptr;
  /// Optional trace correlation across workspace preparation and publication.
  contracts::DiagnosticLink link{};
  /// Product owner expected when confirming the reserved display write.
  std::uint64_t requested_owner = 0U;
  /// Borrowed admitted slot chosen to receive this product.
  AdmittedSource* destination = nullptr;
};

/// Return an empty view without a direct read or validate the lease against the imported backing
/// before projecting source offsets.
native::detail::WorkspaceSourceView sampled_view(const gpu::ImageSourceBinding& sampled,
                                                 const abi::Record& allocation) {
  if (!sampled.read)
    return {};
  const auto& grant = sampled.read->lease.grant();
  const auto& view = sampled.view;
  const auto& shape = view.shape;
  gpu::ImageSourceBinding::SamplingRange range{};
  if (!sampled.sampleable(&range) || !grant.ticket.generation ||
      grant.ticket.epoch != allocation.source_epoch ||
      !std::ranges::equal(sampled.pool()->backing().uuid, allocation.device_uuid) ||
      sampled.pool()->backing().inode != allocation.source_inode ||
      grant.ticket.slot >= gpu::kDmaSlots)
    throw std::runtime_error("direct presentation lost its checked physical source");
  return {grant.ticket.generation,
          grant.revision,
          grant.ticket.slot,
          view.offset,
          range.bytes,
          shape.row_bytes,
          shape.plane_bytes,
          shape.origin_x,
          shape.origin_y,
          static_cast<std::uint8_t>(shape.layout),
          static_cast<std::uint8_t>(shape.channels),
          static_cast<std::uint8_t>(shape.element),
          0,
          grant.request.view.offset,
          grant.request.view.offset + grant.initialized_bytes,
          grant.ticket.epoch};
}

/// Carries one physical image offer through acquisition and release.
struct Transfer final {
  /// Borrow the admitted allocation through transfer settlement.
  AdmittedSource* source;
  /// Retained submission and provenance of this offer.
  Pending pending;
  /// Arena identity, timeline position and publication number sent to the consumer.
  PresentationPublication publication;
  /// Borrowed GPU view used for pixel observations.
  gpu::ImagePlaneView plane;
  /// Workspace version protected by the acquisition gate.
  std::uint64_t physical_revision = 0U;
  /// Direct source layout when linear sampling is available.
  native::detail::WorkspaceSourceView sample{};
  /// Bind logical content and publication to the source capability and transfer number.
  [[nodiscard]] native::WorkspaceReadIdentity read_identity() const noexcept;
};

/// Callback storage that must survive stream settlement including callback return, even after
/// notification.
struct Completion final {
  /// Borrowed event descriptor signaled after publishing callback status.
  int fd = -1;
  /// Release-acquire handoff making the callback result readable.
  std::atomic_bool ready{false};
  /// CUDA completion result consumed only after observing readiness.
  cudaError_t status = cudaSuccess;
};

/// Number of diagnostic pixel positions sampled per enabled observation.
constexpr std::size_t kPixelSampleCount = 25U;

/// Releases diagnostic scratch on the current CUDA device.
struct PixelDeviceDeleter final {
  /// Free a nonnull device allocation without propagating cleanup errors.
  void operator()(std::uint32_t* value) const noexcept {
    if (value)
      static_cast<void>(cudaFree(value));
  }
};

/// Owns one physical import, its stream and release state until retirement.
struct AdmittedSource final {
  /// Distinguishes peer-device output when matching reusable source backing.
  bool peer_output{};
  /// Keep application payload bytes through the final publication diagnostic.
  std::vector<std::byte> metadata{};

  /// Borrow metadata until the next successful reservation and cancel the display write on
  /// supersession or extraction failure.
  [[nodiscard]] std::expected<std::span<const std::byte>, PresentationNativeProgress>
  ReserveDisplayWrite(const VisualSourceReader& reader,
                      const VisualSourceObservation& observation) {
    if (!workspace->ReserveDisplayWrite())
      return std::unexpected(PresentationNativeProgress::Waiting);
    metadata.clear();
    try {
      if (reader.image_metadata &&
          (!reader.image_metadata(observation, metadata) || metadata.empty())) {
        workspace->CancelDisplayWrite();
        return std::unexpected(PresentationNativeProgress::Superseded);
      }
    } catch (...) {
      workspace->CancelDisplayWrite();
      throw;
    }
    return std::span<const std::byte>{metadata};
  }

  /// Require a completed matching write and cancel any incompatible reservation.
  [[nodiscard]] bool ConfirmDisplayContent(gpu::ImageWorkspaceContent content) const {
    const auto write = workspace->DisplayWriteFor(content);
    if (write == gpu::ImageWorkspace::DisplayWriteState::Complete)
      return true;
    if (write != gpu::ImageWorkspace::DisplayWriteState::Unreserved)
      workspace->CancelDisplayWrite();
    return false;
  }

  /// Retain the import description and shared context and attach a borrowed completion wake.
  explicit AdmittedSource(const abi::Record& imported, gpu::DeviceContext shared_context, int wake,
                          VisualDiagnosticSink diagnostic_sink)
      : description(imported),
        context(std::move(shared_context)),
        stream(context),
        diagnostics(diagnostic_sink) {
    completion.fd = wake;
  }

  /// Take shared workspace ownership and arrange a weak wake for eventual retirement.
  void AdoptWorkspace(std::shared_ptr<gpu::ImageWorkspace> allocation,
                      std::weak_ptr<ScopedFd> wake) {
    workspace = std::move(allocation);
    workspace_retirement = workspace->ObserveRetirement();
    workspace_release_wake = std::make_shared<const std::function<void()>>([wake] {
      if (const auto descriptor = wake.lock())
        static_cast<void>(mmltk::common::io::signal_event_fd(descriptor->get()));
    });
    workspace->SetDisplayAvailabilitySink(workspace_release_wake);
  }

  /// Settle callbacks before releasing the workspace, probes and stream, terminating if safe
  /// cleanup cannot be established.
  ~AdmittedSource() noexcept {
    // The callback's wake can precede its return. Keep its source-owned
    // storage alive until this native completion owner settles the stream.
    gpu::ImageStreamSettlement settled;
    Cleanup(VisualDiagnosticOperation::PresentationSourceStreamSettlementStarted,
            VisualDiagnosticOperation::PresentationSourceStreamSettlementCompleted, [&] {
              settled = stream.Settle();
              if (!settled.completion_reached)
                std::terminate();
            });
    if (workspace || workspace_release_span) {
      // Admission rollback has no queued request. Explicit retirement
      // retains pending sources in the writer until this step can finish.
      try {
        if (!ReleaseWorkspace(settled))
          std::terminate();
        // Display cleanup may have bound another device's context.
        context.Bind();
      } catch (...) {
        std::terminate();
      }
    }
    Cleanup(VisualDiagnosticOperation::PresentationSourceProbeDeviceReleaseStarted,
            VisualDiagnosticOperation::PresentationSourceProbeDeviceReleaseCompleted,
            [&] { pixel_device.reset(); });
    Cleanup(VisualDiagnosticOperation::PresentationSourceProbeHostReleaseStarted,
            VisualDiagnosticOperation::PresentationSourceProbeHostReleaseCompleted,
            [&] { pixels.reset(); });
    release_span.reset();
    transfer.reset();
    Cleanup(VisualDiagnosticOperation::PresentationSourceStreamDestructionStarted,
            VisualDiagnosticOperation::PresentationSourceStreamDestructionCompleted,
            [&] { auto owned = std::move(stream); });
    Cleanup(VisualDiagnosticOperation::PresentationSourceSignalReleaseStarted,
            VisualDiagnosticOperation::PresentationSourceSignalReleaseCompleted, [&] {
              signal = {};
              edge.reset();
            });
    Cleanup(VisualDiagnosticOperation::PresentationSourceTimelineDestructionStarted,
            VisualDiagnosticOperation::PresentationSourceTimelineDestructionCompleted,
            [&] { timeline.reset(); });
  }

  /// Return no result while workspace retirement is pending, an exception pointer once settled, or
  /// throw if stream completion is unproven.
  [[nodiscard]] std::optional<std::exception_ptr> ReleaseWorkspace(
      std::optional<gpu::ImageStreamSettlement> completed = {}) {
    if (!workspace_release_started) {
      const auto settled = completed ? *completed : stream.Settle();
      if (!settled.completion_reached) {
        if (settled.failure)
          std::rethrow_exception(settled.failure);
        throw std::runtime_error("native source stream retirement is unsettled");
      }
      retirement_failure = gpu::combine_image_failures(retirement_failure, settled.failure);
      if (timeline && timeline->Release() != cudaSuccess)
        retirement_failure = gpu::combine_image_failures(
            retirement_failure, std::make_exception_ptr(std::runtime_error(
                                    "native source timeline retirement failed")));
      workspace_release_started = true;
      workspace_retirement.SetWake(workspace_release_wake);
      workspace_release_span.emplace(diagnostics, [&] {
        return visual_diagnostic_boundary(
            VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Presentation,
              .operation = VisualDiagnosticOperation::PresentationSourceWorkspaceReleaseStarted,
              .device = context.device(),
              .generation = generation,
              .context = {.surface_high = description.id_high,
                          .surface_low = description.id_low,
                          .workspace = native::workspace_source_diagnostic(description)}},
            VisualDiagnosticOperation::PresentationSourceWorkspaceReleaseCompleted);
      });
      workspace.reset();
    }
    const auto result = workspace_retirement.TakeResult();
    if (!result.complete && !workspace_retirement.TransferToProducer())
      return std::nullopt;
    // Outcome 2 is a custody handoff, not successful physical release.
    const auto failure = gpu::combine_image_failures(
        retirement_failure, result.claimed ? result.settlement.failure : std::exception_ptr{});
    const auto outcome = failure ? 0U : !result.complete ? 2U : 1U;
    if (workspace_release_span)
      workspace_release_span->FinishWith([&](auto& fact) { fact.context.outcome = outcome; });
    workspace_release_span.reset();
    workspace_retirement.SetWake({});
    return failure;
  }

  /// Mark the exact physical read complete once after release is observed.
  void CompleteRead() {
    if (release_complete)
      return;
    const auto read = transfer->read_identity();
    workspace->CompleteRead(transfer->physical_revision, read.transfer_sequence,
                            read.sample.presentation_revision);
    release_complete = true;
  }

  /// Close release diagnostics and clear transfer ownership for the next offer.
  void RetireTransfer() {
    if (release_span)
      release_span->FinishWith([](auto& fact) { fact.context.outcome = 1U; });
    release_span.reset();
    transfer.reset();
    exposed = acquired = release_requested = release_submitted = release_complete = false;
  }

  /// Return the admission key for this producer allocation.
  [[nodiscard]] native::WorkspaceSurfaceImportId id() const noexcept {
    return {description.id_high, description.id_low};
  }

  /// Identify the destination associated with this import.
  [[nodiscard]] native::WorkspaceSurfaceImportId arena() const noexcept {
    return {description.arena_high, description.arena_low};
  }

  /// Immutable allocation and backing facts retained for receipt matching.
  const abi::Record description;
  /// Share the writer’s long-lived context through stream and CUDA resource destruction.
  gpu::DeviceContext context;
  /// Shared producer storage guarded by explicit read and write custody.
  std::shared_ptr<gpu::ImageWorkspace> workspace;
  /// Observe eventual cleanup after dropping the writer’s storage reference.
  gpu::ImageWorkspace::Retirement workspace_retirement;
  /// Owned completion callback signaling the writer only while it survives.
  std::shared_ptr<const std::function<void()>> workspace_release_wake;
  /// Stream settlement and initial workspace release have already been attempted.
  bool workspace_release_started = false;
  /// The source awaits final local resource cleanup.
  bool retirement_requested = false;
  /// Accumulated stream and timeline failures retained across asynchronous release.
  std::exception_ptr retirement_failure;
  /// Optional observation spanning local release or transfer of custody.
  std::optional<services::RuntimeDiagnosticSpan<VisualDiagnosticSink, VisualDiagnosticFact>>
      workspace_release_span;
  /// Native admission lifetime attached to retirement diagnostics.
  std::uint64_t generation = 0U;
  /// Imported semaphore ordering producer readiness and browser release.
  std::optional<gpu::ExternalGraphicsTimeline> timeline;
  /// Owned event descriptor announcing a newly published frame.
  ScopedFd edge;
  /// Shared mapping written before the frame notification.
  native::WorkspaceSurfaceFrameSignal signal;
  /// Next one-based sequence used to derive paired timeline points.
  std::uint64_t next_transfer = 1U;
  /// The channel already accepted a drop for this allocation.
  bool withdrawing = false;
  /// Shared producer-request flag cleared before signaling the writer.
  std::shared_ptr<std::atomic_bool> preparing = std::make_shared<std::atomic_bool>(false);
  /// Orders source GPU work and completion callbacks.
  gpu::ImageStream stream;
  /// Stable callback storage for the final release wait.
  Completion completion;
  /// Current physical offer retained through the matching settlement.
  std::optional<Transfer> transfer;
  /// Borrowed source callbacks serving this admitted workspace.
  const VisualSourceReader* producer = nullptr;
  /// A detach request has already been issued for existing content.
  bool detaching = false;
  /// The frame signal has been published for browser acquisition.
  bool exposed = false;
  /// The shell reported winning the matching physical generation gate.
  bool acquired = false;
  /// Final Vulkan release was submitted and a native wait is needed.
  bool release_requested = false;
  /// The native stream has queued the matching even timeline wait.
  bool release_submitted = false;
  /// Physical read completion is recorded pending channel acknowledgement.
  bool release_complete = false;
  /// Optional timing observation from release notification through retirement.
  std::optional<services::RuntimeDiagnosticSpan<VisualDiagnosticSink, VisualDiagnosticFact>>
      release_span;
  /// Pinned diagnostic samples retained through asynchronous transfers.
  std::unique_ptr<gpu::PinnedHostBuffer> pixels;
  /// Reusable CUDA scratch for sampled pixel values.
  std::unique_ptr<std::uint32_t, PixelDeviceDeleter> pixel_device;
  /// Paired pixel locations used to compare independent probe paths.
  std::array<std::uint32_t, 2U * kPixelSampleCount> pixel_coordinates{};
  /// Disable subsequent sampling after an observation failure.
  bool probe_failed = false;
  /// Sampled values await stream completion before reporting.
  bool probe_pending = false;
  /// Independent source-byte copies still require settlement.
  bool probe_source_copy_pending = false;
  /// Optional observer for publication and resource lifetime events.
  VisualDiagnosticSink diagnostics;

private:
  /// Bracket resource destruction with diagnostics without changing cleanup ownership.
  template <class Release>
  void Cleanup(VisualDiagnosticOperation started, VisualDiagnosticOperation completed,
               Release&& release) noexcept {
    services::RuntimeDiagnosticSpan span(diagnostics, [&] {
      return visual_diagnostic_boundary(
          VisualDiagnosticFact{
            .system = contracts::DiagnosticOwner::Presentation,
            .operation = started,
            .device = context.device(),
            .generation = generation,
            .context = {.surface_high = description.id_high,
                        .surface_low = description.id_low,
                        .workspace = native::workspace_source_diagnostic(description)}},
          completed);
    });
    std::forward<Release>(release)();
    span.FinishWith([](auto& fact) { fact.context.outcome = 1U; });
  }
};

native::WorkspaceReadIdentity Transfer::read_identity() const noexcept {
  const auto& frame = pending.submitted.observation.frame;
  return {source->id(),
          {{presentation_source_session(frame.source.kind), frame.revision},
           publication.presentation_revision},
          publication.transfer_sequence};
}

/// Drives workspace admission, timeline-ordered publication and retirement on the presentation
/// worker.
class NativePresentationWriter final : public PresentationNativeWriter {
public:
  /// Create an isolated context using the resolved device execution policy.
  NativePresentationWriter(VisualDeviceSettings settings,
                           PresentationNativeConfiguration configuration,
                           VisualDiagnosticSink diagnostics, gpu::DeviceExecution execution)
      : NativePresentationWriter(
            settings, std::move(configuration), diagnostics,
            gpu::DeviceContext(settings.device, gpu::cuda_image_copy_backend(),
                               gpu::DeviceContextMode::Isolated, settings.numa_node, execution)) {}

  /// Adopt the device context and open the import endpoint and completion wake, throwing on setup
  /// failure.
  NativePresentationWriter(VisualDeviceSettings settings,
                           PresentationNativeConfiguration configuration,
                           VisualDiagnosticSink diagnostics, gpu::DeviceContext context)
      : settings_(settings),
        configuration_(std::move(configuration)),
        diagnostics_(diagnostics),
        channel_(configuration_.import_socket, diagnostics_),
        context_(std::move(context)),
        wake_(std::make_shared<ScopedFd>(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK))) {
    if (wake_->get() < 0)
      throw std::runtime_error("presentation completion eventfd creation failed");
    completion_.fd = wake_->get();
    sources_.reserve(kSourceCapacity);
    if (configuration_.completion_acceptance) {
      configuration_.completion_acceptance->SetWake(
          [wake = wake_] { static_cast<void>(mmltk::common::io::signal_event_fd(wake->get())); });
    }
  }

  /// Disconnect acceptance callbacks before releasing probe storage and terminate if physical
  /// settlement fails.
  ~NativePresentationWriter() override {
    if (configuration_.completion_acceptance)
      configuration_.completion_acceptance->SetWake({});
    if (SettlePhysicalWork() != Retirement::Released)
      std::terminate();
    try {
      for (auto& source : sources_) {
        source->context.Bind();
        source->pixel_device.reset();
        if (source->pixels)
          static_cast<void>(source->pixels->ReleaseSettled());
      }
    } catch (...) {
      std::terminate();
    }
  }

  /// Apply an inclusive source cutoff and optionally request arena retirement, throwing on channel
  /// rejection.
  void WithdrawDisplay(PresentationSourceIdentity source, std::uint64_t withdrawn_product_revision,
                       bool retire_arenas) override {
    if (!channel_.withdraw_visible(source, withdrawn_product_revision))
      throw std::runtime_error("Firefox visible workspace withdrawal failed");
    if (retire_arenas) {
      for (auto* arena : {active_.get(), candidate_.get()})
        if (arena)
          arena->withdrawal_requested = true;
    }
  }

  /// Borrow a matching reader with workspace callbacks and throw on invalid or overlapping
  /// submissions.
  void Submit(PresentationSubmittedSource submitted, const VisualSourceReader& reader) override {
    if (!submitted.valid() || reader.source != submitted.observation.frame.source ||
        !reader.observe_workspace || !reader.request_workspace || pending_)
      throw std::invalid_argument("direct workspace submission is invalid");
    pending_ = Pending{.submitted = submitted,
                       .reader = &reader,
                       .link = diagnostics_.valid() ? services::DiagnosticSpanIds::Next()
                                                    : contracts::DiagnosticLink{}};
  }

  /// Process channel, GPU and retirement work for the current selection and propagate terminal
  /// errors.
  PresentationNativeOutcome Pump(std::uint64_t selection) override {
    {
      services::RuntimeDiagnosticSpan channel_span(diagnostics_, [&] {
        return visual_diagnostic_boundary(
            VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Presentation,
              .operation = VisualDiagnosticOperation::PresentationChannelPumpStarted,
              .device = settings_.device},
            VisualDiagnosticOperation::PresentationChannelPumpCompleted);
      });
      channel_.pump();
      channel_span.FinishWith([](auto& fact) { fact.context.outcome = 1U; });
    }
    if (const auto error = channel_.terminal_error())
      throw std::runtime_error(*error);
    while (auto retired = channel_.take_retirement()) {
      for (auto& source : sources_)
        if (source->id() == retired->id && source->generation == retired->generation)
          source->retirement_requested = true;
      for (auto& arena : retiring_)
        if (arena && arena->id == retired->id) {
          DiagnoseArena(VisualDiagnosticOperation::PresentationRetirement, *arena, 1U);
          arena.reset();
        }
    }
    while (auto transition = channel_.take_source_transition())
      ObserveSourceTransition(*transition);
    while (auto outcome = channel_.take_outcome())
      Accept(std::move(*outcome));
    if (channel_.take_capacity_wake() && configuration_.completion_acceptance)
      configuration_.completion_acceptance->ObserveCapacity();
    DrainCompletion();
    FinishSourceRetirements();
    RetireSources();
    PresentationNativeOutcome result;
    if (!ready_source_ && ((active_ && active_->withdrawal_requested) ||
                           (candidate_ && candidate_->withdrawal_requested))) {
      result.capability = Capability();
      if (pending_ && pending_->destination &&
          pending_->destination->preparing->load(std::memory_order_acquire))
        return result;
      const std::ptrdiff_t needed = int(active_ && active_->withdrawal_requested) +
                                    int(candidate_ && candidate_->withdrawal_requested);
      if (std::ranges::count_if(retiring_, [](const auto& arena) { return !arena; }) < needed)
        return result;
      if (pending_ && pending_->destination)
        pending_->destination->workspace->CancelDisplayWrite();
      pending_.reset();
      if (candidate_ && candidate_->withdrawal_requested)
        RetireArena(candidate_, VisualDiagnosticOperation::PresentationCandidateWithdrawal);
      if (active_ && active_->withdrawal_requested)
        RetireArena(active_, VisualDiagnosticOperation::PresentationActiveWithdrawal);
      result.progress = PresentationNativeProgress::BindingRetired;
    }
    if (!ready_source_ && pending_ && result.progress != PresentationNativeProgress::Published)
      result = Prepare(selection);
    result.capability = result.progress == PresentationNativeProgress::Published
                            ? result.publication.capability
                            : Capability();
    return result;
  }

  /// Borrow the current socket descriptor for connection and receipt readiness.
  int poll_fd() const noexcept override { return channel_.poll_fd(); }

  /// Return the peer key with its bound generation or an empty identity.
  PresentationGraphicsIdentity graphics() const noexcept override {
    const auto generation = channel_.binding_generation();
    return generation
               ? PresentationGraphicsIdentity{graphics_id_.high, graphics_id_.low, generation}
               : PresentationGraphicsIdentity{};
  }

  /// Borrow the event counter shared by producer and completion callbacks.
  int completion_fd() const noexcept override { return wake_->get(); }

  /// Include socket write readiness while outbound work is blocked.
  bool wants_write() const noexcept override { return channel_.wants_write(); }

  /// Restrict future admissions to this browser group.
  void SetExpectedBrowserProcessGroup(pid_t group) override {
    channel_.set_expected_process_group(group);
  }

  /// After confirmed browser loss, close the channel and distinguish released resources, cleanup
  /// errors and unresolved read ownership.
  Retirement BrowserPeerLost() noexcept override {
    static_cast<void>(channel_.consume_peer_loss());
    channel_.close();
    for (auto& source : sources_)
      if (source->workspace)
        source->workspace->Withdraw();
    const auto settlement = SettlePhysicalWork(true);
    if (settlement != Retirement::Released)
      return settlement;
    bool released = true;
    try {
      for (auto& source : sources_) {
        source->retirement_requested = true;
      }
      while (!sources_.empty()) {
        released = !FinishSourceRetirements(false) && released;
        if (sources_.empty())
          break;
        // Queued requests are weak. Only an executing synchronous attempt
        // can retain a detached allocation here; attached raw custody is
        // handed to its producer without waiting.
        pollfd wake{wake_->get(), POLLIN, 0};
        const int status = mmltk::common::io::poll_descriptors({&wake, 1});
        if (status < 0 || (wake.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
          return Retirement::UnsafeFailure;
        const auto read = mmltk::common::io::read_counter_fd(wake_->get());
        if (read.bytes < 0 && read.error != EAGAIN)
          return Retirement::UnsafeFailure;
      }
      for (const auto* arena :
           {active_.get(), candidate_.get(), retiring_[0].get(), retiring_[1].get()})
        if (arena)
          DiagnoseArena(VisualDiagnosticOperation::PresentationRetirement, *arena,
                        released ? 1U : 0U);
      active_.reset();
      candidate_.reset();
      for (auto& arena : retiring_)
        arena.reset();
      pending_.reset();
    } catch (...) {
      return Retirement::UnsafeFailure;
    }
    return released ? Retirement::Released : Retirement::ReleasedWithFailure;
  }

  /// Report acquired reads preserved by the terminal owner.
  void TerminalCustodyInstalled() noexcept override {
    for (const auto& source : sources_)
      if (source->transfer && source->workspace->Acquired(source->transfer->physical_revision))
        Diagnose(VisualDiagnosticOperation::PresentationTerminalReadRetained, *source->transfer,
                 1U);
  }

private:
  /// Queue a CUDA callback with storage valid through stream settlement or throw on submission
  /// failure.
  static void EnqueueCompletion(gpu::ImageStream& stream, Completion& completion) {
    if (cudaStreamAddCallback(
            reinterpret_cast<cudaStream_t>(stream.native_handle()),
            [](cudaStream_t, cudaError_t status, void* pointer) {
              auto& signal = *static_cast<Completion*>(pointer);
              signal.status = status;
              signal.ready.store(true, std::memory_order_release);
              static_cast<void>(mmltk::common::io::signal_event_fd(signal.fd));
            },
            &completion, 0U) != cudaSuccess)
      throw std::runtime_error("presentation completion submission failed");
  }

  /// Complete and relinquish the optional direct product read.
  void ReleaseRead() noexcept {
    if (source_read_)
      source_read_->Complete();
    source_read_.reset();
  }

  /// Resolve GPU work and acquired reads, requiring terminal browser evidence to replace missing
  /// socket receipts.
  Retirement SettlePhysicalWork(bool browser_terminal = false) noexcept {
    if (auto* source = ready_source_ ? ready_source_ : transfer_ ? transfer_->source : nullptr) {
      const auto ready = source->stream.Settle();
      if (!ready.completion_reached || ready.failure || completion_.status != cudaSuccess) {
        if (source_read_)
          source_read_->Quarantine();
        return Retirement::UnsafeFailure;
      }
    }
    ReleaseRead();
    ready_source_ = nullptr;
    completion_.ready.store(false, std::memory_order_release);
    auto result = Retirement::Released;
    for (auto& source : sources_) {
      if (!source->workspace)
        continue;
      try {
        source->context.Bind();
        if (source->release_requested && !source->release_submitted)
          SubmitRelease(*source);
      } catch (...) {
        return Retirement::UnsafeFailure;
      }
      const bool acquired =
          source->transfer && source->workspace->Acquired(source->transfer->physical_revision);
      // A lost socket notification is not GPU completion. After browser
      // shutdown, its terminal dispatcher receipt proves the exact read
      // and final Vulkan release completed even if Acquired never arrived.
      const bool terminal_complete =
          browser_terminal && acquired &&
          source->workspace->TerminalReadComplete(source->transfer->physical_revision);
      if (source->release_submitted && !acquired && !source->release_complete)
        return Retirement::UnsafeFailure;
      const auto status =
          source->transfer
              ? cudaStreamQuery(reinterpret_cast<cudaStream_t>(source->stream.native_handle()))
              : cudaSuccess;
      if (status != cudaSuccess && status != cudaErrorNotReady)
        return Retirement::UnsafeFailure;
      if (source->completion.ready.load(std::memory_order_acquire) &&
          source->completion.status != cudaSuccess)
        return Retirement::UnsafeFailure;
      if ((acquired && !source->release_submitted && !terminal_complete) ||
          (acquired && source->release_submitted && status == cudaErrorNotReady &&
           !terminal_complete)) {
        if (!browser_terminal)
          return Retirement::UnsafeFailure;
        result = Retirement::RetainedBrowserRead;
        continue;
      }
      const auto settled = source->stream.Settle();
      if (!settled.completion_reached || settled.failure ||
          (source->completion.ready.load(std::memory_order_acquire) &&
           source->completion.status != cudaSuccess))
        return Retirement::UnsafeFailure;
      if (acquired && !source->release_complete &&
          (source->release_submitted || terminal_complete)) {
        try {
          source->CompleteRead();
        } catch (...) {
          return Retirement::UnsafeFailure;
        }
      }
      if (browser_terminal && source->transfer && source->release_complete)
        Diagnose(VisualDiagnosticOperation::PresentationTerminalReadCompleted, *source->transfer,
                 1U);
      source->workspace->CancelDisplayWrite();
      source->RetireTransfer();
    }
    if (ready_span_)
      ready_span_->FinishWith([](auto& fact) { fact.context.outcome = 1U; });
    ready_span_.reset();
    transfer_.reset();
    return result;
  }

  /// Consume ready and release callbacks, acknowledge settled reads and throw on asynchronous
  /// failures.
  void DrainCompletion() {
    const auto read = mmltk::common::io::read_counter_fd(wake_->get());
    if (read.bytes < 0 && read.error != EAGAIN)
      throw std::runtime_error("presentation completion wake failed");
    if (completion_.ready.exchange(false, std::memory_order_acq_rel)) {
      if (completion_.status != cudaSuccess)
        throw std::runtime_error("presentation asynchronous graphics work failed");
      if (!ready_source_ || !ready_source_->transfer)
        throw std::runtime_error("presentation ready completion has no publication");
      if (ready_span_)
        ready_span_->FinishWith([](auto& fact) { fact.context.outcome = 1U; });
      ready_span_.reset();
      ReportPixels(*ready_source_->transfer);
      ReleaseRead();
      auto& source = *std::exchange(ready_source_, nullptr);
      if (source.release_requested)
        SubmitRelease(source);
    }
    for (auto& source : sources_) {
      if (!source->transfer)
        continue;
      auto& transfer = *source->transfer;
      if (configuration_.completion_acceptance &&
          source->completion.ready.load(std::memory_order_acquire) &&
          configuration_.completion_acceptance->Hold(
              {source->description.id_high, source->description.id_low,
               transfer.publication.transfer_sequence, transfer.publication.presentation_revision}))
        continue;
      if (source->completion.ready.exchange(false, std::memory_order_acq_rel)) {
        if (source->completion.status != cudaSuccess)
          throw std::runtime_error("presentation asynchronous source release failed");
        ReportPixels(transfer, VisualDiagnosticOperation::PresentationPixelAfterRelease);
        source->CompleteRead();
      }
      if (source->release_complete && channel_.read_settled(transfer.read_identity()))
        source->RetireTransfer();
    }
  }

  /// Project negotiated capacity and readiness for a single destination.
  static PresentationCapability CapabilityOf(const SampleArena& arena) noexcept {
    return {.surface_high = arena.id.high,
            .surface_low = arena.id.low,
            .extent = arena.extent,
            .generation = arena.generation,
            .condition = arena.ready ? PresentationCapabilityCondition::Ready
                                     : PresentationCapabilityCondition::Admitted};
  }

  /// Advertise the candidate if present or the active arena otherwise, returning empty if that
  /// choice is unclaimable.
  PresentationCapability Capability() const noexcept {
    const auto* arena = candidate_ ? candidate_.get() : active_.get();
    return arena && channel_.claimable(arena->id) ? CapabilityOf(*arena) : PresentationCapability{};
  }

  /// Check that both pixel dimensions fit without reallocating.
  static bool Contains(const SampleArena& arena, VisualExtent extent) noexcept {
    return arena.extent.width >= extent.width && arena.extent.height >= extent.height;
  }

  /// Move the arena to a retirement slot and withdraw its sources, throwing on insufficient
  /// capacity or failed submission.
  void RetireArena(std::unique_ptr<SampleArena>& arena, VisualDiagnosticOperation operation) {
    const auto slot = std::ranges::find_if(retiring_, [](const auto& value) { return !value; });
    if (slot == retiring_.end())
      throw std::runtime_error("Firefox arena retirement capacity exceeded");
    const auto withdrawal = channel_.withdraw(arena->id);
    if (withdrawal.progress == native::WorkspaceSurfaceWithdrawalProgress::Invalid ||
        withdrawal.progress == native::WorkspaceSurfaceWithdrawalProgress::Capacity)
      throw std::runtime_error("Firefox arena withdrawal failed");
    DiagnoseArena(operation, *arena, 1U);
    *slot = std::move(arena);
    RetireSources();
  }

  /// Reuse or grow within three live arenas, returning null while replacement or retirement is
  /// blocked.
  SampleArena* EnsureArena(VisualExtent extent) {
    if (candidate_) {
      if (Contains(*candidate_, extent))
        return candidate_.get();
      if (configuration_.completion_acceptance &&
          configuration_.completion_acceptance->SupersessionHeld())
        return nullptr;
      if (candidate_->ready &&
          std::ranges::any_of(retiring_, [](const auto& arena) { return !arena; }))
        RetireArena(candidate_, VisualDiagnosticOperation::PresentationCandidateWithdrawal);
      return nullptr;
    }
    if (active_ && Contains(*active_, extent))
      return active_.get();
    // A retained browser fallback can outlive a newer native publication
    // that was superseded before acquisition. Admit the third arena so
    // growth can replace that intermediate image without waiting for the
    // fallback it must preserve. Every retiring arena still needs its
    // own physical retirement receipt.
    const auto live =
        std::ranges::count_if(retiring_, [](const auto& arena) { return bool(arena); }) +
        bool(active_);
    if (live >= 3)
      return nullptr;
    auto arena = std::make_unique<SampleArena>();
    arena->id = native::WorkspaceSurfaceImportId::generate();
    arena->generation = mmltk::common::types::take_monotonic_identity(next_generation_);
    arena->submitted = pending_->submitted;
    arena->extent = {active_ ? std::max(active_->extent.width, extent.width) : extent.width,
                     active_ ? std::max(active_->extent.height, extent.height) : extent.height};
    if (pending_supersession_acceptance_ && active_ &&
        pending_->submitted.observation.frame.source.kind == PresentationSourceKind::Upscale) {
      pending_supersession_acceptance_ = false;
      arena->extent = active_->extent;
      if (configuration_.completion_acceptance)
        configuration_.completion_acceptance->HoldSupersession(arena->id.high, arena->id.low);
    }
    DiagnoseArena(VisualDiagnosticOperation::PresentationArenaAdvertised, *arena, 1U);
    if (!channel_.admit_arena(arena->id, arena->generation, arena->extent.width,
                              arena->extent.height, arena->submitted.selection_generation,
                              arena->submitted.observation.frame.revision))
      return nullptr;
    candidate_ = std::move(arena);
    return candidate_.get();
  }

  /// Validate the browser device layout and enforce the configured minimum allocation bytes.
  gpu::ImageWorkspaceLayout Layout(const SampleArena& arena) const {
    if (!arena.context)
      throw std::runtime_error("Firefox workspace device is unresolved");
    const auto& packet = arena.layout;
    gpu::ImageWorkspaceLayout layout{.device_incarnation = packet.device_incarnation,
                                     .device = arena.context->device(),
                                     .width = packet.width,
                                     .height = packet.height,
                                     .pitch_bytes = packet.stride,
                                     .offset_bytes = packet.offset,
                                     .required_allocation_bytes = std::max<std::uint64_t>(
                                         packet.size, configuration_.minimum_allocation_bytes),
                                     .alignment_bytes = packet.alignment,
                                     .dedicated = packet.dedicated != 0U,
                                     .direct_sampling = packet.direct_sampling != 0U};
    std::ranges::copy(packet.device_uuid, layout.device_uuid.begin());
    if (!layout.valid())
      throw std::runtime_error("Firefox returned an invalid workspace layout");
    return layout;
  }

  /// Request producer work with a weak wake and cancel the reservation if dispatch throws.
  void Request(const VisualSourceReader& reader, const gpu::ImageWorkspaceObservation& observed,
               AdmittedSource& source, bool detach_only = false) {
    source.preparing->store(true, std::memory_order_release);
    VisualWorkspaceRequest request{
      .product_owner = observed.product_owner,
      .product_revision = observed.product_revision,
      .detach_only = detach_only,
      .destination = source.workspace,
      .ready = [completion = source.preparing, weak = std::weak_ptr{wake_}] {
        completion->store(false, std::memory_order_release);
        if (const auto wake = weak.lock())
          static_cast<void>(mmltk::common::io::signal_event_fd(wake->get()));
      }};
    if (diagnostics_.valid()) {
      auto context =
          presentation_diagnostic_fact(VisualDiagnosticOperation::PresentationWorkspaceService,
                                       {.submitted = pending_->submitted}, settings_.device)
              .context;
      context.workspace = native::workspace_source_diagnostic(source.description);
      request.diagnostics = std::make_shared<const VisualWorkspaceDiagnostics>(
          VisualWorkspaceDiagnostics{diagnostics_, context});
    }
    try {
      reader.request_workspace(std::move(request));
    } catch (...) {
      source.preparing->store(false, std::memory_order_release);
      source.workspace->CancelDisplayWrite();
      throw;
    }
  }

  /// Resolve the browser-selected device or adopt an imported source without replacing newer
  /// producer demand.
  void Accept(native::WorkspaceSurfaceImportOutcome outcome) {
    if (candidate_ && candidate_->id == outcome.id) {
      DiagnoseArena(VisualDiagnosticOperation::PresentationImportOutcome, *candidate_,
                    outcome.imported ? 1U : 0U);
      if (!outcome.imported) {
        if (candidate_->withdrawal_requested)
          return;
        throw std::runtime_error("Firefox arena admission failed");
      }
      if (outcome.layout.opcode != abi::Opcode::ArenaReady ||
          outcome.layout.width != candidate_->extent.width ||
          outcome.layout.height != candidate_->extent.height)
        throw std::runtime_error("Firefox arena layout identity mismatch");
      candidate_->layout = outcome.layout;
      // Browser display selection and each producer's compute selection
      // are independent. Resolve the exported allocation once at arena
      // admission; retain that context through old arena retirement.
      context_ =
          context_.OnDevice(gpu::resolve_device_uuid(std::to_array(outcome.layout.device_uuid)));
      candidate_->context = context_;
      static_cast<void>(Layout(*candidate_));
      candidate_->ready = true;
      return;
    }
    for (auto& source : sources_) {
      if (source->id() != outcome.id)
        continue;
      if (!outcome.imported) {
        if (source->withdrawing ||
            (active_ && active_->id == source->arena() && active_->withdrawal_requested) ||
            (candidate_ && candidate_->id == source->arena() && candidate_->withdrawal_requested))
          return;
        throw std::runtime_error("Firefox source admission failed");
      }
      if (source->withdrawing)
        return;
      if (outcome.memory_descriptor.get() < 0)
        throw std::runtime_error("Firefox source memory is unavailable");
      if (outcome.timeline_descriptor.get() < 0)
        throw std::runtime_error("Firefox source timeline is unavailable");
      source->context.Bind();
      DiagnoseSource(VisualDiagnosticOperation::PresentationSourceTimelineImportStarted, *source,
                     0U);
      source->timeline.emplace(std::move(outcome.timeline_descriptor));
      if (!source->workspace->QueueAllocation(std::move(outcome.memory_descriptor)))
        return;
      source->workspace->Admit(source->workspace->identity(),
                               source->description.device_incarnation);
      DiagnoseSource(VisualDiagnosticOperation::PresentationSourceReady, *source, 1U);
      const auto* arena =
          candidate_ && candidate_->id == source->arena() ? candidate_.get() : active_.get();
      if (!arena || arena->id != source->arena())
        throw std::runtime_error("Firefox source belongs to a retired arena");
      // Prepare owns current producer demand. A delayed import receipt
      // must not replace it with the product that initiated this source.
      return;
    }
    throw std::runtime_error("Firefox returned an unknown source admission");
  }

  /// Withdraw producer access and defer the physical drop while a read or transfer owns the source.
  void Withdraw(AdmittedSource& source) {
    if (source.withdrawing)
      return;
    source.workspace->Withdraw();
    if (source.acquired || source.release_submitted || ready_source_ == &source ||
        (transfer_ && transfer_->source == &source) ||
        (source.transfer && source.workspace->Acquired(source.transfer->physical_revision)))
      return;
    const auto withdrawal = channel_.withdraw(source.id());
    if (withdrawal.progress == native::WorkspaceSurfaceWithdrawalProgress::Invalid ||
        withdrawal.progress == native::WorkspaceSurfaceWithdrawalProgress::Capacity)
      throw std::runtime_error("Firefox source withdrawal failed");
    source.withdrawing = true;
    DiagnoseSource(VisualDiagnosticOperation::PresentationSourceWithdrawal, source, 1U);
  }

  /// Initiate withdrawal for retired storage and sources of retiring arenas.
  void RetireSources() {
    for (auto& source : sources_)
      if (source->workspace &&
          (source->workspace->retired() || std::ranges::any_of(retiring_, [&](const auto& arena) {
             return arena && source->arena() == arena->id;
           })))
        Withdraw(*source);
  }

  /// Reap completed source releases and combine failures, optionally rethrowing them.
  std::exception_ptr FinishSourceRetirements(bool propagate = true) {
    std::exception_ptr failure;
    std::erase_if(sources_, [&](auto& source) {
      if (!source->retirement_requested || source.get() == ready_source_)
        return false;
      if (!source->workspace_release_started) {
        source->context.Bind();
        DiagnoseSource(VisualDiagnosticOperation::PresentationSourceRetirementStarted, *source, 0U);
      }
      const auto released = source->ReleaseWorkspace();
      if (!released)
        return false;
      failure = gpu::combine_image_failures(failure, *released);
      DiagnoseSource(VisualDiagnosticOperation::PresentationSourceRetirement, *source,
                     *released ? 0U : 1U);
      return true;
    });
    if (failure && propagate)
      std::rethrow_exception(failure);
    return failure;
  }

  /// Discard stale demand while returning its submission identity.
  PresentationNativeOutcome Supersede() {
    const auto submitted = pending_->submitted;
    pending_.reset();
    return {.progress = PresentationNativeProgress::Superseded, .submitted = submitted};
  }

  /// Match current producer demand to admitted capacity, reserve content and queue GPU readiness.
  PresentationNativeOutcome Prepare(std::uint64_t selection) {
    const auto wait = [&](std::string_view reason, const SampleArena* arena = nullptr,
                          const gpu::ImageWorkspaceObservation* observed = nullptr,
                          const AdmittedSource* source = nullptr) {
      diagnostics_.Emit([&] {
        auto fact = presentation_diagnostic_fact(
            VisualDiagnosticOperation::PresentationWorkspaceWait,
            {.submitted = pending_->submitted,
             .publication = {.capability =
                                 arena ? CapabilityOf(*arena) : PresentationCapability{}}},
            settings_.device);
        fact.failure_detail = reason;
        auto& progress = fact.context.workspace_progress;
        progress.requested_product_revision = pending_->submitted.observation.frame.revision;
        progress.suppressed_request_owner = pending_->requested_owner;
        progress.live_source_count = sources_.size();
        if (arena && arena->ready) {
          const auto layout = Layout(*arena);
          progress.expected_workspace_pitch = layout.pitch_bytes;
          progress.expected_workspace_bytes = layout.required_allocation_bytes;
          progress.expected_device_incarnation = layout.device_incarnation;
          progress.workspace_layout_matches =
              observed && observed->workspace && observed->workspace->layout() == layout;
        }
        if (source) {
          fact.context.workspace = native::workspace_source_diagnostic(source->description);
          progress.admitted_allocation = source->workspace->identity();
          progress.source_timeline_imported = source->timeline.has_value();
          progress.source_acquired = source->acquired;
          progress.source_release_submitted = source->release_submitted;
          progress.source_withdrawing = source->withdrawing;
          const auto access = source->workspace->ObserveAccess();
          progress.admitted_access = access.access;
          progress.admitted_generation = access.generation;
          progress.admitted_display_held = access.display_held;
          progress.admitted_write_reserved = access.write_reserved;
          progress.admitted_completion_pending = access.completion_pending;
        }
        if (observed) {
          progress.requested_product_owner = observed->product_owner;
          progress.observed_product_owner = observed->product_owner;
          progress.observed_product_revision = observed->product_revision;
          if (observed->workspace) {
            observe_workspace_storage(fact.context, *observed->workspace);
          }
        }
        return fact;
      });
      return PresentationNativeOutcome{};
    };
    if (!channel_.connected())
      return wait("peer_unavailable");
    if (pending_->destination && pending_->destination->preparing->load(std::memory_order_acquire))
      return wait("producer_finalization_pending", nullptr, nullptr, pending_->destination);
    if (pending_->submitted.selection_generation != selection) {
      if (pending_->destination)
        pending_->destination->workspace->CancelDisplayWrite();
      return Supersede();
    }
    const auto& frame = pending_->submitted.observation.frame;
    auto* arena = EnsureArena(frame.extent);
    if (!arena || !arena->ready)
      return wait(arena ? "arena_not_ready" : "arena_unavailable", arena);
    gpu::ImageWorkspaceObservation observed;
    if (pending_->requested_owner == 0U) {
      observed = pending_->reader->observe_workspace();
      if (observed.product_owner == 0U)
        return wait("product_unavailable", arena, &observed);
      if (observed.product_revision != frame.revision) {
        if (pending_->destination)
          pending_->destination->workspace->CancelDisplayWrite();
        return Supersede();
      }
    }
    auto* admitted = pending_->destination;
    if (!admitted) {
      const auto* pool = observed.source_pool;
      const bool peer =
          pool && !std::ranges::equal(pool->backing().uuid, arena->layout.device_uuid);
      if (pool &&
          (!pool->available() || pool->backing().kind != gpu::SourceBacking::ExporterDmaBuf))
        throw std::runtime_error("typed Live presentation requires an available source DMA-BUF");
      if (peer)
        pool = gpu::DeviceDmaSession::Application().Find(arena->context->device());
      if (observed.source_pool &&
          (!pool || !pool->available() || !arena->layout.direct_sampling ||
           pool->backing().kind != gpu::SourceBacking::ExporterDmaBuf ||
           !std::ranges::equal(pool->backing().uuid, arena->layout.device_uuid)))
        throw std::runtime_error("typed Live presentation requires an available display DMA-BUF");
      const auto compatible = [&](const auto& source) {
        return !pool || (source->peer_output == peer &&
                         source->description.source_epoch == pool->backing().epoch &&
                         source->description.source_inode == pool->backing().inode);
      };
      const auto ready = [](const auto& source) {
        return !source->exposed && !source->transfer &&
               !source->preparing->load(std::memory_order_acquire);
      };
      const auto available = [&](const auto& source) {
        return !source->withdrawing && source->arena() == arena->id && ready(source);
      };
      for (auto& source : sources_) {
        if (compatible(source) && source->workspace == observed.workspace && available(source)) {
          admitted = source.get();
          break;
        }
      }
      for (auto& source : sources_)
        if (!admitted && compatible(source) && available(source)) {
          admitted = source.get();
          break;
        }
      if (!admitted) {
        const auto count = std::ranges::count_if(sources_, [&](const auto& source) {
          return !source->withdrawing && source->arena() == arena->id;
        });
        if (pool && count == 2) {
          for (auto& prior : sources_) {
            if (prior->arena() == arena->id && !prior->withdrawing && !compatible(prior) &&
                ready(prior)) {
              Withdraw(*prior);
              break;
            }
          }
        }
        if (count == 2 || sources_.size() == kSourceCapacity)
          return wait("shared_back_slot_unavailable", arena, &observed);
        const auto id = native::WorkspaceSurfaceImportId::generate();
        auto workspace = gpu::ImageWorkspace::Create(*arena->context, Layout(*arena));
        if (peer)
          workspace->ConfigurePeerOutput(*pool);
        auto packet = arena->layout;
        packet.opcode = abi::Opcode::Allocate;
        packet.descriptors = abi::descriptor_count(packet.opcode, pool != nullptr);
        if (pool) {
          const auto& physical = pool->backing();
          packet.source_epoch = physical.epoch;
          packet.source_inode = physical.inode;
          packet.source_bytes = physical.resident_bytes;
          packet.source_buffer_bytes = gpu::dma_buffer_mapping_bytes();
          packet.source_alignment = physical.alignment;
          packet.source_memory_type = physical.memory_type;
          packet.source_usage = physical.usage;
          packet.source_dedicated = physical.dedicated;
          packet.source_version = physical.version;
        }
        packet.id_high = id.high;
        packet.id_low = id.low;
        packet.arena_high = arena->id.high;
        packet.arena_low = arena->id.low;
        packet.allocation_identity = workspace->identity();
        packet.size = workspace->allocation_bytes();
        auto source =
            std::make_unique<AdmittedSource>(packet, *arena->context, wake_->get(), diagnostics_);
        source->peer_output = peer;
        source->AdoptWorkspace(std::move(workspace), wake_);
        source->generation = mmltk::common::types::take_monotonic_identity(next_generation_);
        source->edge.reset(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
        if (source->edge.get() < 0)
          throw std::runtime_error("native source eventfd creation failed");
        source->signal = native::WorkspaceSurfaceFrameSignal::create();
        auto access = source->workspace->ExportAccessDescriptor();
        if (!channel_.admit_source(source->description, source->generation, source->edge.get(),
                                   source->signal.descriptor(), access.get(),
                                   pending_->submitted.selection_generation, frame.revision,
                                   pool ? pool->registration_fd() : -1))
          return wait("source_admission_backpressure", arena, &observed);
        admitted = source.get();
        sources_.push_back(std::move(source));
      }
      pending_->destination = admitted;
    }
    if (!admitted->timeline || !admitted->workspace->admitted())
      return wait("source_admission_pending", arena, &observed, admitted);
    if (admitted->producer && admitted->producer != pending_->reader &&
        admitted->workspace->product_owner() != 0U) {
      if (!admitted->detaching) {
        admitted->detaching = true;
        Request(*admitted->producer, {}, *admitted, true);
      }
      return wait("previous_raw_product_detachment", arena, &observed, admitted);
    }
    admitted->detaching = false;
    admitted->producer = pending_->reader;
    services::RuntimeDiagnosticSpan borrow_span(
        diagnostics_,
        [&] {
          auto fact = presentation_diagnostic_fact(
              VisualDiagnosticOperation::PresentationSourceBorrowStarted,
              {.submitted = pending_->submitted,
               .publication = {.capability = CapabilityOf(*arena)},
               .link = pending_->link},
              settings_.device);
          fact.context.workspace = native::workspace_source_diagnostic(admitted->description);
          return visual_diagnostic_boundary(
              fact, VisualDiagnosticOperation::PresentationSourceBorrowCompleted);
        },
        pending_->link);
    if (pending_->requested_owner == 0U) {
      const bool direct = observed.workspace == admitted->workspace &&
                          admitted->workspace->Contains({observed.product_owner, frame.revision});
      auto raw = direct ? pending_->reader->borrow() : gpu::BorrowedImageProductReadView{};
      if (direct && (!raw.valid() || raw.plane(0U).revision() != frame.revision))
        return Supersede();
      const auto reservation =
          admitted->ReserveDisplayWrite(*pending_->reader, pending_->submitted.observation);
      if (!reservation) {
        if (reservation.error() == PresentationNativeProgress::Waiting)
          return wait("shared_back_slot_unavailable", arena, &observed, admitted);
        return Supersede();
      }
      pending_->requested_owner = observed.product_owner;
      if (direct) {
        source_read_.emplace(std::move(raw));
      } else {
        admitted->workspace->InvalidateWrite();
        Request(*pending_->reader, observed, *admitted);
        return wait("producer_finalization_pending", arena, &observed, admitted);
      }
    }
    if (!admitted->ConfirmDisplayContent({pending_->requested_owner, frame.revision})) {
      ReleaseRead();
      return Supersede();
    }
    try {
      borrow_span.FinishWith([](auto& fact) { fact.context.outcome = 1U; });
      const auto transfer = mmltk::common::types::take_monotonic_identity(admitted->next_transfer);
      const auto sampled = admitted->workspace->SampledSource();
      transfer_.emplace(Transfer{
        .source = admitted,
        .pending = std::move(*pending_),
        .publication = {.capability = CapabilityOf(*arena),
                        .timeline_ready = native::detail::workspace_timeline_ready(transfer),
                        .presentation_revision =
                            mmltk::common::types::take_monotonic_identity(next_publication_),
                        .transfer_sequence = transfer},
        .plane = sampled.read ? sampled.clean()
                              : admitted->workspace->plane(frame.extent.width, frame.extent.height),
        .physical_revision = admitted->workspace->revision(),
        .sample = sampled_view(sampled, admitted->description)});
      diagnostics_.Emit([&] {
        auto fact =
            Fact(VisualDiagnosticOperation::PresentationSourceReadSubmitted, *transfer_, 0U);
        fact.value = 0U;
        fact.context.publication = {};
        fact.context.transfer = {};
        return fact;
      });
      SamplePixels(*transfer_, admitted->stream);
      ready_span_.emplace(
          diagnostics_,
          [&] {
            return visual_diagnostic_boundary(
                Fact(VisualDiagnosticOperation::PresentationReadySyncStarted, *transfer_, 0U),
                VisualDiagnosticOperation::PresentationReadySyncCompleted);
          },
          transfer_->pending.link);
      admitted->timeline->SignalReady(
          reinterpret_cast<cudaStream_t>(admitted->stream.native_handle()),
          transfer_->publication.timeline_ready);
      ready_source_ = admitted;
      EnqueueCompletion(admitted->stream, completion_);
      pending_.reset();
      // Vulkan waits on the queued timeline value. The CPU callback retains
      // native read custody and reports asynchronous failure; it is not an
      // additional prerequisite for offering the image to Firefox.
      return Publish();
    } catch (...) {
      static_cast<void>(SettlePhysicalWork());
      throw;
    }
  }

  /// Offer the frame after queuing timeline readiness, reserving external read ownership for
  /// subsequent acquisition.
  PresentationNativeOutcome Publish() {
    auto& source = *transfer_->source;
    source.transfer = std::move(transfer_);
    transfer_.reset();
    auto& transfer = *source.transfer;
    const auto& frame = transfer.pending.submitted.observation.frame;
    // A timeline-ordered offer consumes no external read. Acquisition owns the
    // read; only its submitted Vulkan release can arm native completion.
    static_cast<void>(channel_.take_capacity_wake());
    const auto read = transfer.read_identity();
    native::detail::publish_workspace_frame_signal(
        source.signal.mapping(), transfer.publication.timeline_ready, read.transfer_sequence,
        native::WorkspacePresentationLayer::Primary, read.sample.content,
        read.sample.presentation_revision, frame.extent.width, frame.extent.height,
        transfer.physical_revision, source.metadata, transfer.sample);
    source.workspace->CancelWrite();
    source.exposed = true;
    if (!mmltk::common::io::signal_event_fd(source.edge.get()))
      throw std::runtime_error("native source frame publication failed");
    Diagnose(VisualDiagnosticOperation::PresentationFrameEdge, transfer,
             transfer.publication.timeline_ready);
    if (candidate_ && source.arena() == candidate_->id) {
      if (active_)
        RetireArena(active_, VisualDiagnosticOperation::PresentationActiveWithdrawal);
      active_ = std::move(candidate_);
      DiagnoseArena(VisualDiagnosticOperation::PresentationReplacement, *active_, 1U);
    }
    PresentationNativeOutcome outcome{.progress = PresentationNativeProgress::Published,
                                      .submitted = transfer.pending.submitted,
                                      .publication = transfer.publication,
                                      .diagnostic_link = transfer.pending.link};
    return outcome;
  }

  /// Match binding retirement or exact read receipts and reject duplicate or out-of-order ownership
  /// transitions.
  void ObserveSourceTransition(const abi::Record& record) {
    if (record.opcode == abi::Opcode::BindingRetired) {
      const native::WorkspaceSurfaceImportId id{record.id_high, record.id_low};
      for (auto* arena : {active_.get(), candidate_.get()})
        if (arena && arena->id == id)
          arena->withdrawal_requested = true;
      return;
    }
    const auto read = native::WorkspaceReadIdentity::decode(record);
    const auto found =
        std::ranges::find_if(sources_, [&](const auto& source) { return source->id() == read.id; });
    if (found == sources_.end())
      throw std::runtime_error("workspace acquisition source is unavailable");
    auto& source = **found;
    if (!source.transfer || source.release_requested)
      throw std::runtime_error("workspace source transition is duplicate or unavailable");
    auto& transfer = *source.transfer;
    if (read != transfer.read_identity() || !source.workspace->Acquired(transfer.physical_revision))
      throw std::runtime_error(
          "workspace acquisition does not own the exact completed publication");
    if (record.opcode == abi::Opcode::Acquired) {
      if (source.acquired)
        throw std::runtime_error("workspace acquisition is duplicate");
      source.acquired = true;
      source.workspace->ObserveSubmission(transfer.physical_revision, read.transfer_sequence,
                                          read.sample.presentation_revision);
      return;
    }
    if (record.opcode != abi::Opcode::ReleaseSubmitted || !source.acquired)
      throw std::runtime_error("workspace release submission has no acquisition");
    source.release_span.emplace(
        diagnostics_,
        [&] {
          return visual_diagnostic_boundary(
              Fact(VisualDiagnosticOperation::PresentationReleaseWaitStarted, transfer, 0U),
              VisualDiagnosticOperation::PresentationReleaseWaitCompleted);
        },
        transfer.pending.link);
    source.release_requested = true;
    // Keep the two diagnostic samples ordered in their persistent storage.
    // This does not gate Vulkan acquisition or display on CPU observation.
    if (&source != ready_source_)
      SubmitRelease(source);
  }

  /// Wait for the matching even timeline point and enqueue final completion.
  void SubmitRelease(AdmittedSource& source) {
    auto& transfer = *source.transfer;
    source.context.Bind();
    source.timeline->WaitForRelease(reinterpret_cast<cudaStream_t>(source.stream.native_handle()),
                                    transfer.publication.timeline_ready + 1U);
    source.release_submitted = true;
    SamplePixels(transfer, source.stream);
    EnqueueCompletion(source.stream, source.completion);
  }

  /// Sample direct source bytes or compare RGBA kernel output against independent copies, retaining
  /// host storage through settlement.
  void SamplePixels(Transfer& transfer, gpu::ImageStream& stream) noexcept {
    auto& source = *transfer.source;
    if (!diagnostics_.pixel_probes_enabled() || source.probe_failed)
      return;
    source.probe_source_copy_pending = false;
    try {
      if (!source.pixels) {
        source.pixels = gpu::PinnedHostBuffer::ForCurrentDevice();
        source.pixels->ensure_bytes(2U * kPixelSampleCount * sizeof(std::uint32_t));
        void* memory = nullptr;
        if (cudaMalloc(&memory, kPixelSampleCount * sizeof(std::uint32_t)) != cudaSuccess)
          throw std::runtime_error("probe allocation failed");
        source.pixel_device.reset(static_cast<std::uint32_t*>(memory));
      }
      const auto plane = transfer.plane;
      std::array<std::uint32_t, 2U * kPixelSampleCount> coordinates{};
      const auto coordinate = [](std::size_t index, std::uint32_t size) {
        const std::array points{0U, std::min(191U, size - 1U), std::min(383U, size - 1U),
                                (size - 1U) / 2U, size - 1U};
        return points[index];
      };
      for (std::size_t index = 0U; index != kPixelSampleCount; ++index) {
        coordinates[2U * index] = coordinate(index % 5U, plane.descriptor.width);
        coordinates[2U * index + 1U] = coordinate(index / 5U, plane.descriptor.height);
      }
      source.pixel_coordinates = coordinates;
      services::RuntimeDiagnosticSpan probe_span(
          diagnostics_,
          [&] {
            return visual_diagnostic_boundary(
                Fact(VisualDiagnosticOperation::PresentationPixelProbeStarted, transfer, 0U),
                VisualDiagnosticOperation::PresentationPixelProbeSubmitted);
          },
          transfer.pending.link);
      if (transfer.sample.generation) {
        auto* pixels = static_cast<std::uint8_t*>(source.pixels->data());
        const auto& sample = transfer.sample;
        const auto& descriptor = plane.descriptor;
        for (std::size_t i = 0; i < kPixelSampleCount; ++i) {
          const auto offset = descriptor.pixel_offset(coordinates[2 * i], coordinates[2 * i + 1]);
          pixels[i * 4 + 3] = 255;
          for (unsigned c = 0; c < 3; ++c) {
            const auto channel =
                descriptor.rgb_component(c) * (descriptor.planar() ? sample.plane_bytes : 1U);
            if (cudaMemcpyAsync(pixels + i * 4 + c,
                                reinterpret_cast<const void*>(plane.data + offset + channel), 1,
                                cudaMemcpyDeviceToHost,
                                reinterpret_cast<cudaStream_t>(stream.native_handle())) !=
                cudaSuccess)
              throw std::runtime_error("typed presentation probe submission failed");
          }
        }
        source.probe_pending = true;
        probe_span.FinishWith([](auto& fact) { fact.context.outcome = 1U; });
        return;
      }
      if (mmltk::backend::imaging::raster::probe_rgba(
              {reinterpret_cast<const std::uint8_t*>(plane.data), plane.descriptor.pitch_bytes,
               static_cast<int>(plane.descriptor.width), static_cast<int>(plane.descriptor.height)},
              source.pixel_device.get(), coordinates, stream.native_handle()) != cudaSuccess ||
          cudaMemcpyAsync(source.pixels->data(), source.pixel_device.get(),
                          kPixelSampleCount * sizeof(std::uint32_t), cudaMemcpyDeviceToHost,
                          reinterpret_cast<cudaStream_t>(stream.native_handle())) != cudaSuccess)
        throw std::runtime_error("probe submission failed");
      source.probe_pending = true;
      // Observe the source bytes through the transfer path independently
      // of the kernel's device scratch. Partial submission retains both
      // host regions until the existing stream completion settles them.
      auto* copied = static_cast<std::uint32_t*>(source.pixels->data()) + kPixelSampleCount;
      for (std::size_t index = 0U; index != kPixelSampleCount; ++index) {
        const auto offset =
            static_cast<std::size_t>(coordinates[2U * index + 1U]) * plane.descriptor.pitch_bytes +
            static_cast<std::size_t>(coordinates[2U * index]) * sizeof(std::uint32_t);
        if (cudaMemcpyAsync(copied + index, reinterpret_cast<const void*>(plane.data + offset),
                            sizeof(std::uint32_t), cudaMemcpyDeviceToHost,
                            reinterpret_cast<cudaStream_t>(stream.native_handle())) != cudaSuccess)
          throw std::runtime_error("source-copy probe submission failed");
      }
      source.probe_source_copy_pending = true;
      probe_span.FinishWith([](auto& fact) { fact.context.outcome = 1U; });
    } catch (...) {
      source.probe_failed = true;
    }
  }

  /// Report settled probe data for the selected publication stage.
  void ReportPixels(Transfer& transfer, VisualDiagnosticOperation operation =
                                            VisualDiagnosticOperation::PresentationPixel) {
    auto& source = *transfer.source;
    if (!source.probe_pending)
      return;
    source.probe_pending = false;
    const bool copied = std::exchange(source.probe_source_copy_pending, false);
    if (!diagnostics_.pixel_probes_enabled())
      return;
    const auto* values = static_cast<const std::uint32_t*>(source.pixels->data());
    const std::array operations{
      operation, operation == VisualDiagnosticOperation::PresentationPixelAfterRelease
                     ? VisualDiagnosticOperation::PresentationPixelSourceCopyAfterRelease
                     : VisualDiagnosticOperation::PresentationPixelSourceCopyBeforeReady};
    std::array<VisualDiagnosticFact, kPixelSampleCount> facts;
    for (std::size_t probe = 0U; probe != (copied ? operations.size() : 1U); ++probe) {
      for (std::size_t index = 0U; index != facts.size(); ++index) {
        facts[index] = Fact(operations[probe], transfer, 0U);
        facts[index].context.pixel = {.sample_index = static_cast<std::uint32_t>(index),
                                      .sample_x = source.pixel_coordinates[2U * index],
                                      .sample_y = source.pixel_coordinates[2U * index + 1U],
                                      .sample_rgba = values[probe * kPixelSampleCount + index]};
      }
      diagnostics_.WriteBatch(facts);
    }
  }

  /// Build a transfer observation with exact physical provenance.
  VisualDiagnosticFact Fact(VisualDiagnosticOperation operation, const Transfer& transfer,
                            std::uint64_t outcome) const noexcept {
    auto fact = presentation_diagnostic_fact(operation,
                                             {.submitted = transfer.pending.submitted,
                                              .publication = transfer.publication,
                                              .link = transfer.pending.link},
                                             transfer.source->context.device(), outcome);
    fact.context.workspace = native::workspace_source_diagnostic(transfer.source->description);
    fact.context.workspace.native_process_id = static_cast<std::uint64_t>(::getpid());
    fact.context.workspace.workspace_plane = transfer.plane.data;
    return fact;
  }

  /// Emit enabled allocation diagnostics tied to one source lifetime.
  void DiagnoseSource(VisualDiagnosticOperation operation, const AdmittedSource& source,
                      std::uint64_t outcome) const noexcept {
    diagnostics_.Emit([&] {
      return VisualDiagnosticFact{
        .system = contracts::DiagnosticOwner::Presentation,
        .operation = operation,
        .device = source.context.device(),
        .generation = source.generation,
        .context = {.capacity_width = source.description.width,
                    .capacity_height = source.description.height,
                    .surface_high = source.description.id_high,
                    .surface_low = source.description.id_low,
                    .outcome = outcome,
                    .workspace = native::workspace_source_diagnostic(source.description)}};
    });
  }

  /// Observe destination transitions using the initiating selection.
  void DiagnoseArena(VisualDiagnosticOperation operation, const SampleArena& arena,
                     std::uint64_t outcome) const noexcept {
    diagnostics_.Emit([&] {
      auto fact = presentation_diagnostic_fact(
          operation,
          {.submitted = arena.submitted, .publication = {.capability = CapabilityOf(arena)}},
          arena.context ? arena.context->device() : settings_.device, outcome);
      if (operation == VisualDiagnosticOperation::PresentationImportOutcome)
        fact.value = outcome;
      return fact;
    });
  }

  /// Correlate publication diagnostics with the originating producer request.
  void Diagnose(VisualDiagnosticOperation operation, const Transfer& transfer,
                std::uint64_t outcome) const noexcept {
    if (!diagnostics_.valid())
      return;
    std::array<char, 16U> fingerprint{};
    diagnostics_.Emit([&] {
      auto fact = Fact(operation, transfer, outcome);
      if (operation == VisualDiagnosticOperation::PresentationFrameEdge) {
        std::uint64_t hash = 0xcbf29ce484222325ULL;
        for (const auto byte : transfer.source->metadata)
          hash = (hash ^ std::to_integer<std::uint8_t>(byte)) * 0x100000001b3ULL;
        fact.context.metadata_bytes = transfer.source->metadata.size();
        fingerprint.fill('0');
        std::array<char, 16U> digits{};
        const auto converted =
            std::to_chars(digits.data(), digits.data() + digits.size(), hash, 16);
        const auto length = static_cast<std::size_t>(converted.ptr - digits.data());
        std::copy_n(digits.begin(), length,
                    fingerprint.end() - static_cast<std::ptrdiff_t>(length));
        fact.context.metadata_fingerprint = {fingerprint.data(), fingerprint.size()};
      }
      return fact;
    });
  }

  /// Limit the writer to six physical sources including those still retiring.
  static constexpr std::size_t kSourceCapacity = 6U;
  /// Selected device policy and workspace dimensions.
  VisualDeviceSettings settings_;
  /// Socket, allocation and acceptance settings retained for the worker lifetime.
  PresentationNativeConfiguration configuration_;
  /// One-shot request to hold an undersized upscale candidate for acceptance.
  bool pending_supersession_acceptance_ = configuration_.pending_supersession_acceptance;
  /// Optional sink for browser, producer and GPU observations.
  VisualDiagnosticSink diagnostics_;
  /// Tracks asynchronous readiness independently of browser acquisition.
  std::optional<services::RuntimeDiagnosticSpan<VisualDiagnosticSink, VisualDiagnosticFact>>
      ready_span_;
  /// Owns the browser socket and pending import protocol work.
  native::WorkspaceSurfaceImportChannel channel_;
  /// Random writer key combined with the peer’s graphics binding generation.
  const native::WorkspaceSurfaceImportId graphics_id_ =
      native::WorkspaceSurfaceImportId::generate();
  /// Long-lived execution context shared across physical source turnover.
  gpu::DeviceContext context_;
  /// Shared event counter kept alive for producer and GPU wakeups.
  std::shared_ptr<ScopedFd> wake_;
  /// Writer-owned callback result for the outstanding readiness signal.
  Completion completion_;
  /// Stable source allocations retained until physical cleanup or handoff.
  std::vector<std::unique_ptr<AdmittedSource>> sources_;
  /// Destination carrying the most recently promoted frame.
  std::unique_ptr<SampleArena> active_;
  /// New destination awaiting its first successful publication.
  std::unique_ptr<SampleArena> candidate_;
  /// Superseded destinations held until their individual retirements.
  std::array<std::unique_ptr<SampleArena>, 2> retiring_;
  /// One accepted observation awaiting producer or browser resources.
  std::optional<Pending> pending_;
  /// Prepared offer awaiting transfer into source-owned storage.
  std::optional<Transfer> transfer_;
  /// Direct product read held until readiness work settles.
  std::optional<gpu::ImageProductReadCompletion> source_read_;
  /// Next native lifetime assigned to admitted resources.
  std::uint64_t next_generation_ = 1U;
  /// Next publication identity distinguishing successive arena samples.
  std::uint64_t next_publication_ = 1U;
  /// Borrowed source awaiting its readiness callback before final release.
  AdmittedSource* ready_source_ = nullptr;
  friend struct test_support::NativePresentationWriterTestAccess;
};
}  // namespace

std::unique_ptr<PresentationNativeWriter> test_support::NativePresentationWriterTestAccess::Create(
    gpu::DeviceContext context, PresentationNativeConfiguration configuration,
    std::shared_ptr<gpu::ImageWorkspace> workspace, VisualDiagnosticSink diagnostics) {
  const VisualDeviceSettings settings{context.device(), workspace->layout().width,
                                      workspace->layout().height};
  auto result = std::make_unique<NativePresentationWriter>(settings, std::move(configuration),
                                                           diagnostics, std::move(context));
  abi::Record description{};
  description.id_low = workspace->identity();
  auto source = std::make_unique<AdmittedSource>(description, result->context_,
                                                 result->wake_->get(), diagnostics);
  source->AdoptWorkspace(std::move(workspace), result->wake_);
  result->sources_.push_back(std::move(source));
  return result;
}

void test_support::NativePresentationWriterTestAccess::RetireSource(
    PresentationNativeWriter& writer) {
  auto& native = dynamic_cast<NativePresentationWriter&>(writer);
  for (auto& source : native.sources_)
    source->retirement_requested = true;
  static_cast<void>(native.Pump(0U));
}

std::expected<std::span<const std::byte>, PresentationNativeProgress>
test_support::NativePresentationWriterTestAccess::ReserveDisplayWrite(
    PresentationNativeWriter& writer, const VisualSourceReader& reader,
    const VisualSourceObservation& observation) {
  return dynamic_cast<NativePresentationWriter&>(writer).sources_.front()->ReserveDisplayWrite(
      reader, observation);
}

bool test_support::NativePresentationWriterTestAccess::ConfirmDisplayContent(
    PresentationNativeWriter& writer, gpu::ImageWorkspaceContent content) {
  return dynamic_cast<NativePresentationWriter&>(writer).sources_.front()->ConfirmDisplayContent(
      content);
}

PresentationNativeWriterFactory make_native_presentation_writer_factory(
    VisualDeviceSettings settings, PresentationNativeConfiguration configuration,
    VisualDiagnosticSink diagnostics) {
  if (!settings.valid() || configuration.import_socket.empty())
    throw contracts::InvalidIntentError("Presentation configuration is invalid");
  return [settings, configuration = std::move(configuration), diagnostics,
          execution = resolve_visual_device_execution(settings)] {
    gpu::ensure_cuda_driver_ok(cuInit(0U), "initialize presentation CUDA");
    // The worker can replace or retire this context. Construction must not
    // leave it selected on the calling thread after ownership moves away.
    gpu::CudaContextScope scope({nullptr, nullptr});
    return scope.Run([&] {
      return std::make_unique<NativePresentationWriter>(settings, configuration, diagnostics,
                                                        execution);
    });
  };
}
}  // namespace mmltk::controller
