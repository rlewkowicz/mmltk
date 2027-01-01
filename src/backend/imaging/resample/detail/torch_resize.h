#pragma once
#include "backend/imaging/resample/image_resize.h"
#include <cstddef>
#include <cstdint>
#include <span>

/// Keep CPU tensor-library admission and workspace planning inside the resampler.
namespace mmltk::backend::imaging::resample::detail {
/// Budget caller-visible planes separately from temporary storage internal to ATen.
struct TorchResizeStorage {
  /// Bytes for packed sequences of source and output float planes.
  std::size_t supplied_bytes = 0;
  /// Conservative allowance in bytes for layout copies, filter data and internal temporaries.
  std::size_t opaque_bytes = 0;
};

/// Throw unless the build supports Torch image resizing with a bounded OpenMP worker count.
void require_torch_resize();
/// Check dimensions and estimate plane and temporary bytes for bilinear or antialiased filtering,
/// throwing on overflow.
[[nodiscard]] TorchResizeStorage torch_resize_storage(std::uint32_t, std::uint32_t, std::uint32_t,
                                                      std::uint32_t, bool antialias);
/// Resize packed RGB8 into unit sRGB float planes after the input planes in scratch, releasing
/// tensor views before return.
void torch_resize(const std::uint8_t*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                  bool antialias, std::span<std::byte>, RgbResizeWork*);
}  // namespace mmltk::backend::imaging::resample::detail
