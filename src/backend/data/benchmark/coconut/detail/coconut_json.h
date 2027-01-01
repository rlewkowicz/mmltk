#pragma once
#include "frameworks/reflection/reflected_field_policy.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Preserves JSON null, boolean, signed, unsigned, floating and string alternatives while the
/// parser tracks missing fields separately.
using CoconutJsonScalar =
    std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t, double, std::string>;

/// Declares external panoptic segment fields for reusable reflected JSON projection.
struct CoconutJsonSegment {
  /// Requires a nonzero integral identifier representable in 24 RGB bits.
  CoconutJsonScalar id;
  /// Supplies the nonnegative source category number.
  CoconutJsonScalar category_id;
  /// Requires a boolean or binary integer identifying instance-bearing segments.
  CoconutJsonScalar isthing;
  /// Optionally marks crowd instances with a boolean or binary integer.
  CoconutJsonScalar iscrowd;
  /// Optionally marks ignored instances with a boolean or binary integer.
  CoconutJsonScalar ignore;
  /// Allows a missing or null area or a finite nonnegative value in square pixels.
  CoconutJsonScalar area;
  /// When present, supplies four numeric COCO coordinates in left, top, width and height order.
  std::vector<CoconutJsonScalar> bbox;
};
MMLTK_REFLECT_FIELDS(CoconutJsonSegment)

/// Declares externally named fields shared by category, image and annotation JSON objects.
struct CoconutJsonRow {
  /// Identifies the category or image represented by a metadata row.
  CoconutJsonScalar id;
  /// Joins an annotation to image metadata by the release's numeric identifier.
  CoconutJsonScalar image_id;
  /// Provides a filename join and optionally the versioned Objects365 physical stem.
  CoconutJsonScalar file_name;
  /// Provides an explicit Objects365 member filename that must agree with other physical names.
  CoconutJsonScalar object365_file_name;
  /// Provides an alternate versioned Objects365 name checked against any filename.
  CoconutJsonScalar object365_name;
  /// Supplies the declared category name for comparison with target mappings.
  CoconutJsonScalar name;
  /// Supplies optional positive pixel width within the import limit.
  CoconutJsonScalar width;
  /// Supplies optional positive pixel height within the import limit.
  CoconutJsonScalar height;
  /// Carries the bounded ordered segment array required for a panoptic annotation.
  std::vector<CoconutJsonSegment> segments_info;
};
MMLTK_REFLECT_FIELDS(CoconutJsonRow)
}  // namespace mmltk::backend::data::benchmark_internal
