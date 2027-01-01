#include "gdr_buffer_backend.h"
#include "frameworks/gpu/memory/gdr_mapped_buffer.h"
#include <gdrapi.h>
#include "pch_std.h"
#include "frameworks/gpu/cuda/cuda_error.h"

namespace mmltk::frameworks::gpu::detail {
namespace {
/// Classifies unsupported, permission and busy statuses as system errors and reports other GDR
/// failures by number.
void check_gdr(int result, const char* operation) {
  if (result == ENOTSUP || result == ENOSYS || result == EACCES || result == EPERM ||
      result == EBUSY)
    throw std::system_error(result, std::generic_category(), operation);
  if (result != 0)
    throw std::runtime_error(std::string(operation) + ": GDR status " + std::to_string(result));
}

/// Adapts GDRCopy and CUDA driver calls to the mapped buffer's ownership interface.
class NativeGdrBackend final : public GdrBufferBackend {
public:
  /// Queries the calling thread's CUDA driver context and propagates query errors.
  CUcontext current_context() override {
    CUcontext result{};
    ensure_cuda_driver_ok(cuCtxGetCurrent(&result), "get GDR owner context");
    return result;
  }

  /// Pushes the supplied owner onto the calling thread's CUDA context stack.
  void push_context(CUcontext context) override {
    ensure_cuda_driver_ok(cuCtxPushCurrent(context), "bind GDR owner context");
  }

  /// Pops the active context and returns the driver status unchanged.
  int pop_context() noexcept override {
    CUcontext popped{};
    return static_cast<int>(cuCtxPopCurrent(&popped));
  }

  /// Resolves the CUDA device bound to the active thread context.
  int current_device() override {
    CUdevice device{};
    ensure_cuda_driver_ok(cuCtxGetDevice(&device), "get GDR owner device");
    return device;
  }

  /// Opens GDRCopy and distinguishes unsupported transport from other system failures.
  void* open() override {
    auto* handle = gdr_open();
    if (!handle) {
      const int failure = errno;
      if (failure == ENOTSUP)
        throw GdrTransportUnavailable(
            "GDRCopy requires gdrdrv or CUDA 13.3+ DMA-BUF mmap on the selected GPU; omit "
            "--gdrcopy "
            "for H2D");
      throw std::system_error(failure, std::generic_category(), "open GDR backend");
    }
    return handle;
  }

  /// Reads the GDRCopy attribute selecting DMA-BUF memory mapping.
  bool uses_dmabuf(void* handle) override {
    int result{};
    check_gdr(gdr_get_attribute(static_cast<gdr_t>(handle), GDR_ATTR_USING_DMA_BUF_MMAP, &result),
              "query GDR backend");
    return result != 0;
  }

  /// Checks the selected GPU capability and requires driver 13.3 or newer for DMA-BUF mapping.
  void require_device_support(bool dmabuf, int device) override {
    int supported{};
    if (dmabuf) {
      int version{};
      ensure_cuda_driver_ok(cuDriverGetVersion(&version), "query DMA-BUF driver version");
      if (version < 13030)
        throw GdrTransportUnavailable("GDR DMA-BUF mmap requires driver 13.3+");
      ensure_cuda_driver_ok(
          cuDeviceGetAttribute(&supported, CU_DEVICE_ATTRIBUTE_DMA_BUF_MMAP_SUPPORTED, device),
          "query selected device DMA-BUF mmap support");
    } else {
      ensure_cuda_driver_ok(
          cuDeviceGetAttribute(&supported, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED, device),
          "query selected device GPUDirect support");
    }
    if (!supported)
      throw GdrTransportUnavailable("selected GPU does not support the required GDR backend");
  }

  /// Closes the GDRCopy handle and returns the library status.
  int close(void* handle) noexcept override { return gdr_close(static_cast<gdr_t>(handle)); }

  /// Allocates the requested byte count with the current CUDA driver context.
  CUdeviceptr allocate(std::size_t bytes) override {
    CUdeviceptr result{};
    ensure_cuda_driver_ok(cuMemAlloc(&result, bytes), "allocate GDR device storage");
    return result;
  }

  /// Sets the synchronous memory operations attribute on the original device allocation.
  void sync_memops(CUdeviceptr allocation) override {
    unsigned value = 1;
    ensure_cuda_driver_ok(
        cuPointerSetAttribute(&value, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, allocation),
        "enable synchronous memops on original GDR allocation");
  }

  /// Returns the result of freeing the original CUDA address.
  int free(CUdeviceptr allocation) noexcept override {
    return static_cast<int>(cuMemFree(allocation));
  }

  /// Registers the device byte range and returns its native GDR mapping handle.
  std::uintptr_t pin(void* handle, CUdeviceptr data, std::size_t bytes) override {
    gdr_mh_t mapping{};
    check_gdr(gdr_pin_buffer(static_cast<gdr_t>(handle), data, bytes, 0, 0, &mapping),
              "register GDR storage");
    return mapping.h;
  }

  /// Reports the library result for unregistering the pinned mapping.
  int unpin(void* handle, std::uintptr_t mapping) noexcept override {
    return gdr_unpin_buffer(static_cast<gdr_t>(handle), {mapping});
  }

  /// Maps the given byte count into host address space through GDRCopy.
  void* map(void* handle, std::uintptr_t mapping, std::size_t bytes) override {
    void* result{};
    check_gdr(gdr_map(static_cast<gdr_t>(handle), {mapping}, &result, bytes), "map GDR storage");
    return result;
  }

  /// Reads physical mapping bounds and accepts only a recognized active mapping type.
  GdrMappingInfo info(void* handle, std::uintptr_t mapping) override {
    gdr_info_t result{};
    check_gdr(gdr_get_info(static_cast<gdr_t>(handle), {mapping}, &result), "inspect GDR mapping");
    return {.base = result.va,
            .bytes = result.mapped_size,
            .page_size = result.page_size,
            .mapping_type = static_cast<int>(result.mapping_type),
            .mapped = result.mapped != 0 && result.mapping_type > GDR_MAPPING_TYPE_NONE &&
                      result.mapping_type < GDR_MAPPING_TYPE_MAX};
  }

  /// Passes the original host address and byte count back to GDRCopy for unmapping.
  int unmap(void* handle, std::uintptr_t mapping, void* address,
            std::size_t bytes) noexcept override {
    return gdr_unmap(static_cast<gdr_t>(handle), {mapping}, address, bytes);
  }

  /// Uses the mapping-aware host write routine and raises any GDRCopy error.
  void copy(std::uintptr_t mapping, void* destination, const void* source,
            std::size_t bytes) override {
    check_gdr(gdr_copy_to_mapping({mapping}, destination, source, bytes), "copy into GDR mapping");
  }

  /// Creates a CUDA consumer event with timing disabled.
  CUevent create_event() override {
    CUevent event{};
    ensure_cuda_driver_ok(cuEventCreate(&event, CU_EVENT_DISABLE_TIMING),
                          "create GDR consumer event");
    return event;
  }

  /// Records the consumer completion point on the supplied CUDA stream.
  void record_event(CUevent event, CUstream stream) override {
    ensure_cuda_driver_ok(cuEventRecord(event, stream), "record GDR consumption");
  }

  /// Returns false only for a not-ready query and throws on other driver errors.
  bool event_completed(CUevent event) override {
    const auto result = cuEventQuery(event);
    if (result == CUDA_ERROR_NOT_READY)
      return false;
    ensure_cuda_driver_ok(result, "query GDR consumption");
    return true;
  }

  /// Blocks the caller until the recorded consumption completes or the driver reports failure.
  void wait_event(CUevent event) override {
    ensure_cuda_driver_ok(cuEventSynchronize(event), "wait for GDR consumption");
  }

  /// Returns the driver status from destroying the consumer event.
  int destroy_event(CUevent event) noexcept override {
    return static_cast<int>(cuEventDestroy(event));
  }

  /// Drains the current CUDA context after consumption could not be recorded.
  void synchronize_context() override {
    ensure_cuda_driver_ok(cuCtxSynchronize(), "settle unrecorded GDR consumption");
  }
};
}  // namespace

std::shared_ptr<GdrBufferBackend> gdr_buffer_backend() {
  // Immutable adapter, not a shared resource pool or CUDA context.
  static const auto backend = std::make_shared<NativeGdrBackend>();
  return backend;
}
}  // namespace mmltk::frameworks::gpu::detail
