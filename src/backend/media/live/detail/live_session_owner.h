#pragma once
#include "src/backend/media/live/live_capture.h"
#include "src/backend/media/live/live_session_controller.h"
#include "src/backend/media/live/manual_overlay_document.h"
#include "src/backend/media/live/live_types.h"
#include "src/backend/media/capture/capture_session.h"
#include "src/backend/media/capture/status.h"
#include "src/frameworks/gpu/cuda/resource_owner_command_authority.h"
#include "live_analyzer_worker.h"
#include "live_performance.h"
#include "live_region.h"
#include "screen_frame_transfer.h"
#include "src/backend/media/capture/screen_capture_session.h"
#include <functional>
#include "live_device_types.h"
#include "live_raw_frame_cache.h"
#include "live_manual_overlay_worker.h"
#include "live_video_ingress.h"
#include "workspace_frame_signal.h"
#include <stop_token>
#include <cuda_runtime_api.h>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "live_compositor_owner.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "live_output_callback_lifetime.h"
#include "live_physical_retirement.h"
namespace mmltk::backend::media::live {
class LiveMediaDataPlane::Impl final {
public:
 explicit Impl(LiveDataPlaneConfig config);
 void close_sample_admission() noexcept;
 ~Impl();
 // CLEANUP-IGNORE: The private implementation repeats the sealed module facade exactly at its single pimpl boundary.
 [[nodiscard]] mmltk::backend::media::capture::CaptureSessionStartResult start(LiveAnalysisProviderFactory provider_factory, std::stop_token);
 [[nodiscard]] LiveCaptureFacts capture_facts() const;
 [[nodiscard]] capture::Status edit(LiveCropCommand, std::stop_token);
 // CLEANUP-IGNORE: The private implementation mirrors the public stop-through-observer facade at this pimpl
 // boundary.
 [[nodiscard]] mmltk::backend::media::capture::Status stop() noexcept;
 // CLEANUP-IGNORE: Remaining declarations mirror the one sealed public facade at its private pimpl boundary.
 [[nodiscard]] std::shared_ptr<const LivePhysicalTerminal> admitted_run_terminal() const noexcept;
 [[nodiscard]] mmltk::backend::media::capture::Status first_failure() const;
 [[nodiscard]] mmltk::backend::media::capture::Status no_custody_start_settlement() const;
 [[nodiscard]] std::optional<PhysicalFrameRevision> newest_revision() const noexcept;
 [[nodiscard]] bool try_acquire_output(PhysicalFrameRevision revision, LiveCompositeOutputLease* output);
 [[nodiscard]] bool request_raw_readback(LiveRawFrameReadback request);
 void set_rate_cap(capture::SourceRate);
 void refresh_output();
 void configure_policy(std::shared_ptr<const LivePolicyRead> policy, LiveViewRequest view) { analyzer_.configure_policy(std::move(policy), std::move(view)); }
 void configure_model(bool enabled, LiveDisplaySettings display) { analyzer_.configure(enabled, display); }
 bool reject_model(std::uint64_t generation, std::string error) { return analyzer_.reject(generation, std::move(error)); }
 void replace_provider(LiveAnalysisProviderFactory factory);
 [[nodiscard]] LiveModelState model_state() const {
  auto state = analyzer_.state();
  state.performance = performance_.snapshot();
  return state;
 }
 void set_revision_listener(LiveRevisionListener listener);
 void set_admitted_run_terminal_listener(LiveAdmittedRunTerminalListener listener);
 void publish_manual_overlay(ManualOverlayDocumentSnapshot snapshot);
 void clear_manual_overlay(std::uint32_t width, std::uint32_t height);

private:
 enum class PhysicalPhase : std::uint8_t { Idle, Starting, Running, Closing, Terminal };
 enum class RawReadbackPhase : std::uint8_t { Idle, Pending, Active, Delivered };
 struct RawReadbackState final {
  RawReadbackPhase phase = RawReadbackPhase::Idle;
  std::optional<LiveRawFrameReadback> request;
  DeviceFrameLease input;
 };
 struct RawReadbackDelivery final {
  LiveRawFrameReadback request{};
  LiveRawFrameReadbackResult result{};
  [[nodiscard]] inline bool valid() const noexcept { return request.valid() && result.valid() && request.frame == result.frame; }
 };
 struct Processing final {
  Processing(Impl&, LivePhysicalCudaContext, LiveVideoIngress::CameraTransfers*, ScreenFrameTransfer*, VisualExtent, bool preview);
  void start();
  void settle() noexcept;
  bool drain();
  void offer(DeviceFrameLease);
  void compose(std::stop_token);
  struct CompositionWake {
   std::mutex mutex;
   std::condition_variable_any work;
   bool dirty{}, refresh{};
   void notify(bool redraw = false) {
    {
     std::lock_guard lock(mutex);
     dirty = true;
     refresh |= redraw;
    }
    work.notify_one();
   }
  };
  std::shared_ptr<CompositionWake> signal = std::make_shared<CompositionWake>();
  std::jthread thread;
  DeviceFrameLease latest;
  const bool preview;
  void finish_output(PhysicalFrameRevision, bool completed) noexcept;
  std::vector<DeviceFrameLease> acquired;
  std::size_t readers{};  // Protected by the run lifecycle mutex.
  Impl& owner;
  const VisualExtent capacity;
  LivePhysicalCudaContext cuda;
  LiveVideoIngress ingress;
  LiveRawFrameCache raw_cache;
  std::unique_ptr<LiveManualOverlayWorker> manual_overlay;
  LiveCompositor compositor;
 };
 struct PhysicalResources final {
  PhysicalResources(Impl&, const LiveDataPlaneConfig&);
  ~PhysicalResources();
  capture::CaptureSessionStartResult start(LiveAnalysisProviderFactory);
  void close_admission() noexcept;
  void deactivate() noexcept;
  void collect_retired();
  void close_transfer() noexcept;
  capture::Status activate(LiveOutputGeometry, std::span<const VisualRegion>, const capture::ScreenFrame* = nullptr, bool permit_capacity_refusal = false, std::stop_token withdrawn = {});
  void capture_step();
  void drain(std::uint64_t ingress_wake_ns);
  Impl& owner;
  gpu::ResourceOwnerCommandAuthority commands;
  LivePhysicalCudaContext cuda;
  std::unique_ptr<capture::CaptureSession> camera;
  std::unique_ptr<LiveVideoIngress::CameraTransfers> camera_transfers;
  gpu::TerminalCudaRetirementOwner retirement{1};
  std::unique_ptr<ScreenFrameTransfer> transfer;
  std::unique_ptr<capture::ScreenCaptureSession> screen;
  bool desktop_qualification{}, desktop_bound{};
  std::string desktop_refusal;
  LiveRegion region;
  std::unique_ptr<Processing> preview, cropped;
  std::vector<std::unique_ptr<Processing>> retired;
  Processing* current{};
  std::uint64_t last_input{}, next_frame{}, last_sampled_screen{}, screen_dropped{};
  capture::CaptureSessionIdentity identity{};
 };
 static LiveDataPlaneConfig Validate(LiveDataPlaneConfig config);
 static void RecordCudaFailure(void* context, cudaError_t failure) noexcept;
 static void WakeOutputCallback(void* context) noexcept;
 void record_cuda_failure(cudaError_t failure) noexcept;
 void record_failure(mmltk::backend::media::capture::Status failure) noexcept;
 void record_failure_locked(mmltk::backend::media::capture::Status failure) noexcept;
 void notify_compositor() noexcept;
 void wake() noexcept;
 [[nodiscard]] RawReadbackDelivery cancel_pending_raw_readback() noexcept;
 [[nodiscard]] std::optional<RawReadbackDelivery> finish_raw_readback(LiveRawFrameReadbackResult result) noexcept;
 void deliver(std::optional<RawReadbackDelivery> raw) noexcept;
 void run(std::stop_token stop) noexcept;
 void finish_admitted_run(std::stop_token stop, bool admission_closing) noexcept;
 void publish_start(mmltk::backend::media::capture::CaptureSessionStartResult result) noexcept;
 void publish_revision(bool resource_work = true) noexcept;
 void publish_terminal(std::shared_ptr<const mmltk::backend::media::capture::CaptureStopTerminal> capture_terminal) noexcept;
 const LiveDataPlaneConfig config_;
 LivePerformanceTracker performance_;
 LiveAnalyzerWorker analyzer_;
 LiveOutputCallbackLifetime output_callbacks_;
 mutable std::mutex lifecycle_;
 std::condition_variable_any wake_condition_;
 LiveCompletedFramePublication completed_frames_;
 ManualOverlayDocument manual_document_;
 std::optional<PhysicalResources> resources_;
 std::jthread ingestion_thread_;
 std::stop_source source_stop_;
 std::optional<std::stop_callback<std::function<void()>>> cancellation_;
 LiveAnalysisProviderFactory pending_provider_factory_{};
 std::mutex model_changes_;
 std::shared_ptr<LiveCudaReleaseStatus> model_release_;
 mmltk::backend::media::capture::CaptureSessionStartResult start_result_{};
 std::optional<LivePhysicalTerminal> terminal_;
 LiveRevisionListener revision_listener_{};
 LiveAdmittedRunTerminalListener admitted_run_terminal_listener_{};
 mmltk::backend::media::capture::Status first_failure_{};
 cudaError_t cleanup_cuda_failure_ = cudaSuccess;
 bool worker_joined_ = false;
 PhysicalPhase phase_ = PhysicalPhase::Idle;
 bool startup_ready_ = false;
 bool wake_pending_ = false;
 bool stop_requested_ = false;
 bool close_issued_ = false;
 bool failure_reported_ = false;
 RawReadbackState raw_readback_{};
 Processing* published_processing_{};
 LiveCaptureFacts facts_{};
 std::optional<capture::SourceRate> pending_rate_;
 struct PendingEdit {
  LiveCropCommand command;
  std::stop_token withdrawn;
  capture::Status result;
 };
 PendingEdit* pending_edit_{};  // Borrowed under lifecycle_ until its waiting caller returns.
 capture::Status transfer_cleanup_{};
 void stop_admission() noexcept;
};
}  // namespace mmltk::backend::media::live
