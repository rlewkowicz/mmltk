#pragma once
#include <cuda.h>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mmltk::frameworks::gpu::detail {
/// Describes the driver-reported mapping used to validate host access to GPU storage.
struct GdrMappingInfo final {
  /// GPU virtual address at the start of the mapped range.
  CUdeviceptr base = 0;
  /// Extent in bytes covered by the driver mapping.
  std::size_t bytes = 0;
  /// Granularity of a mapped device page in bytes.
  std::uint32_t page_size = 0;
  /// Native mapping classification used to describe the active transport.
  int mapping_type = 0;
  /// Confirms that the reported range is actively mapped with a usable type.
  bool mapped = false;
};

// Physical driver boundary, injected by standard ownership/failure tests.
// Acquisition throws; release reports failure without relinquishing ownership.
/// Supplies physical context, mapping and completion operations with throwing acquisition and
/// status-returning cleanup.
class GdrBufferBackend {
public:
  /// Allows an injected driver adapter to be released through this interface.
  virtual ~GdrBufferBackend() = default;
  /// Returns the context currently bound to the caller, possibly null.
  virtual CUcontext current_context() = 0;
  /// Temporarily selects the allocation's owner context for subsequent driver work.
  virtual void push_context(CUcontext) = 0;
  /// Restores the prior context and reports whether restoration succeeded.
  virtual int pop_context() noexcept = 0;
  /// Identifies the active GPU for transport admission.
  virtual int current_device() = 0;
  /// Obtains a transport session or throws when GDR access is unavailable.
  virtual void* open() = 0;
  /// Tells callers which device capability to check for this session.
  virtual bool uses_dmabuf(void*) = 0;
  /// Rejects a GPU that cannot support the session's chosen mapping mechanism.
  virtual void require_device_support(bool dmabuf, int device) = 0;
  /// Returns zero when session ownership has been successfully relinquished.
  virtual int close(void*) noexcept = 0;
  /// Reserves device storage measured in bytes and returns its original address.
  virtual CUdeviceptr allocate(std::size_t) = 0;
  /// Enables synchronization semantics before exposing a device allocation to GDR.
  virtual void sync_memops(CUdeviceptr) = 0;
  /// Reports whether the allocation can be removed from the owner's cleanup state.
  virtual int free(CUdeviceptr) noexcept = 0;
  /// Pins a device range for mapping and returns its registration token.
  virtual std::uintptr_t pin(void*, CUdeviceptr, std::size_t) = 0;
  /// Releases a registration after host unmapping and returns the resulting status.
  virtual int unpin(void*, std::uintptr_t) noexcept = 0;
  /// Returns host access to the requested number of registered bytes.
  virtual void* map(void*, std::uintptr_t, std::size_t) = 0;
  /// Reports the bounds and transport needed to validate a registered mapping.
  virtual GdrMappingInfo info(void*, std::uintptr_t) = 0;
  /// Removes host access and leaves cleanup responsibility with the caller on failure.
  virtual int unmap(void*, std::uintptr_t, void*, std::size_t) noexcept = 0;
  /// Writes host bytes into a destination covered by the supplied registration.
  virtual void copy(std::uintptr_t, void*, const void*, std::size_t) = 0;
  /// Allocates a reusable completion marker for downstream GPU reads.
  virtual CUevent create_event() = 0;
  /// Orders the completion marker after consumer work on a stream.
  virtual void record_event(CUevent, CUstream) = 0;
  /// Checks consumer progress without waiting and propagates query failures.
  virtual bool event_completed(CUevent) = 0;
  /// Waits for recorded reads before allowing another host write.
  virtual void wait_event(CUevent) = 0;
  /// Releases the consumption marker and returns its cleanup status.
  virtual int destroy_event(CUevent) noexcept = 0;
  /// Provides a full owner-context barrier when an event cannot prove consumption.
  virtual void synchronize_context() = 0;
};

/// Returns the shared stateless driver adapter while buffers retain their own physical resources.
[[nodiscard]] std::shared_ptr<GdrBufferBackend> gdr_buffer_backend();
}  // namespace mmltk::frameworks::gpu::detail
