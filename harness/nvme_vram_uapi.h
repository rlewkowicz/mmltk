/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef OPTIMIZE_NVME_VRAM_UAPI_H
#define OPTIMIZE_NVME_VRAM_UAPI_H
#include <linux/ioctl.h>
#include <linux/types.h>

#define NVME_VRAM_BYTES 4096U
#define NVME_VRAM_ABI 1U
struct nvme_vram_read {
    __u32 abi;
    __s32 block_fd;
    __s32 dmabuf_fd;
    __u32 reserved;
    __u64 disk_offset;
    __u64 buffer_offset;
    /* Outputs are metadata only. No host payload address exists in this ABI. */
    __u64 dma_address;
    __s32 nvme_status;
    __u32 namespace_id;
};
#define NVME_VRAM_READ _IOWR('N', 0xe1, struct nvme_vram_read)
#endif
