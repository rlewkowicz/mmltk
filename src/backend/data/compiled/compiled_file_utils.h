#pragma once
#include <memory>
#include <map>
#include <expected>
#include <system_error>
#include "src/common/io/file_digest.h"
#include <array>
#include <cmath>
#include <algorithm>
#include <atomic>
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
#include "src/common/types/cancellation_observation.h"
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/data/compiled/compiled_file_layout.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/common/io/file_memory.h"
#include "src/common/math/checked_arithmetic.h"
namespace mmltk::backend::data {
struct CompiledDatasetInfo {
 CompiledDatasetInfo() = default;
 CompiledDatasetInfo(std::filesystem::path source, const FileHeader& header, std::shared_ptr<const catalog::ClassCatalog> classes)
     : path(std::move(source)),
       image_count(header.num_images),
       width(header.image_width),
       height(header.image_height),
       channels(header.channels),
       max_instances_per_image(header.max_instances_per_image),
       class_catalog(std::move(classes)) {}
 std::filesystem::path path;
 std::uint32_t image_count = 0;
 std::uint32_t width = 0;
 std::uint32_t height = 0;
 std::uint32_t channels = 0;
 std::uint32_t max_instances_per_image = 0;
 std::shared_ptr<const catalog::ClassCatalog> class_catalog;
 [[nodiscard]] std::span<const std::string> class_names() const noexcept { return class_catalog ? class_catalog->names() : std::span<const std::string>{}; }
};
inline void validate_compiled_header(const FileHeader& header) {
 if (header.magic != MAGIC) { throw std::runtime_error("Bad magic in compiled file"); }
 if (header.version != FORMAT_VERSION) {
  throw std::runtime_error("compiled dataset format " + std::to_string(header.version) + " is unsupported; expected format " + std::to_string(FORMAT_VERSION) + "; recompile the dataset");
 }
 if ((header.catalog_version != 0 && header.catalog_version != 1) || ((header.catalog_version == 0) != (header.catalog_bytes == 0)) || header.catalog_bytes > COMPILED_CATALOG_LIMIT)
  throw std::runtime_error("invalid compiled catalog region");
 if (!std::ranges::all_of(header._reserved, [](std::uint8_t value) { return value == 0U; })) throw std::runtime_error("compiled header reserved fields are invalid");
 if (header.num_images == 0U || header.num_images > header.num_slots || header.image_width == 0U || header.image_height == 0U || header.channels == 0U) {
  throw std::runtime_error("compiled file has invalid image dimensions");
 }
 if (header.num_classes == 0U || header.num_classes > MAX_CLASSES) { throw std::runtime_error("compiled file has invalid class count"); }
 if (header.max_instances_per_image > std::numeric_limits<std::uint16_t>::max()) { throw std::runtime_error("compiled file maximum instance count exceeds the index representation"); }
 if (header.max_label_bytes % sizeof(RLEPair) || annotation_layout(header.max_instances_per_image, 0).used_bytes > header.max_label_bytes)
  throw std::runtime_error("compiled maximum label size is invalid");
 if (header.image_width > MAX_IMAGE_EXTENT || header.image_height > MAX_IMAGE_EXTENT || header.channels != 3U ||
     (header.resize_mode != mmltk::backend::imaging::resample::ImageResizeMode::Stretch && header.resize_mode != mmltk::backend::imaging::resample::ImageResizeMode::Letterbox))
  throw std::runtime_error("compiled image extent, channels or resize mode is invalid");
 const uint64_t expected_image_stride = static_cast<uint64_t>(header.image_width) * header.image_height * header.channels * sizeof(float);
 if (header.image_stride != expected_image_stride) { throw std::runtime_error("compiled file has an invalid image stride"); }
}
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
// Own the descriptor that supplied the format decision. Legacy inspection
// needs no resident index. Tensor selections borrow a complete indexed view.
class CompiledFile final {
public:
 explicit CompiledFile(const std::filesystem::path&, common::concurrency::CancellationObservation = {});
 CompiledFile(const std::filesystem::path&, common::io::FileHandle, common::concurrency::CancellationObservation = {});
 explicit CompiledFile(std::shared_ptr<const tensor::Object>);
 [[nodiscard]] static std::expected<CompiledFile, std::error_code> try_open(const std::filesystem::path&, common::concurrency::CancellationObservation = {});
 // Scoped file selection authenticates only the opened coordinator and names.
 [[nodiscard]] static bool is_tensor_split(const std::filesystem::path&, common::io::FileHandle);
 [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
 [[nodiscard]] const common::io::FileSnapshot& snapshot() const noexcept { return snapshot_; }
 [[nodiscard]] const common::io::FileHandle& file() const noexcept;
 [[nodiscard]] const std::shared_ptr<const tensor::Object>& object() const noexcept { return object_; }
 [[nodiscard]] FileHeader header() const;
 [[nodiscard]] CompiledDatasetInfo inspect() const;
 void require_unchanged() const;

private:
 friend class CompiledDataset;
 std::filesystem::path path_;
 common::io::FileHandle legacy_;
 common::io::FileSnapshot snapshot_;
 std::shared_ptr<const tensor::Object> object_;
};
// Retain each named root for this inspection or admission, including when
// another independently selected root intervenes between two of its splits.
class CompiledSources final {
public:
 [[nodiscard]] std::vector<std::filesystem::path> enumerate(const std::filesystem::path& root, common::concurrency::CancellationObservation = {}, std::size_t limit = 3);
 [[nodiscard]] CompiledFile select(const std::filesystem::path&, common::concurrency::CancellationObservation = {});
 void require_unchanged() const;

private:
 struct Root {
  std::shared_ptr<const tensor::LiveManifest> live;
  std::shared_ptr<const tensor::Object> indexed;
  std::vector<std::filesystem::path> aliases{};
  void retain(const std::filesystem::path& split);
  void verify_aliases() const;
 };
 std::map<std::filesystem::path, Root> roots_;
};
[[nodiscard]] FileHeader read_compiled_header(const std::string& path);
inline void write_compiled_header(const common::io::FileHandle& file, const FileHeader& header, std::span<const std::byte> catalog) {
 validate_compiled_header(header);
 if (header.version != FORMAT_VERSION || catalog.size() != header.catalog_bytes) throw std::runtime_error("compiled catalog write extent differs");
 const std::array spans{common::io::FileHandle::WriteSpan{&header, sizeof(header)}, common::io::FileHandle::WriteSpan{catalog.data(), catalog.size()}};
 file.pwritev_all(spans, 0);
}
// Aborts compiled-file validation loops when cancellation is requested; the flag is sampled every
// 4096 iterations so hot loops stay cheap.
inline void throw_if_compiled_validation_cancelled(const size_t index, mmltk::common::concurrency::CancellationObservation cancel_requested) {
 if ((index & 4095U) == 0U && cancel_requested.requested()) { throw std::runtime_error("dataset compilation cancelled"); }
}
inline FileLayout validate_compiled_file_sections(const FileHeader& header, size_t file_size) {
 validate_compiled_header(header);
 auto layout = compute_file_layout(header.num_slots, common::math::checked_cast<size_t>(header.image_stride, "image stride overflow"), header.catalog_bytes);
 if (header.total_file_size != file_size || header.data_offset != layout.data_offset || header.index_offset < layout.index_offset || header.index_offset % sizeof(RLEPair) ||
     header.index_offset > file_size || file_size - header.index_offset != layout.index_size)
  throw std::runtime_error("compiled index layout or file size is invalid");
 layout.index_offset = header.index_offset;
 layout.total_size = file_size;
 layout.max_label_bytes = header.max_label_bytes;
 return layout;
}
inline void verify_compiled_metadata(const common::io::FileHandle& file, const FileHeader& expected, std::span<const std::byte> catalog) {
 const auto persisted = read_compiled_header(file);
 (void)validate_compiled_file_sections(persisted, file.size());
 if (std::memcmp(&persisted, &expected, sizeof(expected)) || catalog.size() != persisted.catalog_bytes) throw std::runtime_error("staged compiled metadata differs");
 std::array<std::byte, PAGE_SIZE> buffer;
 for (size_t offset = 0; offset < catalog.size();) {
  const auto count = std::min(catalog.size() - offset, buffer.size());
  file.pread_all(buffer.data(), count, sizeof(expected) + offset);
  if (std::memcmp(buffer.data(), catalog.data() + offset, count)) throw std::runtime_error("staged compiled catalog differs");
  offset += count;
 }
}
// Producers check fields while copying/encoding. Readers trust published data.
class CompiledRecordChecks final {
public:
 static void metadata(const ImageEntry& entry, const FileHeader& header, std::size_t position = 0) {
  image(entry, position);
  if (!entry.eligible() || entry.num_instances > header.max_instances_per_image || annotation_layout(entry.num_instances, entry.num_runs).used_bytes > entry.label_bytes ||
      entry.label_bytes % sizeof(RLEPair))
   throw std::runtime_error("compiled annotation counts differ at slot " + std::to_string(position));
 }
 static void image(const ImageEntry& entry, std::size_t position = 0) {
  if (!entry.original_width || !entry.original_height || entry.has_source_image_id > 1U || entry.source > AnnotationSource::CoconutObjects365V2 ||
      (!entry.has_source_image_id && entry.source_image_id) || !std::ranges::all_of(entry._reserved, [](auto value) { return value == 0; }))
   throw std::runtime_error("compiled original image dimensions are invalid at image " + std::to_string(position));
  if (entry.source != AnnotationSource::Generic && entry.has_source_image_id != 1U) throw std::runtime_error("compiled benchmark image lacks source identity");
 }
 [[nodiscard]] static std::size_t label(const PackedInstance& instance, std::uint32_t classes, std::size_t rle_bytes, std::size_t expected, AnnotationSource source, std::size_t position = 0) {
  if (instance.class_id >= classes) throw std::runtime_error("compiled instance class id is out of bounds at label " + std::to_string(position));
  if (!std::isfinite(instance.bbox_x1) || !std::isfinite(instance.bbox_y1) || !std::isfinite(instance.bbox_x2) || !std::isfinite(instance.bbox_y2) || instance.bbox_x2 <= instance.bbox_x1 ||
      instance.bbox_y2 <= instance.bbox_y1 || !std::isfinite(instance.original_area) || instance.original_area < 0.0 || (instance.flags & ~kAnnotationFlags) ||
      (!instance.has_mask() && instance.mask_rle_pairs) || (!instance.has_annotation_id() && instance.annotation_id) || (!instance.has_source_category() && instance.source_category_id))
   throw std::runtime_error("compiled instance annotation metadata is invalid at label " + std::to_string(position));
  if (!instance.has_complete_source_ordinal() && source != AnnotationSource::CoconutCoco && source != AnnotationSource::CoconutObjects365V1 && source != AnnotationSource::CoconutObjects365V2)
   throw std::runtime_error("incomplete source ordinal outside COCONut at label " + std::to_string(position));
  if (source != AnnotationSource::Generic) {
   if (!instance.has_source_category()) throw std::runtime_error("compiled benchmark annotation lacks source category");
   if (source == AnnotationSource::OpenImages && !valid_open_images_category(instance.source_category_id)) throw std::runtime_error("invalid compiled Open Images source category");
  }
  if (instance.mask_rle_offset != expected || instance.mask_rle_offset % sizeof(RLEPair)) throw std::runtime_error("compiled instance RLE metadata is invalid at label " + std::to_string(position));
  const auto bytes = std::size_t{instance.mask_rle_pairs} * sizeof(RLEPair);
  if (expected > rle_bytes || bytes > rle_bytes - expected) throw std::runtime_error("compiled instance RLE span is out of bounds at label " + std::to_string(position));
  return expected + bytes;
 }
 [[nodiscard]] static std::size_t run(const RLEPair& pair, std::size_t previous_end, std::size_t pixels, std::size_t label = 0, std::size_t position = 0) {
  if (!pair.length || pair.start < previous_end || pair.start > pixels || pair.length > pixels - pair.start)
   throw std::runtime_error("compiled RLE run is invalid at label " + std::to_string(label) + ", pair " + std::to_string(position));
  return std::size_t{pair.start} + pair.length;
 }
};
// Producers check each per-image payload before publication, with local run offsets.
[[nodiscard]] inline bool admit_compiled_annotations(
 const ImageEntry& entry, ImageAnnotations annotations, const FileHeader& header, std::size_t slot = 0, mmltk::common::concurrency::CancellationObservation cancellation = {}) {
 CompiledRecordChecks::metadata(entry, header, slot);
 if (annotations.labels.size() != entry.num_instances || annotations.runs.size() != entry.num_runs) throw std::runtime_error("compiled annotation counts differ at slot " + std::to_string(slot));
 const auto pixels = mmltk::common::math::checked_multiply<std::size_t>(header.image_width, header.image_height, "compiled mask size overflow");
 const auto extent = annotation_layout(entry.num_instances, entry.num_runs, annotations.joints.size());
 if (entry.label_bytes != extent.used_bytes) throw std::runtime_error("compiled joint extent differs");
 annotations.validate_joints();
 std::size_t consumed = 0;
 bool masks = false;
 for (std::size_t i = 0; i < annotations.labels.size(); ++i) {
  throw_if_compiled_validation_cancelled(i, cancellation);
  const auto& label = annotations.labels[i];
  const auto end = CompiledRecordChecks::label(label, header.num_classes, annotations.runs.size_bytes(), consumed, entry.source, i);
  masks = masks || label.has_mask();
  std::size_t previous_end = 0;
  for (; consumed < end; consumed += sizeof(RLEPair)) {
   throw_if_compiled_validation_cancelled(consumed / sizeof(RLEPair), cancellation);
   previous_end = CompiledRecordChecks::run(annotations.runs[consumed / sizeof(RLEPair)], previous_end, pixels, i, consumed / sizeof(RLEPair));
  }
 }
 if (consumed != annotations.runs.size_bytes()) throw std::runtime_error("compiled image has unreferenced mask runs");
 return masks;
}
inline void set_annotation_extent(ImageEntry& entry, std::size_t labels, std::size_t runs, std::string_view identity, std::size_t joints = 0) {
 try {
  const auto payload = annotation_layout(labels, runs, joints);
  entry.num_instances = mmltk::common::math::checked_cast<std::uint16_t>(labels, "compiled instance count overflow");
  entry.num_runs = mmltk::common::math::checked_cast<std::uint32_t>(runs, "compiled run count overflow");
  entry.label_bytes = mmltk::common::math::checked_cast<std::uint32_t>(payload.used_bytes, "compiled label size overflow");
 } catch (const std::exception& error) { throw std::runtime_error("image " + std::string(identity) + ": " + error.what()); }
}
// A bounded used-record transform serves new writes and provenance settlement.
// Empty source reads existing records; neither path touches mask runs or pixels.
inline void write_compiled_label_ordinals(
 const mmltk::common::io::FileHandle& file, std::size_t offset, std::size_t count, std::span<const PackedInstance> source, std::uint64_t base, bool incomplete = false) {
 if (!source.empty() && source.size() != count) throw std::invalid_argument("compiled ordinal source extent differs");
 std::array<PackedInstance, 256> records;
 for (std::size_t first = 0; first < count;) {
  const auto size = std::min(records.size(), count - first);
  const auto bytes = size * sizeof(PackedInstance);
  const auto position =
   mmltk::common::math::checked_add(offset, mmltk::common::math::checked_multiply(first, sizeof(PackedInstance), "compiled ordinal record extent overflow"), "compiled ordinal record offset overflow");
  if (source.empty())
   file.pread_all(records.data(), bytes, position);
  else
   std::memcpy(records.data(), source.data() + first, bytes);
  for (auto& record : std::span(records).first(size)) {
   record.source_ordinal = mmltk::common::math::checked_add(record.source_ordinal, base, "benchmark source ordinal overflow");
   if (incomplete) record.flags |= kAnnotationOrdinalIncomplete;
  }
  file.pwrite_all(records.data(), bytes, position);
  first += size;
 }
}
inline void write_compiled_annotations(const mmltk::common::io::FileHandle& file, const ImageEntry& entry, ImageAnnotations annotations, std::uint64_t ordinal_base = 0) {
 const auto payload = annotation_layout(entry.num_instances, entry.num_runs, annotations.joints.size());
 if (annotations.labels.size() != entry.num_instances || annotations.runs.size() != entry.num_runs || entry.label_bytes != payload.used_bytes)
  throw std::runtime_error("compiled annotation write extent differs");
 annotations.validate_joints();
 if (!entry.label_bytes) return;
 const auto offset = entry.label_offset;
 const std::uint64_t zero = 0;
 if (ordinal_base) write_compiled_label_ordinals(file, offset, annotations.labels.size(), annotations.labels, ordinal_base);
 const std::array spans{
  mmltk::common::io::FileHandle::WriteSpan{annotations.labels.data(), ordinal_base ? 0 : annotations.labels.size_bytes()},
  mmltk::common::io::FileHandle::WriteSpan{&zero, payload.run_offset - annotations.labels.size_bytes()},
  mmltk::common::io::FileHandle::WriteSpan{annotations.runs.data(), annotations.runs.size_bytes()}
 };
 file.pwritev_all(spans, offset + (ordinal_base ? annotations.labels.size_bytes() : 0));
 if (!annotations.joints.empty()) {
  const PackedJointHeader joints{1, common::math::checked_cast<std::uint32_t>(annotations.joints.size(), "compiled joint count overflow")};
  const auto end = payload.joint_offset + annotations.joints.size_bytes();
  const std::array joint_writes{
   common::io::FileHandle::WriteSpan{&joints, sizeof(joints)}, common::io::FileHandle::WriteSpan{annotations.joint_spans.data(), annotations.joint_spans.size_bytes()},
   common::io::FileHandle::WriteSpan{annotations.joints.data(), annotations.joints.size_bytes()}, common::io::FileHandle::WriteSpan{&zero, payload.used_bytes - end}
  };
  file.pwritev_all(joint_writes, offset + payload.joint_span_offset - sizeof(joints));
 }
}
inline std::vector<std::string> compiled_class_names(const FileHeader& header) {
 std::vector<std::string> names;
 names.reserve(header.num_classes);
 for (std::uint32_t index = 0U; index < header.num_classes; ++index) {
  const auto& stored_name = header.class_names[index];
  const std::size_t length = ::strnlen(stored_name.data(), stored_name.size());
  if (length == 0U || length == stored_name.size()) { throw std::runtime_error("compiled file contains an empty or unterminated class name at index " + std::to_string(index)); }
  std::string name(stored_name.data(), length);
  names.push_back(std::move(name));
 }
 return names;
}
inline catalog::ClassCatalog compiled_class_catalog(const FileHeader& header, std::span<const std::byte> region) {
 if (!header.catalog_bytes) return catalog::ClassCatalog(compiled_class_names(header), COMPILED_CLASS_NAME_CAPACITY);
 if (region.size() != header.catalog_bytes) throw std::runtime_error("compiled catalog extent differs");
 auto result = decode_compiled_catalog(region);
 const auto names = compiled_class_names(header);
 if (!std::ranges::equal(result.names(), names)) throw std::runtime_error("compiled catalog names differ from header");
 return result;
}
inline catalog::ClassCatalog read_compiled_catalog(const common::io::FileHandle& file, const FileHeader& header) {
 std::vector<std::byte> bytes(header.catalog_bytes);
 if (!bytes.empty()) file.pread_all(bytes.data(), bytes.size(), sizeof(FileHeader));
 return compiled_class_catalog(header, bytes);
}
[[nodiscard]] CompiledDatasetInfo inspect_compiled_dataset(const std::filesystem::path& path);
}  // namespace mmltk::backend::data
