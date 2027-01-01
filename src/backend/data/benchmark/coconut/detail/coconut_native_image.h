#pragma once
#include "coconut/annotations/coconut_annotation_identity.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "coconut_staging.h"
#include "coconut_input.h"
#include "coconut/annotations/coconut_mask_recovery.h"
#include "coconut/inventory/coconut_inventory.h"
#include "coconut_catalog.h"
#include "annotations/benchmark_annotations.h"
#include "annotations/benchmark_labels.h"
#include "detail/benchmark_catalog.h"
#include "compiled/compiled_format.h"
#include "detail/mask_rle_utils.h"
#include "common/types/cancellation_observation.h"
#include "image_decoder.h"
#include "common/system/numa_memory.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace mmltk::backend::data::benchmark_internal {
/// Retains compact immutable segment support for conversion into mutable recovery state without
/// copying its borrowed runs.
struct CoconutNativeSupport {
  /// Locates one segment's pixel evidence in a shared foreground array.
  struct Segment {
    /// Counts pixels assigned to this segment.
    std::uint64_t area;
    /// Encloses its pixel support in source coordinates.
    dataset::RowMajorMaskBounds bounds;
    /// Indexes the first pair in the shared support array.
    std::uint64_t first_run;
    /// Counts consecutive foreground pairs for this segment.
    std::uint64_t runs;
    /// Preserves whether the decoded segment identity was usable.
    bool valid;
  };

  /// Keeps staged headers and run pairs alive together.
  std::shared_ptr<const void> owner;
  /// Borrows one support descriptor per declared segment.
  std::span<const Segment> segments;
  /// Borrows the concatenated immutable foreground intervals.
  std::span<const RLEPair> runs;
};
class CoconutNativeOutput;
/// Borrows the process-lifetime numeric lookup derived from the COCO target mapping.
[[nodiscard]] const CategoryLookup& coconut_categories();

/// Shares annotation and physical provenance across images from the same release, namespace and
/// original generation.
struct CoconutNativeLineage {
  /// Binds images to release inputs and optional original-mask recovery.
  CoconutComponentMetadata component;
  /// Supplies the normalized source and partition metadata used by label readers.
  NormalizedAnnotationMetadata index;
};

/// Summarizes native image normalization or recovery for diagnostics.
struct CoconutNativeObservation {
  /// Identifies the physical image associated with the observation.
  std::uint64_t image_id = 0;
  /// Counts normalized detections emitted for this image.
  std::uint64_t boxes = 0;
  /// Counts foreground run pairs in the image payload.
  std::uint64_t runs = 0;
  /// Counts objects recovered from original annotations.
  std::uint64_t recovered = 0;
  /// Indicates that finalization reused an unchanged native payload.
  bool unchanged = false;
};
MMLTK_REFLECT_FIELDS(CoconutNativeObservation)
class CoconutNativeWorkspace;

/// Retains a single image's normalized labels, inventory and recovery facts independently of the
/// importer.
class CoconutNativeImage final {
public:
  /// Keeps native storage alive alongside its checked single-image read view.
  struct Read {
    /// Shares the native product for the entire read lifetime.
    std::shared_ptr<const CoconutNativeImage> owner;
    /// Exposes the image and admitted payload through the normalized selection interface.
    NormalizedAnnotationReadView view;
  };

  /// Requires nonempty image custody and returns a retained view, admitting payload if necessary.
  [[nodiscard]] static Read read(std::shared_ptr<const CoconutNativeImage>);
  /// Builds a label input that keeps both the native image and its normalized backing alive.
  [[nodiscard]] static BenchmarkLabelInput labels(std::shared_ptr<const CoconutNativeImage>);

  /// Borrows the per-image annotation, physical and recovery dependency identity.
  [[nodiscard]] const std::string& input_identity() const noexcept { return input_identity_; }

  /// Borrows cached single-image admission when present or returns null.
  [[nodiscard]] const NormalizedAnnotationIndex* admission() const noexcept {
    return admitted_ ? &*admitted_ : nullptr;
  }

  /// Borrows provenance shared by the current release and original generation.
  [[nodiscard]] const CoconutNativeLineage& lineage() const noexcept { return *lineage_; }

  /// Borrows the normalized image header for this product.
  [[nodiscard]] const NormalizedImage& image() const noexcept { return image_; }

  /// Borrows the image's consecutive detections from mapped or owned storage.
  [[nodiscard]] std::span<const NormalizedBox> boxes() const noexcept {
    return mapped_boxes_.empty() ? std::span<const NormalizedBox>(boxes_) : mapped_boxes_;
  }

  /// Borrows the image-local foreground pairs used by its detections.
  [[nodiscard]] std::span<const RLEPair> runs() const noexcept {
    return mapped_runs_.empty() ? std::span<const RLEPair>(runs_) : mapped_runs_;
  }

  /// Copies an unstaged payload into immutable mapped storage and reuses already staged or
  /// storage-free empty input.
  [[nodiscard]] static std::shared_ptr<const CoconutNativeImage> stage(
      std::shared_ptr<const CoconutNativeImage>, CoconutStaging&);
  /// Rebinds physical metadata and requires unchanged admitted payload, edition, annotation lineage
  /// and image ID for final lineage replacement.
  [[nodiscard]] static std::shared_ptr<const CoconutNativeImage> bind(
      std::shared_ptr<const CoconutNativeImage>, const CoconutPhysicalImage&,
      std::shared_ptr<const CoconutNativeLineage> = {});

  /// Reports whether staging and normalization evidence permit finalization without repeating
  /// recovery.
  [[nodiscard]] bool can_finalize_unchanged() const noexcept {
    return staged_ && unchanged_payload_;
  }

  /// Creates an empty image preserving physical identity and rejection counts, clamping absent
  /// dimensions to at least one pixel.
  [[nodiscard]] static std::shared_ptr<const CoconutNativeImage> rejected(
      const CoconutRecord&, const CoconutPhysicalImage&,
      std::shared_ptr<const CoconutNativeLineage>);

  /// Reports whether a label survived or the row legitimately requires no instance labels.
  [[nodiscard]] bool required_labels_valid() const noexcept { return required_labels_valid_; }

  /// Borrows counts of examined and discarded segments for this image.
  [[nodiscard]] const AnnotationRejectCounts& rejected() const noexcept { return rejected_; }

  /// Borrows the link between physical identity and source record position.
  [[nodiscard]] const CoconutInventoryImage& inventory() const noexcept { return inventory_; }

  /// Borrows recovered object assignments and unresolved omission evidence.
  [[nodiscard]] const CoconutRecoveryImage& recovery() const noexcept { return recovery_; }

  /// Returns the initial local segment offset used when emitting source ordinals.
  [[nodiscard]] std::uint64_t segment_begin() const noexcept { return segment_begin_; }

private:
  friend class CoconutNativeWorkspace;
  friend class CoconutNativeOutput;

  /// Retains shared lineage while a producer constructs the image payload.
  explicit CoconutNativeImage(std::shared_ptr<const CoconutNativeLineage> lineage)
      : lineage_(std::move(lineage)) {}

  /// Keeps release, source and original-generation metadata alive.
  std::shared_ptr<const CoconutNativeLineage> lineage_;
  /// Identifies the exact inputs used to produce this image's labels.
  std::string input_identity_;
  /// Stores physical identity, dimensions and the local box extent.
  NormalizedImage image_;
  /// Owns detections when output was materialized without a mapping.
  std::vector<NormalizedBox> boxes_;
  /// Owns foreground pairs when output was materialized without a mapping.
  std::vector<RLEPair> runs_;
  /// Retains immutable staged storage for all mapped payload spans.
  std::shared_ptr<const void> backing_;
  /// Borrows detections from the retained staging block.
  std::span<const NormalizedBox> mapped_boxes_;
  /// Borrows foreground pairs from the retained staging block.
  std::span<const RLEPair> mapped_runs_;
  /// Caches checked single-row admission for repeated label reads and gathers.
  std::optional<NormalizedAnnotationIndex> admitted_;
  /// Marks completed staging or a payload requiring no storage.
  bool staged_ = false;
  /// Records explicit normalization evidence of an unchanged payload independently of output
  /// emptiness.
  bool unchanged_payload_ = false;
  /// Records whether the image's required instance labels passed admission.
  bool required_labels_valid_ = true;
  /// Accumulates input and rejection totals used by component assembly.
  AnnotationRejectCounts rejected_;
  /// Links the physical member to its release ID and source row ordinal.
  CoconutInventoryImage inventory_;
  /// Preserves original annotation matches and omissions for later inventory sealing.
  CoconutRecoveryImage recovery_;
  /// Stores the local ordinal base before final source-prefix placement.
  std::uint64_t segment_begin_ = 0;
};

/// Reports a discarded object synchronously with borrowed physical, source and segment facts and
/// the recovery revision.
using CoconutRejectedObject =
    std::function<void(const CoconutPhysicalImage&, const CoconutRecord&, const CoconutSegment&,
                       std::string_view, std::uint32_t)>;

/// Borrows job-owned payload until an exact prepared range is filled successfully and safe for
/// publication.
class CoconutNativeOutput final {
public:
  /// Creates an empty pending output without a product to fill.
  CoconutNativeOutput() = default;
  /// Extends the pending layout with support headers and runs, borrowing source and destination
  /// through fill.
  void retain_support(std::span<const CoconutSegmentSupport>, CoconutNativeSupport&);

  /// Borrows the exact aligned range request for asynchronous preparation.
  [[nodiscard]] CoconutStaging::Request& request() noexcept { return request_; }

  /// Reports the prepared range size in bytes including alignment gaps and rejects an unprepared
  /// request.
  [[nodiscard]] std::size_t staged_bytes() const { return request_.target().size(); }

  /// Counts payload bytes actually copied including retained support but excluding padding.
  [[nodiscard]] std::size_t copied_bytes() const noexcept {
    return boxes_.size_bytes() + runs_.size_bytes() +
           support_.size() * sizeof(CoconutNativeSupport::Segment) +
           support_runs_ * sizeof(RLEPair);
  }

  /// Copies into prepared storage and seals admission before the caller may publish the immutable
  /// product.
  void fill(mmltk::common::concurrency::CancellationObservation = {});

private:
  friend class CoconutNativeWorkspace;
  friend class CoconutNativeImage;
  /// Retains the destination product and computes aligned offsets for the borrowed box and run
  /// arrays.
  CoconutNativeOutput(std::shared_ptr<CoconutNativeImage>, std::span<const NormalizedBox>,
                      std::span<const RLEPair>);
  /// Owns the in-progress result until mapped storage and admission are installed.
  std::shared_ptr<CoconutNativeImage> product_;
  /// Borrows workspace detections until output copying finishes.
  std::span<const NormalizedBox> boxes_;
  /// Borrows workspace foreground pairs until copying finishes.
  std::span<const RLEPair> runs_;
  /// Borrows optional decoded support needed by a deferred recovery attempt.
  std::span<const CoconutSegmentSupport> support_;
  /// Points to the live receiver for the staged support ranges when requested.
  CoconutNativeSupport* support_target_ = nullptr;
  /// Locates normalized mask pairs in bytes from the start of the requested range.
  std::size_t run_offset_ = 0;
  /// Locates the optional support header array in bytes.
  std::size_t support_offset_ = 0;
  /// Locates the optional support run array in bytes.
  std::size_t support_run_offset_ = 0;
  /// Counts foreground pairs across all retained support records.
  std::size_t support_runs_ = 0;
  /// Holds aligned destination custody from physical preparation through mapped publication.
  CoconutStaging::Request request_;
};

/// Owns one task's mutable decoding and normalization state and requires its supplying arena
/// through pending output fill.
class CoconutNativeWorkspace final {
public:
  /// Copies the import bounds and observes cancellation during image processing.
  explicit CoconutNativeWorkspace(const CoconutImportLimits&,
                                  mmltk::common::concurrency::CancellationObservation = {});
  /// Retires recovery, decode and support storage before destruction.
  ~CoconutNativeWorkspace();
  /// Disables copying of image-specific scratch and resource bindings.
  CoconutNativeWorkspace(const CoconutNativeWorkspace&) = delete;
  /// Prevents replacing a workspace by copying another task's state.
  CoconutNativeWorkspace& operator=(const CoconutNativeWorkspace&) = delete;
  /// Keeps allocator addresses stable by prohibiting moves.
  CoconutNativeWorkspace(CoconutNativeWorkspace&&) = delete;
  /// Prevents moving over active decoder or support state.
  CoconutNativeWorkspace& operator=(CoconutNativeWorkspace&&) = delete;
  /// Replaces the shared originals and creates private recovery scratch when a lookup is available.
  void originals(std::shared_ptr<const CoconutRecoveryOriginals>);
  /// Creates private scratch sharing a supplied recovery owner's immutable inputs or disables
  /// recovery for null.
  void recovery(const CoconutMaskRecovery*);

  /// Borrows the optional recovery workspace until replacement or destruction.
  [[nodiscard]] CoconutMaskRecovery* recovery() const noexcept { return recovery_.get(); }

  /// Reports independently retained capacity in bytes, excluding storage charged to the supplying
  /// task arena.
  [[nodiscard]] std::uint64_t retained_bytes() const noexcept;
  /// Estimates support, lookup, output and optional recovery workspace bytes separately from PNG
  /// decode storage.
  [[nodiscard]] std::uint64_t support_workspace_bytes(const CoconutRecord&, std::uint64_t pixels,
                                                      std::uint64_t segments,
                                                      bool recover = true) const;
  /// Computes checked workspace bytes for copying a cached image and rebasing its segment
  /// positions.
  [[nodiscard]] std::uint64_t reuse_workspace_bytes(const CoconutRecord&,
                                                    const NormalizedAnnotationReadView&,
                                                    std::size_t) const;
  /// Requires an 8-bit RGB PNG within configured dimensions, byte, pixel and segment limits and
  /// checks declared geometry.
  [[nodiscard]] dataset::MaskDimensions admit_png(const CoconutRecord&,
                                                  std::span<const std::uint8_t>) const;
  /// Computes required decoder bytes from the PNG header and rejects unreadable input.
  [[nodiscard]] std::size_t decoder_workspace_bytes(std::span<const std::uint8_t>) const;
  /// Decodes RGB24 segment IDs into pixel support for the same record and admitted dimensions used
  /// by finalization.
  void decode(const CoconutRecord&, std::span<const std::uint8_t>, dataset::MaskDimensions,
              std::span<std::byte> supplied = {});
  /// Borrows the requested support prefix and rejects an absent or undersized workspace.
  [[nodiscard]] std::span<const CoconutSegmentSupport> support(std::size_t) const;

  /// Returns the first nonzero undeclared segment ID observed in the decoded pixels or zero if
  /// none.
  [[nodiscard]] std::uint32_t unlisted_segment() const noexcept { return unlisted_segment_; }

  /// Restores mutable headers with retained borrowed runs, requiring matching segment count, valid
  /// custody and positive dimensions.
  void borrow_support(const CoconutRecord&, const CoconutNativeSupport&, dataset::MaskDimensions,
                      std::uint32_t unlisted_segment = 0);
  /// Requires the active record, geometry and namespace, then normalizes thing masks and records
  /// omissions, deferring publication until any pending output is filled.
  [[nodiscard]] std::shared_ptr<const CoconutNativeImage> finish(
      const CoconutRecord&, const CoconutPhysicalImage&, dataset::MaskDimensions,
      std::shared_ptr<const CoconutNativeLineage>, const CoconutRejectedObject&,
      CoconutNativeOutput* = nullptr);
  /// Rebuilds cached labels and recovery ordinals against the reparsed row, rejecting mismatched
  /// physical identity or duplicate and undeclared segment IDs.
  [[nodiscard]] std::shared_ptr<const CoconutNativeImage> reuse(
      const CoconutRecord&, const CoconutPhysicalImage&, const NormalizedAnnotationReadView&,
      std::size_t, const CoconutInventoryImage&, const CoconutRecoveryImage*,
      std::shared_ptr<const CoconutNativeLineage>, std::string_view dependency,
      bool required_labels_valid, CoconutNativeOutput* = nullptr);
  /// Retires prior scratch and uses nonempty supplied memory exclusively for support and recovery,
  /// reverting to ordinary allocation for an empty span.
  void prepare_support(std::span<std::byte>);
  /// Destroys objects using the supplied arena before its owner can release that memory.
  void release_supplied() noexcept;
  /// Releases all decoder, support and recovery scratch and forgets the active image.
  void retire() noexcept;

private:
  /// Maps a nonzero panoptic segment ID to a position in the current source row.
  struct SegmentEntry {
    /// Uses zero to mark an empty lookup slot.
    std::uint32_t id = 0;
    /// Locates the matching segment and support record.
    std::size_t index = 0;
  };

  /// Starts one image product with shared lineage and an empty working payload.
  [[nodiscard]] std::shared_ptr<CoconutNativeImage> begin_product(
      const CoconutRecord&, std::shared_ptr<const CoconutNativeLineage>);
  /// Copies completed payload into the product or lends workspace spans to a pending staging
  /// request.
  void materialize(const std::shared_ptr<CoconutNativeImage>&, CoconutNativeOutput*);
  /// Finds the matching or first empty slot by linear probing in the prepared power-of-two table.
  SegmentEntry& segment_entry(std::uint32_t);
  /// Reads PNG headers and decodes pixels for this task.
  mutable ImageDecoder decoder_;
  /// Owns reusable NUMA decode memory when no caller buffer is supplied.
  std::unique_ptr<common::system::NumaMemory> decode_memory_;
  /// Bounds encoded length, geometry and segment counts for each image.
  CoconutImportLimits limits_;
  /// Observes cancellation during decoding, recovery and normalization.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Retains the selected shared COCO lookup for recovery.
  std::shared_ptr<const CoconutRecoveryOriginals> originals_;
  /// Owns task-local mutable recovery buffers when enabled.
  std::unique_ptr<CoconutMaskRecovery> recovery_;
  /// Borrows the exact source record until finalization or retirement.
  const CoconutRecord* active_record_ = nullptr;
  /// Requires finalization to use the pixel dimensions of the decoded or borrowed support.
  dataset::MaskDimensions active_dimensions_{};
  /// Totals retained owned segment run capacity in bytes without charging borrowed originals.
  std::uint64_t run_bytes_ = 0;
  /// Remembers the first undeclared nonzero RGB ID for object diagnostics.
  std::uint32_t unlisted_segment_ = 0;

  /// Groups all task-local typed buffers under one allocator.
  struct Scratch {
    /// Provides the open-addressed lookup from RGB IDs to source positions.
    std::pmr::vector<SegmentEntry> segments;
    /// Retains mutable per-segment area, bounds and foreground runs.
    std::pmr::vector<CoconutSegmentSupport> support;
    /// Accumulates normalized detections before output materialization.
    std::pmr::vector<NormalizedBox> boxes;
    /// Accumulates image-local mask intervals before output materialization.
    std::pmr::vector<RLEPair> runs;

    /// Uses one memory resource for every scratch vector.
    explicit Scratch(std::pmr::memory_resource* resource)
        : segments(resource), support(resource), boxes(resource), runs(resource) {}
  };

  /// Owns a monotonic allocator over borrowed task bytes with no upstream allocation fallback.
  std::unique_ptr<std::pmr::monotonic_buffer_resource> supplied_;
  /// Retains lazily allocated typed storage until the workspace is retired.
  std::optional<Scratch> scratch_;
  /// Creates or borrows scratch using supplied memory when available.
  Scratch& scratch();
  /// Ensures enough support slots for the source segment count using the current allocator.
  void supports(std::size_t);
};
}  // namespace mmltk::backend::data::benchmark_internal
