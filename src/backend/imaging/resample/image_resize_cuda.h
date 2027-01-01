// SPDX-License-Identifier: MIT
// Öztireli/Gross (2015) perceptual downscaling; algorithm provenance in detail/perceptual_downscale_math.h.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <memory>
#include "frameworks/gpu/memory/dma_backing.h"
#include "image_resize.h"

namespace mmltk::frameworks::gpu {
class DeviceContext;
class TerminalCudaRetirementAuthority;
}  // namespace mmltk::frameworks::gpu

namespace mmltk::backend::imaging::resample {
/// Submit on one thread with the device context bound and producer dependencies established. Reuse
/// workspace across streams in event order without a host wait. Keep the caller's streams alive
/// through finish or destruction.
class GpuPerceptualDownscaler final {
public:
  /// Retain the bound device context and reserve a lease from a longer-lived retirement authority,
  /// rejecting closed admission.
  explicit GpuPerceptualDownscaler(frameworks::gpu::DeviceContext context,
                                   frameworks::gpu::TerminalCudaRetirementAuthority& retirement);
  /// Drain and release in the owning context, retiring unresolved resources on CUDA failure.
  ~GpuPerceptualDownscaler() noexcept;
  /// Compute checked workspace bytes for an output extent and optional coverage, rejecting over 256
  /// MiB with up to twice that resident during replacement.
  [[nodiscard]] static std::size_t WorkspaceBytes(std::uint32_t width, std::uint32_t height,
                                                  bool alpha = false);
  /// Keep device storage and stream ordering under one issuing owner.
  GpuPerceptualDownscaler(const GpuPerceptualDownscaler&) = delete;
  /// Disallow copying over unresolved device accesses.
  GpuPerceptualDownscaler& operator=(const GpuPerceptualDownscaler&) = delete;
  /// Queue a same-format copy or reduction on a stream in the retained context. Each span must fit
  /// a mapped allocation. Only planar float reductions accept fragmented input. Supply owners
  /// retaining storage and context through settlement, even on failure. A seventeenth distinct
  /// pending stream and owner pair is rejected before submission. Bound workspace to 256 MiB,
  /// allowing 512 MiB during replacement. Repeated views on the same stream with the same owner
  /// share completion.
  void downscale(RgbConstImageView source, RgbMutableImageView destination, cudaStream_t stream,
                 std::shared_ptr<const void> source_custody,
                 std::shared_ptr<const void> destination_custody,
                 const frameworks::gpu::SourceFragments* fragments = nullptr);
  /// Drain accesses even after admission closes. Callers keep their streams alive until this call
  /// or destruction.
  void finish();

private:
  struct Impl;
  /// Hold the full submission state until release or transfer to terminal custody.
  std::shared_ptr<Impl> impl_;
  /// Move all outstanding storage and context ownership into terminal retirement after a CUDA
  /// failure.
  void retire(cudaError_t failure) noexcept;
};
}  // namespace mmltk::backend::imaging::resample
