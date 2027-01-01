#pragma once
#include <memory>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>
#include "backend/data/catalog/class_catalog.h"
#include "compiled_format.h"

namespace mmltk::backend::data {
/// Collects image geometry and population facts needed to construct a compiled header.
struct FileHeaderInputs {
  /// Counts images admitted into the compiled slot population.
  uint32_t num_images = 0;
  /// Gives the target image width in pixels.
  uint32_t width = 0;
  /// Gives the target image height in pixels.
  uint32_t height = 0;
  /// Counts scalar channels in each compiled pixel.
  uint32_t channels = 0;
  /// Bounds packed instances in a single image entry.
  uint32_t max_instances_per_image = 0;
  /// Specifies bytes between consecutive logical pixel rows for whole images.
  size_t image_stride = 0;
  /// Selects the spatial transform used to produce compiled images.
  mmltk::backend::imaging::resample::ImageResizeMode resize_mode =
      mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
};

/// Places the tail index after writer-reserved payload extents and supplies checked offsets for
/// readers.
struct FileLayout {
  /// Selects the conventional or projected section layout.
  std::uint32_t version = FORMAT_VERSION;
  /// Counts all slots represented in the tail index.
  std::uint32_t num_slots = 0;
  /// Gives the logical pixel payload size per image in bytes.
  size_t image_stride = 0;
  /// Bounds the largest assigned annotation row in bytes.
  size_t max_label_bytes = 0;
  /// Reserves the encoded class catalog immediately after the file header.
  size_t catalog_bytes = 0;
  /// Marks the position after the catalog for any projection binding.
  size_t binding_offset = 0;
  /// Counts the header, catalog and optional external RGB binding bytes.
  size_t metadata_bytes = 0;
  /// Identifies the aligned start of payload storage.
  size_t data_offset = 0;
  /// Measures the tail index in bytes for the current slot population.
  size_t index_size = 0;
  /// Tracks the first byte after reserved payload storage where the index begins.
  size_t index_offset = 0;
  /// Covers the compiled file through the end of its index.
  size_t total_size = 0;
  /// Recompute index and file extents for a new slot count within the resident metadata budget.
  void set_slot_count(std::uint32_t);
  /// Reserve an aligned payload region and advance the index boundary with checked arithmetic.
  [[nodiscard]] size_t reserve_extent(size_t bytes, size_t alignment);
  /// Find the byte offset for a dense pixel slot and reject an out-of-range index.
  [[nodiscard]] size_t dense_pixel_offset(std::uint32_t slot) const;
  /// Reserve aligned annotation space for a nonempty entry and update the largest row size.
  void assign_labels(ImageEntry&);
  /// Require a valid pixel extent before exposing its recorded offset.
  [[nodiscard]] size_t checked_pixel_offset(const ImageEntry&) const;
  /// Validate annotation size, alignment and empty-row conventions before returning a payload
  /// offset.
  [[nodiscard]] size_t checked_label_offset(const ImageEntry&) const;
  /// Reject misaligned or out-of-bounds ranges outside the reserved data section.
  void check_data_extent(std::uint64_t offset, size_t bytes, size_t alignment) const;
};

/// Describes the packed arrangement of labels, mask runs and any joint extension in one row.
struct AnnotationLayout {
  /// Locates the first run pair after the instance records.
  size_t run_offset = 0;
  /// Locates the per-instance joint spans within the optional extension.
  size_t joint_span_offset = 0;
  /// Locates the packed joint samples following their span table.
  size_t joint_offset = 0;
  /// Counts all bytes needed for the active annotation records.
  size_t used_bytes = 0;
};

/// Groups borrowed annotation slices with optional custody for a separately loaded row.
struct ImageAnnotations {
  /// Lists the packed instances attached to the image.
  std::span<const PackedInstance> labels;
  /// Holds the row's mask run pairs addressed by instance records.
  std::span<const RLEPair> runs;
  /// Describes each instance's range of labeled joints when present.
  std::span<const PackedJointSpan> joint_spans{};
  /// Provides the packed keypoints referenced by the joint span table.
  std::span<const PackedKeypoint> joints{};
  /// Owns just the requested annotation row for CPU reads of non-mappable raw members.
  std::shared_ptr<const void> custody{};
  /// Check joint span coverage, encoded values and optional agreement with the class schema.
  void validate_joints(const catalog::ClassCatalog* schema = nullptr) const;
  /// Borrow an instance's checked joint range or an empty span without a joint extension.
  [[nodiscard]] std::span<const PackedKeypoint> instance_joints(std::size_t instance) const;
  /// Translate an aligned mask offset and pair count into a bounded run slice.
  [[nodiscard]] std::span<const RLEPair> instance_rle(const PackedInstance& instance) const;
};

/// Round up to a power-of-two byte alignment and reject overflow.
[[nodiscard]] size_t compiled_align_up(size_t value, size_t alignment);
/// Derive packed row offsets from counts of labels, mask runs and optional joints.
[[nodiscard]] AnnotationLayout annotation_layout(size_t labels, size_t runs, size_t joints = 0);
/// Decode a borrowed annotation payload of the exact recorded size and validate joint metadata.
[[nodiscard]] ImageAnnotations annotation_view(const ImageEntry&,
                                               std::span<const std::byte> payload,
                                               const catalog::ClassCatalog* schema = nullptr);
/// Plan metadata and the index for a supported version, reserving dense pixels only for local
/// images.
[[nodiscard]] FileLayout compute_file_layout(uint32_t num_slots, size_t image_stride,
                                             size_t catalog_bytes = 0,
                                             std::uint32_t version = FORMAT_VERSION);
/// Assemble a header from supplied geometry and layout, checking population, stride, instance
/// capacity and class name bounds.
[[nodiscard]] FileHeader make_file_header(const FileHeaderInputs&,
                                          std::span<const std::string> class_names,
                                          const FileLayout&);
/// Encode the reflected ordered catalog for persistence at the compiled file boundary.
[[nodiscard]] std::vector<std::byte> encode_compiled_catalog(const catalog::ClassCatalog&);
/// Decode and validate a persisted class catalog and its optional keypoint metadata.
[[nodiscard]] catalog::ClassCatalog decode_compiled_catalog(std::span<const std::byte>);
}  // namespace mmltk::backend::data
