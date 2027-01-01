#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include <string>
#include <vector>
#include "capture_types.h"
#include "live_video_source.h"
#include "status.h"
#include "video_device_inventory.h"

namespace mmltk::backend::media::capture {
/// Combines source preferences with device ownership, DMA admission and capture callbacks for one
/// session.
struct CaptureConfig final : LiveVideoSourceOptions {
  /// CUDA ordinal used to initialize capture resources, defaulting to device zero.
  int cuda_device_index = 0;
  /// Device operations used for camera inspection and setup.
  CaptureDeviceApi device_api{};
  /// Obtain the current graphics session for checking direct capture eligibility.
  std::function<frameworks::gpu::CaptureGraphics()> graphics_session;
  /// Mark an explicit attempt to qualify the selected direct route.
  bool qualification_requested{};
  /// Keeps the qualification operation alive while the negotiated capture path is verified.
  std::shared_ptr<frameworks::gpu::CaptureQualification> qualification;
  /// Explains why automatic selection declined the direct transport.
  std::string transport_refusal;
  /// Records that the camera route may fall back to ordinary capture.
  bool automatic_camera{};
  /// Number of GPU capture windows requested from the DMA pool.
  std::uint32_t capture_windows = 4;
  /// Independent window budget included in the capture reservation.
  std::uint32_t independent_windows = 1;
  /// Reserves conversion capacity for packed pixels when requested and always for NV12.
  bool reserve_conversion = true;
  /// Identify a negotiated USB mode by link, HDMI input, pixel layout, color properties and frame
  /// interval in 100 ns ticks.
  [[nodiscard]] std::string usb_mode(const CaptureFormatInfo&, std::uint32_t interval) const;
  /// Whether an active HDMI signal was detected at the capture input.
  bool active_hdmi{};
  /// Request input timing inspection for the USB device.
  bool query_usb_input{};
  /// Detected input dimensions and rate before camera output negotiation.
  CaptureInputTiming input_timing{};
  /// HDMI timing identity included in the negotiated mode key.
  std::string hdmi_mode;

  /// Pairs a DMA route decision with any evidence needed to monitor its validity.
  struct Admission {
    /// Indicates whether the inspected hardware and graphics route can be used.
    frameworks::gpu::DmaAdmission decision;
    /// Optional live graphics and exporter proof retained for route revalidation.
    std::optional<frameworks::gpu::CaptureDmaProof> proof;
  };

  /// USB admission state for the selected camera.
  Admission camera;
  /// Checks the exporter and graphics session, retaining proof for monitored routes and propagating
  /// qualification errors.
  [[nodiscard]] Admission inspect(frameworks::gpu::DmaRoute, bool strict) const;
  /// Optional device execution placement for supervised capture.
  std::optional<mmltk::frameworks::gpu::DeviceExecution> execution;
  /// CPU affinity for the ordinary event-driven pipeline, leaving supervised upload work on
  /// housekeeping CPUs.
  std::vector<int> ordinary_pipeline_cpus;
  /// Receive usable image arrivals before frame rate or slot filtering.
  SourceArrivalListener arrival;
  /// Observe source images displaced before consumption.
  SourceReplacementListener observe_replacement{};
  /// Receive a snapshot of the admitted camera format.
  std::function<void(const CaptureFormatInfo&)> observe_admission;
  /// Receive the first failure together with admission and resource retirement outcomes.
  std::function<void(const Status&, bool admitted, bool restored)> observe_failure;
  /// Observe a USB work category, monotonic timestamp in nanoseconds, byte count and queue depth.
  std::function<void(UsbWork, std::uint64_t, std::size_t, unsigned)> observe_usb_work;
  /// Optional nonthrowing gate for collecting detailed USB observations.
  bool (*usb_observing)() noexcept = nullptr;
  /// Inspect per-frame USB assembly and delivery measurements during the callback.
  std::function<void(const UsbFrameObservation&)> observe_usb;
};
/// Classifies why the capture owner completed its run.
enum class CaptureStopKind : std::uint8_t {
  /// The owner honored an explicit shutdown request.
  kRequested = 0,
  /// Camera setup failed before acquisition could proceed.
  kStartupFailed,
  /// Device readiness or frame acquisition reported an error.
  kCameraError,
  /// The camera disconnected or its descriptor became invalid.
  kCameraHangup,
  /// The capture owner failed during operation or teardown.
  kOwnerFailure,
  /// Upper bound for indexing stop causes.
  kCount,
};

/// Immutable outcome published after the capture owner has finished teardown.
struct CaptureStopTerminal {
  /// Identifies the exact run that has relinquished the device.
  CaptureSessionIdentity identity{};
  /// Reason the owner left the capture loop.
  CaptureStopKind kind = CaptureStopKind::kOwnerFailure;
  /// Reports the retained capture or retirement failure, if any.
  Status status{};
  /// Counter snapshot taken at the end of this run.
  CaptureStats final_stats{};
  /// Indicates that teardown omitted the device stream-off operation.
  bool streamoff_skipped = false;
};
/// Indicates which shutdown obligations follow a start attempt.
enum class CaptureSessionStartPhase : std::uint8_t {
  /// No run was admitted and no terminal needs to be collected.
  NoCustody,
  /// The owner accepted the run and may still be setting up hardware.
  Running,
  /// Admission failed after ownership transferred, so teardown is still owed.
  Closing,
};

/// Describes start admission separately from the eventual device outcome.
struct CaptureSessionStartResult final {
  /// Determines whether the caller must track a run to termination.
  CaptureSessionStartPhase phase = CaptureSessionStartPhase::NoCustody;
  /// Admission result, defaulting to an internal failure until assigned.
  Status status{StatusCode::kInternalError, "capture admission was not produced"};
  /// Run token required for subsequent stop and failure requests.
  CaptureSessionIdentity identity{};

  /// Check that success and identity agree with the recorded phase.
  [[nodiscard]] bool valid() const noexcept {
    switch (phase) {
      case CaptureSessionStartPhase::NoCustody:
        return !identity.valid() && !status.ok();
      case CaptureSessionStartPhase::Running:
        return identity.valid() && status.ok();
      case CaptureSessionStartPhase::Closing:
        return identity.valid() && !status.ok();
    }
    return false;
  }

  /// Require terminal handling for both running and closing admissions.
  [[nodiscard]] bool has_custody() const noexcept {
    switch (phase) {
      case CaptureSessionStartPhase::NoCustody:
        return false;
      case CaptureSessionStartPhase::Running:
      case CaptureSessionStartPhase::Closing:
        return true;
    }
    return false;
  }

  /// Report whether the owner accepted startup.
  [[nodiscard]] bool running() const noexcept { return phase == CaptureSessionStartPhase::Running; }

  /// Report whether failed startup left a run in teardown.
  [[nodiscard]] bool closing() const noexcept { return phase == CaptureSessionStartPhase::Closing; }
};

/// Owns one camera thread at a time and lends its filled slots to consumers.
class CaptureSession {
public:
  /// Store the configuration without starting device acquisition.
  explicit CaptureSession(CaptureConfig config = {});
  /// Requires terminal publication before destruction because a joinable owner still in teardown
  /// causes process termination. The destructor neither initiates nor waits for teardown.
  ~CaptureSession();
  /// Disallow duplication of camera owner state.
  CaptureSession(const CaptureSession&) = delete;
  /// Prevent copying another session’s thread and device obligations.
  CaptureSession& operator=(const CaptureSession&) = delete;
  /// Transfer the owner handle, including any outstanding stop obligation.
  CaptureSession(CaptureSession&&) noexcept;
  /// Transfer ownership after satisfying the destination’s existing destruction requirements.
  CaptureSession& operator=(CaptureSession&&) noexcept;
  /// Launch the owner for device setup, acquisition and retirement, rejecting an unfinalized prior
  /// run.
  [[nodiscard]] CaptureSessionStartResult start();
  /// Signal the owner to stop only if the supplied identity still names this run.
  [[nodiscard]] Status request_stop(CaptureSessionIdentity identity);
  /// Borrows the nonblocking event descriptor until session release, returning minus one if
  /// unavailable and treating readiness as advisory.
  [[nodiscard]] int stop_terminal_event_fd() const noexcept;
  /// Take the authoritative terminal once without blocking, returning null before publication or
  /// after delivery.
  [[nodiscard]] std::shared_ptr<const CaptureStopTerminal> try_take_stop_terminal() noexcept;
  /// Join from another thread using the exact terminal received for this run, enabling a subsequent
  /// start. The terminal proves device teardown has completed.
  [[nodiscard]] Status finalize_stop(const std::shared_ptr<const CaptureStopTerminal>& terminal);
  /// Clamps the region to negotiated pixels, extending zero dimensions to the edges and clearing
  /// the selection before geometry exists.
  [[nodiscard]] Status set_capture_region(CaptureRegion region);
  /// Read a consistent copy of the currently normalized capture rectangle.
  [[nodiscard]] CaptureRegion snapshot_capture_region() const;
  /// Copy the negotiated image format, transport, link and slot properties.
  [[nodiscard]] CaptureFormatInfo snapshot_format() const;
  /// Read the reported source frequency and negotiated frame rate.
  [[nodiscard]] SourceCadence cadence() const noexcept;
  /// Check whether the owner currently reports capture running.
  [[nodiscard]] bool running() const noexcept;
  /// Count displaced or stale publications and drops caused by outstanding reads.
  [[nodiscard]] std::uint64_t consumer_drops() const noexcept;
  /// Request a new frame rate ceiling, waking the owner only when the normalized cap changes.
  void set_rate_cap(SourceRate);
  /// Acquire a pending image into a nonnull empty lease without waiting, returning not ready when
  /// admission is closed.
  [[nodiscard]] Status try_take_filled(FilledCaptureSlotLease* out_lease);
  /// Order a downstream CUDA stream after required pixel writes, rejecting stale leases.
  [[nodiscard]] cudaError_t wait_for_pixels(const FilledCaptureSlotLease&,
                                            cudaStream_t) const noexcept;
  /// Move a matching active read to completion pending while retaining the lease.
  [[nodiscard]] Status mark_h2d_completion_pending(const FilledCaptureSlotLease& lease);
  /// Consumes a settled matching lease before waking the owner, so wake failure can follow a
  /// successful return.
  [[nodiscard]] Status return_after_h2d(FilledCaptureSlotLease&& lease) noexcept;
  /// Quarantine a matching unsettled read on CUDA error, consume the lease and report failure to
  /// the owner.
  [[nodiscard]] Status retire_unconfirmed_h2d(FilledCaptureSlotLease&&, cudaError_t) noexcept;
  /// Request shutdown for the matching run while preserving its first physical failure.
  [[nodiscard]] Status report_failure(CaptureSessionIdentity identity, Status failure) noexcept;
  /// Read the current counters and running flag without stopping capture.
  [[nodiscard]] CaptureStats snapshot_stats() const;
  /// Copy the retained diagnostic under the error lock.
  [[nodiscard]] std::string last_error() const;
  /// Atomically replace or clear the state callback. An invocation already in progress may finish.
  void set_state_listener(std::function<void()> listener);
  /// Install or clear the publication wakeup callback while permitting an in-flight invocation to
  /// finish.
  void set_filled_frame_listener(std::function<void()> listener);

private:
  struct Impl;
  struct OwnerHandle;
  /// Keeps the owner thread and shared run state together across session moves.
  std::unique_ptr<OwnerHandle> owner_;
};
}  // namespace mmltk::backend::media::capture
