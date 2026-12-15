#pragma once
#include <stop_token>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <optional>
#include <utility>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include <cstddef>
#include <cstdint>
#include <array>
#include <atomic>
#include <functional>
#include <exception>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <stdexcept>
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/frameworks/gpu/image/image_product_retirement.h"
#include "src/frameworks/gpu/image/image_workspace.h"
namespace mmltk::frameworks::gpu {
class ImageCopyBackend {
public:
 struct CreatedContext final {
  std::uintptr_t handle{};
  // Non-null only for storage and streams owned by this native CUDA context.
  CUcontext native{};
 };
 class StreamNotification final {
 public:
  // Backend callback: publish status and wake only. Never call CUDA here.
  void Notify(CUresult status) noexcept;

 private:
  friend class ImageStream;
  std::function<void()> wake_;
  std::atomic<CUresult> status_{CUDA_SUCCESS};
  std::mutex return_mutex_;
  std::condition_variable returned_;
  bool completed_ = false;
 };
 virtual ~ImageCopyBackend() = default;
 [[nodiscard]] virtual std::optional<DeviceExecution> ResolveExecution(int device, int numa_node);
 [[nodiscard]] virtual CreatedContext CreateContext(int device, DeviceContextMode) = 0;
 virtual void DestroyContext(int device, DeviceContextMode, std::uintptr_t context) noexcept = 0;
 virtual void BindContext(std::uintptr_t context) = 0;
 [[nodiscard]] virtual std::uintptr_t CreateStream(std::uintptr_t context) = 0;
 virtual void DestroyStream(std::uintptr_t context, std::uintptr_t stream) noexcept = 0;
 [[nodiscard]] virtual std::uintptr_t CreateEvent(std::uintptr_t context) = 0;
 virtual void DestroyEvent(std::uintptr_t context, std::uintptr_t event) noexcept = 0;
 [[nodiscard]] virtual ImagePlaneView AllocatePlane(std::uintptr_t context, ImagePlaneKind kind, std::uint32_t width, std::uint32_t height) = 0;
 virtual void FreePlane(std::uintptr_t context, CUdeviceptr data) noexcept = 0;
 virtual void ClearPlane(std::uintptr_t context, std::uintptr_t stream, const ImagePlaneView&) = 0;
 [[nodiscard]] virtual std::shared_ptr<void> AllocatePinned(std::uintptr_t receiver_context, const mmltk::common::system::ExecutionPlacement* receiver_placement, std::size_t bytes) = 0;
 [[nodiscard]] virtual bool CanAccessPeer(int receiver, int source) = 0;
 virtual void WaitEvent(std::uintptr_t receiver_context, std::uintptr_t receiver_stream, std::uintptr_t source_event) = 0;
 virtual void CopySameDevice(std::uintptr_t context, std::uintptr_t stream, const ImagePlaneView& destination, std::uintptr_t source_context, const ImagePlaneView& source) = 0;
 virtual void CopyPeer(std::uintptr_t receiver_context, std::uintptr_t receiver_stream, int receiver_device, const ImagePlaneView& destination, std::uintptr_t source_context, int source_device,
  const ImagePlaneView& source) = 0;
 virtual void CopyDeviceToHost(std::uintptr_t source_context, const ImagePlaneView& source, void* destination, std::size_t destination_pitch) = 0;
 virtual void CopyHostToDevice(std::uintptr_t receiver_context, std::uintptr_t receiver_stream, const void* source, std::size_t source_pitch, const ImagePlaneView& destination) = 0;
 virtual void RecordEvent(std::uintptr_t context, std::uintptr_t stream, std::uintptr_t event) = 0;
 virtual void SynchronizeEvent(std::uintptr_t context, std::uintptr_t event) = 0;
 // Terminal notification runs on success and execution/context error.
 // Registration failure throws without retaining the supplied storage.
 // The stream owner retains and reuses storage only after callback return
 // and physical settlement; the callback never releases GPU custody.
 virtual void NotifyStream(std::uintptr_t context, std::uintptr_t stream, StreamNotification&) = 0;
 using StreamSettlement = ImageStreamSettlement;
 [[nodiscard]] virtual StreamSettlement SettleStream(std::uintptr_t context, std::uintptr_t stream) noexcept = 0;
};
[[nodiscard]] std::shared_ptr<ImageCopyBackend> cuda_image_copy_backend();
class DeviceContext final {
public:
 DeviceContext(int device, std::shared_ptr<ImageCopyBackend> backend, DeviceContextMode mode = DeviceContextMode::Isolated, int numa_node = -1, std::optional<DeviceExecution> execution = {});
 ~DeviceContext();
 DeviceContext(const DeviceContext&) noexcept = default;
 DeviceContext& operator=(const DeviceContext&) noexcept = default;
 DeviceContext(DeviceContext&&) noexcept = default;
 DeviceContext& operator=(DeviceContext&&) noexcept = default;
 [[nodiscard]] int device() const noexcept;
 [[nodiscard]] bool SharesCudaContext(const DeviceContext&) const noexcept;
 [[nodiscard]] bool operator==(const DeviceContext&) const noexcept = default;
 [[nodiscard]] const DeviceExecution* execution() const noexcept;
 void Bind() const;
 void ValidateSelection(int, const std::shared_ptr<ImageCopyBackend>&, DeviceContextMode, int numa_node, const std::optional<DeviceExecution>&) const;
 [[nodiscard]] DeviceContext OnDevice(int device, std::optional<DeviceExecution> execution = {}) const;
 [[nodiscard]] std::uintptr_t CreateEvent() const;
 void DestroyEvent(std::uintptr_t) const noexcept;

private:
 struct State;
 std::shared_ptr<State> state_;
 friend class ImageBuffer;
 friend class ImageProductBuffer;
 friend class ImageStream;
};
class BorrowedImageProductReadView;
class ImageProductReadCompletion;
class ImageStream final {
public:
 explicit ImageStream(DeviceContext);
 ~ImageStream();
 ImageStream(const ImageStream&) = delete;
 ImageStream& operator=(const ImageStream&) = delete;
 ImageStream(ImageStream&&) noexcept;
 ImageStream& operator=(ImageStream&&) noexcept;
 void Synchronize();
 void ClearPlane(const ImagePlaneView&);
 // Enqueue the producer dependency; the caller retains the view until its
 // receiver reads settle, including partial submission and exceptions.
 void Await(const BorrowedImageProductReadView&);
 void Await(const BorrowedImageWorkspace&);
 [[nodiscard]] ImageCopyBackend::StreamSettlement Settle() noexcept;
 // Completion event belongs to this stream's retained device context.
 void Record(std::uintptr_t event);
 void AwaitEvent(std::uintptr_t event);
 void Notify(std::function<void()>);
 [[noreturn]] void RethrowAfterSettlement(std::exception_ptr);
 [[nodiscard]] std::uintptr_t native_handle() const noexcept { return stream_; }

private:
 struct NotificationState;
 void Close() noexcept;
 DeviceContext context_;
 std::uintptr_t stream_ = 0U;
 std::exception_ptr settlement_failure_;
 std::shared_ptr<NotificationState> notification_;
 friend class ImageBuffer;
 friend class ImageProductBuffer;
};
// The preimage is an immutable, separately charged patch of a specific
// source generation. Its pointer never serves as a DMA or graphics claim.
struct ImagePreimage final {
 const std::shared_ptr<const void> storage;
 DeviceDmaPool* const pool;
 const DmaGrant original;
 const SourceImageView crop;
 const ImagePlaneView saved;
 ImagePreimage(const ImagePreimage&) = delete;
private:
 friend class ImagePixelHistory;
 ImagePreimage(std::shared_ptr<const void> memory, DeviceDmaPool* owner, DmaGrant grant, SourceImageView view, ImagePlaneView plane)
  : storage(std::move(memory)),pool(owner),original(grant),crop(view),saved(plane) {}
};
// Execution-owner storage. Reused only after settlement of the issuing stream.
class ImageTransferTimer final {
public:
 ImageTransferTimer()=default;
 ImageTransferTimer(const ImageTransferTimer&)=delete;
 ImageTransferTimer& operator=(const ImageTransferTimer&)=delete;
 ~ImageTransferTimer();
 void Begin(ImageTransferProbe,ImagePixelTransfer,std::uint64_t read,std::uint64_t write,std::uintptr_t stream,
  std::uint32_t reserved_root=0,std::uint32_t secondary_resident=0) noexcept;
 void End(std::uintptr_t stream) noexcept;
 void Complete(bool settled) noexcept;
private:
 ImageTransferProbe probe_{};
 ImageTransferSample sample_{};
 cudaEvent_t begin_{},end_{};
 bool started_{},timed_{};
};
class ImagePixelHistory final {
 struct State;
public:
 enum class Snapshot : std::uint8_t { Unavailable, Pending, Ready, Failed };
 using Draw = std::function<void(ImagePlaneView,std::uintptr_t)>;
 using Observe = decltype(ImageSourceBinding::observe_transfer);
 explicit ImagePixelHistory(DeviceContext,std::size_t bytes,std::size_t patch_limit=kDmaSlotBytes);
 ~ImagePixelHistory() noexcept;
 ImagePixelHistory(const ImagePixelHistory&)=delete;
 ImagePixelHistory& operator=(const ImagePixelHistory&)=delete;
 // The rendering owner serializes edit and undo requests.
 // The mutable reader stays with that owner through Finish.
 [[nodiscard]] bool Begin(DmaImageRead&, ImageRegion damage, std::uintptr_t source_ready=0, Observe=nullptr,ImageTransferProbe={});
 [[nodiscard]] bool Finish(DmaImageRead&, const Draw&,std::stop_token cancel={});
 [[nodiscard]] bool Undo(DmaImageRead&);
 [[nodiscard]] Snapshot status() const noexcept;
 [[nodiscard]] bool rolled_back() const noexcept;
 [[nodiscard]] std::size_t resident_bytes() const noexcept;
 [[nodiscard]] std::size_t reserved_bytes() const noexcept;
 [[nodiscard]] std::size_t patch_bytes() const noexcept;
 [[nodiscard]] std::shared_ptr<const ImagePreimage> Original() const noexcept;
 [[nodiscard]] bool Reset() noexcept;
private:
 std::unique_ptr<State> state_;
};
class BorrowedImageReadView final {
public:
 BorrowedImageReadView() noexcept;
 ~BorrowedImageReadView();
 BorrowedImageReadView(const BorrowedImageReadView&) = delete;
 BorrowedImageReadView& operator=(const BorrowedImageReadView&) = delete;
 BorrowedImageReadView(BorrowedImageReadView&&) noexcept;
 BorrowedImageReadView& operator=(BorrowedImageReadView&&) noexcept;
 [[nodiscard]] bool valid() const noexcept;
 [[nodiscard]] int device() const noexcept;
 [[nodiscard]] bool UsesContext(const DeviceContext&) const noexcept;
 [[nodiscard]] DeviceContext context() const;
 [[nodiscard]] std::uint64_t revision() const noexcept;
 [[nodiscard]] ImagePlaneView plane() const noexcept;
 [[nodiscard]] const ImageSourceBinding* source() const noexcept;
 [[nodiscard]] const ImageSourceBinding& binding() const;
 // Terminal receiver custody: retain physical storage, reject future source
 // writes, and release read locks so source shutdown remains finite.
 void Quarantine() noexcept;

private:
 struct Lease;
 explicit BorrowedImageReadView(std::unique_ptr<Lease>) noexcept;
 std::unique_ptr<Lease> lease_;
 friend class ImageBuffer;
 friend class ImageProductBuffer;
 friend class ImageProductReadCompletion;
};
class ImageBuffer final {
public:
 struct State;
 explicit ImageBuffer(DeviceContext);
 ~ImageBuffer();
 ImageBuffer(const ImageBuffer&) = delete;
 ImageBuffer& operator=(const ImageBuffer&) = delete;
 ImageBuffer(ImageBuffer&&) noexcept;
 ImageBuffer& operator=(ImageBuffer&&) noexcept;
 void Write(ImageStream&, ImagePlaneKind, std::uint32_t width, std::uint32_t height, const std::function<void(ImagePlaneView, std::uintptr_t)>&);
 [[nodiscard]] ImageCopyPath CopyFrom(ImageStream&, BorrowedImageReadView);
 [[nodiscard]] BorrowedImageReadView Borrow() const;
 [[nodiscard]] std::uint32_t capacity_width() const noexcept;
 [[nodiscard]] std::uint32_t capacity_height() const noexcept;
 [[nodiscard]] std::size_t staging_capacity_bytes() const noexcept;
 [[nodiscard]] std::uint64_t revision() const noexcept;

private:
 std::shared_ptr<State> state_;
 friend class ImageProductBuffer;
};
enum class ImageProductLayout : std::uint8_t {
 Clean,
 CleanAndSemantic,
};  // CLEANUP-IGNORE: Single-plane and product borrows are separate move-only resource views with different lease
    // ownership.
class BorrowedImageProductReadView final {
public:
 BorrowedImageProductReadView() noexcept;
 ~BorrowedImageProductReadView();
 BorrowedImageProductReadView(const BorrowedImageProductReadView&) = delete;
 BorrowedImageProductReadView& operator=(const BorrowedImageProductReadView&) = delete;
 BorrowedImageProductReadView(BorrowedImageProductReadView&&) noexcept;
 BorrowedImageProductReadView& operator=(BorrowedImageProductReadView&&) noexcept;
 [[nodiscard]] bool valid() const noexcept;
 [[nodiscard]] std::size_t plane_count() const noexcept;
 [[nodiscard]] const BorrowedImageReadView& plane(std::size_t) const;
 [[nodiscard]] BorrowedImageReadView TakePlane(std::size_t) &&;
 void Quarantine() noexcept;

private:
 struct Lease;
 explicit BorrowedImageProductReadView(std::shared_ptr<Lease>) noexcept;
 std::shared_ptr<Lease> lease_;
 std::array<BorrowedImageReadView, 2U> planes_{};
 std::size_t count_ = 0U;
 friend class ImageProductBuffer;
 friend class ImageStream;
 friend class ImageProductReadCompletion;
};
// Converts thread-affine CPU read locks into a receiver-completion access
// count. Construct and destroy on the borrowing thread. Complete may run in
// a GPU host callback: it releases access and notifies availability, but never
// destroys a GPU resource. Retain this owner until receiver work is settled.
class ImageProductReadCompletion final {
public:
 explicit ImageProductReadCompletion(BorrowedImageProductReadView&&);
 ~ImageProductReadCompletion();
 ImageProductReadCompletion(const ImageProductReadCompletion&) = delete;
 ImageProductReadCompletion& operator=(const ImageProductReadCompletion&) = delete;
 void Complete() noexcept;
 void Quarantine() noexcept;
 [[nodiscard]] bool pending() const noexcept;

private:
 void ReleaseAccess() noexcept;
 BorrowedImageProductReadView source_;
 std::atomic_bool pending_{false};
 std::shared_ptr<const std::function<void()>> available_;
};
class ImageProductBuffer final {
public:
 ImageProductBuffer(DeviceContext, ImageProductLayout, std::shared_ptr<ImageProductRetirement> = {});
 ~ImageProductBuffer();
 ImageProductBuffer(const ImageProductBuffer&) = delete;
 ImageProductBuffer& operator=(const ImageProductBuffer&) = delete;
 ImageProductBuffer(ImageProductBuffer&&) = delete;
 ImageProductBuffer& operator=(ImageProductBuffer&&) = delete;
 using ProductSubmit = std::function<void(ImagePlaneView clean, ImagePlaneView semantic, std::uintptr_t stream)>;
 void Publish(ImageStream&, std::uint32_t, std::uint32_t, ProductSubmit);
 using MissingPlaneSubmit = std::function<void(ImagePlaneView, std::uintptr_t stream)>;
 // Optional receiver initialization for planes absent from the source.
 // The initializer joins the same completion boundary as the copied planes.
 [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFrom(ImageStream&, BorrowedImageProductReadView, MissingPlaneSubmit = {}, bool preserve_clean = false);
 [[nodiscard]] BorrowedImageProductReadView Borrow() const;
 [[nodiscard]] BorrowedImageWorkspace BorrowWorkspace() const;
 [[nodiscard]] ImageWorkspaceObservation ObserveWorkspace() const;
 [[nodiscard]] ImageStreamSettlement SettleWorkspace() noexcept;
 [[nodiscard]] ImageProductLayout layout() const noexcept;
 [[nodiscard]] std::uint32_t capacity_width() const noexcept;
 [[nodiscard]] std::uint32_t capacity_height() const noexcept;
 [[nodiscard]] std::size_t staging_capacity_bytes() const noexcept;
 // Physical high-water ownership, including every plane, irrespective of
 // the selected logical extent or product revision.
 [[nodiscard]] ImageStorageFootprint StorageFootprint() const noexcept;
 [[nodiscard]] std::uint64_t revision() const noexcept;

private:
 friend class ImageWorkspace;
 // Workspace-only transfer storage may contain pixels only inside coverage.
 // Its lifetime borrow never escapes the workspace finalization boundary.
 [[nodiscard]] BorrowedImageProductReadView CopyDisplayFrom(ImageStream&, BorrowedImageProductReadView, ImageWorkspaceCoverage);
 void AdoptExternalPlane(std::shared_ptr<void> custody, std::size_t bytes, ImagePlaneView);
 friend class ImageProductPool;
 [[nodiscard]] bool ConfigureWorkspace(std::shared_ptr<ImageWorkspace>, ImageWorkspaceFinalize);
 [[nodiscard]] bool DetachWorkspace(ImageStream&, const std::shared_ptr<ImageWorkspace>&);
 void FinalizeWorkspace(ImageWorkspaceCoverage = {},bool candidate=false);
 [[nodiscard]] std::exception_ptr EditRefusal() const noexcept;
 void CompleteWorkspace();
 void RetireEdit() noexcept;
 void CompleteEdit(bool wait);
 [[nodiscard]] bool EditPending() const noexcept;
 friend class BorrowedImageProductReadView;
 friend class ImageStream;
 void MarkTransparent(std::uint64_t);
 void PublishAs(ImageStream&, std::uint32_t, std::uint32_t, std::uint64_t, bool, ProductSubmit,ImageSourceBinding source={});
 [[nodiscard]] std::array<ImageAllocation, 2U> Allocations() const;
 [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFromAs(ImageStream&, BorrowedImageProductReadView, MissingPlaneSubmit, std::uint64_t, bool preserve_clean = false,
  ImagePlanePreservation = ImagePlanePreservation::All, const ImageWorkspaceCoverage* display_coverage = nullptr);
 [[nodiscard]] bool writable() const;
 [[nodiscard]] bool ReserveWorkspaceWrite();
 void CancelWorkspaceWrite() noexcept;
 void DiscardSource() noexcept;
 [[nodiscard]] bool terminal() const noexcept;
 [[nodiscard]] bool Owns(const BorrowedImageProductReadView&) const noexcept;
 // Wake-only notification: may run at receiver completion on a GPU callback
 // thread. It must not execute CUDA or synchronously perform product work.
 void SetAvailabilitySink(std::shared_ptr<const std::function<void()>>);
 void DeferReleaseToReaders() noexcept { deferred_release_ = true; }
 struct State;
 std::shared_ptr<State> state_;
 bool deferred_release_ = false;
};
}  // namespace mmltk::frameworks::gpu
