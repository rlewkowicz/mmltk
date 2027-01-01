#pragma once
#include "common/io/checked_png.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace mmltk::backend::media::live {
/// Copy a segment's remaining encoding allowance per job while bounding each lane's retained
/// preparation storage separately.
class LiveSampleBudget final {
  /// Start with 384 MiB before reserving image and catalog costs.
  std::size_t remaining_ = 384U << 20;

public:
  /// Throw a length error with the supplied reason above 320 MiB of preparation storage.
  static void RequirePreparation(std::size_t bytes, const char* reason) {
    if (bytes > (320U << 20))
      throw std::length_error(reason);
  }

  /// Debit count times unit bytes after an overflow-safe allowance check or throw a length error.
  void Charge(std::size_t count, std::size_t unit, const char* reason) {
    if (unit && count > remaining_ / unit)
      throw std::length_error(reason);
    remaining_ -= count * unit;
  }

  /// Charge RGB PNG workspace for the specified pixel dimensions plus 16 MiB.
  void Image(std::uint32_t width, std::uint32_t height, const char* reason) {
    Charge(common::io::png_encode_workspace_bytes(width, height, 3), 1, reason);
    Charge(16U << 20, 1, reason);
  }

  /// Reserve 4096 encoding bytes for each class.
  void Classes(std::size_t count, const char* reason) { Charge(count, 4096, reason); }

  /// Charge 1024 bytes per schema name and 512 per connecting edge.
  void Schema(std::size_t names, std::size_t edges, const char* reason) {
    Charge(names, 1024, reason);
    Charge(edges, 512, reason);
  }

  /// Budget 16384 bytes per serialized sample record.
  void Records(std::size_t count, const char* reason) { Charge(count, 16384, reason); }

  /// Charge 96 bytes per encoded mask run.
  void MaskRuns(std::size_t count, const char* reason) { Charge(count, 96, reason); }

  /// Bound alternating-pixel runs per mask by 65535 and saturate the aggregate at the supplied
  /// limit.
  static constexpr std::size_t MaximumRuns(std::size_t masks, std::size_t pixels,
                                           std::size_t limit) noexcept {
    const auto per_mask = std::min<std::size_t>(UINT16_MAX, pixels / 2 + pixels % 2);
    return per_mask && masks > limit / per_mask ? limit : masks * per_mask;
  }
};
}  // namespace mmltk::backend::media::live
