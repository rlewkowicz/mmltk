// Reuse the pinned upstream Vulkan allocation/export helpers without changing them.
#define main upstream_p2p_main
#include "../sources/vramshare/tools/p2p_dmabuf.cpp"
#undef main
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <cerrno>

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::ifstream guard("/sys/module/videobuf2_vmalloc/version");
    std::string version; std::getline(guard, version);
    if (version != "optimize-vmap-guard-1") {
        fprintf(stderr, "BLOCKED: stock vb2_vmalloc triggered a kernel BUG with NVIDIA I/O mappings. Load the prepared guard after a clean reboot before repeating this experiment.\n");
        return 3;
    }
    if (argc != 2) { fprintf(stderr, "usage: capture_dmabuf /dev/video0\n"); return 2; }
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &ai;
    VkInstance instance; VK(vkCreateInstance(&ici, nullptr, &instance));
    uint32_t count = 0; VK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count); VK(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    for (auto pd : devices) {
        VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
        if (props.vendorID != 0x10de) continue;
        Gpu gpu; gpu.pd = pd; open_gpu(gpu);
        constexpr size_t bytes = 16UL << 20;
        Buf buffer = alloc_buffer(gpu, bytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, true);
        VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        info.memory = buffer.m; info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int dmafd = -1; VK(gpu.getFd(gpu.dev, &info, &dmafd));
        int fd = open(argv[1], O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) { perror("capture open"); return 1; }
        v4l2_requestbuffers req{}; req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_DMABUF; req.count = 1;
        if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) { perror("REQBUFS"); close(fd); return 1; }
        v4l2_buffer b{}; b.type = req.type; b.memory = req.memory; b.m.fd = dmafd; b.length = bytes;
        const int rc = ioctl(fd, VIDIOC_QBUF, &b), error = errno;
        printf("%s: Vulkan DEVICE_LOCAL export succeeded; V4L2 QBUF=%s (errno=%d). No stream started.\n",
               props.deviceName, rc == 0 ? "accepted" : strerror(error), rc == 0 ? 0 : error);
        close(fd); close(dmafd);
        vkDestroyBuffer(gpu.dev, buffer.b, nullptr); vkFreeMemory(gpu.dev, buffer.m, nullptr);
        vkDestroyDevice(gpu.dev, nullptr);
    }
    vkDestroyInstance(instance, nullptr);
    return 0; // Probe completed; QBUF result above is the capability evidence.
}
