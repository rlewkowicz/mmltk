#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* All transport functions run on one readiness owner. A range names bytes in
 * a reaped request. The consumer releases that request after its final read. */
enum { USB_CAPTURE_DEPTH = 32, USB_CAPTURE_REQUEST_BYTES = 65536 };
struct usb_capture;
struct usb_file {
 int fd;
 void* context;
 int (*ioctl)(void*, int, unsigned long, void*);
};
struct usb_frame_decoder;
struct usb_frame_clock {
 uint32_t pts, source_clock;
 uint16_t sof;
 bool has_pts, has_scr;
};
struct usb_frame_sink {
 void* context;
 /* Select optional device-clock evidence. Frame boundaries and byte checks are independent of timing. */
 bool (*begin)(void*);
 void (*pixels)(void*, unsigned request, size_t offset, const uint8_t*, size_t);
 void (*end)(void*, bool complete, const struct usb_frame_clock*);
 uint64_t (*reaped)(void*, size_t completed_bytes, unsigned submitted_unreaped, bool successful, bool kernel_reap_copy);
 void (*deliver)(void*, uint64_t reap_ns);
};
struct usb_frame_decoder* usb_frame_decoder_create(size_t frame_bytes, size_t max_payload, struct usb_frame_sink);
void usb_frame_decoder_feed(struct usb_frame_decoder*, unsigned request, const uint8_t*, size_t completed, size_t submitted);
void usb_frame_decoder_destroy(struct usb_frame_decoder*);
struct usb_video_mode {
 uint32_t width, height, fourcc, interval, frame_bytes;
 uint32_t payload_bytes;
 uint16_t version, max_packet;
 uint8_t control, stream, endpoint, format_index, frame_index, input_status_unit;
 /* A USB descriptor length is one byte. Even the longest frame descriptor
  * fits all discrete intervals here (continuous uses min, max and step). */
 uint8_t interval_count;
 uint32_t intervals[57];
 uint32_t minimum_interval;
};
/* Only the selected active configuration, exact mode and one VC/VS bulk
 * function are admitted. USB class interface and endpoint numbers are discovered. */
int usb_video_describe(const uint8_t*, size_t, unsigned configuration, struct usb_video_mode*);
uint32_t usb_video_interval(const struct usb_video_mode*, uint32_t rate_numerator, uint32_t rate_denominator);
int usb_video_inspect(struct usb_file file, struct usb_video_mode*);
struct usb_video_input_status {
 uint32_t cable, stable;
 uint8_t timing[40];
};
struct usb_video_input_timing {
 uint32_t width, height, rate_numerator, rate_denominator;
 uint16_t mode_flags;
};
/* Read-only RTICE HDMI getters on the descriptor-matched extension unit.
 * The caller already owns the control interface; this never claims it. */
int usb_video_read_input_status(struct usb_file, const struct usb_video_mode*, struct usb_video_input_status*);
/* Same read-only protocol through the bound video driver's extension controls.
 * Does not claim, detach, reset or change the streaming interface. */
int usb_video_read_bound_input_status(struct usb_file, const struct usb_video_mode*, struct usb_video_input_status*);
int usb_video_decode_input_timing(const struct usb_video_input_status*, struct usb_video_input_timing*);
int usb_video_commit(struct usb_file file, struct usb_video_mode*);
int usb_capture_create(struct usb_file file, const struct usb_video_mode*, struct usb_frame_sink, struct usb_capture**);
size_t usb_capture_locked_bytes(const struct usb_capture*);
size_t usb_capture_storage(const struct usb_capture*, void** base, bool* persistent);
int usb_capture_start(struct usb_capture*, size_t negotiated_payload);
/* Returns EAGAIN when there is no completed request. One successful call
 * transfers custody of the indicated request, even for a zero-length completion. */
int usb_capture_reap(struct usb_capture*, unsigned* request);
int usb_capture_rearm(struct usb_capture*);
int usb_capture_resubmit(struct usb_capture*, unsigned request);
int usb_capture_cancel(struct usb_capture*);
/* Successful release synchronously kills URBs belonging to this interface. */
int usb_video_release_interface(struct usb_file, unsigned interface_number);
int usb_capture_release_stream(struct usb_capture*, unsigned interface_number);
/* After the final reap and interface release, discard the parser and borrowed
 * callbacks even when the request records and backing must stay in custody. */
void usb_capture_finish_input(struct usb_capture*);
void usb_capture_destroy(struct usb_capture*);
#ifdef __cplusplus
}
#endif
