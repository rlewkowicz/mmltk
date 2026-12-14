#include <cuda.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

static const char* name(CUresult r) {
    const char* text = "unknown CUDA error";
    cuGetErrorName(r, &text);
    return text;
}
static void check(CUresult r) {
    if (r != CUDA_SUCCESS) throw std::runtime_error(name(r));
}
static void vio(int fd, unsigned long cmd, void* data) {
    int result;
    do { result = ioctl(fd, cmd, data); } while (result < 0 && errno == EINTR);
    if (result < 0) throw std::runtime_error(std::string("V4L2: ") + strerror(errno));
}
static bool capture(const char* video) {
    const int fd = open(video, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error(strerror(errno));
    std::array<void*, 4> ring{};
    void* copy = nullptr;
    CUdeviceptr device = 0;
    CUstream stream = nullptr;
    bool streaming = false;
    auto cleanup = [&] {
        if (stream) cuStreamSynchronize(stream);
        if (streaming) { int type = V4L2_BUF_TYPE_VIDEO_CAPTURE; ioctl(fd, VIDIOC_STREAMOFF, &type); }
        close(fd); // release USERPTR pins before freeing the CUDA host allocations
        for (auto p : ring) if (p) cuMemFreeHost(p);
        if (copy) cuMemFreeHost(copy);
        if (device) cuMemFree(device);
        if (stream) cuStreamDestroy(stream);
    };
    bool clean = false;
    try {
        v4l2_format fmt{}; fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vio(fd, VIDIOC_G_FMT, &fmt);
        const size_t bytes = (fmt.fmt.pix.sizeimage + 65535UL) & ~65535UL;
        if (bytes == 0 || bytes > (128UL << 20)) throw std::runtime_error("invalid capture frame size");
        v4l2_requestbuffers req{};
        req.type = fmt.type; req.memory = V4L2_MEMORY_USERPTR; req.count = ring.size();
        vio(fd, VIDIOC_REQBUFS, &req);
        if (req.count < ring.size()) throw std::runtime_error("capture ring too small");
        check(cuMemAlloc(&device, bytes));
        check(cuMemAllocHost(&copy, bytes));
        check(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
        for (unsigned i = 0; i < ring.size(); ++i) {
            check(cuMemAllocHost(&ring[i], bytes));
            v4l2_buffer b{}; b.type = req.type; b.memory = req.memory;
            b.index = i; b.m.userptr = reinterpret_cast<unsigned long>(ring[i]); b.length = bytes;
            vio(fd, VIDIOC_QBUF, &b);
        }
        int type = fmt.type; vio(fd, VIDIOC_STREAMON, &type); streaming = true;
        const auto start = std::chrono::steady_clock::now();
        unsigned good = 0, errors = 0;
        for (unsigned frame = 0; frame < 120; ++frame) {
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, 3000) <= 0) throw std::runtime_error("capture timeout");
            v4l2_buffer b{}; b.type = req.type; b.memory = req.memory;
            vio(fd, VIDIOC_DQBUF, &b);
            if (b.index >= ring.size() || b.bytesused > bytes) throw std::runtime_error("invalid dequeued buffer");
            if ((b.flags & V4L2_BUF_FLAG_ERROR) || !b.bytesused) ++errors;
            else {
                check(cuMemcpyHtoDAsync(device, ring[b.index], b.bytesused, stream));
                check(cuMemcpyDtoHAsync(copy, device, b.bytesused, stream));
                check(cuStreamSynchronize(stream));
                if (memcmp(copy, ring[b.index], b.bytesused)) throw std::runtime_error("capture upload roundtrip mismatch");
                ++good;
            }
            vio(fd, VIDIOC_QBUF, &b);
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        printf("capture %ux%u: %u verified frames, %u error frames, %.1f verified frames/s (includes readback verification)\n",
               fmt.fmt.pix.width, fmt.fmt.pix.height, good, errors, good / seconds);
        if (!good) throw std::runtime_error("capture produced no usable frames");
        clean = errors == 0;
    } catch (...) { cleanup(); throw; }
    cleanup();
    return clean;
}
int main(int argc, char** argv) {
    try {
        const char* video = argc == 3 && !strcmp(argv[1], "--capture") ? argv[2] : nullptr;
        if (argc != 1 && !video) throw std::runtime_error("usage: gpu_paths [--capture /dev/video0]");
        check(cuInit(0));
        int count = 0, version = 0;
        check(cuDeviceGetCount(&count)); check(cuDriverGetVersion(&version));
        printf("CUDA driver API=%d devices=%d\n", version, count);
        if (!count) throw std::runtime_error("no CUDA devices");
        bool clean = true;
        for (int i = 0; i < count; ++i) {
            CUdevice gpu; check(cuDeviceGet(&gpu, i));
            char label[128], pci[32];
            check(cuDeviceGetName(label, sizeof(label), gpu)); check(cuDeviceGetPCIBusId(pci, sizeof(pci), gpu));
            printf("GPU %d %s PCI=%s\n", i, label, pci);
            for (auto attr : {CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED, CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED,
                              CU_DEVICE_ATTRIBUTE_HOST_ALLOC_DMA_BUF_SUPPORTED}) {
                int value = -1; const auto r = cuDeviceGetAttribute(&value, attr, gpu);
                printf(" attribute %d=%d (%s)\n", int(attr), value, name(r));
            }
            for (int j = 0; j < count; ++j) if (i != j) {
                CUdevice other; check(cuDeviceGet(&other, j)); int access = 0;
                check(cuDeviceCanAccessPeer(&access, gpu, other)); printf(" CUDA peer %d -> %d: %d\n", i, j, access);
            }
            CUcontext ctx; check(cuDevicePrimaryCtxRetain(&ctx, gpu)); check(cuCtxSetCurrent(ctx));
            constexpr size_t bytes = 64UL << 20;
            CUdeviceptr p; void *host, *back;
            check(cuMemAlloc(&p, bytes)); check(cuMemAllocHost(&host, bytes)); check(cuMemAllocHost(&back, bytes));
            auto words = static_cast<unsigned*>(host);
            for (size_t n = 0; n < bytes / sizeof(unsigned); ++n) words[n] = (n * 2654435761U) ^ (i * 0x9e3779b9U);
            CUstream stream; CUevent begin, end;
            check(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
            check(cuEventCreate(&begin, 0)); check(cuEventCreate(&end, 0));
            check(cuMemcpyHtoDAsync(p, host, bytes, stream)); check(cuStreamSynchronize(stream));
            check(cuEventRecord(begin, stream));
            for (int n = 0; n < 16; ++n) check(cuMemcpyHtoDAsync(p, host, bytes, stream));
            check(cuEventRecord(end, stream)); check(cuEventSynchronize(end));
            float ms; check(cuEventElapsedTime(&ms, begin, end));
            check(cuMemcpyDtoHAsync(back, p, bytes, stream)); check(cuStreamSynchronize(stream));
            if (memcmp(host, back, bytes)) throw std::runtime_error("64 MiB roundtrip mismatch");
            printf(" pinned H2D %.3f GB/s; 64 MiB full-pattern roundtrip PASS\n", bytes * 16 / (ms * 1e6));
            for (unsigned long long flags : {0ULL, 1ULL}) {
                int dmafd = -1;
                const auto r = cuMemGetHandleForAddressRange(&dmafd, p, bytes, CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, flags);
                printf(" VRAM DMA-BUF export flags=%llu: %s\n", flags, name(r));
                if (r == CUDA_SUCCESS) close(dmafd);
            }
            cuEventDestroy(begin); cuEventDestroy(end); cuStreamDestroy(stream);
            cuMemFree(p); cuMemFreeHost(host); cuMemFreeHost(back);
            if (video) clean = capture(video) && clean;
            check(cuDevicePrimaryCtxRelease(gpu));
        }
        return clean ? 0 : 2;
    } catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); return 1; }
}
