#include "sample_geometry.h"
#include "compiled/compiled_format_limits.h"
#include "detail/mask_rle_utils.h"
#include "pch_std.h"

namespace mmltk::backend::data {
SampleGeometry::SampleGeometry(imaging::VisualExtent from, imaging::VisualExtent to,
                               imaging::resample::ImageResizeMode resize)
    : source(from),
      target(to),
      mode(resize),
      content(imaging::resample::compute_image_resize_geometry(from.width, from.height, to.width,
                                                               to.height, resize)) {
  if (!from.valid() || !to.valid() ||
      std::max({from.width, from.height, to.width, to.height}) > MAX_IMAGE_EXTENT)
    throw std::invalid_argument("Unsupported training image extent");
}

std::vector<RLEPair> SampleGeometry::ProjectMask(std::span<const RLEPair> mask) const {
  std::vector<RLEPair> result;
  dataset::MaskResizeScratch scratch;
  (void)dataset::append_resized_row_major_mask(mask, {source.width, source.height},
                                               {target.width, target.height}, content, &scratch,
                                               result, nullptr, UINT16_MAX);
  return result;
}

std::optional<SampleGeometry::Shape> SampleGeometry::Project(
    std::array<double, 4> box, std::optional<std::span<const RLEPair>> mask,
    std::span<const catalog::KeypointAnnotation> joints, std::size_t schema_size) const {
  if (!std::ranges::all_of(box, [](double v) { return std::isfinite(v); }))
    throw std::invalid_argument("Nonfinite training box");
  const auto x = [&](double v) {
    return sample_coordinate(v, source.width, content.resized_width, content.offset_x);
  };
  const auto y = [&](double v) {
    return sample_coordinate(v, source.height, content.resized_height, content.offset_y);
  };
  for (auto i : {0, 2}) {
    // The Directory compiler stores continuous corners as float. Make its actual
    // representable geometry authoritative before deriving area or publishing.
    box[i] = static_cast<float>(x(std::clamp(box[i], 0., double(source.width))));
    box[i + 1] = static_cast<float>(y(std::clamp(box[i + 1], 0., double(source.height))));
  }
  std::uint64_t foreground{};
  dataset::RowMajorMaskBounds bounds;
  if (mask)
    bounds = dataset::row_major_mask_bounds(*mask, {target.width, target.height}, &foreground);
  if (box[2] <= box[0] || box[3] <= box[1]) {
    if (!bounds.has_foreground)
      return {};
    box = {double(bounds.min_x), double(bounds.min_y), double(bounds.max_x), double(bounds.max_y)};
  }
  Shape result{box, mask ? double(foreground) : (box[2] - box[0]) * (box[3] - box[1]), {}};
  if (!joints.empty())
    catalog::validate_keypoint_annotations(joints, schema_size);
  result.joints.resize(schema_size);
  for (std::size_t i = 0; i < joints.size(); ++i) {
    const auto p = joints[i];
    if (p.visibility != catalog::KeypointVisibility::Unannotated && p.x >= 0 && p.y >= 0 &&
        double(p.x) < source.width && double(p.y) < source.height)
      result.joints[i] = {static_cast<float>(x(p.x)), static_cast<float>(y(p.y)), p.visibility};
  }
  return result;
}
}  // namespace mmltk::backend::data
