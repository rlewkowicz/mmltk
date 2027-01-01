module;
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
#include <span>
#include <vector>
#include "backend/data/compiled/compiled_format.h"
#include "augmentation_plan.h"
#include "gpu_augment_types.h"
/// Exports preview annotations derived from the same spatial plans used by training.
export module mmltk.backend.models.rfdetr.augmentation.augmentation_metadata;

export namespace mmltk::backend::models::rfdetr {
/// Carries one visible preview target and the sampling information for drawing its mask.
struct AugmentationPreviewAnnotation {
  /// Original instance position before culling, or the original source count for the appended
  /// donor.
  std::size_t source_ordinal = 0U;
  /// Surviving target area measured in output pixels.
  float visible_area_pixels = 0;
  /// Final pixel exclusions shared with the rendered image.
  AugmentationSpatialErasure erasure;
  /// Normalized visible detection edges in left, top, right, bottom order.
  std::array<float, 4> box_xyxy{};
  /// Normalized region in which to sample the transformed mask.
  std::array<float, 4> mask_bounds{};
  /// Distinguishes an annotated mask, including an empty one, from a box-only target.
  bool mask_present = false;
  /// Maps normalized preview coordinates back into the instance image.
  std::array<float, kAugmentationTransformSize> inverse = kIdentityAugmentationTransform;
  /// Maps preview coordinates into the donor when checking coverage of a source instance.
  std::array<float, kAugmentationTransformSize> occluder_inverse = kIdentityAugmentationTransform;
  /// Byte offset of the original mask in the corresponding run storage.
  decltype(mmltk::backend::data::PackedInstance::mask_rle_offset) mask_rle_offset = 0U;
  /// Number of original run pairs starting at the mask offset.
  std::uint16_t mask_rle_pairs = 0U;
  /// Compiled category used to label the preview target.
  std::uint16_t class_id = 0U;
  /// Position of the appended donor in the culled output, or minus one without a covering target.
  std::int32_t occluder_index = -1;
};

/// Replaces the output with surviving sources followed by any visible donor. Rejects missing
/// required donors and source masks beyond host storage.
void build_augmentation_preview_annotations(
    std::span<const mmltk::backend::data::PackedInstance> source_instances,
    const mmltk::backend::data::PackedInstance* donor_instance, const AugmentationImagePlan* plan,
    int image_width, int image_height, std::vector<AugmentationPreviewAnnotation>& output,
    std::span<const mmltk::backend::data::RLEPair> source_runs = {});
}  // namespace mmltk::backend::models::rfdetr
