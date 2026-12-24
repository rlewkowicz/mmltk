#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include <string>
#include <vector>
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/live_video_source.h"
#include "src/backend/media/capture/status.h"
#include "src/backend/media/capture/video_device_inventory.h"
namespace mmltk::backend::media::capture {
struct CaptureConfig final : LiveVideoSourceOptions {
 int cuda_device_index = 0;
 CaptureDeviceApi device_api{};
 std::function<frameworks::gpu::CaptureGraphics()> graphics_session;
 bool qualification_requested{};
 std::shared_ptr<frameworks::gpu::CaptureQualification> qualification;
 std::string transport_refusal;
 bool automatic_camera{};
 std::uint32_t capture_windows = 4, independent_windows = 1;
 // NV12 always reserves conversion capacity. A receiver fitting the admitted
 // packed source can use the original pixels for every crop and preview.
 bool reserve_conversion = true;
 [[nodiscard]] std::string usb_mode(const CaptureFormatInfo&, std::uint32_t interval) const;
 bool active_hdmi{};
 bool query_usb_input{};
 CaptureInputTiming input_timing{};
 std::string hdmi_mode;
 struct Admission {
  frameworks::gpu::DmaAdmission decision;
  std::optional<frameworks::gpu::CaptureDmaProof> proof;
 };
 Admission camera;
 [[nodiscard]] Admission inspect(frameworks::gpu::DmaRoute, bool strict) const;
 std::optional<mmltk::frameworks::gpu::DeviceExecution> execution;
 // Ordinary event-driven V4L2 keeps its capture/upload affinity. In supervised
 // mode the upload worker stays on housekeeping CPUs.
 std::vector<int> ordinary_pipeline_cpus;
 SourceArrivalListener arrival;
 SourceReplacementListener observe_replacement{};
 std::function<void(const CaptureFormatInfo&)> observe_admission;
 std::function<void(const Status&, bool admitted, bool restored)> observe_failure;
 std::function<void(UsbWork, std::uint64_t, std::size_t, unsigned)> observe_usb_work;
 bool (*usb_observing)() noexcept = nullptr;
 std::function<void(const UsbFrameObservation&)> observe_usb;
};
enum class CaptureStopKind : std::uint8_t {
 kRequested = 0,
 kStartupFailed,
 kCameraError,
 kCameraHangup,
 kOwnerFailure,
 kCount,
};
struct CaptureStopTerminal {
 CaptureSessionIdentity identity{};
 CaptureStopKind kind = CaptureStopKind::kOwnerFailure;
 Status status{};
 CaptureStats final_stats{};
 bool streamoff_skipped = false;
};
enum class CaptureSessionStartPhase : std::uint8_t {
 NoCustody,
 Running,
 Closing,
};
struct CaptureSessionStartResult final {
 CaptureSessionStartPhase phase = CaptureSessionStartPhase::NoCustody;
 Status status{StatusCode::kInternalError, "capture admission was not produced"};
 CaptureSessionIdentity identity{};
 [[nodiscard]] bool valid() const noexcept {
  switch (phase) {
   case CaptureSessionStartPhase::NoCustody: return !identity.valid() && !status.ok();
   case CaptureSessionStartPhase::Running: return identity.valid() && status.ok();
   case CaptureSessionStartPhase::Closing: return identity.valid() && !status.ok();
  }
  return false;
 }
 [[nodiscard]] bool has_custody() const noexcept {
  switch (phase) {
   case CaptureSessionStartPhase::NoCustody: return false;
   case CaptureSessionStartPhase::Running:
   case CaptureSessionStartPhase::Closing: return true;
  }
  return false;
 }
 [[nodiscard]] bool running() const noexcept { return phase == CaptureSessionStartPhase::Running; }
 [[nodiscard]] bool closing() const noexcept { return phase == CaptureSessionStartPhase::Closing; }
};
class CaptureSession {
public:
 explicit CaptureSession(CaptureConfig config = {});
 // An admitted run must be requested to stop or reach its own terminal
 // before destruction. Destruction never initiates or waits for teardown.
 ~CaptureSession();
 CaptureSession(const CaptureSession&) = delete;
 CaptureSession& operator=(const CaptureSession&) = delete;
 CaptureSession(CaptureSession&&) noexcept;
 CaptureSession& operator=(CaptureSession&&) noexcept;
 // start() admits one owner-thread run. Device setup, capture, and every
 // teardown path execute on that owner thread.
 [[nodiscard]] CaptureSessionStartResult start();
 // Stale identities are rejected without affecting the current run.
 [[nodiscard]] Status request_stop(CaptureSessionIdentity identity);
 // Borrowed nonblocking eventfd, stable until this CaptureSession is
 // released. Readiness is a hint; try_take_stop_terminal() is authoritative.
 [[nodiscard]] int stop_terminal_event_fd() const noexcept;
 [[nodiscard]] std::shared_ptr<const CaptureStopTerminal> try_take_stop_terminal() noexcept;
 // The exact terminal returned by try_take_stop_terminal() proves teardown
 // is complete. Only then may the owner thread be joined; no device work
 // remains behind that join.
 [[nodiscard]] Status finalize_stop(const std::shared_ptr<const CaptureStopTerminal>& terminal);
 [[nodiscard]] Status set_capture_region(CaptureRegion region);
 [[nodiscard]] CaptureRegion snapshot_capture_region() const;
 [[nodiscard]] CaptureFormatInfo snapshot_format() const;
 [[nodiscard]] SourceCadence cadence() const noexcept;
 [[nodiscard]] bool running() const noexcept;
 [[nodiscard]] std::uint64_t consumer_drops() const noexcept;
 void set_rate_cap(SourceRate);
 [[nodiscard]] Status try_take_filled(FilledCaptureSlotLease* out_lease);
 [[nodiscard]] cudaError_t wait_for_pixels(const FilledCaptureSlotLease&, cudaStream_t) const noexcept;
 [[nodiscard]] Status mark_h2d_completion_pending(const FilledCaptureSlotLease& lease);
 [[nodiscard]] Status return_after_h2d(FilledCaptureSlotLease&& lease) noexcept;
 [[nodiscard]] Status retire_unconfirmed_h2d(FilledCaptureSlotLease&&, cudaError_t) noexcept;
 // Retains the first complete physical failure for this exact run and
 // requests owner-thread closure. Later reports cannot replace its cause.
 [[nodiscard]] Status report_failure(CaptureSessionIdentity identity, Status failure) noexcept;
 [[nodiscard]] CaptureStats snapshot_stats() const;
 [[nodiscard]] std::string last_error() const;
 void set_state_listener(std::function<void()> listener);
 void set_filled_frame_listener(std::function<void()> listener);

private:
 static void ConsumeFilledSlotLease(FilledCaptureSlotLease& lease) noexcept;
 struct Impl;
 struct OwnerHandle;
 std::unique_ptr<OwnerHandle> owner_;
};
}  // namespace mmltk::backend::media::capture
