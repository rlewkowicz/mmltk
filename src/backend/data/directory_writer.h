#pragma once
#include "catalog/class_catalog.h"
#include "mask_run.h"
#include "sample_geometry.h"
#include "common/io/staging_directory.h"
#include "common/io/file_digest.h"
#include "common/io/scoped_fd.h"
#include <stdexcept>
#include <functional>
#include <nlohmann/json.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>

namespace mmltk::backend::data::directory {
/// Reject an empty catalog or a class name exceeding the compiled format's byte limit.
void validate_catalog(const catalog::ClassCatalog&);
/// Map one source class to the requested output identifier and optionally include its joint schema.
[[nodiscard]] nlohmann::json category(const catalog::ClassCatalog&, std::size_t source,
                                      std::size_t output, bool joints);
/// Build split metadata from a nonempty class list and positive sample count.
[[nodiscard]] nlohmann::json categories(nlohmann::json classes, std::string_view split,
                                        std::uint32_t total);

/// Borrow one annotated object's class, geometry and optional source information for JSON output.
struct Instance final {
  /// Identify the object using its declared class name.
  std::string_view name;
  /// Store left, top, right and bottom bounds on the output canvas.
  std::array<double, 4> box{};
  /// Give a finite object area for serialization.
  double area{};
  /// Flag annotations that describe a crowd.
  bool crowd{};
  /// Mark an instance to be ignored when interpreting the labels.
  bool ignore{};
  /// Retain a source image identifier when supplied.
  std::optional<std::uint64_t> image_id{};
  /// Preserve the original instance identifier independently of output order.
  std::optional<std::uint64_t> annotation_id{};
  /// Record the source category number when available.
  std::optional<std::uint64_t> category_id{};
  /// Borrow mask runs, distinguishing a missing mask from an explicitly empty one.
  std::optional<std::span<const RLEPair>> mask{};
  /// Borrow ordered joint annotations when the instance carries keypoints.
  std::optional<std::span<const catalog::KeypointAnnotation>> joints{};
};

/// Encode a single instance with its optional source fields, rejecting nonfinite area.
[[nodiscard]] nlohmann::json object(const Instance&);
/// Build an annotation from the named class, sample geometry and optional mask support.
[[nodiscard]] nlohmann::json object(std::string_view name, const SampleGeometry::Shape&,
                                    std::optional<std::span<const RLEPair>> mask);

/// Report that the output has changed or can no longer accept the proposed write.
class DirectoryOutputStale final : public std::runtime_error {
public:
  /// Retain the message explaining why the segment is stale.
  using std::runtime_error::runtime_error;
};

/// Report a prefix whose publication may have succeeded despite failed verification.
class DirectoryPublicationUncertain final : public std::exception {
public:
  /// Capture the affected inclusive ordinal range and a bounded diagnostic without allocation.
  DirectoryPublicationUncertain(std::string_view message, std::uint32_t begin,
                                std::uint32_t end) noexcept;

  /// Return a diagnostic string valid for the exception's lifetime.
  [[nodiscard]] const char* what() const noexcept override { return detail_.data(); }

  /// Identify the first ordinal awaiting publication confirmation.
  std::uint32_t first;
  /// Identify the last ordinal included in the uncertain prefix.
  std::uint32_t last;

private:
  /// Store the null-terminated message within the exception object.
  std::array<char, 513> detail_{};
};

/// Encode distinct one-based samples concurrently and publish only the greatest complete contiguous
/// prefix in a fresh sibling directory.
class DirectoryWriter final {
public:
  /// Validate the destination and catalog and create a private segment with its provenance.
  DirectoryWriter(const std::filesystem::path& parent, const catalog::ClassCatalog&,
                  const nlohmann::json& segment);

  /// Borrow the final segment path, which may precede installation of the first sample.
  [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

  /// Return the latest confirmed contiguous sample count under the writer lock.
  [[nodiscard]] std::uint32_t published() const;
  /// Check only the exact uncertain range against the installed metadata without assigning ordinals
  /// or writing assets.
  [[nodiscard]] bool ConfirmPublication(std::uint32_t first, std::uint32_t last) const;
  /// Write a distinct one-based ordinal with exactly three RGB bytes per pixel, labels and
  /// provenance, then advance the contiguous prefix. Post-install verification failure reports the
  /// uncertain range.
  void Write(std::uint32_t ordinal, std::uint32_t width, std::uint32_t height,
             std::span<const std::uint8_t> rgb, std::span<const nlohmann::json> labels,
             const nlohmann::json& provenance, std::uint64_t policy_revision,
             std::function_ref<nlohmann::json()> policy);

private:
  /// Keep uncommitted files in a private sibling of the selected root.
  common::io::StagingDirectory staging_;
  /// Retain the public segment location across initial installation and prefix updates.
  std::filesystem::path root_;

  /// Pin a particular directory independently of later name changes.
  struct OwnedDirectory {
    /// Hold the opened directory identity until the writer retires.
    common::io::ScopedFd descriptor;
    /// Resolve child paths through the held descriptor.
    std::filesystem::path anchor;
    /// Pin a directory without following its final symlink and establish its descriptor-relative
    /// anchor.
    void Open(const std::filesystem::path&);
    /// Compare the current path to the pinned device and inode.
    [[nodiscard]] bool Matches(const std::filesystem::path&) const;
  };

  /// Keep the dataset directory open through its move to the final name.
  OwnedDirectory dataset_;
  /// Keep the training split pinned while workers commit individual assets.
  OwnedDirectory train_;
  /// Reject a replacement of the dataset or training directory.
  void VerifyDirectories(const std::filesystem::path&) const;
  /// Check directory identity and the last known catalog before extending the prefix.
  void VerifyPrefix(const std::filesystem::path&) const;
  /// Retain output class definitions for successive catalog installations.
  nlohmann::json classes_;
  /// Serialize ordinal claims, installation decisions and publication queries.
  mutable std::mutex mutex_;
  /// Remember the final ordinal of the confirmed prefix.
  std::uint32_t published_{};
  /// Remember the installed category file's identity for the next verification.
  std::optional<common::io::FileSnapshot> metadata_;

  /// Bind a failed post-install verification to its exact ordinal interval.
  struct UncertainPrefix {
    /// Start the uncertainty range just beyond the previous confirmed prefix.
    std::uint32_t first;
    /// End the uncertainty range at the attempted cumulative total.
    std::uint32_t last;
    /// Capture the installed catalog snapshot when available for later confirmation.
    std::optional<common::io::FileSnapshot> installed;
  };

  /// Keep evidence of a possible installation after verification failed.
  std::optional<UncertainPrefix> uncertain_;
  /// Reject further writes after an unsafe publication or destination failure.
  bool closed_{};
  /// Prevent concurrent writers from claiming the same ordinal.
  std::set<std::uint32_t> writing_;
  /// Track encoded ordinals waiting for preceding samples to close a gap.
  std::set<std::uint32_t> complete_;
  /// Avoid rewriting the same revision's policy while installing new samples.
  std::optional<std::uint64_t> policy_revision_;
};
}  // namespace mmltk::backend::data::directory
