#include "capture_session_impl.hpp"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "common/io/event_fd.h"
#include "capture_session.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "common/system/numa_memory.h"
#include "common/system/execution_policy.h"
#include "common/system/capture_worker_placement.h"
#include "common/system/numa_topology.h"
#include <cuda_runtime_api.h>
#include <linux/videodev2.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include "detail/usb_capture.h"
#include "frameworks/gpu/memory/gdr_mapped_buffer.h"
#include <system_error>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
/// Shared callback storage permitting replacement while an earlier invocation is active.
using AtomicListener = std::atomic<std::shared_ptr<const std::function<void()>>>;

/// Publish a new immutable callback or clear the listener when passed an empty function.
void store_listener(AtomicListener& destination, std::function<void()> listener) {
  std::shared_ptr<const std::function<void()>> stored;
  if (listener) {
    stored = std::make_shared<const std::function<void()>>(std::move(listener));
  }
  destination.store(std::move(stored), std::memory_order_release);
}
}  // namespace

namespace mmltk::backend::media::capture {
/// Maximum representable capture dimension used in startup validation.
using capture_internal::kPackedRegionFieldLimit;
/// Convert owner event descriptor and teardown errors into capture diagnostics.
using capture_internal::MakeErrnoStatus;
/// Associate owner lifecycle failures with their operation status.
using capture_internal::MakeStatus;
/// Encode the normalized selection for a single atomic publication.
using capture_internal::PackRegion;
/// Recover the four pixel coordinates from an atomic region snapshot.
using capture_internal::UnpackRegion;

/// Couples the joinable camera thread to its shared run state.
struct CaptureSession::OwnerHandle {
  /// Allocate capture state from the supplied configuration before a thread exists.
  explicit OwnerHandle(CaptureConfig config) : state(std::make_shared<Impl>(std::move(config))) {}

  /// Detach a terminal owner if still joinable and terminate on premature destruction.
  ~OwnerHandle() {
    if (!thread.joinable()) {
      return;
    }
    // Releasing the public owner is safe only after the device-owning
    // thread has published its terminal teardown result. The ordinary
    // path finalizes and joins before destruction; detaching here merely
    // releases an already-terminal thread handle without blocking.
    if (!state->owner_release_permitted()) {
      std::terminate();
    }
    thread.detach();
  }

  /// Keeps run resources alive through the owner thread’s final notification.
  std::shared_ptr<Impl> state;
  /// Thread responsible for all physical device setup and retirement.
  std::thread thread;
};

CaptureSession::Impl::Impl(CaptureConfig config_in)
    : config(std::move(config_in)), session_id_(allocate_capture_session_id()) {
}

CaptureSession::Impl::~Impl() = default;

CaptureSessionStartResult CaptureSession::Impl::prepare_start() {
  if (!finalized_.load(std::memory_order_acquire)) {
    return {.status = MakeStatus(StatusCode::kAlreadyRunning,
                                 "capture session owner has not been finalized")};
  }
  Status status = ValidateConfig();
  if (!status.ok()) {
    return {.status = std::move(status)};
  }
  if (session_id_ == 0U) {
    return {.status =
                MakeStatus(StatusCode::kUnsupported, "capture session identity space exhausted")};
  }
  status = EnsureEventFds();
  if (!status.ok()) {
    return {.status = std::move(status)};
  }
  const std::uint64_t previous_generation = active_generation_.load(std::memory_order_acquire);
  if (previous_generation == std::numeric_limits<std::uint64_t>::max()) {
    return {.status =
                MakeStatus(StatusCode::kUnsupported, "capture session generation space exhausted")};
  }
  mmltk::common::io::drain_event_fd(stop_event_fd_.get());
  mmltk::common::io::drain_event_fd(terminal_event_fd_.get());
  ResetStats();
  ResetRuntimeState();
  terminal_storage_ = std::make_shared<CaptureStopTerminal>();
  terminal_.store(nullptr, std::memory_order_release);
  {
    std::lock_guard lock(failure_mutex_);
    first_failure_.reset();
  }
  terminal_published_.store(false, std::memory_order_release);
  terminal_delivered_.store(false, std::memory_order_release);
  producer_stop_ = {};
  stop_requested_.store(false, std::memory_order_release);
  camera_fault_.store(false, std::memory_order_release);
  shutdown_.store(false, std::memory_order_release);
  finalized_.store(false, std::memory_order_release);
  active_generation_.store(previous_generation + 1U, std::memory_order_release);
  return {.phase = CaptureSessionStartPhase::Running,
          .status = Status::Ok(),
          .identity = active_identity()};
}

void CaptureSession::Impl::cancel_prepared_start() noexcept {
  shutdown_.store(true, std::memory_order_release);
  finalized_.store(true, std::memory_order_release);
  terminal_storage_.reset();
}

CaptureConfig::Admission CaptureConfig::inspect(frameworks::gpu::DmaRoute route,
                                                bool strict) const {
  /// GPU admission and route proof operations used during camera inspection.
  namespace gpu = frameworks::gpu;
  auto* pool = gpu::DeviceDmaSession::Application().Find(cuda_device_index);
  Admission result;
  gpu::DmaCapability live;
  try {
    if (!pool || pool->revocation_fd() < 0)
      throw std::runtime_error("GPU DMA exporter unavailable on the selected device");
    if (!graphics_session)
      throw std::runtime_error("capture graphics owner unavailable");
    auto graphics = graphics_session();
    if (route == gpu::DmaRoute::Usb && strict && !qualification) {
      // An explicit Start needs a live display at admission. No presentation
      // receipt was used, so retiring that display cannot revoke this producer.
      // UsbVramSession rechecks the exporter and monitors its revocation fd
      // throughout the stream, including while waiting for USB completions.
      if (graphics.identity.empty() || !graphics.withdrawn.stop_possible() ||
          graphics.withdrawn.stop_requested())
        throw std::runtime_error("camera graphics session unavailable");
      if (!pool->available())
        throw std::runtime_error("camera DMA exporter unavailable");
      result.decision.admitted = true;
      return result;
    }
    result.proof.emplace(std::move(graphics), pool->revocation_fd());
    live = pool->Recheck();
    std::string consumers =
        "ingress/crop/normalize/model/assist/hold/sample/annotation/upscale/export/composite/"
        "restore/firefox";
    consumers += selection.clean_order == gpu::SourceChannels::Rgb ? "/rgb" : "/bgr";
    if (qualification) {
      if (!result.proof->current())
        throw std::runtime_error("capture exporter changed during admission");
      qualification->begin(*pool, std::move(live), route, std::move(consumers));
      return result;
    }
    result.decision = gpu::inspect_capture_dma(live, route, result.proof->graphics(),
                                               std::move(consumers), {}, strict, false);
    if (!result.proof->current())
      throw std::runtime_error("capture proof changed during admission");
  } catch (const std::exception& error) {
    if (qualification)
      throw;
    live.reason = error.what();
    result.decision = gpu::evaluate_dma(std::move(live), {}, strict, false);
  }
  if (!result.decision.admitted)
    result.proof.reset();
  return result;
}

void CaptureSession::Impl::capture_owner_main() {
  std::optional<common::system::CaptureWorkerPlacement> reservation;
  std::optional<frameworks::gpu::DeviceExecution> isolated_device;
  std::optional<common::system::ScopedExecutionPolicy> placement_policy;
  active_readiness_ = common::system::capture_partition_requested();
  CaptureLoopResult result{};
  bool setup_complete = false;
  try {
    Status status = Status::Ok();
    const auto advance_startup = [this, &status](const auto operation) {
      if (status.ok() && !stop_requested_.load(std::memory_order_acquire)) {
        status = (this->*operation)();
      }
    };
    const auto* selection = std::getenv("MMLTK_CAPTURE_TRANSPORT");
    try {
      transport_ = selected_transport(config.selection.camera, selection);
    } catch (const std::exception&) {
      throw std::system_error(ENOTSUP, std::generic_category(),
                              "unsupported capture transport " + std::string(selection));
    }
    const auto* attempt = std::getenv("MMLTK_QUALIFY_CAPTURE");
    if (config.qualification) {
      if (transport_ != CaptureTransport::Auto && transport_ != CaptureTransport::UsbVramDma)
        throw std::runtime_error("camera qualification conflicts with selected comparison route");
      transport_ = CaptureTransport::UsbVramDma;
    }
    {
      std::lock_guard lock(filled_mutex_);
      config.automatic_camera = transport_ == CaptureTransport::Auto;
      config.qualification_requested =
          config.qualification || qualification_attempt(transport_, attempt);
      config.transport_refusal.clear();
      config.active_hdmi = false;
      config.query_usb_input = false;
      config.input_timing = {};
    }
    config.hdmi_mode.clear();
    config.camera = {};
    if (active_readiness_ &&
        (config.automatic_camera || transport_ == CaptureTransport::UsbVramDma) &&
        (!config.qualification_requested || config.qualification))
      config.camera = config.inspect(frameworks::gpu::DmaRoute::Usb, !config.automatic_camera);
    if (config.automatic_camera) {
      transport_ =
          config.camera.decision.admitted ? CaptureTransport::UsbVramDma : CaptureTransport::V4l2;
      if (transport_ == CaptureTransport::V4l2) {
        std::lock_guard lock(filled_mutex_);
        config.transport_refusal = active_readiness_
                                       ? config.camera.decision.capability.reason.substr(0, 512)
                                       : "USB DMA requires supervised readiness placement";
      }
    }
    bool direct = transport_ != CaptureTransport::V4l2;
    if (direct && !active_readiness_)
      throw std::system_error(ENOTSUP, std::generic_category(),
                              "direct USB capture requires supervised readiness placement");
    if (transport_ == CaptureTransport::UsbVramDma && !config.qualification_requested &&
        !config.camera.decision.admitted)
      status = MakeStatus(StatusCode::kUnsupported,
                          "USB DMA could not start: " + config.camera.decision.capability.reason);
    advance_startup(&Impl::InitializeCuda);
    if (active_readiness_)
      advance_startup(&Impl::OpenDevice);
    if (status.ok() && !stop_requested_.load(std::memory_order_acquire)) {
      auto execution = config.execution ? *config.execution
                                        : mmltk::frameworks::gpu::resolve_device_execution(
                                              config.cuda_device_index,
                                              mmltk::common::system::NumaTopology::Capture(),
                                              mmltk::common::system::bound_memory_node(
                                                  mmltk::common::system::capture_memory_policy()));
      if (execution.device != config.cuda_device_index)
        throw std::invalid_argument("capture placement device mismatch");
      auto cpus = config.ordinary_pipeline_cpus;
      if (active_readiness_) {
        // Initialize CUDA registration and any driver-owned helper threads from
        // housekeeping before entering the capture leaf, where clone is disabled.
        placement_policy.emplace(
            common::system::ExecutionPolicyRequest{execution.placement.cpus, "capture-setup", 0,
                                                   execution.placement.numa_node, -10, false, 0});
        isolated_device.emplace(std::move(execution));
      } else {
        if (cpus.empty())
          cpus = common::system::performance_core_cpus(common::system::NumaTopology::Capture(),
                                                       execution.placement.cpus);
        placement_policy.emplace(common::system::ExecutionPolicyRequest{
          cpus, "capture", 0, execution.placement.numa_node, -10, false,
          common::system::capture_worker_scheduling.priority});
      }
    }
    if (!active_readiness_)
      advance_startup(&Impl::OpenDevice);
    advance_startup(&Impl::ConfigureDevice);
    direct = transport_ != CaptureTransport::V4l2;
    if (status.ok() && !stop_requested_.load(std::memory_order_acquire)) {
      packed_region_.store(PackRegion(NormalizeRegion(config.initial_region)),
                           std::memory_order_release);
    }
    advance_startup(&Impl::PrepareSlots);
    if (isolated_device && status.ok() && !stop_requested_.load(std::memory_order_acquire)) {
      if (direct)
        status = PrepareUsb(*isolated_device);
      placement_policy->Restore();
      if (status.ok()) {
        reservation.emplace(common::system::CaptureWorkerRole::Readiness,
                            isolated_device->placement.numa_node, direct ? UsbFd() : fd_,
                            isolated_device->pci_identity,
                            direct ? UsbFunction() : common::system::CaptureUsbFunction{});
        const auto bytes = frame_pages_.lock_resident() + (direct ? usb_locked_bytes_ : 0);
        if (direct) {
          status = CloseDevice();
          if (!status.ok())
            throw std::runtime_error(status.message);
        }
        producer_session_ = reservation->ready(bytes);
      }
    }
    if (direct)
      advance_startup(&Impl::StartUsb);
    else {
      advance_startup(&Impl::QueueAllV4l2Buffers);
      advance_startup(&Impl::StartStreaming);
    }
    if (!status.ok()) {
      result.kind = CaptureStopKind::kStartupFailed;
      result.status = std::move(status);
      result.teardown = CaptureTeardownDisposition::kNoStreamOrDeviceLost;
      SetLastError(result.status.message);
    } else if (stop_requested_.load(std::memory_order_acquire)) {
      result = StopRequestedResult();
      if (!streaming_.load(std::memory_order_acquire))
        result.teardown = CaptureTeardownDisposition::kNoStreamOrDeviceLost;
    } else {
      setup_complete = true;
      {
        std::lock_guard lock(filled_mutex_);
        lease_slots_available_ = true;
      }
      published_host_slots_.store(actual_v4l2_buffer_count_);
      published_registered_bytes_.store(frame_pages_.registered_bytes_per_slot());
      admitted_transport_.store(transport_);
      if (config.observe_admission)
        config.observe_admission(snapshot_format());
      running_.store(true, std::memory_order_release);
      NotifyState();
      result = direct ? UsbLoop() : CaptureLoop();
    }
  } catch (const std::exception& error) {
    auto code = StatusCode::kInternalError;
    if (const auto* cuda = dynamic_cast<const frameworks::gpu::CudaError*>(&error); cuda && usb_) {
      RetainUsbCudaFailure(cuda->status(), error.what());
      code = StatusCode::kCudaError;
    } else if (!setup_complete && (active_readiness_ || transport_ != CaptureTransport::V4l2 ||
                                   std::getenv("MMLTK_CAPTURE_TRANSPORT"))) {
      if (dynamic_cast<const frameworks::gpu::GdrTransportUnavailable*>(&error))
        code = StatusCode::kUnsupported;
      else if (const auto* sys = dynamic_cast<const std::system_error*>(&error)) {
        const auto ec = sys->code();
        if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted)
          code = StatusCode::kPermissionDenied;
        else if (ec == std::errc::device_or_resource_busy ||
                 ec == std::errc::operation_not_supported)
          code = StatusCode::kUnsupported;
      }
    }
    result.kind = setup_complete || code == StatusCode::kInternalError
                      ? CaptureStopKind::kOwnerFailure
                      : CaptureStopKind::kStartupFailed;
    result.status = MakeStatus(code, error.what());
    result.teardown = setup_complete && !camera_fault_.load(std::memory_order_acquire)
                          ? CaptureTeardownDisposition::kRequeueThenStreamOff
                          : CaptureTeardownDisposition::kNoStreamOrDeviceLost;
    SetLastError(result.status.message);
  } catch (...) {
    result.kind = CaptureStopKind::kOwnerFailure;
    result.status = MakeStatus(StatusCode::kInternalError, "unknown capture owner failure");
    result.teardown = setup_complete && !camera_fault_.load(std::memory_order_acquire)
                          ? CaptureTeardownDisposition::kRequeueThenStreamOff
                          : CaptureTeardownDisposition::kNoStreamOrDeviceLost;
    SetLastError(result.status.message);
  }
  config.camera.proof.reset();
  running_.store(false, std::memory_order_release);
  shutdown_.store(true, std::memory_order_release);
  RetainFirstFailure(active_identity(), result.status);
  Status retirement_failure{};
  const auto cleanup_failure = [&](const Status& status) {
    if (!status.ok()) {
      RetainFirstFailure(active_identity(), status);
      if (retirement_failure.ok())
        retirement_failure = status;
    }
  };
  if (usb_)
    cleanup_failure(StopUsb());
  const Status settlement = SettleSlotsBeforeTeardown(&result.teardown);
  {
    std::lock_guard lock(filled_mutex_);
    lease_slots_available_ = false;
  }
  cleanup_failure(settlement);
  bool last_close_owned = true;
  if (reservation) {
    try {
      reservation->retire_stream();
    } catch (const std::exception& error) {
      last_close_owned = false;
      cleanup_failure(MakeStatus(StatusCode::kInternalError, error.what()));
    }
  }
  const Status teardown_status = TeardownSession(result.teardown, last_close_owned);
  cleanup_failure(teardown_status);
  if (reservation) {
    try {
      reservation->leave();
    } catch (const std::exception& error) {
      cleanup_failure(MakeStatus(StatusCode::kInternalError, error.what()));
    }
  }
  result.status = capture_internal::FinishCaptureFailure(FirstFailure(), retirement_failure,
                                                         transport_, setup_complete, config);
  if (!result.status.ok() && result.kind == CaptureStopKind::kRequested) {
    result.kind = CaptureStopKind::kOwnerFailure;
    SetLastError(result.status.message);
  }
  PublishStopTerminal(std::move(result));
}

Status CaptureSession::Impl::request_stop(const CaptureSessionIdentity identity) {
  if (finalized_.load(std::memory_order_acquire) ||
      active_generation_.load(std::memory_order_acquire) == 0U) {
    return MakeStatus(StatusCode::kNotRunning, "capture session has no active owner");
  }
  if (!identity.valid() || identity != active_identity()) {
    return MakeStatus(StatusCode::kInvalidArgument,
                      "capture stop identity does not match the active owner");
  }
  if (terminal_published_.load(std::memory_order_acquire)) {
    return Status::Ok();
  }
  RequestProducerStop();
  if (!mmltk::common::io::signal_event_fd(stop_event_fd_.get())) {
    const Status status = MakeErrnoStatus(StatusCode::kInternalError, "capture stop eventfd write");
    RetainFirstFailure(identity, status);
    SetLastError(status.message);
    static_cast<void>(mmltk::common::io::signal_event_fd(completion_event_fd_.get()));
    return status;
  }
  return Status::Ok();
}

CaptureSessionIdentity CaptureSession::Impl::active_identity() const noexcept {
  return CaptureSessionIdentity{
    .session = session_id_,
    .generation = active_generation_.load(std::memory_order_acquire),
  };
}

int CaptureSession::Impl::stop_terminal_event_fd() const noexcept {
  return terminal_event_fd_.get();
}

std::shared_ptr<const CaptureStopTerminal> CaptureSession::Impl::try_take_stop_terminal() noexcept {
  if (!terminal_published_.load(std::memory_order_acquire)) {
    return {};
  }
  bool expected = false;
  if (!terminal_delivered_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
    return {};
  }
  mmltk::common::io::drain_event_fd(terminal_event_fd_.get());
  return terminal_.load(std::memory_order_acquire);
}

Status CaptureSession::Impl::validate_finalize(
    const std::shared_ptr<const CaptureStopTerminal>& terminal) const {
  if (terminal == nullptr) {
    return MakeStatus(StatusCode::kInvalidArgument, "capture finalization requires a terminal");
  }
  const std::shared_ptr<const CaptureStopTerminal> authoritative =
      terminal_.load(std::memory_order_acquire);
  if (!terminal_published_.load(std::memory_order_acquire) || authoritative == nullptr) {
    return MakeStatus(StatusCode::kNotReady, "capture owner teardown is not terminal");
  }
  if (terminal != authoritative || terminal->identity != active_identity()) {
    return MakeStatus(StatusCode::kInvalidArgument,
                      "capture terminal does not match the active owner");
  }
  if (finalized_.load(std::memory_order_acquire)) {
    return MakeStatus(StatusCode::kNotRunning, "capture owner was already finalized");
  }
  return Status::Ok();
}

void CaptureSession::Impl::mark_finalized() noexcept {
  finalized_.store(true, std::memory_order_release);
  terminal_storage_.reset();
}

bool CaptureSession::Impl::owner_release_permitted() const noexcept {
  return terminal_published_.load(std::memory_order_acquire);
}

Status CaptureSession::Impl::set_capture_region(CaptureRegion region) {
  packed_region_.store(PackRegion(NormalizeRegion(region)), std::memory_order_release);
  return Status::Ok();
}

CaptureRegion CaptureSession::Impl::snapshot_capture_region() const {
  return UnpackRegion(packed_region_.load(std::memory_order_acquire));
}

CaptureFormatInfo CaptureSession::Impl::snapshot_format() const {
  std::lock_guard lock(filled_mutex_);
  const auto transport = admitted_transport_.load();
  const bool direct = transport == CaptureTransport::UsbVramDma;
  const bool usb = transport != CaptureTransport::V4l2;
  auto result = format_;
  result.transport = transport;
  result.usb_request_bytes = usb ? usb_request_bytes_.load() : 0u;
  result.usb_request_depth = usb ? static_cast<unsigned>(USB_CAPTURE_DEPTH) : 0u;
  result.usb_dma_mapping = usb_persistent_.load();
  result.usb_cuda_registered = usb_registered_.load();
  result.qualification_run = direct && config.qualification_requested;
  result.route_verified = direct && config.automatic_camera;
  result.active_hdmi = config.active_hdmi;
  result.input_timing = config.input_timing;
  result.transport_refusal = config.transport_refusal;
  result.bottom_up = bottom_up_ && !direct;
  result.cadence = cadence();
  result.link = link_;
  result.lease_slots = published_host_slots_.load();
  result.host_slots = direct ? 0U : result.lease_slots;
  result.registered_bytes_per_slot = published_registered_bytes_.load();
  return result;
}

CaptureStats CaptureSession::Impl::snapshot_stats() const {
  auto stats = SnapshotCounters();
  stats.running = running();
  return stats;
}

std::string CaptureSession::Impl::last_error() const {
  std::lock_guard<std::mutex> lock(error_mutex_);
  return last_error_;
}

Status CaptureSession::Impl::ValidateConfig() const {
  if (config.width == 0U || config.height == 0U) {
    return MakeStatus(StatusCode::kInvalidArgument, "width and height must be non-zero");
  }
  if (config.width > kPackedRegionFieldLimit || config.height > kPackedRegionFieldLimit) {
    return MakeStatus(StatusCode::kUnsupported, "dimensions above 65535 are not supported");
  }
  if (!config.rate_cap.denominator) {
    return MakeStatus(StatusCode::kInvalidArgument, "frame rate denominator must be positive");
  }
  if (config.v4l2_buffer_count == 0U) {
    return MakeStatus(StatusCode::kInvalidArgument, "v4l2_buffer_count must be non-zero");
  }
  return Status::Ok();
}

void CaptureSession::Impl::ResetRuntimeState() {
  admitted_transport_.store(CaptureTransport::V4l2);
  usb_persistent_.store(false);
  usb_registered_.store(false);
  usb_request_bytes_.store(0);
  usb_mode_ = {};
  streaming_.store(false, std::memory_order_release);
  returns_pending_.store(false);
  published_host_slots_.store(0);
  published_registered_bytes_.store(0);
  actual_v4l2_buffer_count_ = 0;
  requested_rate_.store(config.rate_cap.normalized_cap());
  source_rate_.store({});
  negotiated_rate_.store({});
  {
    std::lock_guard lock(filled_mutex_);
    format_ = {.transport_refusal = {}, .width = config.width, .height = config.height};
    link_ = {};
    bottom_up_ = false;
  }
  last_sequence_.reset();
  ClearLastError();
}

CaptureRegion CaptureSession::Impl::NormalizeRegion(CaptureRegion region) const {
  std::uint32_t width, height;
  {
    std::lock_guard lock(filled_mutex_);
    width = format_.width;
    height = format_.height;
  }
  if (width == 0U || height == 0U) {
    return CaptureRegion{};
  }
  region.x = std::min(region.x, width - 1U);
  region.y = std::min(region.y, height - 1U);
  const std::uint32_t max_width = width - region.x;
  const std::uint32_t max_height = height - region.y;
  region.width = region.width == 0U ? max_width : std::min(region.width, max_width);
  region.height = region.height == 0U ? max_height : std::min(region.height, max_height);
  return region;
}

Status CaptureSession::Impl::EnsureEventFds() {
  const auto ensure = [](common::io::ScopedFd& fd, const char* name) {
    if (fd.get() < 0) {
      const int acquired = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
      if (acquired < 0)
        return MakeErrnoStatus(StatusCode::kInternalError, name);
      fd.reset(acquired);
    }
    return Status::Ok();
  };
  if (auto status = ensure(stop_event_fd_, "capture stop eventfd"); !status.ok())
    return status;
  if (auto status = ensure(terminal_event_fd_, "capture terminal eventfd"); !status.ok())
    return status;
  return ensure(completion_event_fd_, "capture completion eventfd");
}

Status CaptureSession::Impl::TeardownSession(const CaptureTeardownDisposition teardown,
                                             bool last_close_owned) {
  Status status = Status::Ok();
  if (usb_) {
    status = ReleaseUsb(last_close_owned);
    capture_internal::RetainFirstError(status, CloseDevice());
    capture_internal::RetainFirstError(status, ReleaseSlots());
    return status;
  }
  bool queue_released = false;
  if (teardown != CaptureTeardownDisposition::kNoStreamOrDeviceLost) {
    const bool started = streaming_.load(std::memory_order_acquire);
    status = StopStreaming();
    queue_released = started && status.ok();
  } else
    streaming_.store(false, std::memory_order_release);
  if (!last_close_owned && !queue_released && userptr_submitted_) {
    // A partial QBUF sequence can pin USERPTRs even without a successful
    // STREAMON. REQBUFS(0) explicitly returns those buffers to the owner.
    v4l2_requestbuffers release{};
    release.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    release.memory = V4L2_MEMORY_USERPTR;
    if (DeviceIoctl(VIDIOC_REQBUFS, &release) < 0) {
      capture_internal::RetainFirstError(
          status, MakeErrnoStatus(StatusCode::kInternalError, "release capture USERPTR queue"));
      frame_pages_.quarantine_all(cudaErrorUnknown);
    }
  }
  capture_internal::RetainFirstError(status, CloseDevice());
  capture_internal::RetainFirstError(status, ReleaseSlots());
  userptr_submitted_ = false;
  return status;
}

void CaptureSession::Impl::PublishStopTerminal(CaptureLoopResult result) {
  if (terminal_published_.load(std::memory_order_acquire)) {
    return;
  }
  terminal_storage_->identity = active_identity();
  terminal_storage_->kind = result.kind;
  terminal_storage_->status = std::move(result.status);
  terminal_storage_->final_stats = snapshot_stats();
  terminal_storage_->streamoff_skipped =
      result.teardown == CaptureTeardownDisposition::kNoStreamOrDeviceLost;
  std::shared_ptr<const CaptureStopTerminal> immutable = terminal_storage_;
  terminal_.store(std::move(immutable), std::memory_order_release);
  terminal_published_.store(true, std::memory_order_release);
  static_cast<void>(mmltk::common::io::signal_event_fd(terminal_event_fd_.get()));
  // Listener consumers must be able to take the terminal when awakened. A
  // pre-publication notification can be consumed before this owner exits,
  // leaving an event-driven consumer asleep with no subsequent wake.
  NotifyFilledFramePublished();
  NotifyState();
}

void CaptureSession::Impl::RequestProducerStop() noexcept {
  stop_requested_.store(true, std::memory_order_release);
  producer_stop_.request_stop();
  shutdown_.store(true, std::memory_order_release);
}

void CaptureSession::Impl::ReportCameraFault(const std::string& message) {
  camera_fault_.store(true, std::memory_order_release);
  SetLastError(message);
  static_cast<void>(mmltk::common::io::signal_event_fd(stop_event_fd_.get()));
}

void CaptureSession::Impl::ResetStats() {
  VisitCounters([](auto member, AtomicCounter counter) {
    counter.store(0, member == &CaptureStats::usb_corrupt_frames ? std::memory_order_seq_cst
                                                                 : std::memory_order_release);
  });
}

void CaptureSession::Impl::ClearLastError() {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(error_mutex_);
    changed = !last_error_.empty();
    last_error_.clear();
  }
  if (changed) {
    NotifyState();
  }
}

void CaptureSession::Impl::SetLastError(const std::string& message) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(error_mutex_);
    changed = last_error_ != message;
    last_error_ = message;
  }
  if (changed) {
    NotifyState();
  }
}

void CaptureSession::Impl::set_state_listener(std::function<void()> listener) {
  store_listener(state_listener_, std::move(listener));
}

void CaptureSession::Impl::set_filled_frame_listener(std::function<void()> listener) {
  store_listener(filled_frame_listener_, std::move(listener));
}

void CaptureSession::Impl::NotifyState() const noexcept {
  const std::shared_ptr<const std::function<void()>> listener =
      state_listener_.load(std::memory_order_acquire);
  if (listener == nullptr || !*listener) {
    return;
  }
  try {
    (*listener)();
  } catch (...) {
    return;
  }
}

CaptureSession::CaptureSession(CaptureConfig config)
    : owner_(std::make_unique<OwnerHandle>(std::move(config))) {
}

CaptureSession::~CaptureSession() = default;
CaptureSession::CaptureSession(CaptureSession&&) noexcept = default;
CaptureSession& CaptureSession::operator=(CaptureSession&&) noexcept = default;

CaptureSessionStartResult CaptureSession::start() {
  if (owner_->thread.joinable()) {
    return {.status = MakeStatus(StatusCode::kAlreadyRunning,
                                 "capture owner thread has not been finalized")};
  }
  CaptureSessionStartResult admission{};
  try {
    admission = owner_->state->prepare_start();
  } catch (const std::exception& error) {
    return {.status = MakeStatus(StatusCode::kInternalError,
                                 std::string("failed to prepare capture owner: ") + error.what())};
  } catch (...) {
    return {.status = MakeStatus(StatusCode::kInternalError, "failed to prepare capture owner")};
  }
  if (!admission.running()) {
    return admission;
  }
  try {
    const std::shared_ptr<Impl> state = owner_->state;
    owner_->thread = std::thread([state] { state->capture_owner_main(); });
  } catch (const std::exception& error) {
    owner_->state->cancel_prepared_start();
    return {.status =
                MakeStatus(StatusCode::kInternalError,
                           std::string("failed to start capture owner thread: ") + error.what())};
  } catch (...) {
    owner_->state->cancel_prepared_start();
    return {.status =
                MakeStatus(StatusCode::kInternalError, "failed to start capture owner thread")};
  }
  return admission;
}

Status CaptureSession::request_stop(const CaptureSessionIdentity identity) {
  return owner_->state->request_stop(identity);
}

int CaptureSession::stop_terminal_event_fd() const noexcept {
  return owner_ != nullptr ? owner_->state->stop_terminal_event_fd() : -1;
}

std::shared_ptr<const CaptureStopTerminal> CaptureSession::try_take_stop_terminal() noexcept {
  return owner_ != nullptr ? owner_->state->try_take_stop_terminal() : nullptr;
}

Status CaptureSession::finalize_stop(const std::shared_ptr<const CaptureStopTerminal>& terminal) {
  Status status = owner_->state->validate_finalize(terminal);
  if (!status.ok()) {
    return status;
  }
  if (!owner_->thread.joinable()) {
    return MakeStatus(StatusCode::kNotRunning, "capture owner thread is not joinable");
  }
  if (owner_->thread.get_id() == std::this_thread::get_id()) {
    return MakeStatus(StatusCode::kNotReady, "capture owner cannot finalize itself");
  }
  try {
    owner_->thread.join();
  } catch (const std::exception& error) {
    return MakeStatus(StatusCode::kInternalError,
                      std::string("failed to finalize capture owner thread: ") + error.what());
  }
  owner_->state->mark_finalized();
  return Status::Ok();
}

Status CaptureSession::set_capture_region(CaptureRegion region) {
  return owner_->state->set_capture_region(region);
}

CaptureRegion CaptureSession::snapshot_capture_region() const {
  return owner_->state->snapshot_capture_region();
}

void CaptureSession::Impl::set_rate_cap(SourceRate rate) {
  rate = rate.normalized_cap();
  if (requested_rate_.exchange(rate) != rate)
    static_cast<void>(common::io::signal_event_fd(completion_event_fd_.get()));
}

SourceCadence CaptureSession::cadence() const noexcept {
  return owner_->state->cadence();
}

bool CaptureSession::running() const noexcept {
  return owner_->state->running();
}

std::uint64_t CaptureSession::consumer_drops() const noexcept {
  return owner_->state->consumer_drops();
}

void CaptureSession::set_rate_cap(SourceRate rate) {
  owner_->state->set_rate_cap(rate);
}

CaptureFormatInfo CaptureSession::snapshot_format() const {
  return owner_->state->snapshot_format();
}

Status CaptureSession::try_take_filled(FilledCaptureSlotLease* out_lease) {
  return owner_->state->try_take_filled(out_lease);
}

cudaError_t CaptureSession::wait_for_pixels(const FilledCaptureSlotLease& lease,
                                            cudaStream_t downstream) const noexcept {
  return owner_->state->wait_for_pixels(lease, downstream);
}

Status CaptureSession::mark_h2d_completion_pending(const FilledCaptureSlotLease& lease) {
  return owner_->state->mark_h2d_completion_pending(lease);
}

Status CaptureSession::return_after_h2d(FilledCaptureSlotLease&& lease) noexcept {
  return owner_->state->return_after_h2d(std::move(lease));
}

Status CaptureSession::retire_unconfirmed_h2d(FilledCaptureSlotLease&& lease,
                                              cudaError_t failure) noexcept {
  return owner_->state->retire_unconfirmed_h2d(std::move(lease), failure);
}

Status CaptureSession::report_failure(const CaptureSessionIdentity identity,
                                      Status failure) noexcept {
  return owner_->state->report_failure(identity, std::move(failure));
}

CaptureStats CaptureSession::snapshot_stats() const {
  return owner_->state->snapshot_stats();
}

std::string CaptureSession::last_error() const {
  return owner_->state->last_error();
}

void CaptureSession::set_state_listener(std::function<void()> listener) {
  owner_->state->set_state_listener(std::move(listener));
}

void CaptureSession::set_filled_frame_listener(std::function<void()> listener) {
  owner_->state->set_filled_frame_listener(std::move(listener));
}
}  // namespace mmltk::backend::media::capture
