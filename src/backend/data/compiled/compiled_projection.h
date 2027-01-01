#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include "common/types/cancellation_observation.h"

namespace mmltk::backend::data {
/// Report the population and storage used by a projected partition.
struct ProjectedSplit final {
  /// Count images retaining a matching annotation.
  std::uint32_t images{};
  /// Count foreground instances written to this split.
  std::uint64_t instances{};
  /// Count retained instances with a mask.
  std::uint64_t masks{};
  /// Count encoded mask runs across retained images.
  std::uint64_t runs{};
  /// Report the complete compiled split size in bytes.
  std::uint64_t bytes{};
};

/// Publish square train and validation projections of file-backed Stretch Tensor13 data, requiring
/// matches for the first class in each split and reserving the other names.
[[nodiscard]] std::array<ProjectedSplit, 2> project_compiled_dataset(
    const std::filesystem::path& source, const std::filesystem::path& output,
    std::uint32_t resolution, std::span<const std::string_view> classes,
    common::concurrency::CancellationObservation = {});
}  // namespace mmltk::backend::data
