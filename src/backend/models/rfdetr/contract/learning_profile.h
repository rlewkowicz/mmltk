#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::models::rfdetr {
struct PresetCatalogEntry;

/// Maximum bytes in a profile key shared by saved settings and directory names.
inline constexpr std::size_t kLearningProfileKeyBytes = 48;

/// Maximum profiles carried in the shared settings snapshot.
inline constexpr std::size_t kLearningProfileCapacity = 32;

/// One JSON profile binding a native square crop to a detector and ordered foreground labels.
struct LearningProfileDefinition final {
  /// Identity derived from the filename stem. An explicit JSON key is rejected.
  MMLTK_MAX_BYTES(kLearningProfileKeyBytes) std::string key;
  /// Nonempty, NUL-free display name of up to 64 bytes, defaulting to the filename stem.
  MMLTK_MAX_BYTES(64U) std::string label;
  /// Case-sensitive catalog name that selects the task, topology and detector input size.
  MMLTK_MAX_BYTES(128U) std::string preset_name;
  /// Side length of the native capture crop, from one through 65,535 pixels.
  std::uint32_t crop_size{};
  /// One to 256 unique nonempty names in foreground order. Each permits up to 31 bytes
  /// without embedded NUL. Spelling and case participate in identity.
  MMLTK_MAX_ITEMS(256U) MMLTK_MAX_BYTES(31U) std::vector<std::string> classes;
  /// Optional unique nonzero numeric ordering key. Omit for filename-ordered profiles.
  std::uint8_t legacy_id{};

  /// Resolve the selected model or throw if the catalog does not recognize its name.
  [[nodiscard]] const PresetCatalogEntry& preset() const;
  /// Compare the complete profile including its key, label, ordering ID and class order.
  bool operator==(const LearningProfileDefinition&) const = default;
};
MMLTK_REFLECT_FIELDS(LearningProfileDefinition)

/// Accepted profiles and the first discovery warning, if any.
struct LearningProfileCatalog final {
  /// Entries with numeric IDs in ascending order followed by the remaining profiles in filename order.
  MMLTK_MAX_ITEMS(kLearningProfileCapacity) std::vector<LearningProfileDefinition> profiles;
  /// First directory or file error. Successfully admitted profiles remain usable.
  MMLTK_MAX_BYTES(512U) std::string warning;
  /// Compare profiles in lookup order together with the discovery warning.
  bool operator==(const LearningProfileCatalog&) const = default;
};
MMLTK_REFLECT_FIELDS(LearningProfileCatalog)

/// Accept an ASCII letter or digit followed by letters, digits, hyphens or underscores.
/// Enforce the key byte limit and reserve `None`, `none` and `run`.
[[nodiscard]] bool valid_learning_profile_key(std::string_view key) noexcept;

/// Read visible regular JSON files in filename order without following symlinks.
/// Enforce 16 KiB per file and a shared 16 KiB settings budget. Skip invalid entries.
[[nodiscard]] LearningProfileCatalog read_learning_profiles(const std::filesystem::path& directory);

/// Borrow the launch-wide catalog. Discovery checks working, repository and installed
/// directories in order and reads only the first available location.
[[nodiscard]] const LearningProfileCatalog& learning_profiles();

/// Return the first exact square crop match or null. The catalog owns the result.
[[nodiscard]] const LearningProfileDefinition* find_learning_profile(std::uint32_t width,
                                                                     std::uint32_t height);

/// Borrow the named profile or throw if its key is absent.
[[nodiscard]] const LearningProfileDefinition& learning_profile(std::string_view key);
}  // namespace mmltk::backend::models::rfdetr
