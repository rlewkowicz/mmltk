#include "detail/compiled_target_dma.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_runtime.h>
#include <algorithm>
#include <cstdint>
#include "backend/models/rfdetr/augmentation/detail/compiled_annotation_cuda.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// Publishes the reduced support area in pixels and the normalized center and dimensions of one
/// projected instance.
__device__ void write_support(const TargetProjection& p, const data::PackedInstance& label,
                              TargetDestination destination,
                              compiled_annotation::SupportBounds support) {
  compiled_annotation::emit_support(
      p, label, support, [&](compiled_annotation::Box box, float area) {
        destination.area[p.row] = area;
        compiled_annotation::write_cxcywh(destination.boxes + 4 * p.row, box.x0, box.y0, box.x1,
                                          box.y1);
      });
}

/// Projects one instance across CUDA blocks and uses block zero for its class, optional masks,
/// transforms and joints.
__global__ void project(TargetProjection p, TargetDestination destination) {
  const auto label = p.source().instance(p.ordinal);
  const auto support = compiled_annotation::support_partial(
      p, label, blockIdx.x * blockDim.x + threadIdx.x, gridDim.x * blockDim.x);
  if (gridDim.x == 1)
    write_support(p, label, destination, support);
  else if (!threadIdx.x)
    destination.scratch->blocks[blockIdx.x] = support;
  if (blockIdx.x)
    return;
  const auto span = p.source().joint_span(p.ordinal, p.joint_capacity);
  if (!threadIdx.x) {
    destination.joint_counts[p.row] = span.count;
    destination.labels[p.row] = label.class_id;
    if (destination.occluder) {
      destination.occluder[p.row] = p.occluder;
      destination.erasures[p.row] = p.erasure;
      const auto offset = p.row * static_cast<std::int64_t>(kAugmentationTransformSize);
      for (unsigned i = 0; i < kAugmentationTransformSize; ++i) {
        destination.inverse[offset + i] = p.inverse[i];
        destination.occlusion[offset + i] =
            p.donor ? static_cast<float>(i == 0 || i == 4) : p.paste_inverse[i];
      }
    }
  }
  if (destination.masks)
    p.source().pack_mask(label, destination.masks + p.row * p.words, p.words);
  compiled_annotation::joints(
      p,
      [&](unsigned target, float x, float y, data::catalog::KeypointVisibility visibility) {
        auto* out = destination.joints + (p.row * p.joint_capacity + target) * 3;
        out[0] = x / static_cast<float>(p.width);
        out[1] = y / static_cast<float>(p.height);
        out[2] = static_cast<float>(visibility);
      },
      label, span);
}

/// Combines one partial bound per block and emits the final box and area from the first thread.
__global__ void finish_support(TargetProjection p, TargetDestination destination, unsigned blocks) {
  const auto partial = threadIdx.x < blocks ? destination.scratch->blocks[threadIdx.x]
                                            : compiled_annotation::SupportBounds{
                                                static_cast<unsigned>(p.width),
                                                static_cast<unsigned>(p.height), 0, 0, 0};
  const auto support = compiled_annotation::reduce_support(p, partial);
  write_support(p, p.source().instance(p.ordinal), destination, support);
}
}  // namespace

cudaError_t project_compiled_target(TargetProjection p, TargetDestination destination,
                                    cudaStream_t stream) noexcept {
  if (!p.valid() || p.row < 0 || !destination.boxes || !destination.area || !destination.labels ||
      !destination.joint_counts || !destination.scratch ||
      (p.joint_capacity && !destination.joints))
    return cudaErrorInvalidValue;
  constexpr unsigned threads = 256;
  const auto pixels = static_cast<std::uint64_t>(p.width) * static_cast<unsigned>(p.height);
  const auto blocks = p.changed ? static_cast<unsigned>(std::min<std::uint64_t>(
                                      TargetProjectionScratch::capacity,
                                      frameworks::gpu::launch::ceil_div(pixels, threads)))
                                : 1U;
  project<<<blocks, threads, 0, stream>>>(p, destination);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  // The same stream orders the reduction and permits reuse of this small
  // scratch for the next row without a host wait or another source allocation.
  if (blocks > 1)
    finish_support<<<1, threads, 0, stream>>>(p, destination, blocks);
  return cudaGetLastError();
}
}  // namespace mmltk::backend::models::rfdetr
