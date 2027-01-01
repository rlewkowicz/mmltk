#pragma once
#include <stop_token>
#include "backend/data/loading/data_loading_options.h"
#include <cstddef>
#include <cuda_runtime_api.h>
#include <cstdint>
#include <exception>
#include <memory>
#include <span>
#include <optional>
#include "frameworks/gpu/cuda/device_execution.h"
#include <string>
#include "compiled_dataset.h"
#include "common/concurrency/worker_pool.h"

/// Provides device placement, context and retirement services required by image streaming.
namespace mmltk::frameworks::gpu {
class TerminalCudaRetirementOwner;
class DeviceContext;
class DeviceDmaPool;
}  // namespace mmltk::frameworks::gpu

namespace mmltk::backend::data {
class CompiledSourceReader;

/// Loads physical image batches into bounded slots retained by their consumers without extra device
/// copies for batch layout.
class CompiledImageStream final {
public:
  /// Represents owned pinned host storage or a temporary device write lease.
  class Buffer final {
  public:
    /// Select pinned or leased storage with optional NUMA placement for host allocation.
    explicit Buffer(bool pinned,
                    const mmltk::common::system::ExecutionPlacement* placement = nullptr);
    /// Release the buffer implementation when its owning slot is destroyed.
    ~Buffer();
    /// Prevent a second buffer from claiming the same storage or writer.
    Buffer(const Buffer&) = delete;
    /// Forbid copying over retained allocation state.
    Buffer& operator=(const Buffer&) = delete;
    /// Borrow the current host pointer or the address supplied by an active device writer.
    [[nodiscard]] void* data() const noexcept;
    /// Return the retained byte capacity, which is logical for leased device storage.
    [[nodiscard]] std::size_t capacity_bytes() const noexcept;
    /// Check for an actual host allocation independently of logical device capacity.
    [[nodiscard]] bool owns_allocation() const noexcept;

  private:
    friend class CompiledImageStream;
    /// Grow pinned host storage or raise the logical capacity bound for future device leases.
    void ensure_bytes(std::size_t bytes);
    /// Reserve one bounded device slot, returning false for an unsupported extent or temporary
    /// pressure and throwing on revocation.
    bool begin_write(frameworks::gpu::DeviceDmaPool&, std::size_t);
    /// Complete an unused writer without publishing valid payload and clear its device address.
    void retire();
    /// Copy a byte span to the retained GDR writer at the requested offset.
    void write(std::size_t offset, std::span<const std::byte>);
    /// Release settled pages or retire the writer and return the resulting CUDA status.
    [[nodiscard]] int reset() noexcept;
    struct Impl;
    /// Owns the placement, capacity and backing storage specific to this buffer.
    std::unique_ptr<Impl> impl_;
  };
  /// Identifies the prepared storage category reported by capacity observations.
  enum class StorageKind : std::uint8_t {
    /// Tracks pinned host bytes reserved for gathered image data.
    HostImages,
    /// Tracks prepared capacity for images delivered to the device.
    DeviceImages,
    /// Tracks bytes reserved for packed annotation rows.
    Labels,
    /// Tracks caller-specified per-slot metadata storage.
    Metadata,
    /// Tracks the capacity of the slot's compact image request list.
    ReadDescriptors,
    /// Tracks the retained array of per-image annotation slices.
    AnnotationViews,
    /// Tracks storage for tasks processing bounded read chunks.
    ReadTasks
  };

  /// Observes successful owned capacity growth at explicit preparation sites.
  struct StorageGrowthObserver {
    /// Borrows observer state for capacity notifications.
    void* context = nullptr;
    /// Report the slot and prior and retained byte capacities without counting lower-level
    /// allocation activity.
    void (*grown)(void*, StorageKind, std::size_t slot, std::size_t previous_bytes,
                  std::size_t retained_bytes) noexcept = nullptr;
  };

  /// Configures bounded reads, placement, transfer and consumer completion for one image stream.
  struct Config {
    /// Specifies the number of independently retained batch slots.
    std::size_t slots = 1;
    /// Requests the reader concurrency used for source operations.
    std::size_t workers = 1;
    /// Selects the GPU that consumes uploaded or directly read images.
    int device = 0;
    /// Constrains CPU placement for the stream's reader workers.
    std::string cpu_affinity{};
    /// Requests touching mapped pages before gathering data.
    bool prefault = false;
    /// Carries source loading and transfer choices into reader admission.
    DataLoadingOptions loading{};
    /// Optionally supplies an already resolved device placement.
    std::optional<mmltk::frameworks::gpu::DeviceExecution> execution{};
    /// Shares a session reader pool when CPU and NUMA placement agree.
    std::shared_ptr<mmltk::common::concurrency::WorkerPool> reader_pool{};
    /// Supplies stream synchronization for settling outstanding physical work.
    decltype(&cudaStreamSynchronize) settle = &cudaStreamSynchronize;
    /// Records the end of consumer work on its final CUDA stream.
    decltype(&cudaEventRecord) record_consumer = &cudaEventRecord;
    /// Optionally reports retained storage growth at preparation boundaries.
    StorageGrowthObserver storage_growth{};
    /// Acquire simultaneous image groups at launch so preloaded writers cannot exhaust the last
    /// donor.
    bool grouped_reads = false;
    /// Identifies this stream's rank for source placement and scheduling.
    unsigned rank{};
    /// Allows the owning operation to request cancellation of stream work.
    std::stop_token stop{};
    /// Indicates whether the source may use the compatible shard handling path.
    bool compatible_shards = false;
  };
  /// Distinguishes physical range work for diagnostic callbacks.
  enum class ReadOperation : std::uint8_t {
    /// Requests read-ahead advice for used source bytes.
    Advice,
    /// Touches backing pages in advance of the gather.
    Prefault,
    /// Transfers useful bytes to their packed batch destinations.
    Gather
  };

  /// Borrows hooks for read admission, range observation and completion.
  struct ReadObserver {
    /// Carries caller state through worker callbacks.
    void* context = nullptr;
    /// Run before a worker touches file-backed pixels and return false to withdraw the read.
    bool (*before)(void*, std::size_t) = nullptr;
    /// Report the slot, any failure and read outcome without throwing from the worker.
    void (*complete)(void*, std::size_t, std::exception_ptr, bool) noexcept = nullptr;
    /// Observe each physical operation before execution, allowing concurrent callbacks for disjoint
    /// gathers without proving residency. Disabled observation performs no diagnostic work.
    void (*range)(void*, std::size_t, ReadOperation, const CompiledDataset::UsedRange&) = nullptr;
  };

  /// Reports the physical completion of transfer or consumer work.
  struct CompletionObserver {
    /// Borrows the callback owner's state through completion.
    void* context = nullptr;
    /// Deliver the slot number and any captured exception without throwing.
    void (*complete)(void*, std::size_t, std::exception_ptr) noexcept = nullptr;
  };

  /// Configure the reader and slot resources with optional shared terminal retirement ownership.
  explicit CompiledImageStream(
      Config config,
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {});
  /// Tear down stream resources under the owning lifetime policy.
  ~CompiledImageStream();
  /// Prevent duplicating an active stream and its slot state.
  CompiledImageStream(const CompiledImageStream&) = delete;
  /// Prohibit replacement through copy assignment while workers may hold slot references.
  CompiledImageStream& operator=(const CompiledImageStream&) = delete;
  /// Bind the actual owning context on its GPU worker before device operations.
  void bind_current_context(const frameworks::gpu::DeviceContext* = nullptr);
  /// Require a bound CUDA context and select or reuse the source reader for this dataset and
  /// generation.
  CompiledSourceReader& admit(const CompiledDataset&, std::stop_token = {});
  /// Borrow the slot's source reader only when it uses range-based transfer.
  [[nodiscard]] CompiledSourceReader* ranges(std::size_t slot) const;
  /// Return the admitted source reader or throw if none has been selected.
  [[nodiscard]] CompiledSourceReader& reader() const;
  /// Mark a slot unused and retire it immediately if no read is outstanding.
  void retire_unused(std::size_t slot);
  /// Return a weak reference to the allocation and stream aggregate while consumers retain
  /// final-stream release responsibility.
  [[nodiscard]] std::weak_ptr<const void> storage_custody() const noexcept;
  /// Borrow the resolved device and CPU execution placement.
  [[nodiscard]] const mmltk::frameworks::gpu::DeviceExecution& execution() const noexcept;
  /// Reserve host-side storage for a slot before submitting its next batch.
  void prepare_host(std::size_t slot, std::size_t bytes);
  /// Reserve read descriptors for an idle slot and enable annotation views even for a supplied
  /// zero-byte row size, requiring run-pair alignment.
  void prepare_reads(std::size_t slot, std::size_t count,
                     std::optional<std::size_t> max_label_bytes = {});
  /// Borrow active annotation views when prepared and available on the host.
  [[nodiscard]] std::span<const ImageAnnotations> annotations(std::size_t slot) const;
  /// Inspect the buffer retaining packed label bytes for this slot.
  [[nodiscard]] const Buffer& label_storage(std::size_t slot) const;
  /// Reserve metadata capacity for an unborrowed slot, rejecting active use.
  void prepare_metadata(std::size_t slot, std::size_t bytes);
  /// Borrow the stream's prepared metadata storage for the requested slot.
  [[nodiscard]] const Buffer& metadata_storage(std::size_t slot);
  /// Prepare image capacity on the selected transfer route for this slot.
  void prepare_images(std::size_t slot, std::size_t bytes);
  /// Borrow the gathered host image bytes while the slot remains retained.
  [[nodiscard]] std::span<const std::byte> host_images(std::size_t slot);
  /// Prepare device storage for the specified batch size in bytes.
  void prepare_device(std::size_t index, std::size_t bytes);
  /// Read the host image buffer associated with this slot.
  [[nodiscard]] const Buffer& host_storage(std::size_t slot) const;
  /// Inspect the device storage at the supplied bounded index.
  [[nodiscard]] const Buffer& device_storage(std::size_t index) const;
  /// Borrow the shared or privately owned pool servicing stream reads.
  [[nodiscard]] mmltk::common::concurrency::WorkerPool& workers() noexcept;
  /// Copy requests into an idle slot and gather by source order in bounded tasks while preserving
  /// destination offsets and allowing prefetch cancellation. Only one transaction may use a slot at
  /// a time.
  void submit(std::size_t slot, const CompiledDataset& source,
              std::span<const CompiledImageRead> reads, ReadObserver observer,
              CompletionObserver transfer = {nullptr, nullptr}, std::stop_token stop = {});
  /// Request cancellation across all pending read slots.
  void cancel_reads() noexcept;
  /// Request cancellation of a specific read without waiting for completion.
  void cancel_read(std::size_t slot) noexcept;
  /// Wait for all readers and read callbacks to return, leaving per-slot failure reporting to
  /// wait_read.
  void wait_reads();
  /// Wait until the selected slot stops reading and return its read status or rethrow the failure.
  [[nodiscard]] bool wait_read(std::size_t slot);
  /// Wait for transfer completion or settle the read directly on routes without a transfer event.
  void wait_transfer(std::size_t slot);
  /// Order the consuming CUDA stream after the slot's transfer or wait for the direct read.
  void handoff(std::size_t slot, void* stream);
  /// Record the last consumer on its stream, including an event borrower after cancellation, and
  /// notify the observer.
  void release(std::size_t slot, void* stream, CompletionObserver observer);
  /// Wait for submitted GPU consumers independently of ongoing reads whose slots and sources must
  /// remain alive.
  void wait_consumers();
  /// Wait for a slot's reads and callbacks and settle remaining unfenced work on its context.
  void synchronize(std::size_t slot);
  /// Synchronize outstanding reads and device work across the stream.
  void synchronize();
  /// Settle CPU work and detach shared readers or join private workers independently of retained
  /// GPU slots. Finish this release while the owning CUDA context is still active.
  void stop_workers();
  /// Perform terminal physical cleanup before the owning CUDA context leaves scope.
  void close();
  /// Attempt to release prepared storage and return a status without throwing.
  [[nodiscard]] int reset_storage() noexcept;
  /// Check whether any image, label or metadata buffer retains owned memory.
  [[nodiscard]] bool owns_allocation() const noexcept;
  /// Include the copy stream and slot events when checking for retained resources.
  [[nodiscard]] bool owns_resources() const noexcept;

private:
  struct Impl;
  /// Request cancellation in the half-open interval of slot indices.
  void cancel_range(std::size_t first, std::size_t end) noexcept;
  /// Determine whether host upload needs a transfer dependency and otherwise wait for the read.
  [[nodiscard]] bool needs_transfer_event(std::size_t slot);
  /// Execute the admitted read for one slot and contain worker failures.
  void read_slot(std::size_t slot) noexcept;
  /// Gather a bounded chunk into the selected slot's destination.
  void gather_chunk(std::size_t task) noexcept;
  /// Dispatch prepared read tasks to available workers.
  void dispatch_reads() noexcept;
  /// Settle the slot's read outcome and arrange delivery to its observer.
  void finish_read(std::size_t slot) noexcept;
  /// Account for a completed prefault task before allowing later read stages.
  void prefault_returned(std::size_t slot) noexcept;
  /// Release a returning reader task's claim and advance slot completion bookkeeping.
  void read_worker_returned() noexcept;
  /// Apply advice, prefaulting or gathering to a selected range with optional observation.
  void operate_range(std::size_t slot, ReadOperation, const CompiledDataset::UsedRange&);
  /// Check host and device extents and enqueue the copy on the slot's single transfer stream.
  void upload(std::size_t slot, std::size_t bytes, void* stream);
  struct Retention;
  /// Keeps the stream's resource aggregate available through outstanding physical work.
  std::unique_ptr<Retention> retention_;
  /// Provides direct access to the stream state managing admission, workers and slots.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::data
