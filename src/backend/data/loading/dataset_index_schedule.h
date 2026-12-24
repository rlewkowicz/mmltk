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
 // Optional immutable boundaries preserve logical draws with unequal or
 // empty physical shares. The final offset equals image_indices.size().
 std::vector<std::size_t> batch_offsets{};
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
  if (draw_keys.size() != image_indices.size()) return std::nullopt;
  std::size_t offset{};
  if (batch_offsets.empty()) {
   if (!width || microbatch >= image_indices.size() / width) return std::nullopt;
   offset = microbatch * width;
  } else {
   if (microbatch >= batch_offsets.size() - 1) return std::nullopt;
   offset = batch_offsets[microbatch];
   const auto end = batch_offsets[microbatch + 1];
   if (end < offset || end > image_indices.size()) return std::nullopt;
   width = end - offset;
  }
  if (begin > width || count > width - begin) return std::nullopt;
  const Occurrences global{std::span{image_indices}.subspan(offset, width), std::span{draw_keys}.subspan(offset, width)};
  return DrawRange{global, {global.image_indices.subspan(begin, count), global.draw_keys.subspan(begin, count)}};
 }
};
}  // namespace mmltk::backend::data
