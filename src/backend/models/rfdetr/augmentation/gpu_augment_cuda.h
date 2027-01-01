#pragma once
#include "backend/data/loading/compiled_slice.h"
#include <cuda_runtime.h>
#include <cstdint>
#include "gpu_augment_types.h"

namespace mmltk::backend::models::rfdetr {
/// Queues donor box and mask extraction, returning invalid-value status for missing outputs,
/// invalid ordinals or dimensions, or a mask length other than one word per 64 pixels rounded up.
[[nodiscard]] cudaError_t prepare_compiled_donor(data::NumericSlice, unsigned ordinal, int width,
                                                 int height, std::int64_t* mask, unsigned words,
                                                 float* box, cudaStream_t stream) noexcept;
/// Enqueues half-pixel bilinear conversion to nearest-even packed BGR bytes, rejecting malformed
/// planar geometry and outputs exceeding one DMA slot.
void resize_compiled_bgr(data::CompiledSlice, std::uint8_t* output, unsigned width, unsigned height,
                         cudaStream_t);
/// Normalizes planar unit RGB into the requested model precision. A supplied compiled slice must be
/// the sole input for one active image with matching packed geometry.
void normalize_gpu_batch(const float* input, void* output, std::int64_t active_batch_size,
                         std::int64_t output_batch_size, int height, int width,
                         GpuPreprocessOutputType output_type, cudaStream_t stream,
                         data::CompiledSlice slice = {});
/// Queues a same-row RGB cache update for nonnegative source ordinals, taking pixel count per image
/// before multiplying by three channels.
void update_gpu_augmentation_donor_cache(const float* source_images, float* donor_images,
                                         const std::int64_t* source_ordinals,
                                         std::int64_t batch_size, std::int64_t pixels_per_image,
                                         cudaStream_t stream);
}  // namespace mmltk::backend::models::rfdetr
