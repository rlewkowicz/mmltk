#pragma once
#include <optional>
#include <cstdint>
#include "frameworks/reflection/reflection_metadata.h"
#include <span>
#include <string>
#include <string_view>

namespace mmltk::backend::models::rfdetr {
/// Identifies classifier conventions attached to known official weight files.
enum class OfficialClassLayout : std::uint8_t {
  /// No slot mapping is established by the asset catalog.
  Unresolved,
  /// Preserve COCO’s sparse category positions in the classifier.
  CocoSparse,
  /// Place the person logit before the background position.
  PersonActiveFirst,
  /// Place background before the person logit in the pose checkpoint.
  PersonBackgroundFirst
};
MMLTK_REFLECT_ENUM(OfficialClassLayout)

/// Combines stock download metadata with the expected output mapping.
struct WeightAsset final {
  /// Canonical local basename used for exact asset lookup.
  std::string_view filename;
  /// Borrowed URL of the corresponding stock model file.
  std::string_view download_url;
  /// Published MD5 checksum text for this weight file.
  std::string_view md5_hash;
  /// Slot convention associated with a verified copy of this asset.
  OfficialClassLayout class_layout = OfficialClassLayout::Unresolved;
  /// Expected physical logit count, zero when unspecified.
  std::uint16_t classifier_width = 0U;
  /// Compare both the weight source and its expected classifier geometry.
  constexpr bool operator==(const WeightAsset&) const noexcept = default;
};

/// Borrow the complete static list of registered weight files.
[[nodiscard]] std::span<const WeightAsset> weight_catalog() noexcept;
/// Return the static asset with this exact basename or null.
[[nodiscard]] const WeightAsset* find_weight_asset(std::string_view filename) noexcept;
/// Look up only the path’s final component without reading the file.
[[nodiscard]] std::optional<WeightAsset> resolve_weight_asset_for_path(const std::string& path);
/// Check whether an exact filename appears in the stock weight catalog.
[[nodiscard]] bool is_registered_weight_asset(std::string_view filename) noexcept;
}  // namespace mmltk::backend::models::rfdetr
