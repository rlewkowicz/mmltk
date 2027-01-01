#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>
#include "backend/data/catalog/class_catalog.h"
#include "compiled_format.h"
#include "compiled_payload.h"
#include "compiled_format_limits.h"
#include "backend/data/compiler/compile_output_options.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/types/cancellation_observation.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <filesystem>
#include <memory>
#include <span>
#include <vector>
#include "compiled_block_target.h"
#include "compiled_tensor_format.h"

namespace mmltk::backend::data::tensor {
/// Name the local coordinator targeted by each tensor split link.
inline constexpr std::string_view coordinator_name = "dataset.mmltk";
/// Check a split alias against the coordinator, optionally permitting an absent entry.
[[nodiscard]] bool split_alias(const std::filesystem::path&, bool allow_absent);
/// Distinguish a version 13 coordinator from individual tensor shards.
inline constexpr std::array<std::uint8_t, 8> coordinator_magic{'M', 'M', 'L', 'T',
                                                               'K', 'C', '1', '3'};

/// Bind an entire tensor generation to its catalog, splits and shard set.
struct Coordinator final {
  /// Mark the record as a tensor coordinator.
  std::array<std::uint8_t, 8> tag = coordinator_magic;
  /// Select the supported wire layout for decoding.
  std::uint32_t version = kTensorVersion;
  /// Specify how the referenced storage members are opened and charged.
  CompileBackend backend{};
  /// Record the image resizing policy shared across splits.
  std::uint8_t resize{};
  /// Count the partition records preceding the shard bindings.
  std::uint16_t split_count{};
  /// Identify the dataset across successive publications.
  Uuid object{};
  /// Distinguish successive commits of this dataset.
  std::uint64_t generation{};
  /// Measure the encoded coordinator in bytes.
  std::uint64_t bytes{};
  /// Charge the aligned coordinator and every member in bytes.
  std::uint64_t object_bytes{};
  /// Count the slot locators across all splits.
  std::uint64_t sample_count{};
  /// Count member paths and their corresponding bindings.
  std::uint32_t shards{};
  /// Record the common output image width in pixels.
  std::uint32_t width{};
  /// Record the common output image height in pixels.
  std::uint32_t height{};
  /// Bound the encoded class catalog in bytes.
  std::uint32_t catalog_bytes{};
  /// Bind member catalogs to the same ordered classes.
  Digest catalog_sha256{};
  /// Detect changes to the encoded coordinator.
  Digest checksum{};
};

/// Describe one contiguous partition of the global locator table.
struct Membership final {
  /// Identify the logical partition represented by this range.
  Split split{};
  /// Keep the unused wire field zero.
  std::uint16_t reserved{};
  /// Count stable IDs including entries without an image.
  std::uint32_t slots{};
  /// Count populated slots in the partition.
  std::uint32_t images{};
  /// Bound the instance count that a single image can require.
  std::uint32_t max_instances{};
  /// Bound label buffer requirements for a single slot.
  std::uint32_t max_labels{};
  /// Index the partition's first entry in the coordinator locator table.
  std::uint64_t first{};
};

/// Pair annotation facts with the bounded name of an indexed source.
struct SourceRecord final {
  /// Describe source identity and the size of its annotation columns.
  Source source{};
  /// Store the split-qualified source name with a zero-filled tail.
  std::array<std::uint8_t, 40> name{};

  /// Check the annotation discriminator and require generic zero identity when the image ID is
  /// absent.
  [[nodiscard]] static bool valid_identity(const Source& value) noexcept {
    return value.has_image_id <= 1 && value.annotation <= AnnotationSource::CoconutObjects365V2 &&
           (value.has_image_id ||
            (!value.image_id && value.annotation == AnnotationSource::Generic));
  }
};
MMLTK_REFLECT_FIELDS(Coordinator)
MMLTK_REFLECT_FIELDS(Membership)
MMLTK_REFLECT_FIELDS(SourceRecord)
static_assert(width<Coordinator>() == 144 && width<Membership>() == 28 &&
              width<SourceRecord>() == 64);

/// Describe one readable tensor range and its integrity check.
struct Extent final {
  /// Select the storage member containing this range.
  std::uint32_t shard{};
  /// Locate the first byte relative to the shard.
  std::uint64_t offset{};
  /// Count meaningful bytes before alignment padding.
  std::uint64_t useful{};
  /// Reserve this many bytes for an aligned transfer.
  std::uint64_t padded{};
  /// Check the stored payload against its indexed digest.
  Digest digest{};
  /// Compare member, range, padding and digest together.
  bool operator==(const Extent&) const = default;
};

/// Collect the validated metadata and physical reads for one populated slot.
struct Selection final {
  /// Identify the row supplied by the coordinator.
  Locator location;
  /// Retain image geometry and index bindings from the shard.
  Sample sample;
  /// Supply expected source and sample facts for checking numeric data.
  NumericIdentity numeric;
  /// Locate the planar image bytes for this row.
  [[= Payload::Image]] Extent image;
  /// Locate the annotation columns and numeric identity.
  [[= Payload::Numeric]] Extent targets;
  /// Locate the shard's shared class and keypoint tables.
  [[= Payload::Semantics]] Extent semantics;
  /// Borrow the requested payload range or reject an unknown payload kind.
  [[nodiscard]] const Extent& extent(Payload payload) const;
  /// Return a bit mask of referenced shards, rejecting unrepresentable indices.
  [[nodiscard]] std::uint64_t required_shards() const;
};
MMLTK_REFLECT_FIELDS(Selection)
/// Bind each reflected payload kind to its corresponding selection field.
inline constexpr auto payload_members =
    frameworks::reflection::enum_member_bindings<Selection, Extent, Payload>(
        [](auto) { return true; });

inline const Extent& Selection::extent(Payload payload) const {
  if (const auto* extent =
          frameworks::reflection::find_enum_member<payload_members>(*this, payload))
    return *extent;
  throw std::invalid_argument("unknown tensor payload");
}

inline std::uint64_t Selection::required_shards() const {
  static_assert(kMaxTensorShards <= std::numeric_limits<std::uint64_t>::digits);
  std::uint64_t mask = 0;
  frameworks::reflection::visit_enum_members<payload_members>([&]<auto, auto Member> {
    const auto shard = (this->*Member).shard;
    if (shard >= kMaxTensorShards)
      throw std::out_of_range("tensor shard index exceeds the shard mask");
    mask |= std::uint64_t{1} << shard;
  });
  return mask;
}

/// Keep the decoded tables required to plan or read a single member.
struct ShardIndex final {
  /// Describe the layout and identity of this shard.
  Header header;
  /// Index the ordered directory by section kind.
  std::array<Section, Header{}.directory_count> sections{};
  /// Pair each row with its original source facts.
  std::vector<SourceRecord> sources;
  /// Store image geometry and index offsets in local row order.
  std::vector<Sample> samples;
  /// Index the aligned numeric ranges for each row.
  std::vector<Target> targets;
  /// Retain image and target digests plus the shared semantics digest.
  std::vector<Digest> checksums;

  /// Borrow the directory entry for a recognized kind.
  [[nodiscard]] const Section& section(Kind kind) const { return sections.at(section_index(kind)); }

  /// Validate a populated locator against this shard and return checked read ranges.
  [[nodiscard]] Selection select(const Locator&, const Coordinator&) const;
  /// Compute the aligned cost of the header, directory and shared sections.
  [[nodiscard]] static std::size_t fixed_bytes(std::size_t catalog_bytes,
                                               std::size_t semantic_bytes, std::size_t alignment);
  /// Size the aligned row tables with optional integrity storage.
  [[nodiscard]] static std::size_t table_bytes(std::size_t rows, std::size_t alignment,
                                               bool integrity);
  /// Charge the additional tables, alignment and payload space for one more row.
  [[nodiscard]] std::size_t row_growth(std::size_t image_bytes, std::size_t numeric_bytes) const;
  /// Derive section and row addresses solely from sizes, counts and alignment.
  void layout(std::size_t catalog_bytes, std::size_t semantic_bytes, std::uint64_t image_bytes);
  /// Serialize shard metadata and catalog while finalizing integrity fields.
  [[nodiscard]] Bytes encode(std::span<const std::uint8_t> catalog);
  /// Read and validate member metadata within the remaining budget, observing cancellation.
  [[nodiscard]] static ShardIndex read(const BlockTarget&, const Coordinator&,
                                       std::span<const std::uint8_t> catalog,
                                       common::concurrency::CancellationObservation,
                                       std::size_t remaining = COMPILED_METADATA_CAPACITY);
};
MMLTK_REFLECT_FIELDS(ShardIndex)

/// Describe a dataset publication and resolve stable slots to member rows.
struct Manifest final {
  /// Report a decoded attempt with damaged bindings without retaining its large tables.
  struct BindingError final : std::runtime_error {
    /// Keep the failed attempt's generation and paths for recovery inspection.
    BindingError(const char*, Manifest&&);
    /// Identify the generation whose bindings failed validation.
    std::uint64_t generation;
    /// Retain the associated storage locations for inspection.
    std::vector<std::filesystem::path> paths;
  };

  /// Store the generation-wide policy, dimensions and integrity facts.
  Coordinator control;
  /// Partition the locator array into ordered split ranges.
  std::vector<Membership> splits;
  /// Bind each shard to its physical storage and header evidence.
  std::vector<Member> members;
  /// Locate the storage members in shard order.
  std::vector<std::filesystem::path> paths;
  /// Map every split-local slot to a shard and row.
  std::vector<Locator> locations;
  /// Retain the serialized class definitions shared by all members.
  Bytes catalog;
  /// Size the coordinator from its variable-length paths, catalog, splits and locators.
  [[nodiscard]] static std::size_t coordinator_bytes(std::size_t catalog_bytes,
                                                     std::size_t split_count, std::size_t slots,
                                                     std::span<const std::filesystem::path>);
  /// Translate a member length into a backend-specific storage charge.
  [[nodiscard]] static std::uint64_t member_charge(std::uint64_t bytes, CompileBackend);
  /// Estimate the lower bound for the selected destinations and image layout.
  [[nodiscard]] static std::uint64_t minimum_bytes(const Destinations&, std::size_t catalog_bytes,
                                                   std::size_t semantic_bytes, std::size_t splits,
                                                   std::size_t images, std::size_t stride);
  /// Derive coordinator and complete object charges from the planned bindings.
  void plan();
  /// Serialize the coordinator with consistent lengths and checksum.
  [[nodiscard]] Bytes encode();
  /// Decode bounded coordinator or intent data, checking locator order and populations when
  /// per-shard counts are requested.
  [[nodiscard]] static Manifest decode_bytes(std::span<const std::uint8_t>,
                                             common::concurrency::CancellationObservation = {},
                                             bool intent = false,
                                             std::vector<std::uint64_t>* shard_rows = nullptr);
  /// Compare generation and storage bindings while permitting header evidence absent from an
  /// intent.
  [[nodiscard]] bool same_attempt(const Manifest&) const noexcept;
  /// Check every locator and partition count against the loaded shard tables.
  void verify_rows(std::span<const ShardIndex>, common::concurrency::CancellationObservation) const;
  /// Borrow the partition record for a present split or throw.
  [[nodiscard]] const Membership& membership(Split) const;
};

/// Pin the open coordinator and all local split links before any shard is indexed.
class LiveManifest final {
public:
  /// Decode the supplied coordinator and capture the complete split namespace.
  LiveManifest(std::filesystem::path root, common::io::FileHandle,
               common::concurrency::CancellationObservation);
  /// Open a dataset root for shared immutable coordinator access with cancellation.
  [[nodiscard]] static std::shared_ptr<const LiveManifest> open(
      const std::filesystem::path& root, common::concurrency::CancellationObservation = {});

  /// Borrow the descriptor that pins the admitted coordinator.
  [[nodiscard]] const common::io::FileHandle& file() const noexcept { return file_; }

  /// Borrow the coordinator identity captured at open.
  [[nodiscard]] const common::io::FileSnapshot& snapshot() const noexcept { return snapshot_; }

  /// Read the checked coordinator tables while their owner remains alive.
  [[nodiscard]] const Manifest& manifest() const noexcept { return manifest_; }

  /// Access the decoded class vocabulary shared by this generation.
  [[nodiscard]] const std::shared_ptr<const catalog::ClassCatalog>& class_catalog() const noexcept {
    return catalog_;
  }

  /// Return the expected population of a checked shard index.
  [[nodiscard]] std::uint64_t rows(std::size_t shard) const { return rows_.at(shard); }

  /// Build the local alias path for the requested split.
  [[nodiscard]] std::filesystem::path path(Split) const;
  /// Resolve a split name only if its link still reaches the pinned coordinator.
  [[nodiscard]] Split split(const std::filesystem::path&) const;
  /// Check filename, link identity and local coordinator binding for a partition.
  [[nodiscard]] bool matches(const std::filesystem::path&, Split) const;
  /// Fail if the coordinator or any admitted split link has changed.
  void require_unchanged() const;

private:
  /// Retain the directory containing the local split namespace.
  std::filesystem::path root_;
  /// Own the coordinator descriptor over the lifetime of all views.
  common::io::FileHandle file_;
  /// Remember the admitted coordinator's file identity.
  common::io::FileSnapshot snapshot_;
  /// Own decoded generation metadata and locator tables.
  Manifest manifest_;
  /// Store expected per-member counts derived from locator validation.
  std::vector<std::uint64_t> rows_;
  /// Remember the original symbolic link snapshots in partition order.
  std::vector<common::io::FileSnapshot> links_;
  /// Share parsed class metadata across readers of this coordinator.
  std::shared_ptr<const catalog::ClassCatalog> catalog_;
};

/// Bind one open storage member to its validated index and optional CPU view.
struct Shard final {
  /// Hold the admitted file or raw storage range open.
  BlockTarget file;
  /// Resolve local rows and payloads against the verified metadata.
  ShardIndex index;
  /// Provide a demand-paged file view for explicit CPU and legacy operations.
  common::io::MappedByteRegion mapping;
};

/// Present one split of a shared indexed tensor generation.
class Object final {
public:
  /// Open and validate the generation selected by a local split alias.
  [[nodiscard]] static std::shared_ptr<const Object> open(
      const std::filesystem::path&, common::concurrency::CancellationObservation = {});
  /// Load shards for an existing coordinator and select the requested split path.
  [[nodiscard]] static std::shared_ptr<const Object> index(
      std::shared_ptr<const LiveManifest>, const std::filesystem::path& split,
      common::concurrency::CancellationObservation = {});

  /// Borrow the coordinator owner shared by all views.
  [[nodiscard]] const std::shared_ptr<const LiveManifest>& live() const noexcept {
    return generation_->live;
  }

  /// Borrow the alias identifying this view's partition.
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  /// Read the generation's full partition and member bindings.
  [[nodiscard]] const Manifest& manifest() const noexcept { return live()->manifest(); }

  /// Borrow the class vocabulary used to interpret labels.
  [[nodiscard]] const std::shared_ptr<const catalog::ClassCatalog>& class_catalog() const noexcept {
    return live()->class_catalog();
  }

  /// Access an open member by checked zero-based shard index.
  [[nodiscard]] const Shard& shard(std::uint32_t index) const {
    return generation_->shards.at(index);
  }

  /// Borrow the locator bounds for this view.
  [[nodiscard]] const Membership& membership() const { return manifest().membership(split_); }

  /// Identify the partition selected by the alias.
  [[nodiscard]] Split split() const noexcept { return split_; }

  /// Borrow bytes combining the coordinator checksum and selected split.
  [[nodiscard]] std::span<const std::byte> identity() const noexcept {
    return std::as_bytes(std::span(identity_));
  }

  /// Access the coordinator file identity shared across the generation.
  [[nodiscard]] const common::io::FileSnapshot& snapshot() const noexcept {
    return live()->snapshot();
  }

  /// Select another split without reopening or copying the indexed generation.
  [[nodiscard]] std::shared_ptr<const Object> view(const std::filesystem::path&) const;
  /// Check whether a path still represents the split pinned by this view.
  [[nodiscard]] bool matches(const std::filesystem::path&) const;
  /// Resolve a populated split-local stable ID to fully checked payload ranges.
  [[nodiscard]] Selection select(std::uint64_t stable_id) const;
  /// Project one slot into the compiled dataset image entry representation.
  [[nodiscard]] ImageEntry entry(std::uint32_t slot) const;
  /// Present split geometry and counts in the common compiled file header.
  [[nodiscard]] FileHeader header() const;
  /// Borrow a bounded region of a CPU-mapped member for the generation's lifetime.
  [[nodiscard]] std::span<const std::uint8_t> cpu_bytes(std::uint32_t shard, std::uint64_t offset,
                                                        std::size_t count) const;
  /// Recheck the coordinator, split links and every storage member before reuse.
  void require_unchanged() const;

private:
  /// Build a slot entry relative to the supplied membership range.
  [[nodiscard]] ImageEntry entry(std::uint32_t slot, const Membership&) const;

  /// Share validated metadata and open member lifetimes across partition views.
  struct Generation final {
    /// Open all shards under a single metadata budget and verify row populations.
    Generation(std::shared_ptr<const LiveManifest>, common::concurrency::CancellationObservation);
    /// Retain the admitted coordinator while any member is in use.
    std::shared_ptr<const LiveManifest> live;
    /// Own open storage, indexes and CPU mappings in coordinator order.
    std::vector<Shard> shards;
  };

  /// Bind an existing generation to one checked split alias and compute its identity.
  Object(std::shared_ptr<const Generation>, const std::filesystem::path&, Split);
  /// Keep the caller's selected partition path.
  std::filesystem::path path_;
  /// Retain the generation backing all borrowed tables and byte ranges.
  std::shared_ptr<const Generation> generation_;
  /// Record the partition resolved at construction.
  Split split_{};
  /// Store the encoded generation checksum and split for identity comparisons.
  std::array<std::uint8_t, width<Digest>() + width<Split>()> identity_{};
};
}  // namespace mmltk::backend::data::tensor
