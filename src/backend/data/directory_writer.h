#pragma once
#include "catalog/class_catalog.h"
#include "mask_run.h"
#include "src/common/io/staging_directory.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/scoped_fd.h"
#include <stdexcept>
#include <functional>
#include <nlohmann/json.hpp>
#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
namespace mmltk::backend::data::directory {
void validate_catalog(const catalog::ClassCatalog&);
[[nodiscard]] nlohmann::json category(const catalog::ClassCatalog&, std::size_t source, std::size_t output, bool joints);
[[nodiscard]] nlohmann::json categories(nlohmann::json classes, std::string_view split, std::uint32_t total);
struct Instance final {
 std::string_view name;
 std::array<double, 4> box{};
 double area{};
 bool crowd{}, ignore{};
 std::optional<std::uint64_t> image_id{}, annotation_id{}, category_id{};
 std::optional<std::span<const RLEPair>> mask{};
 std::optional<std::span<const catalog::KeypointAnnotation>> joints{};
};
[[nodiscard]] nlohmann::json object(const Instance&);
class DirectoryOutputStale final : public std::runtime_error {
public:
 using std::runtime_error::runtime_error;
};
class DirectoryPublicationUncertain final : public std::exception {
public:
 DirectoryPublicationUncertain(std::string_view message, std::uint32_t begin, std::uint32_t end) noexcept;
 [[nodiscard]] const char* what() const noexcept override { return detail_.data(); }
 std::uint32_t first, last;

private:
 std::array<char, 513> detail_{};
};
// One owner per fresh segment. Encode concurrently with distinct one-based ordinals;
// publish only the greatest immutable contiguous prefix. Stage and root are siblings.
class DirectoryWriter final {
public:
 DirectoryWriter(const std::filesystem::path& parent, const catalog::ClassCatalog&, const nlohmann::json& segment);
 [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
 [[nodiscard]] std::uint32_t published() const;
 // Verify the exact prefix whose post-publication verification failed. Never writes assets or assigns ordinals.
 [[nodiscard]] bool ConfirmPublication(std::uint32_t first, std::uint32_t last) const;
 void Write(std::uint32_t ordinal, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgb, std::span<const nlohmann::json> labels, const nlohmann::json& provenance,
  std::uint64_t policy_revision, std::function_ref<nlohmann::json()> policy);

private:
 common::io::StagingDirectory staging_;
 std::filesystem::path root_;
 struct OwnedDirectory {
  common::io::ScopedFd descriptor;
  std::filesystem::path anchor;
  void Open(const std::filesystem::path&);
  [[nodiscard]] bool Matches(const std::filesystem::path&) const;
 };
 OwnedDirectory dataset_, train_;
 void VerifyDirectories(const std::filesystem::path&) const;
 void VerifyPrefix(const std::filesystem::path&) const;
 nlohmann::json classes_;
 mutable std::mutex mutex_;
 std::uint32_t published_{};
 std::optional<common::io::FileSnapshot> metadata_;
 struct UncertainPrefix {
  std::uint32_t first, last;
  std::optional<common::io::FileSnapshot> installed;
 };
 std::optional<UncertainPrefix> uncertain_;
 bool closed_{};
 std::set<std::uint32_t> writing_;
 std::set<std::uint32_t> complete_;
 std::optional<std::uint64_t> policy_revision_;
};
}  // namespace mmltk::backend::data::directory
