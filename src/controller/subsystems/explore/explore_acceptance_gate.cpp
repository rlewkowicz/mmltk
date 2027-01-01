#include "explore_acceptance_gate.h"
#include <array>
#include <atomic>
#include <cerrno>
#include <concepts>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include "common/io/event_fd.h"
#include "common/io/poll.h"
#include "common/io/scoped_fd.h"
#include "controller/contracts/integration_control.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/serialization/cbor_wire.h"

namespace mmltk::controller {
/// Serializes acceptance commands and coordinates blocked readers with frontend receipts.
class ExploreAcceptanceGate::Impl final {
public:
  /// Borrows the fixture data supplied to each product observation.
  void* product_context = nullptr;
  /// Receives retained-product observations without extending artifact lifetime.
  void (*product_observer)(void*, ProductObservation) noexcept = nullptr;
  /// Supplies caller-owned state for deterministic submission interception.
  void* submission_context = nullptr;
  /// Reports the active GPU stream and reached submission boundary.
  void (*submission_observer)(void*, std::uintptr_t, SubmissionStage) = nullptr;
  /// Borrows fixture state used to observe compiled image reads.
  void* read_context = nullptr;
  /// Notifies the fixture of demand generation and physical image index.
  void (*read_observer)(void*, std::uint64_t, std::uint32_t) = nullptr;
  /// Borrows caller-owned state for initial wait announcements, which must survive those callbacks.
  void* initial_wait_context = nullptr;
  /// Observes entry to the read gate before acquiring control locks.
  void (*initial_wait_observer)(void*, std::uint64_t) = nullptr;
  /// Arms one specific publication stage for injected failure.
  mutable std::atomic<PublicationStage> publication_failure{PublicationStage::None};
  /// Latches a single requested probe failure until checked.
  mutable std::atomic_bool probe_failure{false};

  /// Takes descriptor ownership and creates a stoppable reader, rejecting invalid descriptors.
  explicit Impl(const int command_descriptor)
      : command_(command_descriptor), stop_(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)) {
    if (command_.get() < 0 || stop_.get() < 0)
      throw std::invalid_argument("invalid Explore acceptance gate descriptor");
    reader_ = std::jthread([this] { ReadCommands(); });
  }

  /// Stops control traffic and joins the descriptor reader.
  ~Impl() { StopAndJoin(); }

  /// Wakes waiters and preserves supersession of any outstanding held completion.
  void AdvanceGeneration(const std::uint64_t generation) noexcept {
    std::scoped_lock lock(mutex_);
    if (held_pending_ && generation != current_generation_)
      held_superseded_ = true;
    current_generation_ = generation;
    changed_.notify_all();
  }

  /// Announces the first blocked reader and waits for permission or generation expiry.
  [[nodiscard]] WaitResult AwaitInitialRelease(const std::uint64_t generation) {
    std::unique_lock lock(mutex_);
    if (terminal_ || generation != current_generation_)
      return WaitResult::Stale;
    if (!release_all_ && !release_one_ && !std::exchange(initial_wait_announced_, true)) {
      constexpr auto waiting = std::to_underlying(ControlEvent::InitialWait);
      if (::send(command_.get(), &waiting, sizeof(waiting), MSG_NOSIGNAL | MSG_DONTWAIT) !=
          sizeof(waiting))
        terminal_ = true;
    }
    ++waiters_;
    changed_.wait(lock, [this, generation] {
      return terminal_ || generation != current_generation_ || release_all_ || release_one_;
    });
    --waiters_;
    if (terminal_ || generation != current_generation_)
      return WaitResult::Stale;
    if (!release_all_) {
      release_one_ = false;
      initial_released_generation_ = generation;
    }
    return WaitResult::Proceed;
  }

  /// Reserves the single held completion permitted in this scenario.
  [[nodiscard]] bool ClaimHeldCompletion() {
    std::scoped_lock lock(mutex_);
    if (terminal_ || held_claimed_)
      return false;
    held_claimed_ = true;
    held_pending_ = true;
    held_superseded_ = false;
    return true;
  }

  /// Allows exactly one report after the gate becomes terminal.
  [[nodiscard]] bool ClaimTerminalReport() {
    std::scoped_lock lock(mutex_);
    return terminal_ && !std::exchange(terminal_reported_, true);
  }

  /// Notifies the host and reentrant frontend before waiting for completion release or
  /// supersession.
  [[nodiscard]] WaitResult AwaitHeldCompletion(const std::uint64_t generation,
                                               const std::uint64_t slot,
                                               const std::uint64_t compiled_index,
                                               const std::uint64_t staging_bytes) {
    std::shared_ptr<const FrontendCommand> frontend;
    std::uint64_t sequence = 0U;
    {
      std::scoped_lock lock(mutex_);
      frontend = frontend_command_;
      sequence = frontend_sequence_;
    }
    ControlObservation observation{.event = ControlEvent::HeldWait,
                                   .generation = generation,
                                   .slot = slot,
                                   .compiled_index = compiled_index,
                                   .staging_bytes = staging_bytes};
    if (!SendControlObservation(observation)) {
      Terminal();
      return WaitResult::Stale;
    }
    const auto finish = [this, &observation](const WaitResult result) {
      observation.event =
          result == WaitResult::Proceed ? ControlEvent::HeldProceed : ControlEvent::HeldStale;
      static_cast<void>(SendControlObservation(observation));
      return result;
    };
    // Publish the same physical hold to the installed UI fixture before
    // waiting. Reentrant callbacks may inspect or supersede demand.
    if (frontend && generation != 0U) {
      try {
        if (compiled_index > std::numeric_limits<std::uint32_t>::max() ||
            !(*frontend)({.kind = contracts::IntegrationControlKind::GalleryReadCompletionHeld,
                          .sequence = sequence,
                          .read_generation = generation,
                          .compiled_index = static_cast<std::uint32_t>(compiled_index)}))
          Terminal();
      } catch (...) {
        Terminal();
      }
    }
    std::unique_lock lock(mutex_);
    ++waiters_;
    changed_.wait(lock, [this, generation] {
      return terminal_ || held_superseded_ || generation != current_generation_ || release_held_;
    });
    --waiters_;
    held_pending_ = false;
    return finish(terminal_ || held_superseded_ || generation != current_generation_
                      ? WaitResult::Stale
                      : WaitResult::Proceed);
  }

  /// Replaces frontend dispatch while allowing active invocations to retain their callback.
  void SetFrontendCommand(FrontendCommand callback) {
    auto retained =
        callback ? std::make_shared<const FrontendCommand>(std::move(callback)) : nullptr;
    std::scoped_lock lock(mutex_);
    frontend_command_ = std::move(retained);
  }

  /// Reads the active integration scenario sequence under lock.
  std::uint64_t FrontendSequence() noexcept {
    std::scoped_lock lock(mutex_);
    return frontend_sequence_;
  }

  /// Shares the handler for native completion and supersession commands.
  void SetCompletionCommand(std::function<bool(ControlCommand)> callback) {
    auto retained =
        callback ? std::make_shared<const std::function<bool(ControlCommand)>>(std::move(callback))
                 : nullptr;
    std::scoped_lock lock(mutex_);
    completion_command_ = std::move(retained);
  }

  /// Reports whether the full control observation reached the command socket.
  bool ObserveControl(const ControlObservation& observation) noexcept {
    return SendControlObservation(observation);
  }

  /// Installs the redraw handler available before initial read release.
  void SetRedrawCommand(std::function<bool()> callback) {
    auto retained =
        callback ? std::make_shared<const std::function<bool()>>(std::move(callback)) : nullptr;
    std::scoped_lock lock(mutex_);
    redraw_command_ = std::move(retained);
  }

  /// Blocks repeated demands for the selected image until explicit release or shutdown.
  void AwaitVisibleRead(const std::uint64_t generation, const std::uint32_t index) {
    std::shared_ptr<const FrontendCommand> frontend;
    std::uint64_t sequence;
    {
      std::scoped_lock lock(mutex_);
      if (terminal_ || visible_index_ != index)
        return;
      if (visible_held_ && !visible_released_) {
        // Another demand can request this same image while the original
        // read is held. It must not bypass the exact image gate.
        frontend = {};
      } else if (!visible_armed_)
        return;
      else
        frontend = frontend_command_;
      visible_armed_ = false;
      visible_held_ = true;
      if (frontend)
        visible_generation_ = generation;
      sequence = frontend_sequence_;
    }
    const ControlObservation observation{
      .event = ControlEvent::VisibleReadHeld, .generation = generation, .compiled_index = index};
    if (frontend && (!SendControlObservation(observation) ||
                     !(*frontend)({.kind = contracts::IntegrationControlKind::VisibleReadHeld,
                                   .sequence = sequence,
                                   .read_generation = generation,
                                   .compiled_index = index}))) {
      Terminal();
      return;
    }
    std::unique_lock lock(mutex_);
    ++waiters_;
    changed_.wait(lock, [this] { return terminal_ || visible_released_; });
    --waiters_;
    visible_held_ = false;
    // The caller rechecks current demand outside this callback before read.
  }

  /// Checks receipt direction, sequencing and progress before forwarding frontend evidence.
  [[nodiscard]] bool ObserveFrontend(const contracts::IntegrationControlReceipt& receipt) noexcept {
    std::scoped_lock lock(mutex_);
    /// Identifies the receipt kind used to validate each scenario transition.
    using Kind = contracts::IntegrationControlKind;
    const auto reject = [&](const std::string_view reason) {
      TraceFrontendRejection(receipt, reason);
      return false;
    };
    if (terminal_)
      return reject("terminal");
    if (!frontend_command_)
      return reject("no_frontend_command");
    if (receipt.sequence != frontend_sequence_)
      return reject("scenario_mismatch");
    if (frontend_settled_)
      return reject("settled");
    const auto status =
        contracts::classify_integration_receipt(receipt, contracts::IntegrationSender::Client);
    if (status == contracts::IntegrationReceiptStatus::WrongDirection)
      return reject("wrong_direction");
    if (status != contracts::IntegrationReceiptStatus::Valid)
      return reject("invalid_receipt");
    if (receipt.kind == Kind::CapacityArmRequested && std::exchange(capacity_requested_, true))
      return reject("duplicate_capacity_arm");
    if (receipt.kind == Kind::VisibleReadArmRequested) {
      if (visible_requested_)
        return reject("duplicate_visible_arm");
      visible_requested_ = true;
      visible_index_ = receipt.compiled_index;
    }
    if (receipt.kind == Kind::VisibleReadReleaseRequested) {
      if (!visible_held_)
        return reject("visible_not_held");
      if (visible_released_)
        return reject("visible_already_released");
      if (receipt.read_generation != visible_generation_)
        return reject("visible_generation_mismatch");
      if (receipt.compiled_index != visible_index_)
        return reject("visible_index_mismatch");
      if (std::exchange(visible_release_requested_, true))
        return reject("duplicate_visible_release");
    }
    if (receipt.kind == Kind::ArtifactMutationRequested) {
      if (artifact_mutation_pending_ || receipt.compiled_index != artifact_mutation_next_)
        return reject("artifact_mutation_order");
      artifact_mutation_pending_ = true;
    }
    if (receipt.kind == Kind::Progress) {
      if (receipt.progress <= frontend_progress_)
        return reject("nonincreasing_progress");
      if (!contracts::integration_progress_class(receipt.progress))
        return reject("invalid_progress_class");
      frontend_progress_ = receipt.progress;
    }
    if (receipt.kind == Kind::PressureEntered && std::exchange(frontend_pressure_, true))
      return reject("duplicate_pressure");
    if (receipt.kind == Kind::Settled)
      frontend_settled_ = true;
    const bool sent = SendControlObservation(
        {.event = ControlEvent::Frontend,
         .generation = receipt.sequence,
         .slot = static_cast<std::uint64_t>(receipt.kind),
         .compiled_index = receipt.kind == Kind::ArtifactMutationRequested ? receipt.compiled_index
                                                                           : receipt.progress,
         .staging_bytes = receipt.failureline},
        &receipt);
    if (!sent || receipt.kind == Kind::Failed) {
      terminal_ = true;
      changed_.notify_all();
    }
    return sent;
  }

  /// Signals the descriptor stop event and wakes blocked gate users.
  void Stop() noexcept {
    const bool wake_requested = mmltk::common::io::signal_event_fd(stop_.get());
    static_cast<void>(wake_requested);
    Terminal();
  }

  /// Serializes joins of the stopped command reader across teardown callers.
  void StopAndJoin() noexcept {
    Stop();
    std::scoped_lock lock(join_mutex_);
    if (reader_.joinable())
      reader_.join();
  }

  /// Updates the optional rejection tracing target under lock.
  void SetDiagnostics(services::RuntimeDiagnosticTarget diagnostics) {
    std::scoped_lock lock(mutex_);
    diagnostics_ = std::move(diagnostics);
  }

private:
  /// Records raw rejected receipt values even when transport validation would reject encoding.
  void TraceFrontendRejection(const contracts::IntegrationControlReceipt& receipt,
                              const std::string_view reason, const ssize_t sent = 0,
                              const int send_error = 0) const noexcept {
    if (!diagnostics_.valid())
      return;
    try {
      /// Provides the wire representation used for diagnostic receipt inspection.
      namespace serialization = mmltk::frameworks::serialization;
      /// Captures individual rejected fields independently of schema validation.
      using Value = serialization::wire::Value;
      // Rejected receipts must remain inspectable even when their values
      // violate the canonical transport validation constraints.
      Value::Object received;
      mmltk::frameworks::reflection::visit_materialized_members<
          contracts::IntegrationControlReceipt>([&]<class Declaration>(const auto& field) {
        const auto& value = receipt.*Declaration::pointer;
        if constexpr (std::same_as<std::remove_cvref_t<decltype(value)>, std::string>)
          received.emplace_back(std::string(field.member_name), Value(value));
        else
          received.emplace_back(std::string(field.member_name),
                                Value(static_cast<std::uint64_t>(value)));
      });
      diagnostics_.write_browser_event(
          "integration.frontend.rejected",
          Value(Value::Object{
            {"reason", Value(std::string(reason))},
            {"receipt", Value(std::move(received))},
            {"expected_sequence", Value(frontend_sequence_)},
            {"previous_progress", Value(frontend_progress_)},
            {"terminal", Value(terminal_)},
            {"frontend_installed", Value(static_cast<bool>(frontend_command_))},
            {"settled", Value(frontend_settled_)},
            {"capacity_requested", Value(capacity_requested_)},
            {"visible_requested", Value(visible_requested_)},
            {"visible_held", Value(visible_held_)},
            {"visible_released", Value(visible_released_)},
            {"visible_release_requested", Value(visible_release_requested_)},
            {"expected_read_generation", Value(visible_generation_)},
            {"expected_compiled_index", Value(static_cast<std::uint64_t>(visible_index_))},
            {"pressure_entered", Value(frontend_pressure_)},
            {"send_result", Value(static_cast<std::int64_t>(sent))},
            {"send_errno", Value(static_cast<std::int64_t>(send_error))},
          }));
    } catch (...) {
    }
  }

  /// Sends one nonblocking packet with optional failure text and rejects partial delivery.
  [[nodiscard]] bool SendControlObservation(
      const ControlObservation& observation,
      const contracts::IntegrationControlReceipt* receipt = nullptr) const noexcept {
    const bool trace_send = receipt != nullptr && diagnostics_.valid();
    const std::string_view failure =
        receipt ? std::string_view(receipt->failure) : std::string_view{};
    std::array<iovec, 2U> parts{{
      {.iov_base = const_cast<ControlObservation*>(&observation), .iov_len = sizeof(observation)},
      {.iov_base = const_cast<char*>(failure.data()), .iov_len = failure.size()},
    }};
    msghdr message{};
    message.msg_iov = parts.data();
    message.msg_iovlen = failure.empty() ? 1U : 2U;
    const auto expected = static_cast<ssize_t>(sizeof(observation) + failure.size());
    ssize_t written = -1;
    do {
      written = ::sendmsg(command_.get(), &message, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (written < 0 && errno == EINTR);
    if (written != expected && trace_send) {
      const int send_error = written < 0 ? errno : 0;
      TraceFrontendRejection(*receipt, "control_send", written, send_error);
    }
    return written == expected;
  }

  /// Returns one command byte or zero on shutdown, transport failure or a packet of the wrong size.
  [[nodiscard]] ControlCommand ReadCommand() noexcept {
    std::array<pollfd, 2U> descriptors{{
      {.fd = command_.get(), .events = POLLIN | POLLHUP | POLLERR, .revents = 0},
      {.fd = stop_.get(), .events = POLLIN | POLLHUP | POLLERR, .revents = 0},
    }};
    const int ready = mmltk::common::io::poll_descriptors(descriptors);
    if (ready <= 0 || descriptors[1].revents != 0)
      return {};
    if ((descriptors[0].revents & POLLIN) == 0)
      return {};
    ControlCommand command{};
    ssize_t consumed = -1;
    do {
      consumed = ::recv(command_.get(), &command, sizeof(command), MSG_TRUNC);
    } while (consumed < 0 && errno == EINTR);
    return consumed == sizeof(command) ? command : ControlCommand{};
  }

  /// Receives parent commands serially and invokes retained handlers outside the control lock.
  void ReadCommands() noexcept {
    for (;;) {
      const auto command = ReadCommand();
      std::shared_ptr<const FrontendCommand> callback;
      std::shared_ptr<const std::function<bool()>> redraw;
      std::shared_ptr<const std::function<bool(ControlCommand)>> completion;
      std::uint64_t sequence = 0U;
      std::uint32_t artifact_mutation_index = 0U;
      bool frontend_restart = false;
      auto frontend_kind = contracts::IntegrationControlKind::Advance;
      {
        std::scoped_lock lock(mutex_);
        if (terminal_)
          return;
        if (command == ControlCommand::InitialRelease) {
          if (current_generation_ == 0U || initial_released_generation_ != current_generation_)
            release_one_ = true;
        } else if (command == ControlCommand::ReleaseAll) {
          release_all_ = true;
        } else if (command == ControlCommand::ArmVisibleRead && visible_requested_ &&
                   !visible_armed_ && !visible_held_ && frontend_command_) {
          visible_armed_ = true;
          visible_released_ = false;
          callback = frontend_command_;
          sequence = frontend_sequence_;
          frontend_kind = contracts::IntegrationControlKind::VisibleReadArmed;
        } else if (command == ControlCommand::ReleaseVisibleRead && visible_held_ &&
                   !visible_released_ && visible_release_requested_) {
          visible_released_ = true;
        } else if (command == ControlCommand::HeldRelease) {
          release_held_ = true;
        } else if ((command == ControlCommand::ArmNativeCompletion ||
                    command == ControlCommand::ReleaseNativeCompletion ||
                    command == ControlCommand::ReleasePendingSupersession) &&
                   completion_command_) {
          completion = completion_command_;
        } else if (command == ControlCommand::Redraw && !redraw_claimed_ && !release_all_ &&
                   !release_one_ && initial_released_generation_ == 0U && redraw_command_) {
          redraw_claimed_ = true;
          redraw = redraw_command_;
        } else if (command == ControlCommand::ReportFrontendFailure && frontend_command_) {
          sequence = frontend_sequence_;
          callback = frontend_command_;
          frontend_kind = contracts::IntegrationControlKind::FailureContextRequested;
        } else if (command == ControlCommand::ArtifactMutationReady && artifact_mutation_pending_ &&
                   frontend_command_) {
          artifact_mutation_pending_ = false;
          artifact_mutation_index = artifact_mutation_next_++;
          sequence = frontend_sequence_;
          callback = frontend_command_;
          frontend_kind = contracts::IntegrationControlKind::ArtifactMutationReady;
        } else if ((command == ControlCommand::Advance ||
                    command == ControlCommand::RestartFrontend) &&
                   frontend_settled_ && waiters_ == 0U && !held_pending_ && frontend_command_ &&
                   frontend_sequence_ != std::numeric_limits<std::uint64_t>::max()) {
          release_all_ = false;
          release_one_ = false;
          release_held_ = false;
          held_claimed_ = false;
          initial_wait_announced_ = false;
          initial_released_generation_ = 0U;
          frontend_settled_ = false;
          frontend_progress_ = 0U;
          frontend_pressure_ = false;
          visible_requested_ = false;
          visible_release_requested_ = false;
          capacity_requested_ = false;
          artifact_mutation_pending_ = false;
          artifact_mutation_next_ = 0U;
          frontend_restart = command == ControlCommand::RestartFrontend;
          sequence = frontend_restart ? frontend_sequence_ : ++frontend_sequence_;
          if (!frontend_restart)
            callback = frontend_command_;
        } else {
          terminal_ = true;
        }
        changed_.notify_all();
        if (terminal_)
          return;
      }
      if (frontend_restart) {
        if (SendControlObservation(
                {.event = ControlEvent::FrontendRestartPrepared, .generation = sequence}))
          continue;
        Terminal();
        return;
      }
      if (redraw || callback || completion) {
        try {
          const bool accepted = completion ? (*completion)(command)
                                : redraw ? (*redraw)()
                                         : (*callback)({.kind = frontend_kind,
                                                        .sequence = sequence,
                                                        .compiled_index = artifact_mutation_index});
          if (accepted)
            continue;
        } catch (...) {
        }
        Terminal();
        return;
      }
    }
  }

  /// Marks the gate permanently closed and releases all waiting threads.
  void Terminal() noexcept {
    std::scoped_lock lock(mutex_);
    terminal_ = true;
    changed_.notify_all();
  }

  /// Owns the bidirectional parent control socket.
  mmltk::common::io::ScopedFd command_;
  /// Interrupts descriptor polling when the gate stops.
  mmltk::common::io::ScopedFd stop_;
  /// Protects scenario transitions, waiter accounting and callback installation.
  std::mutex mutex_;
  /// Prevents concurrent attempts to join the command reader.
  std::mutex join_mutex_;
  /// Wakes gate users on release, supersession and terminal transitions.
  std::condition_variable changed_;
  /// Counts active waits that prevent moving to another frontend scenario.
  std::size_t waiters_ = 0U;
  /// Suppresses repeated initial block announcements within one scenario.
  bool initial_wait_announced_ = false;
  /// Closes command processing and invalidates outstanding waits.
  bool terminal_ = false;
  /// Permits a single initial reader to proceed.
  bool release_one_ = false;
  /// Allows subsequent initial reads through until the scenario resets.
  bool release_all_ = false;
  /// Signals explicit release of the reserved completion.
  bool release_held_ = false;
  /// Prevents reserving multiple held completions in the same scenario.
  bool held_claimed_ = false;
  /// Keeps scenario advancement blocked until the claimed completion settles.
  bool held_pending_ = false;
  /// Remembers supersession even if the original generation is restored before wakeup.
  bool held_superseded_ = false;
  /// Prevents duplicate terminal observations from competing readers.
  bool terminal_reported_ = false;
  /// Names the demand against which read and completion waits are checked.
  std::uint64_t current_generation_ = 0U;
  /// Tracks the generation that already consumed its initial release.
  std::uint64_t initial_released_generation_ = 0U;
  /// Retains frontend dispatch across unlocked callbacks.
  std::shared_ptr<const FrontendCommand> frontend_command_;
  /// Shares the handler for a single gated redraw.
  std::shared_ptr<const std::function<bool()>> redraw_command_;
  /// Keeps native presentation control dispatch alive through command handling.
  std::shared_ptr<const std::function<bool(ControlCommand)>> completion_command_;
  /// Prevents another pre-release redraw in the same scenario.
  bool redraw_claimed_ = false;
  /// Records receipt of the frontend's visible image hold request.
  bool visible_requested_ = false;
  /// Rejects duplicate releases of the selected visible read.
  bool visible_release_requested_ = false;
  /// Allows only one capacity arm receipt per scenario.
  bool capacity_requested_ = false;
  /// Requires the current artifact change to complete before another starts.
  bool artifact_mutation_pending_ = false;
  /// Identifies the next expected artifact mutation index beginning at zero.
  std::uint32_t artifact_mutation_next_ = 0U;
  /// Selects the next matching read for suspension.
  bool visible_armed_ = false;
  /// Indicates that the chosen compiled image currently has blocked readers.
  bool visible_held_ = false;
  /// Lets all readers waiting on the selected image resume.
  bool visible_released_ = false;
  /// Names the exact physical image selected by the frontend.
  std::uint32_t visible_index_ = 0U;
  /// Matches the frontend release to the original held demand.
  std::uint64_t visible_generation_ = 0U;
  /// Receives optional rejection and control transport diagnostics.
  services::RuntimeDiagnosticTarget diagnostics_;
  /// Starts at one and advances only after settled scenario transitions.
  std::uint64_t frontend_sequence_ = 1U;
  /// Rejects later receipts for a scenario that has already finished.
  bool frontend_settled_ = false;
  /// Filters duplicate frontend pressure entry notifications.
  bool frontend_pressure_ = false;
  /// Requires increasing valid progress milestones from the active frontend.
  std::uint64_t frontend_progress_ = 0U;
  /// Owns the sole thread receiving parent control commands.
  std::jthread reader_;
};

ExploreAcceptanceGate::ExploreAcceptanceGate(const int command_descriptor)
    : impl_(std::make_unique<Impl>(command_descriptor)) {
}

ExploreAcceptanceGate::~ExploreAcceptanceGate() = default;

void ExploreAcceptanceGate::AdvanceGeneration(const std::uint64_t generation) noexcept {
  impl_->AdvanceGeneration(generation);
}

auto ExploreAcceptanceGate::AwaitInitialRelease(const std::uint64_t generation) -> WaitResult {
  if (impl_->initial_wait_observer)
    impl_->initial_wait_observer(impl_->initial_wait_context, generation);
  return impl_->AwaitInitialRelease(generation);
}

void ExploreAcceptanceGate::SetInitialWaitObserver(void* context,
                                                   void (*observer)(void*,
                                                                    std::uint64_t)) noexcept {
  impl_->initial_wait_context = context;
  impl_->initial_wait_observer = observer;
}

auto ExploreAcceptanceGate::AwaitHeldCompletion(const std::uint64_t generation,
                                                const std::uint64_t slot,
                                                const std::uint64_t compiled_index,
                                                const std::uint64_t staging_bytes) -> WaitResult {
  return impl_->AwaitHeldCompletion(generation, slot, compiled_index, staging_bytes);
}

bool ExploreAcceptanceGate::ClaimHeldCompletion() {
  return impl_->ClaimHeldCompletion();
}

bool ExploreAcceptanceGate::ClaimTerminalReport() {
  return impl_->ClaimTerminalReport();
}

void ExploreAcceptanceGate::Stop() noexcept {
  impl_->Stop();
}

void ExploreAcceptanceGate::StopAndJoin() noexcept {
  impl_->StopAndJoin();
}

void ExploreAcceptanceGate::SetFrontendCommand(FrontendCommand callback) {
  impl_->SetFrontendCommand(std::move(callback));
}

void ExploreAcceptanceGate::SetDiagnostics(services::RuntimeDiagnosticTarget diagnostics) {
  impl_->SetDiagnostics(std::move(diagnostics));
}

std::uint64_t ExploreAcceptanceGate::FrontendSequence() const noexcept {
  return impl_->FrontendSequence();
}

void ExploreAcceptanceGate::SetCompletionCommand(std::function<bool(ControlCommand)> callback) {
  impl_->SetCompletionCommand(std::move(callback));
}

bool ExploreAcceptanceGate::ObserveControl(const ControlObservation& observation) noexcept {
  return impl_->ObserveControl(observation);
}

void ExploreAcceptanceGate::SetRedrawCommand(std::function<bool()> callback) {
  impl_->SetRedrawCommand(std::move(callback));
}

bool ExploreAcceptanceGate::ObserveFrontend(
    const contracts::IntegrationControlReceipt& receipt) noexcept {
  return impl_->ObserveFrontend(receipt);
}

void ExploreAcceptanceGate::SetProductObserver(
    void* context, void (*observer)(void*, ProductObservation) noexcept) noexcept {
  impl_->product_context = context;
  impl_->product_observer = observer;
}

void ExploreAcceptanceGate::ObserveProduct(ProductObservation observation) const noexcept {
  if (impl_->product_observer)
    impl_->product_observer(impl_->product_context, std::move(observation));
}

void ExploreAcceptanceGate::SetSubmissionObserver(void* context,
                                                  void (*observer)(void*, std::uintptr_t,
                                                                   SubmissionStage)) noexcept {
  impl_->submission_context = context;
  impl_->submission_observer = observer;
}

void ExploreAcceptanceGate::ObserveSubmission(const std::uintptr_t stream,
                                              const SubmissionStage stage) const {
  if (impl_->submission_observer)
    impl_->submission_observer(impl_->submission_context, stream, stage);
}

void ExploreAcceptanceGate::SetReadObserver(void* context,
                                            void (*observer)(void*, std::uint64_t,
                                                             std::uint32_t)) noexcept {
  impl_->read_context = context;
  impl_->read_observer = observer;
}

void ExploreAcceptanceGate::AwaitVisibleRead(const std::uint64_t generation,
                                             const std::uint32_t index) {
  impl_->AwaitVisibleRead(generation, index);
}

void ExploreAcceptanceGate::ObserveRead(const std::uint64_t generation,
                                        const std::uint32_t index) const {
  if (impl_->read_observer)
    impl_->read_observer(impl_->read_context, generation, index);
}

void ExploreAcceptanceGate::FailNextPublicationAt(const PublicationStage stage) noexcept {
  impl_->publication_failure.store(stage, std::memory_order_release);
}

void ExploreAcceptanceGate::FailNextProbe() noexcept {
  impl_->probe_failure.store(true);
}

void ExploreAcceptanceGate::CheckProbe() const {
  if (impl_->probe_failure.exchange(false))
    throw std::runtime_error("Explore acceptance probe preparation failure");
}

void ExploreAcceptanceGate::CheckPublication(const PublicationStage stage) const {
  auto expected = stage;
  if (impl_->publication_failure.compare_exchange_strong(expected, PublicationStage::None,
                                                         std::memory_order_acq_rel))
    throw std::runtime_error("deterministic native Explore publication failure");
}
}  // namespace mmltk::controller
