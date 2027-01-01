#pragma once
#include <ATen/ATen.h>
#include <cuda.h>
#include <memory>
#include <span>
#include <cstdint>
#include <utility>
#include <vector>
#include "common/system/numa_memory.h"
#include "lsap_scratch.h"

namespace mmltk::backend::models::rfdetr {
struct TracedLossOpCache;

/// Reports optional cumulative measurements of matcher transport and reuse.
struct MatcherStatistics final {
  /// Counts completed compact cost transfers from device to host.
  std::uint64_t cost_submissions = 0;
  /// Sums active float cost payload sizes in bytes across readbacks.
  std::uint64_t cost_bytes = 0;
  /// Counts completion dependencies waited on before CPU assignment.
  std::uint64_t cost_dependencies = 0;
  /// Counts packed assignment materializations across all requested layers.
  std::uint64_t materializations = 0;
  /// Sums the byte size of packed image, query and global target indices.
  std::uint64_t assignment_bytes = 0;
  /// Counts nonempty assignment packets published to GPU storage by either transport.
  std::uint64_t uploads = 0;
  /// Counts explicit asynchronous assignment copies from host to device.
  std::uint64_t h2d_submissions = 0;
  /// Counts successful writes to GPU-direct mapped assignment storage.
  std::uint64_t gdr_writes = 0;
  /// Counts expansions of mapped or copied device assignment capacity.
  std::uint64_t storage_growth = 0;
  /// Counts last-consumer completion dependencies recorded for released assignment slots.
  std::uint64_t completion_dependencies = 0;
};

/// Shares immutable per-layer assignment views backed by a retained packed index packet.
struct MatcherLayerIndices final {
  /// Pairs image and prediction-query indices on the requested execution device.
  std::pair<at::Tensor, at::Tensor> source;
  /// Indexes matched targets in physical aggregate storage after adding image offsets.
  at::Tensor global_targets;
  /// Exposes the same image and query indices on the host for CPU-side consumers.
  std::pair<at::Tensor, at::Tensor> cpu_source;
};

/// Plans compact layer costs and grouped assignments using checked prefix sums.
struct MatcherBatchLayout final {
  /// Bounds the number of queries across participating layers.
  std::int64_t max_queries{};
  /// Bounds the target count of any single batch image.
  std::int64_t max_targets{};
  /// Specifies how many equal query groups are solved independently per image.
  std::int64_t groups{};
  /// Stores the actual query width for each output layer.
  std::vector<std::int64_t> queries;
  /// Maps image boundaries to cumulative logical target counts.
  std::vector<std::int64_t> target_prefixes;
  /// Maps layer boundaries to float offsets into the compact cost packet.
  std::vector<std::int64_t> layer_prefixes;
  /// Maps layer-image tasks to cumulative grouped match counts.
  std::vector<std::int64_t> assignment_prefixes;

  /// Returns the total logical target count after layout preparation.
  [[nodiscard]] std::int64_t targets() const { return target_prefixes.back(); }

  /// Checks nonnegative extents, overflow and divisibility by a positive group count before
  /// replacing the layout.
  void prepare(at::IntArrayRef layer_queries, at::IntArrayRef counts, std::int64_t group_count);
};

/// Retains one training lane’s solver, transport and loss resources while returned assignment
/// tensors independently prevent slot reuse.
class MatcherWorkspace final {
public:
  /// Places solver scratch on the selected NUMA node and defaults CUDA assignments to mapped
  /// writes.
  explicit MatcherWorkspace(int node, bool h2d = false);
  /// Releases lane-owned resources while outstanding index tensor storage retains its assignment
  /// slot.
  ~MatcherWorkspace();
  /// Prevents sharing mutable assignment and solver scratch through copying.
  MatcherWorkspace(const MatcherWorkspace&) = delete;
  /// Disallows copying another lane’s context and active matcher storage.
  MatcherWorkspace& operator=(const MatcherWorkspace&) = delete;
  /// Prepares a compact CUDA cost batch on an explicit device and marks host views unavailable
  /// until readback.
  const MatcherBatchLayout& prepare_cost(at::IntArrayRef queries, at::IntArrayRef counts,
                                         const at::Device&, std::int64_t groups = 1);
  /// Builds checked dense-reference indexing and returns a borrowed layout until the next
  /// preparation.
  [[nodiscard]] const MatcherBatchLayout& prepare_dense(at::IntArrayRef queries,
                                                        at::IntArrayRef counts,
                                                        std::int64_t groups);
  /// Borrows a settled query-by-target CPU view for one layer and image, rejecting premature
  /// access.
  [[nodiscard]] at::Tensor cpu_matrix(std::int64_t layer, std::int64_t image) const;
  /// Reuses matching device offsets or creates compact target prefixes when physical storage has
  /// gaps.
  [[nodiscard]] at::Tensor output_offsets(at::IntArrayRef lookup_offsets,
                                          const at::Tensor& device_offsets);
  /// Returns a writable view of the current layer’s compact device cost range.
  [[nodiscard]] at::Tensor device_layer(std::int64_t index) const;
  /// Copies the active cost prefix to host storage and waits for its event before returning the
  /// reusable tensor.
  [[nodiscard]] at::Tensor read_cost();
  /// Returns a two-row int64 host tensor whose NUMA storage cannot be reused while any view
  /// remains.
  [[nodiscard]] at::Tensor cpu_indices(std::int64_t count);
  /// Borrows the lane’s cache of traced loss operations.
  [[nodiscard]] TracedLossOpCache& loss_cache() noexcept;
  /// Caches counts by schema and device while rejecting changes to the workspace’s bound CUDA
  /// ordinal or context.
  [[nodiscard]] at::Tensor keypoint_counts(std::span<const std::uint16_t>, const at::Device&);

  /// Borrows reusable rectangular assignment scratch for this solver worker.
  [[nodiscard]] LsapScratch& solver() noexcept { return solver_; }

  /// Packs all layers once into retained CPU or CUDA index views and propagates cancelled mapped
  /// writes.
  [[nodiscard]] std::vector<MatcherLayerIndices> pack(
      const std::vector<std::vector<std::pair<at::Tensor, at::Tensor>>>&,
      const std::vector<std::int64_t>& target_offsets, const at::Device&);
  /// Records the last consumer stream after forward and backward use for slots no longer retained
  /// by tensor views.
  void complete_assignments(CUstream stream);
  /// Enables cumulative matcher measurements for subsequent workspace operations.
  void enable_statistics() noexcept;
  /// Returns a snapshot of counters collected while observation was enabled.
  [[nodiscard]] MatcherStatistics statistics() const noexcept;

private:
  /// Supplies NUMA-local memory for solver scratch and CPU assignment outputs.
  mmltk::common::system::NumaMemoryResource memory_;
  /// Keeps the worker’s high-water assignment arrays available across batches.
  LsapScratch solver_;
  struct State;
  /// Encapsulates context-bound buffers and independent tensor lifetime tracking for this lane.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr
