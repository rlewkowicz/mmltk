#include "annotation_support.h"
#include "detail/affine_inverse.h"
#include "gpu_augment_types.h"
#include "spatial_erasure.h"
#include "backend/imaging/sampling.h"
#include "backend/data/catalog/keypoint_schema.h"
#include <cmath>
#include <stdexcept>
#include <limits>

namespace mmltk::backend::models::rfdetr {
/// Uses the catalog visibility codes when mapping cropped or covered joints.
using mmltk::backend::data::catalog::KeypointVisibility;

namespace {
/// Shares normalized pixel and run sampling with image transforms.
namespace sampling = mmltk::backend::imaging::sampling;

/// Finds normalized run bounds and optionally sums the foreground lengths in pixels.
template <bool VisibilityOnly>
AugmentationAnnotationSupport mask_extent(std::span<const mmltk::backend::data::RLEPair> runs,
                                          int width, int height) {
  AugmentationAnnotationSupport support;
  support.box_xyxy = sampling::rle_support_bounds(runs, width, height);
  support.present = !runs.empty();
  if constexpr (!VisibilityOnly)
    for (const auto& run : runs)
      support.area_pixels += static_cast<float>(run.length);
  return support;
}

/// Inverse maps a normalized sample and checks the source mask or inclusive box edges.
bool contains(const std::array<float, 4>& box, std::span<const mmltk::backend::data::RLEPair> runs,
              const std::array<float, kAugmentationTransformSize>& inverse, float x, float y,
              int width, int height) {
  const auto [sx, sy] = sampling::affine_point(inverse.data(), x, y);
  if (sx < 0 || sx > 1 || sy < 0 || sy > 1)
    return false;
  if (runs.empty())
    return sx >= box[0] && sx <= box[2] && sy >= box[1] && sy <= box[3];
  const auto pixel =
      sampling::support_pixel_index(sy, height) * width + sampling::support_pixel_index(sx, width);
  return sampling::rle_support_contains(runs.data(), runs.size(), pixel);
}
}  // namespace

void map_augmentation_keypoints(std::span<const mmltk::backend::data::PackedKeypoint> source,
                                const mmltk::backend::data::catalog::ClassKeypointSchema& schema,
                                int width, int height, const AugmentationImagePlan* plan,
                                std::span<mmltk::backend::data::PackedKeypoint> destination,
                                bool donor) {
  if (width <= 0 || height <= 0 || source.size() != schema.names.size() ||
      destination.size() != source.size())
    throw std::invalid_argument("keypoint augmentation schema or geometry differs");
  auto forward = plan ? plan->forward : kIdentityAugmentationTransform;
  if (donor) {
    if (!plan || plan->paste_donor_slot < 0)
      throw std::invalid_argument("keypoint donor requires an admitted paste");
    augment_math::invert_affine(plan->paste_inverse, forward, "singular keypoint paste transform");
  }
  const bool flip = plan && plan->horizontal_flip && !donor;
  if (flip && schema.horizontal_flip.size() != source.size())
    throw std::invalid_argument("keypoint flip mapping is missing");
  const auto image_width = static_cast<float>(width), image_height = static_cast<float>(height);
  for (std::size_t index = 0; index < source.size(); ++index) {
    const auto& point = source[index];
    const auto target = flip ? schema.horizontal_flip[index] : index;
    if (target >= destination.size() ||
        !mmltk::backend::data::catalog::valid_keypoint(point.x, point.y, point.visibility))
      throw std::invalid_argument("invalid keypoint augmentation input");
    auto& out = destination[target];
    out = {};
    if (point.visibility == KeypointVisibility::Unannotated)
      continue;
    const float source_x = point.x / image_width, source_y = point.y / image_height;
    if (donor && !plan->paste_masked &&
        (source_x < plan->paste_source_box[0] || source_x > plan->paste_source_box[2] ||
         source_y < plan->paste_source_box[1] || source_y > plan->paste_source_box[3]))
      continue;
    const auto [x, y] = sampling::affine_point(forward.data(), source_x, source_y);
    if (!std::isfinite(x) || !std::isfinite(y) || x < 0 || x > 1 || y < 0 || y > 1)
      continue;
    out.x = x * image_width;
    out.y = y * image_height;
    out.visibility = point.visibility;
    if (plan) {
      const bool pasted_over =
          !donor && plan->paste_donor_slot >= 0 &&
          (!plan->paste_masked || plan->paste_support_count) &&
          contains(plan->paste_source_box,
                   plan->paste_masked ? std::span{plan->paste_support, plan->paste_support_count}
                                      : std::span<const mmltk::backend::data::RLEPair>{},
                   plan->paste_inverse, x, y, width, height);
      if (pasted_over || augment_math::erases_sample(plan->erasure, x, y, width, height))
        out.visibility = KeypointVisibility::Occluded;
    }
  }
}

bool augmentation_changes_support(const AugmentationImagePlan* plan) noexcept {
  return plan != nullptr &&
         (plan->forward != kIdentityAugmentationTransform || plan->paste_donor_slot >= 0 ||
          plan->erasure.dropout_probability > 0 || plan->erasure.rectangular != 0);
}

namespace {
/// Resolves continuous or raster support for positive dimensions, allowing rounding at transformed
/// mask edges and early exit for visibility queries.
template <bool VisibilityOnly>
AugmentationAnnotationSupport annotation_support(
    const std::array<float, 4>& source_box,
    std::span<const mmltk::backend::data::RLEPair> source_mask, int width, int height,
    const AugmentationImagePlan* plan, bool donor, bool mask_present) {
  if (width <= 0 || height <= 0)
    throw std::invalid_argument("augmentation support requires positive image dimensions");
  const float image_width = static_cast<float>(width), image_height = static_cast<float>(height);
  mask_present = mask_present || !source_mask.empty();
  if (donor && plan != nullptr && plan->paste_masked && source_mask.empty())
    return {};
  if (donor && (plan == nullptr || !plan->paste_masked)) {
    source_mask = {};
    mask_present = false;
  }
  const bool has_paste = plan && !donor && plan->paste_donor_slot >= 0 &&
                         (!plan->paste_masked || plan->paste_support_count != 0);
  const bool modifies_visibility =
      donor || has_paste ||
      (plan && (plan->erasure.dropout_probability > 0 || plan->erasure.rectangular != 0));
  if constexpr (VisibilityOnly) {
    if (!augmentation_changes_support(plan))
      return {.present = true};
    if (!modifies_visibility)
      return {.present = augmentation_box_area(
                             transform_augmentation_box_xyxy(source_box, plan->forward)) > 0};
  }
  const auto original =
      source_mask.empty()
          ? AugmentationAnnotationSupport{transform_augmentation_box_xyxy(
                                              source_box, kIdentityAugmentationTransform),
                                          augmentation_box_area(source_box) * image_width *
                                              image_height,
                                          true}
          : mask_extent<VisibilityOnly>(source_mask, width, height);
  if (!augmentation_changes_support(plan)) {
    auto result = original;
    result.box_xyxy = transform_augmentation_box_xyxy(source_box, kIdentityAugmentationTransform);
    if (mask_present && source_mask.empty())
      result.area_pixels = 0;
    if (!source_mask.empty())
      result.mask_bounds = original.box_xyxy;
    return result;
  }
  const auto& inverse = donor ? plan->paste_inverse : plan->inverse;
  auto candidate = donor ? plan->paste_output_box
                         : transform_augmentation_box_xyxy(
                               source_mask.empty() ? source_box : original.box_xyxy, plan->forward);
  if (donor && !source_mask.empty()) {
    const float scale = 1 / inverse[0];
    candidate = transform_augmentation_box_xyxy(
        original.box_xyxy, {scale, 0, -inverse[2] * scale, 0, scale, -inverse[5] * scale});
  }
  // Inverse point sampling can round a transformed edge outward. Keep a
  // small arithmetic envelope for those edge samples, independent of boxes.
  if (!source_mask.empty() && augmentation_box_area(candidate) > 0) {
    constexpr float margin = 8 * std::numeric_limits<float>::epsilon();
    const auto& forward = plan->forward;
    const float x_error =
        margin * (donor ? (1 + std::abs(1 / inverse[0]) + std::abs(inverse[2] / inverse[0]))
                        : (1 + std::abs(forward[0]) + std::abs(forward[1]) + std::abs(forward[2])));
    const float y_error =
        margin * (donor ? (1 + std::abs(1 / inverse[4]) + std::abs(inverse[5] / inverse[4]))
                        : (1 + std::abs(forward[3]) + std::abs(forward[4]) + std::abs(forward[5])));
    candidate[0] = std::max(0.0F, candidate[0] - x_error);
    candidate[1] = std::max(0.0F, candidate[1] - y_error);
    candidate[2] = std::min(1.0F, candidate[2] + x_error);
    candidate[3] = std::min(1.0F, candidate[3] + y_error);
  }
  const auto raster_bounds = !source_mask.empty() ? candidate : std::array<float, 4>{};
  const auto detection_box = transform_augmentation_box_xyxy(source_box, plan->forward);
  if (!modifies_visibility && source_mask.empty()) {
    return {detection_box,
            mask_present ? 0.0F : augmentation_box_area(detection_box) * image_width * image_height,
            augmentation_box_area(detection_box) > 0};
  }
  if (has_paste && plan->paste_masked &&
      (plan->paste_support == nullptr || plan->paste_support_count == 0))
    throw std::invalid_argument("masked augmentation paste requires original host donor support");
  const std::span<const mmltk::backend::data::RLEPair> donor_mask =
      has_paste && plan->paste_masked ? std::span{plan->paste_support, plan->paste_support_count}
                                      : std::span<const mmltk::backend::data::RLEPair>{};
  AugmentationAnnotationSupport result;
  result.mask_bounds = raster_bounds;
  int min_x = width, min_y = height, max_x = -1, max_y = -1;
  const int x0 = std::clamp(static_cast<int>(std::floor(candidate[0] * image_width)), 0, width);
  const int x1 = std::clamp(static_cast<int>(std::ceil(candidate[2] * image_width)), 0, width);
  const int y0 = std::clamp(static_cast<int>(std::floor(candidate[1] * image_height)), 0, height);
  const int y1 = std::clamp(static_cast<int>(std::ceil(candidate[3] * image_height)), 0, height);
  for (int y = y0; y < y1; ++y)
    for (int x = x0; x < x1; ++x) {
      const float nx = sampling::normalized_pixel_center(x, width),
                  ny = sampling::normalized_pixel_center(y, height);
      if (augment_math::erases_pixel(plan->erasure, x, y, width, height) ||
          !contains(source_box, source_mask, inverse, nx, ny, width, height) ||
          (has_paste && contains(plan->paste_source_box, donor_mask, plan->paste_inverse, nx, ny,
                                 width, height)))
        continue;
      if constexpr (VisibilityOnly)
        return {.present = true};
      ++result.area_pixels;
      min_x = std::min(min_x, x);
      min_y = std::min(min_y, y);
      max_x = std::max(max_x, x);
      max_y = std::max(max_y, y);
    }
  result.present = max_x >= 0;
  if (result.present)
    result.box_xyxy = {
      static_cast<float>(min_x) / image_width, static_cast<float>(min_y) / image_height,
      static_cast<float>(max_x + 1) / image_width, static_cast<float>(max_y + 1) / image_height};
  // Raster support governs custom erasure and occlusion. Pure geometry keeps
  // the supplied continuous detection box, even when its resized mask vanishes.
  if (!modifies_visibility) {
    result.box_xyxy = detection_box;
    result.present = augmentation_box_area(detection_box) > 0;
  }
  if (mask_present && source_mask.empty())
    result.area_pixels = 0;
  return result;
}
}  // namespace

AugmentationAnnotationSupport pasted_annotation_support(const AugmentationImagePlan* plan,
                                                        int width, int height) {
  if (!plan || plan->paste_donor_slot < 0)
    return {};
  return annotation_support<false>(plan->paste_source_box,
                                   {plan->paste_support, plan->paste_support_count}, width, height,
                                   plan, true, plan->paste_masked);
}

AugmentationAnnotationSupport resolve_augmentation_annotation_support(
    const std::array<float, 4>& source_box,
    std::span<const mmltk::backend::data::RLEPair> source_mask, int width, int height,
    const AugmentationImagePlan* plan, bool donor, bool mask_present) {
  return annotation_support<false>(source_box, source_mask, width, height, plan, donor,
                                   mask_present);
}

bool augmentation_instance_visible(const mmltk::backend::data::PackedInstance& instance, int width,
                                   int height, const AugmentationImagePlan* plan,
                                   std::span<const mmltk::backend::data::RLEPair> mask) {
  return annotation_support<true>(augmentation_instance_box(instance, width, height), mask, width,
                                  height, plan, false, instance.has_mask())
      .present;
}
}  // namespace mmltk::backend::models::rfdetr
