#pragma once
#include <ATen/autocast_mode.h>
#include <ATen/cuda/CUDAContext.h>
#include <c10/cuda/CUDAGuard.h>
#include <torch/types.h>
#include "src/backend/ml/cuda/torch_autocast_scope.h"
#include "src/backend/models/rfdetr/contract/precision.h"
namespace mmltk::backend::models::rfdetr {
[[nodiscard]] inline at::ScalarType resolve_cuda_precision(ComputePrecision precision, const int device_id) {
 c10::cuda::CUDAGuard device_guard(static_cast<c10::DeviceIndex>(device_id));
 const auto* properties = at::cuda::getCurrentDeviceProperties();
 TORCH_CHECK(properties != nullptr, "RF-DETR precision requires a valid CUDA device");
 TORCH_CHECK(precision_supported(precision, properties->major), "Selected RF-DETR precision is unsupported on CUDA device ", device_id);
 switch (precision) {
  case ComputePrecision::Float32: return at::kFloat;
  case ComputePrecision::Float16: return at::kHalf;
  case ComputePrecision::BFloat16: return at::kBFloat16;
 }
 TORCH_CHECK(false, "Invalid RF-DETR precision");
}
}  // namespace mmltk::backend::models::rfdetr
