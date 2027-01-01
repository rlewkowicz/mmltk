#pragma once
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>

namespace mmltk::backend::imaging::raster {
/// Queue clamped planar unit RGB conversion into opaque pitched RGBA. Retain both buffers through
/// stream completion.
[[nodiscard]] int chw_float_to_rgba(const float* source, std::uint32_t width, std::uint32_t height,
                                    std::uint8_t* destination, std::size_t pitch,
                                    cudaStream_t stream) noexcept;
/// Copy packed RGB bytes exactly into opaque pitched RGBA. Retain source and destination until
/// stream completion.
[[nodiscard]] int rgb8_to_rgba(const std::uint8_t* source, std::uint32_t width,
                               std::uint32_t height, std::uint8_t* destination, std::size_t pitch,
                               cudaStream_t stream) noexcept;
}  // namespace mmltk::backend::imaging::raster
