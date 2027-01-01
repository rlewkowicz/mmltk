#include "capture_session_impl.hpp"
#include "common/io/event_fd.h"
#include "capture_session.h"
#include <cuda_runtime_api.h>
#include <linux/videodev2.h>
#include "common/io/poll.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::capture {
/// Ownership phases checked before V4L2 returns and capture read settlement.
using capture_internal::CaptureSlotPhase;
/// Map a named slot phase to the value held by its atomic state.
using capture_internal::CaptureSlotPhaseValue;
/// Create diagnostics for failed readiness and dequeue operations.
using capture_internal::MakeErrnoStatus;
/// Explain rejected read transitions and invalid buffer observations.
using capture_internal::MakeStatus;
/// Timestamp capture receipt and publication work in monotonic nanoseconds.
using capture_internal::NowNs;

namespace {
/// Accept settlement only for active reads or reads awaiting asynchronous completion.
bool can_return_host_read(std::uint32_t phase) noexcept {
  return phase == CaptureSlotPhaseValue(CaptureSlotPhase::kH2dActive) ||
         phase == CaptureSlotPhaseValue(CaptureSlotPhase::kCompletionPending);
}
}  // namespace

CaptureSession::Impl::CaptureReadyResult CaptureSession::Impl::WaitForCaptureReady() {
  if (camera_fault_.load(std::memory_order_acquire))
    return CaptureReadyResult::kCameraError;
  pollfd descriptors[3]{
    {.fd = fd_, .events = static_cast<short>(POLLIN | POLLPRI), .revents = 0},
    {.fd = stop_event_fd_.get(), .events = POLLIN, .revents = 0},
    {.fd = completion_event_fd_.get(), .events = POLLIN, .revents = 0},
  };
  const int result = mmltk::common::io::poll_descriptors(descriptors, active_readiness_ ? 0 : -1);
  if (result == 0)
    return CaptureReadyResult::kIdle;
  if (result < 0) {
    ReportCameraFault(
        MakeErrnoStatus(StatusCode::kInternalError, "poll capture descriptors").message);
    return CaptureReadyResult::kCameraError;
  }
  if ((descriptors[2].revents & POLLIN) != 0) {
    mmltk::common::io::drain_event_fd(completion_event_fd_.get());
    return CaptureReadyResult::kCompletionReady;
  }
  if ((descriptors[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0) {
    mmltk::common::io::drain_event_fd(stop_event_fd_.get());
    return stop_requested_.load(std::memory_order_acquire) ? CaptureReadyResult::kStopRequested
                                                           : CaptureReadyResult::kCameraError;
  }
  const short camera = descriptors[0].revents;
  if ((camera & (POLLHUP | POLLNVAL)) != 0) {
    ReportCameraFault("capture camera descriptor hung up");
    return CaptureReadyResult::kCameraHangup;
  }
  if ((camera & POLLERR) != 0) {
    ReportCameraFault("capture camera descriptor reported an error");
    return CaptureReadyResult::kCameraError;
  }
  return (camera & (POLLIN | POLLPRI)) != 0 ? CaptureReadyResult::kFrameReady
                                            : CaptureReadyResult::kCameraError;
}

CaptureSession::Impl::DequeueResult CaptureSession::Impl::TryDequeueBuffer(
    v4l2_buffer* const output, Status* const error, std::uint64_t& received_ns) {
  if (output == nullptr) {
    if (error != nullptr)
      *error = MakeStatus(StatusCode::kInvalidArgument, "capture dequeue output is null");
    return DequeueResult::kCameraError;
  }
  *output = {};
  output->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  output->memory = V4L2_MEMORY_USERPTR;
  if (DeviceIoctl(VIDIOC_DQBUF, output) == -1) {
    if (errno == EAGAIN)
      return DequeueResult::kNotReady;
    const Status status = MakeErrnoStatus(StatusCode::kInternalError, "VIDIOC_DQBUF");
    if (error != nullptr)
      *error = status;
    ReportCameraFault(status.message);
    Counter(&CaptureStats::frames_dropped).fetch_add(1U, std::memory_order_relaxed);
    return DequeueResult::kCameraError;
  }
  received_ns = NowNs();
  Counter(&CaptureStats::dequeued_v4l2_buffers).fetch_add(1U, std::memory_order_relaxed);
  Counter(&CaptureStats::bytes_captured).fetch_add(output->bytesused, std::memory_order_relaxed);
  UpdateSequenceStats(output->sequence);
  return DequeueResult::kDequeued;
}

void CaptureSession::Impl::UpdateSequenceStats(const std::uint32_t sequence) {
  if (last_sequence_.has_value() && sequence > *last_sequence_ + 1U)
    Counter(&CaptureStats::sequence_gaps)
        .fetch_add(sequence - *last_sequence_ - 1U, std::memory_order_relaxed);
  last_sequence_ = sequence;
}

std::optional<std::uint32_t> CaptureSession::Impl::ResolveHostSlotIndex(
    const v4l2_buffer& buffer) const {
  const auto matches = [&](std::uint32_t index) {
    return reinterpret_cast<unsigned long>(frame_pages_.data(index)) == buffer.m.userptr &&
           frame_pages_.wire_bytes() == buffer.length;
  };
  if (buffer.index < slots_.size() && matches(buffer.index))
    return buffer.index;
  for (std::uint32_t index = 0; index < slots_.size(); ++index)
    if (matches(index))
      return index;
  return std::nullopt;
}

CaptureSession::Impl::CaptureLoopResult CaptureSession::Impl::CaptureLoop() {
  for (;;) {
    if (stop_requested_.load(std::memory_order_acquire))
      return StopRequestedResult();
    if (const auto cap = requested_rate_.load(); cap != applied_rate_) {
      if (auto status = ApplyRateCap(cap); !status.ok())
        return {.kind = CaptureStopKind::kCameraError,
                .status = std::move(status),
                .teardown = CaptureTeardownDisposition::kRequeueThenStreamOff};
    }
    const CaptureReadyResult ready = WaitForCaptureReady();
    if (ready == CaptureReadyResult::kIdle)
      continue;
    if (ready == CaptureReadyResult::kCompletionReady) {
      CaptureTeardownDisposition teardown = CaptureTeardownDisposition::kRequeueThenStreamOff;
      returns_pending_.store(false, std::memory_order_release);
      const Status requeued = RequeueCompletedSlots(&teardown);
      if (!requeued.ok())
        return {.kind = CaptureStopKind::kOwnerFailure, .status = requeued, .teardown = teardown};
      continue;
    }
    if (ready == CaptureReadyResult::kStopRequested)
      return StopRequestedResult();
    if (ready == CaptureReadyResult::kCameraHangup)
      return {.kind = CaptureStopKind::kCameraHangup,
              .status = MakeStatus(StatusCode::kNoDevice, last_error()),
              .teardown = CaptureTeardownDisposition::kNoStreamOrDeviceLost};
    if (ready == CaptureReadyResult::kCameraError)
      return {.kind = CaptureStopKind::kCameraError,
              .status = MakeStatus(StatusCode::kInternalError, last_error()),
              .teardown = CaptureTeardownDisposition::kNoStreamOrDeviceLost};
    const auto poll_return_ns = common::logging::enabled(spdlog::level::trace) ? NowNs() : 0;
    bool published = false;
    const auto terminal = DrainV4l2(poll_return_ns, published);
    if (published)
      NotifyFilledFramePublished();
    if (terminal)
      return *terminal;
  }
}

std::optional<CaptureSession::Impl::CaptureLoopResult> CaptureSession::Impl::DrainV4l2(
    std::uint64_t poll_return_ns, bool& published) {
  for (std::size_t index = 0; index < slots_.size(); ++index) {
    if (stop_requested_.load(std::memory_order_acquire))
      return StopRequestedResult();
    if (returns_pending_.load(std::memory_order_acquire) || requested_rate_.load() != applied_rate_)
      break;
    v4l2_buffer buffer{};
    Status error = Status::Ok();
    std::uint64_t received_ns{};
    const DequeueResult dequeued = TryDequeueBuffer(&buffer, &error, received_ns);
    if (dequeued == DequeueResult::kNotReady)
      break;
    if (dequeued == DequeueResult::kCameraError)
      return CaptureLoopResult{.kind = CaptureStopKind::kCameraError,
                               .status = std::move(error),
                               .teardown = CaptureTeardownDisposition::kNoStreamOrDeviceLost};
    const Status handled = HandleDequeuedBuffer(buffer, received_ns, poll_return_ns, published);
    if (!handled.ok())
      return CaptureLoopResult{
        .kind = camera_fault_.load(std::memory_order_acquire) ? CaptureStopKind::kCameraError
                                                              : CaptureStopKind::kOwnerFailure,
        .status = handled,
        .teardown = camera_fault_.load(std::memory_order_acquire)
                        ? CaptureTeardownDisposition::kNoStreamOrDeviceLost
                        : CaptureTeardownDisposition::kOwnerRetainThenStreamOff};
  }
  return {};
}

Status CaptureSession::Impl::HandleDequeuedBuffer(const v4l2_buffer& buffer,
                                                  const std::uint64_t received_ns,
                                                  const std::uint64_t poll_return_ns,
                                                  bool& published) {
  const auto index = ResolveHostSlotIndex(buffer);
  if (!index.has_value()) {
    const Status failure =
        MakeStatus(StatusCode::kInternalError, "unable to match dequeued USERPTR buffer");
    ReportCameraFault(failure.message);
    Counter(&CaptureStats::frames_dropped).fetch_add(1U, std::memory_order_relaxed);
    return failure;
  }
  SlotPool::Slot& slot = slots_[*index];
  if (slot.phase.load(std::memory_order_acquire) !=
      CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued)) {
    const Status failure =
        MakeStatus(StatusCode::kInternalError, "dequeued USERPTR slot has conflicting custody");
    ReportCameraFault(failure.message);
    Counter(&CaptureStats::frames_dropped).fetch_add(1U, std::memory_order_relaxed);
    return failure;
  }
  slot.phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending),
                   std::memory_order_release);
  const std::size_t valid = std::min<std::size_t>(buffer.bytesused, format_.size_image);
  if (valid == 0U) {
    Counter(&CaptureStats::empty_frames_dropped).fetch_add(1U, std::memory_order_relaxed);
    Counter(&CaptureStats::frames_dropped).fetch_add(1U, std::memory_order_relaxed);
    return QueueV4l2Buffer(*index, true);
  }
  auto* pixels = frame_pages_.pixels(*index);
  const bool short_frame = !jpeg_ && valid < format_.size_image;
  const auto usable = [&] {
    if ((buffer.flags & V4L2_BUF_FLAG_ERROR) != 0 || buffer.bytesused > format_.size_image)
      return false;
    if (jpeg_) {
      const auto& layout = slots_.layout();
      return jpeg_->decode_jpeg_bgr({frame_pages_.data(*index), valid}, layout.region.width,
                                    layout.region.height, {pixels, layout.pixels.bytes});
    }
    if (!short_frame || format_.pixel_format != V4L2_PIX_FMT_NV12)
      return true;
    const std::size_t stride = format_.bytes_per_line;
    return valid >= stride * (format_.height + format_.height / 2 - 1) + format_.width;
  }();
  if (usable)
    slots_.record_arrival(index, received_ns, config.arrival, received_ns);
  const bool admitted = rate_limit_.admit();
  common::logging::observe("capture", spdlog::level::trace, [&](auto& log) {
    log.trace(
        R"({{"event":"live.camera.dequeued","session":{},"device_sequence":{},"slot":{},"bytes_used":{},"capacity":{},"flags":{},"mjpeg":{},"usable":{},"rate_admitted":{}}})",
        active_identity().session, buffer.sequence, *index, buffer.bytesused, format_.size_image,
        buffer.flags, jpeg_.has_value(), usable, admitted);
  });
  if (!admitted) {
    Counter(&CaptureStats::frames_dropped).fetch_add(1U, std::memory_order_relaxed);
    return QueueV4l2Buffer(*index, true);
  }
  if (short_frame && (buffer.flags & V4L2_BUF_FLAG_ERROR) == 0)
    Counter(&CaptureStats::short_frames).fetch_add(1U, std::memory_order_relaxed);
  if (!usable) {
    Counter(&CaptureStats::frames_dropped).fetch_add(1U, std::memory_order_relaxed);
    return QueueV4l2Buffer(*index, true);
  }
  if (short_frame)
    std::memset(pixels + valid, 0, format_.size_image - valid);
  std::uint64_t produced_ns{};
  if ((buffer.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC &&
      buffer.timestamp.tv_sec >= 0 && buffer.timestamp.tv_usec >= 0 &&
      buffer.timestamp.tv_usec < 1'000'000) {
    const auto seconds = static_cast<std::uint64_t>(buffer.timestamp.tv_sec);
    // Reject missing, future, or unrepresentable timestamps rather than inventing
    // a capture duration from the time userspace happened to dequeue the frame.
    if (seconds <= received_ns / 1'000'000'000ULL) {
      const auto stamp =
          seconds * 1'000'000'000ULL + static_cast<std::uint64_t>(buffer.timestamp.tv_usec) * 1000;
      if (stamp && stamp <= received_ns)
        produced_ns = stamp;
    }
  }
  std::unique_lock lock(filled_mutex_);
  const auto result = slots_.publish(
      *index, produced_ns, short_frame, [&] { return pixels; },
      [&](std::uint32_t displaced) {
        lock.unlock();
        slots_.observe_replacement(config.observe_replacement, displaced, *index);
        auto status = QueueV4l2Buffer(displaced, true);
        lock.lock();
        return status;
      });
  if (result.outcome == SlotPool::Publication::Failed)
    return result.status;
  if (!Publishes(result.outcome))
    lock.unlock();
  const bool accepted = AccountPublication(result.outcome, transport_, [&] {
    common::logging::observe("capture", spdlog::level::trace, [&](auto& log) {
      log.trace(
          R"({{"event":"live.camera.published","session":{},"frame":{},"device_sequence":{},"poll_return_ns":{},"dequeued_ns":{},"published_ns":{},"v4l2_timestamp_ns":{},"timestamp_flags":{},"active_host_reads":{},"slot":{},"captured_bytes":{}}})",
          active_identity().session, slot.sequence(), buffer.sequence, poll_return_ns, received_ns,
          NowNs(), produced_ns, buffer.flags, slots_.checked_out(), *index, valid);
    });
  });
  if (!accepted)
    return QueueV4l2Buffer(*index, true);
  published = true;
  return Status::Ok();
}

Status CaptureSession::Impl::RequeueCompletedSlots(CaptureTeardownDisposition* const teardown) {
  // CLEANUP-IGNORE: The shared argument guard and empty status precede distinct requeue and teardown settlement algorithms.
  if (teardown == nullptr)
    return MakeStatus(StatusCode::kInvalidArgument, "capture teardown disposition is null");
  Status first_failure = Status::Ok();
  for (auto& slot : slots_.slots()) {
    if (slot.phase.load(std::memory_order_acquire) !=
        CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending))
      continue;
    if (usb_ || *teardown != CaptureTeardownDisposition::kRequeueThenStreamOff) {
      slot.phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kOwnerRetained),
                       std::memory_order_release);
      continue;
    }
    const Status status = QueueV4l2Buffer(slot.index(), true);
    if (!status.ok()) {
      first_failure = status;
      *teardown = CaptureTeardownDisposition::kOwnerRetainThenStreamOff;
    }
  }
  return first_failure;
}

Status CaptureSession::Impl::SettleSlotsBeforeTeardown(CaptureTeardownDisposition* const teardown) {
  // CLEANUP-IGNORE: The shared argument guard and empty status precede distinct requeue and teardown settlement algorithms.
  if (teardown == nullptr)
    return MakeStatus(StatusCode::kInvalidArgument, "capture teardown disposition is null");
  Status first_failure = Status::Ok();
  std::unique_lock lock(filled_mutex_);
  slots_.withdraw();
  for (;;) {
    const auto reads_before_requeue = slots_.checked_out();
    lock.unlock();
    const Status requeued = RequeueCompletedSlots(teardown);
    if (first_failure.ok() && !requeued.ok())
      first_failure = requeued;
    lock.lock();
    bool settled = true;
    for (const auto& slot : slots_.slots()) {
      const std::uint32_t phase = slot.phase.load(std::memory_order_acquire);
      if (phase != CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued) &&
          phase != CaptureSlotPhaseValue(CaptureSlotPhase::kOwnerRetained) &&
          phase != CaptureSlotPhaseValue(CaptureSlotPhase::kQuarantined)) {
        settled = false;
        break;
      }
    }
    if (settled)
      return first_failure;
    // Admission is closed. A return during the unlocked QBUF scan may have made an earlier slot ready.
    settlement_changed_.wait(lock, [&] { return slots_.checked_out() != reads_before_requeue; });
  }
}

Status CaptureSession::Impl::try_take_filled(FilledCaptureSlotLease* const output) {
  if (output == nullptr)
    return MakeStatus(StatusCode::kInvalidArgument, "output lease is null");
  if (output->valid())
    return MakeStatus(StatusCode::kInvalidArgument, "output lease still owns a capture slot");
  std::lock_guard lock(filled_mutex_);
  if (shutdown_.load(std::memory_order_acquire))
    return {StatusCode::kNotReady, "capture admission is closed"};
  auto status = slots_.take(*output);
  if (status.ok())
    Counter(&CaptureStats::h2d_frames_admitted).fetch_add(1, std::memory_order_relaxed);
  return status;
}

CaptureSession::Impl::SlotPool::Slot* CaptureSession::Impl::FindLeaseSlot(
    const FilledCaptureSlotLease& lease) const noexcept {
  if (!lease.valid() || lease.identity() != active_identity() || !lease_slots_available_ ||
      lease.slot() >= slots_.size())
    return nullptr;
  auto* slot = &slots_[lease.slot()];
  return slot->data() == lease.data() ? slot : nullptr;
}

Status CaptureSession::Impl::mark_h2d_completion_pending(const FilledCaptureSlotLease& lease) {
  std::lock_guard lock(filled_mutex_);
  auto* slot = FindLeaseSlot(lease);
  if (!slot || slot->sequence() != lease.sequence())
    return {StatusCode::kInvalidArgument, {}};
  std::uint32_t expected = CaptureSlotPhaseValue(CaptureSlotPhase::kH2dActive);
  if (!slot->phase.compare_exchange_strong(
          expected, CaptureSlotPhaseValue(CaptureSlotPhase::kCompletionPending),
          std::memory_order_acq_rel, std::memory_order_acquire))
    return MakeStatus(StatusCode::kNotReady, "capture slot is not H2D active");
  return Status::Ok();
}

Status CaptureSession::Impl::return_after_h2d(FilledCaptureSlotLease&& lease) noexcept {
  const auto identity = lease.identity();
  {
    std::lock_guard lock(filled_mutex_);
    auto* slot = FindLeaseSlot(lease);
    if (!slot)
      return MakeStatus(StatusCode::kInvalidArgument,
                        "capture lease does not name the active slot");
    if (slot->sequence() != lease.sequence())
      return MakeStatus(StatusCode::kInvalidArgument, "capture lease sequence is stale");
    const auto phase = slot->phase.load(std::memory_order_acquire);
    if (can_return_host_read(phase)) {
      slots_.finish_read(*slot);
      Counter(&CaptureStats::h2d_frames_completed).fetch_add(1U, std::memory_order_relaxed);
    } else if (phase != CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending))
      return {StatusCode::kNotReady, {}};
    returns_pending_.store(true, std::memory_order_release);
  }
  FilledCaptureSlotLeaseAuthority::Consume(lease);
  if (shutdown_.load(std::memory_order_acquire))
    settlement_changed_.notify_one();
  if (!mmltk::common::io::signal_event_fd(completion_event_fd_.get())) {
    Status failure{StatusCode::kInternalError, "failed to signal completed capture slot"};
    static_cast<void>(report_failure(identity, failure));
    return failure;
  }
  return Status::Ok();
}

Status CaptureSession::Impl::retire_unconfirmed_h2d(FilledCaptureSlotLease&& lease,
                                                    cudaError_t failure) noexcept {
  SlotPool::Slot* slot;
  {
    std::lock_guard lock(filled_mutex_);
    slot = FindLeaseSlot(lease);
    if (!slot || failure == cudaSuccess)
      return MakeStatus(StatusCode::kInvalidArgument,
                        "unproved H2D does not name an active capture read");
    const auto phase = slot->phase.load(std::memory_order_acquire);
    if (slot->sequence() != lease.sequence() || !can_return_host_read(phase))
      return MakeStatus(StatusCode::kInvalidArgument,
                        "unproved H2D differs from the active capture lease");
    // Stop must wait for both quarantine installation and delivery of its cause to this run.
    slot->phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kQuarantining),
                      std::memory_order_release);
  }
  auto status = capture_internal::MakeCudaStatus(
      failure, transport_ == CaptureTransport::V4l2 ? "unconfirmed camera H2D"
                                                    : "unconfirmed USB device-frame read");
  const auto identity = lease.identity();
  if (auto source = lease.take_source(); source.lease)
    source.lease.Quarantine(failure);
  QuarantinePixels(slot->index(), failure);
  FilledCaptureSlotLeaseAuthority::Consume(lease);
  auto delivered = report_failure(identity, std::move(status));
  {
    std::lock_guard lock(filled_mutex_);
    slots_.finish_read(*slot, CaptureSlotPhase::kQuarantined);
  }
  settlement_changed_.notify_one();
  return delivered;
}

void CaptureSession::Impl::RetainFirstFailure(const CaptureSessionIdentity identity,
                                              Status failure) noexcept {
  if (failure.ok())
    return;
  std::lock_guard lock(failure_mutex_);
  if (!first_failure_.has_value())
    first_failure_.emplace(PhysicalFailure{.identity = identity, .status = std::move(failure)});
}

Status CaptureSession::Impl::FirstFailure() const {
  std::lock_guard lock(failure_mutex_);
  return first_failure_.has_value() ? first_failure_->status : Status::Ok();
}

Status CaptureSession::Impl::report_failure(const CaptureSessionIdentity identity,
                                            Status failure) noexcept {
  if (!identity.valid() || identity != active_identity() ||
      finalized_.load(std::memory_order_acquire))
    return MakeStatus(StatusCode::kInvalidArgument,
                      "physical failure does not name the active capture owner");
  if (terminal_published_.load(std::memory_order_acquire))
    return MakeStatus(StatusCode::kNotReady, "capture terminal is already immutable");
  if (failure.ok())
    failure = MakeStatus(StatusCode::kInternalError, "empty physical capture failure");
  RetainFirstFailure(identity, std::move(failure));
  RequestProducerStop();
  const bool stop_signaled = mmltk::common::io::signal_event_fd(stop_event_fd_.get());
  const bool completion_signaled = mmltk::common::io::signal_event_fd(completion_event_fd_.get());
  if (!stop_signaled && !completion_signaled) {
    Status wake_failure = MakeStatus(StatusCode::kInternalError,
                                     "failed to signal capture owner after physical failure");
    RetainFirstFailure(identity, wake_failure);
    return wake_failure;
  }
  return Status::Ok();
}

CaptureSession::Impl::CaptureLoopResult CaptureSession::Impl::StopRequestedResult() const {
  Status failure = FirstFailure();
  return !failure.ok()
             ? CaptureLoopResult{.kind = CaptureStopKind::kOwnerFailure,
                                 .status = std::move(failure),
                                 .teardown = CaptureTeardownDisposition::kRequeueThenStreamOff}
             : CaptureLoopResult{.kind = CaptureStopKind::kRequested,
                                 .status = Status::Ok(),
                                 .teardown = CaptureTeardownDisposition::kRequeueThenStreamOff};
}

void CaptureSession::Impl::NotifyFilledFramePublished() {
  const auto listener = filled_frame_listener_.load(std::memory_order_acquire);
  if (listener != nullptr && *listener) {
    try {
      (*listener)();
    } catch (...) {
    }
  }
}
}  // namespace mmltk::backend::media::capture
