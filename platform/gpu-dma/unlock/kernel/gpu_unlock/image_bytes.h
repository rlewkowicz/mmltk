/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPU_UNLOCK_IMAGE_BYTES_H
#define GPU_UNLOCK_IMAGE_BYTES_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#endif
/* The two image formats store unaligned little-endian integers. */
static inline u16 r16(const u8* p) { return (u16)p[0] | ((u16)p[1] << 8); }
static inline u32 r32(const u8* p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
#endif
