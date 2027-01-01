#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace mmltk::backend::data {
/// Retain an ordered dataset draw with optional per-occurrence and microbatch identities.
struct DatasetIndexSchedule final {
  /// Map each scheduled occurrence to its source image index.
  std::vector<std::uint32_t> image_indices;
  /// Distinguish repeated selections by a key parallel to the image indices.
  std::vector<std::uint64_t> draw_keys;
  /// Optionally supply one identity for each logical microbatch.
  std::vector<std::uint64_t> microbatch_keys;
  /// Use explicit boundaries for unequal or empty shares, ending at the total number of scheduled
  /// occurrences.
  std::vector<std::size_t> batch_offsets{};

  /// Borrow corresponding image indices and occurrence keys from a schedule.
  struct Occurrences {
    /// Identify the source images in this occurrence range.
    std::span<const std::uint32_t> image_indices;
    /// Associate each borrowed image occurrence with its draw identity.
    std::span<const std::uint64_t> draw_keys;
  };

  /// Pair a complete keyed microbatch with the requested local portion.
  struct DrawRange {
    /// Borrow the entire logical draw independent of optional microbatch keys.
    Occurrences global;
    /// Borrow the checked subrange assigned to this participant.
    Occurrences local;
  };

  /// Borrow global and local occurrence spans for a full uniform or explicitly bounded draw,
  /// returning empty for missing occurrence keys or invalid bounds.
  [[nodiscard]] std::optional<DrawRange> draw_range(std::size_t microbatch, std::size_t width,
                                                    std::size_t begin,
                                                    std::size_t count) const noexcept {
    if (draw_keys.size() != image_indices.size())
      return std::nullopt;
    std::size_t offset{};
    if (batch_offsets.empty()) {
      if (!width || microbatch >= image_indices.size() / width)
        return std::nullopt;
      offset = microbatch * width;
    } else {
      if (microbatch >= batch_offsets.size() - 1)
        return std::nullopt;
      offset = batch_offsets[microbatch];
      const auto end = batch_offsets[microbatch + 1];
      if (end < offset || end > image_indices.size())
        return std::nullopt;
      width = end - offset;
    }
    if (begin > width || count > width - begin)
      return std::nullopt;
    const Occurrences global{std::span{image_indices}.subspan(offset, width),
                             std::span{draw_keys}.subspan(offset, width)};
    return DrawRange{
      global, {global.image_indices.subspan(begin, count), global.draw_keys.subspan(begin, count)}};
  }
};
}  // namespace mmltk::backend::data
