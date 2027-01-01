#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>

/// Share the custom ShiftLUT model layout, CUDA execution and ONNX integration.
namespace mmltk::backend::imaging::upscale::shiftlut {
/// Submit the lookup stages and optional decision copies on the ONNX stream. Keep caller-supplied
/// tables, scratch and image buffers alive through completion.
cudaError_t enqueue(const float* input, const float* tables, std::int8_t* first,
                    std::int8_t* second, float* output, std::uint32_t height, std::uint32_t width,
                    cudaStream_t stream, std::int8_t* decisions = nullptr);
}  // namespace mmltk::backend::imaging::upscale::shiftlut
