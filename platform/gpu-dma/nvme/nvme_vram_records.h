/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MMLTK_NVME_VRAM_RECORDS_H
#define MMLTK_NVME_VRAM_RECORDS_H
#include "nvme_vram_uapi.h"
#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

#define VR_FIRST (2ULL * NVME_VRAM_BLOCK)
#define VR_MAGIC 0x33304b544c4d4dULL
enum vr_role { VR_INITIAL = 1, VR_RESERVED, VR_DESCRIPTOR, VR_COMMITTED };
struct vr_record {
 __u64 magic, sequence, next, role;
 __u8 media[32];
 struct nvme_vram_generation member;
 __u8 zero[NVME_VRAM_BLOCK - 96 - sizeof(struct nvme_vram_generation)];
 __u8 checksum[32];
};

static inline int vr_zero(const void *bytes, unsigned int n)
{
 const __u8 *p = (const __u8 *)bytes;
 while (n--)
  if (*p++)
   return 0;
 return 1;
}

static inline int vr_extent(const struct nvme_vram_generation *g, __u64 capacity)
{
 return g->offset >= 2 * VR_FIRST && g->offset <= capacity && g->bytes &&
        g->bytes <= capacity - g->offset && !((g->offset | g->bytes) % NVME_VRAM_BLOCK) &&
        g->generation && !vr_zero(g->object, 16) && !vr_zero(g->shard, 16);
}

static inline int vr_valid(const struct vr_record *r, const __u8 *media, __u64 size,
                           const __u8 *digest)
{
 if (r->magic != VR_MAGIC || !r->sequence || memcmp(media, r->media, 32) ||
     memcmp(digest, r->checksum, 32) || !vr_zero(r->zero, sizeof(r->zero)))
  return 0;
 if (r->role == VR_INITIAL)
  return r->sequence == 1 && r->next == VR_FIRST && vr_zero(&r->member, sizeof(r->member));
 return r->role >= VR_RESERVED && r->role <= VR_COMMITTED &&
        vr_extent(&r->member, size) && r->next == r->member.offset + r->member.bytes &&
        r->sequence >= 2 && (r->sequence % 2 == (r->role != VR_RESERVED)) &&
        vr_zero(r->member.digest, 32) == (r->role == VR_RESERVED);
}

static inline int vr_follows(const struct vr_record *a, const struct vr_record *b)
{
 if (a->sequence == b->sequence)
  return !memcmp(a, b, sizeof(*a));
 if (a->sequence > b->sequence || b->role == VR_DESCRIPTOR)
  return 0;
 if (b->role == VR_COMMITTED)
  return a->role == VR_RESERVED && b->sequence - a->sequence == 1 &&
         !memcmp(&a->member, &b->member, sizeof(a->member) - 32);
 return b->role == VR_RESERVED && b->sequence - a->sequence == (a->role == VR_RESERVED ? 2 : 1)
        && b->member.offset - VR_FIRST == a->next;
}
static inline const struct vr_record *vr_select(const struct vr_record *a, const struct vr_record *b)
{
 if ((a && a->role == VR_DESCRIPTOR) || (b && b->role == VR_DESCRIPTOR))
  return 0;
 if (!a || !b)
  return a ? a : b;
 if (a->sequence > b->sequence)
  return vr_follows(b, a) ? a : 0;
 return vr_follows(a, b) ? b : 0;
}

static inline int vr_interval(const struct vr_record *reservation, __u64 cursor,
                              __u64 sequence, __u64 boundary)
{
 return reservation && reservation->role == VR_RESERVED &&
        reservation->member.offset - VR_FIRST == cursor &&
        reservation->sequence == sequence && reservation->next <= boundary;
}

static inline int vr_description(const struct vr_record *reservation, const struct vr_record *descriptor)
{
 return descriptor && descriptor->role == VR_DESCRIPTOR &&
        descriptor->sequence == reservation->sequence + 1 &&
        !memcmp(&reservation->member, &descriptor->member, sizeof(reservation->member) - 32);
}

/* Inputs are validated against the enrolled target before selection.
 * The only extra recoverable interval has never had a data writer. */
enum vr_recovery { VR_READ_ONLY, VR_CLEAN, VR_CHARGE };
static inline enum vr_recovery vr_tail(const struct vr_record *head,
                                       const struct vr_record *extra,
                                       int empty, int descriptor_empty, int next_empty)
{
 if (!head)
  return VR_READ_ONLY;
 if (empty)
  return VR_CLEAN;
 if (extra && extra->role == VR_RESERVED && vr_follows(head, extra) &&
     descriptor_empty && next_empty)
  return VR_CHARGE;
 return VR_READ_ONLY;
}

static inline unsigned int vr_repair_first(const struct vr_record *selected, const struct vr_record *pages)
{
 return selected == pages ? 1 : 0;
}
#endif
