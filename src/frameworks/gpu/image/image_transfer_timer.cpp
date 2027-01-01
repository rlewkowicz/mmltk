/// Select per-thread CUDA default stream behavior for transfer event recording.
#define CUDA_API_PER_THREAD_DEFAULT_STREAM
#include "image_transfer_timer.h"
#include "common/system/time_utils.h"
#include "image_source_binding.h"
#include <cuda_runtime_api.h>

namespace mmltk::frameworks::gpu {
ImageTransferTimer::~ImageTransferTimer() {
  if (begin_)
    static_cast<void>(cudaEventDestroy(begin_));
  if (end_)
    static_cast<void>(cudaEventDestroy(end_));
}

void ImageTransferTimer::Begin(ImageTransferProbe probe, ImagePixelTransfer kind,
                               std::uint64_t read, std::uint64_t write, std::uintptr_t stream,
                               std::uint32_t reserved_root,
                               std::uint32_t secondary_resident) noexcept {
  if (!probe.record)
    return;
  if (probe_.record)
    Complete(false);
  probe_ = probe;
  sample_ = {probe.revision,
             common::system::steady_clock_now_ns(),
             0,
             0,
             read,
             write,
             kind,
             reserved_root,
             secondary_resident};
  const unsigned prior = unsigned(begin_ != nullptr) + unsigned(end_ != nullptr);
  timed_ = false;
  started_ = (begin_ || cudaEventCreate(&begin_) == cudaSuccess) &&
             (end_ || cudaEventCreate(&end_) == cudaSuccess) &&
             cudaEventRecord(begin_, reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess;
  sample_.events_created = unsigned(begin_ != nullptr) + unsigned(end_ != nullptr) - prior;
}

void ImageTransferTimer::End(std::uintptr_t stream) noexcept {
  if (probe_.record && started_)
    timed_ = cudaEventRecord(end_, reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess;
}

void ImageTransferTimer::Complete(bool settled) noexcept {
  if (!probe_.record)
    return;
  if (settled) {
    sample_.completed = common::system::steady_clock_now_ns();
    float ms{};
    if (timed_ && cudaEventElapsedTime(&ms, begin_, end_) == cudaSuccess && ms > 0)
      sample_.gpu_ns = static_cast<std::uint64_t>(ms * 1'000'000.0);
  }
  probe_.record(probe_, sample_);
  probe_ = {};
}
}  // namespace mmltk::frameworks::gpu
