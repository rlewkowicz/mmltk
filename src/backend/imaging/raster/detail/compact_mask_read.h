#pragma once
#include "image_assist_cuda.h"
#include "src/backend/data/mask_run.h"
#include <cstddef>
#include <functional>
#include <vector>
namespace mmltk::backend::imaging::raster::detail {
// Both buffers start at an unsigned-aligned address and have bytes() usable bytes.
// The caller retains them and the source. Its wait must prove physical stream
// completion or propagate the owner's failure at either transfer boundary.
class CompactMaskRead final {
public:
 explicit CompactMaskRead(assist::Canvas);
 [[nodiscard]] std::size_t bytes() const noexcept;
 [[nodiscard]] std::vector<data::RLEPair> Read(
  assist::Candidate, unsigned source_width, unsigned source_height, cudaStream_t, std::function_ref<void()> wait, void* device, void* pinned, std::size_t maximum_runs, const char* owner) const;

private:
 assist::Canvas target_;
 std::size_t word_capacity_;
};
}  // namespace mmltk::backend::imaging::raster::detail
