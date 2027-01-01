#include "analysis_capture.h"
#include "analysis_activity.h"
#include <cuda_runtime_api.h>

namespace mmltk::backend::ml::runtime {
RuntimeStatus CapturedAnalysis::EnqueueCountReadback(std::uintptr_t stream) const noexcept {
  const auto& count = product.count;
  if (!count.pending() || !count.valid(product.value_capacity))
    return cudaErrorInvalidValue;
  constexpr auto bytes = sizeof(std::int64_t);
  const auto status = cudaMemcpyAsync(count.host_, count.device_, bytes, cudaMemcpyDeviceToHost,
                                      reinterpret_cast<cudaStream_t>(stream));
  if (status == cudaSuccess) {
    if (auto* activity = AnalysisActivity::current)
      activity->count_readback_bytes += bytes;
  }
  return status;
}
}  // namespace mmltk::backend::ml::runtime
