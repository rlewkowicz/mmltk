#include "visual_runtime_owner.h"
#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>
#include "visual_diagnostics.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"

namespace mmltk::controller {
mmltk::frameworks::gpu::BorrowedImageProductReadView borrow_matching_visual_product(
    const VisualFrame& frame, const detail::VisualRuntimeOwner& owner) {
  return borrow_matching_visual_product(frame, owner.Borrow());
}

mmltk::frameworks::gpu::BorrowedImageProductReadView borrow_matching_visual_product(
    std::mutex& mutex, const VisualFrame& frame, const detail::VisualRuntimeOwner& owner) {
  VisualFrame committed;
  {
    std::scoped_lock lock(mutex);
    if (!frame.valid())
      return {};
    committed = frame;
  }
  return borrow_matching_visual_product(committed, owner);
}
}  // namespace mmltk::controller

namespace mmltk::controller::detail {
/// Combine image cleanup failures without losing earlier settlement errors.
using mmltk::frameworks::gpu::combine_image_failures;

/// Synchronizes output availability callbacks with the lifetime of their worker.
struct VisualRuntimeOwner::OutputWake final {
  /// Protects worker access against callback detachment.
  std::mutex mutex;
  /// Borrowed runtime owner cleared before callbacks outlive it.
  VisualRuntimeOwner* owner = nullptr;
  /// Output availability should reschedule deferred demand.
  bool retry_armed = false;
};

VisualRuntimeOwner::VisualRuntimeOwner(RuntimeFactory factory, FailureSink failures,
                                       ActivityObservation activity)
    : VisualRuntimeOwner(
          -1,
          factory ? DeviceRuntimeFactory{[fixed = std::move(factory)](int, auto revisions) {
            return fixed(std::move(revisions));
          }}
                  : nullptr,
          std::move(failures), std::move(activity)) {
}

VisualRuntimeOwner::VisualRuntimeOwner(int initial_device, DeviceRuntimeFactory factory,
                                       FailureSink failures, ActivityObservation activity)
    : initial_device_(initial_device),
      factory_(std::move(factory)),
      failures_(std::move(failures)),
      activity_(std::move(activity)),
      worker_([this](const std::stop_token stop) { Run(stop); },
              [this](const std::exception_ptr failure) { Failed(failure); },
              [this] { RetireRuntime(); }) {
  if (!factory_)
    throw std::invalid_argument("visual runtime factory is unavailable");
  output_wake_ = std::make_shared<OutputWake>();
  output_wake_->owner = this;
  retirement_sink_ = std::make_shared<const std::function<void()>>([wake = output_wake_] {
    std::scoped_lock lock(wake->mutex);
    if (wake->owner) {
      wake->owner->retirement_ready_.store(true, std::memory_order_release);
      wake->owner->worker_.Wake();
    }
  });
}

VisualRuntimeOwner::~VisualRuntimeOwner() {
  if (output_wake_) {
    std::scoped_lock lock(output_wake_->mutex);
    output_wake_->retry_armed = false;
    output_wake_->owner = nullptr;
  }
  StopAndWait();
  RetainedRuntime retained;
  {
    std::scoped_lock lock(mutex_);
    retained = std::move(retained_);
    retained_.emplace<std::monostate>();
  }
}

bool VisualRuntimeOwner::SubmitDiscrete(Work work, Notification cancellation,
                                        const bool reconstruct, std::optional<int> requested_device,
                                        std::optional<RetainedReceiver> retained_receiver,
                                        StagedRefusal refused) {
  if (!work || ((refused || retained_receiver) && !reconstruct))
    throw std::invalid_argument("invalid visual discrete work or staging options");
  return SubmitRegular({
    .kind = WorkKind::Discrete,
    .run = std::move(work),
    .cancellation = std::move(cancellation),
    .retained_receiver = std::move(retained_receiver),
    .refused = std::move(refused),
    .reconstruct = reconstruct,
    .requested_device = requested_device,
  });
}

bool VisualRuntimeOwner::SubmitOrdered(Work work) {
  if (!work)
    throw std::invalid_argument("visual ordered work is empty");
  return SubmitRegular({.run = std::move(work)});
}

bool VisualRuntimeOwner::AdmissionOpenLocked() const noexcept {
  return !stopping_ && !unloading_ && !runtime_retirement_blocked_;
}

bool VisualRuntimeOwner::DiscreteBusyLocked() const noexcept {
  return discrete_queued_ || (active_discrete_ && active_outcome_ != ActiveOutcome::Completed);
}

bool VisualRuntimeOwner::SubmitRegular(ScheduledWork work) {
  {
    std::scoped_lock lock(mutex_);
    const bool discrete = work.kind == WorkKind::Discrete;
    const std::size_t required = 1U + static_cast<std::size_t>(latest_.has_value());
    if (!AdmissionOpenLocked() || (discrete && DiscreteBusyLocked()) ||
        ordered_.size() > 32U - required)
      return false;
    FlushLatestLocked();
    work.stop = std::stop_source{};
    ordered_.push_back(std::move(work));
    if (discrete)
      discrete_queued_ = true;
  }
  worker_.Wake();
  return true;
}

void VisualRuntimeOwner::RegisterOrderedDrain(Work work) {
  if (!work)
    throw std::invalid_argument("visual ordered drain is empty");
  std::scoped_lock lock(mutex_);
  if (ordered_drain_ || stopping_)
    throw std::logic_error("visual ordered drain registration is unavailable");
  drain_stop_ = std::stop_source{};
  ordered_drain_ = std::move(work);
}

bool VisualRuntimeOwner::NotifyOrderedDrain() {
  {
    std::scoped_lock lock(mutex_);
    if (!ordered_drain_ || !AdmissionOpenLocked() || terminal_barrier_active_)
      return false;
    if (drain_queued_)
      return true;
    FlushLatestLocked();
    ordered_.push_back({.kind = WorkKind::OrderedDrain, .stop = drain_stop_});
    drain_queued_ = true;
  }
  worker_.Wake();
  return true;
}

void VisualRuntimeOwner::FlushLatestLocked() {
  if (!latest_)
    return;
  ordered_.push_back({.run = std::move(*latest_), .stop = std::stop_source{}});
  latest_.reset();
}

bool VisualRuntimeOwner::SubmitTerminalBarrier(Work work) {
  if (!work)
    throw std::invalid_argument("visual terminal barrier work is empty");
  {
    std::scoped_lock lock(mutex_);
    if (!AdmissionOpenLocked() || terminal_barrier_active_)
      return false;
    latest_.reset();
    continuation_state_.store(0U, std::memory_order_release);
    ordered_.push_back(
        {.kind = WorkKind::TerminalBarrier, .run = std::move(work), .stop = std::stop_source{}});
    terminal_barrier_active_ = true;
  }
  worker_.Wake();
  return true;
}

bool VisualRuntimeOwner::SubmitLatest(Work work) {
  if (!work)
    throw std::invalid_argument("visual latest work is empty");
  {
    std::scoped_lock lock(mutex_);
    if (!AdmissionOpenLocked())
      return false;
    latest_ = std::move(work);
  }
  worker_.Wake();
  return true;
}

void VisualRuntimeOwner::RegisterContinuation(Work work, DispatchObservation dispatched,
                                              const bool wake_on_output_available,
                                              const ContinuationCancellation cancellation) {
  if (!work)
    throw std::invalid_argument("visual continuation work is empty");
  std::scoped_lock lock(mutex_);
  if (continuation_ || stopping_ || terminal_barrier_active_ || runtime_retirement_blocked_ ||
      (wake_on_output_available && runtime_))
    throw std::logic_error("visual continuation registration is unavailable");
  output_notifications_ = wake_on_output_available;
  continuation_ = std::move(work);
  continuation_dispatched_ = std::move(dispatched);
  continuation_cancellation_ = cancellation;
  continuation_state_.store(kContinuationEnabled, std::memory_order_release);
}

bool VisualRuntimeOwner::NotifyContinuation() noexcept {
  auto state = continuation_state_.load(std::memory_order_acquire);
  do {
    if ((state & kContinuationEnabled) == 0U)
      return false;
  } while (!continuation_state_.compare_exchange_weak(
      state, state | kContinuationPending, std::memory_order_acq_rel, std::memory_order_acquire));
  if ((state & kContinuationPending) == 0U)
    worker_.Wake();
  return true;
}

void VisualRuntimeOwner::SetOutputRetry(const bool armed) noexcept {
  if (!output_notifications_)
    return;
  std::scoped_lock lock(output_wake_->mutex);
  output_wake_->retry_armed =
      armed && (continuation_state_.load(std::memory_order_acquire) & kContinuationEnabled) != 0U;
  if (!output_wake_->retry_armed)
    continuation_state_.fetch_and(static_cast<std::uint8_t>(~kOutputRetryPending),
                                  std::memory_order_acq_rel);
}

VisualRuntimeOwner::Runtime::OutputCandidate VisualRuntimeOwner::TryAcquireOutput(
    Runtime& runtime, Runtime::CompletedOutput& baseline,
    mmltk::frameworks::gpu::ImagePlanePreservation preservation) {
  // Arm before observing the pool: a receiver may release the last occupied
  // allocation between the failed reservation and returning to the worker.
  SetOutputRetry(true);
  auto candidate = runtime.TryAcquireOutput(baseline, preservation);
  if (candidate.valid())
    SetOutputRetry(false);
  return candidate;
}

void VisualRuntimeOwner::DeferPublication(Runtime& runtime, Runtime::OutputCandidate candidate,
                                          Publication resume) {
  if (completion_ || publication_ || !candidate.valid() || !resume || runtime_.get() != &runtime)
    throw std::logic_error("visual publication custody unavailable");
  publishing_ = std::move(candidate);
  publication_ = std::move(resume);
  completion_runtime_ = &runtime;
  worker_.Wake();
}

void VisualRuntimeOwner::DeferCompletion(Runtime& runtime, Notification completed) {
  if (completion_ || !completed)
    throw std::logic_error("visual GPU completion custody is unavailable");
  completion_ = std::move(completed);
  completion_runtime_ = &runtime;
  completion_ready_.store(false, std::memory_order_release);
  runtime.NotifyWorkCompletion([wake = std::weak_ptr{output_wake_}] {
    if (const auto gate = wake.lock()) {
      std::scoped_lock lock(gate->mutex);
      if (gate->owner) {
        gate->owner->completion_ready_.store(true, std::memory_order_release);
        gate->owner->worker_.Wake();
      }
    }
  });
}

std::stop_source VisualRuntimeOwner::CancelActiveLocked() noexcept {
  if (active_outcome_ != ActiveOutcome::Running)
    return std::stop_source{std::nostopstate};
  active_outcome_ = ActiveOutcome::Cancelled;
  return active_stop_;
}

void VisualRuntimeOwner::ClearActiveLocked() noexcept {
  active_stop_ = std::stop_source{std::nostopstate};
  active_discrete_ = false;
  active_preserves_input_ = false;
  active_yields_to_workspace_ = false;
}

void VisualRuntimeOwner::ClearQueuedWorkLocked() noexcept {
  ordered_.clear();
  latest_.reset();
  drain_queued_ = false;
  discrete_queued_ = false;
  terminal_barrier_active_ = false;
  continuation_state_.store(0U, std::memory_order_release);
}

bool VisualRuntimeOwner::RequestActiveStop() noexcept {
  std::stop_source stop{std::nostopstate};
  Notification cancellation;
  {
    std::scoped_lock lock(mutex_);
    if (!active_preserves_input_)
      stop = CancelActiveLocked();
    if (!active_discrete_ || active_outcome_ == ActiveOutcome::Completed) {
      const auto queued = std::ranges::find(ordered_, WorkKind::Discrete, &ScheduledWork::kind);
      if (queued != ordered_.end()) {
        cancellation = std::move(queued->cancellation);
        ordered_.erase(queued);
        discrete_queued_ = false;
      }
    }
  }
  static_cast<void>(stop.request_stop());
  const bool cancelled_queued = static_cast<bool>(cancellation);
  if (cancellation)
    cancellation();
  return cancelled_queued;
}

bool VisualRuntimeOwner::TryCompleteActiveWork() noexcept {
  std::scoped_lock lock(mutex_);
  if (!active_stop_.stop_possible() || active_outcome_ == ActiveOutcome::Cancelled)
    return false;
  active_outcome_ = ActiveOutcome::Completed;
  return true;
}

void VisualRuntimeOwner::Unload(std::move_only_function<Notification()> release) {
  if (!release)
    throw std::invalid_argument("visual unload work is empty");
  std::stop_source stop{std::nostopstate};
  {
    std::scoped_lock lock(mutex_);
    if (stopping_ || unloading_)
      return;
    unloading_ = true;
    unload_ = std::move(release);
    ClearQueuedWorkLocked();
    stop = CancelActiveLocked();
  }
  SetOutputRetry(false);
  static_cast<void>(stop.request_stop());
  worker_.Wake();
}

void VisualRuntimeOwner::RequestStop() noexcept {
  std::stop_source stop{std::nostopstate};
  {
    std::scoped_lock lock(mutex_);
    if (stopping_)
      return;
    stopping_ = true;
    ClearQueuedWorkLocked();
    runtime_retirement_blocked_ = true;
    stop = CancelActiveLocked();
  }
  SetOutputRetry(false);
  static_cast<void>(stop.request_stop());
  Observe(ActivityStage::StopRequested);
  worker_.RequestStop();
}

void VisualRuntimeOwner::StopAndWait() noexcept {
  RequestStop();
  Observe(ActivityStage::JoinStarted);
  worker_.WaitStopped();
  Observe(ActivityStage::JoinCompleted);
}

void VisualRuntimeOwner::FinishStoppedRetirement() noexcept {
  if (!worker_.stopped())
    std::terminate();
  if (auto failure = FinishDeferredRetirement())
    ReportFailure(failure);
}

bool VisualRuntimeOwner::stopped() const noexcept {
  return worker_.stopped();
}

bool VisualRuntimeOwner::HasRuntime() const noexcept {
  std::scoped_lock lock(mutex_);
  return runtime_ != nullptr;
}

bool VisualRuntimeOwner::busy() const noexcept {
  std::scoped_lock lock(mutex_);
  return !stopping_ && DiscreteBusyLocked();
}

mmltk::frameworks::gpu::BorrowedImageProductReadView VisualRuntimeOwner::Borrow() const {
  bool observed = false;
  for (;;) {
    Runtime::CompletedOutput completed;
    mmltk::frameworks::gpu::ImageProductPool::Availability available;
    std::stop_token stop;
    {
      std::scoped_lock lock(mutex_);
      if (!observed)
        Observe(ActivityStage::BorrowLocked);
      observed = true;
      if (!runtime_)
        return {};
      available = runtime_->ObserveOutputAvailability();
      completed = runtime_->Completed();
      if (!completed.valid() && (stopping_ || !active_stop_.stop_possible()))
        return {};
      stop = active_stop_.get_token();
    }
    if (completed.valid())
      return completed.Borrow();
    if (!available.Wait(stop))
      return {};
  }
}

void VisualRuntimeOwner::SelectOutput(const Runtime::CompletedOutput& product) {
  std::scoped_lock lock(mutex_);
  if (runtime_)
    runtime_->SelectOutput(product);
}

mmltk::frameworks::gpu::BorrowedImageWorkspace VisualRuntimeOwner::BorrowWorkspace() const {
  std::unique_lock lock(mutex_, std::try_to_lock);
  return lock.owns_lock() && runtime_ ? runtime_->BorrowWorkspace()
                                      : mmltk::frameworks::gpu::BorrowedImageWorkspace{};
}

mmltk::frameworks::gpu::ImageWorkspaceObservation VisualRuntimeOwner::ObserveWorkspace() const {
  std::scoped_lock lock(mutex_);
  if (!runtime_)
    return {};
  return runtime_->ObserveWorkspace();
}

namespace {
/// Emit service progress only for a live destination and enabled receiver.
void diagnose_workspace_service(
    const VisualWorkspaceRequest& request, std::string_view reason,
    const mmltk::frameworks::gpu::ImageWorkspaceObservation& observed = {},
    const mmltk::frameworks::gpu::ImageWorkspaceObservation& candidate = {}) noexcept {
  if (!request.diagnostics || !request.diagnostics->sink.valid())
    return;
  const auto destination = request.destination.lock();
  if (!destination)
    return;
  request.diagnostics->sink.Emit([&] {
    VisualDiagnosticFact fact{.system = contracts::DiagnosticOwner::Presentation,
                              .operation = VisualDiagnosticOperation::PresentationWorkspaceService,
                              .device = destination->layout().device,
                              .context = request.diagnostics->context,
                              .failure_detail = reason};
    auto& progress = fact.context.workspace_progress;
    progress.requested_product_owner = request.product_owner;
    progress.requested_product_revision = request.product_revision;
    progress.observed_product_owner = observed.product_owner;
    progress.observed_product_revision = observed.product_revision;
    progress.admitted_allocation = destination->identity();
    progress.candidate_allocation = candidate.workspace ? candidate.workspace->identity() : 0U;
    progress.candidate_product_owner = candidate.product_owner;
    if (candidate.workspace) {
      progress.candidate_admitted = candidate.workspace->admitted();
      progress.candidate_write_available = candidate.workspace->WriteAvailable();
    }
    progress.expected_workspace_pitch = destination->layout().pitch_bytes;
    progress.expected_workspace_bytes = destination->layout().required_allocation_bytes;
    progress.expected_device_incarnation = destination->layout().device_incarnation;
    if (observed.workspace) {
      const auto& workspace = *observed.workspace;
      observe_workspace_storage(fact.context, workspace);
      progress.workspace_layout_matches = workspace.layout() == destination->layout();
    }
    return fact;
  });
}
}  // namespace

void VisualRuntimeOwner::RequestWorkspace(VisualWorkspaceRequest request) {
  const auto destination = request.destination.lock();
  if (!request.ready ||
      (!request.detach_only && (request.product_owner == 0U || request.product_revision == 0U)))
    throw std::invalid_argument("visual workspace request is incomplete");
  if (!destination) {
    request.ready();
    return;
  }
  if (!destination->layout().valid())
    throw std::invalid_argument("visual workspace destination is invalid");
  std::optional<VisualWorkspaceRequest> displaced;
  std::stop_source background_stop{std::nostopstate};
  {
    std::scoped_lock lock(mutex_);
    if (stopping_ || runtime_retirement_blocked_) {
      diagnose_workspace_service(request, "request_rejected_stopping");
      request.ready();
      return;
    }
    if (workspace_request_ && workspace_request_->diagnostics &&
        workspace_request_->diagnostics->sink.valid() &&
        workspace_pending_.load(std::memory_order_acquire))
      diagnose_workspace_service(*workspace_request_, "pending_request_replaced");
    diagnose_workspace_service(request, "request_enqueued");
    displaced = std::exchange(workspace_request_, std::move(request));
    workspace_retry_.store(false, std::memory_order_release);
    workspace_pending_.store(true, std::memory_order_release);
    if (active_yields_to_workspace_)
      background_stop = CancelActiveLocked();
  }
  static_cast<void>(background_stop.request_stop());
  if (displaced)
    displaced->ready();
  worker_.Wake();
}

void VisualRuntimeOwner::ServiceWorkspace() {
  if (!workspace_pending_.exchange(false, std::memory_order_acq_rel))
    return;
  std::optional<VisualWorkspaceRequest> request;
  {
    std::scoped_lock lock(mutex_);
    request = std::exchange(workspace_request_, std::nullopt);
  }
  if (!request)
    return;
  const auto destination = request->destination.lock();
  if (!destination) {
    request->ready();
    return;
  }
  try {
    if (runtime_ && !runtime_retirement_blocked_ && !stopping_ &&
        (request->detach_only || !destination->retired())) {
      runtime_->BeginWork();
      diagnose_workspace_service(*request, "prepare_started");
      workspace_retry_.store(true, std::memory_order_release);
      bool prepared = false;
      bool retry = true;
      if (request->detach_only)
        prepared = runtime_->DetachDisplay(destination);
      else {
        /// Distinguishes completed, pending and unreserved display writes during producer service.
        using enum mmltk::frameworks::gpu::ImageWorkspace::DisplayWriteState;
        switch (destination->DisplayWriteFor({request->product_owner, request->product_revision})) {
          case Complete:
            prepared = true;
            break;
          case Finalizing:
            if (request->diagnostics && request->diagnostics->sink.valid())
              diagnose_workspace_service(*request, "prepare_retry", runtime_->ObserveWorkspace());
            break;
          case Unreserved:
          case Mismatched: {
            const auto observed = runtime_->ObserveWorkspace();
            retry = observed.product_owner == request->product_owner &&
                    observed.product_revision == request->product_revision;
            prepared = retry && runtime_->PrepareDisplay(request->product_revision, destination);
            break;
          }
        }
      }
      if (!prepared) {
        if (retry) {
          std::scoped_lock lock(mutex_);
          if (!workspace_request_) {
            workspace_request_ = std::move(request);
            return;
          }
        }
        if (!request->detach_only)
          destination->CancelDisplayWrite();
      }
      workspace_retry_.store(false, std::memory_order_release);
      diagnose_workspace_service(*request, "prepare_completed");
    }
  } catch (...) {
    workspace_retry_.store(false, std::memory_order_release);
    request->ready();
    throw;
  }
  request->ready();
}

void VisualRuntimeOwner::NotifyReaders() const {
  mmltk::frameworks::gpu::ImageProductPool::Availability available;
  {
    std::scoped_lock lock(mutex_);
    if (runtime_)
      available = runtime_->ObserveOutputAvailability();
  }
  available.Notify();
}

VisualRuntimeOwner::Runtime* VisualRuntimeOwner::RuntimeForWork(
    std::stop_token worker_stop, std::stop_token operation_stop,
    std::optional<int> requested_device) {
  const auto stopped = [&] {
    return worker_stop.stop_requested() || operation_stop.stop_requested();
  };
  if (stopped())
    return nullptr;
  auto& destination = replacement_active_ ? replacement_ : runtime_;
  if (!destination) {
    if (replacement_active_)
      RestorePolicy();
    const auto device = requested_device.value_or(runtime_ ? runtime_->device() : initial_device_);
    auto created = factory_(device, product_revision_sequence_);
    if (!created)
      throw std::runtime_error("visual runtime factory returned no runtime");
    created->SetOutputAvailableSink([wake = std::weak_ptr{output_wake_}] {
      if (const auto gate = wake.lock()) {
        std::scoped_lock lock(gate->mutex);
        if (gate->owner)
          gate->owner->worker_.Wake();
        if (gate->owner && gate->owner->workspace_retry_.load(std::memory_order_acquire)) {
          gate->owner->workspace_pending_.store(true, std::memory_order_release);
          gate->owner->worker_.Wake();
        }
        if (gate->owner && gate->retry_armed) {
          const auto prior = gate->owner->continuation_state_.fetch_or(kOutputRetryPending,
                                                                       std::memory_order_acq_rel);
          if ((prior & kContinuationEnabled) != 0U &&
              (prior & (kContinuationPending | kOutputRetryPending)) == 0U)
            gate->owner->worker_.Wake();
        }
      }
    });
    {
      std::scoped_lock lock(mutex_);
      if (replacement_active_ || (!stopping_ && !stopped()))
        destination = std::move(created);
    }
    if (created) {
      if (auto failure = RetireOwned(std::move(created)))
        std::rethrow_exception(failure);
      return nullptr;
    }
    if ((requested_device || initial_device_ >= 0) && destination->device() != device)
      throw std::runtime_error("visual runtime factory returned GPU " +
                               std::to_string(destination->device()) + " for requested GPU " +
                               std::to_string(device));
  }
  if (stopped())
    return nullptr;
  if (!execution_policy_) {
    if (const auto* execution = destination->execution())
      execution_policy_.emplace(
          mmltk::common::system::ExecutionPolicyRequest::compute_group(execution->placement));
  }
  if (stopped())
    return nullptr;
  destination->BeginWork();
  return stopped() ? nullptr : destination.get();
}

void VisualRuntimeOwner::Observe(const ActivityStage stage,
                                 const std::uint64_t value) const noexcept {
  if (activity_)
    activity_(stage, value);
}

void VisualRuntimeOwner::Run(const std::stop_token worker_stop) {
  Observe(ActivityStage::CycleEntered);
  bool device_failure = false;
  if (auto failure = FinishDeferredRetirement(&device_failure)) {
    if (device_failure) {
      Failed(failure);
      return;
    }
    ReportFailure(failure);
  }
  if (completion_) {
    if (!completion_ready_.load(std::memory_order_acquire))
      return;
    completion_runtime_->CompleteWork();
    auto completed = std::move(completion_);
    completion_runtime_ = nullptr;
    if (!worker_stop.stop_requested())
      completed();
  }
  std::move_only_function<Notification()> unload;
  {
    std::scoped_lock lock(mutex_);
    unload = std::move(unload_);
  }
  if (unload) {
    auto notification = unload();
    std::exception_ptr failure;
    try {
      RetireRuntime();
    } catch (...) {
      failure = std::current_exception();
    }
    {
      std::scoped_lock lock(mutex_);
      unloading_ = false;
      if (continuation_ && !stopping_ && !runtime_retirement_blocked_)
        continuation_state_.store(kContinuationEnabled, std::memory_order_release);
    }
    if (failure)
      ReportFailure(failure);
    if (notification)
      notification();
    return;
  }
  // Drain snapshot notifications before servicing the exact display request.
  if (runtime_)
    runtime_->CompleteWorkspaces();
  if (publication_) {
    if (publishing_.pending())
      return;
    auto ready = std::move(publication_);
    auto candidate = std::move(publishing_);
    completion_runtime_ = nullptr;
    if (!worker_stop.stop_requested()) {
      auto notification = ready(candidate);
      if (notification)
        notification();
    }
  }
  ServiceWorkspace();
  std::optional<ScheduledWork> ordered_work;
  std::optional<Work> latest_work;
  bool continuation_work = false;
  Notification notification;
  std::stop_token operation_stop;
  {
    std::scoped_lock lock(mutex_);
    if (stopping_ || runtime_retirement_blocked_)
      return;
    if (!ordered_.empty()) {
      ordered_work.emplace(std::move(ordered_.front()));
      ordered_.pop_front();
      if (ordered_work->kind == WorkKind::OrderedDrain)
        drain_queued_ = false;
      if (ordered_work->kind == WorkKind::Discrete)
        discrete_queued_ = false;
    } else if (latest_) {
      latest_work = std::move(latest_);
      latest_.reset();
    } else if (continuation_cancellation_ == ContinuationCancellation::YieldToWorkspace &&
               (workspace_pending_.load(std::memory_order_acquire) ||
                workspace_retry_.load(std::memory_order_acquire))) {
      // A physical completion or new request wakes us. Keep background
      // work queued without delaying that completion or polling for it.
      return;
    } else if (const auto pending = continuation_state_.fetch_and(
                   static_cast<std::uint8_t>(~(kContinuationPending | kOutputRetryPending)),
                   std::memory_order_acq_rel);
               (pending & kContinuationEnabled) != 0U &&
               (pending & (kContinuationPending | kOutputRetryPending)) != 0U) {
      continuation_work = true;
    } else {
      return;
    }
    active_stop_ = ordered_work ? ordered_work->stop : std::stop_source{};
    active_outcome_ = ActiveOutcome::Running;
    active_discrete_ = ordered_work && ordered_work->kind == WorkKind::Discrete;
    active_preserves_input_ =
        (ordered_work && (ordered_work->kind == WorkKind::OrderedDrain ||
                          ordered_work->kind == WorkKind::TerminalBarrier)) ||
        (continuation_work &&
         continuation_cancellation_ == ContinuationCancellation::PreserveOrderedInput);
    active_yields_to_workspace_ =
        continuation_work &&
        continuation_cancellation_ == ContinuationCancellation::YieldToWorkspace;
    operation_stop = active_stop_.get_token();
  }
  Observe(ActivityStage::WorkSelected,
          ordered_work ? 1U : (latest_work ? 2U : (continuation_work ? 3U : 0U)));
  const auto stopped = [&] {
    return worker_stop.stop_requested() || operation_stop.stop_requested();
  };
  // The return value distinguishes skipped work from a successful operation
  // that has no notification. Only the former may deliver cancellation.
  const auto dispatch = [&](Work& work, const std::optional<int> device = {}) {
    if (stopped())
      return false;
    auto* runtime = RuntimeForWork(worker_stop, operation_stop, device);
    if (!runtime || stopped())
      return false;
    if (continuation_work && continuation_dispatched_) {
      continuation_dispatched_();
      if (stopped())
        return false;
    }
    notification = work(*runtime, operation_stop);
    return true;
  };
  if (!ordered_work) {
    dispatch(latest_work ? *latest_work : continuation_);
  } else if (stopped()) {
    notification = std::move(ordered_work->cancellation);
  } else {
    const bool device_switch = ordered_work->requested_device && runtime_ &&
                               runtime_->device() != *ordered_work->requested_device;
    if (ordered_work->reconstruct || device_switch) {
      const auto& retained = ordered_work->retained_receiver;
      std::optional<StagedReplacement> replacement;
      try {
        if (retained && retired_devices_.size() >= retained->maximum_retired)
          throw std::length_error(retained->busy_message);
        if (device_switch || retained)
          retired_devices_.reserve(retired_devices_.size() + 1);
        replacement.emplace(*this, device_switch, retained.has_value());
        const bool dispatched = dispatch(ordered_work->run, ordered_work->requested_device);
        bool completed;
        if (device_switch) {
          std::scoped_lock lock(mutex_);
          completed = active_outcome_ == ActiveOutcome::Completed;
        } else {
          completed = dispatched && TryCompleteActiveWork();
        }
        const bool promote = completed && replacement_ &&
                             (device_switch || replacement_->OutputFacts().revision != 0U);
        if (!completed && (!device_switch || !notification))
          notification = std::move(ordered_work->cancellation);
        Observe(ActivityStage::StagedCompletionLatched, completed ? 1U : 0U);
        if (auto failure = replacement->Finish(promote)) {
          if (promote && (device_switch || retained))
            Failed(failure);
          else
            ReportFailure(failure);
          return;
        }
      } catch (...) {
        auto failure = std::current_exception();
        notification = {};
        auto custody = Runtime::UnsafeConstruction(failure);
        if (custody) {
          failure = custody->failure();
          if (device_switch && custody->deferred())
            custody->SetRetirementSink(retirement_sink_);
          std::scoped_lock lock(mutex_);
          PlaceCustodyLocked(std::move(*custody), device_switch, true);
        }
        const auto retirement =
            replacement ? replacement->Finish(false) : RetireOwned({}, false, retained.has_value());
        if (ordered_work->refused && !custody && !retirement &&
            !frameworks::gpu::is_image_execution_failure(failure) &&
            !frameworks::gpu::find_image_failure<frameworks::gpu::CudaContextFailure>(failure))
          notification = ordered_work->refused(failure);
        if (!notification) {
          ReportFailure(combine_image_failures(failure, retirement));
          return;
        }
      }
    } else if (!dispatch(ordered_work->kind == WorkKind::OrderedDrain ? ordered_drain_
                                                                      : ordered_work->run,
                         ordered_work->requested_device)) {
      notification = std::move(ordered_work->cancellation);
    }
  }
  Observe(ActivityStage::WorkCompleted);
  bool wake_again = false;
  {
    std::scoped_lock lock(mutex_);
    if (ordered_work && ordered_work->kind == WorkKind::TerminalBarrier) {
      terminal_barrier_active_ = false;
      if (continuation_ && !stopping_ && !unloading_)
        continuation_state_.store(kContinuationEnabled, std::memory_order_release);
    }
    ClearActiveLocked();
    wake_again = !ordered_.empty() || latest_.has_value() ||
                 (continuation_state_.load(std::memory_order_acquire) &
                  (kContinuationPending | kOutputRetryPending)) != 0U;
  }
  NotifyReaders();
  Observe(ActivityStage::CycleFinalized, wake_again ? 1U : 0U);
  if (notification) {
    Observe(ActivityStage::NotificationStarted);
    notification();
    Observe(ActivityStage::NotificationCompleted);
  }
  if (wake_again) {
    Observe(ActivityStage::RewakeStarted);
    worker_.Wake();
    Observe(ActivityStage::RewakeCompleted);
  }
  Observe(ActivityStage::CycleExited);
}

void VisualRuntimeOwner::Failed(const std::exception_ptr failure) noexcept {
  SetOutputRetry(false);
  auto construction_custody = Runtime::UnsafeConstruction(failure);
  auto reported = construction_custody ? construction_custody->failure() : failure;
  std::unique_ptr<Runtime> retired;
  {
    std::scoped_lock lock(mutex_);
    retired = std::move(runtime_);
    if (construction_custody)
      PlaceCustodyLocked(std::move(*construction_custody), false, true);
    runtime_retirement_blocked_ = true;
  }
  reported = combine_image_failures(reported, RetireOwned(std::move(retired)));
  ReportFailure(reported);
}

void VisualRuntimeOwner::ReportFailure(std::exception_ptr failure) noexcept {
  SetOutputRetry(false);
  {
    std::scoped_lock lock(mutex_);
    ClearQueuedWorkLocked();
    ClearActiveLocked();
    runtime_retirement_blocked_ = RetirementBlocksAdmission();
    if (continuation_ && !runtime_retirement_blocked_ && !unloading_)
      continuation_state_.store(kContinuationEnabled, std::memory_order_release);
  }
  NotifyReaders();
  if (!failures_)
    return;
  try {
    failures_(failure);
  } catch (...) {
    failures_ = {};
  }
}

bool VisualRuntimeOwner::RetirementBlocksAdmission() const noexcept {
  return stopping_ || blocked_devices_ != 0 || retained_.index() != 0U ||
         execution_policy_.has_value();
}

void VisualRuntimeOwner::PlaceCustodyLocked(Runtime::UnsafeCustody custody, const bool independent,
                                            const bool failed) noexcept {
  if (independent) {
    // Staging reserved this slot before moving the incumbent. Healthy deferred
    // readers may outlive promotion without preventing new admissions.
    const bool blocked = failed || !custody.deferred();
    retired_devices_.push_back({std::move(custody), blocked});
    if (blocked)
      ++blocked_devices_;
  } else {
    retained_.emplace<Runtime::UnsafeCustody>(std::move(custody));
  }
}

void VisualRuntimeOwner::ReopenAfterRetirementLocked() noexcept {
  runtime_retirement_blocked_ = RetirementBlocksAdmission();
  if (continuation_ && AdmissionOpenLocked())
    continuation_state_.fetch_or(kContinuationEnabled, std::memory_order_release);
}

void VisualRuntimeOwner::RestorePolicy() {
  if (execution_policy_) {
    execution_policy_->Restore();
    execution_policy_.reset();
  }
}

std::exception_ptr VisualRuntimeOwner::RetireOwned(std::unique_ptr<Runtime> retired,
                                                   bool independent_retirement,
                                                   bool preserve_workspace) noexcept {
  Observe(ActivityStage::RetirementStarted);
  std::function<void()> workspace_ready;
  if (!preserve_workspace) {
    std::scoped_lock lock(mutex_);
    if (workspace_request_)
      workspace_ready = std::move(workspace_request_->ready);
    workspace_request_.reset();
    workspace_pending_.store(false, std::memory_order_release);
    workspace_retry_.store(false, std::memory_order_release);
  }
  std::exception_ptr failure;
  bool safe = true;
  if (retired) {
    auto retirement = retired->Retire();
    failure = retirement.failure;
    safe = retirement.safe_to_destroy;
    if (completion_runtime_ == retired.get()) {
      // Retire establishes physical settlement or terminal custody first.
      // Only then may the deferred candidate abandon its reservation.
      completion_ = {};
      publication_ = {};
      publishing_ = {};
      completion_runtime_ = nullptr;
      if (!safe && retirement.custody.deferred()) {
        const auto finished = retirement.custody.FinishRetirement();
        failure = combine_image_failures(failure, finished.failure);
        safe = finished.completion_reached;
      }
    }
    if (!safe) {
      if (retirement.custody.deferred())
        retirement.custody.SetRetirementSink(retirement_sink_);
      std::scoped_lock lock(mutex_);
      PlaceCustodyLocked(std::move(retirement.custody), independent_retirement,
                         static_cast<bool>(failure));
    }
    retired.reset();
  }
  try {
    RestorePolicy();
  } catch (...) {
    failure = combine_image_failures(failure, std::current_exception());
  }
  {
    std::scoped_lock lock(mutex_);
    runtime_retirement_blocked_ = RetirementBlocksAdmission();
  }
  Observe(ActivityStage::RetirementCompleted, safe ? 1U : 0U);
  if (workspace_ready) {
    try {
      workspace_ready();
    } catch (...) {
    }
  }
  return failure;
}

std::exception_ptr VisualRuntimeOwner::FinishDeferredRetirement(bool* failed_device) noexcept {
  if (failed_device)
    *failed_device = false;
  if (!retirement_ready_.exchange(false, std::memory_order_acq_rel))
    return {};
  std::exception_ptr device_failure;
  std::erase_if(retired_devices_, [&](RetiredDevice& device) {
    if (!device.custody.deferred())
      return false;
    const auto result = device.custody.FinishRetirement();
    if (!result.completion_reached && device.custody.deferred())
      return false;
    std::scoped_lock lock(mutex_);
    if (!device.failure_reported) {
      device_failure = combine_image_failures(device_failure, result.failure);
      if (!result.completion_reached) {
        device.failure_reported = true;
        ++blocked_devices_;
        runtime_retirement_blocked_ = true;
      }
    } else if (result.completion_reached) {
      --blocked_devices_;
      ReopenAfterRetirementLocked();
    } else {
      // An already reported operation error can be followed by unsafe physical release.
      device_failure = combine_image_failures(device_failure, result.failure);
    }
    return result.completion_reached;
  });
  if (failed_device)
    *failed_device = static_cast<bool>(device_failure);
  Runtime::UnsafeCustody custody;
  {
    std::scoped_lock lock(mutex_);
    auto* retained = std::get_if<Runtime::UnsafeCustody>(&retained_);
    if (!retained || !retained->deferred())
      return device_failure;
    custody = std::move(*retained);
  }
  const auto settled = custody.FinishRetirement();
  {
    std::scoped_lock lock(mutex_);
    if (settled.completion_reached) {
      retained_.emplace<std::monostate>();
      ReopenAfterRetirementLocked();
    } else {
      retained_.emplace<Runtime::UnsafeCustody>(std::move(custody));
    }
  }
  return combine_image_failures(device_failure, settled.failure);
}

VisualRuntimeOwner::StagedReplacement::StagedReplacement(VisualRuntimeOwner& owner,
                                                         bool device_switch, bool retained_receiver)
    : owner_(&owner), device_switch_(device_switch), retained_receiver_(retained_receiver) {
  if (owner.replacement_active_)
    throw std::logic_error("visual runtime replacement is already active");
  owner.SetOutputRetry(false);
  owner.replacement_active_ = true;
}

VisualRuntimeOwner::StagedReplacement::~StagedReplacement() {
  if (owner_) {
    auto* owner = owner_;
    if (auto failure = Finish(false))
      owner->ReportFailure(failure);
  }
}

std::exception_ptr VisualRuntimeOwner::StagedReplacement::Finish(bool promote) noexcept {
  if (!owner_)
    return {};
  return std::exchange(owner_, nullptr)
      ->FinishRuntimeReplacement(promote, device_switch_ || (promote && retained_receiver_),
                                 !promote && retained_receiver_);
}

std::exception_ptr VisualRuntimeOwner::FinishRuntimeReplacement(bool promote,
                                                                bool independent_retirement,
                                                                bool preserve_workspace) noexcept {
  SetOutputRetry(false);
  std::unique_ptr<Runtime> retired;
  {
    std::scoped_lock lock(mutex_);
    if (promote) {
      retired = std::move(runtime_);
      runtime_ = std::move(replacement_);
    } else {
      retired = std::move(replacement_);
    }
    replacement_active_ = false;
  }
  return RetireOwned(std::move(retired), independent_retirement, preserve_workspace);
}

void VisualRuntimeOwner::RetireRuntime() {
  std::unique_ptr<Runtime> retired;
  std::unique_ptr<Runtime> replacement;
  {
    std::scoped_lock lock(mutex_);
    retired = std::move(runtime_);
    replacement = std::move(replacement_);
    replacement_active_ = false;
    runtime_retirement_blocked_ = true;
  }
  std::exception_ptr failure;
  if (replacement)
    failure = RetireOwned(std::move(replacement));
  failure = combine_image_failures(failure, RetireOwned(std::move(retired)));
  if (failure)
    std::rethrow_exception(failure);
}
}  // namespace mmltk::controller::detail
