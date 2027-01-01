/*!
**************************************************************************
* Deformable DETR
* Copyright (c) 2020 SenseTime. All Rights Reserved.
* Licensed under the Apache License, Version 2.0 [see LICENSE for details]
**************************************************************************
* Modified from DCN (https://github.com/msracver/Deformable-ConvNets)
* Copyright (c) 2018 Microsoft
**************************************************************************
*/
#pragma once
#include <ATen/cuda/Atomic.cuh>
#include <cuda_runtime.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include "ms_deform_attn_cuda_launch.h"

namespace mmltk::backend::ml::layers {
/// Traverse a linear work range with a grid-wide stride between iterations.
#define MMLTK_ML_LAYERS_CUDA_KERNEL_LOOP(i, n)                                            \
  for (std::int64_t i = static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x; \
       i < static_cast<std::int64_t>(n); i += static_cast<std::int64_t>(blockDim.x) * gridDim.x)
/// Caps the CUDA thread count per deformable attention block at 1024.
inline constexpr int kMsDeformAttnCudaThreads = 1024;

/// Round the work count up to a whole number of positive-width thread blocks.
inline int ms_deform_attn_cuda_blocks(const int N, const int num_threads) {
  return N / num_threads + static_cast<int>(N % num_threads != 0);
}

/// Preserve grid-sample normalization rounding before converting a location to pixel centers and
/// selecting the derivative branch.
template <typename scalar_t>
__device__ scalar_t normalized_grid_pixel_coordinate(const scalar_t location, const int extent) {
  // Retain grid_sample's normalized-grid rounding before unnormalizing. Direct
  // location * extent - .5 skips cancellation at small coordinates and shifts
  // the sampled value (and sometimes the selected piecewise derivative).
  const scalar_t grid = location * 2 - 1;
  return ((grid + 1) * extent - 1) / 2;
}

/// Precomputes neighbor addresses and weights for one pixel sample, head and channel.
template <typename scalar_t>
struct BilinearSampleGeometry {
  /// Bounds valid neighbor rows on this level.
  int height = 0;
  /// Bounds valid neighbor columns on this level.
  int width = 0;
  /// Selects the row at or immediately below the sample's vertical coordinate.
  int h_low = 0;
  /// Selects the column at or immediately below the horizontal coordinate.
  int w_low = 0;
  /// Identifies the row one step beyond the floor coordinate.
  int h_high = 0;
  /// Identifies the column one step beyond the floor coordinate.
  int w_high = 0;
  /// Advances to the first candidate row in interleaved feature elements.
  int h_low_ptr_offset = 0;
  /// Advances one full row past the lower row offset.
  int h_high_ptr_offset = 0;
  /// Advances to the first candidate column across all heads and channels.
  int w_low_ptr_offset = 0;
  /// Advances one pixel beyond the lower column offset.
  int w_high_ptr_offset = 0;
  /// Selects the given head and channel within a spatial site.
  int base_ptr = 0;
  /// Measures the fractional distance from the floor row.
  scalar_t lh = 0;
  /// Measures the fractional distance from the floor column.
  scalar_t lw = 0;
  /// Weights the floor row by the complementary vertical fraction.
  scalar_t hh = 0;
  /// Weights the floor column by the complementary horizontal fraction.
  scalar_t hw = 0;
  /// Scales the sample at the floor row and floor column.
  scalar_t w1 = 0;
  /// Weights the neighbor to the right of the floor position.
  scalar_t w2 = 0;
  /// Weights the neighbor immediately beneath the floor position.
  scalar_t w3 = 0;
  /// Weights the diagonal neighbor at both successor coordinates.
  scalar_t w4 = 0;
};

/// Compute bilinear coefficients and element offsets from level dimensions and fractional pixel
/// coordinates.
template <typename scalar_t>
__device__ BilinearSampleGeometry<scalar_t> make_bilinear_sample_geometry(
    const int height, const int width, const int nheads, const int channels, const scalar_t h,
    const scalar_t w, const int m, const int c) {
  BilinearSampleGeometry<scalar_t> geometry;
  geometry.height = height;
  geometry.width = width;
  geometry.h_low = floor(h);
  geometry.w_low = floor(w);
  geometry.h_high = geometry.h_low + 1;
  geometry.w_high = geometry.w_low + 1;
  geometry.lh = h - geometry.h_low;
  geometry.lw = w - geometry.w_low;
  geometry.hh = 1 - geometry.lh;
  geometry.hw = 1 - geometry.lw;
  const int w_stride = nheads * channels;
  const int h_stride = width * w_stride;
  geometry.h_low_ptr_offset = geometry.h_low * h_stride;
  geometry.h_high_ptr_offset = geometry.h_low_ptr_offset + h_stride;
  geometry.w_low_ptr_offset = geometry.w_low * w_stride;
  geometry.w_high_ptr_offset = geometry.w_low_ptr_offset + w_stride;
  geometry.base_ptr = m * channels + c;
  geometry.w1 = geometry.hh * geometry.hw;
  geometry.w2 = geometry.hh * geometry.lw;
  geometry.w3 = geometry.lh * geometry.hw;
  geometry.w4 = geometry.lh * geometry.lw;
  return geometry;
}

/// Accumulate supported corners of a sample within the one-pixel halo while invoking the chosen
/// derivative policy.
template <typename scalar_t, typename CornerPolicy>
__device__ scalar_t ms_deform_attn_apply_bilinear_corners(
    const scalar_t* bottom_data, const BilinearSampleGeometry<scalar_t>& geometry,
    CornerPolicy&& policy) {
  scalar_t value = 0;
  if (geometry.h_low >= 0 && geometry.w_low >= 0) {
    const int ptr = geometry.h_low_ptr_offset + geometry.w_low_ptr_offset + geometry.base_ptr;
    const scalar_t corner_value = bottom_data[ptr];
    value += geometry.w1 * corner_value;
    policy.corner(0, ptr, geometry.w1, corner_value, geometry);
  }
  if (geometry.h_low >= 0 && geometry.w_high <= geometry.width - 1) {
    const int ptr = geometry.h_low_ptr_offset + geometry.w_high_ptr_offset + geometry.base_ptr;
    const scalar_t corner_value = bottom_data[ptr];
    value += geometry.w2 * corner_value;
    policy.corner(1, ptr, geometry.w2, corner_value, geometry);
  }
  if (geometry.h_high <= geometry.height - 1 && geometry.w_low >= 0) {
    const int ptr = geometry.h_high_ptr_offset + geometry.w_low_ptr_offset + geometry.base_ptr;
    const scalar_t corner_value = bottom_data[ptr];
    value += geometry.w3 * corner_value;
    policy.corner(2, ptr, geometry.w3, corner_value, geometry);
  }
  if (geometry.h_high <= geometry.height - 1 && geometry.w_high <= geometry.width - 1) {
    const int ptr = geometry.h_high_ptr_offset + geometry.w_high_ptr_offset + geometry.base_ptr;
    const scalar_t corner_value = bottom_data[ptr];
    value += geometry.w4 * corner_value;
    policy.corner(3, ptr, geometry.w4, corner_value, geometry);
  }
  return policy.finish(value);
}

/// Selects interpolation without accumulating any gradient side effects.
template <typename scalar_t>
struct BilinearForwardPolicy {
  /// Leave derivative buffers untouched when visiting a forward sample corner.
  __device__ void corner(int, int, scalar_t, scalar_t,
                         const BilinearSampleGeometry<scalar_t>&) const {}

  /// Return the interpolated value without additional scaling.
  __device__ scalar_t finish(const scalar_t value) const { return value; }
};

/// Propagates one sample's derivatives while preserving exceptional gradient arithmetic at
/// zero-weight corners.
template <typename scalar_t, typename AccumulationPolicy, bool FiniteGradient>
struct BilinearBackwardPolicy {
  /// Supplies neighbor fractions and pixel extents for spatial derivatives.
  BilinearSampleGeometry<scalar_t> geometry{};
  /// Receives atomic contributions to shared values at supported corners.
  scalar_t* grad_value = nullptr;
  /// Points to the destination for the horizontal and vertical derivatives.
  scalar_t* grad_sampling_loc = nullptr;
  /// Points to the derivative of this sample's attention weight.
  scalar_t* grad_attn_weight = nullptr;
  /// Carries the upstream output derivative before attention weighting.
  scalar_t top_grad = 0;
  /// Carries the attention-scaled derivative used for value and position updates.
  scalar_t top_grad_value = 0;
  /// Accumulates signed vertical contributions from each visited neighbor.
  scalar_t grad_h_weight = 0;
  /// Accumulates signed horizontal contributions from each visited neighbor.
  scalar_t grad_w_weight = 0;
  /// Selects private writes or atomic updates for location and weight results.
  AccumulationPolicy accumulation_policy{};

  /// Accumulate corner derivatives and apply nonfinite incoming factors separately to preserve zero
  /// times infinity or NaN.
  __device__ void corner(int corner_index, int ptr, scalar_t weight, scalar_t corner_value,
                         const BilinearSampleGeometry<scalar_t>&) {
    scalar_t h_factor = 0, w_factor = 0;
    switch (corner_index) {
      case 0:
        h_factor = -geometry.hw;
        w_factor = -geometry.hh;
        break;
      case 1:
        h_factor = -geometry.lw;
        w_factor = geometry.hh;
        break;
      case 2:
        h_factor = geometry.hw;
        w_factor = -geometry.lh;
        break;
      default:
        h_factor = geometry.lw;
        w_factor = geometry.lh;
        break;
    }
    // Normally factor the incoming gradient out of the corner sum. For an
    // exceptional cotangent, each valid corner must still evaluate 0 * Inf/NaN
    // as grid_sample does, even if another corner has a nonzero derivative.
    if constexpr (FiniteGradient) {
      grad_h_weight += h_factor * corner_value;
      grad_w_weight += w_factor * corner_value;
    } else {
      grad_h_weight += h_factor * corner_value * top_grad_value;
      grad_w_weight += w_factor * corner_value * top_grad_value;
    }
    gpuAtomicAdd(grad_value + ptr, weight * top_grad_value);
  }

  /// Store normalized coordinate and attention derivatives after combining the supported values.
  __device__ scalar_t finish(const scalar_t value) {
    const auto multiplier = FiniteGradient ? top_grad_value : scalar_t{1};
    accumulation_policy.template store<scalar_t>(
        grad_sampling_loc, grad_attn_weight,
        {grad_h_weight, grad_w_weight, top_grad, multiplier, value, geometry.height,
         geometry.width});
    return value;
  }
};

/// Assigns an individual derivative to an exclusively owned output.
template <typename ValueT>
struct BilinearDirectStoreOp {
  /// Write the supplied scalar directly through its destination pointer.
  __device__ void operator()(ValueT* destination, const ValueT value) const {
    *destination = value;
  }
};

/// Accumulates derivatives into destinations shared by concurrent CUDA threads.
template <typename ValueT>
struct BilinearAtomicStoreOp {
  /// Add one scalar to its destination with a device atomic operation.
  __device__ void operator()(ValueT* destination, const ValueT value) const {
    gpuAtomicAdd(destination, value);
  }
};

/// Bundles the factors needed to convert pixel derivatives to normalized sample gradients.
template <typename ValueT, typename StoreOp>
struct BilinearAccumulatorValues {
  /// Supplies the vertical derivative accumulated before height normalization.
  ValueT grad_h_weight;
  /// Supplies the horizontal derivative accumulated before width normalization.
  ValueT grad_w_weight;
  /// Scales the interpolated value for differentiation with respect to attention.
  ValueT top_grad;
  /// Scales spatial derivatives unless exceptional values already required per-corner
  /// multiplication.
  ValueT top_grad_value;
  /// Carries the interpolated input used by the attention derivative.
  ValueT value;
  /// Converts vertical pixel derivatives to normalized-coordinate units.
  int height_value;
  /// Converts horizontal pixel derivatives to normalized-coordinate units.
  int width_value;
};

/// Apply the store operation to scaled horizontal, vertical and attention derivatives.
template <typename ValueT, typename StoreOp>
__device__ void store_bilinear_accumulator_values(
    const StoreOp& store_op, ValueT* grad_sampling_loc, ValueT* grad_attn_weight,
    const BilinearAccumulatorValues<ValueT, StoreOp>& values) {
  store_op(grad_attn_weight, values.top_grad * values.value);
  store_op(grad_sampling_loc, values.width_value * values.grad_w_weight * values.top_grad_value);
  store_op(grad_sampling_loc + 1,
           values.height_value * values.grad_h_weight * values.top_grad_value);
}

/// Binds a scalar storage strategy to the final bilinear derivative calculation.
template <template <typename> class StoreOp>
struct BilinearAccumulatorPolicy {
  /// Instantiate the chosen write operation for the current gradient scalar type.
  template <typename ValueT>
  __device__ void store(ValueT* grad_sampling_loc, ValueT* grad_attn_weight,
                        const BilinearAccumulatorValues<ValueT, StoreOp<ValueT>>& values) const {
    store_bilinear_accumulator_values(StoreOp<ValueT>{}, grad_sampling_loc, grad_attn_weight,
                                      values);
  }
};

/// Writes each channel's contribution to a private reduction slot.
using BilinearDirectAccumulatorPolicy = BilinearAccumulatorPolicy<BilinearDirectStoreOp>;
/// Adds channel contributions directly into shared gradient destinations.
using BilinearAtomicAccumulatorPolicy = BilinearAccumulatorPolicy<BilinearAtomicStoreOp>;

/// Run the corner traversal with the selected finite-gradient handling and output accumulation
/// policy.
template <bool FiniteGradient, typename scalar_t, typename AccumulationPolicy>
__device__ void ms_deform_attn_bilinear_backward(const scalar_t* bottom_data,
                                                 const BilinearSampleGeometry<scalar_t>& geometry,
                                                 const scalar_t top_grad,
                                                 const scalar_t top_grad_value,
                                                 scalar_t* grad_value, scalar_t* grad_sampling_loc,
                                                 scalar_t* grad_attn_weight,
                                                 const AccumulationPolicy& accumulation_policy) {
  BilinearBackwardPolicy<scalar_t, AccumulationPolicy, FiniteGradient> policy{
    geometry, grad_value, grad_sampling_loc,   grad_attn_weight, top_grad, top_grad_value,
    0,        0,          accumulation_policy,
  };
  (void)ms_deform_attn_apply_bilinear_corners(bottom_data, geometry, policy);
}

/// Compute one bilinear backward sample and choose the arithmetic path from the scaled upstream
/// derivative.
template <typename scalar_t, typename AccumulationPolicy>
__device__ void ms_deform_attn_col2im_bilinear(const scalar_t* bottom_data, const int height,
                                               const int width, const int nheads,
                                               const int channels, const scalar_t h,
                                               const scalar_t w, const int m, const int c,
                                               const scalar_t top_grad, const scalar_t attn_weight,
                                               scalar_t* grad_value, scalar_t* grad_sampling_loc,
                                               scalar_t* grad_attn_weight,
                                               const AccumulationPolicy& accumulation_policy) {
  const BilinearSampleGeometry<scalar_t> geometry =
      make_bilinear_sample_geometry(height, width, nheads, channels, h, w, m, c);
  const scalar_t top_grad_value = top_grad * attn_weight;
  if (isfinite(top_grad_value)) {
    ms_deform_attn_bilinear_backward<true>(bottom_data, geometry, top_grad, top_grad_value,
                                           grad_value, grad_sampling_loc, grad_attn_weight,
                                           accumulation_policy);
  } else {
    ms_deform_attn_bilinear_backward<false>(bottom_data, geometry, top_grad, top_grad_value,
                                            grad_value, grad_sampling_loc, grad_attn_weight,
                                            accumulation_policy);
  }
}

/// Interpolate a value for one head and channel with zero contribution from unsupported neighbors.
template <typename scalar_t>
__device__ scalar_t ms_deform_attn_im2col_bilinear(const scalar_t*& bottom_data, const int& height,
                                                   const int& width, const int& nheads,
                                                   const int& channels, const scalar_t& h,
                                                   const scalar_t& w, const int& m, const int& c) {
  const BilinearSampleGeometry<scalar_t> geometry =
      make_bilinear_sample_geometry(height, width, nheads, channels, h, w, m, c);
  return ms_deform_attn_apply_bilinear_corners(bottom_data, geometry,
                                               BilinearForwardPolicy<scalar_t>{});
}

/// Combines shared gradient entries by a linear traversal for small channel counts.
template <typename scalar_t, typename SizeT>
struct SharedLinearGradientReduction {
  /// Specifies how many shared gradient triples contribute to the serial sum.
  SizeT thread_count = 0;

  /// Sum the cached position and attention gradients into the leading entry.
  __device__ void operator()(scalar_t* cache_grad_sampling_loc, scalar_t* cache_grad_attn_weight,
                             const unsigned int tid) const {
    if (tid != 0) {
      return;
    }
    scalar_t grad_w = cache_grad_sampling_loc[0];
    scalar_t grad_h = cache_grad_sampling_loc[1];
    scalar_t grad_a = cache_grad_attn_weight[0];
    int sid = 2;
    for (SizeT lane = 1; lane < thread_count; ++lane) {
      grad_w += cache_grad_sampling_loc[sid];
      grad_h += cache_grad_sampling_loc[sid + 1];
      grad_a += cache_grad_attn_weight[lane];
      sid += 2;
    }
    cache_grad_sampling_loc[0] = grad_w;
    cache_grad_sampling_loc[1] = grad_h;
    cache_grad_attn_weight[0] = grad_a;
  }
};

/// Add one cached pair of location derivatives and its attention derivative into another slot.
template <typename scalar_t>
__device__ void add_cached_gradient(scalar_t* sampling, scalar_t* attention,
                                    std::size_t destination, std::size_t source) {
  attention[destination] += attention[source];
  sampling[destination * 2U] += sampling[source * 2U];
  sampling[destination * 2U + 1U] += sampling[source * 2U + 1U];
}

/// Reduces a power-of-two channel group by synchronizing after each halving step.
template <typename scalar_t, typename SizeT>
struct SharedTreeGradientReduction {
  /// Sets the initial width of the pairwise shared-memory tree.
  SizeT thread_count = 0;

  /// Combine paired cache entries until the block's sum remains in slot zero.
  __device__ void operator()(scalar_t* cache_grad_sampling_loc, scalar_t* cache_grad_attn_weight,
                             const unsigned int tid) const {
    for (SizeT s = thread_count / 2; s > 0; s >>= 1) {
      if (tid < s) {
        add_cached_gradient(cache_grad_sampling_loc, cache_grad_attn_weight, tid, tid + s);
      }
      __syncthreads();
    }
  }
};

/// Extends the shared reduction tree to handle an odd number of remaining entries.
template <typename scalar_t, typename SizeT>
struct SharedTreeGradientReductionV2 {
  /// Defines the initial active width including unpaired channel contributions.
  SizeT thread_count = 0;

  /// Fold an extra entry into each odd reduction level before the next block barrier.
  __device__ void operator()(scalar_t* cache_grad_sampling_loc, scalar_t* cache_grad_attn_weight,
                             const unsigned int tid) const {
    for (SizeT s = thread_count / 2, spre = thread_count; s > 0; s >>= 1, spre >>= 1) {
      if (tid < s) {
        add_cached_gradient(cache_grad_sampling_loc, cache_grad_attn_weight, tid, tid + s);
        if (tid + (s << 1) < spre) {
          add_cached_gradient(cache_grad_sampling_loc, cache_grad_attn_weight, tid, tid + (s << 1));
        }
      }
      __syncthreads();
    }
  }
};

/// Transfers the reduced location and attention gradients using the chosen scalar writer.
template <typename scalar_t, typename StoreOp>
struct GradientStore {
  /// Publish the two position components and attention total from the first shared slots.
  __device__ void operator()(scalar_t* grad_sampling_loc, scalar_t* grad_attn_weight,
                             const scalar_t* cache_grad_sampling_loc,
                             const scalar_t* cache_grad_attn_weight) const {
    const StoreOp store_op{};
    store_op(grad_sampling_loc, cache_grad_sampling_loc[0]);
    store_op(grad_sampling_loc + 1, cache_grad_sampling_loc[1]);
    store_op(grad_attn_weight, cache_grad_attn_weight[0]);
  }
};

/// Assigns final gradients when exactly one block owns the sample.
template <typename scalar_t>
using DirectGradientStore = GradientStore<scalar_t, BilinearDirectStoreOp<scalar_t>>;
/// Combines gradient totals when several blocks contribute to a sample.
template <typename scalar_t>
using AtomicGradientStore = GradientStore<scalar_t, BilinearAtomicStoreOp<scalar_t>>;

/// Collects one feature level's data, location and derivative destinations for a single channel.
template <typename scalar_t>
struct MsDeformableCol2ImPointArgs {
  /// Addresses the current level's first input value.
  const scalar_t* data_value_ptr = nullptr;
  /// Supplies the sampled map's height in pixels.
  int spatial_h = 0;
  /// Supplies the sampled map's width in pixels.
  int spatial_w = 0;
  /// Determines the spacing between spatial sites together with the channel count.
  int num_heads = 0;
  /// Specifies the contiguous channel span of one head.
  int channels = 0;
  /// Carries the normalized horizontal sampling coordinate.
  scalar_t loc_w = 0;
  /// Carries the normalized vertical sampling coordinate.
  scalar_t loc_h = 0;
  /// Identifies the head within each sampled pixel.
  int m_col = 0;
  /// Selects the channel whose contribution this thread evaluates.
  int c_col = 0;
  /// Provides the upstream derivative at the current output component.
  scalar_t top_grad = 0;
  /// Scales the sampled value's contribution to the attention output.
  scalar_t weight = 0;
  /// Accumulates value gradients relative to this feature level.
  scalar_t* grad_value_ptr = nullptr;
  /// Addresses both location derivatives of the current point.
  scalar_t* grad_sampling_loc = nullptr;
  /// Addresses the scalar weight derivative shared across channels.
  scalar_t* grad_attn_weight = nullptr;
};

/// Evaluate supported points including the negative-one boundary and preserve nonfinite attention
/// gradients outside support.
template <typename scalar_t, typename AccumulationPolicy>
__device__ inline void ms_deformable_col2im_apply_point(
    const MsDeformableCol2ImPointArgs<scalar_t>& point, scalar_t* grad_sampling_loc,
    scalar_t* grad_attn_weight, const AccumulationPolicy& accumulation_policy) {
  const scalar_t h_im = normalized_grid_pixel_coordinate(point.loc_h, point.spatial_h);
  const scalar_t w_im = normalized_grid_pixel_coordinate(point.loc_w, point.spatial_w);
  // At -1 the selected bilinear branch has an in-bounds, zero-weight
  // neighbor. Its coordinate derivative and exceptional values still matter.
  if (h_im >= -1 && w_im >= -1 && h_im < point.spatial_h && w_im < point.spatial_w) {
    ms_deform_attn_col2im_bilinear(point.data_value_ptr, point.spatial_h, point.spatial_w,
                                   point.num_heads, point.channels, h_im, w_im, point.m_col,
                                   point.c_col, point.top_grad, point.weight, point.grad_value_ptr,
                                   grad_sampling_loc, grad_attn_weight, accumulation_policy);
  } else if (!isfinite(point.top_grad)) {
    // The reference samples zero before multiplying by attention. Empty grid
    // support has no value/location derivatives, but dAttention = g * 0.
    accumulation_policy.template store<scalar_t>(
        grad_sampling_loc, grad_attn_weight,
        {0, 0, point.top_grad, 0, 0, point.spatial_h, point.spatial_w});
  }
}

/// Stage channel contributions in shared memory, reduce them and publish the resulting point
/// gradients.
template <typename scalar_t, typename ReductionFn, typename StoreFn>
__device__ inline void ms_deformable_col2im_reduce_point(
    const MsDeformableCol2ImPointArgs<scalar_t>& point, scalar_t* cache_grad_sampling_loc,
    scalar_t* cache_grad_attn_weight, const unsigned int tid, const ReductionFn& reduction_fn,
    const StoreFn& store_fn) {
  *(cache_grad_sampling_loc + (tid << 1)) = 0;
  *(cache_grad_sampling_loc + ((tid << 1) + 1)) = 0;
  *(cache_grad_attn_weight + tid) = 0;
  ms_deformable_col2im_apply_point(point, cache_grad_sampling_loc + (tid << 1),
                                   cache_grad_attn_weight + tid, BilinearDirectAccumulatorPolicy{});
  __syncthreads();
  reduction_fn(cache_grad_sampling_loc, cache_grad_attn_weight, tid);
  __syncthreads();
  if (tid == 0) {
    store_fn(point.grad_sampling_loc, point.grad_attn_weight, cache_grad_sampling_loc,
             cache_grad_attn_weight);
  }
  __syncthreads();
}

/// Coordinates a shared cache and block reduction for one backward sampling point.
template <typename scalar_t, typename ReductionFn, typename StoreFn>
struct SharedMemoryCol2ImPointReducer {
  /// Holds two position derivatives per participating thread.
  scalar_t* cache_grad_sampling_loc = nullptr;
  /// Holds one cached attention contribution per thread.
  scalar_t* cache_grad_attn_weight = nullptr;
  /// Indexes this thread's private entries in the block cache.
  unsigned int tid = 0;
  /// Chooses how the block combines the cached channel contributions.
  ReductionFn reduction{};
  /// Chooses whether the block result requires atomic accumulation.
  StoreFn store{};

  /// Evaluate one point through the configured cache, reduction and store operations.
  __device__ void operator()(const MsDeformableCol2ImPointArgs<scalar_t>& point) const {
    ms_deformable_col2im_reduce_point(point, cache_grad_sampling_loc, cache_grad_attn_weight, tid,
                                      reduction, store);
  }
};

/// Bypasses the block cache and combines point gradients directly in global memory.
template <typename scalar_t>
struct GlobalMemoryCol2ImPointReducer {
  /// Evaluate a channel's point contribution with atomic accumulation.
  __device__ void operator()(const MsDeformableCol2ImPointArgs<scalar_t>& point) const {
    ms_deformable_col2im_apply_point(point, point.grad_sampling_loc, point.grad_attn_weight,
                                     BilinearAtomicAccumulatorPolicy{});
  }
};

/// Traverse query components and feature levels, applying the supplied reducer at each sampling
/// point.
template <typename scalar_t, typename PointReducer>
__device__ inline void ms_deformable_col2im_kernel_body(
    const int index, const scalar_t* grad_col, const scalar_t* data_value,
    const ms_deform_attn_launch::DeviceLayout& data_layout, const scalar_t* data_sampling_loc,
    const scalar_t* data_attn_weight, const int spatial_size, const int num_heads,
    const int channels, const int num_levels, const int num_query, const int num_point,
    scalar_t* grad_value, scalar_t* grad_sampling_loc, scalar_t* grad_attn_weight,
    const PointReducer& point_reducer) {
  int temp = index;
  const int c_col = temp % channels;
  temp /= channels;
  const int sampling_index = temp;
  const int m_col = temp % num_heads;
  temp /= num_heads;
  temp /= num_query;
  const int b_col = temp;
  const scalar_t top_grad = grad_col[index];
  int data_weight_ptr = sampling_index * num_levels * num_point;
  int data_loc_w_ptr = data_weight_ptr << 1;
  grad_sampling_loc += data_weight_ptr << 1;
  grad_attn_weight += data_weight_ptr;
  const int qid_stride = num_heads * channels;
  const int data_value_ptr_init_offset = b_col * spatial_size * qid_stride;
  for (int l_col = 0; l_col < num_levels; ++l_col) {
    const int level_start_id = static_cast<int>(data_layout.level_start_index[l_col]);
    const int spatial_h = data_layout.spatial_shapes[l_col][0];
    const int spatial_w = data_layout.spatial_shapes[l_col][1];
    const int value_ptr_offset = data_value_ptr_init_offset + level_start_id * qid_stride;
    const scalar_t* data_value_ptr = data_value + value_ptr_offset;
    scalar_t* grad_value_ptr = grad_value + value_ptr_offset;
    for (int p_col = 0; p_col < num_point; ++p_col) {
      const scalar_t loc_w = data_sampling_loc[data_loc_w_ptr];
      const scalar_t loc_h = data_sampling_loc[data_loc_w_ptr + 1];
      const scalar_t weight = data_attn_weight[data_weight_ptr];
      point_reducer(MsDeformableCol2ImPointArgs<scalar_t>{
        data_value_ptr, spatial_h, spatial_w, num_heads, channels, loc_w, loc_h, m_col, c_col,
        top_grad, weight, grad_value_ptr, grad_sampling_loc, grad_attn_weight});
      ++data_weight_ptr;
      data_loc_w_ptr += 2;
      ++grad_attn_weight;
      grad_sampling_loc += 2;
    }
  }
}

/// Declares the common input and dimension parameters shared by the attention kernels.
#define MMLTK_ML_LAYERS_DEFORM_COMMON_INPUT_PARAMS(scalar_t)                                     \
  const scalar_t *data_value, const ms_deform_attn_launch::DeviceLayout data_layout,             \
      const scalar_t *data_sampling_loc, const scalar_t *data_attn_weight, const int batch_size, \
      const int spatial_size, const int num_heads, const int channels, const int num_levels,     \
      const int num_query, const int num_point
/// Adds the output buffer to the shared forward parameter list.
#define MMLTK_ML_LAYERS_DEFORM_IM2COL_PARAMS(scalar_t) \
  MMLTK_ML_LAYERS_DEFORM_COMMON_INPUT_PARAMS(scalar_t), scalar_t* data_col
/// Extends the common inputs with upstream derivatives and gradient destinations.
#define MMLTK_ML_LAYERS_DEFORM_COL2IM_PARAMS(scalar_t)                            \
  const scalar_t *grad_col, MMLTK_ML_LAYERS_DEFORM_COMMON_INPUT_PARAMS(scalar_t), \
      scalar_t *grad_value, scalar_t *grad_sampling_loc, scalar_t *grad_attn_weight

/// Compute weighted bilinear samples across levels and points for each output channel.
template <typename scalar_t>
__global__ void ms_deformable_im2col_gpu_kernel(const int n,
                                                MMLTK_ML_LAYERS_DEFORM_IM2COL_PARAMS(scalar_t)) {
  MMLTK_ML_LAYERS_CUDA_KERNEL_LOOP(index, n) {
    int _temp = static_cast<int>(index);
    const int c_col = _temp % channels;
    _temp /= channels;
    const int sampling_index = _temp;
    const int m_col = _temp % num_heads;
    _temp /= num_heads;
    _temp /= num_query;
    const int b_col = _temp;
    scalar_t* data_col_ptr = data_col + index;
    int data_weight_ptr = sampling_index * num_levels * num_point;
    int data_loc_w_ptr = data_weight_ptr << 1;
    const int qid_stride = num_heads * channels;
    const int data_value_ptr_init_offset = b_col * spatial_size * qid_stride;
    scalar_t col = 0;
    scalar_t weighted_samples[4]{};
    const bool short_reduction = num_levels * num_point <= 4;
    for (int l_col = 0; l_col < num_levels; ++l_col) {
      const int level_start_id = static_cast<int>(data_layout.level_start_index[l_col]);
      const int spatial_h = data_layout.spatial_shapes[l_col][0];
      const int spatial_w = data_layout.spatial_shapes[l_col][1];
      const scalar_t* data_value_ptr =
          data_value + (data_value_ptr_init_offset + level_start_id * qid_stride);
      for (int p_col = 0; p_col < num_point; ++p_col) {
        const scalar_t loc_w = data_sampling_loc[data_loc_w_ptr];
        const scalar_t loc_h = data_sampling_loc[data_loc_w_ptr + 1];
        const scalar_t weight = data_attn_weight[data_weight_ptr];
        const scalar_t h_im = normalized_grid_pixel_coordinate(loc_h, spatial_h);
        const scalar_t w_im = normalized_grid_pixel_coordinate(loc_w, spatial_w);
        scalar_t sampled = 0;
        if (h_im >= -1 && w_im >= -1 && h_im < spatial_h && w_im < spatial_w) {
          sampled = ms_deform_attn_im2col_bilinear(data_value_ptr, spatial_h, spatial_w, num_heads,
                                                   channels, h_im, w_im, m_col, c_col);
        }
        if (short_reduction) {
          // The RF-DETR presets reduce two or four separately rounded FP32
          // products. Match ATen's descending-lane sum, including a three-point
          // tail, while retaining the general fused reduction for larger layouts.
          weighted_samples[l_col * num_point + p_col] = __fmul_rn(sampled, weight);
        } else {
          col += sampled * weight;
        }
        data_weight_ptr += 1;
        data_loc_w_ptr += 2;
      }
    }
    *data_col_ptr = short_reduction ? (weighted_samples[0] + weighted_samples[2]) +
                                          (weighted_samples[1] + weighted_samples[3])
                                    : col;
  }
}

/// Construct a block reducer over the supplied shared arrays and invoke the backward traversal.
#define MMLTK_ML_LAYERS_SHARED_COL2IM_KERNEL_BODY(                                                 \
    cache_grad_sampling_loc_expr, cache_grad_attn_weight_expr, reduction_count_expr,               \
    reduction_type_expr, store_type_expr)                                                          \
  const unsigned int tid = threadIdx.x;                                                            \
  ms_deformable_col2im_kernel_body(                                                                \
      index, grad_col, data_value, data_layout, data_sampling_loc, data_attn_weight, spatial_size, \
      num_heads, channels, num_levels, num_query, num_point, grad_value, grad_sampling_loc,        \
      grad_attn_weight,                                                                            \
      SharedMemoryCol2ImPointReducer<scalar_t, reduction_type_expr<scalar_t, unsigned int>,        \
                                     store_type_expr<scalar_t>>{                                   \
        cache_grad_sampling_loc_expr, cache_grad_attn_weight_expr, tid,                            \
        reduction_type_expr<scalar_t, unsigned int>{reduction_count_expr},                         \
        store_type_expr<scalar_t>{}})
/// Define a backward kernel with compile-time block size and statically allocated gradient caches.
#define MMLTK_ML_LAYERS_DEFINE_STATIC_SHM_COL2IM_KERNEL(kernel_name, reduction_type, store_type) \
  template <typename scalar_t, unsigned int blockSize>                                           \
  __global__ void kernel_name(const int n, MMLTK_ML_LAYERS_DEFORM_COL2IM_PARAMS(scalar_t)) {     \
    MMLTK_ML_LAYERS_CUDA_KERNEL_LOOP(index, n) {                                                 \
      __shared__ scalar_t cache_grad_sampling_loc[blockSize * 2];                                \
      __shared__ scalar_t cache_grad_attn_weight[blockSize];                                     \
      MMLTK_ML_LAYERS_SHARED_COL2IM_KERNEL_BODY(cache_grad_sampling_loc, cache_grad_attn_weight, \
                                                blockSize, reduction_type, store_type);          \
    }                                                                                            \
  }
/// Define a backward kernel whose shared gradient buffers are sized at launch.
#define MMLTK_ML_LAYERS_DEFINE_DYNAMIC_SHM_COL2IM_KERNEL(kernel_name, reduction_type, store_type) \
  template <typename scalar_t>                                                                    \
  __global__ void kernel_name(const int n, MMLTK_ML_LAYERS_DEFORM_COL2IM_PARAMS(scalar_t)) {      \
    MMLTK_ML_LAYERS_CUDA_KERNEL_LOOP(index, n) {                                                  \
      extern __shared__ int shared_storage[];                                                     \
      scalar_t* cache_grad_sampling_loc = reinterpret_cast<scalar_t*>(shared_storage);            \
      scalar_t* cache_grad_attn_weight = cache_grad_sampling_loc + 2 * blockDim.x;                \
      MMLTK_ML_LAYERS_SHARED_COL2IM_KERNEL_BODY(cache_grad_sampling_loc, cache_grad_attn_weight,  \
                                                static_cast<unsigned int>(blockDim.x),            \
                                                reduction_type, store_type);                      \
    }                                                                                             \
  }
/// Sum a fixed small group of channels linearly and assign its point gradients.
MMLTK_ML_LAYERS_DEFINE_STATIC_SHM_COL2IM_KERNEL(
    ms_deformable_col2im_gpu_kernel_shm_blocksize_aware_reduce_v1, SharedLinearGradientReduction,
    DirectGradientStore);
/// Tree-reduce a fixed power-of-two channel group into one directly written result.
MMLTK_ML_LAYERS_DEFINE_STATIC_SHM_COL2IM_KERNEL(
    ms_deformable_col2im_gpu_kernel_shm_blocksize_aware_reduce_v2, SharedTreeGradientReduction,
    DirectGradientStore);
/// Linearly reduce a runtime-sized channel group in dynamic shared memory.
MMLTK_ML_LAYERS_DEFINE_DYNAMIC_SHM_COL2IM_KERNEL(ms_deformable_col2im_gpu_kernel_shm_reduce_v1,
                                                 SharedLinearGradientReduction,
                                                 DirectGradientStore);
/// Reduce variable channel counts with odd-entry handling and exclusive result writes.
MMLTK_ML_LAYERS_DEFINE_DYNAMIC_SHM_COL2IM_KERNEL(ms_deformable_col2im_gpu_kernel_shm_reduce_v2,
                                                 SharedTreeGradientReductionV2,
                                                 DirectGradientStore);
/// Atomically combine the tree-reduced results of multiple channel blocks.
MMLTK_ML_LAYERS_DEFINE_DYNAMIC_SHM_COL2IM_KERNEL(
    ms_deformable_col2im_gpu_kernel_shm_reduce_v2_multi_blocks, SharedTreeGradientReductionV2,
    AtomicGradientStore);
#undef MMLTK_ML_LAYERS_DEFINE_DYNAMIC_SHM_COL2IM_KERNEL
#undef MMLTK_ML_LAYERS_DEFINE_STATIC_SHM_COL2IM_KERNEL
#undef MMLTK_ML_LAYERS_SHARED_COL2IM_KERNEL_BODY

/// Accumulate channel derivatives globally when the channel layout prevents block reduction.
template <typename scalar_t>
__global__ void ms_deformable_col2im_gpu_kernel_gm(const int n,
                                                   MMLTK_ML_LAYERS_DEFORM_COL2IM_PARAMS(scalar_t)) {
  MMLTK_ML_LAYERS_CUDA_KERNEL_LOOP(index, n) {
    ms_deformable_col2im_kernel_body(
        index, grad_col, data_value, data_layout, data_sampling_loc, data_attn_weight, spatial_size,
        num_heads, channels, num_levels, num_query, num_point, grad_value, grad_sampling_loc,
        grad_attn_weight, GlobalMemoryCol2ImPointReducer<scalar_t>{});
  }
}

/// Packages chunk-local pointers and dimensions for choosing a backward kernel.
template <typename scalar_t>
struct MsDeformableCol2ImLaunchArgs : ms_deform_attn_launch::AttentionShape {
  /// Points to incoming query gradients for this chunk.
  const scalar_t* grad_col = nullptr;
  /// Addresses the flattened input features for the current examples.
  const scalar_t* data_value = nullptr;
  /// Passes the level shapes and starts by value to the chosen kernel.
  ms_deform_attn_launch::DeviceLayout data_layout{};
  /// Supplies coordinate pairs for the chunk's attention samples.
  const scalar_t* data_sampling_loc = nullptr;
  /// Supplies scalar coefficients aligned to those coordinate pairs.
  const scalar_t* data_attn_weight = nullptr;
  /// Counts examples in this launch including a potentially short last chunk.
  int batch_size = 0;
  /// Sets the channel block width capped at the CUDA thread limit.
  int num_threads = 0;
  /// Points to the chunk's initially zeroed input gradient storage.
  scalar_t* grad_value = nullptr;
  /// Receives the per-point location derivatives for these examples.
  scalar_t* grad_sampling_loc = nullptr;
  /// Receives the per-point weight derivatives for these examples.
  scalar_t* grad_attn_weight = nullptr;

  /// Count the linear output components requiring backward work.
  int num_kernels() const { return batch_size * num_query * num_heads * channels; }
};

/// Expand a validated launch record into the ordered backward kernel arguments.
#define MMLTK_ML_LAYERS_COL2IM_KERNEL_ARGS(args)                                                 \
  (args).num_kernels(), (args).grad_col, (args).data_value, (args).data_layout,                  \
      (args).data_sampling_loc, (args).data_attn_weight, (args).batch_size, (args).spatial_size, \
      (args).num_heads, (args).channels, (args).num_levels, (args).num_query, (args).num_point,  \
      (args).grad_value, (args).grad_sampling_loc, (args).grad_attn_weight

/// Compute storage in bytes for two coordinate gradients and one attention gradient per thread.
template <typename scalar_t>
inline int ms_deformable_col2im_dynamic_shared_bytes(
    const MsDeformableCol2ImLaunchArgs<scalar_t>& args) {
  return args.num_threads * 3 * sizeof(scalar_t);
}

/// Select grid size, block width, shared allocation and stream for a backward launch.
#define MMLTK_ML_LAYERS_COL2IM_LAUNCH_CONFIG(args, shared_bytes, stream)                    \
  ms_deform_attn_cuda_blocks((args).num_kernels(), (args).num_threads), (args).num_threads, \
      (shared_bytes), (stream)
/// Invoke a kernel templated on scalar type using the selected launch configuration.
#define MMLTK_ML_LAYERS_LAUNCH_COL2IM_KERNEL_1(args, stream, shared_bytes, kernel)        \
  kernel<scalar_t><<<MMLTK_ML_LAYERS_COL2IM_LAUNCH_CONFIG(args, shared_bytes, stream)>>>( \
      MMLTK_ML_LAYERS_COL2IM_KERNEL_ARGS(args))
/// Invoke a kernel specialized on scalar type and compile-time block width.
#define MMLTK_ML_LAYERS_LAUNCH_COL2IM_KERNEL_2(args, stream, shared_bytes, kernel, block_size) \
  kernel<scalar_t, block_size>                                                                 \
      <<<MMLTK_ML_LAYERS_COL2IM_LAUNCH_CONFIG(args, shared_bytes, stream)>>>(                  \
          MMLTK_ML_LAYERS_COL2IM_KERNEL_ARGS(args))

/// Launch forward interpolation across the query components of one batch chunk.
template <typename scalar_t>
void ms_deformable_im2col_cuda(cudaStream_t stream, const scalar_t* data_value,
                               ms_deform_attn_launch::DeviceLayout data_layout,
                               const scalar_t* data_sampling_loc, const scalar_t* data_attn_weight,
                               int batch_size, const ms_deform_attn_launch::AttentionShape& shape,
                               scalar_t* data_col) {
  const int num_kernels = batch_size * shape.num_query * shape.num_heads * shape.channels;
  const int num_threads = kMsDeformAttnCudaThreads;
  ms_deformable_im2col_gpu_kernel<scalar_t>
      <<<ms_deform_attn_cuda_blocks(num_kernels, num_threads), num_threads, 0, stream>>>(
          num_kernels, data_value, data_layout, data_sampling_loc, data_attn_weight, batch_size,
          shape.spatial_size, shape.num_heads, shape.channels, shape.num_levels, shape.num_query,
          shape.num_point, data_col);
}

/// Generate a launcher whose kernel has statically sized shared gradient arrays.
#define MMLTK_ML_LAYERS_DEFINE_COL2IM_BLOCKSIZE_AWARE_LAUNCHER(launcher_name, kernel_name) \
  template <typename scalar_t, unsigned int blockSize>                                     \
  inline void launcher_name(const MsDeformableCol2ImLaunchArgs<scalar_t>& args,            \
                            cudaStream_t stream) {                                         \
    MMLTK_ML_LAYERS_LAUNCH_COL2IM_KERNEL_2(args, stream, 0, kernel_name, blockSize);       \
  }
/// Generate a launcher with dynamic shared bytes computed from the thread count.
#define MMLTK_ML_LAYERS_DEFINE_COL2IM_DYNAMIC_LAUNCHER(launcher_name, kernel_name,        \
                                                       shared_bytes_expr)                 \
  template <typename scalar_t>                                                            \
  inline void launcher_name(const MsDeformableCol2ImLaunchArgs<scalar_t>& args,           \
                            cudaStream_t stream) {                                        \
    MMLTK_ML_LAYERS_LAUNCH_COL2IM_KERNEL_1(args, stream, shared_bytes_expr, kernel_name); \
  }
/// Submit the fixed-width linear reduction for a specialized small channel count.
MMLTK_ML_LAYERS_DEFINE_COL2IM_BLOCKSIZE_AWARE_LAUNCHER(
    launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v1,
    ms_deformable_col2im_gpu_kernel_shm_blocksize_aware_reduce_v1);
/// Submit the fixed-width tree reduction for a specialized channel count.
MMLTK_ML_LAYERS_DEFINE_COL2IM_BLOCKSIZE_AWARE_LAUNCHER(
    launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v2,
    ms_deformable_col2im_gpu_kernel_shm_blocksize_aware_reduce_v2);
/// Launch a runtime-sized linear shared reduction with direct result storage.
MMLTK_ML_LAYERS_DEFINE_COL2IM_DYNAMIC_LAUNCHER(launch_ms_deformable_col2im_cuda_shm_reduce_v1,
                                               ms_deformable_col2im_gpu_kernel_shm_reduce_v1,
                                               ms_deformable_col2im_dynamic_shared_bytes(args));
/// Launch a runtime-sized tree reduction for a single block per sample.
MMLTK_ML_LAYERS_DEFINE_COL2IM_DYNAMIC_LAUNCHER(launch_ms_deformable_col2im_cuda_shm_reduce_v2,
                                               ms_deformable_col2im_gpu_kernel_shm_reduce_v2,
                                               ms_deformable_col2im_dynamic_shared_bytes(args));
/// Submit multiple shared reductions per sample and combine their output atomically.
MMLTK_ML_LAYERS_DEFINE_COL2IM_DYNAMIC_LAUNCHER(
    launch_ms_deformable_col2im_cuda_shm_reduce_v2_multi_blocks,
    ms_deformable_col2im_gpu_kernel_shm_reduce_v2_multi_blocks,
    ms_deformable_col2im_dynamic_shared_bytes(args));

/// Submit global atomic accumulation without reserving shared gradient caches.
template <typename scalar_t>
inline void launch_ms_deformable_col2im_cuda_gm(const MsDeformableCol2ImLaunchArgs<scalar_t>& args,
                                                cudaStream_t stream) {
  MMLTK_ML_LAYERS_LAUNCH_COL2IM_KERNEL_1(args, stream, 0, ms_deformable_col2im_gpu_kernel_gm);
}

#undef MMLTK_ML_LAYERS_DEFINE_COL2IM_DYNAMIC_LAUNCHER
#undef MMLTK_ML_LAYERS_DEFINE_COL2IM_BLOCKSIZE_AWARE_LAUNCHER

/// Use multiple shared blocks for multiples of 1024 channels and global accumulation for other
/// oversized groups.
template <typename scalar_t>
inline void launch_ms_deformable_col2im_cuda_large_channels(
    const MsDeformableCol2ImLaunchArgs<scalar_t>& args, cudaStream_t stream) {
  if ((args.channels & 1023) == 0) {
    launch_ms_deformable_col2im_cuda_shm_reduce_v2_multi_blocks(args, stream);
  } else {
    launch_ms_deformable_col2im_cuda_gm(args, stream);
  }
}

/// Choose linear reduction below sixty-four channels and the odd-width tree otherwise.
template <typename scalar_t>
inline void launch_ms_deformable_col2im_cuda_dynamic_reduce(
    const MsDeformableCol2ImLaunchArgs<scalar_t>& args, cudaStream_t stream) {
  if (args.channels < 64) {
    launch_ms_deformable_col2im_cuda_shm_reduce_v1(args, stream);
  } else {
    launch_ms_deformable_col2im_cuda_shm_reduce_v2(args, stream);
  }
}

/// Map a channel count to a specific compile-time launcher instantiation.
#define MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(block_size, launcher) \
  case block_size:                                                 \
    launcher<scalar_t, block_size>(args, stream);                  \
    break
/// Enumerate the specialized small channel widths using linear reduction.
#define MMLTK_ML_LAYERS_DISPATCH_COL2IM_SPECIALIZED_CASES_V1()             \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                    \
      1, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v1);  \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                    \
      2, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v1);  \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                    \
      4, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v1);  \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                    \
      8, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v1);  \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                    \
      16, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v1); \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                    \
      32, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v1)
/// Enumerate fixed channel widths using the shared tree reduction.
#define MMLTK_ML_LAYERS_DISPATCH_COL2IM_SPECIALIZED_CASES_V2()              \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                     \
      64, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v2);  \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                     \
      128, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v2); \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                     \
      256, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v2); \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                     \
      512, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v2); \
  MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE(                                     \
      1024, launch_ms_deformable_col2im_cuda_shm_blocksize_aware_reduce_v2)

/// Prepare one backward chunk and dispatch according to channel count and shared reduction
/// eligibility.
template <typename scalar_t>
void ms_deformable_col2im_cuda(cudaStream_t stream, const scalar_t* grad_col,
                               const scalar_t* data_value,
                               ms_deform_attn_launch::DeviceLayout data_layout,
                               const scalar_t* data_sampling_loc, const scalar_t* data_attn_weight,
                               int batch_size, const ms_deform_attn_launch::AttentionShape& shape,
                               scalar_t* grad_value, scalar_t* grad_sampling_loc,
                               scalar_t* grad_attn_weight) {
  const int num_threads =
      (shape.channels > kMsDeformAttnCudaThreads) ? kMsDeformAttnCudaThreads : shape.channels;
  const MsDeformableCol2ImLaunchArgs<scalar_t> args{
    shape,      grad_col,    data_value, data_layout,       data_sampling_loc, data_attn_weight,
    batch_size, num_threads, grad_value, grad_sampling_loc, grad_attn_weight,
  };
  if (args.channels > 1024) {
    launch_ms_deformable_col2im_cuda_large_channels(args, stream);
    return;
  }
  switch (args.channels) {
    MMLTK_ML_LAYERS_DISPATCH_COL2IM_SPECIALIZED_CASES_V1();
    MMLTK_ML_LAYERS_DISPATCH_COL2IM_SPECIALIZED_CASES_V2();
    default:
      launch_ms_deformable_col2im_cuda_dynamic_reduce(args, stream);
      break;
  }
}

#undef MMLTK_ML_LAYERS_DISPATCH_COL2IM_SPECIALIZED_CASES_V2
#undef MMLTK_ML_LAYERS_DISPATCH_COL2IM_SPECIALIZED_CASES_V1
#undef MMLTK_ML_LAYERS_DISPATCH_COL2IM_CASE
#undef MMLTK_ML_LAYERS_LAUNCH_COL2IM_KERNEL_2
#undef MMLTK_ML_LAYERS_LAUNCH_COL2IM_KERNEL_1
#undef MMLTK_ML_LAYERS_COL2IM_LAUNCH_CONFIG
#undef MMLTK_ML_LAYERS_COL2IM_KERNEL_ARGS
#undef MMLTK_ML_LAYERS_DEFORM_COL2IM_PARAMS
#undef MMLTK_ML_LAYERS_DEFORM_IM2COL_PARAMS
#undef MMLTK_ML_LAYERS_DEFORM_COMMON_INPUT_PARAMS
#undef MMLTK_ML_LAYERS_CUDA_KERNEL_LOOP
}  // namespace mmltk::backend::ml::layers
