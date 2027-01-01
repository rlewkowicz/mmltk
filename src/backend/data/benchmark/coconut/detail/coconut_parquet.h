#pragma once
#include "frameworks/reflection/reflected_field_policy.h"
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Sets the 256 MiB logical Arrow payload cap and minimum physical source window.
inline constexpr std::uint64_t kParquetPoolBytes = 256ULL << 20;

/// Declares the external image metadata columns used to derive structural Parquet bindings.
struct CoconutParquetImage {
  /// Supplies a UTF-8 filename whose stem must match the annotation PNG.
  std::string file_name;
  /// Provides a COCO URL from which an optional split hint is derived.
  std::string coco_url;
  /// Requires a valid UTF-8 capture date field within the text limit.
  std::string date_captured;
  /// Identifies the source image with a nonnegative integer.
  std::int64_t id;
  /// Requires positive height in pixels within dimension and area limits.
  std::int64_t height;
  /// Requires positive width in pixels within dimension and area limits.
  std::int64_t width;
  /// Carries the required nonnegative source license number.
  std::int64_t license;
};
MMLTK_REFLECT_FIELDS(CoconutParquetImage)

/// Declares embedded panoptic image data and its accompanying path.
struct CoconutParquetMask {
  /// Supplies the authoritative PNG bytes, treating null or oversized data as unavailable.
  std::vector<std::uint8_t> bytes;
  /// Requires the path column but accepts null entries and checks UTF-8 only for supplied paths.
  std::string path;
};
MMLTK_REFLECT_FIELDS(CoconutParquetMask)

/// Declares the typed fields projected for each panoptic segment in a Parquet list.
struct CoconutParquetSegment {
  /// Requires a nonzero 24-bit integer matching the RGB segment code.
  std::int64_t id;
  /// Supplies the nonnegative source category number.
  std::int64_t category_id;
  /// Uses integer zero or one to distinguish background regions from object instances.
  std::int64_t isthing;
  /// Uses zero or one for crowd membership and defaults to false when the column is absent.
  std::optional<std::int64_t> iscrowd;
  /// Uses zero or one for ignored instances and defaults to false when the column is absent.
  std::optional<std::int64_t> ignore;
  /// Accepts finite nonnegative integer or double area, using decoded pixel count for null or
  /// absent values including COCONut-S.
  std::optional<std::variant<std::int64_t, double>> area;
};
MMLTK_REFLECT_FIELDS(CoconutParquetSegment)

/// Links one declared mask name and ordered segment list to an image row.
struct CoconutParquetAnnotation {
  /// Requires a lowercase PNG extension and the image filename's stem.
  std::string file_name;
  /// Must match the nonnegative identifier in the corresponding image metadata.
  std::int64_t image_id;
  /// Contains the ordered segment records within the configured per-image limit.
  std::vector<CoconutParquetSegment> segments_info;
};
MMLTK_REFLECT_FIELDS(CoconutParquetAnnotation)

/// Defines the selected top-level Parquet fields independently of Arrow allocation and execution.
struct CoconutParquetRow {
  /// Contains embedded mask bytes and the nullable path column.
  CoconutParquetMask mask;
  /// Provides membership metadata that can be projected independently of labels.
  CoconutParquetImage image_info;
  /// Provides the image join and nested segment list for label projection.
  CoconutParquetAnnotation segments_info;
};
MMLTK_REFLECT_FIELDS(CoconutParquetRow)
}  // namespace mmltk::backend::data::benchmark_internal
