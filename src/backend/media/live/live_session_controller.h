#pragma once
#include "decision/live_detection_completion.h"
#include "ingress/live_capture.h"
#include "live_decision.h"
#include "analysis/live_analysis_providers.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <stop_token>
#include <utility>
#include <vector>
#include "common/math/checked_arithmetic.h"
#include "frameworks/gpu/cuda/resource_owner_command_authority.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "live_types.h"
#include "overlay/manual_overlay_document.h"
#include "backend/media/capture/capture_session.h"
#include "backend/media/capture/capture_types.h"
#include "backend/media/capture/live_video_source.h"
#include "backend/media/capture/status.h"

namespace mmltk::backend::media::live {
class LiveSampleCollector;
struct LivePolicyRead;
struct LiveAssistPreview;

/// Supply physical capture, processing capacity and observer configuration for one Live owner.
struct LiveDataPlaneConfig final {
  /// Choose the source family before resolving capacity and device placement.
  LiveSource source = LiveSource::Screen;
  /// Bound receiver dimensions in pixels, defaulting only video devices to capture dimensions.
  VisualExtent output_capacity{};
  /// Provide a positive initial crop extent in oriented source pixels.
  VisualExtent preferred_crop = kDefaultLiveCrop;
  /// Retain requested crop positions and routes up to the analysis region limit.
  std::vector<LiveCropPlacement> crop_placements{};
  /// Supply the session bus address used for desktop capture.
  std::string screen_bus_address;
  /// Select the capture device, transport, execution placement and admission requirements.
  mmltk::backend::media::capture::CaptureConfig capture{};
  /// Reserve a decision CPU at admission and exclude its siblings from other Live work when another
  /// core is available.
  int decision_cpu = -1;
  /// Require a valid resource-owner worker capability to run device operations.
  mmltk::frameworks::gpu::ResourceOwnerWorkerCapability resource_worker{};
  /// Provide CUDA device selection operations, defaulting to the runtime API.
  mmltk::frameworks::gpu::CudaDeviceApi device_api =
      mmltk::frameworks::gpu::cuda_runtime_device_api();
  /// Share a nonnull policy compiler across the session and retained selections.
  std::shared_ptr<LivePolicyCompiler> policies = std::make_shared<LivePolicyCompiler>();
  /// Reserve a positive base ingress slot count before adding downstream retention.
  std::uint32_t ingress_slots = 3U;
  /// Retain a positive number of ordinary source frames for history and readback.
  std::uint32_t raw_history_slots = 3U;
  /// Reserve a positive base count of analysis result slots.
  std::uint32_t analysis_slots = 2U;
  /// Budget optional image playback including retained assistance in bytes, initially 512 MiB.
  std::size_t playback_bytes = 512ULL
                               << 20;  // Optional image history, including retained assistance.
  /// Allow additional result slots for semantic products held by receivers.
  std::uint32_t retained_analysis_slots = 0U;
  /// Reserve a positive number of compositor slots for published output and readers.
  std::uint32_t composite_slots = 3U;
  /// Reserve a positive number of slots for manual overlay rendering.
  std::uint32_t manual_overlay_slots = 2U;
  /// Limit each manual overlay to a positive number of drawable instances.
  std::uint32_t maximum_manual_instances = 256U;
  /// Bound per-slot staging for masks, geometry and brush uploads.
  LiveManualOverlayUploadLimits manual_overlay_uploads{};
  /// Share the optional training collector that coordinates admission with analysis.
  std::shared_ptr<LiveSampleCollector> samples;
  /// Receive each completed detection before display coalescing with independently retainable
  /// source, candidate and decision products.
  LiveDetectionCallback detection_completed;
  /// Pass this borrowed context to history notifications throughout the run.
  void* history_reader{};
  /// Notify the history consumer of nonpreview frame insertion with its exact geometry identity.
  void (*history_inserted)(void*, LiveFrameId, LiveGeometryIdentity) noexcept {};

  /// Sum analysis, compositor and retained result slots with checked conversion to the platform
  /// size type.
  [[nodiscard]] std::size_t result_slot_count() const {
    const auto total = std::uint64_t{analysis_slots} + composite_slots + retained_analysis_slots;
    return common::math::checked_cast<std::size_t>(total, "Live result slot capacity overflow");
  }
};

/// Register a borrowed wakeup callback for output and session changes.
struct LiveRevisionListener final {
  /// Keep this receiver alive until revision delivery has ceased.
  void* context = nullptr;
  /// Wake the receiver without throwing so it can read the latest state.
  void (*notify)(void*) noexcept = nullptr;

  /// Require both receiver and wakeup function to be present.
  [[nodiscard]] bool valid() const noexcept { return context != nullptr && notify != nullptr; }

  /// Invoke a configured wakeup and silently skip incomplete listeners.
  void operator()() const noexcept {
    if (valid())
      notify(context);
  }
};

/// Preserve the capture terminal, first processing failure and physical cleanup status
/// independently.
class LivePhysicalTerminal final {
public:
  /// Share the capture stop record and retain processing and cleanup outcomes by value.
  LivePhysicalTerminal(
      std::shared_ptr<const mmltk::backend::media::capture::CaptureStopTerminal> capture,
      mmltk::backend::media::capture::Status status,
      mmltk::backend::media::capture::Status cleanup = {}) noexcept
      : capture_(std::move(capture)), status_(std::move(status)), cleanup_(std::move(cleanup)) {}

  /// Require a capture stop record with a valid session identity.
  [[nodiscard]] bool valid() const noexcept {
    return capture_ != nullptr && capture_->identity.valid();
  }

  /// Borrow the status of transfer and CUDA retirement independently of operation success.
  [[nodiscard]] const capture::Status& cleanup_status() const noexcept { return cleanup_; }

  /// Require valid capture identity and successful processing and cleanup statuses.
  [[nodiscard]] bool fully_settled() const noexcept {
    return valid() && status_.ok() && cleanup_.ok();
  }

  /// Borrow the underlying capture stop record after checking validity.
  [[nodiscard]] const mmltk::backend::media::capture::CaptureStopTerminal& capture_terminal()
      const noexcept {
    return *capture_;
  }

  /// Borrow the recorded operational outcome for this admitted run.
  [[nodiscard]] const mmltk::backend::media::capture::Status& status() const noexcept {
    return status_;
  }

private:
  /// Keep the physical capture stop facts alive for terminal readers.
  const std::shared_ptr<const mmltk::backend::media::capture::CaptureStopTerminal> capture_;
  /// Preserve the run's first reported processing outcome through teardown.
  const mmltk::backend::media::capture::Status status_;
  /// Keep physical release errors separate from the original operational status.
  const mmltk::backend::media::capture::Status cleanup_;
};

/// Receive asynchronous terminal notification only after capture custody, with earlier failures
/// returned by start.
struct LiveAdmittedRunTerminalListener final {
  /// Borrow the terminal receiver through physical retirement and notification.
  void* context = nullptr;
  /// Deliver the final physical outcome by reference for the duration of the callback.
  void (*notify)(void*, const LivePhysicalTerminal&) noexcept = nullptr;

  /// Require a terminal receiver and a nonthrowing callback.
  [[nodiscard]] bool valid() const noexcept { return context != nullptr && notify != nullptr; }

  /// Deliver an admitted run's terminal when both listener components are installed.
  void operator()(const LivePhysicalTerminal& terminal) const noexcept {
    if (valid())
      notify(context, terminal);
  }
};

/// Own one physical capture and processing pipeline independently of application session state and
/// presentation selection.
class LiveMediaDataPlane final {
public:
  /// Validate capture geometry, device placement, worker capability and fixed storage before
  /// accepting a run.
  explicit LiveMediaDataPlane(LiveDataPlaneConfig config);
  /// Stop physical processing and detach cancellation handling during teardown.
  ~LiveMediaDataPlane();
  /// Keep the physical workers and acquisition callbacks under one owner.
  LiveMediaDataPlane(const LiveMediaDataPlane&) = delete;
  /// Prevent assignment from replacing a live physical processing owner.
  LiveMediaDataPlane& operator=(const LiveMediaDataPlane&) = delete;
  /// Start ingestion and wait for an admission result distinguishing capture custody, rejecting an
  /// already active owner.
  [[nodiscard]] mmltk::backend::media::capture::CaptureSessionStartResult start(
      LiveAnalysisProviders providers = {}, std::stop_token = {});
  /// Queue the latest source rate cap and wake ingestion to apply it.
  void set_rate_cap(capture::SourceRate);
  /// Request another publication from an active processing path even for a stationary source.
  void refresh_output();
  /// Install a nonnull policy read and preview request for reevaluation, rejecting an absent
  /// policy.
  void configure_policy(std::shared_ptr<const LivePolicyRead>, LiveViewRequest = {});
  /// Update analysis enablement, display settings and whether presentation follows current results.
  void configure_model(bool enabled, LiveDisplaySettings, bool following = true);
  /// Fail and cancel only the matching ready model generation, returning false for stale requests.
  bool reject_model(std::uint64_t generation, std::string error);
  /// Replace providers during an active run and reoffer stationary output while installation
  /// proceeds.
  void replace_provider(LiveAnalysisProviders);
  /// Snapshot analyzer state together with current performance measurements.
  [[nodiscard]] LiveModelState model_state() const;
  /// Copy source, selection and route state under the lifecycle lock.
  [[nodiscard]] LiveCaptureFacts capture_facts() const;
  /// Wait for one crop command's result, rejecting concurrent edits and honoring withdrawal or
  /// shutdown.
  [[nodiscard]] capture::Status edit(LiveCropCommand, std::stop_token withdrawn = {});
  /// Request cancellation, close sample admission and join ingestion unless called by the ingestion
  /// thread itself.
  [[nodiscard]] mmltk::backend::media::capture::Status stop() noexcept;
  /// Copy the published terminal into shared storage or return null when absent or allocation
  /// fails.
  [[nodiscard]] std::shared_ptr<const LivePhysicalTerminal> admitted_run_terminal() const noexcept;
  /// Return the first operational failure retained during the run or its terminal status.
  [[nodiscard]] mmltk::backend::media::capture::Status first_failure() const;
  /// Confirm a no-custody startup has joined and released resources without replacing its original
  /// failure.
  [[nodiscard]] mmltk::backend::media::capture::Status no_custody_start_settlement() const;
  /// Return the latest completed physical revision only while the data plane is running.
  [[nodiscard]] std::optional<PhysicalFrameRevision> newest_revision() const noexcept;
  /// Acquire a matching compositor slot into an empty lease or return false when unavailable.
  [[nodiscard]] bool try_acquire_output(PhysicalFrameRevision revision,
                                        LiveCompositeOutputLease* output);
  /// Queue one asynchronous raw read outside crop editing, leaving frame availability and capacity
  /// checks to completion.
  [[nodiscard]] bool request_raw_readback(LiveRawFrameReadback request);
  /// Install the revision wakeup before first start or throw a logic error.
  void set_revision_listener(LiveRevisionListener listener);
  /// Install the admitted terminal observer while idle or throw a logic error.
  void set_admitted_run_terminal_listener(LiveAdmittedRunTerminalListener listener);
  /// Publish a manual document snapshot and wake any active compositor.
  void publish_manual_overlay(ManualOverlayDocumentSnapshot snapshot);
  /// Publish an empty document for the specified pixel extent and request recomposition.
  void clear_manual_overlay(std::uint32_t width, std::uint32_t height);

private:
  class Impl;
  /// Keep workers, callbacks and physical lifecycle state together behind the public owner.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::live
