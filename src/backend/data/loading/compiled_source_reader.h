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
#include "compiled_route.h"
#include "compiled_slice.h"
#include "compiled_transfer.h"
#include "data_loading_options.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"

namespace mmltk::backend::data {
class CompiledDataset;

/// Issue bounded reads for one stream. Only submission to the same registered ring
/// is serialized. Consumers enqueue kernels outside that critical section.
class CompiledSourceReader final {
public:
  /// Receives a logical row and its borrowed fragments. Submit reads before returning.
  using Visitor = std::function_ref<void(std::size_t, const CompiledSlice&)>;
  /// Upper bound on distinct draws in a submission wave and on simultaneous input rows.
  static constexpr unsigned capacity = 32;

  /// Borrow numeric targets, optional donor targets and an optional semantic table together.
  /// Validate source generation and extents before invoking the stream consumer.
  void annotations(std::uint64_t sample, std::optional<std::uint64_t> donor, bool semantics,
                   cudaStream_t stream, std::function_ref<void(const AnnotationSlices&)> consume,
                   std::stop_token stop = {});

  /// Queue copies of all fragments into an equally sized, contiguous device span.
  static void copy_output(const CompiledSlice&, std::span<float> destination, cudaStream_t);
  /// Describe a CUDA-produced float range for a source without a tensor manifest.
  [[nodiscard]] static frameworks::gpu::DmaRequest legacy_request(unsigned bytes,
                                                                  std::uint64_t sample = 0,
                                                                  unsigned offset = 0);

  /// Admit a route for the borrowed source and device pool and register its placement.
  explicit CompiledSourceReader(const CompiledDataset&, frameworks::gpu::DeviceDmaPool&,
                                DataLoadingOptions, DiskQueue = {}, std::stop_token = {});
  /// Remove this reader from the active route snapshot.
  ~CompiledSourceReader();
  /// Keep each registered transfer route under one reader's ownership.
  CompiledSourceReader(const CompiledSourceReader&) = delete;
  /// Prevent replacing the issuing state behind borrowed slices.
  CompiledSourceReader& operator=(const CompiledSourceReader&) = delete;

  /// Borrow the storage backing the device pool used by this reader.
  [[nodiscard]] const frameworks::gpu::DmaBacking& backing() const noexcept;
  /// Add physical host ingress to the optional transfer counters.
  void observe_host_ingress(std::size_t bytes) const noexcept;
  /// Reject revoked pool storage and lost disk admission before submitting more work.
  void require_available() const;
  /// Return the transfer route actually admitted for this source and device.
  [[nodiscard]] SourceTransfer actual() const noexcept;

  /// Snapshot up to the requested number of routes and signal any omitted readers.
  [[nodiscard]] static std::vector<CompiledRoute> active_routes(std::size_t limit, bool& truncated);
  /// Borrow the fallback explanation or details of shards rejected during direct transfer setup.
  [[nodiscard]] const std::string& reason() const noexcept;
  /// Borrow the admitted compiled split for the lifetime of this reader.
  [[nodiscard]] const CompiledDataset& source() const noexcept;
  /// Report disk resource use or retained host scratch when reading without disk DMA.
  [[nodiscard]] DiskResources resources() const noexcept;

  /// Shard mask established at setup. Unrestricted readers expose all bits.
  [[nodiscard]] std::uint64_t admitted_shards() const noexcept;
  /// Check slot eligibility and the availability of every shard required by this sample.
  [[nodiscard]] bool admits(std::uint32_t sample) const;

  /// Warm clean cache entries without retaining borrowed capacity for future consumers.
  void prefetch(std::span<const TensorDraw>, std::stop_token = {});

  /// Visit bounded waves in draw order. Enqueue fragment reads on the supplied stream
  /// inside the callback and propagate the active cancellation token.
  void visit(std::span<const TensorDraw>, cudaStream_t, Visitor, std::stop_token = {});

  /// Visit image slots in logical input order. The visitor index is relative to the
  /// supplied span even when a request spans multiple physical waves.
  void images(std::span<const std::uint32_t>, cudaStream_t, Visitor, std::stop_token = {});

  /// Borrow one complete group for simultaneous reads, such as image and donor.
  /// Pointers expire at the submitted stream boundary even if the consumer throws.
  void together(std::span<const TensorDraw>, cudaStream_t,
                std::function_ref<void(std::span<const CompiledSlice>)>, std::stop_token = {});

  /// Submit an admitted leading group and return how many requested rows it consumed.
  [[nodiscard]] unsigned prefix(std::span<const TensorDraw>, cudaStream_t,
                                std::function_ref<void(std::span<const CompiledSlice>)>,
                                std::stop_token = {});

private:
  /// Coalesce repeated payloads, restore caller order and optionally shorten the group.
  unsigned group(std::span<const TensorDraw>, cudaStream_t,
                 std::function_ref<void(std::span<const CompiledSlice>)>, std::stop_token, bool);
  /// Per-reader route, admission, scratch and transfer state.
  struct State;
  /// Own the retained read state while borrowing the source and pool.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::data
