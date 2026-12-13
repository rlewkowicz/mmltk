#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
namespace mmltk::backend::models::rfdetr::detail {
void pack_selection_keys(const float* probabilities, std::int64_t* keys, std::int64_t elements, std::uint32_t row_width, cudaStream_t stream);
}
