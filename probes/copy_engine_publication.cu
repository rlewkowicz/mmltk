// Standalone Vulkan transfer publication experiment; not NCCL qualification.
// CUDA generates only source-local VRAM and verifies only destination-local VRAM.
// Vulkan copies payload then tail to one imported destination allocation on one
// transfer-only queue. No CUDA foreign mapping, peer reads, or host payload.
// Concurrent receiver polling is an experimental patched-driver property, not
// a portable Vulkan/CUDA external-memory synchronization guarantee.
#include <cuda_runtime.h>
#include "copy_engine_publication_vulkan.h"
#include <sys/ioctl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <thread>

namespace {
constexpr uint32_t kGuardBytes = 4096;
constexpr uint32_t kTailOffset = 2048;
constexpr uint32_t kPoison = 0xa5a5a5a5u;
constexpr uint32_t kThreads = 256;
constexpr uint32_t kMaxSteps = 256;
constexpr uint64_t kKernelBudgetNs = 8000000000ULL;
const char* const kPci[] = {"0000:01:00.0", "0000:09:00.0"};

void cuda_check(cudaError_t result, const char* call) {
    if (result != cudaSuccess) throw std::runtime_error(std::string(call) + ": " + cudaGetErrorString(result));
}
#define PUBLICATION_CUDA(call) cuda_check((call), #call)

struct Options {
    uint32_t bytes = 4 * 1024 * 1024;
    uint32_t steps = 32;
    uint32_t wait_ms = 1000;
    int direction = -1; // Both. 0 = PCI 01:00.0 -> 09:00.0, 1 = reverse.
    bool negative = false;
    bool query_exports = false;
};

struct StepResult {
    uint64_t words_checked;
    uint64_t wrong;
    uint64_t guard_words_checked;
    uint64_t guard_errors;
    uint64_t first_bad_index;
    uint32_t first_bad_actual;
    uint32_t first_bad_expected;
    uint64_t tail_seen;
};
struct alignas(64) ControlWord { uint64_t value; uint64_t reserved[7]; };
struct Control {
    ControlWord ready, ack, receiver_abort, sender_abort;
    uint64_t sender_steps, receiver_steps;
    uint64_t sender_timeouts, receiver_timeouts, sequence_errors;
    StepResult initial;
    StepResult late;
    uint64_t late_completed;
    StepResult steps[kMaxSteps];
};

__device__ __forceinline__ uint64_t now_ns() {
    uint64_t value;
    asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(value));
    return value;
}
__device__ __forceinline__ uint64_t local_tail_load(const uint64_t* ptr) {
    uint64_t value;
    // Same volatile global polling as the default NCCL Simple loadStepValue.
    asm volatile("ld.volatile.global.u64 %0, [%1];" : "=l"(value) : "l"(ptr) : "memory");
    return value;
}
__device__ __forceinline__ uint32_t local_payload_load(const uint32_t* ptr) {
    uint32_t value;
    asm volatile("ld.volatile.global.u32 %0, [%1];" : "=r"(value) : "l"(ptr) : "memory");
    return value;
}
__device__ __forceinline__ uint64_t host_control_load(const uint64_t* ptr) {
    uint64_t value;
    asm volatile("ld.acquire.sys.global.u64 %0, [%1];" : "=l"(value) : "l"(ptr) : "memory");
    return value;
}
__device__ __forceinline__ void host_control_store(uint64_t* ptr, uint64_t value) {
    asm volatile("st.release.sys.global.u64 [%0], %1;" :: "l"(ptr), "l"(value) : "memory");
}
__host__ __device__ uint32_t payload_pattern(uint32_t index, uint32_t step, uint32_t tag) {
    // The high bit stays clear, so every word differs from the poison. The
    // remaining bits vary with index, generation, and the directed GPU pair.
    return ((index * 2654435761u) ^ (step * 2246822519u) ^ tag) & 0x7fffffffu;
}

__device__ int wait_local(const uint64_t* tail, uint64_t expected, Control* control,
                         uint64_t wait_ns, uint64_t kernel_start, uint64_t* tail_seen) {
    const uint64_t start = now_ns();
    for (;;) {
        if (host_control_load(&control->sender_abort.value)) return 2;
        const uint64_t now = now_ns();
        if (now - start >= wait_ns || now - kernel_start >= kKernelBudgetNs) return 1;
        const uint64_t observed = local_tail_load(tail);
        *tail_seen = observed;
        if (observed == expected) return 0;
        if (observed > expected) return 3;
        __nanosleep(256);
    }
}

// Cooperative full owner-side verification. All loads below are from the
// owner's own CUDA mapping; none use the sender's foreign mapping.
__device__ void verify_local(const uint32_t* base, uint32_t words, uint32_t step,
                             uint32_t tag, StepResult* result) {
    __shared__ uint32_t wrong, guard_errors, first_bad, bad_actual, bad_expected;
    if (threadIdx.x == 0) {
        wrong = 0;
        guard_errors = 0;
        first_bad = UINT32_MAX;
        bad_actual = 0;
        bad_expected = 0;
    }
    __syncthreads();
    const uint32_t* payload = base + kGuardBytes / 4;
    uint32_t local_wrong = 0, local_guards = 0;
    for (uint32_t i = threadIdx.x; i < words; i += blockDim.x) {
        const uint32_t observed = local_payload_load(payload + i);
        const uint32_t expected = step ? payload_pattern(i, step, tag) : kPoison;
        if (observed != expected) {
            ++local_wrong;
            if (atomicCAS(&first_bad, UINT32_MAX, i) == UINT32_MAX) {
                bad_actual = observed;
                bad_expected = expected;
            }
        }
    }
    for (uint32_t i = threadIdx.x; i < kGuardBytes / 4; i += blockDim.x) {
        if (i != kTailOffset / 4 && i != kTailOffset / 4 + 1)
            local_guards += local_payload_load(base + i) != kPoison;
        local_guards += local_payload_load(payload + words + i) != kPoison;
    }
    atomicAdd(&wrong, local_wrong);
    atomicAdd(&guard_errors, local_guards);
    __syncthreads();
    if (threadIdx.x == 0) {
        result->words_checked = words;
        result->wrong = wrong;
        result->guard_words_checked = 2 * (kGuardBytes / 4) - 2;
        result->guard_errors = guard_errors;
        result->first_bad_index = first_bad;
        result->first_bad_actual = bad_actual;
        result->first_bad_expected = bad_expected;
    }
    __syncthreads();
}

__global__ void receiver_kernel(uint32_t* own, uint32_t words, uint32_t steps, uint32_t tag,
                                Control* control, uint64_t wait_ns, bool negative) {
    const uint64_t start = now_ns();
    const uint64_t* tail = reinterpret_cast<const uint64_t*>(reinterpret_cast<const char*>(own) + kTailOffset);
    __shared__ int status;
    verify_local(own, words, 0, tag, &control->initial);
    if (threadIdx.x == 0) {
        control->initial.tail_seen = local_tail_load(tail);
        status = control->initial.wrong || control->initial.guard_errors || control->initial.tail_seen ? 3 : 0;
        if (status) host_control_store(&control->receiver_abort.value, 1);
        else host_control_store(&control->ready.value, 1);
    }
    __syncthreads();
    if (status) return;
    for (uint32_t step = 1; step <= steps; ++step) {
        if (threadIdx.x == 0) {
            status = wait_local(tail, step, control, wait_ns, start, &control->steps[step - 1].tail_seen);
            if (status) {
                control->receiver_timeouts += status == 1;
                control->sequence_errors += status == 3;
                host_control_store(&control->receiver_abort.value, 1);
            }
        }
        __syncthreads();
        if (status) return;
        verify_local(own, words, step, tag, &control->steps[step - 1]);
        if (threadIdx.x == 0) {
            control->receiver_steps = step;
            // The writer cannot reuse this generation until every local word
            // and both guards have been inspected. This is control traffic.
            host_control_store(&control->ack.value, step);
        }
        __syncthreads();
    }
    if (negative) {
        // The expected stale result above is final. Independently confirm the
        // withheld writes arrived before either side releases the allocation.
        if (threadIdx.x == 0) {
            status = wait_local(tail, 2, control, wait_ns, start, &control->late.tail_seen);
            if (status) {
                control->receiver_timeouts += status == 1;
                control->sequence_errors += status == 3;
                host_control_store(&control->receiver_abort.value, 1);
            }
        }
        __syncthreads();
        if (status) return;
        verify_local(own, words, 1, tag, &control->late);
        if (threadIdx.x == 0) {
            control->late_completed = 1;
            host_control_store(&control->ack.value, 2);
        }
        __syncthreads();
    }
}

// This pointer is the LOCAL source allocation's DRM/RM import. The destination
// allocation has no CUDA mapping on this GPU. Tail bytes are generated here,
// then copied by the same Vulkan queue as payload; the host never stages them.
__global__ void source_pattern_kernel(uint32_t* local, uint32_t words, uint32_t step,
                                      uint32_t tag, uint64_t tail_value) {
    uint32_t* payload = local + kGuardBytes / 4;
    for (uint32_t i = threadIdx.x; i < words; i += blockDim.x)
        payload[i] = payload_pattern(i, step, tag);
    __syncthreads();
    if (threadIdx.x == 0) {
        __threadfence_system();
        *reinterpret_cast<uint64_t*>(reinterpret_cast<char*>(local) + kTailOffset) = tail_value;
    }
}

// Exact ioctl layout/import sequence used by the pinned fork's
// vramshareCudaImport (vramshare.cc:504-615). No foreign reads are performed.
struct DrmPrimeHandle { uint32_t handle, flags; int32_t fd; };
struct DrmGemClose { uint32_t handle, pad; };
struct NvDrmExportDmabufMemory { uint32_t handle, pad; uint64_t nvkmsParamsPtr, nvkmsParamsSize; };
struct NvKmsExportMemoryParams { int memFd; };
struct NvDrmIdentifyObject { uint32_t handle, object_type; };
static_assert(sizeof(DrmPrimeHandle) == 12 && sizeof(DrmGemClose) == 8, "DRM ioctl ABI mismatch");
static_assert(sizeof(NvDrmExportDmabufMemory) == 24 && sizeof(NvKmsExportMemoryParams) == 4 &&
              sizeof(NvDrmIdentifyObject) == 8, "NVIDIA ioctl ABI mismatch");
#define PUBLICATION_PRIME_IMPORT _IOWR('d', 0x2e, DrmPrimeHandle)
#define PUBLICATION_GEM_CLOSE _IOW('d', 0x09, DrmGemClose)
#define PUBLICATION_RM_EXPORT_LOCAL _IOWR('d', 0x40 + 0x09, NvDrmExportDmabufMemory)
#define PUBLICATION_IDENTIFY _IOWR('d', 0x40 + 0x0e, NvDrmIdentifyObject)

struct LocalMapping {
    int device = -1;
    int render_fd = -1;
    uint32_t gem = 0;
    cudaExternalMemory_t external = nullptr;
    uint32_t* pointer = nullptr;

    void map_fd(int fd, size_t whole, size_t bytes, bool dedicated) {
        cudaExternalMemoryHandleDesc description{};
        description.type = cudaExternalMemoryHandleTypeOpaqueFd;
        description.handle.fd = fd;
        description.size = whole;
        description.flags = dedicated ? cudaExternalMemoryDedicated : 0;
        const cudaError_t imported = cudaImportExternalMemory(&external, &description);
        if (imported != cudaSuccess) { ::close(fd); cuda_check(imported, "cudaImportExternalMemory"); }
        cudaExternalMemoryBufferDesc buffer{};
        buffer.size = bytes;
        PUBLICATION_CUDA(cudaExternalMemoryGetMappedBuffer(reinterpret_cast<void**>(&pointer), external, &buffer));
    }
    void drm_rm(int ordinal, const std::string& pci, int dmafd, size_t bytes) {
        device = ordinal;
        PUBLICATION_CUDA(cudaSetDevice(device));
        DIR* directory = opendir("/sys/class/drm");
        if (!directory) throw std::runtime_error("Cannot inspect /sys/class/drm");
        while (dirent* entry = readdir(directory)) {
            if (strncmp(entry->d_name, "renderD", 7)) continue;
            char real[PATH_MAX];
            if (!realpath((std::string("/sys/class/drm/") + entry->d_name + "/device").c_str(), real)) continue;
            const char* last = strrchr(real, '/');
            if (last && pci == last + 1) {
                render_fd = ::open((std::string("/dev/dri/") + entry->d_name).c_str(), O_RDWR | O_CLOEXEC);
                break;
            }
        }
        closedir(directory);
        if (render_fd < 0) throw std::runtime_error("No usable render node for " + pci);
        DrmPrimeHandle prime{0, 0, dmafd};
        if (ioctl(render_fd, PUBLICATION_PRIME_IMPORT, &prime) < 0)
            throw std::runtime_error(std::string("PRIME_FD_TO_HANDLE: ") + strerror(errno));
        gem = prime.handle;
        // Pinned patched 620.73.04 nvidia-drm-gem.c returns the original NVKMS
        // object for an own-GPU vidmem import; foreign imports attach as DMABUF.
        // Query its type and use the matching ioctl, never speculative fallback.
        NvDrmIdentifyObject identity{gem, 0x7fffffffu};
        if (ioctl(render_fd, PUBLICATION_IDENTIFY, &identity) < 0)
            throw std::runtime_error(std::string("NVIDIA_GEM_IDENTIFY_OBJECT: ") + strerror(errno));
        const uint32_t expected_type = 0; // Local NVKMS object; never a foreign CUDA import.
        if (identity.object_type != expected_type)
            throw std::runtime_error("Unexpected GEM object type for the selected local/foreign import");
        printf("PUBLICATION_MAPPING pci=%s kind=%s gem_type=%u\n", pci.c_str(),
               "local_drm_rm", identity.object_type);
        const int rmfd = ::open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
        if (rmfd < 0) throw std::runtime_error(std::string("open /dev/nvidiactl: ") + strerror(errno));
        NvKmsExportMemoryParams params{rmfd};
        NvDrmExportDmabufMemory exports{gem, 0, reinterpret_cast<uint64_t>(&params), sizeof params};
        const unsigned long export_ioctl = PUBLICATION_RM_EXPORT_LOCAL;
        if (ioctl(render_fd, export_ioctl, &exports) < 0) {
            const int saved = errno;
            ::close(rmfd);
            throw std::runtime_error(std::string("NVIDIA_GEM_EXPORT_NVKMS_MEMORY: ") + strerror(saved));
        }
        const off_t whole = lseek(dmafd, 0, SEEK_END);
        (void)lseek(dmafd, 0, SEEK_SET);
        if (whole < static_cast<off_t>(bytes)) {
            ::close(rmfd);
            throw std::runtime_error("DMA-BUF length missing or shorter than the requested mapping");
        }
        map_fd(rmfd, static_cast<size_t>(whole), bytes, false);
    }
    void close() {
        if (device >= 0) PUBLICATION_CUDA(cudaSetDevice(device));
        if (pointer) PUBLICATION_CUDA(cudaFree(pointer));
        pointer = nullptr;
        if (external) PUBLICATION_CUDA(cudaDestroyExternalMemory(external));
        external = nullptr;
        if (gem) {
            DrmGemClose close_gem{gem, 0};
            if (ioctl(render_fd, PUBLICATION_GEM_CLOSE, &close_gem) < 0)
                throw std::runtime_error(std::string("GEM_CLOSE: ") + strerror(errno));
            gem = 0;
        }
        if (render_fd >= 0) {
            if (::close(render_fd)) throw std::runtime_error("close render fd failed");
            render_fd = -1;
        }
    }
};

struct Resources {
    CopyEngineVk owner_arena, source_arena;
    LocalMapping owner, source;
    cudaStream_t owner_stream = nullptr, source_stream = nullptr;
    Control* host = nullptr;
    int owner_dmafd = -1, source_dmafd = -1;
    bool owner_active = false, source_active = false;
    bool closed = false;
    std::chrono::steady_clock::time_point deadline{};

    Resources() {
        publication_progress.vulkan_submitted = false;
        publication_progress.cuda_submitted = false;
        publication_progress.allocation_created = false;
        publication_progress.cleanup_complete = false;
    }
    void close() {
        if (owner_active || source_active) publication_unsafe("CUDA work did not reach confirmed completion");
        source.close();
        owner.close();
        if (source_stream) {
            PUBLICATION_CUDA(cudaSetDevice(source.device));
            PUBLICATION_CUDA(cudaStreamDestroy(source_stream));
            source_stream = nullptr;
        }
        if (owner_stream) {
            PUBLICATION_CUDA(cudaSetDevice(owner.device));
            PUBLICATION_CUDA(cudaStreamDestroy(owner_stream));
            owner_stream = nullptr;
        }
        if (host) { PUBLICATION_CUDA(cudaFreeHost(host)); host = nullptr; }
        if (source_dmafd >= 0) {
            if (::close(source_dmafd)) throw std::runtime_error("close source DMA_BUF failed");
            source_dmafd = -1;
        }
        if (owner_dmafd >= 0) {
            if (::close(owner_dmafd)) throw std::runtime_error("close owner DMA_BUF failed");
            owner_dmafd = -1;
        }
        // The foreign Vulkan import must be destroyed before its owner memory.
        source_arena.close();
        owner_arena.close();
        closed = true;
        publication_progress.cleanup_complete = true;
    }
    ~Resources() {
        if (closed) return;
        try { close(); }
        catch (const std::exception& error) { publication_unsafe(error.what()); }
    }
};

uint64_t load_control(const uint64_t* address) {
    return __atomic_load_n(address, __ATOMIC_ACQUIRE);
}
void abort_sender(Resources& resource, bool timeout, bool sequence = false) {
    resource.host->sender_timeouts += timeout;
    // sequence_errors is receiver-owned while its kernel runs. Keep the host
    // violation in a separate abort value rather than racing a shared counter.
    __atomic_store_n(&resource.host->sender_abort.value, sequence ? 2ULL : 1ULL, __ATOMIC_RELEASE);
}

bool wait_control(Resources& resource, const uint64_t* value, uint64_t expected, uint32_t wait_ms) {
    const auto deadline = std::min(resource.deadline,
        std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms));
    for (;;) {
        if (load_control(&resource.host->receiver_abort.value)) { abort_sender(resource, false); return false; }
        const uint64_t observed = load_control(value);
        if (observed == expected) return true;
        if (observed > expected) { abort_sender(resource, false, true); return false; }
        if (std::chrono::steady_clock::now() >= deadline) { abort_sender(resource, true); return false; }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}

// Query loops replace all CUDA synchronize calls. Timeout never frees memory
// beneath work of unknown completion; the outer watchdog then owns recovery.
void wait_source(Resources& resource) {
    PUBLICATION_CUDA(cudaSetDevice(resource.source.device));
    const auto deadline = std::min(resource.deadline,
        std::chrono::steady_clock::now() + std::chrono::seconds(2));
    while (resource.source_active) {
        const auto status = cudaStreamQuery(resource.source_stream);
        if (status == cudaSuccess) { resource.source_active = false; return; }
        if (status != cudaErrorNotReady) publication_unsafe(cudaGetErrorString(status));
        if (std::chrono::steady_clock::now() >= deadline)
            publication_unsafe("Source-local CUDA generation exceeded bounded host wait");
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}
void wait_receiver(Resources& resource) {
    PUBLICATION_CUDA(cudaSetDevice(resource.owner.device));
    while (resource.owner_active) {
        const auto status = cudaStreamQuery(resource.owner_stream);
        if (status == cudaSuccess) { resource.owner_active = false; return; }
        if (status != cudaErrorNotReady) publication_unsafe(cudaGetErrorString(status));
        if (std::chrono::steady_clock::now() >= resource.deadline)
            publication_unsafe("Receiver CUDA completion exceeded 12-second host bound");
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}

void generate_source(Resources& resource, uint32_t words, uint32_t step, uint32_t tag, uint64_t tail) {
    PUBLICATION_CUDA(cudaSetDevice(resource.source.device));
    publication_progress.phase = "source_local_pattern";
    publication_progress.cuda_submitted = true;
    publication_progress.any_work_submitted = true;
    resource.source_active = true;
    source_pattern_kernel<<<1, kThreads, 0, resource.source_stream>>>(resource.source.pointer, words, step, tag, tail);
    PUBLICATION_CUDA(cudaGetLastError());
    wait_source(resource);
}

bool run_direction(const Options& options, const int* ordinals, int direction) {
    const int source = direction, destination = 1 - direction;
    const uint32_t tag = direction ? 0x19745b03u : 0x4738c2d1u;
    publication_progress.source_pci = kPci[source];
    publication_progress.destination_pci = kPci[destination];
    publication_progress.phase = "vulkan_open";
    Resources resource;
    printf("PUBLICATION_START source_pci=%s destination_pci=%s bytes=%u steps=%u negative_control=%s transport=vulkan_copy_engine\n",
           kPci[source], kPci[destination], options.bytes, options.steps, options.negative ? "true" : "false");
    resource.owner_arena.open(kPci[destination]);
    resource.source_arena.open(kPci[source]);
    resource.owner_arena.allocate(options.bytes + 2 * kGuardBytes);
    resource.source_arena.allocate(options.bytes + 2 * kGuardBytes);
    publication_progress.phase = "dmabuf_exports";
    resource.owner_dmafd = resource.owner_arena.export_fd(VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
    resource.source_dmafd = resource.source_arena.export_fd(VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
    publication_progress.phase = "local_cuda_imports";
    resource.owner.drm_rm(ordinals[destination], kPci[destination], resource.owner_dmafd, resource.owner_arena.buffer_bytes);
    resource.source.drm_rm(ordinals[source], kPci[source], resource.source_dmafd, resource.source_arena.buffer_bytes);
    publication_progress.phase = "foreign_vulkan_import";
    resource.source_arena.import_peer(resource.owner_dmafd, resource.owner_arena.buffer_bytes,
                                     resource.owner_arena.allocation_bytes, resource.owner_arena.dedicated);
    // Every import/capability check precedes the first GPU submission.
    publication_progress.phase = "vulkan_initialize";
    resource.owner_arena.initialize(kPoison, kTailOffset);
    resource.source_arena.initialize(kPoison, kTailOffset);
    publication_progress.phase = "vulkan_initial_release";
    resource.owner_arena.handoff(true, VK_QUEUE_FAMILY_FOREIGN_EXT);
    resource.source_arena.handoff(true, VK_QUEUE_FAMILY_EXTERNAL);
    printf("PUBLICATION_ALLOCATION owner_pci=%s bytes=%llu allocation_bytes=%llu memory_flags=%u dedicated=%s owner_mapping=local_drm_rm export_types=512\n",
           kPci[destination], static_cast<unsigned long long>(resource.owner_arena.buffer_bytes),
           static_cast<unsigned long long>(resource.owner_arena.allocation_bytes), resource.owner_arena.memory_flags,
           resource.owner_arena.dedicated ? "true" : "false");
    printf("PUBLICATION_COPY_PATH source_pci=%s source_memory_flags=%u foreign_import_memory_flags=%u queue_family=%u queue_flags=%u payload_then_tail=true same_queue=true same_destination_allocation=true\n",
           kPci[source], resource.source_arena.memory_flags, resource.source_arena.peer_memory_flags,
           resource.source_arena.family, resource.source_arena.queue_flags);
    publication_progress.phase = "control_and_stream_setup";
    PUBLICATION_CUDA(cudaHostAlloc(reinterpret_cast<void**>(&resource.host), sizeof(Control),
                                  cudaHostAllocPortable | cudaHostAllocMapped));
    memset(resource.host, 0, sizeof(Control));
    Control* owner_control = nullptr;
    cudaFuncAttributes attributes{};
    PUBLICATION_CUDA(cudaSetDevice(ordinals[source]));
    PUBLICATION_CUDA(cudaStreamCreateWithFlags(&resource.source_stream, cudaStreamNonBlocking));
    PUBLICATION_CUDA(cudaFuncGetAttributes(&attributes, source_pattern_kernel));
    PUBLICATION_CUDA(cudaSetDevice(ordinals[destination]));
    PUBLICATION_CUDA(cudaHostGetDevicePointer(reinterpret_cast<void**>(&owner_control), resource.host, 0));
    PUBLICATION_CUDA(cudaStreamCreateWithFlags(&resource.owner_stream, cudaStreamNonBlocking));
    PUBLICATION_CUDA(cudaFuncGetAttributes(&attributes, receiver_kernel));
    puts("PUBLICATION_KERNELS_READY");
    const uint64_t wait_ns = static_cast<uint64_t>(options.wait_ms) * 1000000ULL;
    resource.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    resource.source_arena.deadline = resource.deadline;
    resource.owner_arena.deadline = resource.deadline;
    publication_progress.phase = "receiver_kernel_launch";
    publication_progress.cuda_submitted = true;
    publication_progress.any_work_submitted = true;
    resource.owner_active = true;
    receiver_kernel<<<1, kThreads, 0, resource.owner_stream>>>(resource.owner.pointer, options.bytes / 4,
        options.steps, tag, owner_control, wait_ns, options.negative);
    PUBLICATION_CUDA(cudaGetLastError());
    if (wait_control(resource, &resource.host->ready.value, 1, options.wait_ms)) {
        for (uint32_t step = 1; step <= options.steps; ++step) {
            if (load_control(&resource.host->receiver_abort.value)) { abort_sender(resource, false); break; }
            generate_source(resource, options.bytes / 4, step, tag, step);
            publication_progress.phase = options.negative ? "early_tail_copy" : "payload_then_tail_copy";
            resource.source_arena.publish(kGuardBytes, options.bytes, kTailOffset, !options.negative);
            if (!wait_control(resource, &resource.host->ack.value, step, options.wait_ms)) break;
            if (options.negative) {
                // The receiver has finished checking all poison words. Only
                // now allow CE payload writes, then a new tail value of two.
                generate_source(resource, options.bytes / 4, 1, tag, 2);
                publication_progress.phase = "late_payload_then_tail_copy";
                resource.source_arena.publish(kGuardBytes, options.bytes, kTailOffset, true);
                if (!wait_control(resource, &resource.host->ack.value, 2, options.wait_ms)) break;
            }
            resource.host->sender_steps = step;
        }
    }
    publication_progress.phase = "cuda_completion";
    wait_receiver(resource);
    // No CPU copy of GPU result fields until the receiver has completed.
    const Control result = *resource.host;
    const uint32_t memory_flags = resource.owner_arena.memory_flags;
    const uint32_t source_memory_flags = resource.source_arena.memory_flags;
    const uint32_t queue_family = resource.source_arena.family;
    const uint32_t queue_flags = resource.source_arena.queue_flags;
    publication_progress.phase = "resource_cleanup";
    resource.close();
    publication_cleanup_evidence();
    uint64_t words = 0, wrong = 0, guards = 0, guard_words = 0;
    uint64_t first_step = 0, first_index = UINT64_MAX;
    uint32_t first_actual = 0, first_expected = 0;
    for (uint32_t i = 0; i < options.steps; ++i) {
        const auto& step = result.steps[i];
        words += step.words_checked;
        wrong += step.wrong;
        guards += step.guard_errors;
        guard_words += step.guard_words_checked;
        if (step.wrong && !first_step) {
            first_step = i + 1;
            first_index = step.first_bad_index;
            first_actual = step.first_bad_actual;
            first_expected = step.first_bad_expected;
        }
        printf("PUBLICATION_STEP {\"source_pci\":\"%s\",\"destination_pci\":\"%s\",\"step\":%u,"
               "\"words_checked\":%llu,\"wrong\":%llu,\"guard_errors\":%llu,\"tail_seen\":%llu}\n",
               kPci[source], kPci[destination], i + 1, static_cast<unsigned long long>(step.words_checked),
               static_cast<unsigned long long>(step.wrong), static_cast<unsigned long long>(step.guard_errors),
               static_cast<unsigned long long>(step.tail_seen));
    }
    const uint64_t timeouts = result.sender_timeouts + result.receiver_timeouts;
    const bool complete = result.sender_steps == options.steps && result.receiver_steps == options.steps &&
        words == static_cast<uint64_t>(options.bytes / 4) * options.steps &&
        guard_words == static_cast<uint64_t>(2 * (kGuardBytes / 4) - 2) * options.steps &&
        !result.initial.wrong && !result.initial.guard_errors && !result.initial.tail_seen &&
        result.initial.words_checked == options.bytes / 4 && !timeouts && !result.sequence_errors &&
        !result.sender_abort.value && !result.receiver_abort.value && !guards;
    const bool late_ok = result.late_completed == 1 && result.late.words_checked == options.bytes / 4 &&
        result.late.guard_words_checked == 2 * (kGuardBytes / 4) - 2 && result.late.wrong == 0 &&
        result.late.guard_errors == 0 && result.late.tail_seen == 2;
    const bool pass = complete && (options.negative ? wrong == words && wrong != 0 && first_actual == kPoison && late_ok : wrong == 0);
    printf("PUBLICATION_RESULT {\"source_pci\":\"%s\",\"destination_pci\":\"%s\",\"bytes_per_step\":%u,"
           "\"steps_expected\":%u,\"steps_completed\":%llu,\"sender_steps_completed\":%llu,\"words_checked\":%llu,"
           "\"wrong\":%llu,\"guard_errors\":%llu,\"guard_words_checked\":%llu,\"timeouts\":%llu,"
           "\"sequence_errors\":%llu,\"initial_wrong\":%llu,\"initial_guard_errors\":%llu,"
           "\"initial_words_checked\":%llu,\"initial_tail\":%llu,\"sender_abort\":%llu,\"receiver_abort\":%llu,"
           "\"initial_guard_words_checked\":%llu,\"late_completed\":%llu,\"late_words_checked\":%llu,"
           "\"late_wrong\":%llu,\"late_guard_words_checked\":%llu,\"late_guard_errors\":%llu,\"late_tail\":%llu,"
           "\"first_bad_step\":%llu,\"first_bad_index\":%llu,\"first_bad_actual\":%u,\"first_bad_expected\":%u,"
           "\"memory_flags\":%u,\"negative_control\":%s,\"peer_reads\":false,\"host_payload\":false,"
           "\"tail_location\":\"receiver_vram_same_allocation\",\"tail_load\":\"volatile\",\"transport\":\"vulkan_copy_engine\","
           "\"owner_mapping\":\"local_drm_rm\",\"sender_mapping\":\"vulkan_dma_buf\",\"vulkan_export_types\":512,"
           "\"source_memory_flags\":%u,\"queue_family\":%u,\"queue_flags\":%u,\"same_queue\":true,\"same_destination_allocation\":true,\"cleanup_complete\":true,\"accepted\":%s}\n",
           kPci[source], kPci[destination], options.bytes, options.steps,
           static_cast<unsigned long long>(result.receiver_steps), static_cast<unsigned long long>(result.sender_steps),
           static_cast<unsigned long long>(words), static_cast<unsigned long long>(wrong),
           static_cast<unsigned long long>(guards), static_cast<unsigned long long>(guard_words),
           static_cast<unsigned long long>(timeouts), static_cast<unsigned long long>(result.sequence_errors),
           static_cast<unsigned long long>(result.initial.wrong), static_cast<unsigned long long>(result.initial.guard_errors),
           static_cast<unsigned long long>(result.initial.words_checked), static_cast<unsigned long long>(result.initial.tail_seen),
           static_cast<unsigned long long>(result.sender_abort.value), static_cast<unsigned long long>(result.receiver_abort.value),
           static_cast<unsigned long long>(result.initial.guard_words_checked), static_cast<unsigned long long>(result.late_completed),
           static_cast<unsigned long long>(result.late.words_checked), static_cast<unsigned long long>(result.late.wrong),
           static_cast<unsigned long long>(result.late.guard_words_checked), static_cast<unsigned long long>(result.late.guard_errors),
           static_cast<unsigned long long>(result.late.tail_seen),
           static_cast<unsigned long long>(first_step), static_cast<unsigned long long>(first_index), first_actual, first_expected,
           memory_flags, options.negative ? "true" : "false", source_memory_flags, queue_family, queue_flags, pass ? "true" : "false");
    return pass;
}

uint32_t number(const char* text, const char* name) {
    if (!text[0] || text[0] == '-') throw std::runtime_error(std::string("Invalid ") + name);
    char* end = nullptr;
    errno = 0;
    const unsigned long value = strtoul(text, &end, 10);
    if (errno || *end || value > UINT32_MAX) throw std::runtime_error(std::string("Invalid ") + name);
    return static_cast<uint32_t>(value);
}
Options parse(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--negative-control") options.negative = true;
        else if (argument == "--query-exports") options.query_exports = true;
        else if (argument == "--help") {
            puts("Usage: copy-engine-publication [--bytes N] [--steps N] [--wait-ms N] [--direction both|0to1|1to0] [--negative-control]\n"
                 "Default: both directions, 4194304 bytes, 32 steps, 1000 ms wait bound.\n"
                 "0 = PCI 0000:01:00.0; 1 = PCI 0000:09:00.0. Negative control always uses one step.\n"
                 "Bytes: 4..16777216, multiple of four. Steps: 1..256. Wait: 1..2000 ms.\n"
                 "Requires an external watchdog; GPU/driver lockups cannot be bounded by a CUDA loop.\n"
                 "Exit 0 = requested diagnostic accepted; 1 = verification failed; 2 = setup/arguments failed; 4 = unsafe/incomplete cleanup.\n"
                 "Negative-control exit 0 means deliberate stale publication was detected, never normal qualification.");
            puts("--query-exports only reports physical-device export properties for transfer-only and storage usages; no allocation or GPU submission.");
            std::exit(0);
        } else {
            if (++i == argc) throw std::runtime_error("Missing value for " + argument);
            if (argument == "--bytes") options.bytes = number(argv[i], "bytes");
            else if (argument == "--steps") options.steps = number(argv[i], "steps");
            else if (argument == "--wait-ms") options.wait_ms = number(argv[i], "wait-ms");
            else if (argument == "--direction") {
                const std::string direction = argv[i];
                if (direction == "both") options.direction = -1;
                else if (direction == "0to1") options.direction = 0;
                else if (direction == "1to0") options.direction = 1;
                else throw std::runtime_error("Invalid direction");
            } else throw std::runtime_error("Unknown argument " + argument);
        }
    }
    if (!options.bytes || options.bytes > 16 * 1024 * 1024 || options.bytes % 4)
        throw std::runtime_error("bytes must be 4..16777216 and a multiple of four");
    if (!options.steps || options.steps > kMaxSteps) throw std::runtime_error("steps must be 1..256");
    if (!options.wait_ms || options.wait_ms > 2000) throw std::runtime_error("wait-ms must be 1..2000");
    if (options.negative) options.steps = 1;
    return options;
}
} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        const Options options = parse(argc, argv); // --help / invalid args do not initialize CUDA.
        if (options.query_exports) {
            for (int target = 0; target < 2; ++target) {
                publication_progress.destination_pci = kPci[target];
                publication_progress.phase = "query_only_instance";
                Resources resource;
                resource.owner_arena.open(kPci[target], false);
                publication_progress.phase = "query_only_exports";
                constexpr VkBufferUsageFlags transfers = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                (void)resource.owner_arena.query_exports(kPci[target], transfers);
                (void)resource.owner_arena.query_exports(kPci[target], transfers | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
                resource.close();
                publication_cleanup_evidence();
            }
            puts("PUBLICATION_QUERY_COMPLETE");
            return 0;
        }
        publication_progress.phase = "preflight";
        unsigned long taint = 0;
        std::ifstream tainted("/proc/sys/kernel/tainted");
        if (!(tainted >> taint) || (taint & (1UL << 7))) throw std::runtime_error("Need a readable, clean-Oops kernel state");
        std::string enabled;
        std::ifstream parameter("/sys/module/nvidia_drm/parameters/peer_vidmem_dmabuf");
        parameter >> enabled;
        if (enabled != "Y" && enabled != "1") throw std::runtime_error("peer_vidmem_dmabuf is not active");
        void* library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library) throw std::runtime_error("Cannot open libcuda.so.1");
        Dl_info driver{};
        if (!dladdr(dlsym(library, "cuInit"), &driver) || !driver.dli_fname) throw std::runtime_error("Cannot identify CUDA driver library");
        char driver_path[PATH_MAX];
        if (!realpath(driver.dli_fname, driver_path)) throw std::runtime_error("Cannot resolve CUDA driver library");
        if (strstr(driver_path, "cuda-layer") || strstr(driver_path, "/stubs/") || strstr(driver_path, "/compat/"))
            throw std::runtime_error("Refusing a CUDA adapter/stub/compat driver library");
        printf("PUBLICATION_DRIVER path=%s\n", driver_path);
        int count = 0, ordinals[2] = {-1, -1};
        PUBLICATION_CUDA(cudaGetDeviceCount(&count));
        for (int i = 0; i < count; ++i) {
            char pci[32];
            PUBLICATION_CUDA(cudaDeviceGetPCIBusId(pci, sizeof pci, i));
            for (char* p = pci; *p; ++p) *p = static_cast<char>(tolower(static_cast<unsigned char>(*p)));
            for (int target = 0; target < 2; ++target) if (strcmp(pci, kPci[target]) == 0) ordinals[target] = i;
        }
        for (int target = 0; target < 2; ++target) {
            if (ordinals[target] < 0) throw std::runtime_error(std::string("Missing CUDA GPU at ") + kPci[target]);
            cudaDeviceProp properties{};
            PUBLICATION_CUDA(cudaGetDeviceProperties(&properties, ordinals[target]));
            if (properties.major < 7 || !properties.canMapHostMemory)
                throw std::runtime_error("Need SM70+ and mapped control memory support");
            int ordering = -1, flush = -1;
            if (cudaDeviceGetAttribute(&ordering, cudaDevAttrGPUDirectRDMAWritesOrdering, ordinals[target]) != cudaSuccess)
                (void)cudaGetLastError();
            if (cudaDeviceGetAttribute(&flush, cudaDevAttrGPUDirectRDMAFlushWritesOptions, ordinals[target]) != cudaSuccess)
                (void)cudaGetLastError();
            printf("PUBLICATION_DEVICE pci=%s cuda_ordinal=%d name=%s sm=%d%d rdma_ordering=%d rdma_flush_options=%d\n",
                   kPci[target], ordinals[target], properties.name, properties.major, properties.minor, ordering, flush);
        }
        bool accepted = true;
        unsigned directions = 0;
        for (int direction = 0; direction < 2; ++direction) {
            if (options.direction >= 0 && options.direction != direction) continue;
            accepted = run_direction(options, ordinals, direction) && accepted;
            ++directions;
        }
        dlclose(library);
        if (!accepted) { puts("COPY_ENGINE_PUBLICATION_FAILED cleanup_complete=true"); return 1; }
        printf("PUBLICATION_COMPLETE directions=%u cleanup_complete=true negative_control=%s\n",
               directions, options.negative ? "true" : "false");
        if (options.negative) puts("NEGATIVE_CONTROL_DETECTED");
        else if (directions == 2) puts("COPY_ENGINE_PUBLICATION_PASS");
        else puts("COPY_ENGINE_PUBLICATION_DIRECTION_PASS");
        return 0;
    } catch (const std::exception& error) {
        publication_cleanup_evidence();
        fprintf(stderr, "COPY_ENGINE_PUBLICATION_ERROR %s\n", error.what());
        return 2;
    }
}
