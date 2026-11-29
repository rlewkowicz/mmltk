#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
namespace mmltk::backend::media::live {
cudaError_t pack_screen_bgr(cudaTextureObject_t rgba, std::uint8_t* output, std::size_t pitch, unsigned width, unsigned height, cudaStream_t stream);
}
