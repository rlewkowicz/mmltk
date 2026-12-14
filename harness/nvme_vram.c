// SPDX-License-Identifier: GPL-2.0
/* One 4 KiB NVMe READ into mapped 3090 Ti VRAM. No storage-driver takeover.
 * The existing nvme-core owns queues, command IDs, completion and recovery.
 * Stock 7.3.6 preserves caller PRPs for passthrough requests with no bio/data.
 * This is a read-only hardware probe, not a filesystem or production GDS API.
 */
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/capability.h>
#include <linux/blkdev.h>
#include <linux/blk-integrity.h>
#include <linux/nvme.h>
#include <linux/nvme_ioctl.h>
#include <linux/pci.h>
#include <linux/dma-buf.h>
#include <linux/scatterlist.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include "nvme_vram_uapi.h"

/* GPL-exported nvme-core helper; signature checked against pinned stock source.
 * No private nvme_ns/nvme_ctrl layouts are embedded in this module.
 */
extern int nvme_submit_sync_cmd(struct request_queue *q, struct nvme_command *cmd,
                                void *buffer, unsigned int bufflen);
static DEFINE_MUTEX(probe_lock);

static long read_vram(struct file *unused, unsigned int operation, unsigned long argument)
{
    struct nvme_vram_read req;
    struct file *block_file = NULL;
    struct block_device *bdev;
    struct device *parent;
    struct pci_dev *nvme = NULL, *gpu = NULL;
    struct dma_buf *buffer = NULL;
    struct dma_buf_attachment *attach = NULL;
    struct sg_table *table = NULL;
    struct nvme_command command = {};
    resource_size_t bar, bar_size;
    dma_addr_t base;
    unsigned int block_size;
    long nsid;
    int result;

    if (operation != NVME_VRAM_READ)
        return -ENOTTY;
    if (!capable(CAP_SYS_RAWIO))
        return -EPERM;
    if (copy_from_user(&req, (void __user *)argument, sizeof(req)))
        return -EFAULT;
    if (req.abi != NVME_VRAM_ABI || req.reserved ||
        !IS_ALIGNED(req.disk_offset, NVME_VRAM_BYTES) ||
        !IS_ALIGNED(req.buffer_offset, NVME_VRAM_BYTES))
        return -EINVAL;
    req.dma_address = 0;
    req.nvme_status = -ECANCELED;
    req.namespace_id = 0;
    if (mutex_lock_interruptible(&probe_lock))
        return -ERESTARTSYS;
    result = -EBADF;
    block_file = fget(req.block_fd);
    if (!block_file)
        goto out;
    /* Reject regular files, partitions and writable handles. Never derive raw
     * file extents: Btrfs logical-to-physical mapping is a separate work item.
     */
    result = -EINVAL;
    if (!S_ISBLK(file_inode(block_file)->i_mode) ||
        !(block_file->f_mode & FMODE_READ) || (block_file->f_mode & FMODE_WRITE) ||
        !(block_file->f_flags & O_DIRECT))
        goto out;
    bdev = file_bdev(block_file);
    if (bdev != bdev->bd_disk->part0 || bdev_get_integrity(bdev))
        goto out;
    block_size = bdev_logical_block_size(bdev);
    if ((block_size != 512 && block_size != 4096) ||
        bdev_nr_bytes(bdev) < NVME_VRAM_BYTES ||
        req.disk_offset > bdev_nr_bytes(bdev) - NVME_VRAM_BYTES)
        goto out;
    parent = disk_to_dev(bdev->bd_disk);
    while (parent && !dev_is_pci(parent))
        parent = parent->parent;
    result = -ENODEV;
    if (!parent)
        goto out;
    nvme = pci_dev_get(to_pci_dev(parent));
    /* Only the four reviewed Samsung 980 PRO controllers on this workstation. */
    if (nvme->vendor != 0x144d || nvme->device != 0xa80a ||
        strcmp(dev_driver_string(&nvme->dev), "nvme") ||
        !block_file->f_op->unlocked_ioctl)
        goto out;
    /* The block driver's own read-only namespace query is the authority. The
     * caller supplies neither a namespace ID nor an arbitrary NVMe command.
     */
    nsid = block_file->f_op->unlocked_ioctl(block_file, NVME_IOCTL_ID, 0);
    if (nsid <= 0 || nsid > UINT_MAX)
        goto out;
    req.namespace_id = nsid;
    gpu = pci_get_domain_bus_and_slot(0, 1, PCI_DEVFN(0, 0));
    if (!gpu || gpu->vendor != 0x10de || gpu->device != 0x2203)
        goto out;
    bar = pci_resource_start(gpu, 1);
    bar_size = pci_resource_len(gpu, 1);
    buffer = dma_buf_get(req.dmabuf_fd);
    if (IS_ERR(buffer)) { result = PTR_ERR(buffer); buffer = NULL; goto out; }
    result = -ERANGE;
    if (buffer->size < NVME_VRAM_BYTES ||
        req.buffer_offset > buffer->size - NVME_VRAM_BYTES)
        goto out;
    attach = dma_buf_attach(buffer, &nvme->dev);
    if (IS_ERR(attach)) { result = PTR_ERR(attach); attach = NULL; goto out; }
    table = dma_buf_map_attachment_unlocked(attach, DMA_FROM_DEVICE);
    if (IS_ERR(table)) { result = PTR_ERR(table); table = NULL; goto out; }
    result = -EOPNOTSUPP;
    if (table->nents != 1 || sg_page(table->sgl) ||
        sg_dma_len(table->sgl) < buffer->size)
        goto out;
    base = sg_dma_address(table->sgl);
    /* Initial proof requires identity DMA mapping into the selected GPU BAR1.
     * Reject host pages, bounce buffers and any unverified translated address.
     */
    result = -ERANGE;
    if (base < bar || buffer->size > bar_size ||
        base - bar > bar_size - buffer->size || !IS_ALIGNED(base, NVME_VRAM_BYTES))
        goto out;
    req.dma_address = base + req.buffer_offset;
    command.rw.opcode = nvme_cmd_read;
    command.rw.nsid = cpu_to_le32(req.namespace_id);
    command.rw.slba = cpu_to_le64(req.disk_offset / block_size);
    command.rw.length = cpu_to_le16(NVME_VRAM_BYTES / block_size - 1);
    command.rw.dptr.prp1 = cpu_to_le64(req.dma_address);
    /* Exactly one controller page, so no PRP2/list and no metadata buffer.
     * NULL/0 means the PCI driver leaves this pre-mapped PRP intact. The command
     * completes synchronously before the DMA-BUF mapping is released below.
     */
    req.nvme_status = nvme_submit_sync_cmd(bdev_get_queue(bdev), &command, NULL, 0);
    result = req.nvme_status > 0 ? -EIO : req.nvme_status;
out:
    if (table) dma_buf_unmap_attachment_unlocked(attach, table, DMA_FROM_DEVICE);
    if (attach) dma_buf_detach(buffer, attach);
    if (buffer) dma_buf_put(buffer);
    if (gpu) pci_dev_put(gpu);
    if (nvme) pci_dev_put(nvme);
    if (block_file) fput(block_file);
    mutex_unlock(&probe_lock);
    if (copy_to_user((void __user *)argument, &req, sizeof(req)))
        return -EFAULT;
    return result;
}

static const struct file_operations probe_fops = {
    .owner = THIS_MODULE, .unlocked_ioctl = read_vram, .compat_ioctl = read_vram,
};
static struct miscdevice probe_device = {
    .minor = MISC_DYNAMIC_MINOR, .name = "nvme-vram-test", .fops = &probe_fops, .mode = 0600,
};
static int __init probe_init(void) { return misc_register(&probe_device); }
static void __exit probe_exit(void) { misc_deregister(&probe_device); }
module_init(probe_init);
module_exit(probe_exit);
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Bounded read-only NVMe-to-3090-VRAM hardware probe; no disk detach");
