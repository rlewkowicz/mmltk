/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef MMLTK_USB_VRAM_UAPI_H
#define MMLTK_USB_VRAM_UAPI_H
#include <linux/ioctl.h>
#include <linux/types.h>
#define USB_VRAM_ABI 2U
#define USB_VRAM_OBSERVE 1U
#define USB_VRAM_NODE "/dev/mmltk-usb-vram"
#define USB_VRAM_DEPTH 32U
#define USB_VRAM_CHUNK 16384U
#define USB_VRAM_SLOT_BYTES 11059200U
#define USB_VRAM_SLOTS 10U
/* The 4K X enumerates with a different product ID at each link speed. */
static inline int usb_vram_camera(unsigned int vendor, unsigned int product) { return vendor == 0x0fd9 && (product == 0x009b || product == 0x009c || product == 0x009d); }
/* Only the supervisor may select the device, before passing the open file. */
struct usb_vram_binding {
 __u32 abi, bus, device;
 __u8 control, stream, endpoint, reserved;
 char gpu_pci[16];
};
struct usb_vram_mode {
 __s32 dmabuf_fd;
 __u32 interval, frame_bytes, payload_bytes;
 __u8 format, frame, endpoint, reserved;
};
struct usb_vram_batch {
 __aligned_u64 sequence;
 __u32 offset, count, flags, reserved;
};
struct usb_vram_result {
 struct usb_vram_batch batch;
 __aligned_u64 ingress_ns[USB_VRAM_DEPTH];
 __u32 actual[USB_VRAM_DEPTH];
 __s32 status[USB_VRAM_DEPTH];
};
#define USB_VRAM_BIND _IOWR('U', 0xb0, struct usb_vram_binding)
#define USB_VRAM_START _IOWR('U', 0xb1, struct usb_vram_mode)
#define USB_VRAM_QUEUE _IOW('U', 0xb2, struct usb_vram_batch)
#define USB_VRAM_REAP _IOR('U', 0xb3, struct usb_vram_result)
#define USB_VRAM_STOP _IO('U', 0xb4)
#endif
