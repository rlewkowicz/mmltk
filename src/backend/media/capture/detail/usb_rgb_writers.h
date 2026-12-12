#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { USB_WRITER_COUNT = 3, USB_WRITER_CAPACITY = 64 };
struct usb_writer;
struct CUstream_st;
struct usb_pixel_work {
 const uint8_t *source;
 size_t offset, count, step;
 unsigned request, slot;
};
struct usb_writer_ops {
 void *context;
 int (*submit)(void *, unsigned entry, const struct usb_pixel_work *);
 int (*query)(void *, unsigned entry);
 void (*release)(void *, const struct usb_pixel_work *);
};
/* Physical byte offsets include row padding and the NV12 chroma plane. */
void usb_writer_band(size_t rows, size_t stride, unsigned lane, size_t *begin, size_t *end);
bool usb_writer_range(struct usb_pixel_work *, unsigned lane, bool channels, size_t rows, size_t stride, size_t offset, const uint8_t *, size_t bytes);
void usb_writer_stage(uint8_t *frame, const struct usb_pixel_work *);
/* The source remains pinned until this stream physically settles. */
int usb_writer_upload(struct CUstream_st *, uint8_t *destination, const struct usb_pixel_work *);
struct usb_writer *usb_writer_create(struct usb_writer_ops);
size_t usb_writer_storage_bytes(void);
void usb_writer_destroy(struct usb_writer *);
bool usb_writer_offer(struct usb_writer *, const struct usb_pixel_work *);
/* One bounded physical-completion drain and submission pass. EAGAIN from
 * query leaves host and destination custody with the pending record. */
int usb_writer_step(struct usb_writer *);
bool usb_writer_idle(const struct usb_writer *);
#ifdef __cplusplus
}
#endif
