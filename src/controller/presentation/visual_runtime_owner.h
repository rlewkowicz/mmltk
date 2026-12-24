#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>
#include "src/frameworks/gpu/runtime/system_image_runtime.h"
#include "src/frameworks/gpu/runtime/product_revision_sequence.h"
#include "src/frameworks/gpu/runtime/system_image_worker.h"
#include "src/common/system/execution_policy.h"
#include "src/controller/presentation/visual_runtime.h"
#include "src/controller/presentation/visual_system_types.h"
namespace mmltk::controller::detail {
class VisualRuntimeOwner final {
public:
 enum class ActivityStage : std::uint8_t {
  CycleEntered = 1U,
  WorkSelected,
  WorkCompleted,
  CycleFinalized,
  NotificationStarted,
  NotificationCompleted,
  RewakeStarted,
  RewakeCompleted,
  CycleExited,
  BorrowLocked,
  StopRequested,
  JoinStarted,
  JoinCompleted,
  RetirementStarted,
  RetirementCompleted,
  StagedCompletionLatched,
 };
 using Runtime = mmltk::frameworks::gpu::SystemImageRuntime;
 using RuntimeFactory = VisualRuntimeFactory;
 using DeviceRuntimeFactory = std::move_only_function<std::unique_ptr<Runtime>(int, std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>)>;
 using Notification = std::move_only_function<void()>;
 using DispatchObservation = std::move_only_function<void() noexcept>;
 using Work = std::move_only_function<Notification(Runtime&, std::stop_token)>;
 // On promotion, old receiver products can remain independently borrowed.
 // On refusal, the incumbent keeps its pending workspace requests.
 struct RetainedReceiver final {
  std::size_t maximum_retired;
  std::string busy_message;
 };
 // A staged receiver may classify a safely retired preparation refusal. Empty
 // notification leaves the ordinary failure path in control.
 using StagedRefusal = std::move_only_function<Notification(std::exception_ptr)>;
 using FailureSink = std::function<void(std::exception_ptr)>;
 using ActivityObservation = std::move_only_function<void(ActivityStage, std::uint64_t) const noexcept>;
 // Claim the active operation's terminal boundary before committing producer
 // state. A winning stop rejects completion; a winning completion makes later
 // stops inert for this operation. Reconstruction also claims it on return.
 [[nodiscard]] bool TryCompleteActiveWork() noexcept;
 VisualRuntimeOwner(RuntimeFactory, FailureSink, ActivityObservation = {});
 VisualRuntimeOwner(int initial_device, DeviceRuntimeFactory, FailureSink, ActivityObservation = {});
 ~VisualRuntimeOwner();
 VisualRuntimeOwner(const VisualRuntimeOwner&) = delete;
 VisualRuntimeOwner& operator=(const VisualRuntimeOwner&) = delete;
 // One unfinished discrete operation at a time. After completion is claimed,
 // its successor may queue while the owner finishes the current operation.
 // A requested device stages a replacement only when the current GPU differs.
 // A device switch requires an explicit completion claim, even before its first frame arrives.
 [[nodiscard]] bool SubmitDiscrete(
  Work, Notification cancellation = {}, bool reconstruct = false, std::optional<int> requested_device = {}, std::optional<RetainedReceiver> retained_receiver = {}, StagedRefusal = {});
 [[nodiscard]] bool SubmitOrdered(Work);
 void RegisterOrderedDrain(Work);
 [[nodiscard]] bool NotifyOrderedDrain();
 [[nodiscard]] bool SubmitTerminalBarrier(Work);
 bool SubmitLatest(Work);
 enum class ContinuationCancellation : std::uint8_t { Cancel, PreserveOrderedInput, YieldToWorkspace };
 void RegisterContinuation(Work, DispatchObservation = {}, bool wake_on_output_available = false, ContinuationCancellation = ContinuationCancellation::Cancel);
 [[nodiscard]] bool NotifyContinuation() noexcept;
 void NotifyContinuationAt(std::chrono::steady_clock::time_point) noexcept;
 // Arm before testing output writability; disarm clears only availability retries.
 void SetOutputRetry(bool armed) noexcept;
 [[nodiscard]] Runtime::OutputCandidate TryAcquireOutput(Runtime&, Runtime::CompletedOutput&, mmltk::frameworks::gpu::ImagePlanePreservation = mmltk::frameworks::gpu::ImagePlanePreservation::All);
 // Retain the submitted operation and its candidate until owner-thread GPU
 // settlement. Success and execution failure both notify; later GPU work
 // waits for owner-thread failure handling or completion. Input admission
 // and independent system execution remain live.
 void DeferCompletion(Runtime&, Notification);
 using Publication = std::move_only_function<Notification(Runtime::OutputCandidate&)>;
 void DeferPublication(Runtime&, Runtime::OutputCandidate, Publication);
 bool RequestActiveStop() noexcept;
 // Cancel queued/active work, release domain products on the worker, and
 // retire the runtime without stopping the reusable worker. The returned
 // notification runs after retirement; external reads retain exact custody.
 void Unload(std::move_only_function<Notification()> release);
 void RequestStop() noexcept;
 void StopAndWait() noexcept;
 // After StopAndWait and release of domain-owned products, finish healthy
 // retirement that no longer has a worker. External readers never block.
 void FinishStoppedRetirement() noexcept;
 // On the owner worker, or after it has stopped, finish notified retirement
 // after domain products release. The caller owns failure publication.
 [[nodiscard]] std::exception_ptr FinishDeferredRetirement(bool* device_failure = nullptr) noexcept;
 [[nodiscard]] bool stopped() const noexcept;
 [[nodiscard]] bool busy() const noexcept;
 [[nodiscard]] bool HasRuntime() const noexcept;
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView Borrow() const;
 // Select a retained product for both raw reads and workspace preparation.
 // Selection changes no pixels and leaves an active candidate independent.
 void SelectOutput(const Runtime::CompletedOutput&);
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const;
 [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const;
 void RequestWorkspace(VisualWorkspaceRequest);

private:
 struct ScheduledWork final {
  Work run;
  Notification cancellation;
  DispatchObservation dispatched;
  std::stop_source stop;
  std::optional<RetainedReceiver> retained_receiver{};
  StagedRefusal refused{};
  bool ordered_drain = false;
  bool discrete = false;
  bool terminal_barrier = false;
  bool reconstruct = false;
  std::optional<int> requested_device{};
 };
 using RetainedRuntime = std::variant<std::monostate, Runtime::UnsafeCustody>;
 class StagedReplacement final {
 public:
  StagedReplacement(VisualRuntimeOwner&, bool device_switch, bool retained_receiver);
  ~StagedReplacement();
  StagedReplacement(const StagedReplacement&) = delete;
  StagedReplacement& operator=(const StagedReplacement&) = delete;
  [[nodiscard]] std::exception_ptr Finish(bool promote) noexcept;

 private:
  VisualRuntimeOwner* owner_;
  const bool device_switch_;
  const bool retained_receiver_;
 };
 void Run(std::stop_token);
 void Failed(std::exception_ptr) noexcept;
 void ReportFailure(std::exception_ptr) noexcept;
 [[nodiscard]] std::exception_ptr FinishRuntimeReplacement(bool, bool, bool) noexcept;
 [[nodiscard]] std::exception_ptr RetireOwned(std::unique_ptr<Runtime>, bool independent_retirement = false, bool preserve_workspace = false) noexcept;
 void ServiceWorkspace();
 void RestorePolicy();
 [[nodiscard]] bool RetirementBlocksAdmission() const noexcept;
 void NotifyReaders() const;
 void RetireRuntime();
 void FlushLatest();
 void Observe(ActivityStage, std::uint64_t value = 0U) const noexcept;
 [[nodiscard]] Runtime* RuntimeForWork(std::stop_token worker_stop, std::stop_token operation_stop, std::optional<int> requested_device = {});
 struct OutputWake;
 std::shared_ptr<OutputWake> output_wake_;
 std::shared_ptr<const std::function<void()>> retirement_sink_;
 std::atomic_bool retirement_ready_{false};
 std::atomic_bool output_notifications_{false};
 Notification completion_;
 Publication publication_;
 Runtime::OutputCandidate publishing_;
 std::move_only_function<Notification()> unload_;
 bool unloading_ = false;
 Runtime* completion_runtime_ = nullptr;
 std::atomic_bool completion_ready_{false};
 const int initial_device_;
 DeviceRuntimeFactory factory_;
 FailureSink failures_;
 ActivityObservation activity_;
 mutable std::mutex mutex_;
 std::deque<ScheduledWork> ordered_;
 std::optional<Work> latest_;
 Work ordered_drain_;
 std::stop_source drain_stop_{std::nostopstate};
 bool drain_queued_ = false;
 Work continuation_;
 DispatchObservation continuation_dispatched_;
 ContinuationCancellation continuation_cancellation_ = ContinuationCancellation::Cancel;
 static constexpr std::uint8_t kContinuationEnabled = 1U;
 static constexpr std::uint8_t kContinuationPending = 2U;
 static constexpr std::uint8_t kOutputRetryPending = 4U;
 std::atomic<std::uint8_t> continuation_state_{0U};
 std::optional<std::chrono::steady_clock::time_point> continuation_deadline_;
 std::optional<VisualWorkspaceRequest> workspace_request_;
 std::atomic_bool workspace_pending_{false};
 std::atomic_bool workspace_retry_{false};
 std::unique_ptr<Runtime> runtime_;
 std::unique_ptr<Runtime> replacement_;
 bool replacement_active_ = false;
 const std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence> product_revision_sequence_{std::make_shared<mmltk::frameworks::gpu::ImageProductRevisionSequence>()};
 std::optional<mmltk::common::system::ScopedExecutionPolicy> execution_policy_;
 RetainedRuntime retained_;
 // Healthy old-device products may remain borrowed while the new capture runs.
 struct RetiredDevice final {
  Runtime::UnsafeCustody custody;
  bool failure_reported{};
 };
 std::vector<RetiredDevice> retired_devices_;
 std::size_t blocked_devices_{};
 std::stop_source active_stop_{std::nostopstate};
 enum class ActiveOutcome : std::uint8_t { Running, Cancelled, Completed };
 ActiveOutcome active_outcome_ = ActiveOutcome::Running;
 bool discrete_queued_ = false;
 bool active_discrete_ = false;
 bool active_preserves_input_ = false;
 bool active_yields_to_workspace_ = false;
 bool terminal_barrier_active_ = false;
 bool runtime_retirement_blocked_ = false;
 bool stopping_ = false;
 mmltk::frameworks::gpu::SystemImageWorker worker_;
};
}  // namespace mmltk::controller::detail
namespace mmltk::controller {
[[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView borrow_matching_visual_product(const VisualFrame&, const detail::VisualRuntimeOwner&);
}  // namespace mmltk::controller
