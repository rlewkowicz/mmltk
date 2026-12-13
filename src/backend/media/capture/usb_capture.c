#include "detail/usb_capture.h"
#include <errno.h>
#include <time.h>
#include <linux/usb/ch9.h>
#include <linux/usb/video.h>
#include <linux/usbdevice_fs.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
static uint32_t le16(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t* p) { return le16(p) | le16(p + 2) << 16; }
static int syscall_error(void) {
 const int error = errno;
 return error ? error : EIO;
}
static int usb_ioctl(struct usb_file file, unsigned long operation, void* arg) {
 int rc;
 do { rc = file.ioctl ? file.ioctl(file.context, file.fd, operation, arg) : ioctl(file.fd, operation, arg); } while (rc < 0 && errno == EINTR);
 return rc;
}
struct usb_frame_decoder {
 struct usb_frame_sink sink;
 size_t frame_bytes, max_payload, offset, payload_bytes, header_bytes;
 uint8_t header[UINT8_MAX];
 int fid;
 bool opened, bad_frame, bad_payload, header_done, boundary_lost, sample_clock;
 struct usb_frame_clock clock;
};
struct usb_frame_decoder* usb_frame_decoder_create(size_t bytes, size_t maximum, struct usb_frame_sink sink) {
 if (!bytes || maximum < 2 || !sink.begin || !sink.pixels || !sink.end) return NULL;
 struct usb_frame_decoder* d = calloc(1, sizeof(*d));
 if (d) {
  d->sink = sink;
  d->frame_bytes = bytes;
  d->max_payload = maximum;
  d->fid = -1;
 }
 return d;
}
static void finish_frame(struct usb_frame_decoder* d, bool eof) {
 if (d->opened) d->sink.end(d->sink.context, eof && !d->bad_frame && d->offset == d->frame_bytes, &d->clock);
 d->opened = false;
}
static void malformed(struct usb_frame_decoder* d) {
 d->bad_payload = true;
 d->bad_frame = true;
 /* An unreadable FID cannot establish which frame these bytes came from.
  * Require a subsequent unambiguous boundary before beginning a new image. */
 d->boundary_lost = true;
}
static void accept_header(struct usb_frame_decoder* d) {
 const uint8_t flags = d->header[1];
 const bool pts = flags & UVC_STREAM_PTS, scr = flags & UVC_STREAM_SCR;
 if (d->header_bytes < 2u + (pts ? 4u : 0u) + (scr ? 6u : 0u)) {
  malformed(d);
  return;
 }
 int fid = flags & UVC_STREAM_FID;
 if (fid != d->fid) {
  finish_frame(d, false);
  d->fid = fid;
  d->offset = 0;
  d->bad_frame = d->boundary_lost;
  d->boundary_lost = false;
  d->opened = true;
  d->sample_clock = d->sink.begin(d->sink.context);
  d->clock.has_pts = false;
  d->clock.has_scr = false;
 }
 if (flags & UVC_STREAM_ERR) d->bad_frame = true;
 if (pts) {
  uint32_t stamp = le32(d->header + 2);
  if (d->clock.has_pts && d->clock.pts != stamp) d->bad_frame = true;
  d->clock.has_pts = true;
  d->clock.pts = stamp;
 }
 if (scr && d->sample_clock) {
  const uint8_t* clock = d->header + 2 + (pts ? 4 : 0);
  d->clock.has_scr = true;
  d->clock.source_clock = le32(clock);
  d->clock.sof = (uint16_t)(le16(clock + 4) & 0x7ffu);
 }
 d->header_done = true;
}
static void payload_piece(struct usb_frame_decoder* d, unsigned request, const uint8_t* data, size_t bytes) {
 while (bytes && !d->bad_payload && !d->header_done) {
  if (!d->header_bytes && data[0] < 2) {
   malformed(d);
   break;
  }
  size_t need = (d->header_bytes ? d->header[0] : data[0]) - d->header_bytes;
  size_t take = bytes < need ? bytes : need;
  memcpy(d->header + d->header_bytes, data, take);
  d->header_bytes += take;
  data += take;
  bytes -= take;
  if (d->header_bytes == d->header[0]) accept_header(d);
 }
 if (bytes && d->opened && !d->bad_frame && !d->bad_payload) {
  if (bytes > d->frame_bytes - d->offset)
   d->bad_frame = true;
  else {
   d->sink.pixels(d->sink.context, request, d->offset, data, bytes);
   d->offset += bytes;
  }
 }
}
static void end_payload(struct usb_frame_decoder* d) {
 if (d->payload_bytes) {
  if (!d->header_done) malformed(d);
  if (d->header_done && (d->header[1] & UVC_STREAM_EOF)) finish_frame(d, true);
 }
 d->payload_bytes = d->header_bytes = 0;
 d->bad_payload = d->header_done = false;
}
void usb_frame_decoder_feed(struct usb_frame_decoder* d, unsigned request, const uint8_t* data, size_t completed, size_t submitted) {
 if (!d) return;
 if (completed > submitted || (completed && !data)) {
  malformed(d);
  return;
 }
 size_t left = completed;
 while (left) {
  size_t take = d->max_payload - d->payload_bytes;
  if (take > left) take = left;
  payload_piece(d, request, data, take);
  d->payload_bytes += take;
  left -= take;
  data += take;
  if (d->payload_bytes == d->max_payload) end_payload(d);
 }
 if (completed < submitted) end_payload(d);
}
void usb_frame_decoder_destroy(struct usb_frame_decoder* d) {
 if (d) finish_frame(d, false);
 free(d);
}
static bool supported_interval(const struct usb_video_mode* m, uint32_t ticks) {
 if (!m->interval_count) {
  const uint32_t low = m->intervals[0], high = m->intervals[1], step = m->intervals[2];
  return ticks >= low && ticks <= high && (step ? (ticks - low) % step == 0 : low == high);
 }
 for (unsigned i = 0; i < m->interval_count; ++i)
  if (m->intervals[i] == ticks) return true;
 return false;
}
uint32_t usb_video_interval(const struct usb_video_mode* m, uint32_t numerator, uint32_t denominator) {
 uint32_t fastest = UINT32_MAX;
 if (m->interval_count) {
  for (unsigned i = 0; i < m->interval_count; ++i)
   if (m->intervals[i] >= m->minimum_interval && m->intervals[i] < fastest) fastest = m->intervals[i];
 } else {
  uint64_t low = m->intervals[0], step = m->intervals[2];
  if (low < m->minimum_interval && step) low += ((m->minimum_interval - low + step - 1) / step) * step;
  if (low >= m->minimum_interval && low <= m->intervals[1]) fastest = (uint32_t)low;
 }
 if (fastest == UINT32_MAX && (!supported_interval(m, fastest) || fastest < m->minimum_interval)) return 0;
 if (!numerator || !denominator) return fastest;
 uint64_t ticks = (UINT64_C(10000000) * denominator + numerator / 2) / numerator;
 return ticks >= fastest && ticks <= UINT32_MAX && supported_interval(m, (uint32_t)ticks) ? (uint32_t)ticks : fastest;
}
static uint32_t video_format(const uint8_t* p) {
 static const uint8_t bgr[16] = {0x7d, 0xeb, 0x36, 0xe4, 0x4f, 0x52, 0xce, 0x11, 0x9f, 0x53, 0, 0x20, 0xaf, 0xb, 0xa7, 0x70};
 static const uint8_t nv12[16] = {'N', 'V', '1', '2', 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
 if (p[21] == 24 && !memcmp(p + 5, bgr, sizeof(bgr))) return V4L2_PIX_FMT_BGR24;
 if (p[21] == 12 && !memcmp(p + 5, nv12, sizeof(nv12))) return V4L2_PIX_FMT_NV12;
 return 0;
}
int usb_video_describe(const uint8_t* data, size_t bytes, unsigned configuration, struct usb_video_mode* mode) {
 if (!data || !mode || !configuration || !mode->fourcc || !mode->interval || !mode->frame_bytes) return EINVAL;
 if (bytes < USB_DT_DEVICE_SIZE || data[0] != USB_DT_DEVICE_SIZE || data[1] != USB_DT_DEVICE || le16(data + 8) != 0x0fd9 || le16(data + 10) != 0x009b) return ENOTSUP;
 const uint8_t* p = data + USB_DT_DEVICE_SIZE;
 size_t left = bytes - USB_DT_DEVICE_SIZE;
 while (left >= USB_DT_CONFIG_SIZE) {
  size_t size = le16(p + 2);
  if (p[0] < USB_DT_CONFIG_SIZE || p[1] != USB_DT_CONFIG || size < p[0] || size > left) return EPROTO;
  if (p[5] == configuration) {
   left = size;
   break;
  }
  p += size;
  left -= size;
 }
 if (left < USB_DT_CONFIG_SIZE) return ENOTSUP;
 int subclass = 0, intf = -1, expected_vs = -1, stream = -1, control = -1, endpoint = -1;
 unsigned fmt = 0;
 mode->frame_index = 0;
 mode->max_packet = 0;
 while (left) {
  if (left < 2 || p[0] < 2 || p[0] > left) return EPROTO;
  size_t n = p[0];
  if (p[1] == USB_DT_INTERFACE) {
   if (n < USB_DT_INTERFACE_SIZE) return EPROTO;
   subclass = p[5] == USB_CLASS_VIDEO && p[3] == 0 ? p[6] : 0;
   intf = p[2];
   fmt = 0;
  } else if (p[1] == USB_DT_CS_INTERFACE && subclass) {
   if (n < 3) return EPROTO;
   if (subclass == UVC_SC_VIDEOCONTROL && p[2] == UVC_VC_HEADER) {
    if (n < 13 || p[11] != 1 || control >= 0) return ENOTSUP;
    expected_vs = p[12];
    control = intf;
    mode->version = (uint16_t)le16(p + 3);
   } else if (subclass == UVC_SC_VIDEOSTREAMING && intf == expected_vs) {
    switch (p[2]) {
     case UVC_VS_INPUT_HEADER:
      if (n < 13 || stream >= 0 || !(p[6] & USB_DIR_IN)) return ENOTSUP;
      stream = intf;
      endpoint = p[6];
      break;
     case UVC_VS_FORMAT_UNCOMPRESSED:
      if (n < 27) return EPROTO;
      fmt = video_format(p) == mode->fourcc ? p[3] : 0;
      break;
     case UVC_VS_FRAME_UNCOMPRESSED:
      if (n < 26) return EPROTO;
      if (fmt && le16(p + 5) == mode->width && le16(p + 7) == mode->height && le32(p + 17) == mode->frame_bytes) {
       const unsigned count = p[25] ? p[25] : 3;
       if (count > (n - 26) / 4 || count > 57) return EPROTO;
       struct usb_video_mode candidate = {.interval_count = p[25]};
       for (unsigned i = 0; i < count; ++i) {
        candidate.intervals[i] = le32(p + 26 + 4 * (size_t)i);
        if (!candidate.intervals[i] && (p[25] || i < 2)) return EPROTO;
       }
       if (!supported_interval(&candidate, mode->interval)) break;
       mode->interval_count = candidate.interval_count;
       memcpy(mode->intervals, candidate.intervals, sizeof(mode->intervals));
       if (mode->frame_index) return ENOTSUP;
       mode->format_index = (uint8_t)fmt;
       mode->frame_index = p[3];
      }
      break;
     default: fmt = 0; break;
    }
   }
  } else if (p[1] == USB_DT_ENDPOINT && subclass == UVC_SC_VIDEOSTREAMING && intf == stream) {
   if (n < USB_DT_ENDPOINT_SIZE) return EPROTO;
   if (p[2] == endpoint && (p[3] & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_BULK) mode->max_packet = (uint16_t)(le16(p + 4) & 0x7ffu);
  }
  p += n;
  left -= n;
 }
 if (!mode->frame_index || !mode->max_packet || !mode->version || expected_vs == control || stream < 0) return ENOTSUP;
 mode->control = (uint8_t)control;
 mode->stream = (uint8_t)stream;
 mode->endpoint = (uint8_t)endpoint;
 return 0;
}
static int control_transfer(struct usb_file file, unsigned type, unsigned request, unsigned value, unsigned index, void* payload, unsigned bytes) {
 struct usbdevfs_ctrltransfer c = {.bRequestType = type, .bRequest = request, .wValue = value, .wIndex = index, .wLength = bytes, .timeout = 1500, .data = payload};
 int result = usb_ioctl(file, USBDEVFS_CONTROL, &c);
 return result < 0 ? syscall_error() : result != (int)bytes ? EPROTO : 0;
}
int usb_video_inspect(struct usb_file file, struct usb_video_mode* mode) {
 uint8_t configuration = 0;
 int error = control_transfer(file, USB_DIR_IN, USB_REQ_GET_CONFIGURATION, 0, 0, &configuration, 1);
 if (error) return error;
 /* usbfs exposes cached descriptors. Walk configurations with bounded
  * individual reads, never send device control requests for arbitrary lengths. */
 uint8_t header[USB_DT_DEVICE_SIZE];
 if (pread(file.fd, header, sizeof(header), 0) != sizeof(header)) return ENODEV;
 off_t at = sizeof(header);
 for (unsigned i = 0; i < header[17]; ++i) {
  uint8_t cfg[USB_DT_CONFIG_SIZE];
  if (pread(file.fd, cfg, sizeof(cfg), at) != sizeof(cfg)) return ENODEV;
  size_t bytes = le16(cfg + 2);
  if (bytes < sizeof(cfg)) return EPROTO;
  if (cfg[5] == configuration) {
   uint8_t* data = malloc(sizeof(header) + bytes);
   if (!data) return ENOMEM;
   memcpy(data, header, sizeof(header));
   ssize_t count = pread(file.fd, data + sizeof(header), bytes, at);
   error = count == (ssize_t)bytes ? usb_video_describe(data, sizeof(header) + bytes, configuration, mode) : EPROTO;
   free(data);
   return error;
  }
  at += (off_t)bytes;
 }
 return ENOTSUP;
}
int usb_video_commit(struct usb_file file, struct usb_video_mode* m) {
 uint8_t ctrl[48] = {0};
 unsigned size = m->version < 0x110 ? 26 : m->version < 0x150 ? 34 : 48;
 unsigned type = USB_TYPE_CLASS | USB_RECIP_INTERFACE;
 int result;
 ctrl[0] = 1;
 ctrl[2] = m->format_index;
 ctrl[3] = m->frame_index;
 for (unsigned i = 0; i < 4; ++i) ctrl[4 + i] = (uint8_t)(m->interval >> (8 * i));
 result = control_transfer(file, type, UVC_SET_CUR, UVC_VS_PROBE_CONTROL << 8, m->stream, ctrl, size);
 if (!result) result = control_transfer(file, type | USB_DIR_IN, UVC_GET_CUR, UVC_VS_PROBE_CONTROL << 8, m->stream, ctrl, size);
 if (result) return result;
 if (ctrl[2] != m->format_index || ctrl[3] != m->frame_index || le32(ctrl + 4) != m->interval || le32(ctrl + 18) != m->frame_bytes) return ENOTSUP;
 m->payload_bytes = le32(ctrl + 22);
 if (m->payload_bytes < 2 || m->payload_bytes > UINT32_C(67108864)) return ENOTSUP;
 result = control_transfer(file, type, UVC_SET_CUR, UVC_VS_COMMIT_CONTROL << 8, m->stream, ctrl, size);
 if (result) return result;
 uint8_t actual[48] = {0};
 result = control_transfer(file, type | USB_DIR_IN, UVC_GET_CUR, UVC_VS_COMMIT_CONTROL << 8, m->stream, actual, size);
 if (result) return result;
 if (actual[2] != m->format_index || actual[3] != m->frame_index || le32(actual + 4) != m->interval || le32(actual + 18) != m->frame_bytes || le32(actual + 22) != m->payload_bytes) return EPROTO;
 struct usbdevfs_setinterface selected = {.interface = m->stream, .altsetting = 0};
 if (usb_ioctl(file, USBDEVFS_SETINTERFACE, &selected) < 0) return syscall_error();
 uint8_t alternate = UINT8_MAX;
 result = control_transfer(file, USB_DIR_IN | USB_RECIP_INTERFACE, USB_REQ_GET_INTERFACE, 0, m->stream, &alternate, 1);
 return result ? result : alternate ? ENOTSUP : 0;
}
struct usb_capture {
 struct usb_file file;
 bool mapped, cancelled, stop_endpoint;
 unsigned in_flight, request_bytes;
 uint8_t endpoint;
 void* buffers;
 struct usb_frame_decoder* decoder;
 struct usbdevfs_urb* requests;
 bool submitted[USB_CAPTURE_DEPTH];
 uint64_t next_submit, next_delivery, ordinal[USB_CAPTURE_DEPTH], reaped_ns[USB_CAPTURE_DEPTH];
 unsigned completed[USB_CAPTURE_DEPTH]; /* one-based request index */
};
size_t usb_capture_storage(const struct usb_capture* c, void** base, bool* persistent) {
 *base = c->buffers;
 *persistent = c->mapped;
 return (size_t)c->request_bytes * USB_CAPTURE_DEPTH;
}
size_t usb_capture_locked_bytes(const struct usb_capture* c) { return sizeof(*c->requests) * USB_CAPTURE_DEPTH + (c->mapped ? 0 : (size_t)c->request_bytes * USB_CAPTURE_DEPTH); }
static void destroy_settled_capture(struct usb_capture* c) {
 usb_capture_finish_input(c);
 if (c->buffers && c->buffers != MAP_FAILED) munmap(c->buffers, (size_t)c->request_bytes * USB_CAPTURE_DEPTH);
 if (c->requests && c->requests != MAP_FAILED) munmap(c->requests, sizeof(*c->requests) * USB_CAPTURE_DEPTH);
 free(c);
}
int usb_capture_create(struct usb_file file, const struct usb_video_mode* m, struct usb_frame_sink sink, struct usb_capture** out) {
 if (!out || *out || !m || !m->max_packet || !m->frame_bytes) return EINVAL;
 struct usb_capture* c = calloc(1, sizeof(*c));
 if (!c) return ENOMEM;
 c->file = file;
 c->endpoint = m->endpoint;
 /* Size each request in complete endpoint packets. A short completion
  * (including a ZLP) terminates the current payload. */
 c->request_bytes = USB_CAPTURE_REQUEST_BYTES / m->max_packet * m->max_packet;
 size_t bytes = (size_t)c->request_bytes * USB_CAPTURE_DEPTH;
 c->decoder = usb_frame_decoder_create(m->frame_bytes, 2, sink);
 c->buffers = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, file.fd, 0);
 c->mapped = c->buffers != MAP_FAILED;
 if (!c->mapped) c->buffers = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
 int error = c->buffers == MAP_FAILED ? syscall_error() : !c->decoder ? ENOMEM : 0;
 if (!error && !c->mapped && mlock(c->buffers, bytes) < 0) error = syscall_error();
 c->requests = mmap(NULL, sizeof(*c->requests) * USB_CAPTURE_DEPTH, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
 if (c->requests == MAP_FAILED && !error) error = syscall_error();
 if (!error && mlock(c->requests, sizeof(*c->requests) * USB_CAPTURE_DEPTH) < 0) error = syscall_error();
 for (unsigned i = 0; !error && i < USB_CAPTURE_DEPTH; ++i) {
  c->requests[i] =
   (struct usbdevfs_urb){.type = USBDEVFS_URB_TYPE_BULK, .endpoint = c->endpoint, .buffer = (uint8_t*)c->buffers + (size_t)i * c->request_bytes, .buffer_length = (int)c->request_bytes};
 }
 if (error) {
  destroy_settled_capture(c);
  return error;
 }
 *out = c;
 return 0;
}
int usb_capture_resubmit(struct usb_capture* c, unsigned i) {
 if (i >= USB_CAPTURE_DEPTH || c->submitted[i] || c->cancelled) return EINVAL;
 if (usb_ioctl(c->file, USBDEVFS_SUBMITURB, &c->requests[i]) < 0) return syscall_error();
 c->ordinal[i] = c->next_submit++;
 c->submitted[i] = true;
 c->stop_endpoint = true;
 ++c->in_flight;
 return 0;
}
int usb_capture_start(struct usb_capture* c, size_t negotiated_payload) {
 if (negotiated_payload < 2 || negotiated_payload > UINT32_C(67108864) || c->next_submit || c->cancelled) return EINVAL;
 c->decoder->max_payload = negotiated_payload;
 for (unsigned i = 0; i < USB_CAPTURE_DEPTH; ++i) {
  int result = usb_capture_resubmit(c, i);
  if (result) return result;
 }
 return 0;
}
static int reap(struct usb_capture* c, unsigned* index) {
 struct usbdevfs_urb* urb = NULL;
 if (usb_ioctl(c->file, USBDEVFS_REAPURBNDELAY, (void*)&urb) < 0) return syscall_error();
 uintptr_t address = (uintptr_t)urb, base = (uintptr_t)c->requests;
 if (address < base || address - base >= sizeof(*urb) * USB_CAPTURE_DEPTH || (address - base) % sizeof(*urb)) return EPROTO;
 unsigned i = (unsigned)((address - base) / sizeof(*urb));
 if (!c->submitted[i]) return EPROTO;
 if (urb->actual_length >= 0 && urb->actual_length <= urb->buffer_length && c->decoder->sink.reaped)
  c->reaped_ns[i] = c->decoder->sink.reaped(c->decoder->sink.context, (size_t)urb->actual_length, c->in_flight - 1, !c->cancelled && !urb->status, !c->mapped && urb->actual_length > 0);
 c->submitted[i] = false;
 --c->in_flight;
 *index = i;
 return 0;
}
int usb_capture_reap(struct usb_capture* c, unsigned* index) {
 unsigned ticket = (unsigned)(c->next_delivery % USB_CAPTURE_DEPTH);
 if (!c->completed[ticket]) {
  unsigned i;
  int result = reap(c, &i);
  if (result) return result;
  unsigned slot = (unsigned)(c->ordinal[i] % USB_CAPTURE_DEPTH);
  if (c->completed[slot] || c->ordinal[i] - c->next_delivery >= USB_CAPTURE_DEPTH) return EPROTO;
  c->completed[slot] = i + 1;
 }
 if (!c->completed[ticket]) return EAGAIN;
 *index = c->completed[ticket] - 1;
 c->completed[ticket] = 0;
 ++c->next_delivery;
 struct usbdevfs_urb* u = &c->requests[*index];
 if (u->status) { return u->status < 0 ? -u->status : EIO; }
 if (u->actual_length < 0 || u->actual_length > u->buffer_length) return EOVERFLOW;
 if (c->decoder->sink.deliver) c->decoder->sink.deliver(c->decoder->sink.context, c->reaped_ns[*index]);
 usb_frame_decoder_feed(c->decoder, *index, u->buffer, (size_t)u->actual_length, c->request_bytes);
 return 0;
}
int usb_capture_cancel(struct usb_capture* c) {
 c->cancelled = true;
 for (unsigned i = 0; i < USB_CAPTURE_DEPTH; ++i)
  if (c->submitted[i]) {
   if (usb_ioctl(c->file, USBDEVFS_DISCARDURB, &c->requests[i]) < 0 && errno != EINVAL && errno != ENODEV) return syscall_error();
  }
 /* DISCARD kills each pending URB synchronously. Still collect completed
  * descriptors before releasing user storage. On disconnect the kernel
  * destroys outstanding URBs before removing the open file from the device. */
 while (c->in_flight) {
  unsigned index;
  int error = reap(c, &index);
  if (error == ENODEV) {
   /* HUP can precede destruction (USB_STATE_NOTATTACHED). The usbfs
    * file-list removal indicated by POLLERR follows destroy_all_async. */
   struct pollfd endpoint = {.fd = c->file.fd};
   if (poll(&endpoint, 1, 0) > 0 && (endpoint.revents & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP)) {
    c->in_flight = 0;
    break;
   }
  }
  if (error) return error;
 }
 if (c->stop_endpoint) {
  unsigned endpoint = c->endpoint;
  if (usb_ioctl(c->file, USBDEVFS_CLEAR_HALT, &endpoint) < 0 && errno != ENODEV) return syscall_error();
  c->stop_endpoint = false;
 }
 return 0;
}
int usb_capture_rearm(struct usb_capture* c) {
 if (!c->cancelled || c->in_flight || c->stop_endpoint) return EBUSY;
 struct usb_frame_decoder* d = c->decoder;
 finish_frame(d, false);
 *d = (struct usb_frame_decoder){.sink = d->sink, .frame_bytes = d->frame_bytes, .max_payload = d->max_payload, .fid = -1};
 memset(c->completed, 0, sizeof(c->completed));
 memset(c->submitted, 0, sizeof(c->submitted));
 c->next_submit = c->next_delivery = 0;
 c->cancelled = false;
 return 0;
}
int usb_video_release_interface(struct usb_file file, unsigned number) { return usb_ioctl(file, USBDEVFS_RELEASEINTERFACE, &number) < 0 ? syscall_error() : 0; }
int usb_capture_release_stream(struct usb_capture* c, unsigned number) {
 int error = usb_video_release_interface(c->file, number);
 if (error) return error;
 c->cancelled = true;
 c->in_flight = 0;
 memset(c->submitted, 0, sizeof(c->submitted));
 return 0;
}
void usb_capture_finish_input(struct usb_capture* c) {
 if (!c) return;
 usb_frame_decoder_destroy(c->decoder);
 c->decoder = NULL;
 c->file = (struct usb_file){.fd = -1};
}
void usb_capture_destroy(struct usb_capture* c) {
 if (!c || c->in_flight) return;
 destroy_settled_capture(c);
}
