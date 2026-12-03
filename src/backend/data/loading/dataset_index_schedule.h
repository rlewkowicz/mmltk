#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace mmltk::backend::data {
struct DatasetIndexSchedule final {
 std::vector<std::uint32_t> image_indices;
 std::vector<std::uint64_t> draw_keys;
 std::vector<std::uint64_t> microbatch_keys;

 struct Occurrences {
  std::span<const std::uint32_t> image_indices;
  std::span<const std::uint64_t> draw_keys;
 };
 struct DrawRange {
  Occurrences global;
  Occurrences local;
 };
 // Both views borrow this schedule. A complete keyed draw is independent of the optional microbatch keys.
 [[nodiscard]] std::optional<DrawRange> draw_range(std::size_t microbatch, std::size_t width, std::size_t begin, std::size_t count) const noexcept {
  if (width == 0 || microbatch >= image_indices.size() / width || draw_keys.size() != image_indices.size() || begin > width || count > width - begin) return std::nullopt;
  const auto offset = microbatch * width;
  const Occurrences global{std::span{image_indices}.subspan(offset, width), std::span{draw_keys}.subspan(offset, width)};
  return DrawRange{global, {global.image_indices.subspan(begin, count), global.draw_keys.subspan(begin, count)}};
 }
};
}  // namespace mmltk::backend::data
