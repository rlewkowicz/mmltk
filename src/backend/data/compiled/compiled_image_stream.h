#pragma once
#include <stop_token>
#include "src/backend/data/loading/data_loading_options.h"
#include <cstddef>
#include <cuda_runtime_api.h>
#include <cstdint>
#include <exception>
#include <memory>
#include <span>
#include <optional>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include <string>
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/common/concurrency/worker_pool.h"
namespace mmltk::frameworks::gpu {
class TerminalCudaRetirementOwner;
class DeviceContext;
class DeviceDmaPool;
}  // namespace mmltk::frameworks::gpu
namespace mmltk::backend::data {
class CompiledSourceReader;
// A system-local physical image loader. Policy owners assign bounded slots and
// retain them until their consumers finish. No image is copied between device
// buffers just to adapt a consumer's batch layout.
class CompiledImageStream final {
public:
 class Buffer final {
 public:
  explicit Buffer(bool pinned, const mmltk::common::system::ExecutionPlacement* placement = nullptr);
  ~Buffer();
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;
  [[nodiscard]] void* data() const noexcept;
  [[nodiscard]] std::size_t capacity_bytes() const noexcept;
  [[nodiscard]] bool owns_allocation() const noexcept;

 private:
  friend class CompiledImageStream;
  void ensure_bytes(std::size_t bytes);
  bool begin_write(frameworks::gpu::DeviceDmaPool&, std::size_t);
  void retire();
  void write(std::size_t offset, std::span<const std::byte>);
  [[nodiscard]] int reset() noexcept;
  struct Impl;
  std::unique_ptr<Impl> impl_;
 };
 enum class StorageKind : std::uint8_t { HostImages, DeviceImages, Labels, Metadata, ReadDescriptors, AnnotationViews, ReadTasks };
 struct StorageGrowthObserver {
  void* context = nullptr;
  // Successful owned capacity growth, not total malloc activity or lower-level
  // allocator page counts. Called only at explicit storage preparation sites.
  void (*grown)(void*, StorageKind, std::size_t slot, std::size_t previous_bytes, std::size_t retained_bytes) noexcept = nullptr;
 };
 struct Config {
  std::size_t slots = 1;
  std::size_t workers = 1;
  int device = 0;
  std::string cpu_affinity{};
  bool prefault = false;
  DataLoadingOptions loading{};
  std::optional<mmltk::frameworks::gpu::DeviceExecution> execution{};
  // Optional session-owned readers with the same CPU/NUMA placement.
  std::shared_ptr<mmltk::common::concurrency::WorkerPool> reader_pool{};
  decltype(&cudaStreamSynchronize) settle = &cudaStreamSynchronize;
  decltype(&cudaEventRecord) record_consumer = &cudaEventRecord;
  StorageGrowthObserver storage_growth{};
  // Multi-image consumers acquire their simultaneous group at launch.
  // Holding one preloaded writer per lane can strand the last donor.
  bool grouped_reads = false;
  unsigned rank{};
  std::stop_token stop{};
  bool compatible_shards = false;
 };
 enum class ReadOperation : std::uint8_t { Advice, Prefault, Gather };
 struct ReadObserver {
  void* context = nullptr;
  // Runs on an I/O worker before touching file-backed pixels. False
  // cancels the read, including an acceptance gate superseded by a view.
  bool (*before)(void*, std::size_t) = nullptr;
  void (*complete)(void*, std::size_t, std::exception_ptr, bool) noexcept = nullptr;
  // Optional range observation immediately before the physical operation.
  // Disjoint gather callbacks may run concurrently; no diagnostic work occurs
  // when absent. This observation never establishes residency or completion.
  void (*range)(void*, std::size_t, ReadOperation, const CompiledDataset::UsedRange&) = nullptr;
 };
 struct CompletionObserver {
  void* context = nullptr;
  void (*complete)(void*, std::size_t, std::exception_ptr) noexcept = nullptr;
 };
 explicit CompiledImageStream(Config config, std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {});
 ~CompiledImageStream();
 CompiledImageStream(const CompiledImageStream&) = delete;
 CompiledImageStream& operator=(const CompiledImageStream&) = delete;
 // Capture the actual owner context on its GPU worker, never during Explore model construction.
 void bind_current_context(const frameworks::gpu::DeviceContext* = nullptr);
 // Select the operation's immutable generation before scheduling its work.
 CompiledSourceReader& admit(const CompiledDataset&, std::stop_token = {});
 [[nodiscard]] CompiledSourceReader* ranges(std::size_t slot) const;
 [[nodiscard]] CompiledSourceReader& reader() const;
 void retire_unused(std::size_t slot);
 // Retains the actual aggregate containing image allocations and transfer streams.
 // Consumers still release each input lease on their final CUDA stream.
 [[nodiscard]] std::weak_ptr<const void> storage_custody() const noexcept;
 [[nodiscard]] const mmltk::frameworks::gpu::DeviceExecution& execution() const noexcept;
 void prepare_host(std::size_t slot, std::size_t bytes);
 // An engaged label size enables annotations, including background-only sources.
 void prepare_reads(std::size_t slot, std::size_t count, std::optional<std::size_t> max_label_bytes = {});
 [[nodiscard]] std::span<const ImageAnnotations> annotations(std::size_t slot) const;
 [[nodiscard]] const Buffer& label_storage(std::size_t slot) const;
 void prepare_metadata(std::size_t slot, std::size_t bytes);
 [[nodiscard]] const Buffer& metadata_storage(std::size_t slot);
 void prepare_images(std::size_t slot, std::size_t bytes);
 [[nodiscard]] std::span<const std::byte> host_images(std::size_t slot);
 void prepare_device(std::size_t index, std::size_t bytes);
 [[nodiscard]] const Buffer& host_storage(std::size_t slot) const;
 [[nodiscard]] const Buffer& device_storage(std::size_t index) const;
 [[nodiscard]] mmltk::common::concurrency::WorkerPool& workers() noexcept;
 // Copies the compact read list into reused slot storage, then gathers in
 // source order while preserving packed destination offsets. At most one read
 // transaction per slot is admitted; prepared tasks yield after bounded chunks.
 // Visible work can cancel queued prefetch jobs.
 void submit(
  std::size_t slot, const CompiledDataset& source, std::span<const CompiledImageRead> reads, ReadObserver observer, CompletionObserver transfer = {nullptr, nullptr}, std::stop_token stop = {});
 void cancel_reads() noexcept;
 void cancel_read(std::size_t slot) noexcept;
 void wait_reads();
 [[nodiscard]] bool wait_read(std::size_t slot);
 void wait_transfer(std::size_t slot);
 void handoff(std::size_t slot, void* stream);
 void release(std::size_t slot, void* stream, CompletionObserver observer);
 // Borrow only the slot's completion event for work that consumes no input
 // image, including retained Explore tiles after a cancelled read.
 void fence(std::size_t slot, void* stream, CompletionObserver observer);
 // Settle submitted GPU consumers without waiting for unrelated disk reads.
 // Callers retain every still-reading slot and its source/metadata custody.
 void wait_consumers();
 void synchronize(std::size_t slot);
 void synchronize();
 // Terminal physical release, called before the owning CUDA context leaves scope.
 // Settle this stream's CPU work and detach its shared pool (or join private
 // workers), independently of retained GPU slots and their external consumers.
 void stop_workers();
 void close();
 [[nodiscard]] int reset_storage() noexcept;
 [[nodiscard]] bool owns_allocation() const noexcept;
 [[nodiscard]] bool owns_resources() const noexcept;

private:
 struct Impl;
 void read_slot(std::size_t slot) noexcept;
 void gather_chunk(std::size_t task) noexcept;
 void dispatch_reads() noexcept;
 void finish_read(std::size_t slot) noexcept;
 void prefault_returned(std::size_t slot) noexcept;
 void read_worker_returned() noexcept;
 void operate_range(std::size_t slot, ReadOperation, const CompiledDataset::UsedRange&);
 void upload(std::size_t slot, std::size_t bytes, void* stream);
 struct Retention;
 std::unique_ptr<Retention> retention_;
 std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::data
