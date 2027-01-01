/*!
**************************************************************************************************
* Deformable DETR
* Copyright (c) 2020 SenseTime. All Rights Reserved.
* Licensed under the Apache License, Version 2.0 [see LICENSE for details]
**************************************************************************************************
* Modified from https://github.com/chengdazhi/Deformable-Convolution-V2-PyTorch/tree/pytorch_1.0.0
**************************************************************************************************
*/
#include "detail/ms_deform_im2col_cuda.cuh"
#include <cuda.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include "detail/ms_deform_attn_cuda_launch.h"

namespace mmltk::backend::ml::layers {
namespace {
/// Call the kernel for each batch slice including a short tail and report launch errors with the
/// provided context.
template <class Kernel>
void launch_chunks(const ms_deform_attn_launch::CommonLaunch& launch, const char* context,
                   Kernel kernel) {
  for (int chunk = 0; chunk < launch.chunk_count; ++chunk) {
    const auto first = chunk * launch.im2col_step;
    const auto offsets = ms_deform_attn_launch::batch_offsets(launch, first);
    kernel(std::min(launch.im2col_step, launch.batch - first), offsets);
    if (const cudaError_t status = cudaGetLastError(); status != cudaSuccess)
      throw std::runtime_error(std::string(context) + ": " + cudaGetErrorString(status));
  }
}
}  // namespace

void launch_ms_deform_attn_cuda_forward(const ms_deform_attn_launch::ForwardLaunch& launch) {
  launch_chunks(launch, "ms_deform_attn forward launch", [&](int rows, const auto& offset) {
    ms_deformable_im2col_cuda(launch.stream, launch.value + offset.value, launch.layout,
                              launch.sampling_loc + offset.sampling,
                              launch.attn_weight + offset.weight, rows, launch,
                              launch.output + offset.output);
  });
}

void launch_ms_deform_attn_cuda_backward(const ms_deform_attn_launch::BackwardLaunch& launch) {
  launch_chunks(launch, "ms_deform_attn backward launch", [&](int rows, const auto& offset) {
    ms_deformable_col2im_cuda(
        launch.stream, launch.grad_output + offset.output, launch.value + offset.value,
        launch.layout, launch.sampling_loc + offset.sampling, launch.attn_weight + offset.weight,
        rows, launch, launch.grad_value + offset.value, launch.grad_sampling_loc + offset.sampling,
        launch.grad_attn_weight + offset.weight);
  });
}
}  // namespace mmltk::backend::ml::layers
