#pragma once
#include "src/backend/media/live/live_detection_completion.h"
#include "src/backend/media/live/live_capture.h"
#include "live_decision.h"
#include <cstddef>
#include <functional>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <stop_token>
#include <utility>
#include <vector>
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/frameworks/gpu/cuda/resource_owner_command_authority.h"
#include "src/frameworks/gpu/cuda/cuda_device_scope.h"
#include "src/backend/media/live/live_types.h"
#include "src/backend/media/live/manual_overlay_document.h"
#include "src/backend/media/capture/capture_session.h"
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/live_video_source.h"
#include "src/backend/media/capture/status.h"
namespace mmltk::backend::media::live {
class LiveSampleCollector;
struct LivePolicyRead;
struct LiveAssistPreview;
struct LiveDataPlaneConfig final {
 LiveSource source = LiveSource::Screen;
 VisualExtent output_capacity{};
 VisualExtent preferred_crop = kDefaultLiveCrop;
 std::vector<LiveCropPlacement> crop_placements{};
 std::string screen_bus_address;
 mmltk::backend::media::capture::CaptureConfig capture{};
 // Resolved at session admission; sibling CPUs are excluded from other Live
 // work when the permitted set has another core.
 int decision_cpu = -1;
 mmltk::frameworks::gpu::ResourceOwnerWorkerCapability resource_worker{};
 mmltk::frameworks::gpu::CudaDeviceApi device_api = mmltk::frameworks::gpu::cuda_runtime_device_api();
 std::shared_ptr<LivePolicyCompiler> policies = std::make_shared<LivePolicyCompiler>();
 std::uint32_t ingress_slots = 3U;
 std::uint32_t raw_history_slots = 3U;
 std::uint32_t analysis_slots = 2U;
 std::uint32_t retained_analysis_slots = 0U;  // Additional receiver-held semantic products.
 std::uint32_t composite_slots = 3U;
 std::uint32_t manual_overlay_slots = 2U;
 std::uint32_t maximum_manual_instances = 256U;
 LiveManualOverlayUploadLimits manual_overlay_uploads{};
 // Runs once per completed detection before presentation coalescing. Consumers
 // can retain the shared source, candidate and decision products independently.
 std::shared_ptr<LiveSampleCollector> samples;
 LiveDetectionCallback detection_completed;
 void* history_reader{};
 void (*history_inserted)(void*, LiveFrameId, LiveGeometryIdentity) noexcept {};
 [[nodiscard]] std::size_t result_slot_count() const {
  const auto total = std::uint64_t{analysis_slots} + composite_slots + retained_analysis_slots;
  return common::math::checked_cast<std::size_t>(total, "Live result slot capacity overflow");
 }
};
struct LiveRevisionListener final {
 void* context = nullptr;
 void (*notify)(void*) noexcept = nullptr;
 [[nodiscard]] bool valid() const noexcept { return context != nullptr && notify != nullptr; }
 void operator()() const noexcept {
  if (valid()) notify(context);
 }
};
class LivePhysicalTerminal final {
public:
 LivePhysicalTerminal(
  std::shared_ptr<const mmltk::backend::media::capture::CaptureStopTerminal> capture, mmltk::backend::media::capture::Status status, mmltk::backend::media::capture::Status cleanup = {}) noexcept
     : capture_(std::move(capture)), status_(std::move(status)), cleanup_(std::move(cleanup)) {}
 [[nodiscard]] bool valid() const noexcept { return capture_ != nullptr && capture_->identity.valid(); }
 [[nodiscard]] const capture::Status& cleanup_status() const noexcept { return cleanup_; }
 [[nodiscard]] bool fully_settled() const noexcept { return valid() && status_.ok() && cleanup_.ok(); }
 [[nodiscard]] const mmltk::backend::media::capture::CaptureStopTerminal& capture_terminal() const noexcept { return *capture_; }
 [[nodiscard]] const mmltk::backend::media::capture::Status& status() const noexcept { return status_; }

private:
 const std::shared_ptr<const mmltk::backend::media::capture::CaptureStopTerminal> capture_;
 const mmltk::backend::media::capture::Status status_, cleanup_;
};
// Only a run that acquired capture custody can publish this asynchronous
// terminal. A no-custody start failure is returned synchronously by start().
struct LiveAdmittedRunTerminalListener final {
 void* context = nullptr;
 void (*notify)(void*, const LivePhysicalTerminal&) noexcept = nullptr;
 [[nodiscard]] bool valid() const noexcept { return context != nullptr && notify != nullptr; }
 void operator()(const LivePhysicalTerminal& terminal) const noexcept {
  if (valid()) notify(context, terminal);
 }
};
using LiveAnalysisProviderFactory = std::function<std::shared_ptr<ml::runtime::AnalysisProvider>(ml::runtime::BorrowedCommandStream, std::stop_token)>;
// One physical Live data-plane owner. Logical application session facts and
// presentation selection remain outside this component.
class LiveMediaDataPlane final {
public:
 explicit LiveMediaDataPlane(LiveDataPlaneConfig config);
 ~LiveMediaDataPlane();
 LiveMediaDataPlane(const LiveMediaDataPlane&) = delete;
 LiveMediaDataPlane& operator=(const LiveMediaDataPlane&) = delete;
 [[nodiscard]] mmltk::backend::media::capture::CaptureSessionStartResult start(LiveAnalysisProviderFactory provider_factory = {}, std::stop_token = {});
 void set_rate_cap(capture::SourceRate);
 void refresh_output();
 void configure_policy(std::shared_ptr<const LivePolicyRead>, LiveViewRequest = {});
 void configure_model(bool enabled, LiveDisplaySettings);
 bool reject_model(std::uint64_t generation, std::string error);
 void replace_provider(LiveAnalysisProviderFactory);
 [[nodiscard]] LiveModelState model_state() const;
 [[nodiscard]] LiveCaptureFacts capture_facts() const;
 [[nodiscard]] capture::Status edit(LiveCropCommand, std::stop_token withdrawn = {});
 [[nodiscard]] mmltk::backend::media::capture::Status stop() noexcept;
 [[nodiscard]] std::shared_ptr<const LivePhysicalTerminal> admitted_run_terminal() const noexcept;
 [[nodiscard]] mmltk::backend::media::capture::Status first_failure() const;
 // No-custody startup recovery requires Stop's actual join and clean physical
 // resource release. The original operation failure remains first_failure().
 [[nodiscard]] mmltk::backend::media::capture::Status no_custody_start_settlement() const;
 [[nodiscard]] std::optional<PhysicalFrameRevision> newest_revision() const noexcept;
 [[nodiscard]] bool try_acquire_output(PhysicalFrameRevision revision, LiveCompositeOutputLease* output);
 [[nodiscard]] bool request_raw_readback(LiveRawFrameReadback request);
 void set_revision_listener(LiveRevisionListener listener);
 void set_admitted_run_terminal_listener(LiveAdmittedRunTerminalListener listener);
 void publish_manual_overlay(ManualOverlayDocumentSnapshot snapshot);
 void clear_manual_overlay(std::uint32_t width, std::uint32_t height);

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::live
