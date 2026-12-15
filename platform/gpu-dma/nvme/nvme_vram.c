// SPDX-License-Identifier: GPL-2.0
/* The privileged helper admits only an empty, dedicated namespace partition.
 * It verifies the namespace serial, signatures and system-device exclusion on
 * the exact retained fd. Users receive only a generation-scoped misc device. */
#include <crypto/sha2.h>
#include <linux/blkdev.h>
#include <linux/blk-integrity.h>
#include <linux/capability.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/nvme.h>
#include <linux/nvme_ioctl.h>
#include <linux/pci.h>
#include <linux/scatterlist.h>
#include <linux/uuid.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/semaphore.h>
#include <linux/uaccess.h>
#include "nvme_vram_records.h"

extern int nvme_submit_sync_cmd(struct request_queue *, struct nvme_command *, void *, unsigned int);

#define BLOCK NVME_VRAM_BLOCK
static_assert(sizeof(struct vr_record) == BLOCK);
static_assert(sizeof(struct nvme_vram_target) == 128);
struct target {
 struct miscdevice node;
 struct list_head list;
 struct file *file;
 struct pci_dev *pci;
 struct block_device *disk;
 u32 nsid;
 u8 media[32];
 char name[64];
 struct nvme_vram_info info;
 struct mutex mutex;
 struct semaphore depth;
 bool writing, failed, read_only;
};
struct session {
 struct target *target;
 struct mutex mutex;
 struct nvme_vram_generation member;
 bool writer;
 struct pci_dev *gpu;
 struct dma_buf *dma;
 struct dma_buf_attachment *attach;
 struct sg_table *table;
 dma_addr_t base, prp_dma;
 u64 capacity;
 __le64 *prps;
};
static LIST_HEAD(targets);
static DEFINE_MUTEX(enrollment);

static bool valid_media(const struct target *t)
{
 struct block_device *b = t->disk;
 return !READ_ONCE(t->failed) && disk_live(b->bd_disk) && pci_device_is_present(t->pci) &&
        dma_get_mask(&t->pci->dev) == t->info.dma_mask &&
        b->bd_holder == t->file && b->bd_meta_info &&
        !strcasecmp(b->bd_meta_info->uuid, t->info.target.partuuid) &&
        bdev_nr_bytes(b) == t->info.target.bytes &&
        (get_start_sect(b) << SECTOR_SHIFT) == t->info.target.base;
}

static int transfer(struct target *t, u64 offset, void *bytes, size_t count, bool write)
{
 loff_t pos = offset;
 ssize_t result;

 if (offset > t->info.target.bytes || count > t->info.target.bytes - offset ||
     !valid_media(t))
  return -ENODEV;
 result = write ? kernel_write(t->file, bytes, count, &pos) :
                  kernel_read(t->file, bytes, count, &pos);
 return result == count ? 0 : result < 0 ? (int)result : -EIO;
}

static bool valid_record(struct target *t, const struct vr_record *r)
{
 u8 sum[SHA256_DIGEST_SIZE];

 sha256((const u8 *)r, offsetof(struct vr_record, checksum), sum);
 return vr_valid(r, t->media, t->info.target.bytes, sum);
}

static int write_record(struct target *t, u64 offset, struct vr_record *r)
{
 int ret;
 struct vr_record *check = kmalloc(BLOCK, GFP_KERNEL);

 if (!check)
  return -ENOMEM;
 sha256((u8 *)r, offsetof(struct vr_record, checksum), r->checksum);
 ret = transfer(t, offset, r, BLOCK, true);
 if (!ret)
  ret = vfs_fsync(t->file, 0);
 if (!ret)
  ret = transfer(t, offset, check, BLOCK, false);
 if (!ret && memcmp(r, check, BLOCK))
  ret = -EIO;
 if (ret)
  WRITE_ONCE(t->failed, true);
 kfree(check);
 return ret;
}

static int advance(struct target *t, struct vr_record *r)
{
 int result = write_record(t, 0, r);

 if (!result)
  result = write_record(t, BLOCK, r);
 if (!result) {
  t->info.sequence = r->sequence;
  t->info.next = r->next;
 } else {
  WRITE_ONCE(t->failed, true);
 }
 return result;
}

/* Walk immutable reservation boundaries. A descriptor inside a payload
 * can never be a candidate. Only enrollment and PIN walk this history. */
static int history(struct target *t, const struct vr_record *head,
                   const struct nvme_vram_generation *pin, struct vr_record *page)
{
 u64 cursor = VR_FIRST, sequence = 2;
 int ret;

 while (cursor < t->info.next) {
  struct vr_record *descriptor = page + 1;
  bool described;

  ret = transfer(t, cursor, page, VR_FIRST, false);
  if (ret)
   return ret;
  if (!valid_record(t, page) || !vr_interval(page, cursor, sequence, t->info.next))
   return -EUCLEAN;
  described = valid_record(t, descriptor) && vr_description(page, descriptor);
  if (!described && !vr_zero(descriptor, BLOCK))
   t->read_only = true;
  if (head && page->next == t->info.next) {
   if (!vr_follows(page, head))
    return -EUCLEAN;
   if (head->role == VR_COMMITTED &&
       (!described || memcmp(&head->member, &descriptor->member, sizeof(head->member))))
    return -EUCLEAN;
   if (head->role == VR_RESERVED && described)
    t->read_only = true;
  }
  if (pin && pin->offset == page->member.offset)
   return sequence < t->info.sequence && described &&
          !memcmp(pin, &descriptor->member, sizeof(*pin)) ? 0 : -ESTALE;
  cursor = page->next;
  sequence += 2;
 }
 return pin ? -ESTALE : 0;
}

static int restore_heads(struct target *t, struct vr_record *pages, const struct vr_record *head)
{
 struct vr_record *extra = pages + 2, *scratch = pages + 3;
 unsigned int first = vr_repair_first(head, pages);
 bool empty = head->next == t->info.target.bytes, descriptor_empty = false, next_empty = false;
 enum vr_recovery decision;
 int ret;

 if (t->read_only)
  return 0;
 if (!empty) {
  ret = transfer(t, head->next, extra, BLOCK, false);
  if (ret)
   return ret;
  empty = vr_zero(extra, BLOCK);
  if (!empty && valid_record(t, extra) && extra->role == VR_RESERVED && vr_follows(head, extra)) {
   ret = transfer(t, head->next + BLOCK, scratch, BLOCK, false);
   if (ret)
    return ret;
   descriptor_empty = vr_zero(scratch, BLOCK);
   next_empty = extra->next == t->info.target.bytes;
   if (!next_empty) {
    ret = transfer(t, extra->next, scratch, BLOCK, false);
    if (ret)
     return ret;
    next_empty = vr_zero(scratch, BLOCK);
   }
  }
 }
 decision = vr_tail(head, descriptor_empty ? extra : NULL, empty, descriptor_empty, next_empty);
 if (decision == VR_READ_ONLY) {
  t->read_only = true;
  return 0;
 }
 if (decision == VR_CLEAN) {
  if (!memcmp(pages, pages + 1, BLOCK))
   return 0;
  return write_record(t, first * BLOCK, (struct vr_record *)head);
 }
 ret = write_record(t, first * BLOCK, extra);
 if (!ret)
  ret = write_record(t, (first ^ 1) * BLOCK, extra);
 if (!ret) {
  t->info.next = extra->next;
  t->info.sequence = extra->sequence;
 }
 return ret;
}

static int recover(struct target *t, bool initialize)
{
 struct vr_record *pages = kcalloc(4, BLOCK, GFP_KERNEL);
 const struct vr_record *head;
 int result = -ENOMEM;

 if (!pages)
  return result;
 result = transfer(t, 0, pages, VR_FIRST, false);
 if (result)
  goto out;
 result = -EUCLEAN;
 if (initialize) {
  if (!vr_zero(pages, VR_FIRST))
   goto out;
  pages->magic = VR_MAGIC;
  pages->sequence = 1;
  pages->role = VR_INITIAL;
  pages->next = VR_FIRST;
  memcpy(pages->media, t->media, sizeof(t->media));
  result = advance(t, pages);
  goto out;
 }
 head = vr_select(valid_record(t, pages) ? pages : NULL,
                  valid_record(t, pages + 1) ? pages + 1 : NULL);
 if (!head)
  goto out;
 t->info.sequence = head->sequence;
 t->info.next = head->next;
 result = history(t, head, NULL, pages + 2);
 if (!result)
  result = restore_heads(t, pages, head);
out:
 kfree(pages);
 return result;
}

static int generation(struct session *s, unsigned int op, void __user *arg)
{
 struct target *t = s->target;
 struct nvme_vram_generation g;
 struct vr_record *r;
 u64 bytes = t->info.target.bytes;
 int result = -EINVAL;

 if (copy_from_user(&g, arg, sizeof(g)))
  return -EFAULT;
 if (!vr_extent(&g, bytes) || (op == NVME_VRAM_BEGIN) != vr_zero(g.digest, 32))
  return -ERANGE;
 r = kcalloc(op == NVME_VRAM_PIN ? 2 : 1, BLOCK, GFP_KERNEL);
 if (!r)
  return -ENOMEM;
 mutex_lock(&t->mutex);
 if (!valid_media(t)) {
  result = -ENODEV;
  goto out;
 }
 if (op == NVME_VRAM_PIN && !s->writer && !s->member.bytes) {
  result = history(t, NULL, &g, r);
  if (!result)
   s->member = g;
  goto out;
 }
 if (!s->writer || t->read_only)
  goto out;
 r->magic = VR_MAGIC;
 memcpy(r->media, t->media, sizeof(t->media));
 r->member = g;
 r->next = g.offset + g.bytes;
 if (op == NVME_VRAM_BEGIN && !s->member.bytes && g.offset - VR_FIRST == t->info.next) {
  if (t->info.sequence > U64_MAX - 4)
   goto out;
  r->role = VR_RESERVED;
  r->sequence = (t->info.sequence | 1ULL) + 1;
  result = write_record(t, t->info.next, r);
  if (!result)
   result = advance(t, r);
  if (!result)
   s->member = g;
 } else if (op == NVME_VRAM_COMMIT &&
            !memcmp(&s->member, &g, offsetof(struct nvme_vram_generation, digest))) {
  r->sequence = t->info.sequence + 1;
  r->role = VR_DESCRIPTOR;
  result = vfs_fsync(t->file, 0);
  if (!result)
   result = write_record(t, g.offset - BLOCK, r);
  r->role = VR_COMMITTED;
  if (!result)
   result = advance(t, r);
  if (!result) {
   s->member = g;
   t->writing = false;
   s->writer = false;
  }
 }
out:
 mutex_unlock(&t->mutex);
 kfree(r);
 return result;
}

static int control(struct session *s, void __user *arg, bool write)
{
 struct nvme_vram_control c;
 void *buffer;
 int result;

 if (copy_from_user(&c, arg, sizeof(c)))
  return -EFAULT;
 if ((write && !s->writer) || c.reserved || !c.bytes || c.bytes > NVME_VRAM_MAX ||
     c.offset > s->member.bytes || c.bytes > s->member.bytes - c.offset)
  return -ERANGE;
 buffer = kvmalloc(c.bytes, GFP_KERNEL);
 if (!buffer)
  return -ENOMEM;
 if (write && copy_from_user(buffer, u64_to_user_ptr(c.address), c.bytes)) {
  result = -EFAULT;
  goto out;
 }
 result = transfer(s->target, s->member.offset + c.offset, buffer, c.bytes, write);
 if (!write && !result && copy_to_user(u64_to_user_ptr(c.address), buffer, c.bytes))
  result = -EFAULT;
out:
 kvfree(buffer);
 return result;
}

static void unmap(struct session *s)
{
 struct device *dev = &s->target->pci->dev;

 if (s->prps)
  dma_free_coherent(dev, BLOCK, s->prps, s->prp_dma);
 if (!IS_ERR_OR_NULL(s->table))
  dma_buf_unmap_attachment_unlocked(s->attach, s->table, DMA_FROM_DEVICE);
 if (!IS_ERR_OR_NULL(s->attach))
  dma_buf_detach(s->dma, s->attach);
 if (!IS_ERR_OR_NULL(s->dma))
  dma_buf_put(s->dma);
 pci_dev_put(s->gpu);
 s->gpu = NULL;
 s->dma = NULL;
 s->attach = NULL;
 s->table = NULL;
 s->prps = NULL;
}

static int map_vram(struct session *s, void __user *arg)
{
 struct nvme_vram_mapping m;
 struct device *dev = &s->target->pci->dev;
 resource_size_t bar, length;

 if (copy_from_user(&m, arg, sizeof(m)))
  return -EFAULT;
 if (s->writer || !s->member.bytes || s->dma || !m.bytes || m.bytes > SZ_1G ||
     m.domain > U16_MAX || m.bus > U8_MAX || m.devfn > U8_MAX)
  return -EINVAL;
 s->gpu = pci_get_domain_bus_and_slot(m.domain, m.bus, m.devfn);
 if (!s->gpu || s->gpu->vendor != PCI_VENDOR_ID_NVIDIA)
  goto fail;
 s->dma = dma_buf_get(m.dmabuf);
 if (IS_ERR(s->dma) || s->dma->size < m.bytes || s->dma->size > SZ_1G)
  goto fail;
 s->attach = dma_buf_attach(s->dma, dev);
 if (IS_ERR(s->attach))
  goto fail;
 s->table = dma_buf_map_attachment_unlocked(s->attach, DMA_FROM_DEVICE);
 if (IS_ERR(s->table) || s->table->nents != 1 || sg_page(s->table->sgl) ||
     sg_dma_len(s->table->sgl) < m.bytes)
  goto fail;
 s->base = sg_dma_address(s->table->sgl);
 bar = pci_resource_start(s->gpu, 1);
 length = pci_resource_len(s->gpu, 1);
 if (!bar || s->base < bar || m.bytes > length || s->base - bar > length - m.bytes ||
     s->base > s->target->info.dma_mask || m.bytes - 1 > s->target->info.dma_mask - s->base ||
     !IS_ALIGNED(s->base, BLOCK))
  goto fail;
 s->prps = dma_alloc_coherent(dev, BLOCK, &s->prp_dma, GFP_KERNEL);
 if (!s->prps)
  goto fail;
 s->capacity = m.bytes;
 return 0;
fail:
 unmap(s);
 return -EOPNOTSUPP;
}

static int read_vram(struct session *s, void __user *arg)
{
 struct nvme_vram_read req;
 struct target *t = s->target;
 struct request_queue *q = bdev_get_queue(t->disk);
 unsigned int block_size = bdev_logical_block_size(t->disk);
 unsigned int maximum = min_t(unsigned int, 128 * 1024, queue_max_sectors(q) << 9);
 int result = 0;

 if (copy_from_user(&req, arg, sizeof(req)))
  return -EFAULT;
 if (!s->dma || req.reserved || !req.bytes || req.bytes > NVME_VRAM_MAX ||
     req.offset > s->member.bytes || req.bytes > s->member.bytes - req.offset ||
     req.destination > s->capacity || req.bytes > s->capacity - req.destination ||
     !IS_ALIGNED(req.bytes | req.destination | req.offset, BLOCK))
  return -ERANGE;
 maximum = round_down(maximum, BLOCK);
 if (!maximum)
  return -EOPNOTSUPP;
 if (down_interruptible(&t->depth))
  return -EINTR;
 while (req.bytes) {
  struct nvme_command cmd = {};
  u32 count = min(req.bytes, maximum);
  u64 disk = t->info.target.base + s->member.offset + req.offset;
  dma_addr_t dma = s->base + req.destination;
  unsigned int i;

  if (!valid_media(t) || !pci_device_is_present(s->gpu)) {
   result = -ENODEV;
   break;
  }
  if (fatal_signal_pending(current)) {
   result = -EINTR;
   break;
  }
  cmd.rw.opcode = nvme_cmd_read;
  cmd.rw.nsid = cpu_to_le32(t->nsid);
  cmd.rw.slba = cpu_to_le64(disk / block_size);
  cmd.rw.length = cpu_to_le16(count / block_size - 1);
  cmd.rw.dptr.prp1 = cpu_to_le64(dma);
  if (count == 2 * BLOCK)
   cmd.rw.dptr.prp2 = cpu_to_le64(dma + BLOCK);
  if (count > 2 * BLOCK) {
   for (i = 1; i < count / BLOCK; ++i)
    s->prps[i - 1] = cpu_to_le64(dma + (u64)i * BLOCK);
   dma_wmb();
   cmd.rw.dptr.prp2 = cpu_to_le64(s->prp_dma);
  }
  /* nvme-core owns timeout, abort and the original completion. The file
   * reference and the registration stay live until this call returns. */
  result = nvme_submit_sync_cmd(q, &cmd, NULL, 0);
  if (result) {
   if (result > 0)
    result = -EIO;
   break;
  }
  req.bytes -= count;
  req.offset += count;
  req.destination += count;
 }
 up(&t->depth);
 return result;
}

static long command(struct file *file, unsigned int operation, unsigned long address)
{
 struct session *s = file->private_data;
 struct target *t = s->target;
 void __user *arg = (void __user *)address;
 int ret;

 if (mutex_lock_interruptible(&s->mutex))
  return -EINTR;
 if (!valid_media(t)) {
  ret = -ENODEV;
  goto out;
 }
 switch (operation) {
 case NVME_VRAM_INFO:
  mutex_lock(&t->mutex);
  ret = copy_to_user(arg, &t->info, sizeof(t->info)) ? -EFAULT : 0;
  mutex_unlock(&t->mutex);
  break;
 case NVME_VRAM_BEGIN:
 case NVME_VRAM_COMMIT:
 case NVME_VRAM_PIN:
  ret = generation(s, operation, arg);
  break;
 case NVME_VRAM_WRITE:
 case NVME_VRAM_METADATA:
  ret = control(s, arg, operation == NVME_VRAM_WRITE);
  break;
 case NVME_VRAM_FLUSH:
  ret = s->writer ? vfs_fsync(t->file, 0) : -EPERM;
  break;
 case NVME_VRAM_MAP:
  ret = map_vram(s, arg);
  break;
 case NVME_VRAM_READ:
  ret = read_vram(s, arg);
  break;
 default:
  ret = -ENOTTY;
 }
out:
 mutex_unlock(&s->mutex);
 return ret;
}

static int open_target(struct inode *unused, struct file *file)
{
 struct target *t = container_of(file->private_data, struct target, node);
 struct session *s = kzalloc(sizeof(*s), GFP_KERNEL);

 if (!s)
  return -ENOMEM;
 s->target = t;
 mutex_init(&s->mutex);
 if (file->f_mode & FMODE_WRITE) {
  mutex_lock(&t->mutex);
  if (t->writing || t->read_only) {
   mutex_unlock(&t->mutex);
   kfree(s);
   return t->read_only ? -EROFS : -EBUSY;
  }
  t->writing = true;
  s->writer = true;
  mutex_unlock(&t->mutex);
 }
 file->private_data = s;
 return 0;
}

static int release_target(struct inode *unused, struct file *file)
{
 struct session *s = file->private_data;

 unmap(s);
 if (s->writer) {
  mutex_lock(&s->target->mutex);
  s->target->writing = false;
  mutex_unlock(&s->target->mutex);
 }
 kfree(s);
 return 0;
}

static const struct file_operations operations = {
 .owner = THIS_MODULE, .open = open_target, .release = release_target,
 .unlocked_ioctl = command,
};

static long enroll(struct file *unused, unsigned int operation, unsigned long argument)
{
 struct nvme_vram_target a;
 struct target *t;
 struct device *device;
 struct block_device *b;
 long nsid;
 int result = -EINVAL;

 if (operation != NVME_VRAM_ENROLL || !capable(CAP_SYS_RAWIO))
  return -EPERM;
 if (copy_from_user(&a, (void __user *)argument, sizeof(a)))
  return -EFAULT;
 if (a.abi != NVME_VRAM_ABI || !a.base || a.bytes < 5 * BLOCK || a.initialize > 1 || a.reserved || vr_zero(a.enrollment, 16) ||
     a.base > S64_MAX - a.bytes || a.bytes > S64_MAX || !IS_ALIGNED(a.base | a.bytes, BLOCK) ||
     !a.serial[0] || a.serial[sizeof(a.serial)-1] || strnlen(a.partuuid, sizeof(a.partuuid)) != UUID_STRING_LEN)
  return -EINVAL;
 t = kzalloc(sizeof(*t), GFP_KERNEL);
 if (!t)
  return -ENOMEM;
 t->file = fget(a.partition);
 if (!t->file || !S_ISBLK(file_inode(t->file)->i_mode) || t->file->private_data != t->file ||
     !(t->file->f_mode & FMODE_WRITE) || !(t->file->f_mode & FMODE_READ) ||
     !t->file->f_op->unlocked_ioctl)
  goto fail;
 t->disk = b = file_bdev(t->file);
 if (!bdev_is_partition(b) || bdev_read_only(b) || bdev_get_integrity(b) ||
     (bdev_logical_block_size(b) != 512 && bdev_logical_block_size(b) != 4096))
  goto fail;
 device = disk_to_dev(b->bd_disk);
 while (device && !dev_is_pci(device))
  device = device->parent;
 if (!device || strcmp(dev_driver_string(device), "nvme"))
  goto fail;
 t->pci = pci_dev_get(to_pci_dev(device));
 t->info.target = a;
 t->info.target.partition = -1;
 t->info.target.initialize = 0;
 t->info.dma_mask = dma_get_mask(device);
 if (!t->info.dma_mask || a.domain != pci_domain_nr(t->pci->bus) ||
     a.bus != t->pci->bus->number || a.devfn != t->pci->devfn)
  goto fail;
 sha256((const u8 *)&t->info.target, sizeof(a), t->media);
 if (!valid_media(t))
  goto fail;
 nsid = t->file->f_op->unlocked_ioctl(t->file, NVME_IOCTL_ID, 0);
 if (nsid <= 0 || nsid > U32_MAX || nsid != a.nsid)
  goto fail;
 t->nsid = nsid;
 mutex_init(&t->mutex);
 sema_init(&t->depth, NVME_VRAM_DEPTH);
 snprintf(t->name, sizeof(t->name), "mmltk-nvme-%s", a.partuuid);
 t->node = (struct miscdevice){ .name = t->name, .minor = MISC_DYNAMIC_MINOR,
                                .mode = 0600, .fops = &operations };
 result = recover(t, a.initialize);
 if (result)
  goto fail;
 mutex_lock(&enrollment);
 result = misc_register(&t->node);
 if (!result)
  list_add_tail(&t->list, &targets);
 mutex_unlock(&enrollment);
 if (!result)
  return 0;
fail:
 pci_dev_put(t->pci);
 if (t->file)
  fput(t->file);
 kfree(t);
 return result;
}

static const struct file_operations admin_ops = { .owner = THIS_MODULE, .unlocked_ioctl = enroll };
static struct miscdevice admin = { .name = "mmltk-nvme-admit", .minor = MISC_DYNAMIC_MINOR,
                                   .mode = 0600, .fops = &admin_ops };
static int __init start(void) { return misc_register(&admin); }
static void __exit finish(void)
{
 struct target *t, *next;

 misc_deregister(&admin);
 list_for_each_entry_safe(t, next, &targets, list) {
  misc_deregister(&t->node);
  list_del(&t->list);
  pci_dev_put(t->pci);
  fput(t->file);
  kfree(t);
 }
}
module_init(start);
module_exit(finish);
MODULE_LICENSE("GPL");
MODULE_VERSION("3");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Bounded immutable partition-relative tensor DMA");
