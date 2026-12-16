#include "detail/capture_session_impl.hpp"
#include "src/backend/media/capture/capture_session.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/common/system/numa_memory.h"
#include "src/common/system/execution_policy.h"
#include <cuda_runtime_api.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
namespace mmltk::backend::media::capture {
using capture_internal::CaptureSlotPhase;
using capture_internal::kBgr3BytesPerPixel;
using capture_internal::kBgr3V4l2PixelFormat;
using capture_internal::MakeCudaStatus;
using capture_internal::MakeErrnoStatus;
using capture_internal::MakeStatus;
using capture_internal::Xioctl;
Status CaptureSession::Impl::InitializeCuda() {
 const cudaError_t set_device_status = cudaSetDevice(config.cuda_device_index);
 if (set_device_status != cudaSuccess) { return MakeCudaStatus(set_device_status, "cudaSetDevice"); }
 const cudaError_t init_status = cudaFree(nullptr);
 if (init_status != cudaSuccess) { return MakeCudaStatus(init_status, "cuda runtime initialization"); }
 return Status::Ok();
}
int CaptureSession::Impl::DeviceIoctl(const unsigned long request, void* const argument) noexcept {
 return config.device_api.ioctl != nullptr ? config.device_api.ioctl(config.device_api.context, fd_, request, argument) : Xioctl(fd_, request, argument);
}
Status CaptureSession::Impl::OpenDevice() {
 fd_ = open(config.device_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
 if (fd_ < 0) {
  const auto error = errno;
  auto status = MakeErrnoStatus(error == EACCES || error == EPERM ? StatusCode::kPermissionDenied : StatusCode::kNoDevice, ("open " + config.device_path).c_str(), error);
  if (error == ENODEV) {
   struct stat selected{}, devices{}, current{};
   if (!::lstat(config.device_path.c_str(), &selected) && S_ISCHR(selected.st_mode) && major(selected.st_rdev) == 81 && !::stat("/sys/dev/char", &devices) && S_ISDIR(devices.st_mode) &&
       ::lstat(std::format("/sys/dev/char/81:{}", minor(selected.st_rdev)).c_str(), &current) < 0 && errno == ENOENT)
    status.absence = PhysicalAbsence::Camera;
  }
  return status;
 }
 return Status::Ok();
}
Status CaptureSession::Impl::CloseDevice() {
 if (fd_ == -1) { return Status::Ok(); }
 const int closing_fd = fd_;
 fd_ = -1;
 if (::close(closing_fd) != 0) { return MakeErrnoStatus(StatusCode::kInternalError, "close capture device"); }
 return Status::Ok();
}
std::string CaptureConfig::usb_mode(const CaptureFormatInfo& f, std::uint32_t interval) const {
 return std::format("{}/{}/{}/{}x{}:{}:{}:{}:{}:{}:{}:{}", f.link.usb_path, f.link.speed_mbps.value_or(0), hdmi_mode, f.width, f.height, f.pixel_format, f.bytes_per_line, f.colorspace,
  f.ycbcr_encoding, f.quantization, f.transfer_function, interval);
}
Status CaptureSession::Impl::ConfigureDevice() {
 if (!config.selection.valid_order()) return MakeStatus(StatusCode::kUnsupported, "unsupported clean capture order");
 const auto device = inspect_video_device(fd_, config.device_path, config.device_api);
 {
  std::lock_guard lock(filled_mutex_);
  link_ = device.link;
 }
 if (device.availability != VideoDeviceAvailability::Available)
  return MakeStatus(StatusCode::kUnsupported, config.device_path + " does not provide accessible single-plane NV12 or BGR streaming capture");
 if (transport_ == CaptureTransport::UsbVramDma) {
  v4l2_dv_timings input{};
  if (DeviceIoctl(VIDIOC_QUERY_DV_TIMINGS, &input) == 0) {
   if (input.type != V4L2_DV_BT_656_1120 || !input.bt.width || !input.bt.height || !input.bt.pixelclock) return MakeStatus(StatusCode::kUnsupported, "USB DMA input timing is incomplete");
   config.hdmi_mode = std::format("{}x{}:{}:{}", std::uint32_t(input.bt.width), std::uint32_t(input.bt.height), std::uint64_t(input.bt.pixelclock), std::uint32_t(input.bt.interlaced));
   std::lock_guard lock(filled_mutex_);
   config.active_hdmi = true;
  } else if (config.automatic_camera) {
   const auto error = errno;
   std::lock_guard lock(filled_mutex_);
   config.transport_refusal = error == ENOLINK ? "No active HDMI signal" : "HDMI timing query failed with errno " + std::to_string(error);
   transport_ = CaptureTransport::V4l2;
  } else if (errno != ENOTTY && errno != ENODATA && errno != EINVAL) {
   if (errno == ENOLINK) return {StatusCode::kNoDevice, "USB DMA input has no active HDMI signal", PhysicalAbsence::HdmiSignal};
   if (errno == ENOLCK) return MakeStatus(StatusCode::kUnsupported, "USB DMA HDMI signal is unstable");
   return MakeErrnoStatus(StatusCode::kUnsupported, "USB DMA HDMI timing query");
  } else if (!config.qualification_requested || config.qualification) {
   return MakeStatus(StatusCode::kUnsupported, "qualified USB DMA input timing cannot be reverified");
  }
 }
 Status status = ConfigureCaptureFormat();
 if (!status.ok()) { return status; }
 status = ConfigureFrameRateAndBuffers();
 if (status.ok() && transport_ == CaptureTransport::UsbVramDma && !config.qualification_requested) {
  const auto rate = negotiated_rate_.load();
  if (!rate.numerator) return MakeStatus(StatusCode::kUnsupported, "camera DMA has no negotiated rate");
  const auto ticks = (std::uint64_t{10000000} * rate.denominator + rate.numerator / 2) / rate.numerator;
  if (!ticks || ticks > UINT32_MAX) return MakeStatus(StatusCode::kUnsupported, "camera DMA rate is unrepresentable");
  const auto& decision = config.camera.decision;
  if (!decision.admitted || !config.camera.proof || !config.camera.proof->current() ||
      config.usb_mode(snapshot_format(), static_cast<std::uint32_t>(ticks)) != decision.capability.identity.negotiated_format) {
   if (config.automatic_camera) {
    std::lock_guard lock(filled_mutex_);
    config.transport_refusal = "Camera DMA mode or proof changed before streaming";
    transport_ = CaptureTransport::V4l2;
   } else
    return MakeStatus(StatusCode::kUnsupported, decision.admitted ? "camera DMA mode or proof changed" : decision.capability.reason);
  }
 }
 return status;
}
Status CaptureSession::Impl::ConfigureCaptureFormat() {
 // Prefer full-color RGB/BGR at the requested geometry. NV12 remains the
 // fallback; its higher advertised FPS must not silently change color format.
 v4l2_format best{};
 bool best_exact = false;
 for (const auto pixel_format : {kBgr3V4l2PixelFormat, V4L2_PIX_FMT_NV12}) {
  v4l2_format candidate{};
  candidate.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  candidate.fmt.pix.width = config.width;
  candidate.fmt.pix.height = config.height;
  candidate.fmt.pix.pixelformat = pixel_format;
  candidate.fmt.pix.field = V4L2_FIELD_NONE;
  if (DeviceIoctl(VIDIOC_TRY_FMT, &candidate) < 0) {
   if (errno == EINVAL || errno == ENOTTY) continue;
   return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_TRY_FMT");
  }
  if (candidate.fmt.pix.pixelformat != pixel_format || !candidate.fmt.pix.width || !candidate.fmt.pix.height) continue;
  const bool exact = candidate.fmt.pix.width == config.width && candidate.fmt.pix.height == config.height;
  if (!best.type || (exact && !best_exact)) {
   best = candidate;
   best_exact = exact;
  }
 }
 // Some fixed-format capture drivers omit TRY_FMT. S_FMT remains authoritative.
 v4l2_format format{};
 format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 format.fmt.pix.width = config.width;
 format.fmt.pix.height = config.height;
 format.fmt.pix.pixelformat = kBgr3V4l2PixelFormat;
 format.fmt.pix.field = V4L2_FIELD_NONE;
 if (best.type) format = best;
 const auto requested_format = format.fmt.pix.pixelformat;
 if (DeviceIoctl(VIDIOC_S_FMT, &format) == -1) { return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_S_FMT"); }
 if (format.fmt.pix.pixelformat != requested_format) return MakeStatus(StatusCode::kUnsupported, "driver changed the selected capture pixel format");
 const std::uint32_t capture_width = format.fmt.pix.width;
 const std::uint32_t capture_height = format.fmt.pix.height;
 if (!capture_width || !capture_height || capture_width > config.width || capture_height > config.height)
  return MakeStatus(StatusCode::kUnsupported, "camera negotiated dimensions outside the fixed capture buffer capacity");
 const bool nv12 = requested_format == V4L2_PIX_FMT_NV12;
 if (nv12 && ((capture_width | capture_height) & 1U)) return MakeStatus(StatusCode::kUnsupported, "NV12 capture requires even dimensions");
 const std::size_t minimum_line_bytes = static_cast<std::size_t>(capture_width) * (nv12 ? 1 : kBgr3BytesPerPixel);
 bytes_per_line_ = std::max<std::size_t>(format.fmt.pix.bytesperline, minimum_line_bytes);
 size_image_ = std::max<std::size_t>(format.fmt.pix.sizeimage, bytes_per_line_ * (static_cast<std::size_t>(capture_height) + (nv12 ? capture_height / 2 : 0)));
 if (!size_image_) return MakeStatus(StatusCode::kUnsupported, "camera returned an empty capture buffer capacity");
 SourceRate maximum{};
 if (auto status = ReadMaximumRate(format, &maximum); !status.ok()) return status;
 source_rate_enumerated_ = maximum.numerator != 0;
 source_rate_.store(maximum);
 published_width_.store(capture_width, std::memory_order_release);
 published_height_.store(capture_height, std::memory_order_release);
 published_bytes_per_line_.store(static_cast<std::uint32_t>(bytes_per_line_), std::memory_order_release);
 published_pixel_format_.store(requested_format, std::memory_order_release);
 published_colorspace_.store(format.fmt.pix.colorspace, std::memory_order_release);
 published_ycbcr_encoding_.store(format.fmt.pix.ycbcr_enc, std::memory_order_release);
 published_transfer_function_.store(format.fmt.pix.xfer_func);
 published_quantization_.store(format.fmt.pix.quantization, std::memory_order_release);
 return Status::Ok();
}
Status CaptureSession::Impl::ReadMaximumRate(const v4l2_format& format, SourceRate* maximum) {
 *maximum = {};
 v4l2_frmivalenum interval{};
 interval.pixel_format = format.fmt.pix.pixelformat;
 interval.width = format.fmt.pix.width;
 interval.height = format.fmt.pix.height;
 for (; !stop_requested_.load(std::memory_order_acquire); ++interval.index) {
  if (DeviceIoctl(VIDIOC_ENUM_FRAMEINTERVALS, &interval) < 0) {
   if (errno == EINVAL || errno == ENOTTY) return {};
   return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_ENUM_FRAMEINTERVALS");
  }
  const auto fraction = interval.type == V4L2_FRMIVAL_TYPE_DISCRETE ? interval.discrete : interval.stepwise.min;
  const auto rate = SourceRate::from(fraction.denominator, fraction.numerator);
  if (faster_rate(rate, *maximum)) *maximum = rate;
  if (interval.type != V4L2_FRMIVAL_TYPE_DISCRETE) break;
 }
 return {};
}
Status CaptureSession::Impl::ApplyRateCap(SourceRate cap) {
 const auto source = source_rate_.load();
 SourceRate target = cap.numerator ? cap : source;
 if (source.numerator && faster_rate(target, source)) target = source;
 v4l2_streamparm parm{};
 parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 if (target.numerator) parm.parm.capture.timeperframe = {target.denominator, target.numerator};
 if (DeviceIoctl(VIDIOC_S_PARM, &parm) == 0) {
  const auto interval = parm.parm.capture.timeperframe;
  negotiated_rate_.store(SourceRate::from(interval.denominator, interval.numerator));
 } else if (errno != EINVAL && errno != ENOTTY && errno != EBUSY) {
  return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_S_PARM");
 }
 rate_limit_.configure(cap, negotiated_rate_.load());
 applied_rate_ = cap;
 NotifyState();
 return {};
}
Status CaptureSession::Impl::ConfigureFrameRateAndBuffers() {
 v4l2_streamparm current{};
 current.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 if (DeviceIoctl(VIDIOC_G_PARM, &current) == 0) {
  const auto interval = current.parm.capture.timeperframe;
  const auto rate = SourceRate::from(interval.denominator, interval.numerator);
  negotiated_rate_.store(rate);
  if (!source_rate_.load().numerator) source_rate_.store(rate);
 } else if (errno != EINVAL && errno != ENOTTY)
  return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_G_PARM");
 applied_rate_ = {};
 rate_limit_.configure({}, {});
 const auto cap = requested_rate_.load();
 const auto target = cap.numerator ? cap : source_rate_.load();
 if (cap.numerator || (target.numerator && target != negotiated_rate_.load()))
  if (auto status = ApplyRateCap(cap); !status.ok()) return status;
 v4l2_requestbuffers req{};
 req.count = config.v4l2_buffer_count;
 req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 req.memory = V4L2_MEMORY_USERPTR;
 if (DeviceIoctl(VIDIOC_REQBUFS, &req) == -1) { return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_REQBUFS"); }
 if (req.count == 0U) { return MakeStatus(StatusCode::kUnsupported, "device returned zero USERPTR buffers"); }
 actual_v4l2_buffer_count_ = req.count;
 return Status::Ok();
}
Status CaptureSession::Impl::StartStreaming() {
 v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 if (DeviceIoctl(VIDIOC_STREAMON, &type) == -1) {
  Status status = MakeErrnoStatus(StatusCode::kInternalError, "VIDIOC_STREAMON");
  SetLastError(status.message);
  return status;
 }
 streaming_.store(true, std::memory_order_release);
 return Status::Ok();
}
Status CaptureSession::Impl::StopStreaming() {
 if (!streaming_.load(std::memory_order_acquire) || fd_ == -1) { return Status::Ok(); }
 v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 const int streamoff_rc = DeviceIoctl(VIDIOC_STREAMOFF, &type);
 streaming_.store(false, std::memory_order_release);
 if (streamoff_rc == -1) { return MakeErrnoStatus(StatusCode::kInternalError, "VIDIOC_STREAMOFF"); }
 return Status::Ok();
}
Status CaptureSession::Impl::PrepareSlots() {
 {
  std::lock_guard lock(filled_mutex_);
  slots_.configure(
   actual_v4l2_buffer_count_, {active_identity(), size_image_, bytes_per_line_, published_pixel_format_.load(), {.width = published_width_.load(), .height = published_height_.load()}, transport_});
 }
 if (transport_ == CaptureTransport::V4l2) {
  try {
   frame_pages_.allocate(transport_, false, slots_.size(), size_image_);
  } catch (const std::exception& e) { return MakeStatus(StatusCode::kInternalError, e.what()); }
 }
 return {};
}
void capture_internal::CaptureFramePages::allocate(CaptureTransport route, bool registered_ring, std::uint32_t slots, std::size_t frame_bytes) {
 if (route == CaptureTransport::UsbVramDma || route == CaptureTransport::UsbGdrRows || (route != CaptureTransport::V4l2 && registered_ring)) return;
 pages_.reserve(slots);
 for (std::uint32_t i = 0; i < slots; ++i) {
  auto pages = frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
  pages->ensure_bytes(frame_bytes);
  pages_.push_back({std::move(pages)});
 }
}
std::uint8_t* capture_internal::CaptureFramePages::data(std::uint32_t slot) const noexcept { return static_cast<std::uint8_t*>(pages_[slot].storage->data()); }
std::size_t capture_internal::CaptureFramePages::registered_bytes_per_slot() const noexcept { return pages_.empty() ? 0 : pages_.front().storage->capacity_bytes(); }
std::uint64_t capture_internal::CaptureFramePages::lock_resident() {
 std::uint64_t bytes = 0;
 for (auto& page : pages_) {
  page.storage->lock_resident_pages();
  bytes += page.storage->capacity_bytes();
 }
 return bytes;
}
void capture_internal::CaptureFramePages::quarantine(std::uint32_t slot, cudaError_t failure) noexcept {
 auto& page = pages_[slot];
 if (!page.quarantined) {
  page.storage->Quarantine(failure);
  page.quarantined = true;
 }
}
void capture_internal::CaptureFramePages::quarantine_all(cudaError_t failure) noexcept {
 for (std::uint32_t i = 0; i < pages_.size(); ++i) quarantine(i, failure);
}
Status capture_internal::CaptureFramePages::release(const CaptureDeviceApi& device) {
 Status status{};
 for (std::uint32_t i = 0; i < pages_.size(); ++i) {
  if (pages_[i].quarantined) continue;
  const auto released = pages_[i].storage->ReleaseSettled();
  if (released != CUDA_SUCCESS)
   RetainFirstError(status, MakeCudaStatus(static_cast<cudaError_t>(released), "release capture local registered storage"));
  else if (device.host_storage_released)
   device.host_storage_released(device.context, i);
 }
 pages_.clear();
 return status;
}
Status CaptureSession::Impl::ReleaseSlots() {
 auto status = frame_pages_.release(config.device_api);
 std::lock_guard lock(filled_mutex_);
 slots_.configure(0, {});
 return status;
}
Status CaptureSession::Impl::QueueAllV4l2Buffers() {
 for (std::uint32_t slot_index = 0; slot_index < slots_.size(); ++slot_index) {
  Status status = QueueV4l2Buffer(slot_index, false);
  if (!status.ok()) { return status; }
 }
 return Status::Ok();
}
int CaptureSession::Impl::TryQueueV4l2Buffer(const std::uint32_t slot_index) noexcept {
 if (fd_ < 0 || slot_index >= slots_.size()) { return EBADF; }
 v4l2_buffer buf{};
 buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 buf.memory = V4L2_MEMORY_USERPTR;
 buf.index = slot_index;
 buf.m.userptr = reinterpret_cast<unsigned long>(frame_pages_.data(slot_index));
 const std::size_t capture_buffer_bytes = frame_pages_.registered_bytes_per_slot();
 if (capture_buffer_bytes > std::numeric_limits<decltype(buf.length)>::max()) { return EOVERFLOW; }
 buf.length = static_cast<decltype(buf.length)>(capture_buffer_bytes);
 if (DeviceIoctl(VIDIOC_QBUF, &buf) == -1) { return errno != 0 ? errno : EIO; }
 userptr_submitted_ = true;
 queued_v4l2_buffers_.fetch_add(1, std::memory_order_relaxed);
 return 0;
}
Status CaptureSession::Impl::QueueV4l2Buffer(const std::uint32_t slot_index, const bool record_requeue_failure) {
 const int error_number = TryQueueV4l2Buffer(slot_index);
 if (error_number != 0) {
  Status status = MakeErrnoStatus(StatusCode::kInternalError, "VIDIOC_QBUF", error_number);
  if (slot_index < slots_.size()) slots_[slot_index].phase.store(capture_internal::CaptureSlotPhaseValue(CaptureSlotPhase::kOwnerRetained), std::memory_order_release);
  if (record_requeue_failure) {
   requeue_failures_.fetch_add(1, std::memory_order_relaxed);
   SetLastError(status.message);
   static_cast<void>(report_failure(active_identity(), status));
  }
  return status;
 }
 slots_[slot_index].phase.store(capture_internal::CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued), std::memory_order_release);
 return Status::Ok();
}
}  // namespace mmltk::backend::media::capture
