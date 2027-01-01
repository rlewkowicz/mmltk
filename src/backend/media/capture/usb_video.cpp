#include "detail/usb_video.h"
#include "detail/usb_control.h"
#include "usb/usb_vram_uapi.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <linux/usb/ch9.h>
#include <linux/usb/video.h>
#include <linux/usbdevice_fs.h>
#include <linux/videodev2.h>
#include <linux/uvcvideo.h>
#include <memory>
#include <new>
#include <tuple>
#include <vector>
#include <unistd.h>

namespace mmltk::backend::media::capture {
bool usb_vram_frame_fits(std::uint32_t frame_bytes) noexcept {
  // Reserve a maximum-length UVC header per chunk and transfer alignment.
  const auto chunks =
      (std::uint64_t{frame_bytes} + USB_VRAM_CHUNK - 1) / (USB_VRAM_CHUNK - UINT8_MAX);
  return frame_bytes && chunks <= USB_VRAM_SLOT_BYTES / USB_VRAM_CHUNK;
}

namespace {
/// Number of UVC frame interval ticks in one second.
constexpr std::uint32_t ticks_per_second = 10'000'000;
}  // namespace

std::uint32_t usb_video_ticks(SourceRate rate) noexcept {
  if (!rate.numerator || !rate.denominator)
    return 0;
  const auto ticks =
      (std::uint64_t{ticks_per_second} * rate.denominator + rate.numerator / 2) / rate.numerator;
  return ticks <= UINT32_MAX ? static_cast<std::uint32_t>(ticks) : 0;
}

SourceRate usb_video_rate(std::uint32_t ticks) noexcept {
  return SourceRate::from(ticks_per_second, ticks);
}

SourceRate usb_video_request(usb_video_mode& mode, SourceRate maximum, SourceRate cap) noexcept {
  mode.interval = 0;
  if (!maximum.denominator)
    return {};
  if (maximum.numerator) {
    const auto ticks = usb_video_ticks(maximum);
    if (!ticks)
      return {};
    mode.minimum_interval = std::max(mode.minimum_interval, ticks);
  }
  mode.interval = usb_video_interval(&mode, cap.numerator, cap.denominator);
  return usb_video_rate(mode.interval);
}
}  // namespace mmltk::backend::media::capture

/// Selects the exact requested period if supported, otherwise the fastest interval meeting the
/// minimum or zero if no interval qualifies.
static uint32_t select_interval(const usb_video_mode& mode, uint32_t requested) {
  if (mode.interval_count) {
    uint32_t fastest = 0;
    for (unsigned i = 0; i < mode.interval_count; ++i) {
      const auto ticks = mode.intervals[i];
      if (!ticks || ticks < mode.minimum_interval)
        continue;
      if (ticks == requested)
        return ticks;
      if (!fastest || ticks < fastest)
        fastest = ticks;
    }
    return fastest;
  }
  const uint32_t low = mode.intervals[0], high = mode.intervals[1], step = mode.intervals[2];
  const auto floor = std::max(low, mode.minimum_interval);
  if (!low || floor > high)
    return 0;
  if (!step)
    return low == high ? low : 0;
  if (requested >= floor && requested <= high && (requested - low) % step == 0)
    return requested;
  const auto steps = (uint64_t{floor - low} + step - 1) / step;
  const auto fastest = low + steps * step;
  return fastest <= high ? static_cast<uint32_t>(fastest) : 0;
}

uint32_t usb_video_interval(const struct usb_video_mode* m, uint32_t numerator,
                            uint32_t denominator) {
  return select_interval(*m,
                         mmltk::backend::media::capture::usb_video_ticks({numerator, denominator}));
}

/// Recognize supported BGR24 and NV12 descriptors, returning zero for other formats.
static uint32_t video_format(const uint8_t* p) {
  static const uint8_t bgr[16] = {0x7d, 0xeb, 0x36, 0xe4, 0x4f, 0x52, 0xce, 0x11,
                                  0x9f, 0x53, 0,    0x20, 0xaf, 0xb,  0xa7, 0x70};
  static const uint8_t nv12[16] = {'N',  'V', '1', '2',  0, 0,    0x10, 0,
                                   0x80, 0,   0,   0xaa, 0, 0x38, 0x9b, 0x71};
  if (p[21] == 24 && !memcmp(p + 5, bgr, sizeof(bgr)))
    return V4L2_PIX_FMT_BGR24;
  if (p[21] == 12 && !memcmp(p + 5, nv12, sizeof(nv12)))
    return V4L2_PIX_FMT_NV12;
  return 0;
}

/// Validates the active control and bulk streaming function and visits supported uncompressed mode
/// candidates during descriptor discovery.
static int describe(const uint8_t* data, size_t bytes, unsigned configuration, usb_video_mode* mode,
                    auto visit) {
  if (!data || !configuration)
    return EINVAL;
  if (bytes < USB_DT_DEVICE_SIZE || data[0] != USB_DT_DEVICE_SIZE || data[1] != USB_DT_DEVICE ||
      !usb_vram_camera(le16(data + 8), le16(data + 10)))
    return ENOTSUP;
  const uint8_t* p = data + USB_DT_DEVICE_SIZE;
  size_t left = bytes - USB_DT_DEVICE_SIZE;
  while (left >= USB_DT_CONFIG_SIZE) {
    size_t size = le16(p + 2);
    if (p[0] < USB_DT_CONFIG_SIZE || p[1] != USB_DT_CONFIG || size < p[0] || size > left)
      return EPROTO;
    if (p[5] == configuration) {
      left = size;
      break;
    }
    p += size;
    left -= size;
  }
  if (left < USB_DT_CONFIG_SIZE)
    return ENOTSUP;
  int subclass = 0, intf = -1, expected_vs = -1, stream = -1, control = -1, endpoint = -1;
  unsigned fmt = 0, fourcc = 0;
  mode->frame_index = 0;
  mode->max_packet = 0;
  mode->input_status_unit = 0;
  while (left) {
    if (left < 2 || p[0] < 2 || p[0] > left)
      return EPROTO;
    size_t n = p[0];
    if (p[1] == USB_DT_INTERFACE) {
      if (n < USB_DT_INTERFACE_SIZE)
        return EPROTO;
      subclass = p[5] == USB_CLASS_VIDEO && p[3] == 0 ? p[6] : 0;
      intf = p[2];
      fmt = 0;
    } else if (p[1] == USB_DT_CS_INTERFACE && subclass) {
      if (n < 3)
        return EPROTO;
      if (subclass == UVC_SC_VIDEOCONTROL && p[2] == UVC_VC_HEADER) {
        if (n < 13 || p[11] != 1 || control >= 0)
          return ENOTSUP;
        expected_vs = p[12];
        control = intf;
        mode->version = static_cast<uint16_t>(le16(p + 3));
      } else if (subclass == UVC_SC_VIDEOCONTROL && p[2] == UVC_VC_EXTENSION_UNIT) {
        static const uint8_t rtice[16] = {0xc7, 0x73, 0x10, 0x96, 0xf7, 0x49, 0xf2, 0x44,
                                          0xab, 0x42, 0xe9, 0x40, 0x40, 0x59, 0x40, 0xc2};
        if (n < 24)
          return EPROTO;
        if (!memcmp(p + 4, rtice, sizeof(rtice))) {
          const size_t controls = 22u + p[21];
          if (intf != control || !p[3] || mode->input_status_unit || controls + 2 >= n ||
              !p[controls] || p[controls] > n - controls - 2 || (p[controls + 1] & 3u) != 3u)
            return EPROTO;
          mode->input_status_unit = p[3];
        }
      } else if (subclass == UVC_SC_VIDEOSTREAMING && intf == expected_vs) {
        switch (p[2]) {
          case UVC_VS_INPUT_HEADER:
            if (n < 13 || stream >= 0 || !(p[6] & USB_DIR_IN))
              return ENOTSUP;
            stream = intf;
            endpoint = p[6];
            break;
          case UVC_VS_FORMAT_UNCOMPRESSED:
            if (n < 27)
              return EPROTO;
            fourcc = video_format(p);
            fmt = fourcc ? p[3] : 0;
            break;
          case UVC_VS_FRAME_UNCOMPRESSED:
            if (n < 26)
              return EPROTO;
            if (fmt) {
              const unsigned count = p[25] ? p[25] : 3;
              usb_video_mode candidate = *mode;
              if (!p[3] || count > (n - 26) / 4 || count > std::size(candidate.intervals))
                return EPROTO;
              candidate.width = le16(p + 5);
              candidate.height = le16(p + 7);
              candidate.fourcc = fourcc;
              candidate.frame_bytes = le32(p + 17);
              candidate.format_index = static_cast<uint8_t>(fmt);
              candidate.frame_index = p[3];
              candidate.interval_count = p[25];
              for (unsigned i = 0; i < count; ++i) {
                candidate.intervals[i] = le32(p + 26 + 4 * i);
                if (!candidate.intervals[i] && (p[25] || i < 2))
                  return EPROTO;
              }
              if (const int error = visit(candidate))
                return error;
            }
            break;
          default:
            fmt = 0;
            break;
        }
      }
    } else if (p[1] == USB_DT_ENDPOINT && subclass == UVC_SC_VIDEOSTREAMING && intf == stream) {
      if (n < USB_DT_ENDPOINT_SIZE)
        return EPROTO;
      if (p[2] == endpoint && (p[3] & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_BULK)
        mode->max_packet = static_cast<uint16_t>(le16(p + 4) & 0x7ffu);
    }
    p += n;
    left -= n;
  }
  if (!mode->max_packet || !mode->version || expected_vs == control || stream < 0)
    return ENOTSUP;
  mode->control = static_cast<uint8_t>(control);
  mode->stream = static_cast<uint8_t>(stream);
  mode->endpoint = static_cast<uint8_t>(endpoint);
  return 0;
}

int usb_video_describe(const uint8_t* data, size_t bytes, unsigned configuration,
                       usb_video_mode* mode) {
  if (!mode || !mode->fourcc || !mode->interval || !mode->frame_bytes)
    return EINVAL;
  const int error =
      describe(data, bytes, configuration, mode, [&](const usb_video_mode& candidate) {
        if (candidate.fourcc != mode->fourcc || candidate.width != mode->width ||
            candidate.height != mode->height || candidate.frame_bytes != mode->frame_bytes ||
            select_interval(candidate, mode->interval) != mode->interval)
          return 0;
        if (mode->frame_index)
          return ENOTSUP;
        *mode = candidate;
        return 0;
      });
  return error || mode->frame_index ? error : ENOTSUP;
}

namespace mmltk::backend::media::capture {
int select_usb_video_mode(std::span<const std::uint8_t> data, unsigned configuration,
                          UsbVideoLimits limits, usb_video_mode& mode) {
  mode = {};
  if (!limits.width || !limits.height || !limits.speed_mbps)
    return EINVAL;
  const int error =
      describe(data.data(), data.size(), configuration, &mode, [&](usb_video_mode& candidate) {
        const bool nv12 = candidate.fourcc == V4L2_PIX_FMT_NV12;
        if (!candidate.width || !candidate.height || candidate.width > limits.width ||
            candidate.height > limits.height ||
            (nv12 && (limits.transport == CaptureTransport::UsbDmaChannels ||
                      ((candidate.width | candidate.height) & 1U))))
          return 0;
        const auto area = candidate.width * candidate.height;
        const auto bytes = uint64_t{area} * 3 / (nv12 ? 2 : 1);
        if (bytes != candidate.frame_bytes || (limits.transport == CaptureTransport::UsbVramDma &&
                                               !usb_vram_frame_fits(candidate.frame_bytes)))
          return 0;
        // A UVC interval is in 100 ns units. Never admit even the raw pixel
        // rate above the observed link. Descriptors supply the card's tighter limits.
        const auto minimum = (bytes * 80 + limits.speed_mbps - 1) / limits.speed_mbps;
        if (minimum > UINT32_MAX)
          return 0;
        candidate.minimum_interval = static_cast<uint32_t>(minimum);
        candidate.interval = usb_video_interval(&candidate, 0, 1);
        // Prefer full colour once a mode can sustain 120 fps. A higher NV12
        // ceiling must not displace the 4K X's 1080p120 BGR mode at 10 Gbps.
        const auto rank = [](const usb_video_mode& value) {
          const auto interval_120fps = usb_video_ticks({120, 1});
          return std::tuple{value.width * value.height,
                            UINT32_MAX - std::max(value.interval, interval_120fps),
                            value.fourcc == V4L2_PIX_FMT_BGR24};
        };
        if (candidate.interval && rank(candidate) > rank(mode))
          mode = candidate;
        return 0;
      });
  return error || mode.frame_index ? error : ENOTSUP;
}

namespace {
/// Read bounded sysfs descriptors and their active configuration before invoking the inspector.
int with_descriptors(const std::filesystem::path& root, auto inspect) {
  unsigned configuration{};
  if (!(std::ifstream(root / "bConfigurationValue") >> configuration) || !configuration ||
      configuration > UINT8_MAX)
    return ENODATA;
  std::vector<uint8_t> descriptors(UINT16_MAX + USB_DT_DEVICE_SIZE);
  std::ifstream input(root / "descriptors", std::ios::binary);
  if (!input)
    return ENODATA;
  input.read(reinterpret_cast<char*>(descriptors.data()), descriptors.size());
  if (input.bad())
    return EIO;
  if (!input.eof())
    return EOVERFLOW;
  descriptors.resize(static_cast<size_t>(input.gcount()));
  return inspect(descriptors, configuration);
}
}  // namespace

int select_usb_video_mode(const std::filesystem::path& root, UsbVideoLimits limits,
                          usb_video_mode& mode) {
  return with_descriptors(root, [&](const auto& data, unsigned configuration) {
    return select_usb_video_mode(data, configuration, limits, mode);
  });
}

int read_bound_usb_timing(const std::filesystem::path& root, usb_file file,
                          usb_video_input_timing& timing) {
  timing = {};
  // A bound camera can still be in its default YUYV or MJPEG mode. The
  // input-status mailbox belongs to VC, independent of that streaming format.
  usb_video_mode mode{};
  const auto error = with_descriptors(root, [&](const auto& data, unsigned configuration) {
    return describe(data.data(), data.size(), configuration, &mode,
                    [](const usb_video_mode&) { return 0; });
  });
  if (error)
    return error;
  usb_video_input_status status{};
  if (const auto failure = usb_video_read_bound_input_status(file, &mode, &status))
    return failure == ENOLINK ? EIO : failure;
  return usb_video_decode_input_timing(&status, &timing);
}
}  // namespace mmltk::backend::media::capture

/// Issue a USB control transfer and reject any reply of unexpected length.
static int control_transfer(struct usb_file file, unsigned type, unsigned request, unsigned value,
                            unsigned index, void* payload, unsigned bytes) {
  usbdevfs_ctrltransfer c{.bRequestType = static_cast<uint8_t>(type),
                          .bRequest = static_cast<uint8_t>(request),
                          .wValue = static_cast<uint16_t>(value),
                          .wIndex = static_cast<uint16_t>(index),
                          .wLength = static_cast<uint16_t>(bytes),
                          .timeout = 1500,
                          .data = payload};
  int result = usb_ioctl(file, USBDEVFS_CONTROL, &c);
  return result < 0 ? syscall_error() : result != static_cast<int>(bytes) ? EPROTO : 0;
}

/// Read and validate one RTICE input status response, copying data only after protocol checks.
static int rtice_input_get(struct usb_file file, const struct usb_video_mode* mode, uint8_t command,
                           void* destination, size_t bytes) {
  /* Only the three no-input HDMI status getters are reachable here. The
   * frame, length trigger and checksum match the vendor RTICE transport. */
  uint8_t request[9] = {0xa1, 6, 0, 0, command, 0, 0, 0, 0};
  uint8_t length[2] = {sizeof(request), 0};
  uint8_t reply[512];
  const auto index = static_cast<uint16_t>(unsigned(mode->input_status_unit) << 8 | mode->control);
  for (size_t i = 0; i < sizeof(request) - 1; ++i)
    request[8] -= request[i];
  int error = control_transfer(file, 0x21, UVC_SET_CUR, 2u << 8, index, length, sizeof(length));
  if (error)
    return error;
  error = control_transfer(file, 0x21, UVC_SET_CUR, 1u << 8, index, request, sizeof(request));
  if (error)
    return error;
  error = control_transfer(file, 0xa1, UVC_GET_CUR, 2u << 8, index, length, sizeof(length));
  if (error)
    return error;
  const auto available = static_cast<uint16_t>(le16(length));
  if (!available)
    return EAGAIN;
  if (available > sizeof(reply))
    return EOVERFLOW;
  struct usbdevfs_ctrltransfer read = {.bRequestType = 0xa1,
                                       .bRequest = UVC_GET_CUR,
                                       .wValue = 1u << 8,
                                       .wIndex = index,
                                       .wLength = available,
                                       .timeout = 1500,
                                       .data = reply};
  const int received = usb_ioctl(file, USBDEVFS_CONTROL, &read);
  if (received < 0)
    return syscall_error();
  if (received != available || available != bytes + 5 || reply[0] != 0xa1 || reply[1] != bytes + 2)
    return EPROTO;
  uint8_t checksum = 0;
  for (size_t i = 0; i < available; ++i)
    checksum += reply[i];
  if (checksum)
    return EBADMSG;
  /* The vendor getter strips the two inner bytes after transport decoding. */
  memcpy(destination, reply + 4, bytes);
  return 0;
}

int usb_video_decode_input_timing(const struct usb_video_input_status* status,
                                  struct usb_video_input_timing* timing) {
  if (!status || !timing)
    return EINVAL;
  *timing = {};
  if (!status->cable)
    return ENOLINK;
  if (status->cable != 1 || status->stable != 1)
    return ENOLCK;
  const uint32_t width = le16(status->timing + 8), height = le16(status->timing + 6),
                 centihertz = le16(status->timing + 14);
  if (!width || !height || !centihertz)
    return ENODATA;

  /* The device's signal-state owner canonicalizes the measured clock into
   * integer/broadcast rates. Preserve those windows instead of binding a
   * qualified mode to the small fluctuations in its raw clock measurement. */
  static const struct {
    /// Inclusive lower bound in centihertz for matching this nominal rate.
    uint16_t first;
    /// Inclusive upper bound in centihertz for the same signal timing window.
    uint16_t last;
    /// Nominal frames per second before the broadcast rate adjustment.
    uint16_t frames;
    /// Apply the 1000 over 1001 factor for fractional broadcast timing.
    bool fractional;
  } rates[] = {{14398, 14402, 144, false}, {11998, 12002, 120, false}, {11986, 11990, 120, true},
               {9998, 10002, 100, false},  {5999, 6001, 60, false},    {5992, 5996, 60, true},
               {4999, 5001, 50, false},    {2999, 3001, 30, false},    {2996, 2998, 30, true},
               {2399, 2401, 24, false},    {2396, 2398, 24, true}};

  uint32_t numerator = centihertz / 100, denominator = 1;
  for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i) {
    if (centihertz < rates[i].first || centihertz > rates[i].last)
      continue;
    numerator = rates[i].frames * (rates[i].fractional ? 1000U : 1U);
    denominator = rates[i].fractional ? 1001U : 1U;
    break;
  }
  if (!numerator)
    return ENODATA;
  *timing = {width, height, numerator, denominator,
             static_cast<uint16_t>((status->timing[0] & 1U) | unsigned(status->timing[29]) << 8)};
  return 0;
}

int usb_video_read_input_status(struct usb_file file, const struct usb_video_mode* mode,
                                struct usb_video_input_status* status) {
  if (!mode || !status)
    return EINVAL;
  memset(status, 0, sizeof(*status));
  if (!mode->input_status_unit)
    return ENOTSUP;
  uint8_t value[4];
  int error = rtice_input_get(file, mode, 0x36, value, sizeof(value));
  if (error)
    return error;
  status->cable = le32(value);
  if (!status->cable)
    return 0;
  error = rtice_input_get(file, mode, 0x37, status->timing, sizeof(status->timing));
  if (error)
    return error;
  error = rtice_input_get(file, mode, 0x38, value, sizeof(value));
  if (!error)
    status->stable = le32(value);
  return error;
}

/// Translate supported USB control transfers to extension-unit queries on the bound video
/// descriptor.
static int bound_input_control(void* context, int fd, unsigned long operation, void* argument) {
  (void)fd;
  if (operation != USBDEVFS_CONTROL) {
    errno = EINVAL;
    return -1;
  }
  const auto* control = static_cast<const usbdevfs_ctrltransfer*>(argument);
  uvc_xu_control_query query{.unit = static_cast<uint8_t>(control->wIndex >> 8),
                             .selector = static_cast<uint8_t>(control->wValue >> 8),
                             .query = control->bRequest,
                             .size = control->wLength,
                             .data = static_cast<uint8_t*>(control->data)};
  const int result = usb_ioctl(*static_cast<const usb_file*>(context), UVCIOC_CTRL_QUERY, &query);
  // uvcvideo returns ENOENT for an unexposed extension unit or selector.
  // The supervisor can still query signal status after taking USB custody.
  if (result < 0 && errno == ENOENT)
    errno = ENOTSUP;
  return result < 0 ? result : control->wLength;
}

int usb_video_read_bound_input_status(struct usb_file file, const struct usb_video_mode* mode,
                                      struct usb_video_input_status* status) {
  const struct usb_file bound = {.fd = file.fd, .context = &file, .ioctl = bound_input_control};
  return usb_video_read_input_status(bound, mode, status);
}

int usb_video_inspect(struct usb_file file, struct usb_video_mode* mode) {
  uint8_t configuration = 0;
  int error =
      control_transfer(file, USB_DIR_IN, USB_REQ_GET_CONFIGURATION, 0, 0, &configuration, 1);
  if (error)
    return error;
  /* usbfs exposes cached descriptors. Walk configurations with bounded
   * individual reads, never send device control requests for arbitrary lengths. */
  uint8_t header[USB_DT_DEVICE_SIZE];
  if (pread(file.fd, header, sizeof(header), 0) != sizeof(header))
    return ENODEV;
  off_t at = sizeof(header);
  for (unsigned i = 0; i < header[17]; ++i) {
    uint8_t cfg[USB_DT_CONFIG_SIZE];
    if (pread(file.fd, cfg, sizeof(cfg), at) != sizeof(cfg))
      return ENODEV;
    size_t bytes = le16(cfg + 2);
    if (bytes < sizeof(cfg))
      return EPROTO;
    if (cfg[5] == configuration) {
      std::unique_ptr<uint8_t[]> data(new (std::nothrow) uint8_t[sizeof(header) + bytes]);
      if (!data)
        return ENOMEM;
      memcpy(data.get(), header, sizeof(header));
      const auto count = pread(file.fd, data.get() + sizeof(header), bytes, at);
      return count == static_cast<ssize_t>(bytes)
                 ? usb_video_describe(data.get(), sizeof(header) + bytes, configuration, mode)
                 : EPROTO;
    }
    at += static_cast<off_t>(bytes);
  }
  return ENOTSUP;
}

int usb_video_commit(struct usb_file file, struct usb_video_mode* m) {
  uint8_t ctrl[48] = {0};
  unsigned size = m->version < 0x110 ? 26 : m->version < 0x150 ? 34 : 48;
  unsigned type = USB_TYPE_CLASS | USB_RECIP_INTERFACE;
  int result;
  // Bulk streaming starts at COMMIT. Select/reset the endpoint before
  // negotiation, so SET_INTERFACE cannot stop the newly committed stream.
  struct usbdevfs_setinterface selected = {.interface = m->stream, .altsetting = 0};
  if (usb_ioctl(file, USBDEVFS_SETINTERFACE, &selected) < 0)
    return syscall_error();
  ctrl[0] = 1;
  ctrl[2] = m->format_index;
  ctrl[3] = m->frame_index;
  for (unsigned i = 0; i < 4; ++i)
    ctrl[4 + i] = static_cast<uint8_t>(m->interval >> (8 * i));
  result =
      control_transfer(file, type, UVC_SET_CUR, UVC_VS_PROBE_CONTROL << 8, m->stream, ctrl, size);
  if (!result)
    result = control_transfer(file, type | USB_DIR_IN, UVC_GET_CUR, UVC_VS_PROBE_CONTROL << 8,
                              m->stream, ctrl, size);
  if (result)
    return result;
  if (ctrl[2] != m->format_index || ctrl[3] != m->frame_index || le32(ctrl + 4) != m->interval ||
      le32(ctrl + 18) != m->frame_bytes)
    return ENOTSUP;
  m->payload_bytes = le32(ctrl + 22);
  if (m->payload_bytes < 2 || m->payload_bytes > UINT32_C(67108864))
    return ENOTSUP;
  result =
      control_transfer(file, type, UVC_SET_CUR, UVC_VS_COMMIT_CONTROL << 8, m->stream, ctrl, size);
  if (result)
    return result;
  uint8_t actual[48] = {0};
  result = control_transfer(file, type | USB_DIR_IN, UVC_GET_CUR, UVC_VS_COMMIT_CONTROL << 8,
                            m->stream, actual, size);
  if (result)
    return result;
  if (actual[2] != m->format_index || actual[3] != m->frame_index ||
      le32(actual + 4) != m->interval || le32(actual + 18) != m->frame_bytes ||
      le32(actual + 22) != m->payload_bytes)
    return EPROTO;
  uint8_t alternate = UINT8_MAX;
  result = control_transfer(file, USB_DIR_IN | USB_RECIP_INTERFACE, USB_REQ_GET_INTERFACE, 0,
                            m->stream, &alternate, 1);
  return result ? result : alternate ? ENOTSUP : 0;
}
