#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace mmltk::backend::models::rfdetr {
/// Largest candidate count addressable by signed 32-bit indices.
inline constexpr std::size_t kMaximumPredictionCandidates =
    std::numeric_limits<std::int32_t>::max();
/// One GiB ceiling for each independently allocated prediction tensor, including masks.
inline constexpr std::size_t kMaximumPredictionTensorBytes = 1ULL << 30U;
/// Process prediction masks in chunks budgeted at 16 MiB.
inline constexpr std::size_t kPredictionMaskChunkBytes = 16ULL << 20U;
/// One GiB limit for encoded prediction output.
inline constexpr std::size_t kMaximumPredictionEncodedBytes = 1ULL << 30U;
/// Bound mask runs by reserving 22 bytes per pair of unsigned 32-bit decimal fields with
/// separators.
inline constexpr std::size_t kMaximumPredictionMaskRuns = kMaximumPredictionEncodedBytes / 22U;
/// Largest mask area representable by an unsigned 32-bit pixel count.
inline constexpr std::size_t kMaximumEncodedMaskPixels = std::numeric_limits<std::uint32_t>::max();

/// Reject empty candidate limits and counts exceeding signed indexing.
inline void validate_prediction_candidates(std::size_t requested) {
  if (requested == 0U || requested > kMaximumPredictionCandidates)
    throw std::invalid_argument("RF-DETR candidate limit exceeds supported signed indexing");
}

/// Multiply positive extents within the supplied ceiling or throw invalid_argument.
[[nodiscard]] inline std::size_t checked_prediction_extent(std::size_t count, std::size_t stride,
                                                           std::size_t maximum) {
  if (count == 0U || stride == 0U || count > maximum / stride)
    throw std::invalid_argument("RF-DETR prediction extent exceeds supported storage");
  return count * stride;
}
}  // namespace mmltk::backend::models::rfdetr
