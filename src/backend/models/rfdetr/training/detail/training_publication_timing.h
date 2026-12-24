#pragma once
#include <ATen/cuda/CUDAEvent.h>
#include <cuda_runtime_api.h>
namespace mmltk::backend::models::rfdetr::detail {
// Timing is optional even on a measured run. The ordinary join and
// physical completion fence remain the collective owner's responsibility.
struct TrainingPublicationTiming final {
 at::cuda::CUDAEvent begin{cudaEventDefault}, end{cudaEventDefault};
 bool recorded{};
 void start(auto stream) noexcept {
  try {
   begin.record(stream);
   recorded = true;
  } catch (...) { recorded = false; }
 }
 void finish(auto stream) noexcept {
  if (!recorded) return;
  try {
   end.record(stream);
  } catch (...) { recorded = false; }
 }
};
}  // namespace mmltk::backend::models::rfdetr::detail
