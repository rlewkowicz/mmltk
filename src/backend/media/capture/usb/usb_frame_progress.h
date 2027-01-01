#pragma once
#include "backend/media/capture/detail/usb_capture.h"
#include "backend/media/capture/session/capture_slot_pool.h"
#include "backend/media/capture/detail/arrival_rate_limit.h"
#include "usb_rgb_writers.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mmltk::backend::media::capture {
/// Tracks the writer obligations of one USB destination until publication or safe reuse. Reuse and
/// publication require physical completion of every accepted write.
class UsbFrameProgress final {
public:
  /// Reports whether the destination can leave the assembly stage.
  enum class Result {
    /// No sealed image can retire yet, including while physical reads remain outstanding.
    Pending,
    /// A settled but invalid or unadmitted image can be reused.
    Dropped,
    /// A sealed eligible image has no remaining writers and may be published.
    Complete
  };

  /// Begin a fresh image only when the previous destination has retired.
  bool begin() noexcept {
    if (active_)
      return false;
    active_ = true;
    sealed_ = false;
    eligible_ = true;
    return true;
  }

  /// Check whether the destination is still assigned to an image.
  bool active() const noexcept { return active_; }

  /// Check whether the current image remains eligible for publication.
  bool eligible() const noexcept { return eligible_; }

  /// Count a range before exposing its source and destination to a writer.
  void admit_range() noexcept { pending_.fetch_add(1, std::memory_order_relaxed); }

  /// Remove one accepted range after completion or rollback of a refused offer.
  void release_range() noexcept { pending_.fetch_sub(1, std::memory_order_acq_rel); }

  /// Permanently disqualify the current frame while preserving outstanding writer obligations.
  void invalidate() noexcept { eligible_ = false; }

  /// Close input for this image and combine its validity with prior admission failures.
  void seal(bool valid) noexcept {
    sealed_ = true;
    eligible_ &= valid;
  }

  /// Release a sealed destination only after all accepted ranges have completed.
  Result retire() noexcept {
    if (!active_ || !sealed_ || pending_.load(std::memory_order_acquire))
      return Result::Pending;
    active_ = false;
    return eligible_ ? Result::Complete : Result::Dropped;
  }

private:
  /// Atomic count of ranges still held by physical writers.
  std::atomic<unsigned> pending_{};
  /// Indicates the destination cannot be assigned to a new image.
  bool active_{};
  /// Marks the boundary after which no more ranges will be submitted.
  bool sealed_{};
  /// Latches invalidation or rate rejection until the next image begins.
  bool eligible_{};
};

/// Coordinates ordered USB parsing, writer dispatch and request recycling on the readiness thread.
/// Writers release ranges only after their backend reports physical completion.
template <class Output>
class UsbCaptureFrames final {
public:
  /// Physical destination pool shared with the capture session.
  using SlotPool = capture_internal::CaptureSlotPool;

  /// Borrow the output owner, slot state and admission controls for the full parser lifetime.
  UsbCaptureFrames(Output& output, SlotPool& slots, std::mutex& publication_mutex,
                   const std::atomic<bool>& shutdown, ArrivalRateLimit& rate_limit,
                   const SourceArrivalListener& arrival)
      : output_(output),
        slots_(slots),
        publication_mutex_(publication_mutex),
        shutdown_(shutdown),
        rate_limit_(rate_limit),
        arrival_(arrival) {}

  /// Suppress further frame reporting and admission during parser retirement.
  void close_input() noexcept { input_closed_ = true; }

  /// Allocate per-slot progress and select row or channel partitioning for the given byte pitch.
  void configure(std::size_t count, std::size_t rows, std::size_t stride, bool channels) {
    count_ = count;
    rows_ = rows;
    stride_ = stride;
    channels_ = channels;
    progress_ = std::make_unique<UsbFrameProgress[]>(count);
  }

  /// Attach a caller-owned work queue to a valid writer lane.
  void writer(unsigned lane, usb_writer* queue) { queues_[lane] = queue; }

  /// Expose decoder callbacks borrowing this coordinator until the parser is released.
  usb_frame_sink sink() {
    return {this,
            [](void* p) { return static_cast<UsbCaptureFrames*>(p)->begin(); },
            [](void* p, unsigned r, std::size_t off, const std::uint8_t* bytes, std::size_t n) {
              static_cast<UsbCaptureFrames*>(p)->pixels(r, off, bytes, n);
            },
            [](void* p, bool valid, const usb_frame_clock* clock) {
              static_cast<UsbCaptureFrames*>(p)->end(valid, *clock);
            },
            [](void* p, std::size_t bytes, unsigned depth, bool ok, bool copied) {
              return static_cast<UsbCaptureFrames*>(p)->output_.reaped(bytes, depth, ok, copied);
            },
            [](void* p, std::uint64_t stamp) {
              auto* frames = static_cast<UsbCaptureFrames*>(p);
              frames->delivered_ = stamp;
              frames->output_.delivered(stamp);
            }};
  }

  /// Check whether any writer still reads a given ring entry.
  bool reading(unsigned request) const {
    return readers_[request].load(std::memory_order_acquire) != 0;
  }

  /// Detect outstanding request-backed work across the entire ring.
  bool busy() const {
    return std::ranges::any_of(
        readers_, [](const auto& n) { return n.load(std::memory_order_acquire) != 0; });
  }

  /// Release one request borrow and its matching destination range after the physical read.
  void release(const usb_pixel_work& work) {
    readers_[work.request].fetch_sub(1, std::memory_order_release);
    progress_[work.slot].release_range();
  }

  /// Resubmit unborrowed requests, reap at most one ring depth and publish settled images,
  /// returning any transport error.
  int drain(usb_capture* transport) {
    unsigned busy = 0;
    for (unsigned i = 0; i < held_.size(); ++i) {
      if (!held_[i])
        continue;
      if (reading(i)) {
        ++busy;
        continue;
      }
      if (int error = usb_capture_resubmit(transport, i))
        return error;
      held_[i] = false;
    }
    for (unsigned n = 0; n < USB_CAPTURE_DEPTH; ++n) {
      congested_ = busy >= USB_CAPTURE_DEPTH - 8;
      unsigned request{};
      int error = usb_capture_reap(transport, &request);
      if (error == EAGAIN)
        break;
      if (error)
        return error;
      if (reading(request)) {
        held_[request] = true;
        ++busy;
      } else if ((error = usb_capture_resubmit(transport, request)))
        return error;
    }
    publish_ready();
    return 0;
  }

  /// Cancel, drain readers and restart only for a new interval, returning ECANCELED when the wait
  /// is withdrawn.
  int change_rate(usb_capture* transport, usb_file file, usb_video_mode& mode,
                  std::uint32_t numerator, std::uint32_t denominator, auto wait_reader) {
    const auto interval = usb_video_interval(&mode, numerator, denominator);
    if (interval == mode.interval)
      return 0;
    if (int err = usb_capture_cancel(transport))
      return err;
    while (busy())
      if (!wait_reader())
        return ECANCELED;
    if (int err = usb_capture_rearm(transport))
      return err;
    rearmed();
    auto next = mode;
    next.interval = interval;
    if (int err = usb_video_commit(file, &next))
      return err;
    if (int err = usb_capture_start(transport, next.payload_bytes))
      return err;
    mode = next;
    return 0;
  }

  /// Clear deferred resubmissions after ring reset and retire any settled frames.
  void rearmed() {
    held_.fill(false);
    congested_ = false;
    publish_ready();
  }

  /// Publish complete settled destinations while admission is open, throwing on slot ownership
  /// conflicts.
  void publish_ready() {
    for (unsigned i = 0; i < count_; ++i) {
      const auto result = progress_[i].retire();
      if (result == UsbFrameProgress::Result::Pending)
        continue;
      const bool complete = result == UsbFrameProgress::Result::Complete;
      output_.writers_settled(i, complete);
      if (!complete)
        continue;
      std::lock_guard lock(publication_mutex_);
      if (shutdown_.load(std::memory_order_acquire))
        continue;
      const auto published = slots_.publish(
          i, 0, false, [&] { return output_.frame_pixels(i); },
          [](std::uint32_t) { return Status::Ok(); });
      if (!published.status.ok())
        throw std::runtime_error(published.status.message);
      output_.published(published.outcome);
    }
  }

private:
  /// Reserve a writable destination if possible and report whether its device clock should be
  /// sampled.
  bool begin() {
    ingress_ = delivered_;
    current_.reset();
    for (unsigned i = 0; i < count_; ++i) {
      if (progress_[i].active() || !slots_.writable(i) || !output_.acquire(i))
        continue;
      progress_[i].begin();
      current_ = i;
      return output_.sampled(i);
    }
    return false;
  }

  /// Splits padded rows for channel alignment, charging writer and ring borrows before submission
  /// and invalidating rejected frames.
  void pixels(unsigned request, std::size_t offset, const std::uint8_t* bytes, std::size_t count) {
    if (!current_ || !progress_[*current_].eligible())
      return;
    auto& progress = progress_[*current_];
    if (congested_) {
      progress.invalidate();
      return;
    }
    const auto first = offset;
    std::size_t offered = 0;
    while (count) {
      const auto part =
          channels_ && stride_ % 3 ? std::min(count, stride_ - offset % stride_) : count;
      for (unsigned lane = 0; lane < queues_.size(); ++lane) {
        usb_pixel_work work{};
        work.request = request;
        work.slot = *current_;
        if (!usb_writer_range(&work, lane, channels_, rows_, stride_, offset, bytes, part))
          continue;
        progress.admit_range();
        readers_[request].fetch_add(1, std::memory_order_relaxed);
        if (!usb_writer_offer(queues_[lane], &work)) {
          release(work);
          progress.invalidate();
          output_.offered(*current_, request, first, offered);
          return;
        }
        offered += work.count;
      }
      bytes += part;
      offset += part;
      count -= part;
    }
    output_.offered(*current_, request, first, offered);
  }

  /// Observe valid arrivals before rate filtering, then seal the active destination with its
  /// admission outcome.
  void end(bool valid, const usb_frame_clock& clock) {
    const bool eligible = current_ && progress_[*current_].eligible();
    bool admitted = false;
    if (!input_closed_) {
      if (valid)
        slots_.record_arrival(current_, capture_internal::NowNs(), arrival_, ingress_);
      admitted = valid && rate_limit_.admit();
      output_.frame_ended(current_, eligible, valid, admitted, clock);
    }
    if (current_)
      progress_[*current_].seal(admitted);
    current_.reset();
  }

  /// Borrowed transport owner providing storage, observations and settlement callbacks.
  Output& output_;
  /// Shared slot table supplying write candidates and receiving completed images.
  SlotPool& slots_;
  /// Lock coordinating publication with consumer acquisition and shutdown.
  std::mutex& publication_mutex_;
  /// External gate preventing settled images from entering a closing session.
  const std::atomic<bool>& shutdown_;
  /// Ingress schedule applied at valid frame boundaries.
  ArrivalRateLimit& rate_limit_;
  /// Borrowed listener receiving usable images even when no destination is available.
  const SourceArrivalListener& arrival_;
  /// Reap timestamp in nanoseconds of the request currently being decoded.
  std::uint64_t delivered_{};
  /// First contributing delivery time retained in nanoseconds for the current frame.
  std::uint64_t ingress_{};
  /// Suppresses normal end-of-frame callbacks after closure begins.
  bool input_closed_{};
  /// Configured number of destination progress records.
  std::size_t count_{};
  /// Physical row count including any additional chroma rows.
  std::size_t rows_{};
  /// Byte pitch used to partition ranges and account for row padding.
  std::size_t stride_{};
  /// Selects strided color lanes instead of contiguous row bands.
  bool channels_{};
  /// Blocks pixel offers when at least 24 of the 32 ring entries are held by readers during a
  /// drain.
  bool congested_{};
  /// Selected slot for the open image, absent if no writable slot was available.
  std::optional<unsigned> current_;
  /// Tracks sealing and outstanding ranges independently for each destination.
  std::unique_ptr<UsbFrameProgress[]> progress_;
  /// Borrowed queues used to dispatch each lane’s share of incoming pixels.
  std::array<usb_writer*, USB_WRITER_COUNT> queues_{};
  /// Per-request reader counts guarding against early resubmission.
  std::array<std::atomic<unsigned>, USB_CAPTURE_DEPTH> readers_{};
  /// Reaped request indices awaiting the final writer release.
  std::array<bool, USB_CAPTURE_DEPTH> held_{};
};
}  // namespace mmltk::backend::media::capture
