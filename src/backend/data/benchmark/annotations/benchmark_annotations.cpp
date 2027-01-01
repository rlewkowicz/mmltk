#include "benchmark_annotations.h"
#include "detail/benchmark_catalog.h"
#include "storage/file_work_queue.h"
#include "compile_resources.h"
#include "acquisition/detail/benchmark_cache.h"
#include "common/types/ordered_run.h"
#include "pipeline/detail/benchmark_trace.h"
#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "acquisition/detail/benchmark_staging.h"
#include "acquisition/detail/benchmark_storage.h"
#include "pch_json.h"
#include "pch_std.h"
#include "benchmark_dataset_compiler.h"
#include "common/io/file_digest.h"
#include "compiled/compiled_format.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"

namespace mmltk::backend::data::benchmark_internal {
/// Schedules gather tasks and exposes their completion records.
using detail::CompileExecution;
/// Carries reserved capacity from the caller into index assembly.
using mmltk::backend::data::detail::CompileAllowance;
/// Selects the gather queue for planning and disjoint copy work.
using mmltk::backend::data::detail::CompileTaskKind;
/// Owns descriptors while opening and mapping index data.
using mmltk::common::io::FileHandle;
/// Persists directory changes after retiring obsolete proofs.
using mmltk::common::io::sync_parent_directory;
/// Checks representability before narrowing offsets and record counts.
using mmltk::common::math::checked_cast;

void AnnotationRejectCounts::accumulate(const AnnotationRejectCounts& source,
                                        const char* overflow) {
  mmltk::frameworks::reflection::visit_materialized_members<AnnotationRejectCounts>(
      [&]<class Field>(const auto&) {
        auto& total = this->*Field::pointer;
        total = mmltk::common::math::checked_add(total, source.*Field::pointer, overflow);
      });
}

nlohmann::json reject_json(const AnnotationRejectCounts& rejected) {
  nlohmann::json result = nlohmann::json::object();
  mmltk::frameworks::reflection::visit_materialized_members<AnnotationRejectCounts>(
      [&]<class Declaration>(const auto& field) {
        result[field.member_name] = rejected.*Declaration::pointer;
      });
  return result;
}

/// Retains immutable record storage and shares admission state across views.
class NormalizedAnnotationBacking final {
public:
  /// Takes shared custody of the storage underlying the record spans.
  explicit NormalizedAnnotationBacking(std::shared_ptr<const void> custody) noexcept
      : storage(std::move(custody)) {}

  /// Binds admission to the dataset whose box rules were checked.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
  /// Keeps mapped bytes or a sealed builder alive for all borrowers.
  std::shared_ptr<const void> storage;
  /// Identifies the exact immutable image range this backing admits.
  std::span<const NormalizedImage> images;
  /// Identifies the complete box range addressed by image offsets.
  std::span<const NormalizedBox> boxes;
  /// Identifies the complete mask payload addressed by box offsets.
  std::span<const RLEPair> runs;
  /// Shares successful image metadata validation among readers.
  std::once_flag image_admission;
  /// Shares successful payload validation among readers.
  std::once_flag full_admission;
  /// Publishes the length of the fully checked prefix for incremental readers.
  std::atomic<std::size_t> admitted_rows{0};
  /// Allows direct publication when an exact-size mapped assembly already matches the disk layout.
  std::shared_ptr<BenchmarkMappedArtifact> staged;
  /// Serializes publication of shared staging storage.
  std::mutex publication_mutex;
  /// Owns the copied header when payload custody comes from a single image.
  NormalizedImage single_image{};
};

namespace {
/// Identifies the normalized benchmark binary format before reading records.
constexpr std::uint64_t kNormalizedIndexMagic = 0x4D4D4C544B4E4931ULL;

/// Defines the packed 256-byte prefix for a version-three normalized index.
struct __attribute__((packed)) NormalizedIndexHeader {
  /// Distinguishes this binary format from unrelated cache files.
  std::uint64_t magic = kNormalizedIndexMagic;
  /// Selects the persisted layout and rejection counter order.
  std::uint32_t version = kNormalizedAnnotationIndexVersion;
  /// Encodes the dataset whose record rules apply.
  std::uint8_t source = 0U;
  /// Requires zero padding before the image count.
  std::uint8_t reserved0[3]{};
  /// Records the nonzero number of image rows on disk.
  std::uint32_t image_count = 0U;
  /// Counts all contiguous box records in the file.
  std::uint64_t box_count = 0U;
  /// Counts all foreground run pairs in the payload.
  std::uint64_t mask_rle_pair_count = 0U;
  /// Locates the image array in bytes from file start.
  std::uint64_t image_offset = 0U;
  /// Locates the box array in bytes from file start.
  std::uint64_t box_offset = 0U;
  /// Locates the run array in bytes from file start.
  std::uint64_t mask_rle_offset = 0U;
  /// Requires the physical file length to equal the computed byte extent.
  std::uint64_t total_file_size = 0U;
  /// Binds the index to the 32-byte source annotation digest.
  std::array<std::uint8_t, 32> annotation_sha256{};
  /// Stores the partition identifier in a fixed 48-byte field.
  std::array<char, 48> split{};
  /// Identifies the label mapping used when materializing the records.
  std::array<char, 48> mapping_revision{};
  /// Persists six unsigned counters in declaration order.
  std::array<std::uint64_t, 6> rejected{};
  /// Requires all trailing header padding to be zero.
  std::array<std::uint8_t, 12> reserved{};
};

static_assert(kNormalizedAnnotationIndexVersion == 3U);
static_assert(sizeof(NormalizedIndexHeader) == 256U);

/// Shares version-three byte extents across mapped construction, validation and publication.
struct NormalizedIndexLayout {
  /// Gives the first image byte after the header.
  std::uint64_t image_offset;
  /// Gives the first box byte after image storage.
  std::uint64_t box_offset;
  /// Gives the first mask byte after box storage.
  std::uint64_t mask_rle_offset;
  /// Gives the full byte requirement including all run pairs.
  std::uint64_t total_file_size;
};

/// Computes checked array boundaries and leaves overflow classification to the cache or capacity
/// owner.
[[nodiscard]] NormalizedIndexLayout normalized_index_layout(std::uint64_t images,
                                                            std::uint64_t boxes,
                                                            std::uint64_t runs) {
  const auto block_end = [](std::uint64_t begin, std::uint64_t count, std::uint64_t record_size,
                            const char* context) {
    return common::math::checked_add(
        begin, common::math::checked_multiply(count, record_size, context), context);
  };
  NormalizedIndexLayout layout{};
  layout.image_offset = sizeof(NormalizedIndexHeader);
  layout.box_offset = block_end(layout.image_offset, images, sizeof(NormalizedImage),
                                "normalized image block size overflow");
  layout.mask_rle_offset = block_end(layout.box_offset, boxes, sizeof(NormalizedBox),
                                     "normalized box block size overflow");
  layout.total_file_size = block_end(layout.mask_rle_offset, runs, sizeof(RLEPair),
                                     "normalized mask block size overflow");
  return layout;
}

/// Captures the reflected counter declarations in persisted order.
using RejectFields = std::remove_cvref_t<
    decltype(mmltk::frameworks::reflection::field_declarations<AnnotationRejectCounts>())>;

/// Restores named rejection counters from the six header slots.
[[nodiscard]] AnnotationRejectCounts decode_rejected(
    const std::array<std::uint64_t, 6>& rejected) noexcept {
  AnnotationRejectCounts result;
  RejectFields::Visit([&]<class Declaration, std::size_t Index>() {
    result.*Declaration::pointer = rejected[Index];
  });
  return result;
}

/// Projects rejection counters into the fixed six-slot header array.
[[nodiscard]] std::array<std::uint64_t, 6> encode_rejected(
    const AnnotationRejectCounts& rejected) noexcept {
  std::array<std::uint64_t, 6> result{};
  RejectFields::Visit([&]<class Declaration, std::size_t Index>() {
    result[Index] = rejected.*Declaration::pointer;
  });
  return result;
}

/// Rejects inconsistent headers and treats overflow in persisted counts as corrupt layout data.
void validate_index_layout(const NormalizedIndexHeader& header, const std::size_t file_size) {
  const auto layout = [&] {
    try {
      return normalized_index_layout(header.image_count, header.box_count,
                                     header.mask_rle_pair_count);
    } catch (const std::overflow_error& error) {
      // Only arithmetic read from the persisted header is a cache miss. Capacity,
      // mapping I/O and callback failures still propagate from the loading owner.
      throw std::runtime_error(error.what());
    }
  }();
  if (header.magic != kNormalizedIndexMagic ||
      header.version != kNormalizedAnnotationIndexVersion ||
      header.source > static_cast<std::uint8_t>(BenchmarkDatasetSource::kOpenImagesV7) ||
      header.image_count == 0U || header.image_offset != layout.image_offset ||
      header.box_offset != layout.box_offset || header.mask_rle_offset != layout.mask_rle_offset ||
      header.total_file_size != layout.total_file_size || header.total_file_size != file_size ||
      !std::ranges::all_of(header.reserved0,
                           [](const std::uint8_t value) { return value == 0U; }) ||
      !std::ranges::all_of(header.reserved, [](const std::uint8_t value) { return value == 0U; })) {
    throw std::runtime_error("normalized benchmark annotation index header is invalid");
  }
}

/// Requires positive finite extents, valid class and flag combinations, nonnegative finite area and
/// source-valid category metadata.
void validate_box_value(const NormalizedBox& box, BenchmarkDatasetSource source) {
  if (box.class_id >= coco80_class_names().size() || !std::isfinite(box.x1) ||
      !std::isfinite(box.y1) || !std::isfinite(box.x2) || !std::isfinite(box.y2) ||
      box.x2 <= box.x1 || box.y2 <= box.y1 || !std::isfinite(box.original_area) ||
      box.original_area < 0.0 || (box.flags & ~kAnnotationFlags) != 0U ||
      (box.flags & kAnnotationCategory) == 0U ||
      ((box.flags & kAnnotationMask) == 0U && box.mask_rle_pairs != 0U) ||
      ((box.flags & kAnnotationId) == 0U && box.annotation_id != 0U) ||
      ((box.flags & kAnnotationCategory) == 0U && box.source_category_id != 0U) ||
      !std::ranges::all_of(box.reserved, [](std::uint8_t value) { return value == 0; }))
    throw std::runtime_error("normalized benchmark box record is invalid");
  if (source == BenchmarkDatasetSource::kOpenImagesV7 &&
      !valid_open_images_category(box.source_category_id))
    throw std::runtime_error("invalid normalized Open Images source category");
}

/// Checks run order and image bounds and returns the exclusive end pixel.
std::uint64_t validate_run_value(RLEPair pair, std::uint64_t pixels, std::uint64_t previous_end) {
  const auto end = common::types::ordered_run_end(pair.start, pair.length, previous_end, pixels);
  if (!end)
    throw std::runtime_error("normalized benchmark mask record is invalid");
  return *end;
}

/// Checks contiguous image extents and optionally all boxes and runs, reporting each accepted row
/// to the callback.
template <class Index>
void validate_normalized_records(
    const Index& index, mmltk::common::concurrency::CancellationObservation cancel_requested,
    bool metadata_only = false, bool images_admitted = false,
    const std::function<void(std::size_t)>& ready = {}) {
  std::uint64_t expected_first = 0U;
  std::uint64_t expected_mask_offset = 0U;
  std::uint64_t previous_id = 0U;
  bool first = true;
  for (std::size_t image_index = 0U; image_index < index.images.size(); ++image_index) {
    if (ready || (image_index & 4095U) == 0U) {
      throw_if_benchmark_cancelled(cancel_requested);
    }
    const NormalizedImage& image = index.images[image_index];
    if (!images_admitted &&
        ((!first && image.source_image_id <= previous_id) || image.first_box != expected_first ||
         image.first_box > index.boxes.size() ||
         image.box_count > index.boxes.size() - image.first_box ||
         (index.source != BenchmarkDatasetSource::kOpenImagesV7 &&
          (image.width == 0U || image.height == 0U)) ||
         image.reserved != 0U)) {
      throw std::runtime_error(
          "normalized benchmark image record is invalid at index " + std::to_string(image_index) +
          " (source_image_id=" + std::to_string(image.source_image_id) + ", previous_id=" +
          std::to_string(previous_id) + ", first_box=" + std::to_string(image.first_box) +
          ", expected_first_box=" + std::to_string(expected_first) + ", box_count=" +
          std::to_string(image.box_count) + ", width=" + std::to_string(image.width) +
          ", height=" + std::to_string(image.height) + ")");
    }
    first = false;
    previous_id = image.source_image_id;
    expected_first += image.box_count;
    if (metadata_only) {
      if (ready)
        ready(image_index);
      continue;
    }
    for (std::uint64_t box_index = image.first_box; box_index < image.first_box + image.box_count;
         ++box_index) {
      const NormalizedBox& box =
          index.boxes[checked_cast<std::size_t>(box_index, "box index overflow")];
      validate_box_value(box, index.source);
      if (box.mask_rle_offset != expected_mask_offset ||
          expected_mask_offset > index.mask_rle_pairs.size() ||
          box.mask_rle_pairs > index.mask_rle_pairs.size() - expected_mask_offset)
        throw std::runtime_error("normalized benchmark box record is invalid");
      const std::uint64_t mask_pixels = static_cast<std::uint64_t>(image.width) * image.height;
      std::uint64_t previous_end = 0U;
      for (std::uint64_t pair_index = box.mask_rle_offset;
           pair_index < box.mask_rle_offset + box.mask_rle_pairs; ++pair_index) {
        const RLEPair pair = index.mask_rle_pairs[checked_cast<std::size_t>(
            pair_index, "normalized mask offset overflow")];
        previous_end = validate_run_value(pair, mask_pixels, previous_end);
      }
      expected_mask_offset += box.mask_rle_pairs;
    }
    if (ready)
      ready(image_index);
  }
  throw_if_benchmark_cancelled(cancel_requested);
  if (!images_admitted && expected_first != index.boxes.size()) {
    throw std::runtime_error("normalized benchmark box records are not fully referenced");
  }
  if (!metadata_only && expected_mask_offset != index.mask_rle_pairs.size()) {
    throw std::runtime_error("normalized benchmark mask records are not fully referenced");
  }
}

/// Borrows a bounds-checked box slice without requiring globally sorted source IDs.
template <class Index>
std::span<const NormalizedBox> image_boxes(const Index& index, std::size_t position) {
  if (position >= index.images.size())
    throw std::out_of_range("normalized image position is invalid");
  const auto& image = index.images[position];
  if (image.first_box > index.boxes.size() ||
      image.box_count > index.boxes.size() - image.first_box)
    throw std::runtime_error("normalized image slice box range is invalid");
  return std::span(index.boxes).subspan(static_cast<std::size_t>(image.first_box), image.box_count);
}

/// Checks mask extents and accumulates a representable number of pairs without reading their
/// contents.
template <class Index>
std::size_t slice_run_count(const Index& index, std::span<const NormalizedBox> boxes,
                            mmltk::common::concurrency::CancellationObservation cancellation) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < boxes.size(); ++i) {
    if ((i & 1023U) == 0)
      throw_if_benchmark_cancelled(cancellation);
    const auto& box = boxes[i];
    if (box.mask_rle_offset > index.mask_rle_pairs.size() ||
        box.mask_rle_pairs > index.mask_rle_pairs.size() - box.mask_rle_offset)
      throw std::runtime_error("normalized image slice mask range is invalid");
    if (box.mask_rle_pairs > std::numeric_limits<std::size_t>::max() / sizeof(RLEPair) - count)
      throw std::overflow_error("normalized image slice mask count overflow");
    count += box.mask_rle_pairs;
  }
  return count;
}

/// Rebases a complete image for append or forward compaction, preserving each box before
/// overlapping run moves.
template <class Index>
void transfer_image_slice(NormalizedAnnotationBuilder& destination, const Index& source,
                          std::size_t position, std::size_t image_destination,
                          std::size_t box_destination, std::size_t& run_destination,
                          mmltk::common::concurrency::CancellationObservation cancellation) {
  auto image = source.images[position];
  const auto first = image.first_box;
  image.first_box = box_destination;
  for (std::size_t i = 0; i < image.box_count; ++i) {
    if ((i & 1023U) == 0)
      throw_if_benchmark_cancelled(cancellation);
    auto box = source.boxes[first + i];
    for (std::size_t offset = 0; offset < box.mask_rle_pairs;) {
      throw_if_benchmark_cancelled(cancellation);
      const auto count = std::min<std::size_t>(65536, box.mask_rle_pairs - offset);
      const auto* input = source.mask_rle_pairs.data() + box.mask_rle_offset + offset;
      if (static_cast<const void*>(&destination) != static_cast<const void*>(&source)) {
        destination.mask_rle_pairs.insert(destination.mask_rle_pairs.end(), input, input + count);
      } else {
        auto* target = destination.mask_rle_pairs.data() + run_destination + offset;
        if (target != input)
          std::memmove(target, input, count * sizeof(RLEPair));
      }
      offset += count;
    }
    box.mask_rle_offset = run_destination;
    run_destination += box.mask_rle_pairs;
    if (static_cast<const void*>(&destination) != static_cast<const void*>(&source))
      destination.boxes.push_back(box);
    else
      destination.boxes[box_destination + i] = box;
  }
  if (static_cast<const void*>(&destination) != static_cast<const void*>(&source))
    destination.images.push_back(image);
  else
    destination.images[image_destination] = image;
}

/// Attaches shared custody and records the source and exact spans for later admission checks.
void bind_normalized_backing(NormalizedAnnotationIndex& index,
                             std::shared_ptr<NormalizedAnnotationBacking> backing) noexcept {
  backing->source = index.source;
  backing->images = index.images;
  backing->boxes = index.boxes;
  backing->runs = index.mask_rle_pairs;
  index.backing = std::move(backing);
}

/// Copies one header into shared storage while retaining the supplied payload owner.
void bind_normalized_image(NormalizedAnnotationIndex& index, const NormalizedImage& image,
                           std::shared_ptr<const void> custody) {
  auto backing = std::make_shared<NormalizedAnnotationBacking>(std::move(custody));
  backing->single_image = image;
  index.images = {&backing->single_image, 1};
  bind_normalized_backing(index, std::move(backing));
}
}  // namespace

NormalizedAnnotationIndex seal_normalized_annotation_metadata(
    NormalizedAnnotationBuilder&& builder) {
  auto storage = std::make_shared<const NormalizedAnnotationBuilder>(std::move(builder));
  auto owner = std::make_shared<NormalizedAnnotationBacking>(storage);
  NormalizedAnnotationIndex result{
    *storage, storage->images, storage->boxes, storage->mask_rle_pairs, {}};
  bind_normalized_backing(result, std::move(owner));
  return result;
}

/// Tracks writable staging capacity separately from the populated record prefixes.
struct NormalizedAnnotationAssembler::Mapped {
  /// Owns the mapped staging file and its storage reservation.
  BenchmarkMappedArtifact artifact;
  /// Exposes writable image capacity inside the mapping.
  std::span<NormalizedImage> images;
  /// Exposes writable box capacity inside the mapping.
  std::span<NormalizedBox> boxes;
  /// Exposes writable run capacity inside the mapping.
  std::span<RLEPair> runs;
  /// Counts initialized image headers eligible for sealing.
  std::size_t image_count = 0;
  /// Counts initialized boxes eligible for sealing.
  std::size_t box_count = 0;
  /// Counts initialized mask pairs eligible for sealing.
  std::size_t run_count = 0;

  /// Creates reserved mapping storage at the requested path and byte extent.
  Mapped(detail::StorageReservationPool& storage, const std::filesystem::path& path,
         std::size_t bytes)
      : artifact(storage, path, bytes, "normalized annotation assembly") {}
};

NormalizedAnnotationAssembler::NormalizedAnnotationAssembler(
    NormalizedAnnotationMetadata metadata,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const std::filesystem::path& staging_directory, detail::StorageReservationPool* storage)
    : cancellation_(cancellation), staging_directory_(staging_directory), storage_(storage) {
  throw_if_benchmark_cancelled(cancellation_);
  static_cast<NormalizedAnnotationMetadata&>(builder_) = std::move(metadata);
}

NormalizedAnnotationAssembler::NormalizedAnnotationAssembler(
    NormalizedAnnotationMetadata metadata, std::size_t images, std::size_t boxes, std::size_t runs,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const std::filesystem::path& staging_directory, detail::StorageReservationPool* storage)
    : NormalizedAnnotationAssembler(std::move(metadata), cancellation, staging_directory, storage) {
  prepare(images, boxes, runs);
}

void NormalizedAnnotationAssembler::prepare(std::size_t images, std::size_t boxes,
                                            std::size_t runs) {
  throw_if_benchmark_cancelled(cancellation_);
  if (!staging_directory_.empty()) {
    const auto layout = normalized_index_layout(images, boxes, runs);
    const auto bytes =
        checked_cast<std::size_t>(layout.total_file_size, "normalized staging overflow");
    std::filesystem::create_directories(staging_directory_);
    detail::StorageReservationPool reservations(staging_directory_, {}, storage_);
    auto owner =
        std::make_shared<Mapped>(reservations, staging_directory_ / ".normalized-assembly", bytes);
    auto* data = static_cast<std::byte*>(owner->artifact.map_writable());
    if (bytes) {
      owner->images = {reinterpret_cast<NormalizedImage*>(data + layout.image_offset), images};
      owner->boxes = {reinterpret_cast<NormalizedBox*>(data + layout.box_offset), boxes};
      owner->runs = {reinterpret_cast<RLEPair*>(data + layout.mask_rle_offset), runs};
    }
    mapped_ = std::move(owner);
  } else {
    builder_.images.reserve(images);
    builder_.boxes.reserve(boxes);
    builder_.mask_rle_pairs.reserve(runs);
  }
  prepared_ = true;
}

namespace {
/// Rejects nonincreasing image IDs, nonzero reserved bits or missing dimensions outside Open
/// Images.
void validate_assembled_image(const NormalizedImage& image, BenchmarkDatasetSource source,
                              std::optional<std::uint64_t> previous) {
  if ((previous && image.source_image_id <= *previous) || image.reserved ||
      (source != BenchmarkDatasetSource::kOpenImagesV7 && (!image.width || !image.height)))
    throw std::runtime_error("normalized benchmark image record is invalid");
}

/// Checks the run count fits its field before applying source-specific box rules.
void validate_assembled_box(NormalizedBox& box, std::size_t runs, BenchmarkDatasetSource source) {
  box.mask_rle_pairs = checked_cast<std::uint32_t>(runs, "normalized mask run count overflow");
  validate_box_value(box, source);
}
}  // namespace

void NormalizedAnnotationAssembler::gather(std::span<const Slice> slices,
                                           CompileExecution* execution,
                                           detail::FileWorkQueue* files,
                                           const CompileAllowance& allowance,
                                           const BenchmarkTraceSink& trace) {
  if (finished_ || incomplete_gather_ || (mapped_ ? mapped_->image_count : builder_.images.size()))
    throw std::logic_error("normalized gather requires an empty assembler");
  if (execution && execution->on_lane())
    throw std::logic_error("normalized gather requires a controller outside CPU work");
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.annotations.gather_started", {"images", slices.size()});
  // Every planning/preparation/copy failure leaves the assembler unsealable.
  incomplete_gather_ = true;

  /// Tracks progress through one disjoint image destination across bounded gather tasks.
  struct Cursor {
    /// Locates this image's first destination box.
    std::size_t first_box;
    /// Locates this image's first destination run.
    std::size_t first_run;
    /// Selects the next source box or a partially copied box.
    std::size_t box = 0;
    /// Counts pairs already copied from the current box.
    std::size_t run = 0;
    /// Counts all pairs written for this image.
    std::size_t output_run = 0;
    /// Preserves the exclusive preceding run end across task boundaries for the current mask.
    std::uint64_t previous = 0;
    /// Marks the image header written after every box has been copied.
    bool complete = false;
    /// Allows reuse of an unchanged source slice's prior mask validation.
    bool admitted = false;
  };

  std::vector<Cursor> cursors;
  std::size_t boxes = 0, runs = 0;
  auto producer = execution ? execution->open_class(detail::CompileWorkClass::Gather)
                            : CompileExecution::Producer{};
  const auto plan = [&](std::size_t) {
    throw_if_benchmark_cancelled(cancellation_);
    cursors.reserve(slices.size());
    std::optional<std::uint64_t> previous;
    for (const auto& slice : slices) {
      throw_if_benchmark_cancelled(cancellation_);
      validate_assembled_image(slice.image, builder_.source, previous);
      previous = slice.image.source_image_id;
      if (slice.image.box_count != slice.boxes.size())
        throw std::runtime_error("normalized gather box extent mismatch");
      cursors.push_back(
          {.first_box = boxes, .first_run = runs, .admitted = slice.proven(builder_.source)});
      boxes =
          common::math::checked_add(boxes, slice.boxes.size(), "normalized gather box overflow");
      for (const auto& box : slice.boxes) {
        if (box.mask_rle_offset > slice.runs.size() ||
            box.mask_rle_pairs > slice.runs.size() - box.mask_rle_offset)
          throw std::runtime_error("normalized gather run extent mismatch");
        runs = common::math::checked_add(runs, std::size_t{box.mask_rle_pairs},
                                         "normalized gather run overflow");
      }
    }
    if (mapped_) {
      if (slices.size() != mapped_->images.size() || boxes != mapped_->boxes.size() ||
          runs != mapped_->runs.size())
        throw std::runtime_error("normalized gather planned extent mismatch");
    } else if (staging_directory_.empty()) {
      builder_.images.resize(slices.size());
      builder_.boxes.resize(boxes);
      builder_.mask_rle_pairs.resize(runs);
      prepared_ = true;
    }
  };
  if (execution)
    execution->run(CompileTaskKind::Gather, {}, plan, allowance);
  else
    plan(0);
  if (!prepared_) {
    const auto prepare_destination = [&, allowance] {
      prepare(slices.size(), boxes, runs);
    };
    if (files)
      files->submit({.work = prepare_destination}).wait();
    else
      prepare_destination();
  }
  auto images = mapped_ ? mapped_->images : std::span(builder_.images);
  auto output_boxes = mapped_ ? mapped_->boxes : std::span(builder_.boxes);
  auto output_runs = mapped_ ? mapped_->runs : std::span(builder_.mask_rle_pairs);
  constexpr std::size_t image_quantum = 64, box_quantum = 256, run_quantum = 65536;

  /// Limits the portion of one image processed in a gather task.
  struct Chunk {
    /// Selects the input slice and corresponding destination cursor.
    std::size_t image = 0;
    /// Bounds the number of source boxes touched by this portion.
    std::size_t boxes = 0;
    /// Bounds the mask pairs copied before a continuation is needed.
    std::size_t runs = 0;
  };

  /// Groups independent image portions for one bounded gather submission.
  struct Batch {
    /// Holds up to 64 portions whose cursors remain exclusive until completion.
    std::array<Chunk, image_quantum> chunks;
    /// Counts occupied image slots in the submission.
    std::size_t count = 0;
    /// Totals box work against the 256-box task limit.
    std::size_t boxes = 0;
    /// Totals mask work against the 65536-pair task limit.
    std::size_t runs = 0;
  };

  const auto chunk = [&](const Chunk& work) {
    throw_if_benchmark_cancelled(cancellation_);
    auto& cursor = cursors[work.image];
    const auto& slice = slices[work.image];
    std::size_t copied = 0;
    for (std::size_t touched = 0; touched < work.boxes; ++touched) {
      throw_if_benchmark_cancelled(cancellation_);
      auto box = slice.boxes[cursor.box];
      const auto input = slice.runs.subspan(box.mask_rle_offset, box.mask_rle_pairs);
      if (!cursor.run) {
        box.source_ordinal = common::math::checked_add(box.source_ordinal, slice.ordinal_base,
                                                       "normalized gather source ordinal overflow");
        if (slice.incomplete_ordinals)
          box.flags |= kAnnotationOrdinalIncomplete;
        box.mask_rle_offset = cursor.first_run + cursor.output_run;
        validate_assembled_box(box, input.size(), builder_.source);
        output_boxes[cursor.first_box + cursor.box] = box;
      }
      const auto count = std::min(input.size() - cursor.run, work.runs - copied);
      if (!cursor.admitted)
        for (std::size_t r = 0; r < count; ++r)
          cursor.previous = validate_run_value(
              input[cursor.run + r], std::uint64_t{slice.image.width} * slice.image.height,
              cursor.previous);
      if (count)
        std::memcpy(output_runs.data() + cursor.first_run + cursor.output_run,
                    input.data() + cursor.run, count * sizeof(RLEPair));
      cursor.run += count;
      cursor.output_run += count;
      copied += count;
      if (cursor.run == input.size()) {
        ++cursor.box;
        cursor.run = 0;
        cursor.previous = 0;
      }
    }
    if (cursor.box == slice.boxes.size()) {
      auto image = slice.image;
      image.first_box = cursor.first_box;
      images[work.image] = image;
      cursor.complete = true;
    }
  };
  // Only settled cursors enter this bounded queue. A held task retains its own
  // rows while ready continuations and new rows fill independent task records.
  std::deque<std::size_t> ready;
  std::size_t next = 0;
  const auto batch = [&] {
    Batch result;
    while ((!ready.empty() || next < slices.size()) && result.count < image_quantum &&
           result.boxes < box_quantum && result.runs < run_quantum) {
      const auto image = ready.empty() ? next++ : ready.front();
      if (!ready.empty())
        ready.pop_front();
      const auto& cursor = cursors[image];
      const auto& slice = slices[image];
      Chunk work{image};
      for (auto box = cursor.box;
           box < slice.boxes.size() && result.boxes + work.boxes < box_quantum &&
           result.runs + work.runs < run_quantum;
           ++box) {
        const auto remaining =
            slice.boxes[box].mask_rle_pairs - (box == cursor.box ? cursor.run : 0);
        const auto count = std::min<std::size_t>(remaining, run_quantum - result.runs - work.runs);
        ++work.boxes;
        work.runs += count;
        if (count != remaining)
          break;
      }
      result.chunks[result.count++] = work;
      result.boxes += work.boxes;
      result.runs += work.runs;
    }
    return result;
  };
  const bool observed = trace.accepts("benchmark.annotations.gathered");
  NormalizedGatherObservation observation;
  const auto copied = [&](const Batch& work) {
    if (!observed)
      return;
    ++observation.tasks;
    observation.max_images = std::max<std::uint64_t>(observation.max_images, work.count);
    observation.max_boxes = std::max<std::uint64_t>(observation.max_boxes, work.boxes);
    observation.max_runs = std::max<std::uint64_t>(observation.max_runs, work.runs);
  };
  const auto perform = [&](const Batch& work) {
    MMLTK_BENCHMARK_TRACE(trace, "benchmark.annotations.gather_batch",
                          {"first_image", slices[work.chunks[0].image].image.source_image_id},
                          {"images", work.count}, {"boxes", work.boxes}, {"runs", work.runs});
    for (const auto& item : std::span(work.chunks).first(work.count))
      chunk(item);
  };
  const auto resume = [&](const Batch& work) {
    for (const auto& item : std::span(work.chunks).first(work.count))
      if (!cursors[item.image].complete)
        ready.push_back(item.image);
  };
  if (execution) {
    /// Keeps submitted work together with its completion until its cursors can resume.
    struct Active {
      /// Retains the submitted image portions while workers own their positions.
      Batch work;
      /// Supports waiting for or cancelling outstanding gather work after failure.
      CompileExecution::Completion completion;
    };

    std::vector<Active> active;
    active.reserve(std::min(slices.size(), execution->workers() * 2));
    std::optional<Batch> pending;
    std::exception_ptr failure;
    try {
      while (next < slices.size() || !ready.empty() || pending || !active.empty()) {
        const auto generation = execution->admission_generation();
        for (auto i = active.begin(); i != active.end();) {
          if (!i->completion.ready()) {
            ++i;
            continue;
          }
          i->completion.wait();
          resume(i->work);
          i = active.erase(i);
        }
        while (active.size() < active.capacity() &&
               (pending || !ready.empty() || next < slices.size())) {
          if (!pending)
            pending = batch();
          auto admitted = execution->try_submit(
              {.kind = CompileTaskKind::Gather,
               .work = [&, work = *pending](std::size_t,
                                            const CompileAllowance&) { perform(work); },
               .allowance = allowance});
          if (!admitted)
            break;
          copied(*pending);
          active.push_back({*pending, std::move(*admitted)});
          pending.reset();
        }
        if (next < slices.size() || !ready.empty() || pending || !active.empty())
          execution->wait_for_admission_change(generation);
      }
    } catch (...) {
      failure = std::current_exception();
      for (auto& item : active)
        item.completion.cancel();
    }
    for (auto& item : active)
      try {
        item.completion.wait();
      } catch (...) {
        if (!failure)
          failure = std::current_exception();
      }
    if (failure)
      std::rethrow_exception(failure);
  } else {
    while (!ready.empty() || next < slices.size()) {
      const auto work = batch();
      perform(work);
      copied(work);
      resume(work);
    }
  }
  trace_benchmark_event(trace, "benchmark.annotations.gathered", [&] {
    observation.images = slices.size();
    observation.boxes = boxes;
    observation.runs = runs;
    observation.copied_bytes = boxes * sizeof(NormalizedBox) + runs * sizeof(RLEPair);
    for (const auto& cursor : cursors)
      if (!cursor.admitted)
        observation.validated_runs += cursor.output_run;
    return benchmark_observation_fields(observation);
  });
  if (mapped_) {
    mapped_->image_count = slices.size();
    mapped_->box_count = boxes;
    mapped_->run_count = runs;
  }
  incomplete_gather_ = false;
}

std::span<NormalizedImage> NormalizedAnnotationAssembler::writable_images() {
  if (!prepared_ || finished_ || incomplete_gather_)
    throw std::logic_error(
        "normalized assembler is unprepared, sealed or has incomplete gather work");
  throw_if_benchmark_cancelled(cancellation_);
  return mapped_ ? mapped_->images.first(mapped_->image_count) : std::span(builder_.images);
}

void NormalizedAnnotationAssembler::begin_image(NormalizedImage image) {
  const auto images = writable_images();
  validate_assembled_image(
      image, builder_.source,
      images.empty() ? std::nullopt : std::optional{std::uint64_t{images.back().source_image_id}});
  image.first_box = mapped_ ? mapped_->box_count : builder_.boxes.size();
  image.box_count = 0;
  if (mapped_) {
    if (mapped_->image_count == mapped_->images.size())
      throw std::runtime_error("normalized benchmark image record is invalid");
    mapped_->images[mapped_->image_count++] = image;
  } else
    builder_.images.push_back(image);
}

void NormalizedAnnotationAssembler::append_box(NormalizedBox box, std::span<const RLEPair> runs) {
  const auto images = writable_images();
  if (images.empty())
    throw std::logic_error("normalized box requires an owning image");
  auto& image = images.back();
  if (image.box_count == UINT32_MAX)
    throw std::overflow_error("normalized per-image box count overflow");
  if (mapped_ && (mapped_->box_count == mapped_->boxes.size() ||
                  runs.size() > mapped_->runs.size() - mapped_->run_count))
    throw std::overflow_error("normalized assembly extent exceeded");
  const auto first_run = mapped_ ? mapped_->run_count : builder_.mask_rle_pairs.size();
  box.mask_rle_offset = first_run;
  validate_assembled_box(box, runs.size(), builder_.source);
  std::uint64_t previous = 0;
  for (std::size_t i = 0; i < runs.size(); ++i) {
    if ((i & 4095U) == 0)
      throw_if_benchmark_cancelled(cancellation_);
    previous = validate_run_value(runs[i], std::uint64_t{image.width} * image.height, previous);
  }
  if (mapped_) {
    if (!runs.empty())
      std::memcpy(mapped_->runs.data() + mapped_->run_count, runs.data(), runs.size_bytes());
    mapped_->run_count += runs.size();
    mapped_->boxes[mapped_->box_count++] = box;
  } else {
    try {
      builder_.mask_rle_pairs.insert(builder_.mask_rle_pairs.end(), runs.begin(), runs.end());
      builder_.boxes.push_back(box);
    } catch (...) {
      builder_.mask_rle_pairs.resize(first_run);
      throw;
    }
  }
  ++image.box_count;
}

NormalizedAnnotationIndex NormalizedAnnotationAssembler::finish(const BenchmarkTraceSink& trace) {
  const auto images = writable_images();
  MMLTK_BENCHMARK_TRACE(
      trace, "benchmark.annotations.assembled", {"source", benchmark_source_name(builder_.source)},
      {"split", builder_.split}, {"images", images.size()},
      {"boxes", mapped_ ? mapped_->box_count : builder_.boxes.size()},
      {"mask_rle_pairs", mapped_ ? mapped_->run_count : builder_.mask_rle_pairs.size()},
      {"image_capacity", mapped_ ? mapped_->images.size() : builder_.images.capacity()},
      {"box_capacity", mapped_ ? mapped_->boxes.size() : builder_.boxes.capacity()},
      {"mask_rle_capacity", mapped_ ? mapped_->runs.size() : builder_.mask_rle_pairs.capacity()});
  NormalizedAnnotationIndex result;
  if (mapped_) {
    auto owner = std::make_shared<NormalizedAnnotationBacking>(mapped_);
    // An exact-capacity assembly is already in the canonical persisted layout.
    // Partial-capacity standalone builders remain ordinary immutable inputs.
    if (mapped_->image_count == mapped_->images.size() &&
        mapped_->box_count == mapped_->boxes.size() && mapped_->run_count == mapped_->runs.size())
      owner->staged = std::shared_ptr<BenchmarkMappedArtifact>(mapped_, &mapped_->artifact);
    static_cast<NormalizedAnnotationMetadata&>(result) =
        std::move(static_cast<NormalizedAnnotationMetadata&>(builder_));
    result.images = images;
    result.boxes = mapped_->boxes.first(mapped_->box_count);
    result.mask_rle_pairs = mapped_->runs.first(mapped_->run_count);
    bind_normalized_backing(result, std::move(owner));
    mapped_.reset();
  } else
    result = seal_normalized_annotation_metadata(std::move(builder_));
  finished_ = true;
  std::call_once(result.backing->image_admission, [] {});
  std::call_once(result.backing->full_admission, [] {});
  return result;
}

namespace {
/// Rejects an index whose source, addresses or extents differ from its retained backing.
void check_normalized_backing(const NormalizedAnnotationIndex& index) {
  if (!index.backing || index.source != index.backing->source ||
      index.images.data() != index.backing->images.data() ||
      index.images.size() != index.backing->images.size() ||
      index.boxes.data() != index.backing->boxes.data() ||
      index.boxes.size() != index.backing->boxes.size() ||
      index.mask_rle_pairs.data() != index.backing->runs.data() ||
      index.mask_rle_pairs.size() != index.backing->runs.size())
    throw std::runtime_error("normalized annotation view does not belong to its backing");
}
}  // namespace

void admit_normalized_annotation_image(const NormalizedAnnotationIndex& index, std::size_t image) {
  check_normalized_backing(index);
  if (image >= index.images.size())
    throw std::out_of_range("normalized image position is invalid");
  if (index.backing->admitted_rows.load(std::memory_order_acquire) <= image)
    admit_normalized_annotations(index);
}

void admit_normalized_annotations(
    const NormalizedAnnotationIndex& index,
    mmltk::common::concurrency::CancellationObservation cancellation) {
  check_normalized_backing(index);
  std::call_once(index.backing->full_admission, [&] {
    bool combined = false;
    std::call_once(index.backing->image_admission, [&] {
      validate_normalized_records(index, cancellation);
      combined = true;
    });
    if (!combined)
      validate_normalized_records(index, cancellation, false, true);
  });
}

NormalizedAnnotationIndex seal_normalized_annotation_image(
    BenchmarkDatasetSource source, NormalizedImage image, std::span<const NormalizedBox> boxes,
    std::span<const RLEPair> runs, std::shared_ptr<const void> custody,
    mmltk::common::concurrency::CancellationObservation cancellation) {
  if ((!boxes.empty() || !runs.empty()) && !custody)
    throw std::logic_error("normalized row requires immutable payload custody");
  NormalizedAnnotationIndex result;
  result.source = source;
  result.boxes = boxes;
  result.mask_rle_pairs = runs;
  bind_normalized_image(result, image, std::move(custody));
  admit_normalized_annotations(result, cancellation);
  return result;
}

NormalizedAnnotationIndex rebind_normalized_annotation_image(
    const NormalizedAnnotationIndex& source, BenchmarkDatasetSource kind, NormalizedImage image) {
  admit_normalized_annotations(source);
  if (source.images.size() != 1)
    throw std::logic_error("normalized row rebind requires one image");
  const auto& before = source.images.front();
  if (image.width != before.width || image.height != before.height ||
      image.first_box != before.first_box || image.box_count != before.box_count)
    throw std::logic_error("normalized row rebind changed admitted payload geometry");
  validate_assembled_image(image, kind, {});
  // Source-specific box rules cannot inherit a different domain's admission.
  if (kind != source.source)
    return seal_normalized_annotation_image(kind, image, source.boxes, source.mask_rle_pairs,
                                            source.backing);
  auto result = source;
  bind_normalized_image(result, image, source.backing);
  std::call_once(result.backing->image_admission, [] {});
  std::call_once(result.backing->full_admission, [] {});
  return result;
}

NormalizedAnnotationAssembler::Slice NormalizedAnnotationAssembler::Slice::admitted(
    const NormalizedAnnotationIndex& index, std::size_t position, std::uint64_t base,
    bool incomplete) {
  admit_normalized_annotation_image(index, position);
  const auto& image = index.images[position];
  Slice result(image, index.boxes.subspan(image.first_box, image.box_count), index.mask_rle_pairs,
               base, incomplete);
  result.backing_ = index.backing;
  result.position_ = position;
  return result;
}

bool NormalizedAnnotationAssembler::Slice::proven(BenchmarkDatasetSource source) const noexcept {
  if (!backing_ || backing_->source != source || position_ >= backing_->images.size())
    return false;
  const auto& admitted = backing_->images[position_];
  return std::memcmp(&image, &admitted, sizeof(image)) == 0 &&
         boxes.data() == backing_->boxes.subspan(admitted.first_box, admitted.box_count).data() &&
         boxes.size() == admitted.box_count && runs.data() == backing_->runs.data() &&
         runs.size() == backing_->runs.size();
}

NormalizedAnnotationIndex seal_normalized_annotations(
    NormalizedAnnotationBuilder&& builder,
    mmltk::common::concurrency::CancellationObservation cancellation) {
  auto result = seal_normalized_annotation_metadata(std::move(builder));
  admit_normalized_annotations(result, cancellation);
  return result;
}

void append_normalized_image_slice(
    NormalizedAnnotationBuilder& destination, const NormalizedAnnotationIndex& source,
    std::size_t position, mmltk::common::concurrency::CancellationObservation cancellation) {
  throw_if_benchmark_cancelled(cancellation);
  if (static_cast<const void*>(&destination) == static_cast<const void*>(&source))
    throw std::invalid_argument("normalized slice append requires distinct storage");
  const auto boxes = image_boxes(source, position);
  const auto runs = slice_run_count(source, boxes, cancellation);
  if (destination.images.size() == destination.images.max_size() ||
      boxes.size() > destination.boxes.max_size() - destination.boxes.size() ||
      runs > destination.mask_rle_pairs.max_size() - destination.mask_rle_pairs.size())
    throw std::overflow_error("normalized slice destination size overflow");
  const auto image_start = destination.images.size(), box_start = destination.boxes.size(),
             run_start = destination.mask_rle_pairs.size();
  try {
    auto run_destination = run_start;
    transfer_image_slice(destination, source, position, image_start, box_start, run_destination,
                         cancellation);
    throw_if_benchmark_cancelled(cancellation);
  } catch (...) {
    destination.images.resize(image_start);
    destination.boxes.resize(box_start);
    destination.mask_rle_pairs.resize(run_start);
    throw;
  }
}

void retain_normalized_image_slices(
    NormalizedAnnotationBuilder& index, std::span<const std::size_t> order,
    mmltk::common::concurrency::CancellationObservation cancellation) {
  throw_if_benchmark_cancelled(cancellation);
  bool identity = order.size() == index.images.size(), increasing = true;
  for (std::size_t i = 0; i < order.size(); ++i) {
    if ((i & 1023U) == 0)
      throw_if_benchmark_cancelled(cancellation);
    (void)image_boxes(index, order[i]);
    identity = identity && order[i] == i;
    increasing = increasing && (i == 0 || order[i - 1] < order[i]);
  }
  if (identity)
    return;
  std::size_t box_count = 0, run_count = 0;
  std::uint64_t previous_box_end = 0, previous_run_end = 0;
  for (const auto position : order) {
    throw_if_benchmark_cancelled(cancellation);
    const auto boxes = image_boxes(index, position);
    const auto runs = slice_run_count(index, boxes, cancellation);
    if (boxes.size() > index.boxes.max_size() - box_count ||
        runs > index.mask_rle_pairs.max_size() - run_count)
      throw std::overflow_error("normalized retained slice size overflow");
    if (increasing) {
      const auto& image = index.images[position];
      if (image.first_box < previous_box_end)
        throw std::runtime_error("normalized retained box slices overlap");
      previous_box_end = image.first_box + image.box_count;
      for (std::size_t i = 0; i < boxes.size(); ++i) {
        if ((i & 1023U) == 0)
          throw_if_benchmark_cancelled(cancellation);
        const auto& box = boxes[i];
        if (box.mask_rle_offset < previous_run_end)
          throw std::runtime_error("normalized retained mask slices overlap");
        previous_run_end = box.mask_rle_offset + box.mask_rle_pairs;
      }
    }
    box_count += boxes.size();
    run_count += runs;
  }
  if (increasing) {
    std::size_t box_destination = 0, run_destination = 0;
    for (std::size_t i = 0; i < order.size(); ++i) {
      throw_if_benchmark_cancelled(cancellation);
      const auto count = index.images[order[i]].box_count;
      transfer_image_slice(index, index, order[i], i, box_destination, run_destination,
                           cancellation);
      box_destination += count;
    }
    throw_if_benchmark_cancelled(cancellation);
    index.images.resize(order.size());
    index.boxes.resize(box_count);
    index.mask_rle_pairs.resize(run_count);
  } else {
    NormalizedAnnotationBuilder next;
    next.completion = index.completion;
    next.source = index.source;
    next.split = index.split;
    next.annotation_sha256 = index.annotation_sha256;
    next.rejected = index.rejected;
    next.images.reserve(order.size());
    next.boxes.reserve(box_count);
    next.mask_rle_pairs.reserve(run_count);
    for (const auto position : order) {
      auto run = next.mask_rle_pairs.size();
      transfer_image_slice(next, index, position, next.images.size(), next.boxes.size(), run,
                           cancellation);
    }
    throw_if_benchmark_cancelled(cancellation);
    index = std::move(next);
  }
}

std::filesystem::path normalized_manifest_path(const std::filesystem::path& path) {
  return path.string() + ".complete.json";
}

std::optional<NormalizedAnnotationProof> read_normalized_annotation_proof(
    const std::filesystem::path& path) {
  const auto completion = normalized_manifest_path(path);
  if (!std::filesystem::is_regular_file(completion))
    return {};
  NormalizedAnnotationProof proof;
  proof.document = read_json_file(completion, &proof.bytes);
  return proof;
}

std::optional<NormalizedAnnotationIndex> load_normalized_annotation_index(
    const std::filesystem::path& path, const BenchmarkDatasetSource expected_source,
    const std::string_view expected_split, const std::string_view expected_annotation_sha256,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const BenchmarkTraceSink& trace, const NormalizedAnnotationProof* supplied_completion,
    bool metadata_only, const NormalizedAnnotationRowReady& ready) {
  bool callback_failed = false, mapping_io = false;
  try {
    throw_if_benchmark_cancelled(cancel_requested);
    if (!std::filesystem::is_regular_file(path))
      return {};
    std::optional<NormalizedAnnotationProof> opened;
    if (!supplied_completion) {
      opened = read_normalized_annotation_proof(path);
      if (!opened)
        return {};
      supplied_completion = &*opened;
    }
    auto completion = std::make_shared<NormalizedAnnotationCompletion>();
    completion->proof_bytes = supplied_completion->bytes;
    const auto& manifest = supplied_completion->document;
    mmltk::frameworks::reflection::visit_materialized_members<NormalizedAnnotationCompletionFacts>(
        [&]<class Declaration>(const auto& field) {
          // Missing or malformed informational fields do not veto older proofs.
          // Invalid required fields retain defaults and fail the identity checks.
          if (const auto found = manifest.find(field.member_name); found != manifest.end()) {
            try {
              found->get_to(completion.get()->*Declaration::pointer);
            } catch (const nlohmann::json::exception&) {
            }
          }
        });
    if (completion->schema_version != kBenchmarkCacheSchemaVersion ||
        completion->index_version != kNormalizedAnnotationIndexVersion || !completion->complete ||
        completion->mapping_revision != kBenchmarkMappingRevision ||
        completion->source != benchmark_source_name(expected_source) ||
        completion->split != expected_split ||
        completion->annotation_sha256 != expected_annotation_sha256)
      return {};
    mapping_io = true;
    auto file = FileHandle::open_readonly(path.string());
    const auto mapped_bytes = file.size();
    if (mapped_bytes < sizeof(NormalizedIndexHeader))
      return std::nullopt;
    auto mapping = std::make_shared<mmltk::common::io::MappedByteRegion>();
    mapping->map_private_readonly(file.get(), mapped_bytes,
                                  "cannot map normalized annotation index", path.native());
    // Linux mapping custody retains the inode without retaining an open file
    // slot for every full index and every selected read view.
    file = {};
    mapping_io = false;
    const auto* data = static_cast<const std::uint8_t*>(mapping->address());
    NormalizedIndexHeader header{};
    std::memcpy(&header, data, sizeof(header));
    validate_index_layout(header, mapped_bytes);
    if (header.source != static_cast<std::uint8_t>(expected_source) ||
        std::string_view(header.split.data(),
                         ::strnlen(header.split.data(), header.split.size())) != expected_split ||
        std::string_view(header.mapping_revision.data(),
                         ::strnlen(header.mapping_revision.data(),
                                   header.mapping_revision.size())) != kBenchmarkMappingRevision ||
        header.annotation_sha256 !=
            mmltk::common::io::parse_sha256_hex(std::string(expected_annotation_sha256)) ||
        completion->size != mapped_bytes || completion->identity.empty()) {
      return std::nullopt;
    }
    NormalizedAnnotationIndex index;
    index.source = expected_source;
    index.split = std::string(expected_split);
    index.annotation_sha256 = std::string(expected_annotation_sha256);
    index.rejected = decode_rejected(header.rejected);
    if (header.image_offset % alignof(NormalizedImage) ||
        header.box_offset % alignof(NormalizedBox) || header.mask_rle_offset % alignof(RLEPair))
      return std::nullopt;
    index.images = {reinterpret_cast<const NormalizedImage*>(data + header.image_offset),
                    header.image_count};
    index.boxes = {reinterpret_cast<const NormalizedBox*>(data + header.box_offset),
                   checked_cast<std::size_t>(header.box_count, "normalized box count overflow")};
    index.mask_rle_pairs = {
      reinterpret_cast<const RLEPair*>(data + header.mask_rle_offset),
      checked_cast<std::size_t>(header.mask_rle_pair_count, "normalized run count overflow")};
    bind_normalized_backing(index, std::make_shared<NormalizedAnnotationBacking>(mapping));
    completion->images = header.image_count;
    completion->boxes = header.box_count;
    completion->mask_rle_pairs = header.mask_rle_pair_count;
    index.completion = std::move(completion);
    if (ready) {
      validate_normalized_records(
          index, cancel_requested, metadata_only, false, [&](std::size_t image) {
            if (!metadata_only)
              index.backing->admitted_rows.store(image + 1, std::memory_order_release);
            try {
              ready(index, image);
            } catch (...) {
              callback_failed = true;
              throw;
            }
          });
      std::call_once(index.backing->image_admission, [] {});
      if (!metadata_only)
        std::call_once(index.backing->full_admission, [] {});
    } else if (metadata_only)
      std::call_once(index.backing->image_admission,
                     [&] { validate_normalized_records(index, cancel_requested, true); });
    else
      admit_normalized_annotations(index, cancel_requested);
    MMLTK_BENCHMARK_TRACE(trace, "benchmark.annotations.cache_hit",
                          {"source", benchmark_source_name(index.source)}, {"split", index.split},
                          {"images", index.images.size()}, {"boxes", index.boxes.size()},
                          {"mask_rle_pairs", index.mask_rle_pairs.size()});
    return index;
  } catch (const std::exception& error) {
    if (callback_failed || mapping_io || is_benchmark_cache_failure(error))
      throw;
    if (cancel_requested.requested()) {
      throw;
    }
    MMLTK_BENCHMARK_TRACE(trace, "benchmark.annotations.cache_invalid", {"path", path.string()},
                          {"error", error.what()});
    return std::nullopt;
  }
}

void remove_normalized_annotation_index(const std::filesystem::path& path) {
  // Retire admission before removing the bytes it authorizes.
  remove_cache_path(normalized_manifest_path(path));
  remove_cache_path(path);
}

std::shared_ptr<const NormalizedAnnotationCompletion> store_normalized_annotation_index(
    const std::filesystem::path& path, const NormalizedAnnotationIndex& index,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const BenchmarkTraceSink& trace, detail::StorageReservationPool* storage,
    const nlohmann::json& extension) {
  throw_if_benchmark_cancelled(cancel_requested);
  admit_normalized_annotations(index, cancel_requested);
  if (index.split.empty() || index.annotation_sha256.empty() ||
      index.split.size() >= NormalizedIndexHeader{}.split.size() ||
      kBenchmarkMappingRevision.size() >= NormalizedIndexHeader{}.mapping_revision.size()) {
    throw std::runtime_error("normalized benchmark annotation index identity is invalid");
  }
  const auto layout =
      normalized_index_layout(index.images.size(), index.boxes.size(), index.mask_rle_pairs.size());
  const auto total_size = layout.total_file_size;
  detail::StorageReservationPool destination(path, storage_observer(trace), storage);
  NormalizedIndexHeader header;
  header.source = static_cast<std::uint8_t>(index.source);
  header.image_count =
      checked_cast<std::uint32_t>(index.images.size(), "normalized image count overflow");
  header.box_count = index.boxes.size();
  header.mask_rle_pair_count = index.mask_rle_pairs.size();
  header.image_offset = layout.image_offset;
  header.box_offset = layout.box_offset;
  header.mask_rle_offset = layout.mask_rle_offset;
  header.total_file_size = total_size;
  header.annotation_sha256 = mmltk::common::io::parse_sha256_hex(index.annotation_sha256);
  std::memcpy(header.split.data(), index.split.data(), index.split.size());
  std::memcpy(header.mapping_revision.data(), kBenchmarkMappingRevision.data(),
              kBenchmarkMappingRevision.size());
  header.rejected = encode_rejected(index.rejected);
  (void)mmltk::common::io::ensure_parent_directory(path);
  std::unique_lock publication_lock(index.backing->publication_mutex);
  auto backing = index.backing->staged;
  const bool transfer = backing && backing->can_publish(path);
  detail::StagedArtifact staging;
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.annotations.cache_prepare", {"path", path.string()},
                        {"bytes", total_size},
                        {"payload_copy_bytes", transfer ? 0 : total_size - sizeof(header)},
                        {"same_backing", transfer});
  if (transfer) {
    backing->seal_prefix(std::as_bytes(std::span(&header, 1)));
  } else {
    staging = detail::StagedArtifact::create(destination, path, total_size,
                                             "normalized annotation index staging");
    staging.preallocate(checked_cast<std::size_t>(total_size, "normalized index size overflow"));
    staging.file().pwrite_all(&header, sizeof(header), 0U);
    staging.file().pwrite_all(
        index.images.data(), index.images.size_bytes(),
        checked_cast<std::size_t>(layout.image_offset, "normalized image offset overflow"));
    staging.file().pwrite_all(
        index.boxes.data(), index.boxes.size_bytes(),
        checked_cast<std::size_t>(layout.box_offset, "normalized box offset overflow"));
    staging.file().pwrite_all(
        index.mask_rle_pairs.data(), index.mask_rle_pairs.size_bytes(),
        checked_cast<std::size_t>(layout.mask_rle_offset, "normalized mask offset overflow"));
    staging.file().sync_data();
    staging.close();
  }
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.annotations.cache_synced", {"path", path.string()},
                        {"bytes", total_size}, {"same_backing", transfer});
  std::string identity_material =
      index.annotation_sha256 + "\n" + std::string(kBenchmarkMappingRevision) + "\n" + index.split +
      "\n" + std::to_string(total_size) + "\n" + std::to_string(index.images.size()) + "\n" +
      std::to_string(index.boxes.size());
  identity_material += "\n" + std::to_string(index.mask_rle_pairs.size());
  const std::string identity = mmltk::common::io::sha256_text_hex(identity_material);
  const std::filesystem::path completion = normalized_manifest_path(path);
  std::error_code error;
  const bool removed = std::filesystem::remove(completion, error);
  if (error) {
    throw std::filesystem::filesystem_error(
        "cannot invalidate normalized annotation completion manifest", completion, error);
  }
  if (removed) {
    sync_parent_directory(completion);
  }
  throw_if_benchmark_cancelled(cancel_requested);
  if (transfer)
    backing->publish(path, cancel_requested);
  else
    staging.publish(path, cancel_requested);
  auto facts = std::make_shared<NormalizedAnnotationCompletion>();
  facts->schema_version = kBenchmarkCacheSchemaVersion;
  facts->index_version = kNormalizedAnnotationIndexVersion;
  facts->complete = true;
  facts->source = benchmark_source_name(index.source);
  facts->split = index.split;
  facts->mapping_revision = kBenchmarkMappingRevision;
  facts->annotation_sha256 = index.annotation_sha256;
  facts->size = total_size;
  facts->identity = identity;
  facts->integrity_mode = "atomic_layout_identity";
  facts->images = index.images.size();
  facts->mask_rle_pairs = index.mask_rle_pairs.size();
  facts->boxes = index.boxes.size();
  auto manifest = extension.is_object() ? extension : nlohmann::json::object();
  mmltk::frameworks::reflection::visit_materialized_members<NormalizedAnnotationCompletionFacts>(
      [&]<class Declaration>(const auto& field) {
        manifest[field.member_name] = facts.get()->*Declaration::pointer;
      });
  facts->proof_bytes = write_json_atomically(completion, manifest, cancel_requested, &destination);
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.annotations.cache_store", {"path", path.string()},
                        {"source", benchmark_source_name(index.source)}, {"split", index.split},
                        {"images", index.images.size()}, {"boxes", index.boxes.size()},
                        {"bytes", total_size});
  return facts;
}

NormalizedAnnotationReadView::NormalizedAnnotationReadView(NormalizedAnnotationIndex storage)
    : NormalizedAnnotationMetadata(storage),
      storage_(std::move(storage)),
      counts_{storage_.boxes.size(), storage_.mask_rle_pairs.size()} {
}

NormalizedAnnotationReadView NormalizedAnnotationReadView::select_images(
    std::vector<std::size_t> positions, std::optional<Counts> known,
    mmltk::common::concurrency::CancellationObservation cancellation) const {
  NormalizedAnnotationReadView result = *this;
  Counts counts;
  bool identity = positions.size() == image_count();
  std::size_t previous = 0;
  for (std::size_t i = 0; i < positions.size(); ++i) {
    throw_if_benchmark_cancelled(cancellation);
    const auto position = positions[i];
    if (position >= image_count() || (i && position <= previous))
      throw std::runtime_error("normalized selection is not a canonical image subset");
    previous = position;
    identity = identity && position == i;
    if (!known) {
      const auto& selected_image = image(position);
      counts.boxes =
          mmltk::common::math::checked_add(counts.boxes, std::size_t{selected_image.box_count},
                                           "normalized selected box count overflow");
      if (selected_image.box_count) {
        if (selected_image.first_box > storage_.boxes.size() ||
            selected_image.box_count > storage_.boxes.size() - selected_image.first_box)
          throw std::runtime_error("invalid normalized selected image extent");
        const auto boxes = storage_.boxes.subspan(
            static_cast<std::size_t>(selected_image.first_box), selected_image.box_count);
        const auto end = mmltk::common::math::checked_add(
            boxes.back().mask_rle_offset, std::uint64_t{boxes.back().mask_rle_pairs},
            "normalized selected mask extent overflow");
        if (end < boxes.front().mask_rle_offset || end > storage_.mask_rle_pairs.size())
          throw std::runtime_error("invalid normalized selected mask extent");
        counts.runs = mmltk::common::math::checked_add(
            counts.runs,
            checked_cast<std::size_t>(end - boxes.front().mask_rle_offset,
                                      "normalized selected mask count overflow"),
            "normalized selected mask count overflow");
      }
    }
    if (positions_)
      positions[i] = (*positions_)[position];
  }
  if (identity)
    return result;
  result.counts_ = known.value_or(counts);
  if (result.counts_.boxes > counts_.boxes || result.counts_.runs > counts_.runs)
    throw std::runtime_error("invalid normalized selection counts");
  result.positions_ = std::make_shared<const std::vector<std::size_t>>(std::move(positions));
  return result;
}

[[nodiscard]] std::vector<std::uint64_t> image_ids(const NormalizedAnnotationReadView& index) {
  std::vector<std::uint64_t> ids;
  ids.reserve(index.image_count());
  for (const NormalizedImage& image : index.images()) {
    ids.push_back(image.source_image_id);
  }
  return ids;
}
}  // namespace mmltk::backend::data::benchmark_internal
