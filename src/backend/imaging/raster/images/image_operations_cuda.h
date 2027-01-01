#pragma once
#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include "image_operations.h"

namespace mmltk::backend::imaging::raster::detail {
/// Queue one validated pointwise composition and return the kernel launch result.
cudaError_t compose_bgr(BgrComposition, cudaStream_t);
/// Sample a transformed texture into a caller-owned packed destination on the given stream.
cudaError_t sample_texture_packed(cudaTextureObject_t, TextureSampling, std::uint8_t*, std::size_t,
                                  unsigned, unsigned, cudaStream_t);
/// Return the first planar-conversion argument error or null for valid geometry and stream.
const char* validate_bgr_split_to_planar_float_args(std::size_t src_pitch_bytes,
                                                    std::uint32_t src_width,
                                                    std::uint32_t src_height,
                                                    std::uint32_t dst_width,
                                                    std::uint32_t dst_height, cudaStream_t stream);
/// Queue packed-to-planar resizing, rejecting unsupported channel order, invalid dimensions or
/// unsuitable normalization.
cudaError_t launch_bgr_to_planar(
    const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width,
    std::uint32_t src_height, void* dst, std::uint32_t dst_width, std::uint32_t dst_height,
    PlanarRgbType type, const PlanarRgbNormalization* normalization, cudaStream_t stream,
    frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr);
/// Queue in-place row reversal, rejecting invalid pointers, stream, dimensions or byte addressing.
cudaError_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer, std::size_t pitch_bytes,
                                                      std::uint32_t width, std::uint32_t height,
                                                      cudaStream_t stream);
}  // namespace mmltk::backend::imaging::raster::detail
