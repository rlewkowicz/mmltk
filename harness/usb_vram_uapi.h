#ifndef OPTIMIZE_USB_VRAM_UAPI_H
#define OPTIMIZE_USB_VRAM_UAPI_H
#include <linux/types.h>
#include <linux/ioctl.h>
#define USB_VRAM_MAX_TRANSFERS 32
#define USB_VRAM_STRIDE 65536U
#define USB_VRAM_CHUNK 16384U
struct usb_vram_capture {
    __s32 dmabuf_fd;
    __u32 transfers;
    __u64 dma_address;
    __u32 actual[USB_VRAM_MAX_TRANSFERS];
    __s32 status[USB_VRAM_MAX_TRANSFERS];
};
#define USB_VRAM_CAPTURE _IOWR('V', 0x71, struct usb_vram_capture)
#endif
