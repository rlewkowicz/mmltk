#pragma once
#include "assist/image_assist_cuda.h"
#include "backend/data/mask_run.h"
#include <cstddef>
#include <cuda_runtime_api.h>
#include <functional>
#include <vector>

namespace mmltk::backend::imaging::raster::detail {
/// Project mask support and read only occupied words using caller-owned device and pinned buffers.
/// Provide unsigned-aligned buffers of the requested byte size and retain them with the source. At
/// each transfer boundary the wait must establish stream completion or propagate failure.
class CompactMaskRead final {
public:
  /// Validate contained content and 32-bit run offsets for the destination canvas.
  explicit CompactMaskRead(assist::Canvas);
  /// Required bytes for each unsigned-aligned workspace, including the count word.
  [[nodiscard]] std::size_t bytes() const noexcept;
  /// Keep buffers and source alive while the wait callback proves each transfer complete. Merge
  /// adjacent runs and throw length_error on overflow.
  [[nodiscard]] std::vector<data::RLEPair> Read(assist::Candidate, unsigned source_width,
                                                unsigned source_height, cudaStream_t,
                                                std::function_ref<void()> wait, void* device,
                                                void* pinned, std::size_t maximum_runs,
                                                const char* owner) const;

private:
  /// Output geometry and source crop origin used for nearest sampling.
  assist::Canvas target_;
  /// Maximum occupied 32-pixel groups across the canvas.
  std::size_t word_capacity_;
};
}  // namespace mmltk::backend::imaging::raster::detail
