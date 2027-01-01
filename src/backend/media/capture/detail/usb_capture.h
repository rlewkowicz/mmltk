#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* All transport functions run on one readiness owner. A range names bytes in
 * a reaped request. The consumer releases that request after its final read. */
enum {
  /// Maximum number of bulk requests in the capture ring.
  USB_CAPTURE_DEPTH = 32,
  /// Per-request byte budget before rounding down to whole endpoint packets.
  USB_CAPTURE_REQUEST_BYTES = 65536
};
struct usb_capture;

/// Borrows an open device descriptor and optional ioctl provider for one readiness owner.
struct usb_file {
  /// Descriptor used for USB control or streaming operations.
  int fd;
  /// Opaque caller state passed to the optional ioctl implementation.
  void* context;
  /// Override the system ioctl using the supplied context and descriptor.
  int (*ioctl)(void*, int, unsigned long, void*);
};
struct usb_frame_decoder;

/// Optional timing evidence from a frame’s UVC payload headers.
struct usb_frame_clock {
  /// Device presentation timestamp in source clock ticks when present.
  uint32_t pts;
  /// Device source clock sample carried by the clock reference.
  uint32_t source_clock;
  /// Low eleven bits of the associated USB start-of-frame number.
  uint16_t sof;
  /// Indicates a sampled presentation timestamp is available.
  bool has_pts;
  /// Validates both the source clock and USB frame number.
  bool has_scr;
};

/// Borrows a consumer’s callbacks for ordered frame decoding on the readiness owner.
struct usb_frame_sink {
  /// Caller-owned callback state that must survive the decoder.
  void* context;
  /* Select optional device-clock evidence. Frame boundaries and byte checks are independent of timing. */
  /// Selects optional clock sampling at frame start while preserving all boundary and byte checks.
  bool (*begin)(void*);
  /// Consume a request-backed byte range at a frame-relative offset, retaining its request through
  /// the last read.
  void (*pixels)(void*, unsigned request, size_t offset, const uint8_t*, size_t);
  /// Finish a frame with a completeness flag and borrowed clock sample, including incomplete
  /// termination.
  void (*end)(void*, bool complete, const struct usb_frame_clock*);
  /// Record request completion, remaining depth, success and kernel copying, returning the
  /// observation time in nanoseconds.
  uint64_t (*reaped)(void*, size_t completed_bytes, unsigned submitted_unreaped, bool successful,
                     bool kernel_reap_copy);
  /// Receive the retained reap timestamp just before ordered decoding.
  void (*deliver)(void*, uint64_t reap_ns);
};
/// Requires nonzero frame bytes, at least two payload bytes and begin, pixels and end callbacks,
/// returning null on invalid input or allocation failure.
struct usb_frame_decoder* usb_frame_decoder_create(size_t frame_bytes, size_t max_payload,
                                                   struct usb_frame_sink);
/// Feeds bytes in submission order, treating any short completion including zero bytes as a payload
/// boundary.
void usb_frame_decoder_feed(struct usb_frame_decoder*, unsigned request, const uint8_t*,
                            size_t completed, size_t submitted);
/// End any open frame as incomplete before releasing the decoder and its callbacks.
void usb_frame_decoder_destroy(struct usb_frame_decoder*);

/// Binds one UVC bulk streaming mode to its descriptor indices and transfer limits.
struct usb_video_mode {
  /// Number of pixels in each output row.
  uint32_t width;
  /// Number of rows in the output image.
  uint32_t height;
  /// V4L2 format code corresponding to the advertised UVC pixel layout.
  uint32_t fourcc;
  /// Chosen frame period in 100 ns ticks.
  uint32_t interval;
  /// Required pixel payload size of a complete frame in bytes.
  uint32_t frame_bytes;
  /// Maximum negotiated UVC payload size in bytes.
  uint32_t payload_bytes;
  /// UVC specification revision determining control record size.
  uint16_t version;
  /// Maximum packet size of the selected endpoint in bytes.
  uint16_t max_packet;
  /// Interface number for the video control function.
  uint8_t control;
  /// Interface number to claim for bulk streaming.
  uint8_t stream;
  /// Address of the bulk input endpoint.
  uint8_t endpoint;
  /// One-based format descriptor index used in probe and commit.
  uint8_t format_index;
  /// Frame descriptor index for the selected output dimensions.
  uint8_t frame_index;
  /// Descriptor-matched extension unit for input signal queries, zero when unavailable.
  uint8_t input_status_unit;
  /* A USB descriptor length is one byte. Even the longest frame descriptor
   * fits all discrete intervals here (continuous uses min, max and step). */
  /// Discrete interval count, with zero indicating a continuous range.
  uint8_t interval_count;
  /// Stores up to 57 discrete periods in 100 ns ticks or the minimum, maximum and step for a
  /// continuous range.
  uint32_t intervals[57];
  /// Shortest period in 100 ns ticks permitted by link and rate constraints.
  uint32_t minimum_interval;
};

/* Only the selected active configuration, exact mode and one VC/VS bulk
 * function are admitted. USB class interface and endpoint numbers are discovered. */
/// Discovers interfaces and endpoint for one bulk video function matching the exact active mode,
/// returning an errno on failure.
int usb_video_describe(const uint8_t*, size_t, unsigned configuration, struct usb_video_mode*);
/// Returns an exact requested period in 100 ns ticks when supported, otherwise the fastest eligible
/// period or zero if none fits.
uint32_t usb_video_interval(const struct usb_video_mode*, uint32_t rate_numerator,
                            uint32_t rate_denominator);
/// Confirm the selected configuration and mode against the opened USB device before interface
/// takeover.
int usb_video_inspect(struct usb_file file, struct usb_video_mode*);

/// Raw read-only HDMI input evidence supplied by the capture device.
struct usb_video_input_status {
  /// Connection result, zero when no input cable is detected.
  uint32_t cable;
  /// Signal lock indication required before timing can be trusted.
  uint32_t stable;
  /// Device timing record containing dimensions, measured rate and mode flags.
  uint8_t timing[40];
};

/// Decoded HDMI signal properties suitable for associating capture with a negotiated mode.
struct usb_video_input_timing {
  /// Active horizontal resolution of the input signal in pixels.
  uint32_t width;
  /// Active vertical resolution of the input signal in lines.
  uint32_t height;
  /// Frame count in the normalized signal rate.
  uint32_t rate_numerator;
  /// Seconds corresponding to the signal rate numerator, including broadcast fractions.
  uint32_t rate_denominator;
  /// Packed device timing flags distinguishing input modes.
  uint16_t mode_flags;
};

/* Read-only RTICE HDMI getters on the descriptor-matched extension unit.
 * The caller already owns the control interface; this never claims it. */
/// Read HDMI state through the caller’s claimed control interface without acquiring it.
int usb_video_read_input_status(struct usb_file, const struct usb_video_mode*,
                                struct usb_video_input_status*);
/* Same read-only protocol through the bound video driver's extension controls.
 * Does not claim, detach, reset or change the streaming interface. */
/// Read HDMI state through the bound driver’s extension controls without detaching or changing
/// streaming.
int usb_video_read_bound_input_status(struct usb_file, const struct usb_video_mode*,
                                      struct usb_video_input_status*);
/// Decode a stable signal and normalize recognized rate windows, distinguishing absent cable,
/// unlocked signal and missing timing.
int usb_video_decode_input_timing(const struct usb_video_input_status*,
                                  struct usb_video_input_timing*);
/// Probe and commit the selected mode, rejecting altered frame properties, payload limits or an
/// unexpected alternate setting.
int usb_video_commit(struct usb_file file, struct usb_video_mode*);
/// Creates a single-owner ring in an empty output pointer, borrowing the device and callback
/// context through input retirement.
int usb_capture_create(struct usb_file file, const struct usb_video_mode*, struct usb_frame_sink,
                       struct usb_capture**);
/// Count locked descriptor bytes and any separately pinned fallback transfer storage.
size_t usb_capture_locked_bytes(const struct usb_capture*);
/// Return the ring size in bytes and expose its borrowed base and persistent mapping flag.
size_t usb_capture_storage(const struct usb_capture*, void** base, bool* persistent);
/// Submit the ring for payloads from two bytes through 64 MiB. Earlier submissions remain
/// outstanding on partial failure.
int usb_capture_start(struct usb_capture*, size_t negotiated_payload);
/* Returns EAGAIN when there is no completed request. One successful call
 * transfers custody of the indicated request, even for a zero-length completion. */
/// Deliver the next request in order, returning EAGAIN when unavailable. Success transfers custody
/// even for a zero-byte completion.
int usb_capture_reap(struct usb_capture*, unsigned* request);
/// Reset parser and submission order after cancellation, returning EBUSY until requests and
/// endpoint have settled.
int usb_capture_rearm(struct usb_capture*);
/// Resubmit a released request index after its final consumer read, rejecting duplicates or
/// cancellation.
int usb_capture_resubmit(struct usb_capture*, unsigned request);
/// Stop submissions, discard and drain outstanding transfers and clear the endpoint, returning the
/// first unresolved error.
int usb_capture_cancel(struct usb_capture*);
/* Successful release synchronously kills URBs belonging to this interface. */
/// Release one claimed interface, synchronously killing its remaining requests on success.
int usb_video_release_interface(struct usb_file, unsigned interface_number);
/// Release the stream interface and clear submitted custody only when release succeeds.
int usb_capture_release_stream(struct usb_capture*, unsigned interface_number);
/* After the final reap and interface release, discard the parser and borrowed
 * callbacks even when the request records and backing must stay in custody. */
/// Detach the parser, callbacks and file after final reap and release while retaining request
/// storage.
void usb_capture_finish_input(struct usb_capture*);
/// Free settled capture storage, leaving a ring with outstanding requests intact.
void usb_capture_destroy(struct usb_capture*);
#ifdef __cplusplus
}
#endif
