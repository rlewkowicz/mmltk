#include "detail/usb_capture.h"
#include "detail/usb_control.h"
#include <errno.h>
#include <time.h>
#include <linux/usb/ch9.h>
#include <linux/usb/video.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

/// Accumulates UVC payloads across bulk requests and reports validated frame boundaries.
struct usb_frame_decoder {
  /// Callbacks retained until the parser ends its last open frame.
  struct usb_frame_sink sink;
  /// Exact number of pixel bytes required for a complete frame.
  size_t frame_bytes;
  /// Negotiated payload boundary in bytes including its header.
  size_t max_payload;
  /// Next frame-relative byte offset offered to the pixel sink.
  size_t offset;
  /// Bytes received toward the current UVC payload boundary.
  size_t payload_bytes;
  /// Number of bytes accumulated in the current header.
  size_t header_bytes;
  /// Scratch space for a possibly fragmented UVC header with an eight-bit length.
  uint8_t header[UINT8_MAX];
  /// Last recognized frame identifier bit, initially negative to admit the first frame.
  int fid;
  /// Whether a begin callback still requires a matching end.
  bool opened;
  /// Prevents an image with missing or invalid data from being accepted.
  bool bad_frame;
  /// Discards the rest of a payload whose header cannot be trusted.
  bool bad_payload;
  /// Indicates that subsequent bytes in this payload belong to image data.
  bool header_done;
  /// Requires an unambiguous frame transition after a malformed header.
  bool boundary_lost;
  /// Records the sink’s request for timing evidence on the current frame.
  bool sample_clock;
  /// Most recent optional PTS and source clock fields for this image.
  struct usb_frame_clock clock;
};

struct usb_frame_decoder* usb_frame_decoder_create(size_t bytes, size_t maximum,
                                                   struct usb_frame_sink sink) {
  if (!bytes || maximum < 2 || !sink.begin || !sink.pixels || !sink.end)
    return NULL;
  struct usb_frame_decoder* d = calloc(1, sizeof(*d));
  if (d) {
    d->sink = sink;
    d->frame_bytes = bytes;
    d->max_payload = maximum;
    d->fid = -1;
  }
  return d;
}

/// Close an open frame, accepting only an intact exact-length image with an end marker.
static void finish_frame(struct usb_frame_decoder* d, bool eof) {
  if (d->opened)
    d->sink.end(d->sink.context, eof && !d->bad_frame && d->offset == d->frame_bytes, &d->clock);
  d->opened = false;
}

/// Invalidate the current payload and frame and require boundary recovery.
static void malformed(struct usb_frame_decoder* d) {
  d->bad_payload = true;
  d->bad_frame = true;
  /* An unreadable FID cannot establish which frame these bytes came from.
   * Require a subsequent unambiguous boundary before beginning a new image. */
  d->boundary_lost = true;
}

/// Validate optional UVC fields, resolve frame changes and sample clocks only when requested.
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
  if (flags & UVC_STREAM_ERR)
    d->bad_frame = true;
  if (pts && d->sample_clock) {
    d->clock.has_pts = true;
    d->clock.pts = le32(d->header + 2);
  }
  if (scr && d->sample_clock) {
    const uint8_t* clock = d->header + 2 + (pts ? 4 : 0);
    d->clock.has_scr = true;
    d->clock.source_clock = le32(clock);
    d->clock.sof = (uint16_t)(le16(clock + 4) & 0x7ffu);
  }
  d->header_done = true;
}

/// Accumulate a split header and forward only in-bounds pixel ranges backed by this request.
static void payload_piece(struct usb_frame_decoder* d, unsigned request, const uint8_t* data,
                          size_t bytes) {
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
    if (d->header_bytes == d->header[0])
      accept_header(d);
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

/// Check header completeness and end markers, then reset per-payload state.
static void end_payload(struct usb_frame_decoder* d) {
  if (d->payload_bytes) {
    if (!d->header_done)
      malformed(d);
    if (d->header_done && (d->header[1] & UVC_STREAM_EOF))
      finish_frame(d, true);
  }
  d->payload_bytes = d->header_bytes = 0;
  d->bad_payload = d->header_done = false;
}

void usb_frame_decoder_feed(struct usb_frame_decoder* d, unsigned request, const uint8_t* data,
                            size_t completed, size_t submitted) {
  if (!d)
    return;
  if (completed > submitted || (completed && !data)) {
    malformed(d);
    return;
  }
  size_t left = completed;
  while (left) {
    size_t take = d->max_payload - d->payload_bytes;
    if (take > left)
      take = left;
    payload_piece(d, request, data, take);
    d->payload_bytes += take;
    left -= take;
    data += take;
    if (d->payload_bytes == d->max_payload)
      end_payload(d);
  }
  if (completed < submitted)
    end_payload(d);
}

void usb_frame_decoder_destroy(struct usb_frame_decoder* d) {
  if (d)
    finish_frame(d, false);
  free(d);
}

/// Owns the USB request ring, decode state and ordered delivery queue for one endpoint.
struct usb_capture {
  /// Borrowed USB handle retained until parser retirement.
  struct usb_file file;
  /// Distinguishes persistent USB mapping from separately locked host memory.
  bool mapped;
  /// Blocks further submissions until a successful rearm.
  bool cancelled;
  /// Tracks the endpoint reset still required after submitting requests.
  bool stop_endpoint;
  /// Number of submitted requests whose completions have yet to be reaped.
  unsigned in_flight;
  /// Packet-aligned byte length assigned to each bulk request.
  unsigned request_bytes;
  /// Device endpoint address shared by all ring entries.
  uint8_t endpoint;
  /// Contiguous transfer storage partitioned among the requests.
  void* buffers;
  /// Frame parser retained while incoming bytes can still be delivered.
  struct usb_frame_decoder* decoder;
  /// Locked USB request descriptors indexed by ring position.
  struct usbdevfs_urb* requests;
  /// Marks request indices still owned by the kernel.
  bool submitted[USB_CAPTURE_DEPTH];
  /// Monotonic ordinal assigned on the next successful submission.
  uint64_t next_submit;
  /// Ordinal required for the next delivery to the frame parser.
  uint64_t next_delivery;
  /// Submission order associated with each physical request.
  uint64_t ordinal[USB_CAPTURE_DEPTH];
  /// Per-request callback timestamps in nanoseconds retained across completion reordering.
  uint64_t reaped_ns[USB_CAPTURE_DEPTH];
  /// One-based request indices keyed by delivery ordinal modulo ring depth, with zero denoting an
  /// empty entry.
  unsigned completed[USB_CAPTURE_DEPTH]; /* one-based request index */
};

size_t usb_capture_storage(const struct usb_capture* c, void** base, bool* persistent) {
  *base = c->buffers;
  *persistent = c->mapped;
  return (size_t)c->request_bytes * USB_CAPTURE_DEPTH;
}

size_t usb_capture_locked_bytes(const struct usb_capture* c) {
  return sizeof(*c->requests) * USB_CAPTURE_DEPTH +
         (c->mapped ? 0 : (size_t)c->request_bytes * USB_CAPTURE_DEPTH);
}

/// Retire parser state and unmap both allocations after kernel ownership ends.
static void destroy_settled_capture(struct usb_capture* c) {
  usb_capture_finish_input(c);
  if (c->buffers && c->buffers != MAP_FAILED)
    munmap(c->buffers, (size_t)c->request_bytes * USB_CAPTURE_DEPTH);
  if (c->requests && c->requests != MAP_FAILED)
    munmap(c->requests, sizeof(*c->requests) * USB_CAPTURE_DEPTH);
  free(c);
}

int usb_capture_create(struct usb_file file, const struct usb_video_mode* m,
                       struct usb_frame_sink sink, struct usb_capture** out) {
  if (!out || *out || !m || !m->max_packet || !m->frame_bytes)
    return EINVAL;
  struct usb_capture* c = calloc(1, sizeof(*c));
  if (!c)
    return ENOMEM;
  c->file = file;
  c->endpoint = m->endpoint;
  /* Size each request in complete endpoint packets. A short completion
   * (including a ZLP) terminates the current payload. */
  c->request_bytes = USB_CAPTURE_REQUEST_BYTES / m->max_packet * m->max_packet;
  size_t bytes = (size_t)c->request_bytes * USB_CAPTURE_DEPTH;
  c->decoder = usb_frame_decoder_create(m->frame_bytes, 2, sink);
  c->buffers = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, file.fd, 0);
  c->mapped = c->buffers != MAP_FAILED;
  if (!c->mapped)
    c->buffers = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int error = c->buffers == MAP_FAILED ? syscall_error() : !c->decoder ? ENOMEM : 0;
  if (!error && !c->mapped && mlock(c->buffers, bytes) < 0)
    error = syscall_error();
  c->requests = mmap(NULL, sizeof(*c->requests) * USB_CAPTURE_DEPTH, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (c->requests == MAP_FAILED && !error)
    error = syscall_error();
  if (!error && mlock(c->requests, sizeof(*c->requests) * USB_CAPTURE_DEPTH) < 0)
    error = syscall_error();
  for (unsigned i = 0; !error && i < USB_CAPTURE_DEPTH; ++i) {
    c->requests[i] =
        (struct usbdevfs_urb){.type = USBDEVFS_URB_TYPE_BULK,
                              .endpoint = c->endpoint,
                              .buffer = (uint8_t*)c->buffers + (size_t)i * c->request_bytes,
                              .buffer_length = (int)c->request_bytes};
  }
  if (error) {
    destroy_settled_capture(c);
    return error;
  }
  *out = c;
  return 0;
}

int usb_capture_resubmit(struct usb_capture* c, unsigned i) {
  if (i >= USB_CAPTURE_DEPTH || c->submitted[i] || c->cancelled)
    return EINVAL;
  if (usb_ioctl(c->file, USBDEVFS_SUBMITURB, &c->requests[i]) < 0)
    return syscall_error();
  c->ordinal[i] = c->next_submit++;
  c->submitted[i] = true;
  c->stop_endpoint = true;
  ++c->in_flight;
  return 0;
}

int usb_capture_start(struct usb_capture* c, size_t negotiated_payload) {
  if (negotiated_payload < 2 || negotiated_payload > UINT32_C(67108864) || c->next_submit ||
      c->cancelled)
    return EINVAL;
  c->decoder->max_payload = negotiated_payload;
  for (unsigned i = 0; i < USB_CAPTURE_DEPTH; ++i) {
    int result = usb_capture_resubmit(c, i);
    if (result)
      return result;
  }
  return 0;
}

/// Collect one nonblocking completion, reject foreign descriptors and report valid transfer
/// measurements.
static int reap(struct usb_capture* c, unsigned* index) {
  struct usbdevfs_urb* urb = NULL;
  if (usb_ioctl(c->file, USBDEVFS_REAPURBNDELAY, (void*)&urb) < 0)
    return syscall_error();
  uintptr_t address = (uintptr_t)urb, base = (uintptr_t)c->requests;
  if (address < base || address - base >= sizeof(*urb) * USB_CAPTURE_DEPTH ||
      (address - base) % sizeof(*urb))
    return EPROTO;
  unsigned i = (unsigned)((address - base) / sizeof(*urb));
  if (!c->submitted[i])
    return EPROTO;
  if (urb->actual_length >= 0 && urb->actual_length <= urb->buffer_length &&
      c->decoder->sink.reaped)
    c->reaped_ns[i] = c->decoder->sink.reaped(c->decoder->sink.context, (size_t)urb->actual_length,
                                              c->in_flight - 1, !c->cancelled && !urb->status,
                                              !c->mapped && urb->actual_length > 0);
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
    if (result)
      return result;
    unsigned slot = (unsigned)(c->ordinal[i] % USB_CAPTURE_DEPTH);
    if (c->completed[slot] || c->ordinal[i] - c->next_delivery >= USB_CAPTURE_DEPTH)
      return EPROTO;
    c->completed[slot] = i + 1;
  }
  if (!c->completed[ticket])
    return EAGAIN;
  *index = c->completed[ticket] - 1;
  c->completed[ticket] = 0;
  ++c->next_delivery;
  struct usbdevfs_urb* u = &c->requests[*index];
  if (u->status) {
    return u->status < 0 ? -u->status : EIO;
  }
  if (u->actual_length < 0 || u->actual_length > u->buffer_length)
    return EOVERFLOW;
  if (c->decoder->sink.deliver)
    c->decoder->sink.deliver(c->decoder->sink.context, c->reaped_ns[*index]);
  usb_frame_decoder_feed(c->decoder, *index, u->buffer, (size_t)u->actual_length, c->request_bytes);
  return 0;
}

int usb_capture_cancel(struct usb_capture* c) {
  c->cancelled = true;
  for (unsigned i = 0; i < USB_CAPTURE_DEPTH; ++i)
    if (c->submitted[i]) {
      if (usb_ioctl(c->file, USBDEVFS_DISCARDURB, &c->requests[i]) < 0 && errno != EINVAL &&
          errno != ENODEV)
        return syscall_error();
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
      if (poll(&endpoint, 1, 0) > 0 &&
          (endpoint.revents & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP)) {
        c->in_flight = 0;
        break;
      }
    }
    if (error)
      return error;
  }
  if (c->stop_endpoint) {
    unsigned endpoint = c->endpoint;
    if (usb_ioctl(c->file, USBDEVFS_CLEAR_HALT, &endpoint) < 0 && errno != ENODEV)
      return syscall_error();
    c->stop_endpoint = false;
  }
  return 0;
}

int usb_capture_rearm(struct usb_capture* c) {
  if (!c->cancelled || c->in_flight || c->stop_endpoint)
    return EBUSY;
  struct usb_frame_decoder* d = c->decoder;
  finish_frame(d, false);
  *d = (struct usb_frame_decoder){
    .sink = d->sink, .frame_bytes = d->frame_bytes, .max_payload = d->max_payload, .fid = -1};
  memset(c->completed, 0, sizeof(c->completed));
  memset(c->submitted, 0, sizeof(c->submitted));
  c->next_submit = c->next_delivery = 0;
  c->cancelled = false;
  return 0;
}

int usb_video_release_interface(struct usb_file file, unsigned number) {
  return usb_ioctl(file, USBDEVFS_RELEASEINTERFACE, &number) < 0 ? syscall_error() : 0;
}

int usb_capture_release_stream(struct usb_capture* c, unsigned number) {
  int error = usb_video_release_interface(c->file, number);
  if (error)
    return error;
  c->cancelled = true;
  c->in_flight = 0;
  memset(c->submitted, 0, sizeof(c->submitted));
  return 0;
}

void usb_capture_finish_input(struct usb_capture* c) {
  if (!c)
    return;
  usb_frame_decoder_destroy(c->decoder);
  c->decoder = NULL;
  c->file = (struct usb_file){.fd = -1};
}

void usb_capture_destroy(struct usb_capture* c) {
  if (!c || c->in_flight)
    return;
  destroy_settled_capture(c);
}
