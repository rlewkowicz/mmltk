// SPDX-License-Identifier: GPL-2.0
/* Bounded, experimental Elgato 4K X bulk-IN -> RTX 3090 Ti BAR1 probe.
 * No host payload buffer, no filesystem or PCI controller takeover.
 * The user must explicitly release only the Elgato's UVC interfaces first.
 */
#include <linux/module.h>
#include <linux/usb.h>
#include <linux/pci.h>
#include <linux/dma-buf.h>
#include <linux/scatterlist.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/capability.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/unaligned.h>
#include "usb_vram_uapi.h"

static DEFINE_MUTEX(capture_lock);
static struct usb_device *capture_device;
static u8 capture_endpoint;

static void completed(struct urb *urb)
{
    complete(urb->context);
}

static int recommit(struct usb_device *dev)
{
    u8 *control;
    const int length = 26;
    int result;
    control = kzalloc(length, GFP_KERNEL);
    if (!control)
        return -ENOMEM;
    /* This exact device declares UVC 1.00 (checked at probe). Match Linux
     * 7.3.6 uvc_video_ctrl_size(): 26 bytes, without requiring GET_LEN.
     * Only control metadata traverses host RAM. No image payload does.
     */
    result = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), 0x81, 0xa1,
                             0x0100, 1, control, length, 1000);
    dev_info(&dev->dev, "VRAM UVC GET_CUR probe: result=%d expected=%d\n", result, length);
    if (result != length) { result = result < 0 ? result : -EPROTO; goto out; }
    dev_info(&dev->dev, "VRAM UVC probe: format=%u frame=%u interval=%u frame_bytes=%u payload_bytes=%u\n",
             control[2], control[3], get_unaligned_le32(control + 4),
             get_unaligned_le32(control + 18), get_unaligned_le32(control + 22));
    if (!control[2] || !control[3]) { result = -EPROTO; goto out; }
    result = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), 0x01, 0x21,
                             0x0200, 1, control, length, 1000);
    dev_info(&dev->dev, "VRAM UVC SET_CUR commit: result=%d expected=%d\n", result, length);
    result = result == length ? 0 : result < 0 ? result : -EPROTO;
out:
    kfree(control);
    return result;
}

static long capture_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
    struct usb_vram_capture req;
    struct dma_buf *buffer = NULL;
    struct dma_buf_attachment *attachment = NULL;
    struct sg_table *table = NULL;
    struct pci_dev *gpu = NULL;
    struct urb *urb = NULL;
    struct completion completion;
    resource_size_t bar_start, bar_size;
    size_t extent;
    unsigned int i;
    int result = 0;

    if (command != USB_VRAM_CAPTURE)
        return -ENOTTY;
    if (!capable(CAP_SYS_RAWIO))
        return -EPERM;
    if (copy_from_user(&req, (void __user *)argument, sizeof(req)))
        return -EFAULT;
    if (!req.transfers || req.transfers > USB_VRAM_MAX_TRANSFERS)
        return -EINVAL;
    extent = req.transfers * USB_VRAM_STRIDE;
    memset(req.actual, 0, sizeof(req.actual));
    for (i = 0; i < USB_VRAM_MAX_TRANSFERS; ++i)
        req.status[i] = -ECANCELED;
    req.dma_address = 0;
    if (mutex_lock_interruptible(&capture_lock))
        return -ERESTARTSYS;
    if (!capture_device) { result = -ENODEV; goto out; }
    gpu = pci_get_domain_bus_and_slot(0, 1, PCI_DEVFN(0, 0));
    if (!gpu || gpu->vendor != 0x10de || gpu->device != 0x2203) { result = -ENODEV; goto out; }
    bar_start = pci_resource_start(gpu, 1);
    bar_size = pci_resource_len(gpu, 1);
    buffer = dma_buf_get(req.dmabuf_fd);
    if (IS_ERR(buffer)) { result = PTR_ERR(buffer); buffer = NULL; goto out; }
    if (buffer->size < extent) { result = -EINVAL; goto out; }
    attachment = dma_buf_attach(buffer, capture_device->bus->sysdev);
    if (IS_ERR(attachment)) { result = PTR_ERR(attachment); attachment = NULL; goto out; }
    table = dma_buf_map_attachment_unlocked(attachment, DMA_FROM_DEVICE);
    if (IS_ERR(table)) { result = PTR_ERR(table); table = NULL; goto out; }
    /* Fail closed unless the importer receives one page-less PCIe BAR window.
     * This initial harness deliberately requires identity DMA addresses.
     */
    if (table->nents != 1 || sg_page(table->sgl) || sg_dma_len(table->sgl) < extent) {
        result = -EOPNOTSUPP; goto out;
    }
    req.dma_address = sg_dma_address(table->sgl);
    if (req.dma_address < bar_start || extent > bar_size ||
        req.dma_address - bar_start > bar_size - extent ||
        (req.dma_address & (USB_VRAM_STRIDE - 1))) {
        result = -ERANGE; goto out;
    }
    urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!urb) { result = -ENOMEM; goto out; }
    /* This driver deliberately has no autosuspend support. USB core resumes
     * the device before probe and keeps the bound interface active. Calling
     * usb_autopm_get_interface here asks runtime PM to resume a PM-disabled
     * interface and can return -EACCES (Linux 7.3.6 usb/core/driver.c).
     */
    if (capture_device->state != USB_STATE_CONFIGURED) {
        result = -EHOSTUNREACH; goto out;
    }
    result = recommit(capture_device);
    if (result) goto out;
    init_completion(&completion);
    for (i = 0; i < req.transfers; ++i) {
        reinit_completion(&completion);
        usb_fill_bulk_urb(urb, capture_device, usb_rcvbulkpipe(capture_device, capture_endpoint),
                          NULL, USB_VRAM_CHUNK, completed, &completion);
        urb->transfer_dma = req.dma_address + i * USB_VRAM_STRIDE;
        urb->transfer_flags = URB_NO_TRANSFER_DMA_MAP;
        /* Each transfer fits one 64 KiB window and is a max-packet multiple.
         * NULL transfer_buffer: no CPU payload address and no bounce allocation.
         */
        result = usb_submit_urb(urb, GFP_KERNEL);
        if (result) { req.status[i] = result; break; }
        if (!wait_for_completion_timeout(&completion, msecs_to_jiffies(1000))) {
            usb_kill_urb(urb); result = -ETIMEDOUT;
        } else result = urb->status;
        req.actual[i] = urb->actual_length;
        req.status[i] = result;
        if (result) break;
    }
out:
    if (urb) { usb_kill_urb(urb); usb_free_urb(urb); }
    if (table) dma_buf_unmap_attachment_unlocked(attachment, table, DMA_FROM_DEVICE);
    if (attachment) dma_buf_detach(buffer, attachment);
    if (buffer) dma_buf_put(buffer);
    if (gpu) pci_dev_put(gpu);
    mutex_unlock(&capture_lock);
    if (copy_to_user((void __user *)argument, &req, sizeof(req)))
        return -EFAULT;
    return result;
}

static const struct file_operations capture_fops = {
    .owner = THIS_MODULE,
    .unlocked_ioctl = capture_ioctl,
    .compat_ioctl = capture_ioctl,
};
static struct miscdevice capture_misc = {
    .minor = MISC_DYNAMIC_MINOR, .name = "usb-vram-test", .fops = &capture_fops, .mode = 0600,
};

static bool reviewed_uvc_version(struct usb_device *dev)
{
    struct usb_interface *control = usb_ifnum_to_if(dev, 0);
    const u8 *extra;
    int remaining;

    if (!control)
        return false;
    extra = control->cur_altsetting->extra;
    remaining = control->cur_altsetting->extralen;
    while (remaining >= 3 && extra[0] >= 3 && extra[0] <= remaining) {
        /* Class-specific VideoControl HEADER descriptor. */
        if (extra[1] == 0x24 && extra[2] == 1 && extra[0] >= 5) {
            u16 version = get_unaligned_le16(extra + 3);
            dev_info(&dev->dev, "VRAM UVC descriptor version=0x%04x\n", version);
            return version == 0x0100;
        }
        remaining -= extra[0];
        extra += extra[0];
    }
    return false;
}

static int capture_probe(struct usb_interface *interface, const struct usb_device_id *id)
{
    struct usb_host_interface *alt = interface->cur_altsetting;
    struct usb_device *dev = interface_to_usbdev(interface);
    struct device *dma_dev = dev->bus->sysdev;
    unsigned int i;
    /* Only the reviewed Intel xHCI path, with no HCD-local payload bounce pool. */
    if (!dev_is_pci(dma_dev) || to_pci_dev(dma_dev)->vendor != PCI_VENDOR_ID_INTEL ||
        to_pci_dev(dma_dev)->device != 0x7ae0 ||
        strcmp(dev_driver_string(dev->bus->controller), "xhci_hcd"))
        return -ENODEV;
    if (alt->desc.bInterfaceNumber != 1 || alt->desc.bInterfaceClass != USB_CLASS_VIDEO)
        return -ENODEV;
    if (!reviewed_uvc_version(dev))
        return -ENODEV;
    for (i = 0; i < alt->desc.bNumEndpoints; ++i)
        if (usb_endpoint_is_bulk_in(&alt->endpoint[i].desc))
            break;
    if (i == alt->desc.bNumEndpoints)
        return -ENODEV;
    mutex_lock(&capture_lock);
    if (capture_device) { mutex_unlock(&capture_lock); return -EBUSY; }
    capture_device = usb_get_dev(interface_to_usbdev(interface));
    capture_endpoint = alt->endpoint[i].desc.bEndpointAddress;
    usb_set_intfdata(interface, capture_device);
    mutex_unlock(&capture_lock);
    dev_info(&interface->dev, "experimental direct-VRAM probe ready; no streaming until ioctl\n");
    return 0;
}
static void capture_disconnect(struct usb_interface *interface)
{
    mutex_lock(&capture_lock);
    usb_set_intfdata(interface, NULL);
    usb_put_dev(capture_device);
    capture_device = NULL;
    mutex_unlock(&capture_lock);
}
static const struct usb_device_id ids[] = {{ USB_DEVICE(0x0fd9, 0x009b) }, {}};
/* No MODULE_DEVICE_TABLE: this experiment must never autoload. */
static struct usb_driver capture_driver = {
    .name = "usb_vram_test", .probe = capture_probe, .disconnect = capture_disconnect, .id_table = ids,
};
static int __init capture_init(void)
{
    int result = misc_register(&capture_misc);
    if (result) return result;
    result = usb_register(&capture_driver);
    if (result) misc_deregister(&capture_misc);
    return result;
}
static void __exit capture_exit(void)
{
    usb_deregister(&capture_driver);
    misc_deregister(&capture_misc);
}
module_init(capture_init);
module_exit(capture_exit);
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Bounded experimental Elgato bulk-IN to 3090 Ti VRAM, no host payload buffer");
