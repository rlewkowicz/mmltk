#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
#include "image_source_binding.h"

namespace mmltk::frameworks::gpu {
/// Reuse CUDA timing events on the execution owner after stream settlement.
class ImageTransferTimer final {
public:
  /// Begin without active measurements or allocated events.
  ImageTransferTimer() = default;
  /// Keep reusable timing events unique to one timer.
  ImageTransferTimer(const ImageTransferTimer&) = delete;
  /// Prevent replacing the event pair during measurement.
  ImageTransferTimer& operator=(const ImageTransferTimer&) = delete;
  /// Destroy allocated timing events without propagating cleanup errors.
  ~ImageTransferTimer();
  /// Begin optional stream timing with byte counts, reporting any unfinished prior sample as
  /// unsettled.
  void Begin(ImageTransferProbe, ImagePixelTransfer, std::uint64_t read, std::uint64_t write,
             std::uintptr_t stream, std::uint32_t reserved_root = 0,
             std::uint32_t secondary_resident = 0) noexcept;
  /// Attempt to enqueue an end event after a successfully recorded start.
  void End(std::uintptr_t stream) noexcept;
  /// Emit the pending sample once, including completion timing only when settled.
  void Complete(bool settled) noexcept;

private:
  /// Pending measurement destination and frame correlation.
  ImageTransferProbe probe_{};
  /// Transfer metrics accumulated until settlement is reported.
  ImageTransferSample sample_{};
  /// Reusable CUDA event preceding the measured operation.
  cudaEvent_t begin_{};
  /// Reusable CUDA event following the measured operation.
  cudaEvent_t end_{};
  /// Indicate that event allocation and start recording succeeded.
  bool started_{};
  /// Permit elapsed-time calculation only after the end event was recorded.
  bool timed_{};
};
}  // namespace mmltk::frameworks::gpu
