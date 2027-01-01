#include "presentation_system.h"
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <exception>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include "common/io/event_fd.h"
#include "common/io/scoped_fd.h"
#include "common/types/generation.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::controller {
VisualDiagnosticFact presentation_diagnostic_fact(const VisualDiagnosticOperation operation,
                                                  const PresentationDiagnosticRecord& record,
                                                  const int device,
                                                  const std::uint64_t outcome) noexcept {
  const auto& capability = record.publication.capability;
  return {
    .system = contracts::DiagnosticOwner::Presentation,
    .operation = operation,
    .device = device,
    .generation = capability.generation,
    .value = record.publication.presentation_revision,
    .detail = outcome,
    .context = {.capacity_width = capability.extent.width,
                .capacity_height = capability.extent.height,
                .surface_high = capability.surface_high,
                .surface_low = capability.surface_low,
                .selection_generation = record.submitted.selection_generation,
                .frame_revision = record.submitted.observation.frame.revision,
                .condition = static_cast<std::uint64_t>(capability.condition),
                .outcome = outcome,
                .source = visual_diagnostic_source(record.submitted.observation),
                .publication = {.presentation_revision = record.publication.presentation_revision},
                .allocation = {.allocation_generation = capability.generation},
                .transfer = {.transfer_sequence = record.publication.transfer_sequence,
                             .timeline_ready = record.publication.timeline_ready},
                .link = record.link}};
}
/// Terminal CUDA custody used when a browser read cannot be safely released.
namespace gpu = mmltk::frameworks::gpu;

/// Synchronizes application selection with the worker that owns the native writer.
class PresentationSystem::Impl final {
public:
  /// Allow registration of up to eight visual producers.
  static constexpr std::size_t kMaximumSources = 8U;

  /// Borrow a nonempty registry of distinct readers and start the worker, throwing on invalid
  /// configuration or unavailable resources.
  Impl(const VisualDeviceSettings settings, PresentationNativeWriterFactory factory,
       const std::span<const VisualSourceReader> sources, SystemEventSink<event_type> events,
       VisualDiagnosticSink diagnostics)
      : settings_(settings),
        events_(std::move(events)),
        diagnostics_(diagnostics),
        factory_(std::move(factory)),
        writer_(CreateWriter(settings, factory_)) {
    if (!settings_.valid() || sources.empty() || sources.size() > kMaximumSources)
      throw contracts::InvalidIntentError("Presentation configuration is invalid");
    for (const auto& source : sources) {
      if (!source.source.valid() || !source.observe || !source.borrow ||
          std::ranges::count(sources, source.source, &VisualSourceReader::source) != 1)
        throw contracts::InvalidIntentError("Presentation source registry is invalid");
    }
    sources_ = sources;
    control_fd_.reset(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (control_fd_.get() < 0)
      throw std::runtime_error("Presentation native event wake is unavailable");
    worker_ = std::jthread([this](const std::stop_token stop) noexcept {
      try {
        Run(stop);
      } catch (...) {
        Failed(std::current_exception());
      }
    });
  }

  /// Validate admission, advance the selection generation and wake the worker before copying state.
  PresentationSnapshot Select(const PresentationSourceIdentity source) {
    if (Find(source) == sources_.end())
      throw contracts::InvalidIntentError("Presentation source is unknown");
    {
      std::scoped_lock lock(mutex_);
      if (terminal_failure_)
        throw contracts::FailedError(*terminal_failure_);
      if (stopping_ || !application_peer_connected_)
        throw contracts::UnavailableError("Presentation admission is closed");
      selection_generation_ =
          mmltk::common::types::advance_monotonic_identity(selection_generation_);
      state_.selected = source;
      AdvanceRevision();
      pending_ = Selection();
    }
    WakeControl(Notification::Request);
    return snapshot();
  }

  /// Coalesce selected demand without losing readiness edges and recheck Explore withdrawals even
  /// during upscale.
  void SourceChanged(const PresentationSourceIdentity source) noexcept {
    bool wake = false;
    {
      std::scoped_lock lock(mutex_);
      const bool selected =
          state_.selected == source || (source.kind == PresentationSourceKind::Explore &&
                                        state_.selected.kind == PresentationSourceKind::Upscale);
      if (!stopping_ && source.kind == PresentationSourceKind::Explore) {
        withdrawal_check_ = source;
        wake = true;
      }
      if (!stopping_ && selected) {
        wake = true;
        // Coalesce demand without suppressing the producer's readiness
        // edge: an in-flight publication may still await an older frame.
        if (!pending_)
          pending_ = Selection(false);
      }
    }
    if (wake && !Wake())
      Failed(
          std::make_exception_ptr(std::runtime_error("Presentation source notification failed")));
  }

  /// Gate new selections on application connectivity.
  void SetApplicationPeerConnected(const bool connected) noexcept {
    std::scoped_lock lock(mutex_);
    application_peer_connected_ = connected;
  }

  /// Queue the permitted browser group and signal control readiness.
  void SetExpectedBrowserProcessGroup(const pid_t process_group) {
    {
      std::scoped_lock lock(mutex_);
      expected_process_group_ = process_group;
    }
    WakeControl(Notification::Request);
  }

  /// Record terminal browser evidence required before shutdown.
  void BrowserPeerLost() noexcept {
    std::scoped_lock lock(mutex_);
    browser_terminal_ = true;
  }

  /// Request the single replacement and wait until the worker completes it or stops.
  [[nodiscard]] bool RestartBrowser() noexcept {
    std::unique_lock lock(mutex_);
    if (stopping_ || restart_requested_ || restart_completed_)
      return false;
    restart_requested_ = true;
    lock.unlock();
    if (!Wake()) {
      Failed(
          std::make_exception_ptr(std::runtime_error("Presentation restart notification failed")));
      return false;
    }
    lock.lock();
    restart_settled_.wait(lock, [this] { return restart_completed_ || stopping_; });
    return restart_completed_ && !stopping_;
  }

  /// Stop accepting publications while capture cancellation precedes graphics withdrawal.
  void CloseAdmission() noexcept {
    {
      std::scoped_lock lock(mutex_);
      // Stop new publications now. Shutdown withdraws the graphics session
      // after its capture producer has acknowledged cancellation.
      stopping_ = true;
      pending_.reset();
    }
    restart_settled_.notify_all();
    static_cast<void>(Wake());
  }

  /// Copy selection and graphics state under the state lock.
  PresentationSnapshot snapshot() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

  /// Require a terminal browser before withdrawing graphics, joining the worker and retiring the
  /// writer.
  PresentationShutdownResult Shutdown() noexcept {
    {
      std::unique_lock lock(mutex_);
      if (!browser_terminal_)
        return PresentationShutdownResult::BrowserTerminalRequired;
      if (shutdown_started_)
        return PresentationShutdownResult::Stopped;
      shutdown_started_ = true;
      stopping_ = true;
      pending_.reset();
      WithdrawGraphics(lock);
    }
    restart_settled_.notify_all();
    worker_.request_stop();
    static_cast<void>(Wake());
    if (worker_.joinable())
      worker_.join();
    static_cast<void>(RetireWriter());
    {
      std::scoped_lock lock(mutex_);
      stopped_ = true;
    }
    return PresentationShutdownResult::Stopped;
  }

  /// Run the same browser-dependent shutdown used by the system owner.
  PresentationShutdownResult Stop() noexcept { return Shutdown(); }

  /// Check whether worker join and writer retirement have finished.
  bool stopped() const noexcept {
    std::scoped_lock lock(mutex_);
    return stopped_;
  }

private:
  /// Coalesced selection demand waiting for an available producer.
  struct Pending final {
    /// Registered producer targeted by this demand.
    PresentationSourceIdentity source{};
    /// Selection lifetime captured when scheduling work.
    std::uint64_t generation = 0U;
    /// Request publication even when the observed product is unchanged.
    bool force = true;

    /// Check the submitted source and selection generation together.
    [[nodiscard]] bool Matches(const PresentationSubmittedSource& submission) const noexcept {
      return generation == submission.selection_generation &&
             source == submission.observation.frame.source;
    }
  };

  /// Capture the currently selected producer and generation with the requested refresh policy.
  [[nodiscard]] Pending Selection(bool force = true) const noexcept {
    return {state_.selected, selection_generation_, force};
  }

  /// Request cancellation outside the lock while keeping the retiring identity and token paired for
  /// late callbacks.
  void WithdrawGraphics(std::unique_lock<std::mutex>& lock) {
    auto retiring = graphics_;
    lock.unlock();
    retiring.request_stop();
    lock.lock();
  }

  /// Advance the public state revision without wrapping.
  void AdvanceRevision() {
    state_.revision = mmltk::common::types::advance_monotonic_identity(state_.revision);
  }

  /// Locate a borrowed reader or return the registry end iterator.
  std::span<const VisualSourceReader>::iterator Find(const PresentationSourceIdentity source) {
    return std::ranges::find(sources_, source, &VisualSourceReader::source);
  }

  /// Require valid settings and a factory returning a nonnull writer.
  [[nodiscard]] static std::unique_ptr<PresentationNativeWriter> CreateWriter(
      const VisualDeviceSettings settings, const PresentationNativeWriterFactory& factory) {
    if (!settings.valid() || !factory)
      throw contracts::InvalidIntentError("Presentation configuration is invalid");
    auto writer = factory();
    if (!writer)
      throw std::runtime_error("Presentation native writer is unavailable");
    return writer;
  }

  /// Process restart, withdrawal and demand before applying native progress to the current
  /// selection.
  void RunCycle(const std::stop_token stop) {
    bool restart = false;
    {
      std::scoped_lock lock(mutex_);
      if (stopping_)
        return;
      restart = restart_requested_ && !restart_completed_;
    }
    if (restart) {
      // The process owner has reaped the root and stopped its process group.
      // Retire on the writer's worker, keeping any unproven reads in quarantine.
      if (!RetireWriter())
        throw std::runtime_error("Presentation browser retirement failed");
      writer_ = CreateWriter(settings_, factory_);
      {
        std::unique_lock lock(mutex_);
        if (stopping_)
          return;
        WithdrawGraphics(lock);
        if (stopping_)
          return;
        published_source_ = {};
        withdrawal_frontier_.fill(0U);
        const auto issuer = std::ranges::find_if(sources_, [](const auto& reader) {
          return reader.source.kind == PresentationSourceKind::Explore;
        });
        if (issuer != sources_.end())
          withdrawal_check_ = issuer->source;
        state_.capability = {};
        state_.graphics = {};
        AdvanceRevision();
        if (state_.selected.valid())
          pending_ = Selection();
        restart_completed_ = true;
      }
      restart_settled_.notify_all();
    }
    bool retiring_withdrawal = false;
    PresentationSourceIdentity check;
    {
      std::scoped_lock lock(mutex_);
      check = std::exchange(withdrawal_check_, PresentationSourceIdentity{});
    }
    if (check.valid()) {
      const auto issuer = Find(check);
      if (issuer != sources_.end()) {
        const auto cutoff = issuer->observe().withdrawn_through;
        bool withdraw = false;
        bool retire_arenas = false;
        {
          std::scoped_lock lock(mutex_);
          const bool stale_transfer =
              in_flight_ && in_flight_->observation.affected_by(check, cutoff);
          const bool newly_stale_transfer = stale_transfer && !in_flight_withdrawn_;
          if (newly_stale_transfer)
            in_flight_withdrawn_ = true;
          if (newly_stale_transfer && Selection().Matches(*in_flight_)) {
            selection_generation_ =
                mmltk::common::types::advance_monotonic_identity(selection_generation_);
            pending_ = Selection();
          }
          const bool stale_publication = published_source_.affected_by(check, cutoff);
          retire_arenas = (newly_stale_transfer || stale_publication) &&
                          (!published_source_.valid() || stale_publication) &&
                          (!in_flight_ || stale_transfer);
          if (stale_publication) {
            published_source_ = {};
            state_.completed = {};
            state_.completed_source_revision = 0U;
          }
          auto& frontier = withdrawal_frontier_[static_cast<std::size_t>(check.kind)];
          withdraw = cutoff > frontier || retire_arenas;
          frontier = std::max(frontier, cutoff);
        }
        if (withdraw) {
          writer_->WithdrawDisplay(check, cutoff, retire_arenas);
          retiring_withdrawal = retire_arenas;
        }
      }
    }
    std::optional<Pending> pending;
    const VisualSourceReader* reader = nullptr;
    std::optional<pid_t> expected_process_group;
    bool wake_again = false;
    {
      std::scoped_lock lock(mutex_);
      if (stopping_)
        return;
      expected_process_group = std::exchange(expected_process_group_, std::nullopt);
      if (!retiring_withdrawal && !in_flight_ && pending_) {
        pending = *pending_;
        pending_.reset();
        const auto found = Find(pending->source);
        if (found != sources_.end()) {
          reader = std::addressof(*found);
          in_flight_withdrawn_ = false;
          in_flight_ = PresentationSubmittedSource{
            .observation = {.frame = {.source = pending->source}},
            .selection_generation = pending->generation,
          };
        }
      }
    }
    if (expected_process_group)
      writer_->SetExpectedBrowserProcessGroup(*expected_process_group);
    if (reader) {
      const auto observation = reader->observe();
      bool eligible = !observation.affected_by(pending->source, observation.withdrawn_through);
      if (observation.input.valid() &&
          observation.input.source.kind == PresentationSourceKind::Explore) {
        const auto issuer = Find(observation.input.source);
        if (issuer != sources_.end())
          eligible = eligible &&
                     !observation.affected_by(issuer->source, issuer->observe().withdrawn_through);
      }
      const PresentationSubmittedSource submitted{observation, pending->generation};
      const auto& frame = observation.frame;
      if (observation.valid() && (frame.extent.width > settings_.maximum_width ||
                                  frame.extent.height > settings_.maximum_height))
        throw contracts::InvalidIntentError("presentation source exceeds display bounds");
      bool submit = false;
      {
        std::scoped_lock lock(mutex_);
        const bool reserved = in_flight_ && pending->Matches(*in_flight_);
        if (reserved && !stopping_ && !stop.stop_requested() && eligible && observation.valid() &&
            frame.source == pending->source && Selection().Matches(submitted) &&
            (pending->force || state_.completed != frame ||
             state_.completed_source_revision != observation.snapshot_revision)) {
          in_flight_ = submitted;
          submit = true;
        } else if (reserved) {
          in_flight_.reset();
          wake_again = pending_.has_value();
        }
      }
      if (submit)
        writer_->Submit(submitted, *reader);
    }
    std::uint64_t pump_generation = 0U;
    std::uint64_t pump_frame_revision = 0U;
    contracts::DiagnosticSource pump_source{};
    {
      std::scoped_lock lock(mutex_);
      if (stopping_ || stop.stop_requested())
        return;
      pump_generation = selection_generation_;
      if (in_flight_)
        pump_frame_revision = in_flight_->observation.frame.revision;
      if (in_flight_ && diagnostics_.valid())
        pump_source = visual_diagnostic_source(in_flight_->observation);
    }
    services::RuntimeDiagnosticSpan pump_span{
      pump_frame_revision != 0U ? diagnostics_ : VisualDiagnosticSink{}, [&] {
        return visual_diagnostic_boundary(
            {.system = contracts::DiagnosticOwner::Presentation,
             .operation = VisualDiagnosticOperation::PresentationPumpStarted,
             .device = settings_.device,
             .generation = pump_generation,
             .value = pump_frame_revision,
             .context = {.selection_generation = pump_generation, .source = pump_source}},
            VisualDiagnosticOperation::PresentationPumpCompleted);
      }};
    const PresentationNativeOutcome outcome = writer_->Pump(pump_generation);
    const auto graphics = writer_->graphics();
    pump_span.FinishWith(
        [&](auto& fact) { fact.detail = static_cast<std::uint64_t>(outcome.progress); });
    bool superseded_source_advanced = false;
    if (outcome.progress == PresentationNativeProgress::Superseded &&
        outcome.submitted.selection_generation == pump_generation) {
      const auto source = Find(outcome.submitted.observation.frame.source);
      if (source != sources_.end()) {
        const auto latest = source->observe();
        superseded_source_advanced = latest.valid() && latest != outcome.submitted.observation;
      }
    }
    PresentationSnapshot completed;
    PresentationSnapshot capability_snapshot;
    bool publish_capability = false;
    bool publish = false;
    {
      std::unique_lock lock(mutex_);
      if (stopping_)
        return;
      const auto capability = outcome.progress == PresentationNativeProgress::Published
                                  ? outcome.publication.capability
                                  : outcome.capability;
      if (state_.graphics != graphics) {
        WithdrawGraphics(lock);
        if (stopping_)
          return;
        graphics_ = std::stop_source{};
        state_.withdrawn = graphics_.get_token();
        state_.graphics = graphics;
        publish_capability = true;
      }
      if (state_.capability != capability || publish_capability) {
        state_.capability = capability;
        AdvanceRevision();
        capability_snapshot = state_;
        publish_capability = true;
      }
      switch (outcome.progress) {
        case PresentationNativeProgress::BindingRetired:
          in_flight_.reset();
          pending_ = Selection();
          wake_again = true;
          break;
        case PresentationNativeProgress::Waiting:
          break;
        case PresentationNativeProgress::Superseded:
          if (in_flight_ && *in_flight_ == outcome.submitted) {
            // Catch up to already-published source progress once.
            // An unchanged unavailable borrow waits for its owner's
            // notification; repeating it cannot make progress.
            if (!pending_ && superseded_source_advanced && Selection().Matches(*in_flight_))
              pending_ = Selection();
            in_flight_.reset();
          }
          wake_again = pending_.has_value();
          break;
        case PresentationNativeProgress::Published:
          break;
      }
      if (outcome.progress != PresentationNativeProgress::Published) {
        completed = state_;
      } else {
        if (!in_flight_ || outcome.submitted != *in_flight_ || !outcome.publication.valid())
          throw std::runtime_error("Presentation native publication failed");
        const auto observation = outcome.submitted.observation;
        const auto& frame = observation.frame;
        const bool current = Selection().Matches(outcome.submitted);
        in_flight_.reset();
        if (!in_flight_withdrawn_) {
          published_source_ = observation;
        }
        if (current && !in_flight_withdrawn_) {
          completed = state_;
          completed.completed = frame;
          completed.completed_source_revision = observation.snapshot_revision;
          completed.timeline_ready = outcome.publication.timeline_ready;
          completed.presentation_revision = outcome.publication.presentation_revision;
          completed.revision = mmltk::common::types::advance_monotonic_identity(completed.revision);
          state_ = completed;
          publish = true;
        }
        wake_again = pending_.has_value();
      }
    }
    if (wake_again)
      WakeControl(Notification::Worker);
    if (publish_capability) {
      diagnostics_.Emit([&] {
        return VisualDiagnosticFact{
          .system = contracts::DiagnosticOwner::Presentation,
          .operation = VisualDiagnosticOperation::PresentationCapabilityPublished,
          .device = settings_.device,
          .generation = capability_snapshot.capability.generation,
          .value = capability_snapshot.revision,
          .detail = static_cast<std::uint64_t>(capability_snapshot.capability.condition),
          .context = {.capacity_width = capability_snapshot.capability.extent.width,
                      .capacity_height = capability_snapshot.capability.extent.height,
                      .surface_high = capability_snapshot.capability.surface_high,
                      .surface_low = capability_snapshot.capability.surface_low,
                      .selection_generation = pump_generation,
                      .frame_revision = pump_frame_revision,
                      .condition =
                          static_cast<std::uint64_t>(capability_snapshot.capability.condition),
                      .outcome = 1U},
        };
      });
      Publish(event_type{PresentationCapabilityChanged{capability_snapshot}});
    }
    if (!publish)
      return;
    diagnostics_.Emit([&] {
      auto fact = presentation_diagnostic_fact(
          VisualDiagnosticOperation::TimelineReady,
          {outcome.submitted, outcome.publication, outcome.diagnostic_link}, settings_.device, 1U);
      fact.value = completed.timeline_ready;
      return fact;
    });
    Publish(event_type{PresentationCompleted{completed}});
  }

  /// Block on browser, control and completion descriptors until stopped or a wait fails.
  void Run(const std::stop_token stop) {
    while (!stop.stop_requested()) {
      const int native_fd = writer_->poll_fd();
      short native_events = POLLIN;
      if (writer_->wants_write())
        native_events |= POLLOUT;
      // CLEANUP-IGNORE: Presentation waits on its writer and control event; Firefox owns a separate process loop.
      std::array<pollfd, 3U> descriptors{{
        // CLEANUP-IGNORE: The writer descriptor is a Presentation-owned event source.
        {.fd = native_fd, .events = native_events, .revents = 0},
        {.fd = control_fd_.get(), .events = POLLIN, .revents = 0},
        {.fd = writer_->completion_fd(), .events = POLLIN, .revents = 0},
      }};
      const int result = ::poll(descriptors.data(), descriptors.size(), -1);
      if (result < 0) {
        if (errno == EINTR)
          continue;
        throw std::runtime_error("Presentation native event wait failed");
      }
      if ((descriptors[1].revents & POLLIN) != 0) {
        const auto consumed = mmltk::common::io::read_counter_fd(control_fd_.get());
        if (consumed.bytes < 0 && consumed.error != EAGAIN)
          throw std::runtime_error("Presentation control wake failed");
        if (stop.stop_requested())
          return;
      }
      if ((descriptors[0].revents & POLLNVAL) != 0)
        throw std::runtime_error("Presentation native descriptor is invalid");
      RunCycle(stop);
    }
  }

  /// Signal the worker’s event counter and report success without throwing.
  [[nodiscard]] bool Wake() noexcept {
    return mmltk::common::io::signal_event_fd(control_fd_.get());
  }
  /// Distinguishes request failures that propagate from worker wake failures.
  enum class Notification {
    /// The initiating caller can receive a failed command exception.
    Request,
    /// The worker reports failure through the event sink.
    Worker
  };

  /// Latch a failed control wake and throw only for a request origin.
  void WakeControl(Notification origin) {
    if (Wake())
      return;
    constexpr auto detail = "Presentation control notification failed";
    Failed(std::make_exception_ptr(std::runtime_error(detail)));
    if (origin == Notification::Request)
      throw contracts::FailedError(detail);
  }

  /// Close admission, withdraw graphics and publish the first terminal error once.
  void Failed(const std::exception_ptr failure) noexcept {
    auto detail = visual_failure_detail(failure, "Presentation native writer failed");
    bool publish = false;
    PresentationSnapshot failed;
    std::uint64_t failed_selection_generation = 0U;
    {
      std::unique_lock lock(mutex_);
      pending_.reset();
      in_flight_.reset();
      stopping_ = true;
      if (!terminal_failure_)
        terminal_failure_ = detail;
      publish = !failure_published_;
      if (publish) {
        AdvanceRevision();
        failed = state_;
        failure_published_ = true;
      }
      failed_selection_generation = selection_generation_;
      WithdrawGraphics(lock);
    }
    if (!publish)
      return;
    restart_settled_.notify_all();
    report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Presentation,
                                 settings_.device, detail, failed_selection_generation);
    Publish(event_type{PresentationFailed{{failed.revision, failed.selected}, std::move(detail)}});
  }

  /// Release the old writer or quarantine unproven reads using reserved terminal custody, reporting
  /// cleanup failures.
  [[nodiscard]] bool RetireWriter() noexcept {
    std::shared_ptr<PresentationNativeWriter> retired;
    {
      std::scoped_lock lock(mutex_);
      retired = std::move(writer_);
      pending_.reset();
      in_flight_.reset();
    }
    /// Native settlement result controlling destruction versus terminal retention.
    using Retirement = PresentationNativeWriter::Retirement;
    const auto result = retired ? retired->BrowserPeerLost() : Retirement::Released;
    if (result == Retirement::Released || result == Retirement::ReleasedWithFailure) {
      retired.reset();
    } else {
      // Capacity and shared custody are reserved before the worker starts.
      // A terminal receiver retains its borrowed source and CUDA resources.
      auto* retained_writer = retired.get();
      std::move(retirements_[retirement_index_++])
          .Install(gpu::TerminalCudaCustody::Share(std::move(retired)),
                   result == Retirement::RetainedBrowserRead ? cudaSuccess : cudaErrorUnknown);
      if (result == Retirement::RetainedBrowserRead)
        retained_writer->TerminalCustodyInstalled();
    }
    if (result == Retirement::UnsafeFailure || result == Retirement::ReleasedWithFailure)
      Failed({});
    return result == Retirement::Released || result == Retirement::RetainedBrowserRead;
  }

  /// Deliver a presentation event through the nonthrowing visual publisher.
  void Publish(event_type event) noexcept {
    publish_visual_event_noexcept(events_, std::move(event));
  }

  /// Configured execution device and presentation bounds.
  VisualDeviceSettings settings_;
  /// Borrowed reader registry kept stable until worker shutdown.
  std::span<const VisualSourceReader> sources_;
  /// Receives selection-related capability, completion and failure events.
  SystemEventSink<event_type> events_;
  /// Optional observer of writer activity and terminal failures.
  VisualDiagnosticSink diagnostics_{};
  /// Retained construction policy for initial startup and browser replacement.
  PresentationNativeWriterFactory factory_;
  /// Serializes selection, withdrawal, restart and shutdown state.
  mutable std::mutex mutex_;
  /// Cancels consumers of the current graphics binding before replacement.
  std::stop_source graphics_;
  /// Latest coherent snapshot returned to application readers.
  PresentationSnapshot state_;
  /// Last visible producer observation used when applying withdrawals.
  VisualSourceObservation published_source_{};
  /// Inclusive product cutoffs remembered per presentation source.
  std::array<std::uint64_t, presentation_source_metadata.size()> withdrawal_frontier_{};
  /// Producer awaiting a visibility cutoff check.
  PresentationSourceIdentity withdrawal_check_{};
  /// Newest coalesced selection awaiting worker service.
  std::optional<Pending> pending_;
  /// Submission currently owned by native processing.
  std::optional<PresentationSubmittedSource> in_flight_;
  /// Suppress delivery of a publication invalidated during flight.
  bool in_flight_withdrawn_ = false;
  /// Pending browser process group to install on the writer.
  std::optional<pid_t> expected_process_group_;
  /// Monotonic selection lifetime distinguishing repeated selections.
  std::uint64_t selection_generation_ = 0U;
  /// Admission is closed and new publication must cease.
  bool stopping_ = false;
  /// Connection requirement for accepting application selection requests.
  bool application_peer_connected_ = true;
  /// Browser termination has been acknowledged for shutdown.
  bool browser_terminal_ = false;
  /// Prevents repeated worker teardown.
  bool shutdown_started_ = false;
  /// Worker join and retirement processing have finished.
  bool stopped_ = false;
  /// Prevents repeated terminal event delivery.
  bool failure_published_ = false;
  /// An application request awaits replacement of the browser writer.
  bool restart_requested_ = false;
  /// The single automatic replacement has been used.
  bool restart_completed_ = false;
  /// Wakes a blocked restart caller after completion or closure.
  std::condition_variable restart_settled_;
  /// First failure detail used to reject subsequent selection.
  std::optional<std::string> terminal_failure_;
  /// Preallocated terminal custody for the original writer and one replacement. Quarantine prevents
  /// further reservations.
  gpu::TerminalCudaRetirementOwner terminal_{2U};
  /// Two leases reserved before execution because quarantine prevents new reservations.
  std::array<gpu::TerminalCudaRetirementLease, 2U> retirements_{
    gpu::ReserveTerminalCudaLease(terminal_), gpu::ReserveTerminalCudaLease(terminal_)};
  /// Next unused terminal custody reservation.
  std::size_t retirement_index_ = 0U;
  /// Current writer held by shared ownership to allow terminal transfer.
  std::shared_ptr<PresentationNativeWriter> writer_;
  /// Owned event counter for control and producer notifications.
  mmltk::common::io::ScopedFd control_fd_;
  /// Joinable thread serializing presentation operations.
  std::jthread worker_;
};

PresentationSystem::PresentationSystem(const VisualDeviceSettings settings,
                                       PresentationNativeWriterFactory factory,
                                       const std::span<const VisualSourceReader> sources,
                                       SystemEventSink<event_type> events,
                                       VisualDiagnosticSink diagnostics)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), sources, std::move(events),
                                   diagnostics)) {
}

PresentationSystem::~PresentationSystem() {
  if (!impl_->stopped())
    std::terminate();
}

PresentationState PresentationSystem::Select(const PresentationSourceIdentity source) {
  const auto snapshot = impl_->Select(source);
  return {snapshot.revision, snapshot.selected};
}

PresentationState PresentationSystem::selection() const {
  const auto snapshot = impl_->snapshot();
  return {snapshot.revision, snapshot.selected};
}

void PresentationSystem::SourceChanged(const PresentationSourceIdentity source) noexcept {
  impl_->SourceChanged(source);
}

void PresentationSystem::SetApplicationPeerConnected(const bool connected) noexcept {
  impl_->SetApplicationPeerConnected(connected);
}

void PresentationSystem::SetExpectedBrowserProcessGroup(const pid_t process_group) {
  impl_->SetExpectedBrowserProcessGroup(process_group);
}

bool PresentationSystem::RestartBrowser() noexcept {
  return impl_->RestartBrowser();
}

void PresentationSystem::BrowserPeerLost() noexcept {
  impl_->BrowserPeerLost();
}

void PresentationSystem::CloseAdmission() noexcept {
  impl_->CloseAdmission();
}

PresentationShutdownResult PresentationSystem::Stop() noexcept {
  return impl_->Stop();
}

PresentationShutdownResult PresentationSystem::Shutdown() noexcept {
  return impl_->Shutdown();
}

bool PresentationSystem::stopped() const noexcept {
  return impl_->stopped();
}

PresentationSnapshot PresentationSystem::snapshot() const {
  return impl_->snapshot();
}
}  // namespace mmltk::controller
