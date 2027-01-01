#pragma once
#include "common/types/ordered_run.h"
#include <memory>
#include <map>
#include <expected>
#include <system_error>
#include "common/io/file_digest.h"
#include <array>
#include <cmath>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <span>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "common/types/cancellation_observation.h"
#include "compiled_format.h"
#include "compiled_file_layout.h"
#include "backend/data/catalog/class_catalog.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"

namespace mmltk::backend::data {
/// Summarizes compiled image dimensions, population and classes for inspection.
struct CompiledDatasetInfo {
  /// Initialize an empty summary before a source has been inspected.
  CompiledDatasetInfo() = default;

  /// Copy counts and dimensions from the header and retain the supplied source and class catalog.
  CompiledDatasetInfo(std::filesystem::path source, const FileHeader& header,
                      std::shared_ptr<const catalog::ClassCatalog> classes)
      : path(std::move(source)),
        image_count(header.num_images),
        width(header.image_width),
        height(header.image_height),
        channels(header.channels),
        max_instances_per_image(header.max_instances_per_image),
        class_catalog(std::move(classes)) {}

  /// Identifies the dataset whose header supplied this summary.
  std::filesystem::path path;
  /// Reports the number of images recorded in the header.
  std::uint32_t image_count = 0;
  /// Specifies the compiled image width in pixels.
  std::uint32_t width = 0;
  /// Specifies the compiled image height in pixels.
  std::uint32_t height = 0;
  /// Counts the components per pixel in the stored image format.
  std::uint32_t channels = 0;
  /// Reports the largest instance count permitted for one image.
  std::uint32_t max_instances_per_image = 0;
  /// Shares the validated ordered classes and joint definitions.
  std::shared_ptr<const catalog::ClassCatalog> class_catalog;

  /// Borrow the catalog's ordered names or an empty sequence if unavailable.
  [[nodiscard]] std::span<const std::string> class_names() const noexcept {
    return class_catalog ? class_catalog->names() : std::span<const std::string>{};
  }
};

/// Check format, reserved fields, class limits, population and image geometry against the storage
/// contract.
inline void validate_compiled_header(const FileHeader& header) {
  if (header.magic != MAGIC) {
    throw std::runtime_error("Bad magic in compiled file");
  }
  if (header.version != FORMAT_VERSION && header.version != kProjectionVersion) {
    throw std::runtime_error("compiled dataset format " + std::to_string(header.version) +
                             " is unsupported; expected format " + std::to_string(FORMAT_VERSION) +
                             " or " + std::to_string(kProjectionVersion) +
                             "; recompile the dataset");
  }
  if (header.version == kProjectionVersion &&
      (!header.catalog_bytes || header.num_images != header.num_slots ||
       !header.max_instances_per_image || header.image_width != header.image_height ||
       header.resize_mode != imaging::resample::ImageResizeMode::Stretch))
    throw std::runtime_error("invalid compiled projection header");
  if ((header.catalog_version != 0 && header.catalog_version != 1) ||
      ((header.catalog_version == 0) != (header.catalog_bytes == 0)) ||
      header.catalog_bytes > COMPILED_CATALOG_LIMIT)
    throw std::runtime_error("invalid compiled catalog region");
  if (!std::ranges::all_of(header._reserved, [](std::uint8_t value) { return value == 0U; }))
    throw std::runtime_error("compiled header reserved fields are invalid");
  if (header.num_images == 0U || header.num_images > header.num_slots || header.image_width == 0U ||
      header.image_height == 0U || header.channels == 0U) {
    throw std::runtime_error("compiled file has invalid image dimensions");
  }
  if (header.num_classes == 0U || header.num_classes > MAX_CLASSES) {
    throw std::runtime_error("compiled file has invalid class count");
  }
  if (header.max_instances_per_image > std::numeric_limits<std::uint16_t>::max()) {
    throw std::runtime_error(
        "compiled file maximum instance count exceeds the index representation");
  }
  if (header.max_label_bytes % sizeof(RLEPair) ||
      annotation_layout(header.max_instances_per_image, 0).used_bytes > header.max_label_bytes)
    throw std::runtime_error("compiled maximum label size is invalid");
  if (header.image_width > MAX_IMAGE_EXTENT || header.image_height > MAX_IMAGE_EXTENT ||
      header.channels != 3U ||
      (header.resize_mode != mmltk::backend::imaging::resample::ImageResizeMode::Stretch &&
       header.resize_mode != mmltk::backend::imaging::resample::ImageResizeMode::Letterbox))
    throw std::runtime_error("compiled image extent, channels or resize mode is invalid");
  const uint64_t expected_image_stride = static_cast<uint64_t>(header.image_width) *
                                         header.image_height * header.channels * sizeof(float);
  if (header.image_stride != expected_image_stride) {
    throw std::runtime_error("compiled file has an invalid image stride");
  }
}

/// Read and validate the fixed header from the opened file descriptor.
inline FileHeader read_compiled_header(const mmltk::common::io::FileHandle& file) {
  FileHeader header{};
  file.pread_all(&header, sizeof(header), 0);
  validate_compiled_header(header);
  return header;
}

namespace tensor {
class Object;
class LiveManifest;
}  // namespace tensor
class ProjectedImages;
class CompiledSources;

/// Owns the descriptor used for format selection, supporting local inspection without an index and
/// complete indexed tensor views.
class CompiledFile final {
public:
  /// Open a nonblocking descriptor for the named compiled source and admit its format.
  explicit CompiledFile(const std::filesystem::path&,
                        common::concurrency::CancellationObservation = {});
  /// Adopt the supplied handle so probing and admission refer to the same file.
  CompiledFile(const std::filesystem::path&, common::io::FileHandle,
               common::concurrency::CancellationObservation = {});
  /// Retain an already selected tensor split and its coordinator identity.
  explicit CompiledFile(std::shared_ptr<const tensor::Object>);
  /// Report source access errors through the expected result while allowing validation errors to
  /// propagate.
  [[nodiscard]] static std::expected<CompiledFile, std::error_code> try_open(
      const std::filesystem::path&, common::concurrency::CancellationObservation = {});
  /// Check the opened coordinator and split names without admitting the complete tensor payload.
  [[nodiscard]] static bool is_tensor_split(const std::filesystem::path&, common::io::FileHandle);

  /// Borrow the selected split or local dataset pathname.
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  /// Borrow the original file snapshot used to detect replacement.
  [[nodiscard]] const common::io::FileSnapshot& snapshot() const noexcept { return snapshot_; }

  /// Access the retained descriptor or the selected tensor object's live coordinator.
  [[nodiscard]] const common::io::FileHandle& file() const noexcept;

  /// Borrow the complete indexed tensor split when this file represents one.
  [[nodiscard]] const std::shared_ptr<const tensor::Object>& object() const noexcept {
    return object_;
  }

  /// Return the validated header for the selected storage format.
  [[nodiscard]] FileHeader header() const;
  /// Read population, geometry and catalog information from the admitted source.
  [[nodiscard]] CompiledDatasetInfo inspect() const;
  /// Reject a change to the retained file or referenced storage generation.
  void require_unchanged() const;

private:
  friend class CompiledDataset;
  friend class CompiledSources;
  /// Probe the supplied descriptor and use the optional source group to share projection
  /// admissions.
  CompiledFile(const std::filesystem::path&, common::io::FileHandle,
               common::concurrency::CancellationObservation, CompiledSources*);
  /// Remembers the selected file name for inspection and change checks.
  std::filesystem::path path_;
  /// Retains the opened descriptor for local or projected metadata.
  common::io::FileHandle legacy_;
  /// Pins the file generation used to decide which format to read.
  common::io::FileSnapshot snapshot_;
  /// Shares an indexed tensor member set with readers selecting the same root.
  std::shared_ptr<const tensor::Object> object_;
  /// Retains the image binding associated with local projected annotations.
  std::shared_ptr<const ProjectedImages> projection_;
};

/// Retains each selected root throughout admission even when requests alternate between roots.
class CompiledSources final {
public:
  /// Return sorted manifest splits or local regular .bin paths, rejecting results beyond the
  /// requested limit.
  [[nodiscard]] std::vector<std::filesystem::path> enumerate(
      const std::filesystem::path& root, common::concurrency::CancellationObservation = {},
      std::size_t limit = 3);
  /// Open the requested source using a retained coordinator when its split belongs to one.
  [[nodiscard]] CompiledFile select(const std::filesystem::path&,
                                    common::concurrency::CancellationObservation = {});
  /// Require a tensor split and reject an attempt to follow a projection as its pixel source.
  [[nodiscard]] std::shared_ptr<const tensor::Object> select_tensor(
      const std::filesystem::path&, common::concurrency::CancellationObservation = {});
  /// Recheck all retained source names and generations before relying on the group.
  void require_unchanged() const;

private:
  /// Associates an admitted coordinator and its indexed tensor selections with one root.
  struct Root {
    /// Keeps the original manifest and open coordinator alive.
    std::shared_ptr<const tensor::LiveManifest> live;
    /// Shares indexed access to the tensor splits of this generation.
    std::shared_ptr<const tensor::Object> indexed;
    /// Retains selected path spellings for later identity checks.
    std::vector<std::filesystem::path> aliases{};
    /// Keep one original split spelling per noncanonical parent for later alias checks.
    void retain(const std::filesystem::path& split);
    /// Check that the retained names still refer to the admitted generation.
    void verify_aliases() const;
  };

  /// Find a coordinator-owned split and reject a substituted source before trying local admission.
  [[nodiscard]] std::shared_ptr<const tensor::Object> retained_split(
      const std::filesystem::path& key, const std::filesystem::path& path,
      common::concurrency::CancellationObservation);
  /// Indexes retained admissions by canonical source root.
  std::map<std::filesystem::path, Root> roots_;
};

/// Resolve the selected compiled source by path and return its validated logical header.
[[nodiscard]] FileHeader read_compiled_header(const std::string& path);

/// Require projection binding presence to agree with the file version and expose its exact bytes.
inline std::span<const std::byte> compiled_binding_bytes(const FileHeader& header,
                                                         const ProjectionBinding* binding) {
  if ((header.version == kProjectionVersion) != (binding != nullptr))
    throw std::runtime_error("compiled binding differs from file format");
  return binding ? std::as_bytes(std::span{binding, 1}) : std::span<const std::byte>{};
}

/// Validate metadata extents and write the header, catalog and optional binding in order.
inline void write_compiled_header(const common::io::FileHandle& file, const FileHeader& header,
                                  std::span<const std::byte> catalog,
                                  const ProjectionBinding* binding = nullptr) {
  validate_compiled_header(header);
  if (catalog.size() != header.catalog_bytes)
    throw std::runtime_error("compiled catalog write extent differs");
  const auto bytes = compiled_binding_bytes(header, binding);
  /// Describes each borrowed byte range submitted in the metadata vector write.
  using Span = common::io::FileHandle::WriteSpan;
  const std::array spans{Span{&header, sizeof(header)}, Span{catalog.data(), catalog.size()},
                         Span{bytes.data(), bytes.size()}};
  file.pwritev_all(spans, 0);
}

/// Sample cancellation every 4096 iterations and throw when validation should stop.
inline void throw_if_compiled_validation_cancelled(
    const size_t index, mmltk::common::concurrency::CancellationObservation cancel_requested) {
  if ((index & 4095U) == 0U && cancel_requested.requested()) {
    throw std::runtime_error("dataset compilation cancelled");
  }
}

/// Recompute section boundaries and require a consistent index extent and total file size.
inline FileLayout validate_compiled_file_sections(const FileHeader& header, size_t file_size) {
  validate_compiled_header(header);
  auto layout = compute_file_layout(
      header.num_slots,
      common::math::checked_cast<size_t>(header.image_stride, "image stride overflow"),
      header.catalog_bytes, header.version);
  if (header.total_file_size != file_size || header.data_offset != layout.data_offset ||
      header.index_offset < layout.index_offset || header.index_offset % sizeof(RLEPair) ||
      header.index_offset > file_size || file_size - header.index_offset != layout.index_size)
    throw std::runtime_error("compiled index layout or file size is invalid");
  layout.index_offset = header.index_offset;
  layout.total_size = file_size;
  layout.max_label_bytes = header.max_label_bytes;
  return layout;
}

/// Read back staged metadata and compare it with the expected header, catalog and binding.
inline void verify_compiled_metadata(const common::io::FileHandle& file, const FileHeader& expected,
                                     std::span<const std::byte> catalog,
                                     const ProjectionBinding* binding = nullptr) {
  const auto persisted = read_compiled_header(file);
  const auto layout = validate_compiled_file_sections(persisted, file.size());
  if (std::memcmp(&persisted, &expected, sizeof(expected)) ||
      catalog.size() != persisted.catalog_bytes)
    throw std::runtime_error("staged compiled metadata differs");
  std::array<std::byte, PAGE_SIZE> buffer;
  const auto verify = [&](std::span<const std::byte> bytes, size_t offset, const char* error) {
    while (!bytes.empty()) {
      const auto count = std::min(bytes.size(), buffer.size());
      file.pread_all(buffer.data(), count, offset);
      if (std::memcmp(buffer.data(), bytes.data(), count))
        throw std::runtime_error(error);
      bytes = bytes.subspan(count);
      offset += count;
    }
  };
  verify(catalog, sizeof(expected), "staged compiled catalog differs");
  verify(compiled_binding_bytes(persisted, binding), layout.binding_offset,
         "staged compiled binding differs");
}

/// Centralizes producer checks for compiled records before publication to trusting readers.
class CompiledRecordChecks final {
public:
  /// Require the image's annotation counts and recorded sizes to fit header bounds.
  static void metadata(const ImageEntry& entry, const FileHeader& header,
                       std::size_t position = 0) {
    image(entry, position);
    if (!entry.eligible() || entry.num_instances > header.max_instances_per_image ||
        annotation_layout(entry.num_instances, entry.num_runs).used_bytes > entry.label_bytes ||
        entry.label_bytes % sizeof(RLEPair))
      throw std::runtime_error("compiled annotation counts differ at slot " +
                               std::to_string(position));
  }

  /// Validate source dimensions, reserved bytes and benchmark image identity.
  static void image(const ImageEntry& entry, std::size_t position = 0) {
    if (!entry.original_width || !entry.original_height || entry.has_source_image_id > 1U ||
        entry.source > AnnotationSource::CoconutObjects365V2 ||
        (!entry.has_source_image_id && entry.source_image_id) ||
        !std::ranges::all_of(entry._reserved, [](auto value) { return value == 0; }))
      throw std::runtime_error("compiled original image dimensions are invalid at image " +
                               std::to_string(position));
    if (entry.source != AnnotationSource::Generic && entry.has_source_image_id != 1U)
      throw std::runtime_error("compiled benchmark image lacks source identity");
  }

  /// Check class, annotation provenance and run offsets and return the next expected run byte
  /// position.
  [[nodiscard]] static std::size_t label(const PackedInstance& instance, std::uint32_t classes,
                                         std::size_t rle_bytes, std::size_t expected,
                                         AnnotationSource source, std::size_t position = 0) {
    if (instance.class_id >= classes)
      throw std::runtime_error("compiled instance class id is out of bounds at label " +
                               std::to_string(position));
    if (!std::isfinite(instance.bbox_x1) || !std::isfinite(instance.bbox_y1) ||
        !std::isfinite(instance.bbox_x2) || !std::isfinite(instance.bbox_y2) ||
        instance.bbox_x2 <= instance.bbox_x1 || instance.bbox_y2 <= instance.bbox_y1 ||
        !std::isfinite(instance.original_area) || instance.original_area < 0.0 ||
        (instance.flags & ~kAnnotationFlags) || (!instance.has_mask() && instance.mask_rle_pairs) ||
        (!instance.has_annotation_id() && instance.annotation_id) ||
        (!instance.has_source_category() && instance.source_category_id))
      throw std::runtime_error("compiled instance annotation metadata is invalid at label " +
                               std::to_string(position));
    if (!instance.has_complete_source_ordinal() && source != AnnotationSource::CoconutCoco &&
        source != AnnotationSource::CoconutObjects365V1 &&
        source != AnnotationSource::CoconutObjects365V2)
      throw std::runtime_error("incomplete source ordinal outside COCONut at label " +
                               std::to_string(position));
    if (source != AnnotationSource::Generic) {
      if (!instance.has_source_category())
        throw std::runtime_error("compiled benchmark annotation lacks source category");
      if (source == AnnotationSource::OpenImages &&
          !valid_open_images_category(instance.source_category_id))
        throw std::runtime_error("invalid compiled Open Images source category");
    }
    if (instance.mask_rle_offset != expected || instance.mask_rle_offset % sizeof(RLEPair))
      throw std::runtime_error("compiled instance RLE metadata is invalid at label " +
                               std::to_string(position));
    const auto bytes = std::size_t{instance.mask_rle_pairs} * sizeof(RLEPair);
    if (expected > rle_bytes || bytes > rle_bytes - expected)
      throw std::runtime_error("compiled instance RLE span is out of bounds at label " +
                               std::to_string(position));
    return expected + bytes;
  }

  /// Validate the next mask interval against the previous end and pixel extent and return its end.
  [[nodiscard]] static std::size_t run(const RLEPair& pair, std::size_t previous_end,
                                       std::size_t pixels, std::size_t label = 0,
                                       std::size_t position = 0) {
    const auto end = common::types::ordered_run_end(pair.start, pair.length, previous_end, pixels);
    if (!end)
      throw std::runtime_error("compiled RLE run is invalid at label " + std::to_string(label) +
                               ", pair " + std::to_string(position));
    return *end;
  }
};

/// Check all local annotation spans and mask runs for one image and return whether masks are
/// present.
[[nodiscard]] inline bool admit_compiled_annotations(
    const ImageEntry& entry, ImageAnnotations annotations, const FileHeader& header,
    std::size_t slot = 0, mmltk::common::concurrency::CancellationObservation cancellation = {}) {
  CompiledRecordChecks::metadata(entry, header, slot);
  if (annotations.labels.size() != entry.num_instances || annotations.runs.size() != entry.num_runs)
    throw std::runtime_error("compiled annotation counts differ at slot " + std::to_string(slot));
  const auto pixels = mmltk::common::math::checked_multiply<std::size_t>(
      header.image_width, header.image_height, "compiled mask size overflow");
  const auto extent =
      annotation_layout(entry.num_instances, entry.num_runs, annotations.joints.size());
  if (entry.label_bytes != extent.used_bytes)
    throw std::runtime_error("compiled joint extent differs");
  annotations.validate_joints();
  std::size_t consumed = 0;
  bool masks = false;
  for (std::size_t i = 0; i < annotations.labels.size(); ++i) {
    throw_if_compiled_validation_cancelled(i, cancellation);
    const auto& label = annotations.labels[i];
    const auto end = CompiledRecordChecks::label(
        label, header.num_classes, annotations.runs.size_bytes(), consumed, entry.source, i);
    masks = masks || label.has_mask();
    std::size_t previous_end = 0;
    for (; consumed < end; consumed += sizeof(RLEPair)) {
      throw_if_compiled_validation_cancelled(consumed / sizeof(RLEPair), cancellation);
      previous_end = CompiledRecordChecks::run(annotations.runs[consumed / sizeof(RLEPair)],
                                               previous_end, pixels, i, consumed / sizeof(RLEPair));
    }
  }
  if (consumed != annotations.runs.size_bytes())
    throw std::runtime_error("compiled image has unreferenced mask runs");
  return masks;
}

/// Derive a checked annotation extent and include the source image identity in failures.
inline void set_annotation_extent(ImageEntry& entry, std::size_t labels, std::size_t runs,
                                  std::string_view identity, std::size_t joints = 0) {
  try {
    const auto payload = annotation_layout(labels, runs, joints);
    entry.num_instances = mmltk::common::math::checked_cast<std::uint16_t>(
        labels, "compiled instance count overflow");
    entry.num_runs =
        mmltk::common::math::checked_cast<std::uint32_t>(runs, "compiled run count overflow");
    entry.label_bytes = mmltk::common::math::checked_cast<std::uint32_t>(
        payload.used_bytes, "compiled label size overflow");
  } catch (const std::exception& error) {
    throw std::runtime_error("image " + std::string(identity) + ": " + error.what());
  }
}

/// Adjust source ordinals in bounded batches of supplied or existing records without touching mask
/// runs or pixels.
inline void write_compiled_label_ordinals(const mmltk::common::io::FileHandle& file,
                                          std::size_t offset, std::size_t count,
                                          std::span<const PackedInstance> source,
                                          std::uint64_t base, bool incomplete = false) {
  if (!source.empty() && source.size() != count)
    throw std::invalid_argument("compiled ordinal source extent differs");
  std::array<PackedInstance, 256> records;
  for (std::size_t first = 0; first < count;) {
    const auto size = std::min(records.size(), count - first);
    const auto bytes = size * sizeof(PackedInstance);
    const auto position = mmltk::common::math::checked_add(
        offset,
        mmltk::common::math::checked_multiply(first, sizeof(PackedInstance),
                                              "compiled ordinal record extent overflow"),
        "compiled ordinal record offset overflow");
    if (source.empty())
      file.pread_all(records.data(), bytes, position);
    else
      std::memcpy(records.data(), source.data() + first, bytes);
    for (auto& record : std::span(records).first(size)) {
      record.source_ordinal = mmltk::common::math::checked_add(record.source_ordinal, base,
                                                               "benchmark source ordinal overflow");
      if (incomplete)
        record.flags |= kAnnotationOrdinalIncomplete;
    }
    file.pwrite_all(records.data(), bytes, position);
    first += size;
  }
}

/// Validate the annotation extent and write packed labels, runs and any joint extension to storage.
inline void write_compiled_annotations(const mmltk::common::io::FileHandle& file,
                                       const ImageEntry& entry, ImageAnnotations annotations,
                                       std::uint64_t ordinal_base = 0) {
  const auto payload =
      annotation_layout(entry.num_instances, entry.num_runs, annotations.joints.size());
  if (annotations.labels.size() != entry.num_instances ||
      annotations.runs.size() != entry.num_runs || entry.label_bytes != payload.used_bytes)
    throw std::runtime_error("compiled annotation write extent differs");
  annotations.validate_joints();
  if (!entry.label_bytes)
    return;
  const auto offset = entry.label_offset;
  const std::uint64_t zero = 0;
  if (ordinal_base)
    write_compiled_label_ordinals(file, offset, annotations.labels.size(), annotations.labels,
                                  ordinal_base);
  const std::array spans{
    mmltk::common::io::FileHandle::WriteSpan{annotations.labels.data(),
                                             ordinal_base ? 0 : annotations.labels.size_bytes()},
    mmltk::common::io::FileHandle::WriteSpan{&zero,
                                             payload.run_offset - annotations.labels.size_bytes()},
    mmltk::common::io::FileHandle::WriteSpan{annotations.runs.data(),
                                             annotations.runs.size_bytes()}};
  file.pwritev_all(spans, offset + (ordinal_base ? annotations.labels.size_bytes() : 0));
  if (!annotations.joints.empty()) {
    const PackedJointHeader joints{
      1, common::math::checked_cast<std::uint32_t>(annotations.joints.size(),
                                                   "compiled joint count overflow")};
    const auto end = payload.joint_offset + annotations.joints.size_bytes();
    const std::array joint_writes{
      common::io::FileHandle::WriteSpan{&joints, sizeof(joints)},
      common::io::FileHandle::WriteSpan{annotations.joint_spans.data(),
                                        annotations.joint_spans.size_bytes()},
      common::io::FileHandle::WriteSpan{annotations.joints.data(), annotations.joints.size_bytes()},
      common::io::FileHandle::WriteSpan{&zero, payload.used_bytes - end}};
    file.pwritev_all(joint_writes, offset + payload.joint_span_offset - sizeof(joints));
  }
}

/// Extract ordered names and reject empty or unterminated entries in the fixed header.
inline std::vector<std::string> compiled_class_names(const FileHeader& header) {
  std::vector<std::string> names;
  names.reserve(header.num_classes);
  for (std::uint32_t index = 0U; index < header.num_classes; ++index) {
    const auto& stored_name = header.class_names[index];
    const std::size_t length = ::strnlen(stored_name.data(), stored_name.size());
    if (length == 0U || length == stored_name.size()) {
      throw std::runtime_error(
          "compiled file contains an empty or unterminated class name at index " +
          std::to_string(index));
    }
    std::string name(stored_name.data(), length);
    names.push_back(std::move(name));
  }
  return names;
}

/// Decode the exact catalog region and check names against the header, using header names alone
/// when absent.
inline catalog::ClassCatalog compiled_class_catalog(const FileHeader& header,
                                                    std::span<const std::byte> region) {
  if (!header.catalog_bytes)
    return catalog::ClassCatalog(compiled_class_names(header), COMPILED_CLASS_NAME_CAPACITY);
  if (region.size() != header.catalog_bytes)
    throw std::runtime_error("compiled catalog extent differs");
  auto result = decode_compiled_catalog(region);
  const auto names = compiled_class_names(header);
  if (!std::ranges::equal(result.names(), names))
    throw std::runtime_error("compiled catalog names differ from header");
  return result;
}

/// Read the declared catalog bytes immediately following the header and validate the resulting
/// class inventory.
inline catalog::ClassCatalog read_compiled_catalog(const common::io::FileHandle& file,
                                                   const FileHeader& header) {
  std::vector<std::byte> bytes(header.catalog_bytes);
  if (!bytes.empty())
    file.pread_all(bytes.data(), bytes.size(), sizeof(FileHeader));
  return compiled_class_catalog(header, bytes);
}

/// Inspect a compiled dataset by path and return header and catalog facts.
[[nodiscard]] CompiledDatasetInfo inspect_compiled_dataset(const std::filesystem::path& path);
}  // namespace mmltk::backend::data
