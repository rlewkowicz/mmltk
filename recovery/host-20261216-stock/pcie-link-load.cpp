#include <cuda.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

static void check(CUresult result) {
    if (result == CUDA_SUCCESS) return;
    const char* name = "unknown CUDA error";
    cuGetErrorName(result, &name);
    throw std::runtime_error(name);
}

struct Transfer {
    CUdevice gpu{};
    CUcontext context{};
    CUstream stream{};
    CUdeviceptr device{};
    void* host{};
    ~Transfer() {
        if (stream) cuStreamSynchronize(stream);
        if (device) cuMemFree(device);
        if (host) cuMemFreeHost(host);
        if (stream) cuStreamDestroy(stream);
        if (context) cuDevicePrimaryCtxRelease(gpu);
    }
};

static std::string attribute(const std::string& bdf, const char* name) {
    std::ifstream file("/sys/bus/pci/devices/" + bdf + "/" + name);
    std::string result;
    if (!std::getline(file, result)) throw std::runtime_error("missing PCI link attribute");
    return result;
}

int main(int argc, char** argv) {
    try {
        if (argc != 3) throw std::runtime_error("two verified GPU PCI addresses required");
        check(cuInit(0));
        for (int index = 1; index < argc; ++index) {
            const std::string bdf = argv[index];
            Transfer transfer;
            check(cuDeviceGetByPCIBusId(&transfer.gpu, bdf.c_str()));
            char name[128]{};
            check(cuDeviceGetName(name, sizeof(name), transfer.gpu));
            check(cuDevicePrimaryCtxRetain(&transfer.context, transfer.gpu));
            check(cuCtxSetCurrent(transfer.context));
            constexpr size_t bytes = 64UL << 20;
            check(cuMemAlloc(&transfer.device, bytes));
            check(cuMemAllocHost(&transfer.host, bytes));
            std::memset(transfer.host, 0x6d, bytes);
            check(cuStreamCreate(&transfer.stream, CU_STREAM_NON_BLOCKING));
            const auto start = std::chrono::steady_clock::now();
            double next = 0;
            size_t rounds = 0;
            double seconds = 0;
            do {
                check(cuMemcpyHtoDAsync(transfer.device, transfer.host, bytes, transfer.stream));
                check(cuStreamSynchronize(transfer.stream));
                ++rounds;
                seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                if (seconds >= next) {
                    std::cout << bdf << " seconds=" << seconds
                              << " width=" << attribute(bdf, "current_link_width")
                              << " speed=" << attribute(bdf, "current_link_speed") << std::endl;
                    next = seconds + 0.25;
                }
            } while (seconds < 5.0 && rounds < 10000);
            check(cuMemcpyDtoH(transfer.host, transfer.device, bytes));
            const auto* data = static_cast<const unsigned char*>(transfer.host);
            if (!std::all_of(data, data + bytes, [](unsigned char value) { return value == 0x6d; }))
                throw std::runtime_error("64 MiB roundtrip differs");
            std::cout << name << " " << bdf << " pinned-host-copy-GBps="
                      << static_cast<double>(bytes) * rounds / seconds / 1e9
                      << " roundtrip=passed direct-disk-or-capture-DMA-tested=false" << std::endl;
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "PCIe link check failed: " << error.what() << std::endl;
        return 1;
    }
}
