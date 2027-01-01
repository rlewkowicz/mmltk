#pragma once
#include <cuda.h>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include "common/system/numa_topology.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "image_types.h"

namespace mmltk::frameworks::gpu {
/// Supply context-bound allocation, transfer and completion operations to image owners.
class ImageCopyBackend {
public:
  /// Pair the backend's context identity with any genuine native CUDA context.
  struct CreatedContext final {
    /// Nonzero backend handle used for subsequent resource operations.
    std::uintptr_t handle{};
    /// CUDA context owning physical storage and streams, null for nonnative implementations.
    CUcontext native{};
  };

  /// Publish callback status and wake the stream owner without issuing GPU work.
  class StreamNotification final {
  public:
    /// Record completion status, invoke the wake function and signal its return despite callback
    /// exceptions.
    void Notify(CUresult status) noexcept;

  private:
    friend class ImageStream;
    /// Wake-only callback installed by the stream owner.
    std::function<void()> wake_;
    /// Driver completion result published for later consumption by the owner.
    std::atomic<CUresult> status_{CUDA_SUCCESS};
    /// Protect the callback's return state during notification and settlement.
    std::mutex return_mutex_;
    /// Wake settlement waiters after the notification callback finishes.
    std::condition_variable returned_;
    /// Mark return from the current wake callback before storage reuse.
    bool completed_ = false;
  };

  /// Allow backend destruction through its shared interface after dependent owners release it.
  virtual ~ImageCopyBackend() = default;
  /// Resolve host placement for the device and optional memory node when supported.
  [[nodiscard]] virtual std::optional<DeviceExecution> ResolveExecution(int device, int numa_node);
  /// Acquire a nonzero context handle under the requested sharing policy.
  [[nodiscard]] virtual CreatedContext CreateContext(int device, DeviceContextMode) = 0;
  /// Release the context according to its creation mode without throwing.
  virtual void DestroyContext(int device, DeviceContextMode, std::uintptr_t context) noexcept = 0;
  /// Make the specified backend context current on the calling thread.
  virtual void BindContext(std::uintptr_t context) = 0;
  /// Create a submission stream owned by the supplied context.
  [[nodiscard]] virtual std::uintptr_t CreateStream(std::uintptr_t context) = 0;
  /// Dispose of a settled stream through its creating context.
  virtual void DestroyStream(std::uintptr_t context, std::uintptr_t stream) noexcept = 0;
  /// Create a completion event associated with the requested context.
  [[nodiscard]] virtual std::uintptr_t CreateEvent(std::uintptr_t context) = 0;
  /// Release the event through its owning context.
  virtual void DestroyEvent(std::uintptr_t context, std::uintptr_t event) noexcept = 0;
  /// Allocate storage for the requested image kind and pixel dimensions.
  [[nodiscard]] virtual ImagePlaneView AllocatePlane(std::uintptr_t context, ImagePlaneKind kind,
                                                     std::uint32_t width, std::uint32_t height) = 0;
  /// Release an allocated plane address through its original context.
  virtual void FreePlane(std::uintptr_t context, CUdeviceptr data) noexcept = 0;
  /// Enqueue zero initialization of the specified plane on the supplied stream.
  virtual void ClearPlane(std::uintptr_t context, std::uintptr_t stream, const ImagePlaneView&) = 0;
  /// Allocate shared pinned staging bytes using the receiver's placement when available.
  [[nodiscard]] virtual std::shared_ptr<void> AllocatePinned(
      std::uintptr_t receiver_context,
      const mmltk::common::system::ExecutionPlacement* receiver_placement, std::size_t bytes) = 0;
  /// Report whether the receiver can read the source device directly.
  [[nodiscard]] virtual bool CanAccessPeer(int receiver, int source) = 0;
  /// Order receiver work after completion of the source event.
  virtual void WaitEvent(std::uintptr_t receiver_context, std::uintptr_t receiver_stream,
                         std::uintptr_t source_event) = 0;
  /// Copy between planes on one physical device, retaining both context identities.
  virtual void CopySameDevice(std::uintptr_t context, std::uintptr_t stream,
                              const ImagePlaneView& destination, std::uintptr_t source_context,
                              const ImagePlaneView& source) = 0;
  /// Transfer a plane between peer devices using the receiver's stream.
  virtual void CopyPeer(std::uintptr_t receiver_context, std::uintptr_t receiver_stream,
                        int receiver_device, const ImagePlaneView& destination,
                        std::uintptr_t source_context, int source_device,
                        const ImagePlaneView& source) = 0;
  /// Read source rows into host storage with the supplied destination byte pitch.
  virtual void CopyDeviceToHost(std::uintptr_t source_context, const ImagePlaneView& source,
                                void* destination, std::size_t destination_pitch) = 0;
  /// Enqueue a pitched host-to-device copy. The caller must retain the source bytes until
  /// completion.
  virtual void CopyHostToDevice(std::uintptr_t receiver_context, std::uintptr_t receiver_stream,
                                const void* source, std::size_t source_pitch,
                                const ImagePlaneView& destination) = 0;
  /// Insert an event after current stream work in the owning context.
  virtual void RecordEvent(std::uintptr_t context, std::uintptr_t stream, std::uintptr_t event) = 0;
  /// Wait for a recorded event and report any execution error.
  virtual void SynchronizeEvent(std::uintptr_t context, std::uintptr_t event) = 0;
  /// Register a success-or-failure notification, throwing without retaining storage on registration
  /// failure. Keep storage alive through callback return and settlement. A callback must leave GPU
  /// resource ownership with the stream owner.
  virtual void NotifyStream(std::uintptr_t context, std::uintptr_t stream, StreamNotification&) = 0;
  /// Report physical completion independently of stream errors.
  using StreamSettlement = ImageStreamSettlement;
  /// Establish whether queued work finished and return any failure without throwing.
  [[nodiscard]] virtual StreamSettlement SettleStream(std::uintptr_t context,
                                                      std::uintptr_t stream) noexcept = 0;
};

/// Obtain the shared production backend for CUDA image operations.
[[nodiscard]] std::shared_ptr<ImageCopyBackend> cuda_image_copy_backend();

/// Share one backend context and its resolved execution placement across image resources.
class DeviceContext final {
public:
  /// Create an isolated context by default. Reject a negative device, missing backend, mismatched
  /// execution device or null backend handle.
  DeviceContext(int device, std::shared_ptr<ImageCopyBackend> backend,
                DeviceContextMode mode = DeviceContextMode::Isolated, int numa_node = -1,
                std::optional<DeviceExecution> execution = {});
  /// Release this reference and destroy the backend context at final ownership release.
  ~DeviceContext();
  /// Share the existing context identity without creating another CUDA context.
  DeviceContext(const DeviceContext&) noexcept = default;
  /// Replace this reference with shared ownership of the supplied context.
  DeviceContext& operator=(const DeviceContext&) noexcept = default;
  /// Transfer context ownership without rebinding the calling thread.
  DeviceContext(DeviceContext&&) noexcept = default;
  /// Drop the old reference and take the source's context state.
  DeviceContext& operator=(DeviceContext&&) noexcept = default;
  /// Return the selected CUDA device ordinal.
  [[nodiscard]] int device() const noexcept;
  /// Borrow the native context handle, possibly null for a backend without CUDA ownership.
  [[nodiscard]] CUcontext native_context() const noexcept;
  /// Require equal devices and identical nonnull native CUDA contexts.
  [[nodiscard]] bool SharesCudaContext(const DeviceContext&) const noexcept;
  /// Compare shared state identity, including the exact backend ownership instance.
  [[nodiscard]] bool operator==(const DeviceContext&) const noexcept = default;
  /// Borrow resolved execution placement while the context lives or return null.
  [[nodiscard]] const DeviceExecution* execution() const noexcept;
  /// Make the owned context current for the calling thread.
  void Bind() const;
  /// Reject mismatched device, sharing mode or explicitly requested backend and locality before
  /// adoption.
  void ValidateSelection(int, const std::shared_ptr<ImageCopyBackend>&, DeviceContextMode,
                         int numa_node, const std::optional<DeviceExecution>&) const;
  /// Reuse this device's context or open the other device's primary context for interoperability.
  [[nodiscard]] DeviceContext OnDevice(int device,
                                       std::optional<DeviceExecution> execution = {}) const;
  /// Create an event under this context for later explicit release.
  [[nodiscard]] std::uintptr_t CreateEvent() const;
  /// Release a nonzero event through this context without propagating errors.
  void DestroyEvent(std::uintptr_t) const noexcept;

private:
  struct State;
  /// Retain backend, placement and context until the final alias is released.
  std::shared_ptr<State> state_;
  friend class ImageBuffer;
  friend class ImageProductBuffer;
  friend class ImageStream;
};
}  // namespace mmltk::frameworks::gpu
