#pragma once
#include "src/backend/data/loading/compiled_slice.h"
#include <cuda_runtime.h>
#include <cstdint>
#include "src/backend/models/rfdetr/augmentation/gpu_augment_types.h"
namespace mmltk::backend::models::rfdetr {
[[nodiscard]] cudaError_t prepare_compiled_donor(data::NumericSlice, unsigned ordinal, int width, int height, std::int64_t* mask, unsigned words, float* box, cudaStream_t stream) noexcept;
// Resize a compiled planar RGB source directly into a bounded packed BGR
// grant using half-pixel bilinear sampling and round-to-nearest-even.
void resize_compiled_bgr(data::CompiledSlice, std::uint8_t* output, unsigned width, unsigned height, cudaStream_t);
void normalize_gpu_batch(const float* input, void* output, std::int64_t active_batch_size, std::int64_t output_batch_size, int height, int width, GpuPreprocessOutputType output_type,
 cudaStream_t stream, data::CompiledSlice slice = {});
void update_gpu_augmentation_donor_cache(
 const float* source_images, float* donor_images, const std::int64_t* source_ordinals, std::int64_t batch_size, std::int64_t pixels_per_image, cudaStream_t stream);
}  // namespace mmltk::backend::models::rfdetr
