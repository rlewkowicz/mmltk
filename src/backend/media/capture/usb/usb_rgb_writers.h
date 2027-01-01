#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {
  /// Number of lanes dividing an image by row bands or color components.
  USB_WRITER_COUNT = 3,
  /// Maximum outstanding range descriptors per writer queue.
  USB_WRITER_CAPACITY = 64
};
struct usb_writer;

/// One writer’s contiguous or strided portion of a request-backed image.
struct usb_pixel_work {
  /// Borrowed address of the first selected byte, valid through physical completion.
  const uint8_t* source;
  /// Byte offset of the first write from the destination image base.
  size_t offset;
  /// Number of individual bytes selected for this lane.
  size_t count;
  /// Byte spacing between selected values in both source and destination.
  size_t step;
  /// Ring index kept out of hardware circulation during this read.
  unsigned request;
  /// Frame slot whose publication awaits this range.
  unsigned slot;
};

/// Backend callbacks implementing grouped submission, completion and individual range release.
struct usb_writer_ops {
  /// Caller state retained through the final callback.
  void* context;
  /// Submit a possibly merged span under its leading queue index and return zero or an error.
  int (*submit)(void*, unsigned entry, const struct usb_pixel_work*);
  /// Poll a submitted group, returning EAGAIN while the read remains outstanding.
  int (*query)(void*, unsigned entry);
  /// Release each original range once its submission has physically completed.
  void (*release)(void*, const struct usb_pixel_work*);
};

/* Physical byte offsets include row padding and the NV12 chroma plane. */
/// Returns the half-open byte interval for one whole-row band, counting row padding and NV12 chroma
/// rows.
void usb_writer_band(size_t rows, size_t stride, unsigned lane, size_t* begin, size_t* end);
/// Selects a row band or BGR component, clipping to the current row when padding shifts channel
/// alignment and rejecting invalid or empty ranges.
bool usb_writer_range(struct usb_pixel_work*, unsigned lane, bool channels, size_t rows,
                      size_t stride, size_t offset, const uint8_t*, size_t bytes);
/// Copy the selected bytes into their destination positions in a caller-owned staging frame.
void usb_writer_stage(uint8_t* frame, const struct usb_pixel_work*);
/// Allocate and lock an empty writer queue, returning null on mapping or residency failure.
struct usb_writer* usb_writer_create(struct usb_writer_ops);
/// Return the byte size of one resident writer allocation.
size_t usb_writer_storage_bytes(void);
/// Unmap the queue after callers have stopped using its entries and settled physical reads.
void usb_writer_destroy(struct usb_writer*);
/// Offer one borrowed range without blocking, returning false when all entries remain occupied.
bool usb_writer_offer(struct usb_writer*, const struct usb_pixel_work*);
/* One bounded physical-completion drain and submission pass. EAGAIN from
 * query leaves host and destination custody with the pending record. */
/// Retires completed groups in order and submits adjacent spans, keeping both source and
/// destination borrowed on a pending query.
int usb_writer_step(struct usb_writer*);
/// Report whether every offered descriptor has been released by the consumer.
bool usb_writer_idle(const struct usb_writer*);
#ifdef __cplusplus
}
#endif
