#pragma once
#include "analysis_frame.h"
#include "backend/media/live/gpu/live_device_types.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/media/live/live_display_settings.h"
#include "backend/media/capture/capture_types.h"
#include "live_analysis_providers.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <exception>
#include <mutex>
#include <thread>
#include <stop_token>
#include <memory>
#include <string>
#include <span>
#include <inplace_vector>
#include <vector>

namespace mmltk::backend::media::live {
struct LiveDataPlaneConfig;
class LivePerformanceTracker;
class LiveGpuPipeline;

/// Owns model installation and asynchronous analysis with one decision stage overlapping the next
/// inference.
class LiveAnalyzerWorker final {
public:
  /// Borrow session configuration and optional performance tracking, storing the device and change
  /// notification for worker use.
  LiveAnalyzerWorker(const LiveDataPlaneConfig&, std::function<void()> changed,
                     gpu::CudaDeviceOwner, LivePerformanceTracker* performance = nullptr);
  /// Cancel outstanding work and join the worker before releasing analyzer state.
  ~LiveAnalyzerWorker();
  /// Supersede model requests and start preparation only with the same healthy session release
  /// tracker.
  void replace(LiveAnalysisProviders, std::shared_ptr<LiveCudaReleaseStatus>);
  /// Fail and withdraw only the matching ready generation, returning false for stale requests.
  bool reject(std::uint64_t generation, std::string error);
  /// Publish a changed error for the current generation without removing its providers.
  void refuse(std::uint64_t, std::string);
  /// Require an immutable policy and request reevaluation when it or the selected view changes.
  void configure_policy(std::shared_ptr<const LivePolicyRead>, LiveViewRequest = {});
  /// Apply enablement, display and following changes, invalidating incompatible playback and model
  /// work.
  void configure(bool enabled, LiveDisplaySettings, bool following = true);
  /// Discard queued sources, dispatch facts and completed frames while retaining installed models.
  void reset_input();
  /// Validate routes and express crops within the supplied bounding rectangle in local pixel
  /// coordinates.
  void configure_regions(std::span<const VisualRegion>, VisualRegion bounds,
                         std::span<const LiveCropRoute> routes = {});
  /// Advance source freshness even if rate limits or unavailable destinations prevent frame
  /// publication.
  void arrived(capture::SourceArrival);
  /// Deliver an armed GPU read even during withdrawal or keep the newest eligible input for host
  /// admission.
  void offer(DeviceFrameLease);
  /// Request worker, installation and admission cancellation without joining.
  void cancel();
  /// Cancel and join, reset source progress and retire result pools outside the analyzer lock.
  void stop();
  /// Snapshot visible model state with shared progress and identify the generation only when ready.
  [[nodiscard]] LiveModelState state() const;
  /// Return compatible paced or latest decisions with current display settings, or empty while
  /// waiting for fresh results.
  [[nodiscard]] LiveAnalyzedInput latest_completed() const;
  /// Check freshness, final decisions and active settings, optionally marking the generation paired
  /// to suppress raw fallback.
  [[nodiscard]] bool display(const LiveAnalyzedInput&, bool publish = false);

private:
  struct ResultStorage;
  struct DecisionQueue;

  /// Coordinates one producer checkout with the analyzer awaiting its result.
  struct Publication {
    /// Borrows the armed pipeline until checkout or withdrawal.
    LiveGpuPipeline* subscriber{};
    /// Retains the frame checked out for direct delivery.
    DeviceFrameLease input;
    /// Propagates a source delivery exception back to the waiting worker.
    std::exception_ptr error;
    /// Records the producer handoff start in steady-clock nanoseconds.
    std::uint64_t start{};
    /// Signals that the checked-out source was delivered or failed.
    bool delivered{};
  };

  /// Tracks an armed publication and its physical handoff across cancellation.
  Publication publication_;

  /// Drain completed forwards, evaluate policy and playback and return failures to the provider
  /// worker.
  void evaluate_decisions(DecisionQueue&, std::stop_token, std::stop_token,
                          const std::shared_ptr<LiveCudaReleaseStatus>&);
  /// Install and route providers, submit crop work and settle every retained stream before
  /// retirement.
  void run(std::stop_token, const std::shared_ptr<LiveCudaReleaseStatus>&);
  /// Borrows immutable session limits and capture placement throughout worker lifetime.
  const LiveDataPlaneConfig& config_;
  /// Notifies the session when analyzer state or available presentation changes.
  std::function<void()> changed_;
  /// Carries device selection and physical failure reporting into execution.
  gpu::CudaDeviceOwner device_;
  /// Optionally borrows session counters for submissions, drops and detector timing.
  LivePerformanceTracker* performance_;
  /// Protects requests, frame handoffs and published model state.
  mutable std::mutex mutex_;
  /// Wakes the provider and decision stages on input, configuration, progress or withdrawal.
  std::condition_variable_any work_;
  /// Cancels outdated provider construction separately from frame admission.
  std::stop_source installation_;
  /// Interrupts pending admissions and stop-aware collector credit waits.
  std::stop_source admission_;
  /// Withdraw unclaimed subscriptions and cancel waits under lock while honoring any checked-out
  /// physical read.
  void StopAdmission();
  /// Advance the generation and clear stale playback, completed frames and pairing under the
  /// analyzer lock.
  void InvalidateAdmission();
  /// Expose current progress under lock only for an enabled ready model with a running worker.
  void InstallProgress(std::stop_token);
  /// Clear progress, queued work and displayed results under lock after model failure.
  void ClearFailedModel();
  /// Require any installed decisions to match the active policy, view and tracking request.
  [[nodiscard]] bool CompatibleDecisions(const LiveAnalyzedInput&) const;
  /// Invalidate paced history under lock by advancing its epoch and dropping the selected frame.
  void ResetPlayback();
  /// Indicates whether presentation follows incoming frames.
  bool following_ = true;
  /// Suppresses stale results until new analysis replaces withdrawn paced playback.
  bool awaiting_analysis_{};
  /// Invalidates decision history independently of model installation.
  std::uint64_t playback_epoch_{};
  /// Distinguishes admissions across replacements, input resets and enablement changes.
  std::uint64_t generation_{1};
  /// Rejects prepared renderings built under obsolete display choices.
  std::uint64_t display_revision_{};
  /// Stores the active presentation and tracking parameters.
  LiveDisplaySettings display_{};
  /// Selects the decision view used when evaluating or reusing a completed frame.
  LiveViewRequest view_{};
  /// Shares the current immutable policy including inherited confidence.
  std::shared_ptr<const LivePolicyRead> policy_ = std::make_shared<LivePolicyRead>();
  /// Requests another decision pass over the retained completion.
  bool revisit_{};
  /// Controls model admission and whether session state exposes installed providers.
  bool enabled_ = true;
  /// Queues replacement of the resident model configuration.
  bool replace_{};
  /// Requests crop routing changes without necessarily replacing model weights.
  bool rebind_{};
  /// Requests renewed checks of installed providers after analysis resumes.
  bool revalidate_{};
  /// Suppresses unpaired raw frames once analyzed output has been published.
  bool paired_{};
  /// Permits joining a completed worker outside the replacement lock.
  bool worker_finished_{};
  /// Shares the session's physical failure status across model and decision resources.
  std::shared_ptr<LiveCudaReleaseStatus> release_;
  /// Retains bounded storage pools between admissions until shutdown.
  std::unique_ptr<ResultStorage> results_;
  /// Holds the latest model factory requests indexed by slot.
  LiveAnalysisProviders providers_{};
  /// Shares crop assignments across configuration and execution threads.
  std::shared_ptr<const std::vector<LiveCropRoute>> routes_;
  /// Keeps the newest eligible source available when enabling or replacing a model.
  DeviceFrameLease latest_;
  /// Holds one replaceable input awaiting provider admission.
  DeviceFrameLease pending_;
  /// Shares source freshness and installed generation with display consumers.
  std::shared_ptr<LiveSourceProgress> progress_ = std::make_shared<LiveSourceProgress>();
  /// Stores crop rectangles relative to the sampled frame within the analysis limit.
  std::inplace_vector<ml::runtime::AnalysisRegion, ml::runtime::kMaximumAnalysisRegions> regions_;
  /// Retains the latest completed input for display or policy reevaluation.
  LiveAnalyzedInput completed_;
  /// Holds the delayed selection offered ahead of the latest unpaced result.
  LiveAnalyzedInput playback_;
  /// Tracks model phases, slot capabilities, dispatch outcomes and errors.
  LiveModelState state_;
  /// Runs provider installation and inference and owns the subordinate decision thread.
  std::jthread worker_;
};
}  // namespace mmltk::backend::media::live
