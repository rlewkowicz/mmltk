#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/data_loading_options.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::backend::data {
struct ReadCancelled final : std::runtime_error {
 ReadCancelled():std::runtime_error("tensor read cancelled") {}
};
struct TensorDraw final {
 std::uint64_t sample{};
 tensor::Payload payload{};
};
struct TensorFragment final {
 std::uint32_t draw{}, relative{};
 tensor::Sample sample{};
 tensor::Payload payload{};
 frameworks::gpu::DeviceDmaPool::Lease lease;
};
struct TensorRead final {
 std::uint32_t draws{}, fragments{}, cache_hits{}, physical{}, cancellations{};
 std::uint64_t useful{}, padded{}, peak_bytes{};
 std::uint32_t peak_depth{}, verified{}, verification_batches{}, repeats{};
 std::chrono::nanoseconds controller_wait{};
 std::uint64_t controller_cpu_ns{};
};
// Explicit diagnostic window for standalone benchmarks. A reader retains the
// counter storage through worker retirement, even if its window closes early.
class CompiledTransferWindow final {
public:
 struct Counts {
  std::atomic<std::uint64_t> host{},file{},raw{},physical{},hits{},aliases{},h2d_readers{},gdr_readers{},file_readers{},raw_readers{},compatibility{};
 };
 CompiledTransferWindow();
 ~CompiledTransferWindow();
 CompiledTransferWindow(const CompiledTransferWindow&)=delete;
 CompiledTransferWindow& operator=(const CompiledTransferWindow&)=delete;
 [[nodiscard]] const Counts& counts() const noexcept { return *counts_; }
private:
 friend class CompiledSourceReader;
 static std::atomic<std::shared_ptr<Counts>> active_;
 std::shared_ptr<Counts> counts_;
};
// Optional physical transfer observation on the issuing worker. A submitted
// event names the exact wave. Every settled event counts both CQE classes.
struct DiskTransferObservation final {
 enum class Phase : std::uint8_t { Submitted, Settled };
 void* context{};
 void (*report)(void*,Phase,unsigned originals,unsigned cancellations) noexcept = nullptr;
 void (*verified)(void*,const frameworks::gpu::DmaGrant&) noexcept = nullptr;
 void (*assignment)(void*,unsigned controller,unsigned preferred_device,unsigned rank,unsigned shard,int device,std::uint64_t sample,std::uint32_t issued) noexcept = nullptr;
 void (*issued)(void*,const TensorRead&,std::chrono::nanoseconds) noexcept = nullptr;
 std::uint64_t (*cpu_clock)() noexcept=nullptr;
};
struct DiskResources final {
 std::uint32_t registrations{}, status_allocations{}, streams{}, events{};
 std::uint64_t status_bytes{},raw_host_bytes{};
 std::uint32_t raw_host_allocations{};
 bool operator==(const DiskResources&) const = default;
};
struct DiskQueue final {
 std::uint32_t depth = 16, chunk = 1U << 20;
 bool cache = true;
 DiskTransferObservation observation{};
 unsigned rank{};
 // A direct measurement belongs to this reader, independent of any standalone window.
 std::shared_ptr<CompiledTransferWindow::Counts> counters{};
};
// Owned by one physical I/O worker, inside its DeviceDmaSession. Each call
// consumes a prefix of ordered draws. On slot pressure retain the suffix and
// resume from the consumer queue's completion event. Consumer leases must
// reserve TrySubmitDeferred before exposing pointers to a terminal stream.
class FileDmaReader final {
public:
 FileDmaReader(std::shared_ptr<const tensor::Object>, frameworks::gpu::DeviceDmaPool&, std::string consumers, DiskQueue = {});
 ~FileDmaReader();
 FileDmaReader(const FileDmaReader&) = delete;
 FileDmaReader& operator=(const FileDmaReader&) = delete;
 [[nodiscard]] DiskResources resources() const noexcept;
 [[nodiscard]] const frameworks::gpu::DmaCapability& capability() const noexcept;
 // Probe consumes cold grants through digest and physical release. It never
 // exports source pointers and never enables application reads on its own.
 [[nodiscard]] TensorRead probe(std::span<const TensorDraw>, std::stop_token = {});
 // Qualify the CUDA range reader on each physical endpoint of this split.
 // Raw registrations require the enrolled partition and an exact generation
 // pin. Optional unlock evidence still requires independent boot authority.
 void qualify(std::stop_token = {});
 [[nodiscard]] TensorRead read(std::span<const TensorDraw>, std::span<TensorFragment>, std::stop_token = {});
private:
 friend class CompiledSourceReader;
 void require_admitted() const;
 [[nodiscard]] TensorRead read_group(std::span<const TensorDraw>,std::span<TensorFragment>,std::stop_token);
 struct State;
 std::unique_ptr<State> state_;
};
class CompiledDataset;
// One issuer per stream. Only physical submission to the same registered
// ring is serialized. Kernel launches run outside that critical section.
class CompiledSourceReader final {
public:
 using Visitor=std::function_ref<void(std::size_t,const CompiledSlice&)>;
 static constexpr unsigned capacity=32;
 // Borrow a complete annotation group only while submitting its final
 // stream reads. An omitted donor or semantic table has an empty view.
 void annotations(std::uint64_t sample, std::optional<std::uint64_t> donor, bool semantics, cudaStream_t stream,
                  std::function_ref<void(const AnnotationSlices&)> consume, std::stop_token stop = {});
 static void copy_output(const CompiledSlice&,std::span<float> destination,cudaStream_t);
 [[nodiscard]] static frameworks::gpu::DmaRequest legacy_request(unsigned bytes,std::uint64_t sample=0,unsigned offset=0);
 explicit CompiledSourceReader(const CompiledDataset&,frameworks::gpu::DeviceDmaPool&,DataLoadingOptions,DiskQueue={},std::stop_token={});
 ~CompiledSourceReader();
 CompiledSourceReader(const CompiledSourceReader&)=delete;
 CompiledSourceReader& operator=(const CompiledSourceReader&)=delete;
 [[nodiscard]] const frameworks::gpu::DmaBacking& backing() const noexcept;
 void observe_host_ingress(std::size_t bytes) const noexcept;
 void require_available() const;
 [[nodiscard]] SourceTransfer actual() const noexcept;
 [[nodiscard]] const std::string& reason() const noexcept;
 [[nodiscard]] const CompiledDataset& source() const noexcept;
 [[nodiscard]] DiskResources resources() const noexcept;
 // Speculation leaves only clean cache entries, never borrowed capacity.
 void prefetch(std::span<const TensorDraw>,std::stop_token={});
 void visit(std::span<const TensorDraw>,cudaStream_t,Visitor,std::stop_token={});
 void images(std::span<const std::uint32_t>,cudaStream_t,Visitor,std::stop_token={});
 // Simultaneous readers such as image+paste donor. All pointers expire at
 // the submitted stream boundary, including on an exception.
 void together(std::span<const TensorDraw>,cudaStream_t,std::function_ref<void(std::span<const CompiledSlice>)>,std::stop_token={});
 [[nodiscard]] unsigned prefix(std::span<const TensorDraw>,cudaStream_t,std::function_ref<void(std::span<const CompiledSlice>)>,std::stop_token={});
private:
 unsigned group(std::span<const TensorDraw>,cudaStream_t,std::function_ref<void(std::span<const CompiledSlice>)>,std::stop_token,bool);
 struct State;
 std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::data
