/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef OPTIMIZE_URING_DMABUF_ABI_H
#define OPTIMIZE_URING_DMABUF_ABI_H
#include <cstddef>
#include <cstdint>
/* Wire layouts from Linux v7.4-rc6 include/uapi/linux/io_uring.h. Separate names
 * let this small probe use prebuilt liburing 2.13 without replacing system UAPI.
 */
struct OptimizeRegbufDesc {
    uint32_t type, flags;
    uint64_t size, uaddr;
    int32_t dmabuf_fd, target_fd;
    uint64_t reserved[6];
};
struct OptimizeRsrcUpdate {
    uint32_t offset, flags;
    uint64_t data, tags;
    uint32_t nr, reserved;
};
constexpr uint32_t OPTIMIZE_REGBUF_DMABUF = 2;
constexpr uint32_t OPTIMIZE_UPDATE_EXTENDED = 1U << 1;
static_assert(sizeof(OptimizeRegbufDesc) == 80);
static_assert(offsetof(OptimizeRegbufDesc, dmabuf_fd) == 24);
static_assert(sizeof(OptimizeRsrcUpdate) == 32);
static_assert(offsetof(OptimizeRsrcUpdate, nr) == 24);
#endif
