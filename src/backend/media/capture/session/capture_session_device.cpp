#include "capture_session_impl.hpp"
#include "detail/usb_video.h"
#include "detail/v4l2_formats.h"
#include "capture_session.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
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
#include <filesystem>
#include <functional>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <cuda.h>
#include <exception>
#include <string>
#include <utility>

namespace mmltk::backend::media::capture {
/// Slot custody states used when submitting driver buffers.
using capture_internal::CaptureSlotPhase;
/// Storage width of a decoded BGR24 pixel for device layout checks.
using capture_internal::kBgr3BytesPerPixel;
/// Translate device initialization and pinned-memory cleanup failures to capture status.
using capture_internal::MakeCudaStatus;
/// Preserve the failing device operation and its errno explanation.
using capture_internal::MakeErrnoStatus;
/// Describe unsupported device capabilities and buffer preparation failures.
using capture_internal::MakeStatus;
/// Issue the default device operation with interrupted-call retry.
using capture_internal::Xioctl;

Status CaptureSession::Impl::InitializeCuda() {
  const cudaError_t set_device_status = cudaSetDevice(config.cuda_device_index);
  if (set_device_status != cudaSuccess) {
    return MakeCudaStatus(set_device_status, "cudaSetDevice");
  }
  const cudaError_t init_status = cudaFree(nullptr);
  if (init_status != cudaSuccess) {
    return MakeCudaStatus(init_status, "cuda runtime initialization");
  }
  return Status::Ok();
}

int CaptureSession::Impl::DeviceIoctl(const unsigned long request, void* const argument) noexcept {
  return config.device_api.ioctl != nullptr
             ? config.device_api.ioctl(config.device_api.context, fd_, request, argument)
             : Xioctl(fd_, request, argument);
}

Status CaptureSession::Impl::OpenDevice() {
  fd_ = open(config.device_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd_ < 0) {
    const auto error = errno;
    auto status = MakeErrnoStatus(
        error == EACCES || error == EPERM ? StatusCode::kPermissionDenied : StatusCode::kNoDevice,
        ("open " + config.device_path).c_str(), error);
    if (error == ENODEV) {
      struct stat selected{}, devices{}, current{};
      if (!::lstat(config.device_path.c_str(), &selected) && S_ISCHR(selected.st_mode) &&
          major(selected.st_rdev) == 81 && !::stat("/sys/dev/char", &devices) &&
          S_ISDIR(devices.st_mode) &&
          ::lstat(std::format("/sys/dev/char/81:{}", minor(selected.st_rdev)).c_str(), &current) <
              0 &&
          errno == ENOENT)
        status.absence = PhysicalAbsence::Camera;
    }
    return status;
  }
  return Status::Ok();
}

Status CaptureSession::Impl::CloseDevice() {
  if (fd_ == -1) {
    return Status::Ok();
  }
  const int closing_fd = fd_;
  fd_ = -1;
  if (::close(closing_fd) != 0) {
    return MakeErrnoStatus(StatusCode::kInternalError, "close capture device");
  }
  return Status::Ok();
}

std::string CaptureConfig::usb_mode(const CaptureFormatInfo& f, std::uint32_t interval) const {
  return std::format("{}/{}/{}/{}x{}:{}:{}:{}:{}:{}:{}:{}", f.link.usb_path,
                     f.link.speed_mbps.value_or(0), hdmi_mode, f.width, f.height, f.pixel_format,
                     f.bytes_per_line, f.colorspace, f.ycbcr_encoding, f.quantization,
                     f.transfer_function, interval);
}

Status CaptureSession::Impl::ConfigureDevice() {
  if (!config.selection.valid_order())
    return MakeStatus(StatusCode::kUnsupported, "unsupported clean capture order");
  const auto device = inspect_video_device(fd_, config.device_path, config.device_api);
  {
    std::lock_guard lock(filled_mutex_);
    link_ = device.link;
  }
  if (device.availability != VideoDeviceAvailability::Available)
    return MakeStatus(StatusCode::kUnsupported, config.device_path +
                                                    " does not provide accessible single-plane "
                                                    "V4L2 streaming capture (BGR, NV12 or MJPEG)");
  if (transport_ == CaptureTransport::UsbVramDma) {
    v4l2_dv_timings input{};
    if (DeviceIoctl(VIDIOC_QUERY_DV_TIMINGS, &input) == 0) {
      if (input.type != V4L2_DV_BT_656_1120 || !input.bt.width || !input.bt.height ||
          !input.bt.pixelclock)
        return MakeStatus(StatusCode::kUnsupported, "USB DMA input timing is incomplete");
      config.hdmi_mode =
          std::format("{}x{}:{}:{}", std::uint32_t(input.bt.width), std::uint32_t(input.bt.height),
                      std::uint64_t(input.bt.pixelclock), std::uint32_t(input.bt.interlaced));
      std::lock_guard lock(filled_mutex_);
      config.active_hdmi = true;
    } else if (errno == ENOTTY || errno == ENODATA || errno == EINVAL) {
      // Devices such as the 4K X expose signal status only after the
      // supervisor owns the USB control interface. Check it before streaming.
      config.query_usb_input = true;
    } else if (config.automatic_camera) {
      const auto error = errno;
      std::lock_guard lock(filled_mutex_);
      config.transport_refusal =
          error == ENOLINK ? "No active HDMI signal"
                           : "HDMI timing query failed with errno " + std::to_string(error);
      transport_ = CaptureTransport::V4l2;
    } else {
      if (errno == ENOLINK)
        return {StatusCode::kNoDevice, "USB DMA input has no active HDMI signal",
                PhysicalAbsence::HdmiSignal};
      if (errno == ENOLCK)
        return MakeStatus(StatusCode::kUnsupported, "USB DMA HDMI signal is unstable");
      return MakeErrnoStatus(StatusCode::kUnsupported, "USB DMA HDMI timing query");
    }
  }
  Status status = ConfigureCaptureFormat();
  if (status.code == StatusCode::kUnsupported && config.automatic_camera &&
      transport_ == CaptureTransport::UsbVramDma) {
    {
      std::lock_guard lock(filled_mutex_);
      config.transport_refusal = status.message;
      transport_ = CaptureTransport::V4l2;
    }
    config.camera.proof.reset();
    config.query_usb_input = false;
    status = ConfigureCaptureFormat();
  }
  if (!status.ok()) {
    return status;
  }
  {
    std::lock_guard lock(filled_mutex_);
    // This card emits bottom-up BGR; NV12 and other cameras retain their native top-down order.
    bottom_up_ =
        device.name.starts_with("Elgato 4K X") && format_.pixel_format == V4L2_PIX_FMT_BGR24;
  }
  status = ConfigureFrameRateAndBuffers();
  if (status.ok() && transport_ == CaptureTransport::UsbVramDma && config.automatic_camera &&
      !config.query_usb_input) {
    const auto rate = negotiated_rate_.load();
    if (!rate.numerator)
      return MakeStatus(StatusCode::kUnsupported, "camera DMA has no negotiated rate");
    const auto ticks = usb_video_ticks(rate);
    if (!ticks)
      return MakeStatus(StatusCode::kUnsupported, "camera DMA rate is unrepresentable");
    auto& decision = config.camera.decision;
    if (!decision.admitted || !config.camera.proof || !config.camera.proof->current()) {
      std::lock_guard lock(filled_mutex_);
      config.transport_refusal = "Camera DMA mode or proof changed before streaming";
      transport_ = CaptureTransport::V4l2;
    } else
      decision.capability.identity.negotiated_format = config.usb_mode(snapshot_format(), ticks);
  }
  if (status.ok() && transport_ == CaptureTransport::V4l2) {
    CaptureInputTiming input{};
    if (read_video_usb_input_timing(fd_, config.device_api, input) == 0) {
      std::lock_guard lock(filled_mutex_);
      config.input_timing = input;
      config.active_hdmi = true;
    }
  }
  return status;
}

Status CaptureSession::Impl::ConfigureCaptureFormat() {
  // A direct session must choose from uncompressed UVC modes on this link.
  // V4L2 still owns selection until the supervisor takes both interfaces.
  const bool direct = transport_ != CaptureTransport::V4l2;
  if (direct) {
    const auto speed = link_.speed_mbps.value_or(0);
    if (link_.usb_path.empty() || speed <= 0 || speed > UINT32_MAX)
      return MakeStatus(StatusCode::kUnsupported, "direct capture requires a measured USB link");
    const UsbVideoLimits limits{config.width, config.height, static_cast<unsigned>(speed),
                                transport_};
    const auto error = select_usb_video_mode(
        std::filesystem::path("/sys/bus/usb/devices") / link_.usb_path, limits, usb_mode_);
    if (error)
      return MakeErrnoStatus(StatusCode::kUnsupported, "select uncompressed USB video mode", error);
  }
  const auto width = direct ? usb_mode_.width : config.width;
  const auto height = direct ? usb_mode_.height : config.height;
  // Exact requested geometry wins on V4L2, then the first supported format
  // in color preference order. Compressed frames have no direct route.
  v4l2_format format{};
  bool committed = false;
  // Some fixed-format drivers omit TRY_FMT. Use the same preference order
  // with S_FMT only when probing was unavailable, before requesting buffers.
  for (const auto operation : {VIDIOC_TRY_FMT, VIDIOC_S_FMT}) {
    bool probed = false;
    for (const auto pixel_format : capture_internal::v4l2_formats) {
      if (direct && pixel_format != usb_mode_.fourcc)
        continue;
      v4l2_format candidate{};
      candidate.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      candidate.fmt.pix.width = width;
      candidate.fmt.pix.height = height;
      candidate.fmt.pix.pixelformat = pixel_format;
      candidate.fmt.pix.field = V4L2_FIELD_NONE;
      if (DeviceIoctl(operation, &candidate) < 0) {
        if (errno == EINVAL || errno == ENOTTY)
          continue;
        return MakeErrnoStatus(StatusCode::kUnsupported,
                               operation == VIDIOC_TRY_FMT ? "VIDIOC_TRY_FMT" : "VIDIOC_S_FMT");
      }
      probed = true;
      const auto& p = candidate.fmt.pix;
      if (p.pixelformat != pixel_format || !p.width || !p.height || p.width > width ||
          p.height > height)
        continue;
      if (p.width == width && p.height == height) {
        format = candidate;
        committed = operation == VIDIOC_S_FMT;
        break;
      }
      if (!direct && !format.type)
        format = candidate;
    }
    if (probed)
      break;
  }
  if (!format.type)
    return MakeStatus(StatusCode::kUnsupported,
                      "no supported capture mode fits the requested geometry");
  const auto requested_format = format.fmt.pix.pixelformat;
  if (!committed && DeviceIoctl(VIDIOC_S_FMT, &format) == -1) {
    return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_S_FMT");
  }
  if (format.fmt.pix.pixelformat != requested_format)
    return MakeStatus(StatusCode::kUnsupported, "driver changed the selected capture pixel format");
  const std::uint32_t capture_width = format.fmt.pix.width;
  const std::uint32_t capture_height = format.fmt.pix.height;
  if (direct && (capture_width != width || capture_height != height ||
                 format.fmt.pix.sizeimage != usb_mode_.frame_bytes))
    return MakeStatus(StatusCode::kUnsupported, "driver changed the selected USB video geometry");
  if (!capture_width || !capture_height || capture_width > config.width ||
      capture_height > config.height)
    return MakeStatus(StatusCode::kUnsupported,
                      "camera negotiated dimensions outside the fixed capture buffer capacity");
  const bool nv12 = requested_format == V4L2_PIX_FMT_NV12;
  const bool mjpeg = requested_format == V4L2_PIX_FMT_MJPEG;
  if (nv12 && ((capture_width | capture_height) & 1U))
    return MakeStatus(StatusCode::kUnsupported, "NV12 capture requires even dimensions");
  const std::size_t minimum_line_bytes =
      static_cast<std::size_t>(capture_width) * (nv12 ? 1 : kBgr3BytesPerPixel);
  const std::size_t stride =
      mjpeg ? format.fmt.pix.bytesperline
            : std::max<std::size_t>(format.fmt.pix.bytesperline, minimum_line_bytes);
  std::size_t bytes = format.fmt.pix.sizeimage;
  if (!mjpeg)
    bytes = std::max(bytes, stride * (static_cast<std::size_t>(capture_height) +
                                      (nv12 ? capture_height / 2 : 0)));
  if (!bytes || bytes > UINT32_MAX ||
      (mjpeg && minimum_line_bytes * capture_height > UINT32_MAX - bytes))
    return MakeStatus(StatusCode::kUnsupported, "camera returned invalid capture buffer capacity");
  SourceRate maximum{};
  if (auto status = ReadMaximumRate(format, &maximum); !status.ok())
    return status;
  source_rate_enumerated_ = maximum.numerator != 0;
  source_rate_.store(maximum);
  {
    std::lock_guard lock(filled_mutex_);
    format_ = {.transport_refusal = {},
               .width = capture_width,
               .height = capture_height,
               .bytes_per_line = static_cast<std::uint32_t>(stride),
               .pixel_format = requested_format,
               .colorspace = format.fmt.pix.colorspace,
               .ycbcr_encoding = format.fmt.pix.ycbcr_enc,
               .quantization = format.fmt.pix.quantization,
               .transfer_function = format.fmt.pix.xfer_func,
               .size_image = bytes};
  }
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
      if (errno == EINVAL || errno == ENOTTY)
        return {};
      return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_ENUM_FRAMEINTERVALS");
    }
    const bool discrete = interval.type == V4L2_FRMIVAL_TYPE_DISCRETE;
    if (transport_ != CaptureTransport::V4l2 && !discrete &&
        interval.type != V4L2_FRMIVAL_TYPE_STEPWISE &&
        interval.type != V4L2_FRMIVAL_TYPE_CONTINUOUS)
      return MakeStatus(StatusCode::kUnsupported,
                        "VIDIOC_ENUM_FRAMEINTERVALS returned an unknown USB interval type");
    const auto fraction = discrete ? interval.discrete : interval.stepwise.min;
    const auto rate = SourceRate::from(fraction.denominator, fraction.numerator);
    if (transport_ != CaptureTransport::V4l2 && !rate.numerator)
      return MakeStatus(StatusCode::kUnsupported,
                        "VIDIOC_ENUM_FRAMEINTERVALS returned an invalid USB frame interval");
    if (faster_rate(rate, *maximum))
      *maximum = rate;
    if (!discrete)
      break;
  }
  return {};
}

Status CaptureSession::Impl::ApplyRateCap(SourceRate cap) {
  const auto source = source_rate_.load();
  SourceRate target = cap.numerator ? cap : source;
  if (transport_ != CaptureTransport::V4l2) {
    // G_PARM samples the current setting. Only enumeration constrains the
    // descriptor intervals available for this frame on the measured link.
    target = usb_video_request(usb_mode_, source_rate_enumerated_ ? source : SourceRate{}, cap);
    if (!target.numerator)
      return MakeStatus(StatusCode::kUnsupported,
                        "no USB frame interval satisfies the link and source limits");
  } else if (source.numerator && faster_rate(target, source))
    target = source;
  v4l2_streamparm parm{};
  parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (target.numerator)
    parm.parm.capture.timeperframe = {target.denominator, target.numerator};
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
    if (!source_rate_.load().numerator)
      source_rate_.store(rate);
  } else if (errno != EINVAL && errno != ENOTTY)
    return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_G_PARM");
  applied_rate_ = {};
  rate_limit_.configure({}, {});
  const auto cap = requested_rate_.load();
  const auto target = cap.numerator ? cap : source_rate_.load();
  if (transport_ != CaptureTransport::V4l2 || cap.numerator ||
      (target.numerator && target != negotiated_rate_.load()))
    if (auto status = ApplyRateCap(cap); !status.ok())
      return status;
  v4l2_requestbuffers req{};
  req.count = config.v4l2_buffer_count;
  req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  req.memory = V4L2_MEMORY_USERPTR;
  if (DeviceIoctl(VIDIOC_REQBUFS, &req) == -1) {
    return MakeErrnoStatus(StatusCode::kUnsupported, "VIDIOC_REQBUFS");
  }
  if (req.count == 0U) {
    return MakeStatus(StatusCode::kUnsupported, "device returned zero USERPTR buffers");
  }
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
  if (!streaming_.load(std::memory_order_acquire) || fd_ == -1) {
    return Status::Ok();
  }
  v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  const int streamoff_rc = DeviceIoctl(VIDIOC_STREAMOFF, &type);
  streaming_.store(false, std::memory_order_release);
  if (streamoff_rc == -1) {
    return MakeErrnoStatus(StatusCode::kInternalError, "VIDIOC_STREAMOFF");
  }
  return Status::Ok();
}

Status CaptureSession::Impl::PrepareSlots() {
  {
    std::lock_guard lock(filled_mutex_);
    slots_.configure(actual_v4l2_buffer_count_,
                     SlotPool::Layout::for_pixels(active_identity(), format_, transport_));
  }
  if (transport_ == CaptureTransport::V4l2) {
    try {
      if (format_.pixel_format == V4L2_PIX_FMT_MJPEG)
        jpeg_.emplace();
      frame_pages_.allocate(transport_, false, slots_.size(), format_.size_image,
                            jpeg_ ? slots_.layout().pixels.bytes : 0);
    } catch (const std::exception& e) {
      return MakeStatus(StatusCode::kInternalError, e.what());
    }
  }
  return {};
}

void capture_internal::CaptureFramePages::allocate(CaptureTransport route, bool registered_ring,
                                                   std::uint32_t slots, std::size_t frame_bytes,
                                                   std::size_t decoded_bytes) {
  if (route == CaptureTransport::UsbVramDma || route == CaptureTransport::UsbGdrRows ||
      (route != CaptureTransport::V4l2 && registered_ring))
    return;
  decoded_offset_ = decoded_bytes ? (frame_bytes + 63) & ~std::size_t{63} : 0;
  pages_.reserve(slots);
  for (std::uint32_t i = 0; i < slots; ++i) {
    auto pages = frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
    pages->ensure_bytes(decoded_bytes ? decoded_offset_ + decoded_bytes : frame_bytes);
    pages_.push_back({std::move(pages)});
  }
  wire_bytes_ = decoded_bytes ? frame_bytes : registered_bytes_per_slot();
}

std::uint8_t* capture_internal::CaptureFramePages::data(std::uint32_t slot) const noexcept {
  return static_cast<std::uint8_t*>(pages_[slot].storage->data());
}

std::size_t capture_internal::CaptureFramePages::registered_bytes_per_slot() const noexcept {
  return pages_.empty() ? 0 : pages_.front().storage->capacity_bytes();
}

std::uint64_t capture_internal::CaptureFramePages::lock_resident() {
  std::uint64_t bytes = 0;
  for (auto& page : pages_) {
    page.storage->lock_resident_pages();
    bytes += page.storage->capacity_bytes();
  }
  return bytes;
}

void capture_internal::CaptureFramePages::quarantine(std::uint32_t slot,
                                                     cudaError_t failure) noexcept {
  auto& page = pages_[slot];
  if (!page.quarantined) {
    page.storage->Quarantine(failure);
    page.quarantined = true;
  }
}

void capture_internal::CaptureFramePages::quarantine_all(cudaError_t failure) noexcept {
  for (std::uint32_t i = 0; i < pages_.size(); ++i)
    quarantine(i, failure);
}

Status capture_internal::CaptureFramePages::release(const CaptureDeviceApi& device) {
  Status status{};
  for (std::uint32_t i = 0; i < pages_.size(); ++i) {
    if (pages_[i].quarantined)
      continue;
    const auto released = pages_[i].storage->ReleaseSettled();
    if (released != CUDA_SUCCESS)
      RetainFirstError(status, MakeCudaStatus(static_cast<cudaError_t>(released),
                                              "release capture local registered storage"));
    else if (device.host_storage_released)
      device.host_storage_released(device.context, i);
  }
  pages_.clear();
  wire_bytes_ = decoded_offset_ = 0;
  return status;
}

Status CaptureSession::Impl::ReleaseSlots() {
  jpeg_.reset();
  auto status = frame_pages_.release(config.device_api);
  std::lock_guard lock(filled_mutex_);
  slots_.configure(0, {});
  return status;
}

Status CaptureSession::Impl::QueueAllV4l2Buffers() {
  for (std::uint32_t slot_index = 0; slot_index < slots_.size(); ++slot_index) {
    Status status = QueueV4l2Buffer(slot_index, false);
    if (!status.ok()) {
      return status;
    }
  }
  return Status::Ok();
}

int CaptureSession::Impl::TryQueueV4l2Buffer(const std::uint32_t slot_index) noexcept {
  if (fd_ < 0 || slot_index >= slots_.size()) {
    return EBADF;
  }
  v4l2_buffer buf{};
  buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  buf.memory = V4L2_MEMORY_USERPTR;
  buf.index = slot_index;
  buf.m.userptr = reinterpret_cast<unsigned long>(frame_pages_.data(slot_index));
  const std::size_t capture_buffer_bytes = frame_pages_.wire_bytes();
  if (capture_buffer_bytes > std::numeric_limits<decltype(buf.length)>::max()) {
    return EOVERFLOW;
  }
  buf.length = static_cast<decltype(buf.length)>(capture_buffer_bytes);
  if (DeviceIoctl(VIDIOC_QBUF, &buf) == -1) {
    return errno != 0 ? errno : EIO;
  }
  userptr_submitted_ = true;
  Counter(&CaptureStats::queued_v4l2_buffers).fetch_add(1, std::memory_order_relaxed);
  return 0;
}

Status CaptureSession::Impl::QueueV4l2Buffer(const std::uint32_t slot_index,
                                             const bool record_requeue_failure) {
  const int error_number = TryQueueV4l2Buffer(slot_index);
  if (error_number != 0) {
    Status status = MakeErrnoStatus(StatusCode::kInternalError, "VIDIOC_QBUF", error_number);
    if (slot_index < slots_.size())
      slots_[slot_index].phase.store(
          capture_internal::CaptureSlotPhaseValue(CaptureSlotPhase::kOwnerRetained),
          std::memory_order_release);
    if (record_requeue_failure) {
      Counter(&CaptureStats::requeue_failures).fetch_add(1, std::memory_order_relaxed);
      SetLastError(status.message);
      static_cast<void>(report_failure(active_identity(), status));
    }
    return status;
  }
  slots_[slot_index].phase.store(
      capture_internal::CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued),
      std::memory_order_release);
  return Status::Ok();
}
}  // namespace mmltk::backend::media::capture
