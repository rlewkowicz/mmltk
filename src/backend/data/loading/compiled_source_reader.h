#pragma once
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>
#include "src/backend/data/loading/compiled_route.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/compiled_transfer.h"
#include "src/backend/data/loading/data_loading_options.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
namespace mmltk::backend::data {
class CompiledDataset;
// One issuer per stream. Only physical submission to the same registered
// ring is serialized. Kernel launches run outside that critical section.
class CompiledSourceReader final {
public:
 using Visitor = std::function_ref<void(std::size_t, const CompiledSlice&)>;
 static constexpr unsigned capacity = 32;
 // Borrow a complete annotation group only while submitting its final
 // stream reads. An omitted donor or semantic table has an empty view.
 void annotations(std::uint64_t sample, std::optional<std::uint64_t> donor, bool semantics, cudaStream_t stream, std::function_ref<void(const AnnotationSlices&)> consume, std::stop_token stop = {});
 static void copy_output(const CompiledSlice&, std::span<float> destination, cudaStream_t);
 [[nodiscard]] static frameworks::gpu::DmaRequest legacy_request(unsigned bytes, std::uint64_t sample = 0, unsigned offset = 0);
 explicit CompiledSourceReader(const CompiledDataset&, frameworks::gpu::DeviceDmaPool&, DataLoadingOptions, DiskQueue = {}, std::stop_token = {});
 ~CompiledSourceReader();
 CompiledSourceReader(const CompiledSourceReader&) = delete;
 CompiledSourceReader& operator=(const CompiledSourceReader&) = delete;
 [[nodiscard]] const frameworks::gpu::DmaBacking& backing() const noexcept;
 void observe_host_ingress(std::size_t bytes) const noexcept;
 void require_available() const;
 [[nodiscard]] SourceTransfer actual() const noexcept;
 [[nodiscard]] static std::vector<CompiledRoute> active_routes(std::size_t limit, bool& truncated);
 [[nodiscard]] const std::string& reason() const noexcept;
 [[nodiscard]] const CompiledDataset& source() const noexcept;
 [[nodiscard]] DiskResources resources() const noexcept;
 // Setup-time placement facts, bound to this reader's retained object and GPU.
 [[nodiscard]] std::uint64_t admitted_shards() const noexcept;
 [[nodiscard]] bool admits(std::uint32_t sample) const;
 // Speculation leaves only clean cache entries, never borrowed capacity.
 void prefetch(std::span<const TensorDraw>, std::stop_token = {});
 void visit(std::span<const TensorDraw>, cudaStream_t, Visitor, std::stop_token = {});
 void images(std::span<const std::uint32_t>, cudaStream_t, Visitor, std::stop_token = {});
 // Simultaneous readers such as image+paste donor. All pointers expire at
 // the submitted stream boundary, including on an exception.
 void together(std::span<const TensorDraw>, cudaStream_t, std::function_ref<void(std::span<const CompiledSlice>)>, std::stop_token = {});
 [[nodiscard]] unsigned prefix(std::span<const TensorDraw>, cudaStream_t, std::function_ref<void(std::span<const CompiledSlice>)>, std::stop_token = {});

private:
 unsigned group(std::span<const TensorDraw>, cudaStream_t, std::function_ref<void(std::span<const CompiledSlice>)>, std::stop_token, bool);
 struct State;
 std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::data
