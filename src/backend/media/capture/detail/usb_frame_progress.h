#pragma once
#include "usb_capture.h"
#include "capture_slot_pool.h"
#include "arrival_rate_limit.h"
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
// The readiness worker opens, invalidates, seals and retires a destination.
// Each physical reader returns its own range independently. A destination
// cannot be reused or published while any accepted write is outstanding.
class UsbFrameProgress final {
public:
 enum class Result { Pending, Dropped, Complete };
 bool begin() noexcept {
  if (active_) return false;
  active_ = true;
  sealed_ = false;
  eligible_ = true;
  return true;
 }
 bool active() const noexcept { return active_; }
 bool eligible() const noexcept { return eligible_; }
 void admit_range() noexcept { pending_.fetch_add(1, std::memory_order_relaxed); }
 void release_range() noexcept { pending_.fetch_sub(1, std::memory_order_acq_rel); }
 void invalidate() noexcept { eligible_ = false; }
 void seal(bool valid) noexcept {
  sealed_ = true;
  eligible_ &= valid;
 }
 Result retire() noexcept {
  if (!active_ || !sealed_ || pending_.load(std::memory_order_acquire)) return Result::Pending;
  active_ = false;
  return eligible_ ? Result::Complete : Result::Dropped;
 }

private:
 std::atomic<unsigned> pending_{};
 bool active_{}, sealed_{}, eligible_{};
};
// Readiness owns parser order, slot selection and resubmission. Writers only
// release the range after their backend reports physical completion.
template <class Output>
class UsbCaptureFrames final {
public:
 using SlotPool = capture_internal::CaptureSlotPool;
 UsbCaptureFrames(Output& output, SlotPool& slots, std::mutex& publication_mutex, const std::atomic<bool>& shutdown, ArrivalRateLimit& rate_limit, const SourceArrivalListener& arrival)
     : output_(output), slots_(slots), publication_mutex_(publication_mutex), shutdown_(shutdown), rate_limit_(rate_limit), arrival_(arrival) {}
 void close_input() noexcept { input_closed_ = true; }
 void configure(std::size_t count, std::size_t rows, std::size_t stride, bool channels) {
  count_ = count;
  rows_ = rows;
  stride_ = stride;
  channels_ = channels;
  progress_ = std::make_unique<UsbFrameProgress[]>(count);
 }
 void writer(unsigned lane, usb_writer* queue) { queues_[lane] = queue; }
 usb_frame_sink sink() {
  return {this, [](void* p) { return static_cast<UsbCaptureFrames*>(p)->begin(); }, [](void* p, unsigned r, std::size_t off, const std::uint8_t* bytes, std::size_t n) {
   static_cast<UsbCaptureFrames*>(p)->pixels(r, off, bytes, n);
  }, [](void* p, bool valid, const usb_frame_clock* clock) { static_cast<UsbCaptureFrames*>(p)->end(valid, *clock); }, [](void* p, std::size_t bytes, unsigned depth, bool ok, bool copied) {
   return static_cast<UsbCaptureFrames*>(p)->output_.reaped(bytes, depth, ok, copied);
  }, [](void* p, std::uint64_t stamp) {
   auto* frames = static_cast<UsbCaptureFrames*>(p);
   frames->delivered_ = stamp;
   frames->output_.delivered(stamp);
  }};
 }
 bool reading(unsigned request) const { return readers_[request].load(std::memory_order_acquire) != 0; }
 bool busy() const {
  return std::ranges::any_of(readers_, [](const auto& n) { return n.load(std::memory_order_acquire) != 0; });
 }
 void release(const usb_pixel_work& work) {
  readers_[work.request].fetch_sub(1, std::memory_order_release);
  progress_[work.slot].release_range();
 }
 int drain(usb_capture* transport) {
  unsigned busy = 0;
  for (unsigned i = 0; i < held_.size(); ++i) {
   if (!held_[i]) continue;
   if (reading(i)) {
    ++busy;
    continue;
   }
   if (int error = usb_capture_resubmit(transport, i)) return error;
   held_[i] = false;
  }
  for (unsigned n = 0; n < USB_CAPTURE_DEPTH; ++n) {
   congested_ = busy >= USB_CAPTURE_DEPTH - 8;
   unsigned request{};
   int error = usb_capture_reap(transport, &request);
   if (error == EAGAIN) break;
   if (error) return error;
   if (reading(request)) {
    held_[request] = true;
    ++busy;
   } else if ((error = usb_capture_resubmit(transport, request)))
    return error;
  }
  publish_ready();
  return 0;
 }
 int change_rate(usb_capture* transport, usb_file file, usb_video_mode& mode, std::uint32_t numerator, std::uint32_t denominator, auto wait_reader) {
  const auto interval = usb_video_interval(&mode, numerator, denominator);
  if (interval == mode.interval) return 0;
  if (int err = usb_capture_cancel(transport)) return err;
  while (busy())
   if (!wait_reader()) return ECANCELED;
  if (int err = usb_capture_rearm(transport)) return err;
  rearmed();
  auto next = mode;
  next.interval = interval;
  if (int err = usb_video_commit(file, &next)) return err;
  if (int err = usb_capture_start(transport, next.payload_bytes)) return err;
  mode = next;
  return 0;
 }
 void rearmed() {
  held_.fill(false);
  congested_ = false;
  publish_ready();
 }
 void publish_ready() {
  for (unsigned i = 0; i < count_; ++i) {
   const auto result = progress_[i].retire();
   if (result == UsbFrameProgress::Result::Pending) continue;
   const bool complete = result == UsbFrameProgress::Result::Complete;
   output_.writers_settled(i, complete);
   if (!complete) continue;
   std::lock_guard lock(publication_mutex_);
   if (shutdown_.load(std::memory_order_acquire)) continue;
   const auto published = slots_.publish(i, 0, false, [&] { return output_.frame_pixels(i); }, [](std::uint32_t) { return Status::Ok(); });
   if (!published.status.ok()) throw std::runtime_error(published.status.message);
   output_.published(published.outcome);
  }
 }

private:
 bool begin() {
  ingress_ = delivered_;
  current_.reset();
  for (unsigned i = 0; i < count_; ++i) {
   if (progress_[i].active() || !slots_.writable(i) || !output_.acquire(i)) continue;
   progress_[i].begin();
   current_ = i;
   return output_.sampled(i);
  }
  return false;
 }
 void pixels(unsigned request, std::size_t offset, const std::uint8_t* bytes, std::size_t count) {
  if (!current_ || !progress_[*current_].eligible()) return;
  auto& progress = progress_[*current_];
  if (congested_) {
   progress.invalidate();
   return;
  }
  const auto first = offset;
  std::size_t offered = 0;
  while (count) {
   const auto part = channels_ && stride_ % 3 ? std::min(count, stride_ - offset % stride_) : count;
   for (unsigned lane = 0; lane < queues_.size(); ++lane) {
    usb_pixel_work work{};
    work.request = request;
    work.slot = *current_;
    if (!usb_writer_range(&work, lane, channels_, rows_, stride_, offset, bytes, part)) continue;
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
 void end(bool valid, const usb_frame_clock& clock) {
  const bool eligible = current_ && progress_[*current_].eligible();
  bool admitted = false;
  if (!input_closed_) {
   if (valid) slots_.record_arrival(current_, capture_internal::NowNs(), arrival_, ingress_);
   admitted = valid && rate_limit_.admit();
   output_.frame_ended(current_, eligible, valid, admitted, clock);
  }
  if (current_) progress_[*current_].seal(admitted);
  current_.reset();
 }
 Output& output_;
 SlotPool& slots_;
 std::mutex& publication_mutex_;
 const std::atomic<bool>& shutdown_;
 ArrivalRateLimit& rate_limit_;
 const SourceArrivalListener& arrival_;
 std::uint64_t delivered_{}, ingress_{};
 bool input_closed_{};
 std::size_t count_{}, rows_{}, stride_{};
 bool channels_{}, congested_{};
 std::optional<unsigned> current_;
 std::unique_ptr<UsbFrameProgress[]> progress_;
 std::array<usb_writer*, USB_WRITER_COUNT> queues_{};
 std::array<std::atomic<unsigned>, USB_CAPTURE_DEPTH> readers_{};
 std::array<bool, USB_CAPTURE_DEPTH> held_{};
};
}  // namespace mmltk::backend::media::capture
