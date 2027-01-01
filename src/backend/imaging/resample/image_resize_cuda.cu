// SPDX-License-Identifier: MIT
// Öztireli/Gross (2015) perceptual downscaling; provenance in detail/perceptual_downscale_math.h.
#include "image_resize_cuda.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "detail/perceptual_downscale_views.h"
#include "detail/perceptual_downscale_accumulation.cuh"
#include "detail/perceptual_downscale_completion.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include <cuda.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <array>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

namespace mmltk::backend::imaging::resample {
namespace {
/// Use shared color math, image checks and completion tracking in the CUDA pipeline.
using namespace perceptual;
/// Round partial pixel groups and patch tiles up for kernel launches.
using frameworks::gpu::launch::ceil_div;
/// Launch 256 threads per block for reduction and sixteen-by-sixteen patches.
constexpr unsigned threads = 256;
/// Limit one active device workspace to 256 MiB.
constexpr std::size_t workspace_limit = std::size_t{256} * 1024U * 1024U;

/// Throw a runtime error containing the CUDA failure description on unsuccessful calls.
void require_cuda(cudaError_t status) {
  if (status != cudaSuccess)
    throw std::runtime_error(std::string("perceptual CUDA operation failed: ") +
                             cudaGetErrorString(status));
}

/// Cover work by ceiling division, capping grid-stride launches at 65,535 blocks.
unsigned grid_stride_blocks(std::size_t count, unsigned work_per_block = threads) {
  return static_cast<unsigned>(std::min<std::size_t>(ceil_div(count, work_per_block), 65535));
}

/// Borrow typed regions of one device allocation for all downscale kernels.
struct Workspace {
  /// Byte decoding and quantization thresholds initialized for packed color formats.
  TransferTable* transfer;
  /// Source footprint for each destination column.
  Footprint* x;
  /// Source footprint for each destination row.
  Footprint* y;
  /// Per-output-pixel means and variances written before patch construction.
  Moment* moments;
  /// Gain and center per patch shared by neighboring reconstructions.
  Coefficient* coefficients;
  /// Averaged coverage per pixel or null when filtering without alpha.
  float* alpha;
};

/// Partition previously sized device storage into lookup, axis, statistic, coefficient and optional
/// coverage arrays.
Workspace bind_workspace(void* storage, std::uint32_t width, std::uint32_t height, bool alpha) {
  const auto pixels = std::size_t(width) * height;
  Workspace result{};
  result.transfer = static_cast<TransferTable*>(storage);
  result.x = reinterpret_cast<Footprint*>(result.transfer + 1);
  result.y = result.x + width;
  result.moments = reinterpret_cast<Moment*>(result.y + height);
  result.coefficients = reinterpret_cast<Coefficient*>(result.moments + pixels);
  result.alpha = alpha ? reinterpret_cast<float*>(result.coefficients + pixels) : nullptr;
  return result;
}

/// Refresh selected axes or byte transfer thresholds in stream order.
__global__ void prepare_kernel(Workspace work, std::uint32_t sw, std::uint32_t sh, std::uint32_t dw,
                               std::uint32_t dh, bool axes, bool transfer) {
  for (std::size_t i = blockIdx.x * std::size_t(blockDim.x) + threadIdx.x;
       i < static_cast<std::size_t>(max(axes ? max(dw, dh) : 0U, transfer ? 256U : 0U));
       i += std::size_t(blockDim.x) * gridDim.x) {
    if (transfer && i < 256)
      work.transfer->linear[i] = decode(float(i) * (1.0F / 255.0F));
    if (axes && i < dw)
      work.x[i] = footprint(sw, dw, static_cast<std::uint32_t>(i));
    if (axes && i < dh)
      work.y[i] = footprint(sh, dh, static_cast<std::uint32_t>(i));
  }
}

/// Store one reduction result and clamp coverage for RGBA images.
template <RgbPixelFormat Format>
__device__ void write_moment(Workspace work, std::size_t i, Moment sum, float alpha) {
  work.moments[i] = sum;
  if constexpr (Format == RgbPixelFormat::RGBA8)
    work.alpha[i] = unit(alpha);
}

/// Assign each small footprint to one thread for a row-ordered weighted reduction.
template <RgbPixelFormat Format, bool Integer, typename Source>
__global__ void small_moments(Source source, Workspace work, std::uint32_t width,
                              std::size_t count) {
  for (std::size_t i = blockIdx.x * std::size_t(blockDim.x) + threadIdx.x; i < count;
       i += std::size_t(blockDim.x) * gridDim.x) {
    const auto fx = work.x[i % width], fy = work.y[i / width];
    MomentAccumulator sum;
    float alpha = 0;
    accumulate_serial<Format, Integer>(source, *work.transfer, fx, fy, sum, alpha);
    write_moment<Format>(work, i, sum.finish(), alpha);
  }
}

/// Cooperate across 256 lanes per footprint using adjacent reads and eight fixed shared-memory
/// reduction steps.
template <RgbPixelFormat Format, bool Integer, typename Source>
__global__ void large_moments(Source source, Workspace work, std::uint32_t width,
                              std::size_t count) {
  // One cooperative block per footprint. Source accesses are adjacent across
  // lanes even for a million-pixel footprint; the reduction uses fixed shared
  // storage and log2(256) steps, not a single-thread source-sized loop.
  constexpr unsigned components = Format == RgbPixelFormat::RGBA8 ? 8 : 7;
  __shared__ float partial[components][threads];
  for (std::size_t i = blockIdx.x; i < count; i += gridDim.x) {
    const auto fx = work.x[i % width], fy = work.y[i / width];
    MomentAccumulator accumulator;
    float alpha = 0;
    accumulate_strided<Format, Integer>(source, *work.transfer, fx, fy, threadIdx.x, blockDim.x,
                                        accumulator, alpha);
    Moment sum = accumulator.finish();
    for (int k = 0; k < 3; ++k) {
      partial[k][threadIdx.x] = sum.mean[k];
      partial[k + 3][threadIdx.x] = sum.variance[k];
    }
    partial[6][threadIdx.x] = accumulator.weight;
    if constexpr (Format == RgbPixelFormat::RGBA8)
      partial[7][threadIdx.x] = alpha;
    __syncthreads();
    for (unsigned stride = threads / 2; stride; stride /= 2) {
      if (threadIdx.x < stride) {
        const auto lane = threadIdx.x, other = lane + stride;
        Moment a, b;
        for (int k = 0; k < 3; ++k) {
          a.mean[k] = partial[k][lane];
          a.variance[k] = partial[k + 3][lane];
          b.mean[k] = partial[k][other];
          b.variance[k] = partial[k + 3][other];
        }
        const float aw = partial[6][lane], bw = partial[6][other];
        const auto combined = merge(a, aw, b, bw);
        for (int k = 0; k < 3; ++k) {
          partial[k][lane] = combined.mean[k];
          partial[k + 3][lane] = combined.variance[k];
        }
        partial[6][lane] = aw + bw;
        if constexpr (Format == RgbPixelFormat::RGBA8)
          partial[7][lane] =
              aw + bw > 0 ? (partial[7][lane] * aw + partial[7][other] * bw) / (aw + bw) : 0;
      }
      __syncthreads();
    }
    if (threadIdx.x == 0) {
      for (int k = 0; k < 3; ++k) {
        sum.mean[k] = partial[k][0];
        sum.variance[k] = partial[k + 3][0];
      }
      if constexpr (Format == RgbPixelFormat::RGBA8)
        alpha = partial[7][0];
      write_moment<Format>(work, i, sum, alpha);
    }
    __syncthreads();
  }
}

/// Compute each patch once from a sixteen-by-sixteen tile with a replicated right and bottom halo.
__global__ void coefficients_kernel(Workspace work, std::uint32_t width, std::uint32_t height,
                                    std::size_t tiles) {
  // Compact 16x16 tiles plus one right/bottom halo. Every patch ratio/sqrt
  // is computed exactly once and then reused by all four reconstructions.
  __shared__ Moment tile[17 * 17];
  const std::size_t columns = ceil_div(width, 16U);
  if (columns == 0 || height == 0)
    return;
  for (std::size_t index = blockIdx.x; index < tiles; index += gridDim.x) {
    const auto ox = (index % columns) * 16, oy = (index / columns) * 16;
    for (unsigned j = threadIdx.x; j < 17 * 17; j += threads) {
      const auto px = ox + j % 17, py = oy + j / 17;
      const auto x = px < width ? px : std::size_t(width) - 1,
                 y = py < height ? py : std::size_t(height) - 1;
      tile[j] = work.moments[y * width + x];
    }
    __syncthreads();
    const unsigned tx = threadIdx.x % 16, ty = threadIdx.x / 16;
    if (ox + tx < width && oy + ty < height) {
      const auto j = ty * 17 + tx;
      work.coefficients[(oy + ty) * width + ox + tx] =
          patch(tile[j], tile[j + 1], tile[j + 17], tile[j + 18]);
    }
    __syncthreads();
  }
}

/// Combine four adjacent coefficients per cell with clamped borders, then write encoded pixels.
template <RgbPixelFormat Format>
__global__ void output_kernel(Workspace work, RgbMutableImageView output, std::size_t count) {
  const auto width = output.layout.width;
  for (std::size_t i = blockIdx.x * std::size_t(blockDim.x) + threadIdx.x; i < count;
       i += std::size_t(blockDim.x) * gridDim.x) {
    const auto x = static_cast<std::uint32_t>(i % width), y = static_cast<std::uint32_t>(i / width);
    const auto left = x ? i - 1 : i, up = y ? i - width : i, corner = y ? left - width : left;
    float alpha = 1;
    if constexpr (Format == RgbPixelFormat::RGBA8)
      alpha = work.alpha[i];
    store<Format>(output, x, y,
                  reconstruct(work.moments[i], work.coefficients[i], work.coefficients[left],
                              work.coefficients[up], work.coefficients[corner]),
                  alpha, *work.transfer);
  }
}

/// Choose serial or cooperative accumulation by a conservative 64-sample bound and check each
/// kernel launch.
template <RgbPixelFormat Format, bool Integer, typename Source>
void launch(Source source, RgbMutableImageView output, Workspace work, cudaStream_t stream) {
  const std::size_t count = std::size_t(output.layout.width) * output.layout.height;
  // A fractional footprint can intersect ceil(ratio)+1 source pixels.
  const std::size_t fw = ceil_div(std::size_t(source.layout.width), output.layout.width) + 1;
  const std::size_t fh = ceil_div(std::size_t(source.layout.height), output.layout.height) + 1;
  if (fw <= 64 && fh <= 64 / fw)
    small_moments<Format, Integer><<<grid_stride_blocks(count), threads, 0, stream>>>(
        source, work, output.layout.width, count);
  else
    large_moments<Format, Integer><<<grid_stride_blocks(count, 1U), threads, 0, stream>>>(
        source, work, output.layout.width, count);
  require_cuda(cudaGetLastError());
  const auto tiles = ceil_div(std::size_t(output.layout.width), 16U) *
                     ceil_div(std::size_t(output.layout.height), 16U);
  coefficients_kernel<<<grid_stride_blocks(tiles, 1U), threads, 0, stream>>>(
      work, output.layout.width, output.layout.height, tiles);
  require_cuda(cudaGetLastError());
  output_kernel<Format><<<grid_stride_blocks(count), threads, 0, stream>>>(work, output, count);
  require_cuda(cudaGetLastError());
}

/// Specialize uniform weights when both source dimensions divide evenly by the output dimensions.
template <RgbPixelFormat Format, typename Source>
void dispatch(Source source, RgbMutableImageView output, Workspace work, cudaStream_t stream) {
  if (source.layout.width % output.layout.width == 0 &&
      source.layout.height % output.layout.height == 0)
    launch<Format, true>(source, output, work, stream);
  else
    launch<Format, false>(source, output, work, stream);
}
}  // namespace

std::size_t GpuPerceptualDownscaler::WorkspaceBytes(std::uint32_t width, std::uint32_t height,
                                                    bool alpha) {
  /// Size device regions using the same footprint and statistic types as the kernels.
  using namespace perceptual;
  const auto axis_count =
      common::math::checked_add<std::size_t>(width, height, "perceptual image offset overflow");
  const auto axes = common::math::checked_multiply(axis_count, sizeof(Footprint),
                                                   "perceptual image extent overflow");
  const auto pixels = common::math::checked_multiply<std::size_t>(
      width, height, "perceptual image extent overflow");
  const auto planes = common::math::checked_multiply(
      pixels, sizeof(Moment) + sizeof(Coefficient) + (alpha ? sizeof(float) : 0),
      "perceptual image extent overflow");
  if (axes > workspace_limit - sizeof(TransferTable) ||
      planes > workspace_limit - sizeof(TransferTable) - axes)
    throw std::length_error("perceptual CUDA workspace exceeds 256 MiB");
  return sizeof(TransferTable) + axes + planes;
}

/// Coordinate device workspace reuse, pending view lifetimes and terminal CUDA retirement.
struct GpuPerceptualDownscaler::Impl {
  /// Retained device context to which all submissions belong.
  frameworks::gpu::DeviceContext context;
  /// Exact driver context handle captured while the owning context was bound.
  CUcontext native_context = nullptr;
  /// Borrowed authority controlling whether new device work may enter.
  frameworks::gpu::TerminalCudaRetirementAuthority& retirement;
  /// Reserved means of transferring the whole owner if safe release cannot be established.
  frameworks::gpu::TerminalCudaRetirementLease lease;
  /// Device allocation retained across smaller requests, including any pending release.
  frameworks::gpu::CudaHighWaterAllocation<void*> storage;
  /// Track pending storage owners and serialize workspace access across streams.
  perceptual::CudaDownscaleCompletion completion;
  /// Usable bytes currently reserved for all workspace regions together.
  std::size_t capacity = 0;
  /// Input column count for the prepared axis tables, zero after a recovered submission failure.
  std::uint32_t sw = 0;
  /// Input row count for which the current footprints were computed.
  std::uint32_t sh = 0;
  /// Output pixel width used to partition the cached device arrays.
  std::uint32_t dw = 0;
  /// Output pixel height used to lay out the cached statistics.
  std::uint32_t dh = 0;
  /// Whether the current layout includes a coverage array.
  bool alpha = false;
  /// Whether initialization of the current allocation's byte thresholds has settled.
  bool transfer_ready = false;
  /// Submission slot tracking the thresholds while initialization is stream-ordered.
  perceptual::CudaDownscaleCompletion::Submission* transfer_pending = nullptr;

  /// Promote completed byte thresholds to ready before a settled slot can be reused.
  void settle_transfer() noexcept {
    // Called immediately after successful settlement, before reserve can
    // reuse a completed slot. Pending content remains stream-ordered.
    if (transfer_pending && !transfer_pending->pending) {
      transfer_ready = true;
      transfer_pending = nullptr;
    }
  }

  /// Forget initialized and pending threshold state on replacement or submission failure.
  void invalidate_transfer() noexcept {
    transfer_ready = false;
    transfer_pending = nullptr;
  }

  /// Reserve terminal custody and capture the owning context, restoring the caller's binding or
  /// reporting failure.
  Impl(frameworks::gpu::DeviceContext owner,
       frameworks::gpu::TerminalCudaRetirementAuthority& authority)
      : context(std::move(owner)),
        retirement(authority),
        lease(frameworks::gpu::ReserveTerminalCudaLease(authority)) {
    CUcontext previous = nullptr;
    if (cuCtxGetCurrent(&previous) != CUDA_SUCCESS)
      throw std::runtime_error("cannot inspect perceptual CUDA caller context");
    try {
      context.Bind();
      if (cuCtxGetCurrent(&native_context) != CUDA_SUCCESS || !native_context)
        throw std::runtime_error("cannot inspect perceptual CUDA owning context");
    } catch (...) {
      (void)cuCtxSetCurrent(previous);
      throw;
    }
    if (cuCtxSetCurrent(previous) != CUDA_SUCCESS)
      throw std::runtime_error("cannot restore perceptual CUDA caller context");
  }

  /// Transfer the owner and CUDA error to the reserved terminal lease.
  static void retire_owner(std::shared_ptr<Impl>& owner, cudaError_t failure) noexcept {
    auto lease = std::move(owner->lease);
    std::move(lease).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(owner)),
                             failure);
  }

  /// Throw for rejected arguments and retire the owner before reporting unexpected driver failures.
  static void admit(std::shared_ptr<Impl>& owner, DriverAdmission result) {
    if (result.physical_failure()) {
      // cuda_error.h establishes CUDA's shared Driver/Runtime identities.
      const auto status = static_cast<cudaError_t>(result.status);
      retire_owner(owner, status);
      throw frameworks::gpu::CudaError(status, "perceptual CUDA admission");
    }
    if (result.caller_rejection())
      throw std::invalid_argument("perceptual CUDA context, mapped span, or stream is invalid");
  }

  /// Compare the current thread's CUDA context to the captured driver handle.
  DriverAdmission check_context() const {
    CUcontext current = nullptr;
    const auto status = cuCtxGetCurrent(&current);
    return {status, current == native_context, AdmissionQuery::Context};
  }

  /// Throw when the shared authority has stopped accepting new work.
  void check_admission() const {
    if (!retirement.admission_open())
      throw std::runtime_error("perceptual CUDA admission is closed");
  }

  /// Check one mapped device allocation covers the byte span in the retained context or a
  /// contextless pool on its device.
  DriverAdmission check_span(const void* pointer, std::size_t extent) const {
    CUcontext allocation_context = nullptr;
    unsigned memory_type = 0;
    int allocation_device = -1;
    CUmemoryPool pool = nullptr;
    CUdeviceptr base = 0;
    std::size_t bytes = 0;
    const auto address = static_cast<CUdeviceptr>(reinterpret_cast<std::uintptr_t>(pointer));
    CUpointer_attribute attributes[]{CU_POINTER_ATTRIBUTE_CONTEXT, CU_POINTER_ATTRIBUTE_MEMORY_TYPE,
                                     CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL,
                                     CU_POINTER_ATTRIBUTE_MEMPOOL_HANDLE};
    void* results[]{static_cast<void*>(&allocation_context), &memory_type, &allocation_device,
                    static_cast<void*>(&pool)};
    const auto pointer_status = cuPointerGetAttributes(4, attributes, results, address);
    // Stream-ordered pool allocations belong to a device, not a context.
    // Their retained owner and caller stream still supply execution order.
    const bool own_allocation =
        allocation_context == native_context ||
        (!allocation_context && pool && allocation_device == context.device());
    if (pointer_status != CUDA_SUCCESS || memory_type != CU_MEMORYTYPE_DEVICE || !own_allocation)
      return {pointer_status, false, AdmissionQuery::Pointer};
    // RANGE_START_ADDR/RANGE_SIZE can include unmapped reserved VA.
    const auto range_status = cuMemGetAddressRange(&base, &bytes, address);
    return {range_status,
            range_status == CUDA_SUCCESS && address >= base && address - base <= bytes &&
                extent <= bytes - static_cast<std::size_t>(address - base),
            AdmissionQuery::Range};
  }

  /// Accept the current context's null stream or query exact ownership of a supplied stream.
  DriverAdmission check_stream(cudaStream_t stream) const {
    if (!stream)
      return {};  // Exact current context proves null-stream identity.
    CUcontext stream_context = nullptr;
    const auto status = cuStreamGetCtx(reinterpret_cast<CUstream>(stream), &stream_context);
    return {status, stream_context == native_context, AdmissionQuery::Stream};
  }

  /// Wait for all accesses, free workspace and release events, stopping on the first CUDA failure.
  cudaError_t release() noexcept {
    auto status = completion.settle(true);
    if (status != cudaSuccess)
      return status;
    const auto released =
        storage.ReleaseAll([](void* pointer) noexcept { return cudaFree(pointer); });
    if (!released.released())
      return released.failure;
    return completion.release();
  }
};

GpuPerceptualDownscaler::GpuPerceptualDownscaler(
    frameworks::gpu::DeviceContext context,
    frameworks::gpu::TerminalCudaRetirementAuthority& authority)
    : impl_(std::make_shared<Impl>(std::move(context), authority)) {
  Impl::admit(impl_, impl_->check_context());
  impl_->check_admission();
}

void GpuPerceptualDownscaler::retire(cudaError_t failure) noexcept {
  Impl::retire_owner(impl_, failure);
}

GpuPerceptualDownscaler::~GpuPerceptualDownscaler() noexcept {
  if (!impl_)
    return;
  if (cuCtxPushCurrent(impl_->native_context) != CUDA_SUCCESS) {
    retire(cudaErrorContextIsDestroyed);
    return;
  }
  auto status = impl_->release();
  CUcontext popped = nullptr;
  if (cuCtxPopCurrent(&popped) != CUDA_SUCCESS || popped != impl_->native_context)
    status = cudaErrorUnknown;
  if (status != cudaSuccess)
    retire(status);
}

void GpuPerceptualDownscaler::finish() {
  if (!impl_)
    throw std::runtime_error("perceptual CUDA owner has terminal custody");
  Impl::admit(impl_, impl_->check_context());
  const auto status = impl_->completion.settle(true);
  if (status != cudaSuccess) {
    retire(status);
    require_cuda(status);
  }
  impl_->settle_transfer();
}

void GpuPerceptualDownscaler::downscale(RgbConstImageView source, RgbMutableImageView destination,
                                        cudaStream_t stream,
                                        std::shared_ptr<const void> source_custody,
                                        std::shared_ptr<const void> destination_custody,
                                        const frameworks::gpu::SourceFragments* fragments) {
  if (!impl_)
    throw std::runtime_error("perceptual CUDA owner has terminal custody");
  const auto validated = validate_pair(source, destination);
  const bool identity = validated.identity;
  if (!source_custody || !destination_custody)
    throw std::invalid_argument("perceptual CUDA views require exact resource custody");
  Impl::admit(impl_, impl_->check_context());
  impl_->check_admission();
  const auto settled = impl_->completion.settle(false);
  if (settled != cudaSuccess) {
    retire(settled);
    require_cuda(settled);
  }
  impl_->settle_transfer();
  if (fragments) {
    /// Use GPU DMA limits to bound and validate each planar source fragment.
    namespace gpu = frameworks::gpu;
    if (identity || source.layout.format != RgbPixelFormat::PlanarUnitSrgbF32 ||
        validated.source_extent > gpu::kDmaSourceBytes || source.data != (*fragments)[0])
      throw std::invalid_argument("invalid fragmented perceptual input");
    const auto output = reinterpret_cast<std::uintptr_t>(destination.data);
    for (std::size_t offset = 0; offset < validated.source_extent; offset += gpu::kDmaSlotBytes) {
      const auto* part = (*fragments)[static_cast<unsigned>(offset / gpu::kDmaSlotBytes)];
      const auto extent =
          std::min<std::size_t>(gpu::kDmaSlotBytes, validated.source_extent - offset);
      const auto address = reinterpret_cast<std::uintptr_t>(part);
      if (!part || address % alignof(float) ||
          (address <= output ? output - address < extent
                             : address - output < validated.destination_extent))
        throw std::invalid_argument("invalid or overlapping perceptual input fragment");
      Impl::admit(impl_, impl_->check_span(part, extent));
    }
  } else
    Impl::admit(impl_, impl_->check_span(source.data, validated.source_extent));
  Impl::admit(impl_, impl_->check_span(destination.data, validated.destination_extent));
  Impl::admit(impl_, impl_->check_stream(stream));
  const bool alpha = source.layout.format == RgbPixelFormat::RGBA8;
  const auto required =
      identity ? 0 : WorkspaceBytes(destination.layout.width, destination.layout.height, alpha);
  auto& slot = [&]() -> perceptual::CudaDownscaleCompletion::Submission& {
    try {
      return impl_->completion.reserve(stream, std::move(source_custody),
                                       std::move(destination_custody));
    } catch (const perceptual::CompletionAllocationFailure& failure) {
      if (failure.physical_failure())
        retire(failure.status());
      throw;
    }
  }();
  try {
    require_cuda(impl_->completion.order(slot));
    if (identity) {
      if (source.data != destination.data) {
        const auto geometry = identity_geometry(source.layout);
        for (unsigned plane = 0; plane < geometry.planes; ++plane)
          require_cuda(cudaMemcpy2DAsync(static_cast<std::uint8_t*>(destination.data) +
                                             plane * destination.layout.plane_stride_bytes,
                                         destination.layout.row_stride_bytes,
                                         static_cast<const std::uint8_t*>(source.data) +
                                             plane * source.layout.plane_stride_bytes,
                                         source.layout.row_stride_bytes, geometry.row_bytes,
                                         source.layout.height, cudaMemcpyDeviceToDevice, stream));
      }
    } else {
      const bool grow = required > impl_->capacity;
      const auto release = [stream](void* p) noexcept {
        return cudaFreeAsync(p, stream);
      };
      require_cuda(impl_->storage.RetryPending(release).failure);
      if (grow) {
        impl_->invalidate_transfer();
        require_cuda(impl_->storage
                         .Replace(
                             impl_->capacity, required,
                             [stream](void*& p, std::size_t bytes) noexcept {
                               return cudaMallocAsync(&p, bytes, stream);
                             },
                             release)
                         .failure);
      }
      const Workspace work = bind_workspace(impl_->storage.active(), destination.layout.width,
                                            destination.layout.height, alpha);
      const bool prepare_axes = grow || impl_->sw != source.layout.width ||
                                impl_->sh != source.layout.height ||
                                impl_->dw != destination.layout.width ||
                                impl_->dh != destination.layout.height || impl_->alpha != alpha;
      const bool prepare_transfer = source.layout.format != RgbPixelFormat::PlanarUnitSrgbF32 &&
                                    !impl_->transfer_ready && !impl_->transfer_pending;
      if (prepare_axes || prepare_transfer) {
        const auto count = std::max<std::size_t>({prepare_axes ? destination.layout.width : 0U,
                                                  prepare_axes ? destination.layout.height : 0U,
                                                  prepare_transfer ? 256U : 0U});
        prepare_kernel<<<grid_stride_blocks(count), threads, 0, stream>>>(
            work, source.layout.width, source.layout.height, destination.layout.width,
            destination.layout.height, prepare_axes, prepare_transfer);
        require_cuda(cudaGetLastError());
        if (prepare_transfer)
          impl_->transfer_pending = &slot;
        impl_->sw = source.layout.width;
        impl_->sh = source.layout.height;
        impl_->dw = destination.layout.width;
        impl_->dh = destination.layout.height;
        impl_->alpha = alpha;
      }
      switch (source.layout.format) {
        case RgbPixelFormat::RGB8:
          dispatch<RgbPixelFormat::RGB8>(source, destination, work, stream);
          break;
        case RgbPixelFormat::RGBA8:
          dispatch<RgbPixelFormat::RGBA8>(source, destination, work, stream);
          break;
        case RgbPixelFormat::PlanarUnitSrgbF32:
          if (fragments)
            dispatch<RgbPixelFormat::PlanarUnitSrgbF32>(FragmentedPlanar{source.layout, *fragments},
                                                        destination, work, stream);
          else
            dispatch<RgbPixelFormat::PlanarUnitSrgbF32>(source, destination, work, stream);
          break;
      }
    }
    require_cuda(impl_->completion.record(slot));
  } catch (...) {
    const auto original = std::current_exception();
    impl_->invalidate_transfer();
    // Include every operation that might have reached this exact stream.
    // If the event cannot be recorded, settle the stream before releasing
    // any borrowed view. Unproved settlement quarantines the whole owner.
    (void)impl_->completion.record(slot);
    const auto status = impl_->completion.settle(true);
    if (status != cudaSuccess)
      retire(status);
    else {
      impl_->sw = 0;
      impl_->completion.forget_order();
    }
    std::rethrow_exception(original);
  }
}
}  // namespace mmltk::backend::imaging::resample
