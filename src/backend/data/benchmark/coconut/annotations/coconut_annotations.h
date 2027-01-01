#pragma once  // backend.data private implementation boundary
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "compile_resources.h"
#include "coconut_annotation_identity.h"
#include "annotations/benchmark_annotations.h"
#include "coconut/detail/coconut_catalog.h"
#include "coconut/inventory/coconut_physical.h"
#include "coconut/inventory/coconut_inventory.h"
#include "compiled/compiled_format.h"
#include "common/types/cancellation_observation.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <cstddef>
#include <ranges>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <utility>
#include <memory>

namespace mmltk::backend::data::benchmark_internal {
/// Passes reserved capacity through component assembly and publication.
using mmltk::backend::data::detail::CompileAllowance;
class BenchmarkCompilePipeline;
class BenchmarkLabelInput;
class CoconutMaskRecovery;
class CoconutRecoveryOriginals;

/// Extends a normalized completion proof with COCONut inventory and provenance facts.
struct CoconutCompletionFacts {
  /// Identifies the release whose rows the cache contains.
  CoconutEdition edition = CoconutEdition::Base;
  /// Identifies the physical image namespace admitted by this cache.
  CoconutImageNamespace source = CoconutImageNamespace::CocoTrain;
  /// Binds the product to annotation, physical and recovery dependencies.
  std::string input_identity;
  /// Records the normalization revision used to interpret source labels.
  std::string normalization;
  /// Binds the normalized index to the checksummed inventory.
  std::string inventory_identity;
  /// Counts physical rows expected to match the normalized images.
  std::uint64_t inventory_count = 0;
  /// Records the recovery revision when original masks were used.
  std::optional<std::uint32_t> recovery_policy;
  /// Identifies the original COCO annotations supplying recovery evidence.
  std::optional<std::string> original_annotation_identity;
  /// Counts inventory rows with recovery evidence including rows without recovered objects.
  std::optional<std::uint64_t> recovery_images;
  /// Lists images lacking valid required labels when that evidence is available.
  std::optional<std::vector<std::uint64_t>> rejected_images;
  /// Records the original image row extent when supplied.
  std::optional<std::uint64_t> source_rows;
  /// Records the original segment extent when supplied.
  std::optional<std::uint64_t> source_segments;
  /// Indicates whether the source extents support complete ordinal rebasing.
  std::optional<bool> source_extent_complete;
  /// Identifies images whose source positions cannot be fully reconstructed.
  std::optional<std::vector<std::uint64_t>> incomplete_ordinal_images;
};
MMLTK_REFLECT_FIELDS(CoconutCompletionFacts)
struct CoconutOriginalInput;
class CoconutComponentBacking;
struct CoconutComponentPart;
class CoconutInventorySeal;
/// Receives each rejected inventory row and reason after retirement of its exact label claims.
using CoconutImageRejection =
    std::function<void(const CoconutInventoryImage&, std::string_view reason)>;

/// Shares a release component's immutable records and exposes checked selections or membership-only
/// views.
class CoconutComponent final {
public:
  /// Returns the release edition that supplied this component.
  [[nodiscard]] CoconutEdition edition() const noexcept;
  /// Returns the physical namespace in which its image IDs are valid.
  [[nodiscard]] CoconutImageNamespace source() const noexcept;
  /// Borrows the dependency identity for the full underlying component.
  [[nodiscard]] const std::string& input_identity() const noexcept;
  /// Borrows the label dependency for a checked view-relative image position.
  [[nodiscard]] const std::string& image_input_identity(std::size_t) const;
  /// Retains admitted labels for one visible row and rejects membership or metadata-only input.
  [[nodiscard]] BenchmarkLabelInput labels(std::size_t) const;

  /// Identifies the original annotation generation bound to this view.
  [[nodiscard]] std::uint64_t original_generation() const noexcept { return original_generation_; }

  /// Reports whether the visible image escaped required-label rejection.
  [[nodiscard]] bool required_labels_valid(std::size_t) const;
  /// Returns the accumulated per-image segment offset or zero when no offsets were recorded.
  [[nodiscard]] std::uint64_t compiled_ordinal_base(std::size_t) const;
  /// Reports whether the visible image has complete source ordering information.
  [[nodiscard]] bool source_ordinals_complete(std::size_t) const;
  /// Reports whether original row and segment counts can be used as authoritative extents.
  [[nodiscard]] bool source_extent_complete() const;
  /// Returns original row and segment counts whose completeness is reported separately.
  [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> source_extent() const;
  /// Binds a cached COCO label view to a matching terminal original snapshot with a nonzero
  /// generation.
  [[nodiscard]] CoconutComponent with_original(const CoconutOriginalInput&) const;
  /// Compares stored identity with annotation, recovery and current or recorded physical
  /// dependencies.
  [[nodiscard]] bool matches_inputs(std::string_view, const CoconutPhysicalMembership&,
                                    const CoconutMaskRecovery*, bool current_physical = true) const;
  /// Checks whether current physical dependency identities still match those recorded.
  [[nodiscard]] bool matches_physical(const CoconutPhysicalMembership&) const;
  /// Returns the recovery revision or zero for membership views and unrecovered components.
  [[nodiscard]] std::uint32_t recovery_policy() const noexcept;
  /// Borrows the contributing original annotation digest, empty for membership views.
  [[nodiscard]] std::string_view original_annotation_identity() const noexcept;

  /// Borrows the normalized read view including any selected positions.
  [[nodiscard]] const NormalizedAnnotationReadView& index() const noexcept { return index_; }

  /// Borrows the physical inventory row for a checked selection position.
  [[nodiscard]] const CoconutInventoryImage& inventory_image(std::size_t) const;
  /// Borrows recovery evidence for a visible row and throws when the view has no recovery claims.
  [[nodiscard]] const CoconutRecoveryImage& recovery_image(std::size_t) const;

  /// Returns a lazy range borrowing this component's visible inventory.
  [[nodiscard]] auto inventory() const {
    return std::views::iota(std::size_t{0}, index_.image_count()) |
           std::views::transform([this](std::size_t i) -> const CoconutInventoryImage& {
             return inventory_image(i);
           });
  }

  /// Returns a lazy range borrowing this component's visible recovery rows or an empty range when
  /// disabled.
  [[nodiscard]] auto recovery() const {
    return std::views::iota(std::size_t{0}, recovery_policy() ? index_.image_count() : 0) |
           std::views::transform(
               [this](std::size_t i) -> const CoconutRecoveryImage& { return recovery_image(i); });
  }

  /// Shares completion of the full persisted backing even after selection.
  [[nodiscard]] std::shared_ptr<const NormalizedAnnotationCompletion> completion() const;
  /// Returns a shared view hiding label access and recovery claims.
  [[nodiscard]] CoconutComponent membership() const;
  /// Selects increasing view positions and seals their inventory including recovery evidence
  /// without replacing the full source completion.
  [[nodiscard]] CoconutComponent select_images(
      std::vector<std::size_t>, mmltk::common::concurrency::CancellationObservation = {}) const;

private:
  friend class CoconutComponentBacking;
  friend void admit_coconut_component(const CoconutComponent&,
                                      mmltk::common::concurrency::CancellationObservation);
  friend std::uint64_t coconut_component_storage_bytes(const CoconutComponent&);
  friend void store_coconut_component(const std::filesystem::path&, const CoconutComponent&,
                                      mmltk::common::concurrency::CancellationObservation,
                                      detail::StorageReservationPool*, const BenchmarkTraceSink&);
  friend std::vector<CoconutComponent> merge_coconut_components(
      std::span<const CoconutComponentPart>, std::string_view, const CoconutPhysicalMembership&,
      const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
      detail::StorageReservationPool*, BenchmarkCompilePipeline*, const CoconutImageRejection&,
      const BenchmarkTraceSink&);
  /// Combines shared backing with an index view, inventory seal and membership access mode.
  CoconutComponent(std::shared_ptr<const CoconutComponentBacking>, NormalizedAnnotationReadView,
                   std::shared_ptr<CoconutInventorySeal>, bool);
  /// Retains normalized records and lineage independently of other views.
  std::shared_ptr<const CoconutComponentBacking> backing_;
  /// Maps visible positions to the underlying normalized storage.
  NormalizedAnnotationReadView index_;
  /// Retains the inventory identity for this particular selection.
  std::shared_ptr<CoconutInventorySeal> seal_;
  /// Suppresses label borrowing and recovery claims for membership consumers.
  bool membership_ = false;
  /// Tracks the original generation associated with this view's labels.
  std::uint64_t original_generation_ = 0;
};

/// Groups components and ordinal placement facts for a single source part.
struct CoconutComponentPart {
  /// Retains the source views through merge planning, gathering and sealing.
  std::vector<CoconutComponent> components;
  /// Adds preceding source row counts when placement is known.
  std::optional<std::uint64_t> row_base = 0;
  /// Adds preceding source segment counts when placement is known.
  std::optional<std::uint64_t> segment_base = 0;
  /// Supplies authoritative parser totals when an immutable cache lacks optional extent metadata.
  std::optional<std::pair<std::uint64_t, std::uint64_t>> source_extent{};
};

/// Joins parts by namespace, resolves duplicate physical IDs and rebases available ordinals,
/// rejecting changed original generations.
[[nodiscard]] std::vector<CoconutComponent> merge_coconut_components(
    std::span<const CoconutComponentPart>, std::string_view, const CoconutPhysicalMembership&,
    const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation = {},
    detail::StorageReservationPool* = nullptr, BenchmarkCompilePipeline* = nullptr,
    const CoconutImageRejection& = {}, const BenchmarkTraceSink& = {});

/// Collects mutable records and evidence for standalone checked construction.
struct CoconutComponentBuilder : CoconutComponentMetadata {
  /// Holds the part's initial segment ordinal as caller metadata.
  std::uint64_t source_segment_begin = 0;
  /// Owns normalized records pending validation against the inventory.
  NormalizedAnnotationBuilder index;
  /// Supplies one recovery row per image when recovery is enabled.
  std::vector<CoconutRecoveryImage> recovery;
  /// Supplies physical rows in normalized image order.
  std::vector<CoconutInventoryImage> inventory;
  /// Consumes the builder and checks every inventory, label and recovery extent before sealing
  /// without a caller-supplied proof.
  [[nodiscard]] CoconutComponent finish(mmltk::common::concurrency::CancellationObservation = {},
                                        const std::filesystem::path& directory = {},
                                        detail::StorageReservationPool* = nullptr) &&;
};

/// Signals that a merge encountered incompatible original annotation generations.
class CoconutOriginalChanged final : public std::runtime_error {
public:
  /// Captures the affected physical namespace for targeted retry.
  explicit CoconutOriginalChanged(CoconutImageNamespace source)
      : std::runtime_error("COCONut original annotation generation changed"), source_(source) {}

  /// Returns the namespace whose original annotations changed.
  [[nodiscard]] CoconutImageNamespace source() const noexcept { return source_; }

private:
  /// Retains the namespace associated with the generation mismatch.
  CoconutImageNamespace source_;
};

/// Describes one snapshot of original COCO data available to recovery.
struct CoconutOriginalInput {
  /// Retains immutable COCO lookups when originals are available.
  std::shared_ptr<const CoconutRecoveryOriginals> originals;
  /// Distinguishes a settled result, including absence, from pending acquisition.
  bool terminal = false;
  /// Identifies the snapshot so withdrawn originals cannot authorize later work.
  std::uint64_t generation = 0;
};

/// Borrows the inputs for one candidate row until component assembly completes.
struct CoconutComponentImage {
  /// Points to the row's release and dependency metadata.
  const CoconutComponentMetadata* component;
  /// Points to the normalized input provenance for this row.
  const NormalizedAnnotationMetadata* metadata;
  /// Borrows the authoritative image header used for gather admission.
  const NormalizedImage* image;
  /// Borrows the image's consecutive normalized detections.
  std::span<const NormalizedBox> boxes;
  /// Borrows the original array containing their mask extents.
  std::span<const RLEPair> runs;
  /// Borrows the matching physical row and its source position.
  const CoconutInventoryImage* inventory;
  /// Borrows original-mask claims when the component uses recovery.
  const CoconutRecoveryImage* recovery;
  /// Offsets local box ordinals during output assembly.
  std::uint64_t segment_base;
  /// Supplies an existing label dependency for reuse or exact claim retirement.
  const std::string* dependency = nullptr;
  /// Marks whether the image satisfies its required label checks.
  bool required_labels_valid = true;
  /// Marks whether source ordinals can be placed without gaps.
  bool ordinals_complete = true;
  /// Allows prior mask validation to be reused only for exactly matching sealed ranges.
  const NormalizedAnnotationIndex* admission = nullptr;
};

/// Budgets bytes for layout, gather state and one recovery join plus one descriptor reused across
/// sequential file operations.
[[nodiscard]] detail::CompileResources coconut_component_assembly_resources(
    std::uint64_t images, std::uint64_t recovery_join_boxes = 0);
/// Settles physical identities in place and assembles an admitted component or returns empty when
/// no rows survive.
[[nodiscard]] std::optional<CoconutComponent> assemble_coconut_component(
    CoconutComponentMetadata, std::vector<CoconutComponentImage>&, AnnotationRejectCounts,
    bool metadata_only, std::uint64_t source_rows, std::optional<std::uint64_t> source_segments,
    std::span<const std::size_t> source_ordinals, std::span<const CoconutComponent> reusable,
    const CoconutPhysicalMembership&, const CoconutMaskRecovery*, const std::filesystem::path&,
    common::concurrency::CancellationObservation, detail::StorageReservationPool*,
    BenchmarkCompilePipeline*, const CompileAllowance&, bool local_rejection,
    const CoconutImageRejection&, const BenchmarkTraceSink& = {});
/// Computes cache identity from annotations, namespace, optional recovery and current or recorded
/// physical dependencies.
[[nodiscard]] std::string coconut_component_input_identity(
    std::string_view base, CoconutImageNamespace, const CoconutMaskRecovery*,
    const CoconutPhysicalMembership* = nullptr, CoconutEdition = CoconutEdition::Base,
    const CoconutPhysicalDependencies& = {}, bool current = true);
/// Removes only extra-large rows covered by large in the same namespace and returns the removal
/// count, preserving base rows.
[[nodiscard]] std::uint64_t reconcile_coconut_extensions(
    std::vector<CoconutComponent>& components,
    mmltk::common::concurrency::CancellationObservation cancellation = {});
/// Checks full normalized backing and recovery joins once, rejecting metadata-only storage.
void admit_coconut_component(const CoconutComponent&,
                             mmltk::common::concurrency::CancellationObservation = {});
/// Totals completed binary, proof and full inventory bytes with overflow checks and rejects
/// unpersisted input.
[[nodiscard]] std::uint64_t coconut_component_storage_bytes(const CoconutComponent&);
/// Publishes a label-bearing index and inventory, preserving equivalent full cache files and the
/// backing identity of selected views.
void store_coconut_component(const std::filesystem::path& index_path,
                             const CoconutComponent& component,
                             mmltk::common::concurrency::CancellationObservation cancellation = {},
                             detail::StorageReservationPool* storage = nullptr,
                             const BenchmarkTraceSink& trace = {});

/// Pairs provisional row delivery with withdrawal while final inventory and recovery proofs are
/// pending.
struct CoconutCacheAdmission {
  /// Receives a provisional component and a checked row before final inventory and recovery
  /// validation, with later rows still unavailable.
  std::function<void(const CoconutComponent&, std::size_t)> ready;
  /// Withdraws the exposed prefix, including a row whose callback threw, if component admission
  /// fails.
  std::function<void(const CoconutComponent&, std::size_t)> withdrawn;
};

/// Checks index and inventory proofs, withdrawing provisional rows on a cache miss and propagating
/// callback, cancellation and local I/O failures.
[[nodiscard]] std::optional<CoconutComponent> load_coconut_component(
    const std::filesystem::path& index_path, CoconutEdition edition, CoconutImageNamespace source,
    std::string_view input_identity,
    mmltk::common::concurrency::CancellationObservation cancellation = {},
    bool metadata_only = false, const CoconutPhysicalMembership* = nullptr,
    const CoconutMaskRecovery* = nullptr, bool allow_changed_physical = false,
    const CoconutCacheAdmission& = {});
}  // namespace mmltk::backend::data::benchmark_internal
