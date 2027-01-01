#pragma once
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>
#include "live_input.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/media/capture/capture_selection.h"
#include "backend/media/capture/source_rate.h"
#include "backend/media/capture/status.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/media/live/live_display_settings.h"
#include "backend/media/live/live_frame_id.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/runtime/system_image_model.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"

namespace mmltk::backend::media::live {
class LiveAnalysisProduct;
class LiveCompositeOutputLease;
}  // namespace mmltk::backend::media::live

namespace mmltk::controller {
struct LiveAnalysisConfiguration;
/// Exposes capture crop edits to the controller algorithm boundary.
using backend::media::live::LiveCropCommand;
/// Uses backend model readiness and failure facts for Live status.
using backend::media::live::LiveModelState;
/// Describes the pending output needed to size and bind a receiver.
using backend::media::live::LiveOutputGeometry;

/// Combines a Live start request with resolved source and GPU resources.
struct LiveCaptureStart final : LiveStart {
  /// Selects the camera device node when opening video capture.
  std::string video_device_path;
  /// Supplies the initial crop size in pixels when no placement overrides it.
  VisualExtent preferred_crop = backend::media::live::kDefaultLiveCrop;
  /// Restores crop positions associated with the selected capture configuration.
  std::vector<backend::media::live::LiveCropPlacement> crop_placements{};
  /// Carries the resolved capture selection into source acquisition.
  backend::media::capture::CaptureSelection selection{};
  /// Shares qualification resources with the capture backend during startup.
  std::shared_ptr<frameworks::gpu::CaptureQualification> qualification{};
};

/// Separates the capture outcome from successful return of outstanding resources.
struct LiveStopResult final {
  /// Records the operational status reported when capture stops.
  backend::media::capture::Status operation{};
  /// Indicates whether outstanding custody was released sufficiently for another start.
  backend::media::capture::Status retirement{};
};

/// Returns an empty string on success or a message with numeric status.
[[nodiscard]] std::string describe_capture_status(const backend::media::capture::Status&);
/// Combines distinct capture and retirement errors into one stop diagnostic.
[[nodiscard]] std::string describe_capture_stop(const LiveStopResult&);

/// Owns source ingress and coordinates receiver publication with GPU image retirement.
class LiveAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
  /// Allows five receiver slots including the next unpublished output.
  static constexpr std::uint32_t kReceiverSlots = 5;
  /// Supports polymorphic destruction after the capture and receiver retirement protocol.
  ~LiveAlgorithm() override = default;
  /// Opens capture cooperatively and rejects startup while earlier custody remains outstanding.
  void Start(const LiveCaptureStart&, std::shared_ptr<const LiveAnalysisConfiguration>,
             std::stop_token);
  /// Closes ingress once and returns the stored outcome until the next start.
  [[nodiscard]] const LiveStopResult& Stop() noexcept;
  /// Changes the frame rate ceiling in frames per second, with zero restoring source cadence.
  virtual void SetRateCap(backend::media::capture::SourceRate) = 0;

  /// Redraws retained analysis under revised policy or throws if held input is unsupported.
  virtual void RenderHeld(frameworks::gpu::SystemImageRuntime&,
                          frameworks::gpu::SystemImageRuntime::OutputCandidate&,
                          const backend::media::live::LiveAnalysisProduct&,
                          backend::media::live::LiveAnalysisProduct&,
                          std::shared_ptr<const backend::media::live::LivePolicyRead>,
                          backend::media::live::LiveViewRequest,
                          backend::media::live::LiveDisplaySettings, std::stop_token) {
    throw std::invalid_argument("Selected Live source has no retained decision input");
  }

  /// Samples color or checks seed eligibility on a borrowed clean image, releasing the bound frame
  /// on success or exception.
  [[nodiscard]] LiveAssistClickResult PickAssist(
      const LiveAssistClick&, const backend::media::live::LiveAssistLayer&,
      const backend::media::live::LiveSpatialBinding&,
      frameworks::gpu::BorrowedImageProductReadView,
      std::span<const backend::imaging::raster::AssistInstance>, std::stop_token);
  /// Requests fresh output after returning to a following view.
  virtual void RefreshFollowing() = 0;

  /// Supplies an immutable decision policy and view to implementations supporting policy edits.
  virtual void ConfigurePolicy(std::shared_ptr<const backend::media::live::LivePolicyRead>,
                               backend::media::live::LiveViewRequest = {}) {}

  /// Updates model enablement and display settings, assuming following mode by default.
  virtual void ConfigureModel(bool, backend::media::live::LiveDisplaySettings,
                              bool following = true) = 0;
  /// Reports a model generation failure without installing its configuration.
  virtual void RejectModel(std::uint64_t, std::string) = 0;
  /// Submits replacement slot preparations while sharing their immutable configuration.
  virtual void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration>) = 0;
  /// Returns a snapshot of model progress and current installation facts.
  [[nodiscard]] virtual LiveModelState ModelState() const = 0;
  /// Installs the wakeup callback used when a producer output becomes available.
  virtual void SetOutputAvailableSink(std::function<void()>) = 0;
  /// Returns current capture configuration facts when the source supplies them.
  [[nodiscard]] virtual std::optional<backend::media::live::LiveCaptureFacts> CaptureFacts()
      const = 0;
  /// Applies a crop command subject to withdrawal and reports capture status.
  [[nodiscard]] virtual backend::media::capture::Status Edit(LiveCropCommand,
                                                             std::stop_token withdrawn) = 0;

  /// Lets an idle source preserve held history when receiver space is scarce.
  [[nodiscard]] virtual bool OutputPending() const noexcept { return true; }

  /// Reserves available producer output and optionally records the observed screen frame.
  [[nodiscard]] virtual std::optional<LiveOutputGeometry> AcquireOutput(
      backend::media::live::LiveFrameId* observed_screen_frame) = 0;

  /// Returns an unconsumed settled producer lease when the receiver refuses capacity.
  virtual void DiscardOutput() noexcept {}

  /// Settles submitted receiver work before returning source credit. Reports invalid analysis
  /// rendering separately and propagates stream or context failures.
  [[nodiscard]] bool Capture(frameworks::gpu::SystemImageRuntime&,
                             frameworks::gpu::SystemImageRuntime::OutputCandidate&,
                             const LiveOutputGeometry&, backend::media::live::LiveAnalysisProduct&,
                             std::exception_ptr& render_refusal, std::stop_token);
  /// Transfers source credit before any read and queues image work through receiver settlement.
  [[nodiscard]] virtual bool EnqueueCapture(frameworks::gpu::ImagePlaneView target,
                                            frameworks::gpu::ImagePlaneView semantic,
                                            std::uintptr_t stream,
                                            backend::media::live::LiveCompositeOutputLease&,
                                            backend::media::live::LiveAnalysisProduct&,
                                            std::stop_token, bool semantic_already_transparent) = 0;

  /// Returns whether rendering touched the semantic plane, defaulting to no changes.
  virtual bool RenderAnalysis(mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t,
                              const mmltk::backend::media::live::LiveAnalysisProduct&,
                              backend::media::live::LiveDisplaySettings) {
    return false;
  }

protected:
  /// Starts the selected source with shared slot preparations and a cancellation token.
  virtual void OpenCapture(const LiveCaptureStart&,
                           std::shared_ptr<const LiveAnalysisConfiguration>, std::stop_token) = 0;
  /// Stops the underlying source and reports both operation and resource retirement outcomes.
  [[nodiscard]] virtual LiveStopResult CloseCapture() noexcept = 0;

  /// Releases implementation-owned receiver state and reports any remaining custody.
  [[nodiscard]] virtual Release ReleaseReceiverResources() noexcept { return {}; }

private:
  /// Stops open capture as part of image retirement without propagating exceptions.
  void StopIngress() noexcept final;
  /// Drains assist work and combines receiver and capture retirement failures.
  [[nodiscard]] Release ReleaseResources() noexcept final;
  /// Reuses image sampling storage for successive clicks on the same device context.
  std::unique_ptr<backend::imaging::raster::ImageAssistWorkspace> assist_workspace_;
  /// Tracks the GPU context associated with the reusable assist workspace.
  std::optional<frameworks::gpu::DeviceContext> assist_context_;
  /// Marks capture as needing closure even if opening throws.
  bool capture_open_ = false;
  /// Retains the most recent stop outcome for repeated queries and restart checks.
  LiveStopResult stopped_{};
  /// Includes operational errors in release reporting when retirement initiated shutdown.
  bool stopped_by_retirement_ = false;
};
}  // namespace mmltk::controller
