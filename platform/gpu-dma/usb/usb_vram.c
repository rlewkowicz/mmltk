// SPDX-License-Identifier: GPL-2.0
/* One supervised open file owns one already released 4K X streaming interface.
 * No probe-time binding, usbfs reset, user payload pointer or DMA address ABI. */
#include <linux/dma-buf.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/poll.h>
#include <linux/scatterlist.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/usb/video.h>
#include <linux/uaccess.h>
#include "usb_vram_uapi.h"

struct capture {
    struct mutex lock;
    struct usb_device *device;
    struct usb_interface *interface;
    struct usb_vram_binding binding;
    struct pci_dev *gpu;
    struct dma_buf *buffer;
    struct dma_buf_attachment *attachment;
    struct sg_table *mapping;
    struct urb *requests[USB_VRAM_DEPTH];
    struct usb_vram_result result;
    wait_queue_head_t ready;
    atomic_t pending;
    u64 next;
    bool queued, disconnected, bound;
};

static struct usb_driver producer;
static void drain(struct capture *c)
{
    unsigned int i;

    for (i = 0; i < USB_VRAM_DEPTH; ++i)
        usb_kill_urb(c->requests[i]);
    c->queued = false;
    if (c->mapping)
        dma_buf_unmap_attachment_unlocked(c->attachment, c->mapping, DMA_FROM_DEVICE);
    if (c->attachment)
        dma_buf_detach(c->buffer, c->attachment);
    if (c->buffer)
        dma_buf_put(c->buffer);
    c->mapping = NULL;
    c->attachment = NULL;
    c->buffer = NULL;
}

static void disconnected(struct usb_interface *interface)
{
    struct capture *c = usb_get_intfdata(interface);

    if (!c)
        return;
    mutex_lock(&c->lock);
    usb_set_intfdata(interface, NULL);
    c->disconnected = true;
    drain(c);
    wake_up_all(&c->ready);
    mutex_unlock(&c->lock);
}

static bool reviewed_uvc(struct usb_device *device)
{
    struct usb_interface *control = usb_ifnum_to_if(device, 0);
    const u8 *d;
    int left;

    if (!control || control->cur_altsetting->desc.bInterfaceClass != USB_CLASS_VIDEO ||
        control->cur_altsetting->desc.bInterfaceSubClass != UVC_SC_VIDEOCONTROL)
        return false;
    d = control->cur_altsetting->extra;
    left = control->cur_altsetting->extralen;
    while (left >= 3 && d[0] >= 3 && d[0] <= left) {
        if (d[1] == USB_DT_CS_INTERFACE && d[2] == UVC_VC_HEADER)
            return d[0] >= 13 && get_unaligned_le16(d + 3) == 0x0100 &&
                   d[11] == 1 && d[12] == 1;
        left -= d[0];
        d += d[0];
    }
    return false;
}

static int select_camera(struct usb_device *device, void *opaque)
{
    struct capture *c = opaque;
    struct usb_interface *stream;
    struct usb_host_interface *alt;
    struct device *host = device->bus->sysdev;
    int result = -ENODEV;
    unsigned int i;

    if (device->bus->busnum != c->binding.bus || device->devnum != c->binding.device)
        return 0;
    if (le16_to_cpu(device->descriptor.idVendor) != 0x0fd9 ||
        le16_to_cpu(device->descriptor.idProduct) != 0x009b ||
        !dev_is_pci(host) || to_pci_dev(host)->vendor != PCI_VENDOR_ID_INTEL ||
        to_pci_dev(host)->device != 0x7ae0 ||
        strcmp(dev_driver_string(device->bus->controller), "xhci_hcd"))
        return -ENODEV;
    usb_lock_device(device);
    if (device->state != USB_STATE_CONFIGURED || !reviewed_uvc(device))
        goto out;
    stream = usb_ifnum_to_if(device, 1);
    if (!stream)
        goto out;
    alt = stream->cur_altsetting;
    if (alt->desc.bAlternateSetting || alt->desc.bInterfaceClass != USB_CLASS_VIDEO ||
        alt->desc.bInterfaceSubClass != UVC_SC_VIDEOSTREAMING)
        goto out;
    for (i = 0; i < alt->desc.bNumEndpoints; ++i) {
        const struct usb_endpoint_descriptor *ep = &alt->endpoint[i].desc;
        if (!usb_endpoint_is_bulk_in(ep) || !usb_endpoint_maxp(ep) ||
            USB_VRAM_CHUNK % usb_endpoint_maxp(ep))
            continue;
        if (c->binding.endpoint)
            goto out;
        c->binding.endpoint = ep->bEndpointAddress;
    }
    if (!c->binding.endpoint)
        goto out;
    result = usb_driver_claim_interface(&producer, stream, c);
    if (!result) {
        c->device = usb_get_dev(device);
        c->interface = usb_get_intf(stream);
        result = 1;
    }
out:
    usb_unlock_device(device);
    return result;
}

static int bind_camera(struct capture *c, void __user *arg)
{
    struct pci_dev *gpu = NULL;
    int result;

    if (!uid_eq(current_euid(), GLOBAL_ROOT_UID) || c->bound)
        return -EPERM;
    if (copy_from_user(&c->binding, arg, sizeof(c->binding)))
        return -EFAULT;
    if (c->binding.abi != USB_VRAM_ABI || c->binding.control ||
        c->binding.stream != 1 || c->binding.endpoint || c->binding.reserved ||
        !memchr(c->binding.gpu_pci, 0, sizeof(c->binding.gpu_pci)))
        return -EINVAL;
    for_each_pci_dev(gpu)
        if (gpu->vendor == PCI_VENDOR_ID_NVIDIA && !strcmp(pci_name(gpu), c->binding.gpu_pci))
            break;
    if (!gpu)
        return -ENODEV;
    c->gpu = gpu;
    c->bound = true;
    result = usb_for_each_dev(c, select_camera);
    if (result != 1)
        return result ?: -ENODEV;
    return copy_to_user(arg, &c->binding, sizeof(c->binding)) ? -EFAULT : 0;
}

static int configure(struct capture *c, struct usb_vram_mode *mode)
{
    struct usb_device *dev = c->device;
    u8 *ctrl = kzalloc(26, GFP_KERNEL);
    unsigned int selector;
    int result = -ENOMEM;

    if (!ctrl)
        return result;
    /* The reviewed device advertises UVC 1.00. Do not require GET_LEN. */
    ctrl[0] = 1;
    ctrl[2] = mode->format;
    ctrl[3] = mode->frame;
    put_unaligned_le32(mode->interval, ctrl + 4);
    for (selector = UVC_VS_PROBE_CONTROL; selector <= UVC_VS_COMMIT_CONTROL; ++selector) {
        result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), UVC_SET_CUR, 0x21,
                                 selector << 8, 1, ctrl, 26, 1500);
        if (result != 26)
            goto out;
        result = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), UVC_GET_CUR, 0xa1,
                                 selector << 8, 1, ctrl, 26, 1500);
        if (result != 26)
            goto out;
        if (ctrl[2] != mode->format || ctrl[3] != mode->frame ||
            get_unaligned_le32(ctrl + 4) != mode->interval ||
            get_unaligned_le32(ctrl + 18) != mode->frame_bytes ||
            get_unaligned_le32(ctrl + 22) < 2 ||
            (selector == UVC_VS_COMMIT_CONTROL && get_unaligned_le32(ctrl + 22) != mode->payload_bytes)) {
            result = -EPROTO;
            goto out;
        }
        mode->payload_bytes = get_unaligned_le32(ctrl + 22);
    }
out:
    kfree(ctrl);
    return result == 26 ? 0 : result < 0 ? result : -EPROTO;
}

static int start(struct capture *c, void __user *arg)
{
    const size_t bytes = USB_VRAM_SLOT_BYTES * USB_VRAM_SLOTS;
    resource_size_t start = pci_resource_start(c->gpu, 1);
    resource_size_t length = pci_resource_len(c->gpu, 1);
    struct usb_vram_mode mode;
    struct scatterlist *sg;
    int result;

    if (c->buffer)
        return -EBUSY;
    if (copy_from_user(&mode, arg, sizeof(mode)))
        return -EFAULT;
    if (mode.endpoint != c->binding.endpoint || !mode.interval || !mode.format ||
        !mode.frame || !mode.frame_bytes || mode.frame_bytes > USB_VRAM_SLOT_BYTES ||
        mode.payload_bytes || mode.reserved)
        return -EINVAL;
    c->buffer = dma_buf_get(mode.dmabuf_fd);
    if (IS_ERR(c->buffer)) {
        result = PTR_ERR(c->buffer);
        c->buffer = NULL;
        return result;
    }
    result = -ERANGE;
    if (c->buffer->size < bytes || !start || length < bytes)
        goto fail;
    c->attachment = dma_buf_attach(c->buffer, c->device->bus->sysdev);
    if (IS_ERR(c->attachment)) {
        result = PTR_ERR(c->attachment);
        c->attachment = NULL;
        goto fail;
    }
    c->mapping = dma_buf_map_attachment_unlocked(c->attachment, DMA_FROM_DEVICE);
    if (IS_ERR(c->mapping)) {
        result = PTR_ERR(c->mapping);
        c->mapping = NULL;
        goto fail;
    }
    sg = c->mapping->sgl;
    if (c->mapping->nents != 1 || sg_page(sg) || sg_dma_len(sg) < bytes ||
        sg_dma_address(sg) < start || sg_dma_address(sg) - start > length - bytes ||
        !IS_ALIGNED(sg_dma_address(sg), USB_VRAM_CHUNK))
        goto fail;
    result = configure(c, &mode);
    if (!result && copy_to_user(arg, &mode, sizeof(mode)))
        result = -EFAULT;
    if (!result)
        return 0;
fail:
    drain(c);
    return result;
}

static void completed(struct urb *urb)
{
    struct capture *c = urb->context;
    unsigned int i = (urb->transfer_dma - sg_dma_address(c->mapping->sgl) -
                      c->result.batch.offset) / USB_VRAM_CHUNK;

    if (c->result.batch.flags & USB_VRAM_OBSERVE)
        c->result.ingress_ns[i] = ktime_get_ns();
    c->result.actual[i] = urb->actual_length;
    c->result.status[i] = urb->status;
    if (atomic_dec_and_test(&c->pending))
        wake_up_interruptible(&c->ready);
}

static int submit(struct capture *c, void __user *arg)
{
    struct usb_vram_batch batch;
    unsigned int i;
    int result;

    if (!c->mapping || c->queued)
        return -EBUSY;
    if (copy_from_user(&batch, arg, sizeof(batch)))
        return -EFAULT;
    if ((batch.flags & ~USB_VRAM_OBSERVE) || batch.reserved)
        return -EINVAL;
    if (!batch.count || batch.count > USB_VRAM_DEPTH ||
        batch.sequence > U64_MAX - batch.count ||
        batch.sequence != c->next || !IS_ALIGNED(batch.offset, USB_VRAM_CHUNK) ||
        batch.offset >= USB_VRAM_SLOT_BYTES * USB_VRAM_SLOTS ||
        batch.count * USB_VRAM_CHUNK > USB_VRAM_SLOT_BYTES - batch.offset % USB_VRAM_SLOT_BYTES)
        return -ERANGE;
    memset(&c->result, 0, sizeof(c->result));
    c->result.batch = batch;
    c->queued = true;
    atomic_set(&c->pending, batch.count);
    for (i = 0; i < batch.count; ++i) {
        struct urb *urb = c->requests[i];
        usb_fill_bulk_urb(urb, c->device, usb_rcvbulkpipe(c->device, c->binding.endpoint),
                          NULL, USB_VRAM_CHUNK, completed, c);
        urb->transfer_dma = sg_dma_address(c->mapping->sgl) + batch.offset + i * USB_VRAM_CHUNK;
        urb->transfer_flags = URB_NO_TRANSFER_DMA_MAP;
        result = usb_submit_urb(urb, GFP_KERNEL);
        if (result) {
            drain(c);
            return result;
        }
    }
    c->next += batch.count;
    return 0;
}

static long control(struct file *file, unsigned int command, unsigned long argument)
{
    struct capture *c = file->private_data;
    void __user *arg = (void __user *)argument;
    long result;

    if (mutex_lock_interruptible(&c->lock))
        return -ERESTARTSYS;
    if (command == USB_VRAM_BIND)
        result = bind_camera(c, arg);
    else if (command == USB_VRAM_STOP) {
        drain(c);
        result = 0;
    } else if (!c->interface || c->disconnected)
        result = -ENODEV;
    else if (command == USB_VRAM_START)
        result = start(c, arg);
    else if (command == USB_VRAM_QUEUE)
        result = submit(c, arg);
    else if (command == USB_VRAM_REAP) {
        if (!c->queued || atomic_read_acquire(&c->pending))
            result = -EAGAIN;
        else {
            result = copy_to_user(arg, &c->result, sizeof(c->result)) ? -EFAULT : 0;
            if (!result)
                c->queued = false;
        }
    } else
        result = -ENOTTY;
    mutex_unlock(&c->lock);
    return result;
}

static __poll_t ready(struct file *file, poll_table *wait)
{
    struct capture *c = file->private_data;
    poll_wait(file, &c->ready, wait);
    if (READ_ONCE(c->disconnected))
        return EPOLLHUP;
    return READ_ONCE(c->queued) && !atomic_read_acquire(&c->pending) ? EPOLLIN : 0;
}

static int open_stream(struct inode *inode, struct file *file)
{
    struct capture *c;
    unsigned int i;
    if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
        return -EPERM;
    c = kzalloc(sizeof(*c), GFP_KERNEL);
    if (!c)
        return -ENOMEM;
    mutex_init(&c->lock);
    init_waitqueue_head(&c->ready);
    for (i = 0; i < USB_VRAM_DEPTH; ++i) {
        c->requests[i] = usb_alloc_urb(0, GFP_KERNEL);
        if (!c->requests[i]) {
            while (i)
                usb_free_urb(c->requests[--i]);
            kfree(c);
            return -ENOMEM;
        }
    }
    file->private_data = c;
    return 0;
}

static int release_stream(struct inode *inode, struct file *file)
{
    struct capture *c = file->private_data;
    unsigned int i;

    if (c->device) {
        usb_lock_device(c->device);
        if (usb_get_intfdata(c->interface) == c)
            usb_driver_release_interface(&producer, c->interface);
        usb_unlock_device(c->device);
        usb_put_intf(c->interface);
        usb_put_dev(c->device);
    }
    drain(c);
    for (i = 0; i < USB_VRAM_DEPTH; ++i)
        usb_free_urb(c->requests[i]);
    pci_dev_put(c->gpu);
    kfree(c);
    return 0;
}

static int no_automatic_binding(struct usb_interface *intf, const struct usb_device_id *id)
{
    return -ENODEV;
}

static const struct file_operations operations = {
    .owner = THIS_MODULE, .open = open_stream, .release = release_stream,
    .unlocked_ioctl = control, .compat_ioctl = control, .poll = ready,
};
static struct miscdevice endpoint = {
    .minor = MISC_DYNAMIC_MINOR, .name = "mmltk-usb-vram", .mode = 0600,
    .fops = &operations,
};
static struct usb_driver producer = {
    .name = "mmltk_usb_vram", .probe = no_automatic_binding, .disconnect = disconnected,
};
static int __init producer_init(void)
{
    int result = usb_register(&producer);
    if (!result) {
        result = misc_register(&endpoint);
        if (result)
            usb_deregister(&producer);
    }
    return result;
}
static void __exit producer_exit(void)
{
    misc_deregister(&endpoint);
    usb_deregister(&producer);
}
module_init(producer_init);
module_exit(producer_exit);
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_VERSION("2");
MODULE_DESCRIPTION("Supervised Elgato 4K X xHCI bulk-IN to registered GPU memory");
