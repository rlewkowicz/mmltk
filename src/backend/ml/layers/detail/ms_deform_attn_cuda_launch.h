#pragma once
#include <cuda_runtime.h>
#include <cstdint>

namespace mmltk::backend::ml::layers {
/// Defines the checked shape and buffer layout shared by host validation and CUDA launches.
namespace ms_deform_attn_launch {
/// Bounds the by-value CUDA layout to sixteen feature levels.
inline constexpr int kMaxLevels = 16;

/// Copies level extents and starting offsets into kernel arguments without a device metadata
/// lookup.
struct DeviceLayout final {
  /// Stores each feature map's height followed by width.
  int spatial_shapes[kMaxLevels][2]{};
  /// Indexes the first flattened spatial position belonging to each level.
  int level_start_index[kMaxLevels]{};
};

/// Describes dimensions common to all chunks of an attention invocation.
struct AttentionShape {
  /// Counts flattened spatial sites across all feature levels per input.
  int spatial_size = 0;
  /// Determines the number of attention heads sharing each spatial position.
  int num_heads = 0;
  /// Counts feature components carried by one attention head.
  int channels = 0;
  /// Limits the span of initialized entries in the level layout.
  int num_levels = 0;
  /// Counts output queries per batch item.
  int num_query = 0;
  /// Counts sampling locations per query, head and level.
  int num_point = 0;
};

/// Extends attention dimensions with a checked division of the batch into kernel launches.
struct LaunchPlan : AttentionShape {
  /// Gives the total number of examples in this invocation.
  int batch = 0;
  /// Bounds examples per launch after clamping the requested step to batch size.
  int im2col_step = 0;
  /// Includes a final short launch when the step does not divide the batch.
  int chunk_count = 0;
  /// Counts value elements per example including every head and channel.
  std::int64_t value_stride = 0;
  /// Counts coordinate scalars per example with two components per sampling point.
  std::int64_t sampling_loc_stride = 0;
  /// Counts attention weights per example across queries, heads, levels and points.
  std::int64_t attn_weight_stride = 0;
  /// Counts result elements per example after combining heads and channels.
  std::int64_t output_stride = 0;
};

/// Binds validated dimensions to borrowed device inputs and the current CUDA stream.
struct CommonLaunch : LaunchPlan {
  /// Points to contiguous float values arranged by example, spatial site, head and channel.
  const float* value = nullptr;
  /// Supplies validated per-level extents and offsets inline.
  DeviceLayout layout{};
  /// Points to normalized coordinate pairs laid out in sampling order.
  const float* sampling_loc = nullptr;
  /// Points to one scalar multiplier per location pair.
  const float* attn_weight = nullptr;
  /// Orders all attention kernels with the originating Torch computation.
  cudaStream_t stream = nullptr;
};

/// Extends common attention inputs with the destination for query features.
struct ForwardLaunch : CommonLaunch {
  /// Receives one result per example, query, head and channel.
  float* output = nullptr;
};

/// Combines saved forward inputs and upstream derivatives with three gradient destinations.
struct BackwardLaunch : CommonLaunch {
  /// Supplies derivatives of the flattened per-query output.
  const float* grad_output = nullptr;
  /// Accumulates contributions from all queries sampling a value element.
  float* grad_value = nullptr;
  /// Receives derivatives for both normalized components of every location.
  float* grad_sampling_loc = nullptr;
  /// Receives the derivative of each sampling point's attention multiplier.
  float* grad_attn_weight = nullptr;
};

/// Locates one chunk's first example within each contiguous buffer.
struct BatchOffsets {
  /// Addresses the chunk's first feature or corresponding value gradient.
  std::int64_t value;
  /// Advances to the first coordinate pair of this chunk.
  std::int64_t sampling;
  /// Advances to the first weight or weight gradient in this chunk.
  std::int64_t weight;
  /// Locates the first query result or incoming derivative in this chunk.
  std::int64_t output;
};

/// Multiply per-example strides by the starting example to obtain element offsets.
[[nodiscard]] inline BatchOffsets batch_offsets(const LaunchPlan& plan, int first) {
  return {first * plan.value_stride, first * plan.sampling_loc_stride,
          first * plan.attn_weight_stride, first * plan.output_stride};
}
}  // namespace ms_deform_attn_launch

/// Submit all forward chunks on the supplied stream and report immediate launch failures.
void launch_ms_deform_attn_cuda_forward(const ms_deform_attn_launch::ForwardLaunch& launch);
/// Submit gradient kernels with matching input and output offsets and check each launch.
void launch_ms_deform_attn_cuda_backward(const ms_deform_attn_launch::BackwardLaunch& launch);
}  // namespace mmltk::backend::ml::layers
