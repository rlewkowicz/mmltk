#pragma once
#include <cuda_runtime_api.h>
#include "backend/media/live/live_types.h"
#include "backend/media/live/analysis/live_analysis_product.h"
#include <cstddef>
#include <cstdint>
#include "frameworks/gpu/image/image_types.h"

namespace mmltk::controller::detail {
/// Checks that the destination pixel dimensions match the acquired output.
[[nodiscard]] inline bool live_receiver_extent_matches(
    const backend::media::live::LiveOutputFrame& source,
    const frameworks::gpu::ImagePlaneView& target) noexcept {
  return source.width == target.descriptor.width && source.height == target.descriptor.height;
}

/// Supplies the stream wait and plane transfer operations for receiver submission.
struct LiveReceiverCopyOperations final {
  /// Orders the receiving stream after a borrowed producer readiness event.
  cudaError_t (*wait)(std::uintptr_t stream, std::uintptr_t event) noexcept = nullptr;
  /// Enqueues a source plane transfer using its pitch in bytes.
  cudaError_t (*copy)(mmltk::frameworks::gpu::ImagePlaneView target, std::uintptr_t source,
                      std::size_t source_pitch, std::uintptr_t stream) noexcept = nullptr;

  /// Requires both operation pointers before receiver submission.
  [[nodiscard]] bool valid() const noexcept { return wait != nullptr && copy != nullptr; }
};

/// Returns the native CUDA event wait and pitched device copy callbacks.
[[nodiscard]] LiveReceiverCopyOperations native_live_receiver_copy_operations() noexcept;
/// Validates lease and planes, waits for producer readiness and skips pixel copies for retained
/// bindings. Reports invalid inputs and submission failures as CUDA statuses.
[[nodiscard]] cudaError_t copy_live_receiver_frame(
    mmltk::frameworks::gpu::ImagePlaneView clean, mmltk::frameworks::gpu::ImagePlaneView semantic,
    mmltk::backend::media::live::LiveCompositeOutputLease const&,
    mmltk::backend::media::live::LiveAnalysisProduct&, std::uintptr_t stream,
    const LiveReceiverCopyOperations&, bool semantic_already_transparent) noexcept;
}  // namespace mmltk::controller::detail
