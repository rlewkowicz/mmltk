#pragma once  // backend.data private implementation boundary
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "storage/file_work_queue.h"
#include <functional>
#include <array>
#include <type_traits>
#include <nlohmann/json.hpp>
#include "frameworks/reflection/reflected_field_policy.h"
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <memory>
#include <span>
#include <ranges>
#include <utility>
#include <string>
#include <stdexcept>
#include <string_view>
#include <vector>
#include "common/types/cancellation_observation.h"
#include "compile_resources.h"
#include "detail/benchmark_catalog.h"
#include "benchmark_dataset_compiler.h"
#include "compiled/compiled_format.h"

namespace mmltk::backend::data::benchmark_internal {
/// Provides optional charged scheduling for parsing and index assembly.
using detail::CompileExecution;
/// Carries the caller's resource grant through dependent annotation work.
using mmltk::backend::data::detail::CompileAllowance;

/// Signals rejection of the annotation document independently of local execution failures.
class AnnotationDocumentRejected final : public std::runtime_error {
public:
  /// Preserves the source validation diagnostic for the repair owner.
  using std::runtime_error::runtime_error;
};

/// Selects the version-three packed records and six persisted counter slots.
inline constexpr std::uint32_t kNormalizedAnnotationIndexVersion = 3U;

/// Stores a 64-byte detection with normalized corners, source provenance and optional foreground
/// runs.
struct __attribute__((packed)) NormalizedBox {
  /// Expresses the finite left edge as a fraction of image width.
  float x1 = 0.0F;
  /// Expresses the finite top edge as a fraction of image height.
  float y1 = 0.0F;
  /// Gives the right edge as a fraction of image width and must exceed the left edge.
  float x2 = 0.0F;
  /// Gives the bottom edge as a fraction of image height and must exceed the top edge.
  float y2 = 0.0F;
  /// Locates the first foreground pair by index in the backing run array.
  std::uint64_t mask_rle_offset = 0U;
  /// Counts mask pairs and must be zero when the mask flag is absent.
  std::uint32_t mask_rle_pairs = 0U;
  /// Selects a zero-based target in the COCO 80-class vocabulary.
  std::uint8_t class_id = 0U;
  /// Records source metadata presence and classification flags, including the required category
  /// bit.
  std::uint8_t flags = 0U;
  /// Keeps both padding bytes zero for record admission.
  std::uint8_t reserved[2]{};
  /// Stores nonnegative square pixels or a fractional Open Images area pending JPEG dimensions.
  double original_area = 0.0;
  /// Preserves the original record ID when flagged and must otherwise be zero.
  std::uint64_t annotation_id = 0U;
  /// Retains the source category number or encoded Open Images identifier.
  std::uint64_t source_category_id = 0U;
  /// Preserves source ordering across parallel parsing and subsequent merges.
  std::uint64_t source_ordinal = 0U;
};

static_assert(sizeof(NormalizedBox) == 64U);

/// Identifies a source image and its contiguous box extent in a 32-byte record.
struct __attribute__((packed)) NormalizedImage {
  /// Orders persisted rows strictly by source image identifier.
  std::uint64_t source_image_id = 0U;
  /// Indexes the first box in the full backing array.
  std::uint64_t first_box = 0U;
  /// Counts consecutive boxes belonging to this image, possibly zero.
  std::uint32_t box_count = 0U;
  /// Gives horizontal pixels, allowing zero for unresolved Open Images dimensions.
  std::uint32_t width = 0U;
  /// Gives vertical pixels, allowing zero for unresolved Open Images dimensions.
  std::uint32_t height = 0U;
  /// Identifies the source partition used to locate image bytes.
  std::uint16_t source_shard = 0U;
  /// Must remain zero when constructing or reading an image header.
  std::uint16_t reserved = 0U;
};

static_assert(sizeof(NormalizedImage) == 32U);

/// Tracks parser outcomes in the six-field order persisted by index version three.
struct AnnotationRejectCounts {
  /// Counts records examined before mapping and geometry checks.
  std::uint64_t raw_records = 0U;
  /// Counts records whose source categories have no target.
  std::uint64_t unmapped_categories = 0U;
  /// Counts records that reference missing image metadata.
  std::uint64_t unknown_images = 0U;
  /// Counts rejected records with invalid fields or unusable representations.
  std::uint64_t malformed_records = 0U;
  /// Counts boxes with nonpositive width or height.
  std::uint64_t degenerate_boxes = 0U;
  /// Counts boxes classified as duplicates by the producer.
  std::uint64_t duplicate_boxes = 0U;
  /// Adds corresponding counters with checked arithmetic and reports overflow using the supplied
  /// context.
  void accumulate(const AnnotationRejectCounts& source, const char* overflow);
};
MMLTK_REFLECT_FIELDS(AnnotationRejectCounts)
// The version-3 normalized index persists declaration order as six uint64 slots.
static_assert([] consteval {
  constexpr const auto& fields =
      mmltk::frameworks::reflection::field_declarations<AnnotationRejectCounts>();
  constexpr std::array<std::string_view, 6> names{"raw_records",      "unmapped_categories",
                                                  "unknown_images",   "malformed_records",
                                                  "degenerate_boxes", "duplicate_boxes"};
  static_assert(fields.size() == names.size());
  mmltk::frameworks::reflection::visit_materialized_members<AnnotationRejectCounts>(
      []<class Declaration>(const auto&) {
        static_assert(std::is_same_v<typename Declaration::member_type, std::uint64_t>);
      });
  for (std::size_t index = 0; index < names.size(); ++index) {
    if (fields[index].member_name != names[index])
      return false;
  }
  return true;
}());
/// Projects the counters into a JSON object keyed by their declared names.
[[nodiscard]] nlohmann::json reject_json(const AnnotationRejectCounts& rejected);

/// Defines the serialized completion fields that bind a normalized index to its inputs.
struct NormalizedAnnotationCompletionFacts {
  /// Identifies the benchmark cache schema required to reuse the proof.
  std::uint32_t schema_version = 0;
  /// Identifies the packed record format required to reuse the index.
  std::uint32_t index_version = 0;
  /// Must be true before a reader accepts the published product.
  bool complete = false;
  /// Names the expected dataset in the cache vocabulary.
  std::string source;
  /// Identifies the source partition used to build the product.
  std::string split;
  /// Invalidates products built against a different category mapping.
  std::string mapping_revision;
  /// Binds the proof to the source annotation digest in hexadecimal.
  std::string annotation_sha256;
  /// Reports the published binary file length in bytes.
  std::uint64_t size = 0;
  /// Records the published artifact identity for downstream reuse.
  std::string identity;
  /// Names the integrity method used by the publisher.
  std::string integrity_mode;
  /// Reports image rows in the complete persisted index.
  std::uint64_t images = 0;
  /// Reports foreground run pairs in the complete persisted index.
  std::uint64_t mask_rle_pairs = 0;
  /// Reports boxes in the complete persisted index.
  std::uint64_t boxes = 0;
};
MMLTK_REFLECT_FIELDS(NormalizedAnnotationCompletionFacts)

/// Combines completion facts with the local cost of retaining their sidecar.
struct NormalizedAnnotationCompletion : NormalizedAnnotationCompletionFacts {
  /// Counts bytes read or written for the proof itself and stays outside its serialized fields.
  std::uint64_t proof_bytes = 0;
};

/// Carries source provenance and parsing outcomes across builders, sealed indexes and selections.
struct NormalizedAnnotationMetadata {
  /// Determines which dataset's admission rules apply.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
  /// Names the partition and must occupy one through 47 bytes for publication.
  std::string split;
  /// Identifies the original annotation input by hexadecimal SHA-256 digest.
  std::string annotation_sha256;
  /// Retains the parser's counters for the source product.
  AnnotationRejectCounts rejected;
  /// Shares identity of the full persisted product even for a selection and is absent for
  /// unpersisted membership.
  std::shared_ptr<const NormalizedAnnotationCompletion> completion;
};

/// Owns mutable contiguous records until their storage is sealed for reading.
struct NormalizedAnnotationBuilder : NormalizedAnnotationMetadata {
  /// Owns image headers whose offsets address the builder's boxes.
  std::vector<NormalizedImage> images;
  /// Owns detections grouped into contiguous image slices.
  std::vector<NormalizedBox> boxes;
  /// Owns the foreground pairs addressed by box offsets.
  std::vector<RLEPair> mask_rle_pairs;
};
class NormalizedAnnotationBacking;

/// Exposes immutable record spans and shared lifetime for their underlying storage.
struct NormalizedAnnotationIndex : NormalizedAnnotationMetadata {
  /// Borrows the complete image table from the retained backing.
  std::span<const NormalizedImage> images;
  /// Borrows the complete box array indexed by image headers.
  std::span<const NormalizedBox> boxes;
  /// Borrows the complete mask array indexed by boxes.
  std::span<const RLEPair> mask_rle_pairs;
  /// Keeps the mapping or sealed builder alive for this index and all derived views.
  std::shared_ptr<NormalizedAnnotationBacking> backing;
};

/// Selects images without changing full-source offsets or the identity of the immutable product.
class NormalizedAnnotationReadView final : public NormalizedAnnotationMetadata {
public:
  /// Summarizes selected payload sizes without copying labels.
  struct Counts {
    /// Counts boxes reachable from the selected images.
    std::size_t boxes = 0;
    /// Counts run pairs reachable from the selected boxes.
    std::size_t runs = 0;
  };

  /// Creates an empty view without a source selection.
  NormalizedAnnotationReadView() = default;
  /// Retains the supplied index and initially exposes all its rows.
  explicit NormalizedAnnotationReadView(NormalizedAnnotationIndex);

  /// Borrows the complete source index even when the view selects a subset.
  [[nodiscard]] const NormalizedAnnotationIndex& storage() const noexcept { return storage_; }

  /// Returns the number of images visible through this view.
  [[nodiscard]] std::size_t image_count() const noexcept {
    return positions_ ? positions_->size() : storage_.images.size();
  }

  /// Returns the box total for the visible images.
  [[nodiscard]] std::size_t box_count() const noexcept { return counts_.boxes; }

  /// Returns the mask pair total for the visible images.
  [[nodiscard]] std::size_t run_count() const noexcept { return counts_.runs; }

  /// Reports whether positions are translated through a subset table.
  [[nodiscard]] bool selected() const noexcept { return static_cast<bool>(positions_); }

  /// Translates a view-relative row to its backing position, throwing on an invalid index.
  [[nodiscard]] std::size_t source_position(std::size_t position) const {
    if (position >= image_count())
      throw std::out_of_range("normalized image position is invalid");
    return positions_ ? (*positions_)[position] : position;
  }

  /// Borrows a visible image header by checked view-relative position.
  [[nodiscard]] const NormalizedImage& image(std::size_t position) const {
    return storage_.images[source_position(position)];
  }

  /// Returns a lazy range of image references that requires this view to remain alive.
  [[nodiscard]] auto images() const {
    return std::views::iota(std::size_t{0}, image_count()) |
           std::views::transform(
               [this](std::size_t position) -> const NormalizedImage& { return image(position); });
  }

  /// Requires strictly increasing view positions and uses supplied sampler totals or computes them
  /// from endpoints without reading run data.
  [[nodiscard]] NormalizedAnnotationReadView select_images(
      std::vector<std::size_t>, std::optional<Counts> = std::nullopt,
      mmltk::common::concurrency::CancellationObservation = {}) const;

private:
  /// Retains all source records and their original cache identity.
  NormalizedAnnotationIndex storage_;
  /// Shares the ordered backing positions or stays null for the complete index.
  std::shared_ptr<const std::vector<std::size_t>> positions_;
  /// Caches payload totals for the visible selection.
  Counts counts_;
};

/// Summarizes gather volume, validation cost and worst-case task sizes for tracing.
struct NormalizedGatherObservation {
  /// Counts complete image headers produced.
  std::uint64_t images = 0;
  /// Counts boxes transferred to the destination.
  std::uint64_t boxes = 0;
  /// Counts foreground pairs transferred to the destination.
  std::uint64_t runs = 0;
  /// Counts pairs checked during copying because prior admission could not be reused.
  std::uint64_t validated_runs = 0;
  /// Totals bytes in copied boxes and runs, excluding image headers.
  std::uint64_t copied_bytes = 0;
  /// Counts bounded gather tasks performed.
  std::uint64_t tasks = 0;
  /// Reports the largest number of image portions in a task.
  std::uint64_t max_images = 0;
  /// Reports the largest number of boxes assigned to a task.
  std::uint64_t max_boxes = 0;
  /// Reports the largest number of mask pairs assigned to a task.
  std::uint64_t max_runs = 0;
};
MMLTK_REFLECT_FIELDS(NormalizedGatherObservation)

/// Admits records during construction so sealing can reuse that validation without rescanning
/// masks.
class NormalizedAnnotationAssembler final {
public:
  /// Defers destination preparation until gather determines exact capacities from the input slices.
  explicit NormalizedAnnotationAssembler(NormalizedAnnotationMetadata,
                                         mmltk::common::concurrency::CancellationObservation,
                                         const std::filesystem::path& staging_directory,
                                         detail::StorageReservationPool* = nullptr);
  /// Reserves record capacities for incremental assembly, using fixed mapped storage when a staging
  /// directory is supplied.
  explicit NormalizedAnnotationAssembler(NormalizedAnnotationMetadata, std::size_t images,
                                         std::size_t boxes, std::size_t runs,
                                         mmltk::common::concurrency::CancellationObservation = {},
                                         const std::filesystem::path& staging_directory = {},
                                         detail::StorageReservationPool* = nullptr);
  /// Prevents duplication of the mutable assembly and its staging ownership.
  NormalizedAnnotationAssembler(const NormalizedAnnotationAssembler&) = delete;
  /// Prevents overwriting an assembly with another owner's state.
  NormalizedAnnotationAssembler& operator=(const NormalizedAnnotationAssembler&) = delete;

  /// Describes one image and its source ranges for disjoint destination assembly.
  struct Slice {
    /// Copies the header whose box count must match the supplied range.
    NormalizedImage image;
    /// Borrows this image's boxes until gather returns.
    std::span<const NormalizedBox> boxes;
    /// Borrows the array addressed by the original mask offsets until gather returns.
    std::span<const RLEPair> runs;
    /// Adds a checked offset to each box's source ordinal.
    std::uint64_t ordinal_base = 0;
    /// Marks copied boxes when their source ordering information is incomplete.
    bool incomplete_ordinals = false;
    /// Creates a slice with no payload or retained admission.
    Slice() = default;

    /// Borrows the supplied ranges for validation during gather and copies the image header.
    Slice(NormalizedImage value, std::span<const NormalizedBox> objects,
          std::span<const RLEPair> masks, std::uint64_t base = 0, bool incomplete = false)
        : image(value),
          boxes(objects),
          runs(masks),
          ordinal_base(base),
          incomplete_ordinals(incomplete) {}

    /// Checks an image position and retains its admitted backing for the lifetime of the slice.
    [[nodiscard]] static Slice admitted(const NormalizedAnnotationIndex&, std::size_t image,
                                        std::uint64_t base = 0, bool incomplete = false);

  private:
    friend class NormalizedAnnotationAssembler;
    /// Tests whether the source kind, header and exact ranges still match prior admission.
    [[nodiscard]] bool proven(BenchmarkDatasetSource) const noexcept;
    /// Keeps admitted source storage alive across gather tasks.
    std::shared_ptr<NormalizedAnnotationBacking> backing_;
    /// Identifies the retained header used to verify an unchanged slice.
    std::size_t position_ = 0;
  };

  /// Requires an empty assembler outside worker lanes and copies at most 64 images, 256 boxes and
  /// 65,536 pairs per task, leaving failed gathers unsealable.
  void gather(std::span<const Slice>, CompileExecution* = nullptr, detail::FileWorkQueue* = nullptr,
              const CompileAllowance& = {}, const BenchmarkTraceSink& = {});
  /// Starts a strictly increasing image row and resets its box extent to the current output
  /// position.
  void begin_image(NormalizedImage);
  /// Validates and appends a detection and its ordered runs to the current image, rejecting absent
  /// rows or exhausted mapped capacity.
  void append_box(NormalizedBox, std::span<const RLEPair>);
  /// Seals initialized records once and permits direct publication only for exact-capacity mapped
  /// output.
  [[nodiscard]] NormalizedAnnotationIndex finish(const BenchmarkTraceSink& = {});

private:
  /// Reserves memory or maps storage sized for the three record arrays.
  void prepare(std::size_t images, std::size_t boxes, std::size_t runs);
  /// Borrows the populated image prefix and rejects unprepared, sealed, incomplete or cancelled
  /// work.
  [[nodiscard]] std::span<NormalizedImage> writable_images();
  /// Accumulates provenance and any records assembled in memory.
  NormalizedAnnotationBuilder builder_;
  struct Mapped;
  /// Shares staged storage until custody transfers to the immutable backing.
  std::shared_ptr<Mapped> mapped_;
  /// Observes cancellation throughout preparation, copying and sealing.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Selects file-backed assembly when nonempty.
  std::filesystem::path staging_directory_;
  /// Borrows the parent reservation pool for staging allocations.
  detail::StorageReservationPool* storage_ = nullptr;
  /// Indicates that the destination is ready for record writes.
  bool prepared_ = false;
  /// Prevents further mutation after ownership passes to the sealed index.
  bool finished_ = false;
  /// Blocks sealing from the start of gather planning until every copy succeeds.
  bool incomplete_gather_ = false;
};

/// Copies one header, requires shared custody of nonempty immutable ranges and validates their
/// payload before returning.
[[nodiscard]] NormalizedAnnotationIndex seal_normalized_annotation_image(
    BenchmarkDatasetSource, NormalizedImage, std::span<const NormalizedBox>,
    std::span<const RLEPair>, std::shared_ptr<const void>,
    mmltk::common::concurrency::CancellationObservation = {});
/// Rebinds a single image's identity or shard with unchanged geometry and extents, revalidating
/// payload when the dataset changes.
[[nodiscard]] NormalizedAnnotationIndex rebind_normalized_annotation_image(
    const NormalizedAnnotationIndex&, BenchmarkDatasetSource, NormalizedImage);
/// Takes builder storage and validates all records before returning the immutable index.
[[nodiscard]] NormalizedAnnotationIndex seal_normalized_annotations(
    NormalizedAnnotationBuilder&&, mmltk::common::concurrency::CancellationObservation = {});
/// Transfers builder storage into shared immutable ranges without validating their contents.
[[nodiscard]] NormalizedAnnotationIndex seal_normalized_annotation_metadata(
    NormalizedAnnotationBuilder&&);
/// Checks backing identity and completes any outstanding record validation once per shared backing.
void admit_normalized_annotations(const NormalizedAnnotationIndex&,
                                  mmltk::common::concurrency::CancellationObservation = {});
/// Checks the image position and requires full admission unless incremental loading already proved
/// that row.
void admit_normalized_annotation_image(const NormalizedAnnotationIndex&, std::size_t);
/// Receives a borrowed index and row position during validation, with only image metadata checked
/// in metadata-only mode.
using NormalizedAnnotationRowReady =
    std::function<void(const NormalizedAnnotationIndex&, std::size_t)>;
/// Copies one complete image into a distinct builder, rebasing offsets without requiring sorted
/// source IDs or replacing destination metadata.
void append_normalized_image_slice(
    NormalizedAnnotationBuilder& destination, const NormalizedAnnotationIndex& source,
    std::size_t image_position,
    mmltk::common::concurrency::CancellationObservation cancellation = {});
/// Retains caller order, skipping mask reads for identity and preserving capacity for increasing
/// subsets whose interrupted compaction must be discarded.
void retain_normalized_image_slices(
    NormalizedAnnotationBuilder& index, std::span<const std::size_t> order,
    mmltk::common::concurrency::CancellationObservation cancellation = {});

/// Specifies source expectations and optional scheduling for normalized annotation parsing.
struct AnnotationParseOptions {
  /// Selects the input dataset and its image metadata rules.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
  /// Names the partition recorded with the parsed result.
  std::string split;
  /// Requires this many COCO-style images before filtering, with zero disabling the count check.
  std::uint32_t expected_image_count = 0U;
  /// Requests local parsing concurrency, using hardware concurrency for nonpositive values.
  int num_workers = 1;
  /// Retains empty COCO-style images after category filtering when enabled.
  bool keep_images_without_mapped_boxes = false;
  /// Allows the caller to interrupt input traversal and result assembly.
  mmltk::common::concurrency::CancellationObservation cancel_requested = {};
  /// Receives optional indexing diagnostics and rejection totals.
  BenchmarkTraceSink trace{};
  /// Borrows the scheduler for charged parsing and workspace reuse.
  CompileExecution* execution = nullptr;
  /// Covers the single live input mapping under the existing index transaction.
  CompileAllowance input_allowance{};
};

/// Checks image and category metadata, then returns images in ID order and admitted boxes and masks
/// in source order within each image.
[[nodiscard]] NormalizedAnnotationIndex parse_coco_style_annotations(
    const std::filesystem::path& json_path, std::string annotation_sha256,
    std::span<const NumericCategoryMapping> mappings, const AnnotationParseOptions& options);
/// Checks class names and groups mapped CSV detections by ordered hexadecimal image ID, rejecting
/// empty or out-of-order results.
[[nodiscard]] NormalizedAnnotationIndex parse_open_images_annotations(
    const std::filesystem::path& boxes_csv_path, const std::filesystem::path& classes_csv_path,
    std::string annotation_sha256, std::span<const StringCategoryMapping> mappings,
    const AnnotationParseOptions& options);

/// Retains the completion document and its measured extent from one read.
struct NormalizedAnnotationProof {
  /// Owns the parsed sidecar including any extension fields.
  nlohmann::json document;
  /// Records the actual sidecar length in bytes for storage accounting.
  std::uint64_t bytes = 0;
};

/// Appends the completion JSON suffix to a binary index path.
[[nodiscard]] std::filesystem::path normalized_manifest_path(const std::filesystem::path& path);
/// Reads a regular completion sidecar with its byte count or returns empty if absent.
[[nodiscard]] std::optional<NormalizedAnnotationProof> read_normalized_annotation_proof(
    const std::filesystem::path& path);
/// Maps a matching index, returning a miss on corruption even after prior row callbacks and
/// propagating cancellation, mapping and callback failures.
[[nodiscard]] std::optional<NormalizedAnnotationIndex> load_normalized_annotation_index(
    const std::filesystem::path& path, BenchmarkDatasetSource expected_source,
    std::string_view expected_split, std::string_view expected_annotation_sha256,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const BenchmarkTraceSink& trace = {}, const NormalizedAnnotationProof* completion = nullptr,
    bool metadata_only = false, const NormalizedAnnotationRowReady& ready = {});
/// Validates identity and payload, publishes the binary before its proof and returns the shared
/// completion facts.
std::shared_ptr<const NormalizedAnnotationCompletion> store_normalized_annotation_index(
    const std::filesystem::path& path, const NormalizedAnnotationIndex& index,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const BenchmarkTraceSink& trace = {}, detail::StorageReservationPool* storage = nullptr,
    const nlohmann::json& extension = {});
/// Removes the completion proof before deleting the binary it authorizes.
void remove_normalized_annotation_index(const std::filesystem::path& path);
/// Copies source image identifiers in the order exposed by the view.
[[nodiscard]] std::vector<std::uint64_t> image_ids(const NormalizedAnnotationReadView&);
}  // namespace mmltk::backend::data::benchmark_internal
