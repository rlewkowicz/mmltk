#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <torch/types.h>
#include "src/backend/ml/runtime/backend_factory.h"

namespace mmltk::backend::models::rfdetr {
[[nodiscard]] inline ml::runtime::RuntimeTensorBuffer input_buffer(const torch::Tensor& input) {
 namespace runtime = ml::runtime;
 if (input.dim() > static_cast<std::int64_t>(runtime::kMaximumRuntimeRank)) throw std::invalid_argument("RF-DETR input rank exceeds runtime bound");
 runtime::RuntimeShape shape{.rank = static_cast<std::uint8_t>(input.dim())};
 std::ranges::copy(input.sizes(), shape.extents.begin());
 const auto type = input.scalar_type();
 if (type != at::kFloat && type != at::kHalf) throw std::invalid_argument("RF-DETR input must be float16 or float32");
 return {input.data_ptr(), input.nbytes(), shape, type == at::kHalf ? runtime::RuntimeElementType::Float16 : runtime::RuntimeElementType::Float32};
}
}  // namespace mmltk::backend::models::rfdetr
