#pragma once
#include "usb_capture.h"
#include <errno.h>
#include <sys/ioctl.h>
static inline uint32_t le16(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t le32(const uint8_t* p) { return le16(p) | le16(p + 2) << 16; }
static inline int syscall_error(void) {
 const int error = errno;
 return error ? error : EIO;
}
static inline int usb_ioctl(struct usb_file file, unsigned long operation, void* arg) {
 int rc;
 do { rc = file.ioctl ? file.ioctl(file.context, file.fd, operation, arg) : ioctl(file.fd, operation, arg); } while (rc < 0 && errno == EINTR);
 return rc;
}
