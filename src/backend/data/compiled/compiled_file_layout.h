#pragma once
#include <memory>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/data/compiled/compiled_format.h"
namespace mmltk::backend::data {
struct FileHeaderInputs {
 uint32_t num_images = 0;
 uint32_t width = 0;
 uint32_t height = 0;
 uint32_t channels = 0;
 uint32_t max_instances_per_image = 0;
 size_t image_stride = 0;
 mmltk::backend::imaging::resample::ImageResizeMode resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
};
// The tail index follows the reserved payload extents. Only writers allocate addresses.
struct FileLayout {
 std::uint32_t num_slots = 0;
 size_t image_stride = 0;
 size_t max_label_bytes = 0;
 size_t catalog_bytes = 0;
 size_t data_offset = 0;
 size_t index_size = 0;
 size_t index_offset = 0;
 size_t total_size = 0;
 void set_slot_count(std::uint32_t);
 [[nodiscard]] size_t reserve_extent(size_t bytes, size_t alignment);
 [[nodiscard]] size_t dense_pixel_offset(std::uint32_t slot) const;
 void assign_labels(ImageEntry&);
 [[nodiscard]] size_t checked_pixel_offset(const ImageEntry&) const;
 [[nodiscard]] size_t checked_label_offset(const ImageEntry&) const;
 void check_data_extent(std::uint64_t offset, size_t bytes, size_t alignment) const;
};
struct AnnotationLayout {
 size_t run_offset = 0;
 size_t joint_span_offset = 0;
 size_t joint_offset = 0;
 size_t used_bytes = 0;
};
struct ImageAnnotations {
 std::span<const PackedInstance> labels;
 std::span<const RLEPair> runs;
 std::span<const PackedJointSpan> joint_spans{};
 std::span<const PackedKeypoint> joints{};
 // Explicit CPU control reads on non-mappable raw members own just this row.
 std::shared_ptr<const void> custody{};
 void validate_joints(const catalog::ClassCatalog* schema = nullptr) const;
 [[nodiscard]] std::span<const PackedKeypoint> instance_joints(std::size_t instance) const;
 [[nodiscard]] std::span<const RLEPair> instance_rle(const PackedInstance& instance) const;
};
[[nodiscard]] size_t compiled_align_up(size_t value, size_t alignment);
[[nodiscard]] AnnotationLayout annotation_layout(size_t labels, size_t runs, size_t joints = 0);
[[nodiscard]] ImageAnnotations annotation_view(const ImageEntry&, std::span<const std::byte> payload, const catalog::ClassCatalog* schema = nullptr);
[[nodiscard]] FileLayout compute_file_layout(uint32_t num_slots, size_t image_stride, size_t catalog_bytes = 0);
[[nodiscard]] FileHeader make_file_header(const FileHeaderInputs&, std::span<const std::string> class_names, const FileLayout&);
// Canonical reflected catalog encoded once at the persisted boundary.
[[nodiscard]] std::vector<std::byte> encode_compiled_catalog(const catalog::ClassCatalog&);
[[nodiscard]] catalog::ClassCatalog decode_compiled_catalog(std::span<const std::byte>);
}  // namespace mmltk::backend::data
