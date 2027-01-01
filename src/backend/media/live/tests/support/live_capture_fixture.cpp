#include "live_capture_fixture.h"
#include "backend/media/capture/tests/support/live_review_pattern.h"
#include <cerrno>
#include <fcntl.h>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <sys/stat.h>
#include <unistd.h>

namespace mmltk::backend::media::live::test_support {
LiveCaptureFixture::LiveCaptureFixture(std::filesystem::path path, std::uint64_t frame_limit,
                                       std::uint32_t pixel_format, bool review_pattern,
                                       bool bottom_up_bgr)
    : path_(std::move(path)),
      pixel_format_(pixel_format),
      frame_limit_(frame_limit),
      review_pattern_(review_pattern),
      bottom_up_bgr_(bottom_up_bgr) {
  if (::mkfifo(path_.c_str(), S_IRUSR | S_IWUSR) != 0)
    throw std::system_error(errno, std::generic_category(), "Live acceptance input FIFO");
}

LiveCaptureFixture::~LiveCaptureFixture() {
  static_cast<void>(::unlink(path_.c_str()));
}

void LiveCaptureFixture::set_jpeg(std::vector<std::uint8_t> jpeg) {
  jpeg_ = std::move(jpeg);
}

mmltk::backend::media::capture::CaptureDeviceApi LiveCaptureFixture::api() noexcept {
  return {this, &Ioctl, nullptr};
}

void LiveCaptureFixture::emit() const {
  const auto fd = ::open(path_.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    throw std::system_error(errno, std::generic_category(), "open Live camera fixture");
  const char ready = 1;
  ssize_t written;
  do {
    written = ::write(fd, &ready, 1);
  } while (written < 0 && errno == EINTR);
  const int failure = written == 1 ? 0 : errno;
  ::close(fd);
  if (failure)
    throw std::system_error(failure, std::generic_category(), "emit Live camera frame");
}

int LiveCaptureFixture::Ioctl(void* context, int fd, unsigned long request,
                              void* argument) noexcept {
  return static_cast<LiveCaptureFixture*>(context)->Invoke(fd, request, argument);
}

int LiveCaptureFixture::Signal(int fd) noexcept {
  if (frame_limit_ && signaled_ >= frame_limit_)
    return 0;
  const char ready = 1;
  ssize_t written;
  do {
    written = ::write(fd, &ready, 1);
  } while (written < 0 && errno == EINTR);
  if (written == 1) {
    ++signaled_;
    return 0;
  }
  return -1;
}

int LiveCaptureFixture::Invoke(int fd, unsigned long request, void* argument) noexcept {
  switch (request) {
    case VIDIOC_QUERYCAP: {
      auto& caps = *static_cast<v4l2_capability*>(argument);
      const auto* name = bottom_up_bgr_ ? "Elgato 4K X" : "Live fixture camera";
      std::memcpy(caps.card, name, std::strlen(name) + 1);
      caps.device_caps = V4L2_CAP_STREAMING | V4L2_CAP_VIDEO_CAPTURE;
      caps.capabilities = caps.device_caps | V4L2_CAP_DEVICE_CAPS;
      return 0;
    }
    case VIDIOC_ENUM_FMT: {
      auto& format = *static_cast<v4l2_fmtdesc*>(argument);
      if (format.type == V4L2_BUF_TYPE_VIDEO_CAPTURE && format.index == 0) {
        format.pixelformat = pixel_format_;
        return 0;
      }
      errno = EINVAL;
      return -1;
    }
    case VIDIOC_TRY_FMT:
    case VIDIOC_S_FMT: {
      auto& format = static_cast<v4l2_format*>(argument)->fmt.pix;
      if (format.width == 0 || format.height == 0 || format.width > 4096 || format.height > 4096) {
        errno = EINVAL;
        return -1;
      }
      format.pixelformat = pixel_format_;
      format.bytesperline =
          pixel_format_ == V4L2_PIX_FMT_NV12 ? format.width + 16 : format.width * 3;
      format.sizeimage =
          format.bytesperline *
          (format.height + (pixel_format_ == V4L2_PIX_FMT_NV12 ? format.height / 2 : 0));
      if (pixel_format_ == V4L2_PIX_FMT_MJPEG) {
        format.bytesperline = 0;
        format.sizeimage = format.width * format.height * 3 + 4096;
      }
      format.colorspace = V4L2_COLORSPACE_REC709;
      format.ycbcr_enc = V4L2_YCBCR_ENC_709;
      format.quantization = V4L2_QUANTIZATION_LIM_RANGE;
      if (request == VIDIOC_S_FMT) {
        width_ = format.width;
        height_ = format.height;
        stride_ = format.bytesperline;
        capacity_ = format.sizeimage;
      }
      return 0;
    }
    case VIDIOC_ENUM_FRAMEINTERVALS: {
      auto& interval = *static_cast<v4l2_frmivalenum*>(argument);
      if ((pixel_format_ != V4L2_PIX_FMT_NV12 && pixel_format_ != V4L2_PIX_FMT_MJPEG) ||
          interval.index > 1) {
        errno = EINVAL;
        return -1;
      }
      interval.type = V4L2_FRMIVAL_TYPE_DISCRETE;
      interval.discrete = {1, interval.index == 0 ? 60U : 120U};
      return 0;
    }
    case VIDIOC_G_PARM:
      static_cast<v4l2_streamparm*>(argument)->parm.capture.timeperframe = {1001, 60000};
      return 0;
    case VIDIOC_S_PARM:
      return 0;
    case VIDIOC_REQBUFS: {
      const auto count = static_cast<v4l2_requestbuffers*>(argument)->count;
      if (count > queued_.size()) {
        errno = EINVAL;
        return -1;
      }
      first_ = count_ = 0;
      return 0;
    }
    case VIDIOC_QBUF: {
      if (count_ == queued_.size()) {
        errno = ENOBUFS;
        return -1;
      }
      const auto buffer = *static_cast<v4l2_buffer*>(argument);
      if (buffer.m.userptr == 0 || buffer.length < capacity_) {
        errno = EINVAL;
        return -1;
      }
      queued_[(first_ + count_) % queued_.size()] = buffer;
      ++count_;
      return streaming_ ? Signal(fd) : 0;
    }
    case VIDIOC_STREAMON:
      signaled_ = 0;
      streaming_ = true;
      for (std::size_t index = 0; index < count_; ++index)
        if (Signal(fd) != 0) {
          const auto failure = errno;
          static_cast<void>(Invoke(fd, VIDIOC_STREAMOFF, nullptr));
          errno = failure;
          return -1;
        }
      return 0;
    case VIDIOC_STREAMOFF: {
      streaming_ = false;
      std::array<char, 32> pending{};
      while (::read(fd, pending.data(), pending.size()) > 0) {
      }
      first_ = count_ = 0;
      return 0;
    }
    case VIDIOC_DQBUF: {
      if (!streaming_ || count_ == 0) {
        errno = EAGAIN;
        return -1;
      }
      char ready;
      ssize_t received;
      do {
        received = ::read(fd, &ready, 1);
      } while (received < 0 && errno == EINTR);
      if (received != 1)
        return -1;
      auto buffer = queued_[first_];
      first_ = (first_ + 1) % queued_.size();
      --count_;
      auto* pixels = reinterpret_cast<std::uint8_t*>(buffer.m.userptr);
      if (pixel_format_ == V4L2_PIX_FMT_MJPEG) {
        if (jpeg_.empty() || jpeg_.size() > capacity_ || buffer.length != capacity_) {
          errno = EINVAL;
          return -1;
        }
        std::memcpy(pixels, jpeg_.data(), jpeg_.size());
      } else if (pixel_format_ == V4L2_PIX_FMT_NV12) {
        // Limited-range BT.709 red, with deliberate padding in both planes.
        std::memset(pixels, 63, std::size_t(stride_) * height_);
        auto* uv = pixels + std::size_t(stride_) * height_;
        for (std::uint32_t y = 0; y < height_ / 2; ++y)
          for (std::uint32_t x = 0; x < stride_; x += 2) {
            uv[std::size_t(y) * stride_ + x] = 102;
            uv[std::size_t(y) * stride_ + x + 1] = 240;
          }
      } else {
        for (std::uint32_t y = 0; y < height_; ++y)
          for (std::uint32_t x = 0; x < width_; ++x) {
            const auto row = bottom_up_bgr_ ? height_ - 1 - y : y;
            const auto offset = (std::size_t(row) * width_ + x) * 3;
            std::array<std::uint8_t, 3> bgr{
              static_cast<std::uint8_t>(((x / 16 + y / 16) % 2) ? 48 : 96), 24, 16};
            if (review_pattern_)
              bgr = capture::test_support::review_pattern_pixel(width_, height_, x, y, bgr);
            std::memcpy(pixels + offset, bgr.data(), bgr.size());
          }
      }
      buffer.bytesused = pixel_format_ == V4L2_PIX_FMT_MJPEG
                             ? static_cast<std::uint32_t>(jpeg_.size())
                             : capacity_;
      buffer.sequence = sequence_++;
      const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
      buffer.timestamp = {timestamp / 1'000'000, timestamp % 1'000'000};
      buffer.flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
      *static_cast<v4l2_buffer*>(argument) = buffer;
      return 0;
    }
    default:
      errno = EINVAL;
      return -1;
  }
}
}  // namespace mmltk::backend::media::live::test_support
