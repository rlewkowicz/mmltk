#include "learning_profile.h"
#include "preset_catalog.h"
#include "backend/data/catalog/class_catalog.h"
#include "common/system/runtime_paths.h"
#include "frameworks/serialization/reflected_json.h"
#include <algorithm>
#include "common/io/file_digest.h"
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <system_error>

namespace mmltk::backend::models::rfdetr {
/// Filesystem operations for locating installed learning profiles.
namespace fs = std::filesystem;

const PresetCatalogEntry& LearningProfileDefinition::preset() const {
  const auto* entry = find_preset_catalog_entry(preset_name);
  if (!entry)
    throw std::invalid_argument("Unknown model preset " + preset_name);
  return *entry;
}

bool valid_learning_profile_key(std::string_view key) noexcept {
  constexpr std::string_view alphabet =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
  return !key.empty() && key.size() <= kLearningProfileKeyBytes &&
         key.find_first_not_of(alphabet) == key.npos && key != "None" && key != "none" &&
         key != "run" && key.front() != '-' && key.front() != '_';
}

namespace {
/// Read at most 16 KiB of profile JSON, validating the filename key, preset, dimensions and class
/// catalog.
LearningProfileDefinition read_profile(const fs::path& path) {
  constexpr std::size_t limit = 16384;
  const auto key = path.stem().string();
  if (!valid_learning_profile_key(key))
    throw std::invalid_argument("Invalid profile filename");
  std::string bytes;
  (void)common::io::FileSnapshot::ReadContents(path, bytes, limit);
  auto record = nlohmann::json::parse(bytes);
  if (!record.is_object() || record.contains("key"))
    throw std::invalid_argument("Use a JSON object with the filename as its key");
  record["key"] = key;
  if (!record.contains("legacy_id"))
    record["legacy_id"] = 0;
  if (!record.contains("label"))
    record["label"] = key;
  auto row = frameworks::serialization::decode_reflected_json<LearningProfileDefinition>(
      record.dump(), {.max_bytes = limit, .max_items = 512, .max_depth = 4});
  (void)row.preset();
  if (row.label.empty() || row.label.contains('\0') || !row.crop_size || row.crop_size > 65535 ||
      row.classes.empty())
    throw std::invalid_argument("Expected a label, crop size and ordered class names");
  (void)data::catalog::ClassCatalog(row.classes, 31);
  return row;
}
}  // namespace

LearningProfileCatalog read_learning_profiles(const fs::path& directory) {
  LearningProfileCatalog catalog;
  std::vector<fs::path> entries;
  std::error_code error;
  for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
    if (it->path().extension() != ".json" || it->path().filename().native().starts_with('.'))
      continue;
    std::error_code status;
    if (fs::is_regular_file(it->symlink_status(status)))
      entries.push_back(it->path());
  }
  if (error)
    catalog.warning = "Cannot read training-profiles directory: " + error.message();
  std::ranges::sort(entries);
  // Bound the profile contribution to the shared settings snapshot.
  std::size_t remaining = 16 * 1024;
  for (const auto& path : entries) {
    try {
      auto profile = read_profile(path);
      if (profile.legacy_id && std::ranges::contains(catalog.profiles, profile.legacy_id,
                                                     &LearningProfileDefinition::legacy_id))
        throw std::invalid_argument("Duplicate legacy_id. Omit legacy_id for new profiles");
      auto size = 128 + profile.key.size() + profile.label.size() + profile.preset_name.size();
      for (const auto& name : profile.classes)
        size += name.size() + 2;
      if (catalog.profiles.size() >= kLearningProfileCapacity || size > remaining)
        throw std::invalid_argument("Profile catalog capacity exceeded");
      remaining -= size;
      catalog.profiles.push_back(std::move(profile));
    } catch (const std::exception& exception) {
      if (catalog.warning.empty())
        catalog.warning = "Skipped " + path.filename().string() + ": " + exception.what();
    }
  }
  if (catalog.warning.size() > 512)
    catalog.warning = "Could not read one or more JSON files in training-profiles";
  std::ranges::stable_sort(catalog.profiles, {}, [](const auto& row) {
    return row.legacy_id ? int(row.legacy_id) : 256;
  });
  return catalog;
}

// One immutable catalog per launch. Borrowed crop and class views remain valid
// until all readers and asynchronous sample writers finish.
const LearningProfileCatalog& learning_profiles() {
  static const auto profiles = [] {
    /// Resolve profile search locations through the shared runtime paths.
    namespace paths = common::system::runtime_paths;
    for (const auto& directory :
         {fs::path{"training-profiles"}, paths::repository_root() / "training-profiles"}) {
      std::error_code error;
      if (fs::exists(directory, error) || error)
        return read_learning_profiles(directory);
    }
    return read_learning_profiles(paths::share_root() / "training-profiles");
  }();
  return profiles;
}

const LearningProfileDefinition* find_learning_profile(std::uint32_t width, std::uint32_t height) {
  if (width == height)
    for (const auto& profile : learning_profiles().profiles)
      if (profile.crop_size == width)
        return &profile;
  return nullptr;
}

const LearningProfileDefinition& learning_profile(std::string_view key) {
  for (const auto& profile : learning_profiles().profiles)
    if (profile.key == key)
      return profile;
  throw std::invalid_argument("Unknown learning profile: " + std::string(key));
}
}  // namespace mmltk::backend::models::rfdetr
