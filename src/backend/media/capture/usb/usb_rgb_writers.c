#include "usb_rgb_writers.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

void usb_writer_band(size_t rows, size_t stride, unsigned lane, size_t* begin, size_t* end) {
  size_t complete = rows / USB_WRITER_COUNT, remainder = rows % USB_WRITER_COUNT;
  *begin = (complete * lane + remainder * lane / USB_WRITER_COUNT) * stride;
  *end = (complete * (lane + 1) + remainder * (lane + 1) / USB_WRITER_COUNT) * stride;
}

bool usb_writer_range(struct usb_pixel_work* w, unsigned lane, bool channels, size_t rows,
                      size_t stride, size_t offset, const uint8_t* data, size_t bytes) {
  if (lane >= USB_WRITER_COUNT || !stride || rows > SIZE_MAX / stride || offset > rows * stride ||
      bytes > rows * stride - offset || !bytes)
    return false;
  size_t first = offset, end = offset + bytes;
  if (channels) {
    /* Lane zero writes B at byte offsets 0,3,... relative to each row.
     * A padded row may shift the channel alignment of its successor. */
    if (stride % 3 && end - first > stride - first % stride)
      end = first + (stride - first % stride);
    size_t skip = (3 + lane - (offset % stride) % 3) % 3;
    if (skip >= end - first)
      return false;
    first += skip;
    w->step = 3;
  } else {
    size_t low, high;
    usb_writer_band(rows, stride, lane, &low, &high);
    if (first < low)
      first = low;
    if (end > high)
      end = high;
    if (first >= end)
      return false;
    w->step = 1;
  }
  w->source = data + (first - offset);
  w->offset = first;
  w->count = 1 + (end - first - 1) / w->step;
  return true;
}

void usb_writer_stage(uint8_t* frame, const struct usb_pixel_work* w) {
  if (w->step == 1)
    memcpy(frame + w->offset, w->source, w->count);
  else
    for (size_t i = 0; i < w->count; ++i)
      frame[w->offset + i * w->step] = w->source[i * w->step];
}

/// Single-producer work ring with ordered retirement of physical pixel reads.
struct usb_writer {
  /// Consumer callbacks retained while work can still be submitted or released.
  struct usb_writer_ops ops;
  /// Original range descriptors retained through completion even when submissions merge.
  struct usb_pixel_work queue[USB_WRITER_CAPACITY];
  /// Producer cursor publishing new work to the writer.
  _Atomic unsigned offered;
  /// Consumer cursor marking the end of completed and released work.
  _Atomic unsigned retired;
  /// Next range awaiting physical submission by the writer.
  unsigned launched;
  /// Count of original ranges covered by the submission at each leading entry.
  unsigned group_size[USB_WRITER_CAPACITY];
};

struct usb_writer* usb_writer_create(struct usb_writer_ops ops) {
  struct usb_writer* w =
      mmap(NULL, sizeof(*w), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (w == MAP_FAILED)
    return NULL;
  if (mlock(w, sizeof(*w)) < 0) {
    munmap(w, sizeof(*w));
    return NULL;
  }
  w->ops = ops;
  return w;
}

size_t usb_writer_storage_bytes(void) {
  return sizeof(struct usb_writer);
}

void usb_writer_destroy(struct usb_writer* w) {
  if (w)
    munmap(w, sizeof(*w));
}

bool usb_writer_offer(struct usb_writer* w, const struct usb_pixel_work* job) {
  unsigned head = atomic_load_explicit(&w->offered, memory_order_relaxed);
  if (head - atomic_load_explicit(&w->retired, memory_order_acquire) == USB_WRITER_CAPACITY)
    return false;
  w->queue[head % USB_WRITER_CAPACITY] = *job;
  atomic_store_explicit(&w->offered, head + 1, memory_order_release);
  return true;
}

int usb_writer_step(struct usb_writer* w) {
  unsigned retired = atomic_load_explicit(&w->retired, memory_order_relaxed);
  while (retired != w->launched) {
    unsigned entry = retired % USB_WRITER_CAPACITY;
    int result = w->ops.query(w->ops.context, entry);
    if (result == EAGAIN)
      break;
    if (result)
      return result;
    unsigned count = w->group_size[entry];
    for (unsigned i = 0; i < count; ++i)
      w->ops.release(w->ops.context, &w->queue[(retired + i) % USB_WRITER_CAPACITY]);
    retired += count;
    atomic_store_explicit(&w->retired, retired, memory_order_release);
  }
  unsigned head = atomic_load_explicit(&w->offered, memory_order_acquire);
  while (w->launched != head) {
    unsigned entry = w->launched % USB_WRITER_CAPACITY;
    struct usb_pixel_work span = w->queue[entry];
    unsigned count = 1;
    while (w->launched + count != head) {
      const struct usb_pixel_work* next = &w->queue[(w->launched + count) % USB_WRITER_CAPACITY];
      if (!span.step || span.count > SIZE_MAX / span.step)
        break;
      size_t advance = span.count * span.step;
      if (next->slot != span.slot || next->step != span.step || next->offset < span.offset ||
          next->offset - span.offset != advance ||
          (uintptr_t)next->source < (uintptr_t)span.source ||
          (uintptr_t)next->source - (uintptr_t)span.source != advance ||
          next->count > SIZE_MAX - span.count)
        break;
      span.count += next->count;
      ++count;
    }
    int result = w->ops.submit(w->ops.context, entry, &span);
    if (result)
      return result;
    w->group_size[entry] = count;
    w->launched += count;
  }
  return 0;
}

bool usb_writer_idle(const struct usb_writer* w) {
  return atomic_load_explicit(&w->retired, memory_order_acquire) ==
         atomic_load_explicit(&w->offered, memory_order_acquire);
}
