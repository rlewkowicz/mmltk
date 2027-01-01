#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#include "augmentation_plan.h"

namespace mmltk::backend::models::rfdetr {
/// Builds a linear-time donor index for exact constant-time circular choices.
class CachedAugmentationDonorIndex final {
public:
  /// Reindexes nonnegative labels in slot order, borrowing unchanged metadata until selections
  /// finish and reusing index capacity.
  void rebuild(std::span<const GpuAugmentationDonor> donors);
  /// Starts from the keyed cache slot and returns an eligible different-image donor or minus one.
  [[nodiscard]] std::int64_t select_for_image(std::uint64_t key,
                                              std::uint32_t source) const noexcept;
  /// Finds the first usable different-image slot with wraparound, returning minus one for an
  /// invalid start or no match.
  [[nodiscard]] std::int64_t select(std::size_t start, std::uint32_t source) const noexcept;

private:
  /// Borrows the original catalog, which must remain stable across selections.
  std::span<const GpuAugmentationDonor> donors_;
  /// Usable slot positions in original catalog order.
  std::vector<std::size_t> valid_;
  /// First nonnegative-label slot at or after each position with circular wraparound.
  std::vector<std::int64_t> first_valid_;
  /// First usable slot beyond each run of candidates from the same image, or minus one.
  std::vector<std::int64_t> next_different_;
};
}  // namespace mmltk::backend::models::rfdetr
