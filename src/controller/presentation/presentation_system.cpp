#include "src/controller/presentation/presentation_system.h"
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
#include "src/common/io/event_fd.h"
#include "src/common/io/scoped_fd.h"
#include "src/common/types/generation.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
namespace mmltk::controller {
VisualDiagnosticFact presentation_diagnostic_fact(const VisualDiagnosticOperation operation, const PresentationDiagnosticRecord& record, const int device, const std::uint64_t outcome) noexcept {
 const auto& capability = record.publication.capability;
 return {
  .system = contracts::DiagnosticOwner::Presentation,
  .operation = operation,
  .device = device,
  .generation = capability.generation,
  .value = record.publication.presentation_revision,
  .detail = outcome,
  .context = {
   .capacity_width = capability.extent.width,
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
   .transfer = {.transfer_sequence = record.publication.transfer_sequence, .timeline_ready = record.publication.timeline_ready},
   .link = record.link
  }
 };
}
namespace gpu = mmltk::frameworks::gpu;
class PresentationSystem::Impl final {
public:
 static constexpr std::size_t kMaximumSources = 8U;
 Impl(
  const VisualDeviceSettings settings, PresentationNativeWriterFactory factory, const std::span<const VisualSourceReader> sources, SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics)
     : settings_(settings), events_(std::move(events)), diagnostics_(diagnostics), factory_(std::move(factory)), writer_(CreateWriter(settings, factory_)) {
  if (!settings_.valid() || sources.empty() || sources.size() > kMaximumSources) throw contracts::InvalidIntentError("Presentation configuration is invalid");
  for (const auto& source : sources) {
   if (!source.source.valid() || !source.observe || !source.borrow || std::ranges::count(sources, source.source, &VisualSourceReader::source) != 1)
    throw contracts::InvalidIntentError("Presentation source registry is invalid");
  }
  sources_ = sources;
  control_fd_.reset(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
  if (control_fd_.get() < 0) throw std::runtime_error("Presentation native event wake is unavailable");
  worker_ = std::jthread([this](const std::stop_token stop) noexcept {
   try {
    Run(stop);
   } catch (...) { Failed(std::current_exception()); }
  });
 }
 PresentationSnapshot Select(const PresentationSourceIdentity source) {
  if (Find(source) == sources_.end()) throw contracts::InvalidIntentError("Presentation source is unknown");
  {
   std::scoped_lock lock(mutex_);
   if (terminal_failure_) throw contracts::FailedError(*terminal_failure_);
   if (stopping_ || !application_peer_connected_) throw contracts::UnavailableError("Presentation admission is closed");
   selection_generation_ = mmltk::common::types::advance_monotonic_identity(selection_generation_);
   state_.selected = source;
   AdvanceRevision();
   pending_ = Pending{
    .source = source,
    .generation = selection_generation_,
   };
  }
  if (!Wake()) {
   Failed(std::make_exception_ptr(std::runtime_error("Presentation control notification failed")));
   throw contracts::FailedError("Presentation control notification failed");
  }
  return snapshot();
 }
 void SourceChanged(const PresentationSourceIdentity source) noexcept {
  bool wake = false;
  {
   std::scoped_lock lock(mutex_);
   const bool selected = state_.selected == source || (source.kind == PresentationSourceKind::Explore && state_.selected.kind == PresentationSourceKind::Upscale);
   if (!stopping_ && source.kind == PresentationSourceKind::Explore) {
    withdrawal_check_ = source;
    wake = true;
   }
   if (!stopping_ && selected) {
    wake = true;
    // Coalesce demand without suppressing the producer's readiness
    // edge: an in-flight publication may still await an older frame.
    if (!pending_) pending_ = Pending{.source = state_.selected, .generation = selection_generation_, .force = false};
   }
  }
  if (wake && !Wake()) Failed(std::make_exception_ptr(std::runtime_error("Presentation source notification failed")));
 }
 void SetApplicationPeerConnected(const bool connected) noexcept {
  std::scoped_lock lock(mutex_);
  application_peer_connected_ = connected;
 }
 void SetExpectedBrowserProcessGroup(const pid_t process_group) {
  {
   std::scoped_lock lock(mutex_);
   expected_process_group_ = process_group;
  }
  if (!Wake()) {
   Failed(std::make_exception_ptr(std::runtime_error("Presentation control notification failed")));
   throw contracts::FailedError("Presentation control notification failed");
  }
 }
 void BrowserPeerLost() noexcept {
  std::scoped_lock lock(mutex_);
  browser_terminal_ = true;
 }
 [[nodiscard]] bool RestartBrowser() noexcept {
  std::unique_lock lock(mutex_);
  if (stopping_ || restart_requested_ || restart_completed_) return false;
  restart_requested_ = true;
  lock.unlock();
  if (!Wake()) {
   Failed(std::make_exception_ptr(std::runtime_error("Presentation restart notification failed")));
   return false;
  }
  lock.lock();
  restart_settled_.wait(lock, [this] { return restart_completed_ || stopping_; });
  return restart_completed_ && !stopping_;
 }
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
 PresentationSnapshot snapshot() const {
  std::scoped_lock lock(mutex_);
  return state_;
 }
 PresentationShutdownResult Shutdown() noexcept {
  {
   std::scoped_lock lock(mutex_);
   if (!browser_terminal_) return PresentationShutdownResult::BrowserTerminalRequired;
   if (shutdown_started_) return PresentationShutdownResult::Stopped;
   shutdown_started_ = true;
   graphics_.request_stop();
   stopping_ = true;
   pending_.reset();
  }
  restart_settled_.notify_all();
  worker_.request_stop();
  static_cast<void>(Wake());
  if (worker_.joinable()) worker_.join();
  static_cast<void>(RetireWriter());
  {
   std::scoped_lock lock(mutex_);
   stopped_ = true;
  }
  return PresentationShutdownResult::Stopped;
 }
 PresentationShutdownResult Stop() noexcept { return Shutdown(); }
 bool stopped() const noexcept {
  std::scoped_lock lock(mutex_);
  return stopped_;
 }

private:
 struct Pending final {
  PresentationSourceIdentity source{};
  std::uint64_t generation = 0U;
  bool force = true;
 };
 void AdvanceRevision() { state_.revision = mmltk::common::types::advance_monotonic_identity(state_.revision); }
 std::span<const VisualSourceReader>::iterator Find(const PresentationSourceIdentity source) { return std::ranges::find(sources_, source, &VisualSourceReader::source); }
 [[nodiscard]] static std::unique_ptr<PresentationNativeWriter> CreateWriter(const VisualDeviceSettings settings, const PresentationNativeWriterFactory& factory) {
  if (!settings.valid() || !factory) throw contracts::InvalidIntentError("Presentation configuration is invalid");
  auto writer = factory();
  if (!writer) throw std::runtime_error("Presentation native writer is unavailable");
  return writer;
 }
 void RunCycle(const std::stop_token stop) {
  bool restart = false;
  {
   std::scoped_lock lock(mutex_);
   if (stopping_) return;
   restart = restart_requested_ && !restart_completed_;
  }
  if (restart) {
   // The process owner has reaped the root and stopped its process group.
   // Retire on the writer's worker, keeping any unproven reads in quarantine.
   if (!RetireWriter()) throw std::runtime_error("Presentation browser retirement failed");
   writer_ = CreateWriter(settings_, factory_);
   {
    std::scoped_lock lock(mutex_);
    published_source_ = {};
    withdrawal_frontier_.fill(0U);
    const auto issuer = std::ranges::find_if(sources_, [](const auto& reader) { return reader.source.kind == PresentationSourceKind::Explore; });
    if (issuer != sources_.end()) withdrawal_check_ = issuer->source;
    restart_completed_ = true;
    graphics_.request_stop();
    state_.capability = {};
    state_.graphics = {};
    AdvanceRevision();
    if (state_.selected.valid() && !stopping_) pending_ = Pending{.source = state_.selected, .generation = selection_generation_};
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
     const bool stale_transfer = in_flight_ && in_flight_->observation.affected_by(check, cutoff);
     const bool newly_stale_transfer = stale_transfer && !in_flight_withdrawn_;
     if (newly_stale_transfer) in_flight_withdrawn_ = true;
     if (newly_stale_transfer && in_flight_->selection_generation == selection_generation_) {
      selection_generation_ = mmltk::common::types::advance_monotonic_identity(selection_generation_);
      pending_ = Pending{.source = state_.selected, .generation = selection_generation_};
     }
     const bool stale_publication = published_source_.affected_by(check, cutoff);
     retire_arenas = (newly_stale_transfer || stale_publication) && (!published_source_.valid() || stale_publication) && (!in_flight_ || stale_transfer);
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
   if (stopping_) return;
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
  if (expected_process_group) writer_->SetExpectedBrowserProcessGroup(*expected_process_group);
  if (reader) {
   const auto observation = reader->observe();
   bool eligible = !observation.affected_by(pending->source, observation.withdrawn_through);
   if (observation.input.valid() && observation.input.source.kind == PresentationSourceKind::Explore) {
    const auto issuer = Find(observation.input.source);
    if (issuer != sources_.end()) eligible = eligible && !observation.affected_by(issuer->source, issuer->observe().withdrawn_through);
   }
   const PresentationSubmittedSource submitted{observation, pending->generation};
   const auto& frame = observation.frame;
   if (observation.valid() && (frame.extent.width > settings_.maximum_width || frame.extent.height > settings_.maximum_height))
    throw contracts::InvalidIntentError("presentation source exceeds display bounds");
   bool submit = false;
   {
    std::scoped_lock lock(mutex_);
    const bool reserved = in_flight_ && in_flight_->selection_generation == pending->generation && in_flight_->observation.frame.source == pending->source;
    if (reserved && !stopping_ && !stop.stop_requested() && eligible && observation.valid() && frame.source == pending->source && pending->generation == selection_generation_ &&
        state_.selected == pending->source && (pending->force || state_.completed != frame || state_.completed_source_revision != observation.snapshot_revision)) {
     in_flight_ = submitted;
     submit = true;
    } else if (reserved) {
     in_flight_.reset();
     wake_again = pending_.has_value();
    }
   }
   if (submit) writer_->Submit(submitted, *reader);
  }
  std::uint64_t pump_generation = 0U;
  std::uint64_t pump_frame_revision = 0U;
  contracts::DiagnosticSource pump_source{};
  {
   std::scoped_lock lock(mutex_);
   if (stopping_ || stop.stop_requested()) return;
   pump_generation = selection_generation_;
   if (in_flight_) pump_frame_revision = in_flight_->observation.frame.revision;
   if (in_flight_ && diagnostics_.valid()) pump_source = visual_diagnostic_source(in_flight_->observation);
  }
  services::RuntimeDiagnosticSpan pump_span{pump_frame_revision != 0U ? diagnostics_ : VisualDiagnosticSink{}, [&] {
   return visual_diagnostic_boundary({.system = contracts::DiagnosticOwner::Presentation,
                                      .operation = VisualDiagnosticOperation::PresentationPumpStarted,
                                      .device = settings_.device,
                                      .generation = pump_generation,
                                      .value = pump_frame_revision,
                                      .context = {.selection_generation = pump_generation, .source = pump_source}},
    VisualDiagnosticOperation::PresentationPumpCompleted);
  }};
  const PresentationNativeOutcome outcome = writer_->Pump(pump_generation);
  const auto graphics = writer_->graphics();
  pump_span.FinishWith([&](auto& fact) { fact.detail = static_cast<std::uint64_t>(outcome.progress); });
  bool superseded_source_advanced = false;
  if (outcome.progress == PresentationNativeProgress::Superseded && outcome.submitted.selection_generation == pump_generation) {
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
   std::scoped_lock lock(mutex_);
   if (stopping_) return;
   const auto capability = outcome.progress == PresentationNativeProgress::Published ? outcome.publication.capability : outcome.capability;
   if (state_.graphics != graphics) {
    graphics_.request_stop();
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
     pending_ = Pending{.source = state_.selected, .generation = selection_generation_, .force = true};
     wake_again = true;
     break;
    case PresentationNativeProgress::Waiting: break;
    case PresentationNativeProgress::Superseded:
     if (in_flight_ && *in_flight_ == outcome.submitted) {
      // Catch up to already-published source progress once.
      // An unchanged unavailable borrow waits for its owner's
      // notification; repeating it cannot make progress.
      if (!pending_ && superseded_source_advanced && in_flight_->selection_generation == selection_generation_ && state_.selected == in_flight_->observation.frame.source)
       pending_ = Pending{
        .source = state_.selected,
        .generation = selection_generation_,
       };
      in_flight_.reset();
     }
     wake_again = pending_.has_value();
     break;
    case PresentationNativeProgress::Published: break;
   }
   if (outcome.progress != PresentationNativeProgress::Published) {
    completed = state_;
   } else {
    if (!in_flight_ || outcome.submitted != *in_flight_ || !outcome.publication.valid()) throw std::runtime_error("Presentation native publication failed");
    const auto observation = outcome.submitted.observation;
    const auto& frame = observation.frame;
    const bool current = in_flight_->selection_generation == selection_generation_ && state_.selected == frame.source;
    in_flight_.reset();
    if (!in_flight_withdrawn_) { published_source_ = observation; }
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
  if (wake_again && !Wake()) Failed(std::make_exception_ptr(std::runtime_error("Presentation control notification failed")));
  if (publish_capability) {
   diagnostics_.Emit([&] {
    return VisualDiagnosticFact{
     .system = contracts::DiagnosticOwner::Presentation,
     .operation = VisualDiagnosticOperation::PresentationCapabilityPublished,
     .device = settings_.device,
     .generation = capability_snapshot.capability.generation,
     .value = capability_snapshot.revision,
     .detail = static_cast<std::uint64_t>(capability_snapshot.capability.condition),
     .context = {
      .capacity_width = capability_snapshot.capability.extent.width,
      .capacity_height = capability_snapshot.capability.extent.height,
      .surface_high = capability_snapshot.capability.surface_high,
      .surface_low = capability_snapshot.capability.surface_low,
      .selection_generation = pump_generation,
      .frame_revision = pump_frame_revision,
      .condition = static_cast<std::uint64_t>(capability_snapshot.capability.condition),
      .outcome = 1U
     },
    };
   });
   Publish(event_type{PresentationCapabilityChanged{capability_snapshot}});
  }
  if (!publish) return;
  diagnostics_.Emit([&] {
   auto fact = presentation_diagnostic_fact(VisualDiagnosticOperation::TimelineReady, {outcome.submitted, outcome.publication, outcome.diagnostic_link}, settings_.device, 1U);
   fact.value = completed.timeline_ready;
   return fact;
  });
  Publish(event_type{PresentationCompleted{completed}});
 }
 void Run(const std::stop_token stop) {
  while (!stop.stop_requested()) {
   const int native_fd = writer_->poll_fd();
   short native_events = POLLIN;
   if (writer_->wants_write()) native_events |= POLLOUT;
   // CLEANUP-IGNORE: Presentation waits on its writer and control event; Firefox owns a separate process loop.
   std::array<pollfd, 3U> descriptors{{
    // CLEANUP-IGNORE: The writer descriptor is a Presentation-owned event source.
    {.fd = native_fd, .events = native_events, .revents = 0},
    {.fd = control_fd_.get(), .events = POLLIN, .revents = 0},
    {.fd = writer_->completion_fd(), .events = POLLIN, .revents = 0},
   }};
   const int result = ::poll(descriptors.data(), descriptors.size(), -1);
   if (result < 0) {
    if (errno == EINTR) continue;
    throw std::runtime_error("Presentation native event wait failed");
   }
   if ((descriptors[1].revents & POLLIN) != 0) {
    const auto consumed = mmltk::common::io::read_counter_fd(control_fd_.get());
    if (consumed.bytes < 0 && consumed.error != EAGAIN) throw std::runtime_error("Presentation control wake failed");
    if (stop.stop_requested()) return;
   }
   if ((descriptors[0].revents & POLLNVAL) != 0) throw std::runtime_error("Presentation native descriptor is invalid");
   RunCycle(stop);
  }
 }
 [[nodiscard]] bool Wake() noexcept { return mmltk::common::io::signal_event_fd(control_fd_.get()); }
 void Failed(const std::exception_ptr failure) noexcept {
  auto detail = visual_failure_detail(failure, "Presentation native writer failed");
  bool publish = false;
  PresentationSnapshot failed;
  std::uint64_t failed_selection_generation = 0U;
  {
   std::scoped_lock lock(mutex_);
   pending_.reset();
   in_flight_.reset();
   graphics_.request_stop();
   stopping_ = true;
   if (!terminal_failure_) terminal_failure_ = detail;
   publish = !failure_published_;
   if (publish) {
    AdvanceRevision();
    failed = state_;
    failure_published_ = true;
   }
   failed_selection_generation = selection_generation_;
  }
  if (!publish) return;
  restart_settled_.notify_all();
  report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Presentation, settings_.device, detail, failed_selection_generation);
  Publish(event_type{PresentationFailed{{failed.revision, failed.selected}, std::move(detail)}});
 }
 [[nodiscard]] bool RetireWriter() noexcept {
  std::shared_ptr<PresentationNativeWriter> retired;
  {
   std::scoped_lock lock(mutex_);
   retired = std::move(writer_);
   pending_.reset();
   in_flight_.reset();
  }
  using Retirement = PresentationNativeWriter::Retirement;
  const auto result = retired ? retired->BrowserPeerLost() : Retirement::Released;
  if (result == Retirement::Released || result == Retirement::ReleasedWithFailure) {
   retired.reset();
  } else {
   // Capacity and shared custody are reserved before the worker starts.
   // A terminal receiver retains its borrowed source and CUDA resources.
   auto* retained_writer = retired.get();
   std::move(retirements_[retirement_index_++]).Install(gpu::TerminalCudaCustody::Share(std::move(retired)), result == Retirement::RetainedBrowserRead ? cudaSuccess : cudaErrorUnknown);
   if (result == Retirement::RetainedBrowserRead) retained_writer->TerminalCustodyInstalled();
  }
  if (result == Retirement::UnsafeFailure || result == Retirement::ReleasedWithFailure) Failed({});
  return result == Retirement::Released || result == Retirement::RetainedBrowserRead;
 }
 void Publish(event_type event) noexcept { publish_visual_event_noexcept(events_, std::move(event)); }
 VisualDeviceSettings settings_;
 std::span<const VisualSourceReader> sources_;
 SystemEventSink<event_type> events_;
 VisualDiagnosticSink diagnostics_{};
 PresentationNativeWriterFactory factory_;
 mutable std::mutex mutex_;
 std::stop_source graphics_;
 PresentationSnapshot state_;
 VisualSourceObservation published_source_{};
 std::array<std::uint64_t, presentation_source_metadata.size()> withdrawal_frontier_{};
 PresentationSourceIdentity withdrawal_check_{};
 std::optional<Pending> pending_;
 std::optional<PresentationSubmittedSource> in_flight_;
 bool in_flight_withdrawn_ = false;
 std::optional<pid_t> expected_process_group_;
 std::uint64_t selection_generation_ = 0U;
 bool stopping_ = false;
 bool application_peer_connected_ = true;
 bool browser_terminal_ = false;
 bool shutdown_started_ = false;
 bool stopped_ = false;
 bool failure_published_ = false;
 bool restart_requested_ = false;
 bool restart_completed_ = false;
 std::condition_variable restart_settled_;
 std::optional<std::string> terminal_failure_;
 // One original browser and at most one automatic replacement. Reserve both
 // before execution; quarantine closes further reservations.
 gpu::TerminalCudaRetirementOwner terminal_{2U};
 std::array<gpu::TerminalCudaRetirementLease, 2U> retirements_{gpu::ReserveTerminalCudaLease(terminal_), gpu::ReserveTerminalCudaLease(terminal_)};
 std::size_t retirement_index_ = 0U;
 std::shared_ptr<PresentationNativeWriter> writer_;
 mmltk::common::io::ScopedFd control_fd_;
 std::jthread worker_;
};
PresentationSystem::PresentationSystem(
 const VisualDeviceSettings settings, PresentationNativeWriterFactory factory, const std::span<const VisualSourceReader> sources, SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), sources, std::move(events), diagnostics)) {}
PresentationSystem::~PresentationSystem() {
 if (!impl_->stopped()) std::terminate();
}
PresentationState PresentationSystem::Select(const PresentationSourceIdentity source) {
 const auto snapshot = impl_->Select(source);
 return {snapshot.revision, snapshot.selected};
}
PresentationState PresentationSystem::selection() const {
 const auto snapshot = impl_->snapshot();
 return {snapshot.revision, snapshot.selected};
}
void PresentationSystem::SourceChanged(const PresentationSourceIdentity source) noexcept { impl_->SourceChanged(source); }
void PresentationSystem::SetApplicationPeerConnected(const bool connected) noexcept { impl_->SetApplicationPeerConnected(connected); }
void PresentationSystem::SetExpectedBrowserProcessGroup(const pid_t process_group) { impl_->SetExpectedBrowserProcessGroup(process_group); }
bool PresentationSystem::RestartBrowser() noexcept { return impl_->RestartBrowser(); }
void PresentationSystem::BrowserPeerLost() noexcept { impl_->BrowserPeerLost(); }
void PresentationSystem::CloseAdmission() noexcept { impl_->CloseAdmission(); }
PresentationShutdownResult PresentationSystem::Stop() noexcept { return impl_->Stop(); }
PresentationShutdownResult PresentationSystem::Shutdown() noexcept { return impl_->Shutdown(); }
bool PresentationSystem::stopped() const noexcept { return impl_->stopped(); }
PresentationSnapshot PresentationSystem::snapshot() const { return impl_->snapshot(); }
}  // namespace mmltk::controller
