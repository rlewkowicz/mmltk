/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef MMLTK_NVME_VRAM_H
#define MMLTK_NVME_VRAM_H
#include <linux/types.h>
#include <linux/ioctl.h>
#define NVME_VRAM_ABI 3U
#define NVME_VRAM_BLOCK 4096U
#define NVME_VRAM_MAX (4U << 20)
#define NVME_VRAM_DEPTH 32U
/* Only the privileged admission endpoint accepts an exclusive partition fd. */
struct nvme_vram_target {
 __u32 abi;
 __s32 partition;
 __u64 base;
 __u64 bytes;
 char serial[24];
 char partuuid[40];
 __u8 enrollment[16];
 __u32 domain, bus, devfn, nsid;
 __u32 initialize, reserved;
};
struct nvme_vram_info {
 struct nvme_vram_target target;
 __u64 next;
 __u64 sequence;
 __u64 dma_mask;
};
struct nvme_vram_generation {
 __u64 offset, bytes, generation;
 __u8 object[16], shard[16], digest[32];
};
struct nvme_vram_control {
 __u64 offset, address;
 __u32 bytes, reserved;
};
struct nvme_vram_mapping {
 __s32 dmabuf;
 __u32 domain, bus, devfn;
 __u64 bytes;
};
struct nvme_vram_read {
 __u64 offset, destination;
 __u32 bytes, reserved;
};
#define NVME_VRAM_ENROLL _IOW('N', 0xd0, struct nvme_vram_target)
#define NVME_VRAM_INFO _IOR('N', 0xd1, struct nvme_vram_info)
#define NVME_VRAM_BEGIN _IOW('N', 0xd2, struct nvme_vram_generation)
#define NVME_VRAM_WRITE _IOW('N', 0xd3, struct nvme_vram_control)
#define NVME_VRAM_METADATA _IOW('N', 0xd4, struct nvme_vram_control)
#define NVME_VRAM_COMMIT _IOW('N', 0xd5, struct nvme_vram_generation)
#define NVME_VRAM_PIN _IOW('N', 0xd6, struct nvme_vram_generation)
#define NVME_VRAM_MAP _IOW('N', 0xd7, struct nvme_vram_mapping)
#define NVME_VRAM_READ _IOW('N', 0xd8, struct nvme_vram_read)
#define NVME_VRAM_FLUSH _IO('N', 0xd9)
#endif
