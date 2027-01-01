#pragma once
#include "element_width.h"
#include <cstddef>
#include <cstdint>
#include <limits>

namespace mmltk::backend::ml::runtime {
/// Bounds analysis tensor descriptors to four axes.
inline constexpr std::size_t kMaximumAnalysisRank = 4U;
/// Limits one analysis request to sixteen source regions.
inline constexpr std::size_t kMaximumAnalysisRegions = 16U;
/// Identifies how each element of an analysis plane is stored.
enum class AnalysisElementType : std::uint8_t {
  /// Stores a two-byte floating-point value.
  Float16,
  /// Stores a four-byte floating-point value such as confidence.
  Float32,
  /// Represents signed four-byte labels and counts.
  Int32,
  /// Represents a signed eight-byte integer element.
  Int64,
  /// Stores a single unsigned byte such as an image channel.
  Uint8
};

/// Return scalar width in bytes or zero for an unsupported analysis type.
[[nodiscard]] constexpr std::size_t analysis_element_bytes(AnalysisElementType type) noexcept {
  return element_width(type);
}

/// Describes a bounded dense tensor with its leading dimension available for prefix operations.
struct AnalysisShape final {
  /// Specifies how many of the fixed axis slots describe the tensor.
  std::uint8_t rank = 0U;
  /// Stores element counts in logical dimension order.
  std::uint32_t extents[kMaximumAnalysisRank]{};
  /// Compare the rank and every stored extent including unused slots.
  bool operator==(const AnalysisShape&) const = default;

  /// Compute bytes for the supplied row count and trailing dimensions without checking the first
  /// extent, returning zero on empty or unrepresentable sizes.
  [[nodiscard]] constexpr std::size_t bytes(AnalysisElementType type,
                                            std::size_t rows) const noexcept {
    if (!rank || rank > kMaximumAnalysisRank)
      return 0;
    auto stride = analysis_element_bytes(type);
    for (std::size_t axis = 1; axis < rank; ++axis) {
      if (!extents[axis] || stride > std::numeric_limits<std::size_t>::max() / extents[axis])
        return 0;
      stride *= extents[axis];
    }
    return stride && rows <= std::numeric_limits<std::size_t>::max() / stride ? rows * stride : 0;
  }
};
}  // namespace mmltk::backend::ml::runtime
