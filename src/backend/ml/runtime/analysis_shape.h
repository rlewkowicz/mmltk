#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
namespace mmltk::backend::ml::runtime {
inline constexpr std::size_t kMaximumAnalysisRank = 4U;
inline constexpr std::size_t kMaximumAnalysisRegions = 16U;
enum class AnalysisElementType : std::uint8_t { Float16, Float32, Int32, Int64, Uint8 };
[[nodiscard]] constexpr std::size_t analysis_element_bytes(AnalysisElementType type) noexcept {
 switch (type) {
  case AnalysisElementType::Float16: return 2U;
  case AnalysisElementType::Float32:
  case AnalysisElementType::Int32: return 4U;
  case AnalysisElementType::Int64: return 8U;
  case AnalysisElementType::Uint8: return 1U;
 }
 return 0U;
}
struct AnalysisShape final {
 std::uint8_t rank = 0U;
 std::uint32_t extents[kMaximumAnalysisRank]{};
 bool operator==(const AnalysisShape&) const = default;
 // Bytes for a prefix along the leading dimension. Zero denotes an empty or unrepresentable extent.
 [[nodiscard]] constexpr std::size_t bytes(AnalysisElementType type, std::size_t rows) const noexcept {
  if (!rank || rank > kMaximumAnalysisRank) return 0;
  auto stride = analysis_element_bytes(type);
  for (std::size_t axis = 1; axis < rank; ++axis) {
   if (!extents[axis] || stride > std::numeric_limits<std::size_t>::max() / extents[axis]) return 0;
   stride *= extents[axis];
  }
  return stride && rows <= std::numeric_limits<std::size_t>::max() / stride ? rows * stride : 0;
 }
};
}  // namespace mmltk::backend::ml::runtime
