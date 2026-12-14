// Read-only NVMe -> device-local VRAM proof. Host reads are independent reference
// checks; the DMA submission contains no host payload pointer or upload operation.
#define main upstream_p2p_main
#include "../sources/vramshare/tools/p2p_dmabuf.cpp"
#undef main
#include "foreign_vram.h"
#include "../harness/nvme_vram_uapi.h"
#include "../harness/io_uring_dmabuf_abi.h"
#include <liburing.h>
#include <linux/fs.h>
#include <linux/nvme_ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <limits>
#include <stdexcept>

namespace fs = std::filesystem;
constexpr size_t ARENA = 2 * 1024 * 1024, OFFSET = 65536;
static_assert(sizeof(nvme_vram_read) == 48);
struct StorageTimeout: std::runtime_error { using std::runtime_error::runtime_error; };

static void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}
static std::string read_text(const fs::path& path) {
    std::ifstream input(path); std::string value;
    require(bool(input >> value), "Cannot read " + path.string());
    return value;
}
static uint64_t number(const std::string& input) {
    require(!input.empty() && input.find_first_not_of("0123456789") == std::string::npos,
            "Offsets must be nonnegative decimal byte counts");
    size_t used = 0;
    auto value = std::stoull(input, &used);
    require(used == input.size(), "Invalid offset");
    return value;
}
static void validate_range(uint64_t size, uint64_t offset, unsigned block_size) {
    require(block_size == 512 || block_size == 4096, "Only 512/4096-byte logical blocks supported");
    require(offset % NVME_VRAM_BYTES == 0, "Disk offset must be 4096-byte aligned");
    require(size >= NVME_VRAM_BYTES && offset <= size - NVME_VRAM_BYTES,
            "The requested read exceeds the namespace");
    require(offset <= uint64_t(std::numeric_limits<off_t>::max()) - NVME_VRAM_BYTES,
            "Offset exceeds signed file-offset range");
}
struct File {
    int fd = -1;
    explicit File(int value = -1): fd(value) {}
    ~File() { if (fd >= 0) close(fd); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};
struct Ring {
    io_uring ring{};
    bool initialized = false;
    Ring() {
        int rc = io_uring_queue_init(8, &ring, 0);
        require(rc == 0, "io_uring_queue_init: " + std::string(strerror(-rc)));
        initialized = true;
    }
    ~Ring() { if (initialized) io_uring_queue_exit(&ring); }
};
static int register_dmabuf(Ring& ring, int buffer, int target) {
    int rc = io_uring_register_buffers_sparse(&ring.ring, 1);
    if (rc < 0) return rc;
    OptimizeRegbufDesc desc{};
    desc.type = OPTIMIZE_REGBUF_DMABUF; desc.dmabuf_fd = buffer; desc.target_fd = target;
    OptimizeRsrcUpdate update{};
    update.flags = OPTIMIZE_UPDATE_EXTENDED;
    update.data = reinterpret_cast<uintptr_t>(&desc); update.nr = 1;
    rc = syscall(__NR_io_uring_register, ring.ring.ring_fd, IORING_REGISTER_BUFFERS_UPDATE,
                 &update, sizeof(update));
    return rc < 0 ? -errno : rc;
}
static bool abi_check() {
    Ring ring;
    // Invalid FDs distinguish recognized DMA-BUF registration (-EBADF) from
    // an unsupported descriptor/flags ABI (-EINVAL), without a GPU or disk.
    int result = register_dmabuf(ring, -1, -1);
    printf("io_uring_dmabuf_abi=%s result=%d (%s)\n",
           result == -EBADF ? "recognized" : "unavailable-or-blocked", result,
           result < 0 ? strerror(-result) : "unexpected success");
    puts("ABI recognition alone does not qualify any exporter, device, or filesystem.");
    return result == -EBADF;
}
static void uring_read(int target, int buffer, uint64_t disk_offset) {
    Ring ring;
    int rc = register_dmabuf(ring, buffer, target);
    require(rc == 1, "DMA-BUF registration failed without fallback: " + std::to_string(rc));
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        auto* sqe = io_uring_get_sqe(&ring.ring);
        require(sqe, "No SQE");
        io_uring_prep_read_fixed(sqe, target, reinterpret_cast<void*>(OFFSET), NVME_VRAM_BYTES,
                                disk_offset, 0);
        sqe->user_data = 1;
        require(io_uring_submit(&ring.ring) == 1, "Cannot submit fixed read");
        io_uring_cqe* cqe = nullptr;
        __kernel_timespec deadline{5, 0};
        rc = io_uring_wait_cqe_timeout(&ring.ring, &cqe, &deadline);
        if (rc < 0) {
            // A wait timeout does not cancel I/O. Keep the buffer alive until
            // the original request and its cancellation have both completed.
            auto* cancel = io_uring_get_sqe(&ring.ring);
            if (cancel) {
                io_uring_prep_cancel64(cancel, 1, 0); cancel->user_data = 2;
                io_uring_submit(&ring.ring);
            }
            bool original_done = false, cancel_done = false;
            auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while ((!original_done || !cancel_done) && std::chrono::steady_clock::now() < until) {
                __kernel_timespec step{1, 0};
                if (io_uring_wait_cqe_timeout(&ring.ring, &cqe, &step) == 0) {
                    original_done |= cqe->user_data == 1;
                    cancel_done |= cqe->user_data == 2;
                    io_uring_cqe_seen(&ring.ring, cqe);
                }
            }
            if (!original_done || !cancel_done) {
                fprintf(stderr, "UNRESOLVED_IO: no Vulkan destruction attempted; kernel DMA-BUF references remain responsible for in-flight lifetime. Stop GPU tests.\n");
                std::_Exit(124);
            }
            throw StorageTimeout("Fixed read timed out or was interrupted; cancellation drained; no DMA pass");
        }
        require(cqe->user_data == 1, "Unexpected completion tag");
        int completed = cqe->res;
        io_uring_cqe_seen(&ring.ring, cqe);
        if (completed == -EAGAIN) continue;
        require(completed == NVME_VRAM_BYTES, "Fixed read failed/short: " + std::to_string(completed));
        require(io_uring_unregister_buffers(&ring.ring) == 0, "Buffer unregister failed");
        return;
    }
    throw std::runtime_error("Repeated EAGAIN; no fixed-read completion");
}
struct Target {
    File file;
    std::string pci;
    uint64_t bytes = 0;
    unsigned block_size = 0;
    int nsid = 0;
    Target(const std::string& path, uint64_t offset):
        file(open(path.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC | O_NOFOLLOW)) {
        require(file.fd >= 0, "Open read-only block device: " + std::string(strerror(errno)));
        struct stat stat{};
        require(fstat(file.fd, &stat) == 0 && S_ISBLK(stat.st_mode), "Whole NVMe block device required");
        auto node = fs::canonical("/sys/dev/block/" + std::to_string(major(stat.st_rdev)) + ":" + std::to_string(minor(stat.st_rdev)));
        require(!fs::exists(node / "partition"), "Partitions are not accepted by this hardware probe");
        auto parent = node;
        while (parent != parent.root_path() && !fs::exists(parent / "vendor")) parent = parent.parent_path();
        require(fs::exists(parent / "vendor") && read_text(parent / "vendor") == "0x144d"
                && read_text(parent / "device") == "0xa80a"
                && fs::canonical(parent / "driver").filename() == "nvme",
                "Only the reviewed Samsung 980 PRO PCIe NVMe controllers are accepted");
        pci = parent.filename();
        require(ioctl(file.fd, BLKGETSIZE64, &bytes) == 0 && ioctl(file.fd, BLKSSZGET, &block_size) == 0,
                "Cannot query block geometry");
        nsid = ioctl(file.fd, NVME_IOCTL_ID);
        require(nsid > 0, "Not a usable native NVMe namespace");
        validate_range(bytes, offset, block_size);
    }
};
static std::array<unsigned char, NVME_VRAM_BYTES> reference_read(int fd, uint64_t offset) {
    void* aligned = nullptr;
    require(posix_memalign(&aligned, 4096, NVME_VRAM_BYTES) == 0, "Reference allocation failed");
    ssize_t length = pread(fd, aligned, NVME_VRAM_BYTES, static_cast<off_t>(offset));
    std::array<unsigned char, NVME_VRAM_BYTES> result{};
    if (length == NVME_VRAM_BYTES) memcpy(result.data(), aligned, result.size());
    free(aligned);
    require(length == NVME_VRAM_BYTES, "Reference O_DIRECT read was short/failed");
    return result;
}
struct Comparison { size_t wrong = 0, guards = 0, changed = 0; };
static Comparison compare(const unsigned char* arena, const unsigned char* expected, unsigned char sentinel) {
    Comparison result;
    for (size_t i = 0; i < ARENA; ++i) {
        if (i >= OFFSET && i < OFFSET + NVME_VRAM_BYTES) {
            result.wrong += arena[i] != expected[i - OFFSET];
            result.changed += arena[i] != sentinel;
        } else result.guards += arena[i] != sentinel;
    }
    return result;
}
static void ownership(Gpu& gpu, Buf& buffer, bool release) {
    handoff_foreign_buffer(gpu, buffer, release);
}
static void hardware_read(Target& disk, uint64_t offset, const std::string& backend) {
    require((number(read_text("/proc/sys/kernel/tainted")) & 128) == 0, "Kernel Oops recorded; clean boot required");
    require(read_text("/sys/module/nvidia_drm/parameters/peer_vidmem_dmabuf") == "Y", "Patched exporter is not active");
    auto targets = "," + read_text("/sys/module/nvidia_drm/parameters/peer_vidmem_target") + ",";
    require(targets.find(",0000:01:00.0,") != std::string::npos, "3090 exporter not selected");
    if (backend == "io-uring") require(abi_check(), "New storage ABI unavailable; no GPU accessed");
    File helper(backend == "nvme-helper" ? open("/dev/nvme-vram-test", O_RDWR | O_CLOEXEC) : -1);
    require(backend != "nvme-helper" || helper.fd >= 0, "Small NVMe importer is not loaded");
    auto expected = reference_read(disk.file.fd, offset);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; create.pApplicationInfo = &app;
    VkInstance instance; VK(vkCreateInstance(&create, nullptr, &instance));
    uint32_t count = 0; VK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count); VK(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    Gpu gpu; unsigned matches = 0;
    for (auto pd : devices) {
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; props.pNext = &pci;
        vkGetPhysicalDeviceProperties2(pd, &props);
        if (props.properties.vendorID == 0x10de && props.properties.deviceID == 0x2203 &&
            pci.pciDomain == 0 && pci.pciBus == 1 && pci.pciDevice == 0 && pci.pciFunction == 0) {
            gpu.pd = pd; ++matches;
        }
    }
    require(matches == 1, "Expected exactly one 3090 Ti at 0000:01:00.0; select one NVIDIA ICD");
    open_foreign_gpu(gpu);
    Buf target = allocate_foreign_vram(gpu, ARENA);
    require(!(gpu.mp.memoryTypes[target.type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT), "Host-visible allocation refused");
    VkMemoryGetFdInfoKHR fd_info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    fd_info.memory = target.m; fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    File dmafd;
    VK(gpu.getFd(gpu.dev, &fd_info, &dmafd.fd));
    for (unsigned round = 0; round < 2; ++round) {
        unsigned char sentinel = round ? 0x5a : 0xa5;
        auto cb = begin(gpu);
        vkCmdFillBuffer(cb, target.b, 0, ARENA, uint32_t(sentinel) * 0x01010101U); finish(gpu, cb);
        ownership(gpu, target, true);
        if (backend == "nvme-helper") {
            nvme_vram_read req{};
            req.abi = NVME_VRAM_ABI; req.block_fd = disk.file.fd; req.dmabuf_fd = dmafd.fd;
            req.disk_offset = offset; req.buffer_offset = OFFSET;
            int rc = ioctl(helper.fd, NVME_VRAM_READ, &req);
            int saved_errno = errno;
            printf("nvme_status=%d namespace=%u dma_address=0x%llx ioctl=%d errno=%d\n",
                   req.nvme_status, req.namespace_id, (unsigned long long)req.dma_address, rc, rc ? saved_errno : 0);
            if (rc && (saved_errno == ETIMEDOUT || saved_errno == ETIME))
                throw StorageTimeout("NVMe request timed out; stop further DMA tests");
            require(rc == 0 && req.nvme_status == 0 && req.namespace_id == unsigned(disk.nsid)
                    && req.dma_address != 0, "NVMe hardware read failed; no pass");
        } else uring_read(disk.file.fd, dmafd.fd, offset);
        ownership(gpu, target, false);
        // Host-visible payload memory is allocated only for verification after
        // the device DMA finishes. It is never submitted to the NVMe importer.
        Buf readback = staging(gpu, ARENA);
        cb = begin(gpu); VkBufferCopy copy{0, 0, ARENA};
        vkCmdCopyBuffer(cb, target.b, readback.b, 1, &copy); finish(gpu, cb);
        unsigned char* data = nullptr;
        VK(vkMapMemory(gpu.dev, readback.m, 0, ARENA, 0, reinterpret_cast<void**>(&data)));
        auto checked = compare(data, expected.data(), sentinel);
        vkUnmapMemory(gpu.dev, readback.m);
        vkDestroyBuffer(gpu.dev, readback.b, nullptr); vkFreeMemory(gpu.dev, readback.m, nullptr);
        auto after = reference_read(disk.file.fd, offset);
        printf("round=%u bytes_checked=%u wrong=%zu guard_errors=%zu changed=%zu reference_stable=%d\n",
               round, NVME_VRAM_BYTES, checked.wrong, checked.guards, checked.changed, after == expected);
        require(after == expected, "Disk contents changed during measurement; inconclusive");
        require(!checked.wrong && !checked.guards && checked.changed, "Payload/guard evidence failed");
    }
    close(dmafd.fd); dmafd.fd = -1;
    vkDestroyBuffer(gpu.dev, target.b, nullptr); vkFreeMemory(gpu.dev, target.m, nullptr);
    vkDestroyCommandPool(gpu.dev, gpu.pool, nullptr); vkDestroyDevice(gpu.dev, nullptr); vkDestroyInstance(instance, nullptr);
    printf("PASS: two 4096-byte NVMe reads into non-host-visible 3090 VRAM; backend=%s; full payload and guards checked.\n", backend.c_str());
    puts("LIMIT: raw namespace proof only; not Btrfs file loading, throughput, or production qualification.");
}
static void self_test() {
    validate_range(8192, 4096, 512);
    for (auto offset : {uint64_t(1), uint64_t(8192), UINT64_MAX}) {
        bool failed = false;
        try { validate_range(8192, offset, 512); } catch (const std::exception&) { failed = true; }
        require(failed, "Invalid range accepted");
    }
    std::vector<unsigned char> arena(ARENA, 0xa5);
    std::array<unsigned char, NVME_VRAM_BYTES> expected{};
    for (size_t i = 0; i < expected.size(); ++i) expected[i] = (i * 17) & 255;
    memcpy(arena.data() + OFFSET, expected.data(), expected.size());
    auto good = compare(arena.data(), expected.data(), 0xa5);
    require(!good.wrong && !good.guards && good.changed, "Correct payload rejected");
    arena[OFFSET + 1] ^= 1; arena.back() ^= 1;
    auto bad = compare(arena.data(), expected.data(), 0xa5);
    require(bad.wrong == 1 && bad.guards == 1, "Corruption or overrun not detected");
    bool failed = false; try { number("-1"); } catch (const std::exception&) { failed = true; }
    require(failed, "Negative offset accepted");
    puts("PASS: CPU-only range, ABI layout, full-payload and guard checks; no GPU/device access.");
}
int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        if (argc == 2 && std::string(argv[1]) == "--self-test") { self_test(); return 0; }
        if (argc == 2 && std::string(argv[1]) == "--abi-check") return abi_check() ? 0 : 3;
        bool run = false; std::string device, backend = "nvme-helper"; uint64_t offset = 0;
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if ((arg == "--plan" || arg == "--run") && i + 1 < argc) { run = arg == "--run"; device = argv[++i]; }
            else if (arg == "--backend" && i + 1 < argc) backend = argv[++i];
            else if (arg == "--offset" && i + 1 < argc) offset = number(argv[++i]);
            else throw std::runtime_error("Usage: nvme-vram-read --plan|--run /dev/nvme0n1 [--backend nvme-helper|io-uring] [--offset 0]; or --self-test / --abi-check");
        }
        require(!device.empty() && (backend == "nvme-helper" || backend == "io-uring"), "Choose a block device and supported backend");
        Target target(device, offset);
        printf("device=%s pci=%s namespace=%d bytes=%llu block_size=%u offset=%llu read_bytes=%u backend=%s\n",
               device.c_str(), target.pci.c_str(), target.nsid, (unsigned long long)target.bytes,
               target.block_size, (unsigned long long)offset, NVME_VRAM_BYTES, backend.c_str());
        if (!run) { puts("Plan only: no disk payload read, GPU access, module load, or controller changes."); return 0; }
        hardware_read(target, offset, backend);
        return 0;
    } catch (const StorageTimeout& error) {
        fprintf(stderr, "TIMEOUT: %s\n", error.what());
        return 124;
    } catch (const std::exception& error) {
        fprintf(stderr, "FAIL/BLOCKED: %s\n", error.what());
        return 1;
    }
}
