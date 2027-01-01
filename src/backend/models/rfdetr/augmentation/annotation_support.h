#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "common/math/deterministic_sampling.h"
#include <span>
#include "augmentation_plan.h"
#include "gpu_augment_types.h"
#include "backend/imaging/sampling.h"

/// Groups RF-DETR annotation mapping and model execution contracts.
namespace mmltk::backend::models::rfdetr {
/// Describes the surviving detection and its mask footprint after spatial effects.
struct AugmentationAnnotationSupport {
  /// Normalized left, top, right and bottom edges of the surviving detection.
  std::array<float, 4> box_xyxy{};
  /// Visible area in pixels, zero for a present but empty mask.
  float area_pixels = 0;
  /// Keeps the instance eligible even if pure resizing removes every mask pixel.
  bool present = false;
  /// Normalized bounds for sampling the transformed mask, including possible rounded edge pixels.
  std::array<float, 4> mask_bounds{};
};

/// Maps joints in compiled pixels, clearing cropped points and marking covered ones occluded.
/// Rejects incompatible geometry, schema, points or donor plans.
void map_augmentation_keypoints(std::span<const mmltk::backend::data::PackedKeypoint> source,
                                const mmltk::backend::data::catalog::ClassKeypointSchema& schema,
                                int width, int height, const AugmentationImagePlan* plan,
                                std::span<mmltk::backend::data::PackedKeypoint> destination,
                                bool donor = false);
/// Reports whether geometry, a paste or spatial erasure can alter annotation support.
[[nodiscard]] bool augmentation_changes_support(const AugmentationImagePlan* plan) noexcept;
/// Measures the pasted donor after erasure, returning empty support when no paste was admitted.
[[nodiscard]] AugmentationAnnotationSupport pasted_annotation_support(const AugmentationImagePlan*,
                                                                      int width, int height);
/// Maps a normalized box and original runs at positive image dimensions, retaining continuous
/// detection geometry unless visibility requires raster sampling.
[[nodiscard]] AugmentationAnnotationSupport resolve_augmentation_annotation_support(
    const std::array<float, 4>& source_box,
    std::span<const mmltk::backend::data::RLEPair> source_mask, int width, int height,
    const AugmentationImagePlan* plan, bool donor = false, bool mask_present = false);

/// Transforms all four normalized corners and clips their enclosing axis-aligned box to the image.
[[nodiscard]] inline std::array<float, 4> transform_augmentation_box_xyxy(
    const std::array<float, 4>& box,
    const std::array<float, kAugmentationTransformSize>& transform) noexcept {
  float minimum_x = 1.0F;
  float minimum_y = 1.0F;
  float maximum_x = 0.0F;
  float maximum_y = 0.0F;
  for (int corner = 0; corner < 4; ++corner) {
    const float x = (corner & 1) != 0 ? box[2] : box[0];
    const float y = (corner & 2) != 0 ? box[3] : box[1];
    const auto [transformed_x, transformed_y] =
        mmltk::backend::imaging::sampling::affine_point(transform.data(), x, y);
    minimum_x = std::min(minimum_x, transformed_x);
    minimum_y = std::min(minimum_y, transformed_y);
    maximum_x = std::max(maximum_x, transformed_x);
    maximum_y = std::max(maximum_y, transformed_y);
  }
  return {
    std::clamp(minimum_x, 0.0F, 1.0F),
    std::clamp(minimum_y, 0.0F, 1.0F),
    std::clamp(maximum_x, 0.0F, 1.0F),
    std::clamp(maximum_y, 0.0F, 1.0F),
  };
}

/// Multiplies the nonnegative horizontal and vertical extents in the supplied coordinate system.
[[nodiscard]] inline float augmentation_box_area(const std::array<float, 4>& box) noexcept {
  return std::max(0.0F, box[2] - box[0]) * std::max(0.0F, box[3] - box[1]);
}

/// Pairs original detection geometry with the target retained by augmentation.
struct AugmentationMappedInstance {
  /// Original packed box expressed in fractions of image width and height.
  std::array<float, 4> source_box_xyxy{};
  /// Normalized target edges after transformation and any visibility clipping.
  std::array<float, 4> output_box_xyxy{};
  /// Normalized raster envelope used to locate surviving mask samples.
  std::array<float, 4> mask_bounds{};
  /// Area of the original detection rectangle in square pixels.
  float source_area_pixels = 0.0F;
  /// Target area in pixels using mask support when supplied.
  float output_area = 0.0F;
  /// Indicates whether this instance contributes a target after culling.
  bool visible = false;
};

/// Divides packed pixel edges by the supplied positive image dimensions to obtain normalized XYXY
/// coordinates.
[[nodiscard]] inline std::array<float, 4> augmentation_instance_box(
    const mmltk::backend::data::PackedInstance& instance, int image_width, int image_height) {
  const float inverse_width = 1.0F / static_cast<float>(image_width);
  const float inverse_height = 1.0F / static_cast<float>(image_height);
  return {
    static_cast<float>(instance.bbox_x1) * inverse_width,
    static_cast<float>(instance.bbox_y1) * inverse_height,
    static_cast<float>(instance.bbox_x2) * inverse_width,
    static_cast<float>(instance.bbox_y2) * inverse_height,
  };
}

/// Applies the mapper's eligibility rules without collecting area or bounds, retaining continuous
/// box visibility under pure geometry.
[[nodiscard]] bool augmentation_instance_visible(
    const mmltk::backend::data::PackedInstance& instance, int width, int height,
    const AugmentationImagePlan* plan, std::span<const mmltk::backend::data::RLEPair> mask = {});

/// Resolves source and output geometry for a packed instance and its original mask runs.
[[nodiscard]] inline AugmentationMappedInstance map_augmentation_instance(
    const mmltk::backend::data::PackedInstance& instance, int image_width, int image_height,
    const AugmentationImagePlan* plan, std::span<const mmltk::backend::data::RLEPair> mask = {}) {
  AugmentationMappedInstance mapped;
  mapped.source_box_xyxy = augmentation_instance_box(instance, image_width, image_height);
  mapped.source_area_pixels = augmentation_box_area(mapped.source_box_xyxy) *
                              static_cast<float>(image_width) * static_cast<float>(image_height);
  const auto support = resolve_augmentation_annotation_support(
      mapped.source_box_xyxy, mask, image_width, image_height, plan, false, instance.has_mask());
  mapped.output_box_xyxy = support.box_xyxy;
  mapped.mask_bounds = support.mask_bounds;
  mapped.output_area = support.area_pixels;
  mapped.visible = support.present;
  return mapped;
}

/// Accepts the first candidate and uses a deterministic ordinal draw modulo the running count for
/// replacements.
[[nodiscard]] inline bool augmentation_reservoir_select(float choice, std::int64_t candidates,
                                                        std::int64_t ordinal) {
  if (candidates <= 1)
    return true;
  const auto key = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(choice));
  return mmltk::common::math::deterministic_mix64(
             key ^ (static_cast<std::uint64_t>(ordinal) * 0xd2b74407b1ce6e93ULL)) %
             static_cast<std::uint64_t>(candidates) ==
         0;
}
}  // namespace mmltk::backend::models::rfdetr
