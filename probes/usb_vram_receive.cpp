#define main upstream_p2p_main
#include "../sources/vramshare/tools/p2p_dmabuf.cpp"
#undef main
#include "foreign_vram.h"
#include "../harness/usb_vram_uapi.h"
#include <sys/ioctl.h>
#include <fcntl.h>
#include <cerrno>

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::ifstream parameter("/sys/module/nvidia_drm/parameters/peer_vidmem_dmabuf");
    std::string enabled; std::getline(parameter, enabled);
    if (enabled != "Y" && enabled != "1") {
        fprintf(stderr, "BLOCKED: peer_vidmem_dmabuf is not active; no transfer attempted.\n"); return 3;
    }
    std::ifstream taint_file("/proc/sys/kernel/tainted");
    unsigned long taint = 0; taint_file >> taint;
    if (taint & (1UL << 7)) {
        fprintf(stderr, "BLOCKED: kernel has recorded an Oops; use a clean test boot.\n"); return 3;
    }
    int capture = open("/dev/usb-vram-test", O_RDWR | O_CLOEXEC);
    if (capture < 0) { perror("open usb-vram-test"); return 3; }
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &ai;
    VkInstance instance; VK(vkCreateInstance(&ici, nullptr, &instance));
    uint32_t count = 0; VK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count); VK(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    Gpu gpu; unsigned matches = 0;
    for (auto pd : devices) {
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; p.pNext = &pci;
        vkGetPhysicalDeviceProperties2(pd, &p);
        if (p.properties.vendorID == 0x10de && p.properties.deviceID == 0x2203 &&
            pci.pciDomain == 0 && pci.pciBus == 1 && pci.pciDevice == 0 && pci.pciFunction == 0) {
            gpu.pd = pd; ++matches;
        }
    }
    if (matches != 1) { fprintf(stderr, "Need exactly one 3090 Ti enumeration; select one NVIDIA ICD.\n"); return 3; }
    open_foreign_gpu(gpu);
    constexpr size_t bytes = USB_VRAM_MAX_TRANSFERS * USB_VRAM_STRIDE;
    Buf target = allocate_foreign_vram(gpu, bytes);
    if (gpu.mp.memoryTypes[target.type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        fprintf(stderr, "Refusing a host-visible allocation.\n"); return 3;
    }
    auto cb = begin(gpu); vkCmdFillBuffer(cb, target.b, 0, bytes, 0xa5a5a5a5); finish(gpu, cb);
    handoff_foreign_buffer(gpu, target, true);
    VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    info.memory = target.m; info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int dmafd = -1; VK(gpu.getFd(gpu.dev, &info, &dmafd));
    usb_vram_capture req{}; req.dmabuf_fd = dmafd; req.transfers = USB_VRAM_MAX_TRANSFERS;
    printf("GPU=%s PCI=0000:01:00.0 device-local non-host-visible arena=%zu bytes\n", gpu.name.c_str(), bytes);
    int rc = ioctl(capture, USB_VRAM_CAPTURE, &req), saved_errno = errno;
    close(capture); close(dmafd);
    handoff_foreign_buffer(gpu, target, false);
    printf("USB DMA address=0x%llx ioctl=%d errno=%d\n", (unsigned long long)req.dma_address, rc, rc ? saved_errno : 0);
    // Allocate host memory only AFTER receive, solely for independent readback.
    Buf readback = staging(gpu, bytes);
    cb = begin(gpu);
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    VkBufferCopy copy{0, 0, bytes}; vkCmdCopyBuffer(cb, target.b, readback.b, 1, &copy); finish(gpu, cb);
    unsigned char* data; VK(vkMapMemory(gpu.dev, readback.m, 0, bytes, 0, reinterpret_cast<void**>(&data)));
    size_t received = 0, changed = 0, overrun = 0, headers = 0;
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned i = 0; i < req.transfers; ++i) {
        const auto actual = req.actual[i];
        if (actual > USB_VRAM_CHUNK) { fprintf(stderr, "Invalid completion length\n"); return 1; }
        const auto slot = data + i * USB_VRAM_STRIDE;
        received += actual;
        if (actual >= 2 && slot[0] >= 2 && slot[0] <= 64 && slot[0] <= actual && (slot[1] & 0x80)) ++headers;
        for (unsigned n = 0; n < actual; ++n) { changed += slot[n] != 0xa5; hash = (hash ^ slot[n]) * 1099511628211ULL; }
        for (unsigned n = actual; n < USB_VRAM_STRIDE; ++n) overrun += slot[n] != 0xa5;
        printf("transfer=%u status=%d bytes=%u\n", i, req.status[i], actual);
    }
    vkUnmapMemory(gpu.dev, readback.m);
    printf("received=%zu changed=%zu guard_errors=%zu plausible_UVC_headers=%zu fnv1a=%016llx\n",
           received, changed, overrun, headers, (unsigned long long)hash);
    vkDestroyBuffer(gpu.dev, readback.b, nullptr); vkFreeMemory(gpu.dev, readback.m, nullptr);
    vkDestroyBuffer(gpu.dev, target.b, nullptr); vkFreeMemory(gpu.dev, target.m, nullptr);
    vkDestroyCommandPool(gpu.dev, gpu.pool, nullptr); vkDestroyDevice(gpu.dev, nullptr); vkDestroyInstance(instance, nullptr);
    if (rc || !received || !changed || overrun || !headers) return 1;
    puts("Physical USB writes into the checked 3090 Ti BAR1 range observed. Raw transport only; full-frame correctness and throughput remain unqualified.");
    return 0;
}
