#include "benchmark_annotations.h"
#include "acquisition/detail/benchmark_cache.h"
#include "detail/benchmark_catalog.h"
#include "benchmark_json.h"
#include "pipeline/detail/benchmark_trace.h"
#include "compiled/compiled_format.h"
#include "compile_execution.h"
#include "compile_resources.h"
#include "detail/mask_rle_utils.h"
#include "common/concurrency/parallel_range.h"
#include "common/math/checked_arithmetic.h"
#include "common/types/cancellation_observation.h"
#include "pch_std.h"
#include "pch_json.h"
#include <simdjson.h>

namespace mmltk::backend::data::benchmark_internal {
/// Schedules parser work and accounts for lane capacity.
using detail::CompileExecution;
/// Carries protected resources into nested parser work.
using mmltk::backend::data::detail::CompileAllowance;
/// Specifies the workspace bytes charged for each parsing task.
using mmltk::backend::data::detail::CompileResources;
/// Routes annotation processing through the metadata queue.
using mmltk::backend::data::detail::CompileTaskKind;
/// Assigns disjoint ranges to indexed workers when no scheduler is present.
using mmltk::common::concurrency::parallel_for_range_indexed;
/// Rejects source integers that exceed their destination field width.
using mmltk::common::math::checked_cast;

namespace {
/// Processes metadata ranges on charged lanes or indexed local workers, retiring scheduled scratch
/// through the optional callback.
void annotation_ranges(CompileExecution* execution, std::size_t count, int workers,
                       const std::function<void(int, std::size_t, std::size_t)>& consume,
                       std::uint64_t workspace = 8U << 20,
                       const std::function<void(std::size_t)>& retire = {}) {
  if (execution)
    execution->for_each(
        CompileTaskKind::Metadata, count, {workspace, 0},
        [&](std::size_t index) {
          consume(static_cast<int>(execution->current_lane()), index, index + 1);
        },
        retire);
  else
    parallel_for_range_indexed<std::size_t>(0U, count, workers, consume);
}

/// Bounds concurrency by the work size and requested or hardware count, with a minimum of one.
[[nodiscard]] int effective_worker_count(const int requested, const std::size_t work_items) {
  const int available =
      requested > 0 ? requested : static_cast<int>(std::thread::hardware_concurrency());
  const int bounded_work = work_items > static_cast<std::size_t>(std::numeric_limits<int>::max())
                               ? std::numeric_limits<int>::max()
                               : static_cast<int>(std::max<std::size_t>(work_items, 1U));
  return std::max(1, std::min(std::max(available, 1), bounded_work));
}

/// Parses bounded chunks with a separate parser per lane and passes each temporary object and its
/// byte offset synchronously.
void parallel_object_array(
    const PaddedMappedFile& file, std::span<const ByteRange> rows, int requested_workers,
    std::vector<simdjson::ondemand::parser>& parsers, CompileExecution::Workspace* parser_workspace,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const std::function<void(int, simdjson::ondemand::object, std::uint64_t)>& callback,
    CompileExecution* execution = nullptr, const std::function<void(int)>& begin_chunk = {}) {
  const auto workers =
      execution ? execution->workers()
                : static_cast<std::size_t>(effective_worker_count(requested_workers, rows.size()));
  std::vector<ByteRange> chunks;
  for (std::size_t begin = 0; begin < rows.size();) {
    const auto end = annotation_json_chunk_end(rows, begin);
    chunks.push_back({begin, end});
    begin = end;
  }
  const auto consume = [&](std::size_t lane, std::size_t chunk) {
    if (begin_chunk)
      begin_chunk(static_cast<int>(lane));
    for (auto row = chunks[chunk].begin; row < chunks[chunk].end; ++row) {
      throw_if_benchmark_cancelled(cancellation);
      const auto range = rows[row];
      simdjson::ondemand::document document;
      simdjson::ondemand::object object;
      try {
        document = parsers[lane].iterate(simdjson::padded_string_view(
            file.data() + range.begin, range.end - range.begin, file.capacity_from(range.begin)));
        object = document.get_object();
      } catch (const simdjson::simdjson_error& error) {
        reject_json_document(error);
      }
      callback(static_cast<int>(lane), object, range.begin);
      if (execution && (row - chunks[chunk].begin + 1) % 32 == 0)
        execution->cooperate();
    }
  };
  if (execution)
    execution->for_each(
        CompileTaskKind::Metadata, chunks.size(),
        [&](std::size_t chunk) {
          const auto range = chunks[chunk];
          const auto bytes = std::uint64_t{rows[range.end - 1].end - rows[range.begin].begin};
          return CompileResources{
            mmltk::common::math::checked_add(
                std::uint64_t{65536},
                mmltk::common::math::checked_multiply(bytes, 64U, "annotation workspace overflow"),
                "annotation workspace overflow"),
            0};
        },
        [&](std::size_t chunk) { consume(execution->current_lane(), chunk); }, *parser_workspace);
  else
    parallel_for_range_indexed<std::size_t>(0, chunks.size(), static_cast<int>(workers),
                                            [&](int lane, std::size_t begin, std::size_t end) {
                                              for (auto chunk = begin; chunk < end; ++chunk)
                                                consume(static_cast<std::size_t>(lane), chunk);
                                            });
}

/// Extracts a delimited patch number from zero through fifty or rejects the Objects365 path.
[[nodiscard]] std::uint16_t parse_objects365_shard(const std::string_view file_name) {
  const std::size_t patch = file_name.find("patch");
  if (patch == std::string_view::npos) {
    throw AnnotationDocumentRejected("Objects365 image path does not identify its patch");
  }
  const std::size_t begin = patch + 5U;
  std::uint32_t value = 0U;
  const auto result =
      std::from_chars(file_name.data() + begin, file_name.data() + file_name.size(), value);
  const bool valid_delimiter =
      result.ptr != file_name.data() + begin &&
      (result.ptr == file_name.data() + file_name.size() || *result.ptr == '/' ||
       *result.ptr == '\\' || *result.ptr == '_' || *result.ptr == '.');
  if (result.ec != std::errc{} || !valid_delimiter || value > 50U) {
    throw AnnotationDocumentRejected("Objects365 image path has an invalid patch number");
  }
  return static_cast<std::uint16_t>(value);
}

/// Carries validated image metadata before source IDs are resolved to rows.
struct ParsedImage {
  /// Identifies the source image referenced by annotations.
  std::uint64_t id = 0U;
  /// Gives the positive horizontal pixel count for coordinate normalization.
  std::uint32_t width = 0U;
  /// Gives the positive vertical pixel count for coordinate normalization.
  std::uint32_t height = 0U;
  /// Selects the Objects365 patch, defaulting to zero for other sources.
  std::uint16_t shard = 0U;
};

/// Requires an image ID, positive dimensions and a valid patch filename for Objects365.
[[nodiscard]] ParsedImage parse_image_object(simdjson::ondemand::object object,
                                             const BenchmarkDatasetSource source) try {
  ParsedImage parsed;
  bool have_id = false;
  bool have_width = false;
  bool have_height = false;
  bool have_filename = source != BenchmarkDatasetSource::kObjects365V2;
  for (auto field : object) {
    simdjson::ondemand::raw_json_string key = field.key();
    if (key == "id") {
      parsed.id = field.value().get_uint64().value();
      have_id = true;
    } else if (key == "width") {
      parsed.width =
          checked_cast<std::uint32_t>(field.value().get_uint64().value(), "image width overflow");
      have_width = true;
    } else if (key == "height") {
      parsed.height =
          checked_cast<std::uint32_t>(field.value().get_uint64().value(), "image height overflow");
      have_height = true;
    } else if (key == "file_name" && source == BenchmarkDatasetSource::kObjects365V2) {
      parsed.shard = parse_objects365_shard(field.value().get_string().value());
      have_filename = true;
    }
  }
  if (!have_id || !have_width || !have_height || !have_filename || parsed.width == 0U ||
      parsed.height == 0U) {
    throw AnnotationDocumentRejected("benchmark image annotation is incomplete");
  }
  return parsed;
} catch (const simdjson::simdjson_error& error) {
  reject_json_document(error);
} catch (const std::overflow_error& error) {
  throw AnnotationDocumentRejected(error.what());
}

/// Captures scalar annotation fields before decoding an admitted mask.
struct ParsedAnnotation {
  /// Owns polygon coordinates or a sized COCO run encoding for one annotation.
  struct Segmentation {
    /// Stores each polygon as alternating horizontal and vertical pixel coordinates.
    std::vector<std::vector<double>> polygons;
    /// Stores uncompressed column-major run lengths in pixels.
    std::vector<std::uint32_t> counts;
    /// Owns the encoded COCO string until differential decoding.
    std::string compressed_counts;
    /// Records the second RLE size component in pixels.
    std::uint32_t width = 0U;
    /// Records the first RLE size component in pixels.
    std::uint32_t height = 0U;
  };

  /// Links the record to source image metadata.
  std::uint64_t image_id = 0U;
  /// Selects a source category before target mapping.
  std::uint32_t category_id = 0U;
  /// Holds left, top, width and height in source pixels.
  std::array<double, 4> bbox{};
  /// Borrows raw JSON from the mapping for synchronous decoding after scalar admission within this
  /// callback.
  std::string_view segmentation_json;
  /// Indicates that image and category IDs were both supplied.
  bool complete = false;
  /// Distinguishes explicit coordinates from bounds to derive from the mask.
  bool has_bbox = false;
  /// Indicates a non-null segmentation value was supplied.
  bool has_mask = false;
  /// Distinguishes a supplied zero area from an omitted area.
  bool has_area = false;
  /// Holds a finite nonnegative source area in square pixels when supplied.
  double area = 0.0;
  /// Preserves the optional source annotation identifier.
  std::uint64_t id = 0U;
  /// Tracks category, identifier, crowd and ignore metadata before mask admission.
  std::uint8_t flags = kAnnotationCategory;
};

/// Requires positive height and width and nonempty encoded or integer run counts.
void parse_segmentation_object(simdjson::ondemand::object object,
                               ParsedAnnotation::Segmentation* segmentation) {
  bool have_width = false;
  bool have_height = false;
  for (auto field : object) {
    const simdjson::ondemand::raw_json_string key = field.key();
    if (key == "size") {
      std::size_t coordinate = 0U;
      for (const std::uint64_t value : field.value().get_array()) {
        if (coordinate == 0U) {
          segmentation->height = checked_cast<std::uint32_t>(value, "segmentation height overflow");
          have_height = true;
        } else if (coordinate == 1U) {
          segmentation->width = checked_cast<std::uint32_t>(value, "segmentation width overflow");
          have_width = true;
        } else {
          throw std::runtime_error("benchmark segmentation size has too many values");
        }
        ++coordinate;
      }
      if (coordinate != 2U) {
        throw std::runtime_error("benchmark segmentation size is incomplete");
      }
    } else if (key == "counts") {
      simdjson::ondemand::value counts = field.value();
      const simdjson::ondemand::json_type type = counts.type().value();
      if (type == simdjson::ondemand::json_type::string) {
        segmentation->compressed_counts = std::string(counts.get_string().value());
      } else if (type == simdjson::ondemand::json_type::array) {
        for (const std::uint64_t value : counts.get_array()) {
          segmentation->counts.push_back(
              checked_cast<std::uint32_t>(value, "segmentation run length overflow"));
        }
      } else {
        throw std::runtime_error("benchmark segmentation counts have an invalid type");
      }
    }
  }
  if (!have_width || !have_height || segmentation->width == 0U || segmentation->height == 0U ||
      (segmentation->counts.empty() && segmentation->compressed_counts.empty())) {
    throw std::runtime_error("benchmark RLE segmentation is incomplete");
  }
}

/// Reads null, an RLE object or finite polygons with at least three coordinate pairs per nonempty
/// ring.
void parse_segmentation(simdjson::ondemand::value value,
                        ParsedAnnotation::Segmentation* segmentation) {
  const simdjson::ondemand::json_type type = value.type().value();
  if (type == simdjson::ondemand::json_type::array) {
    for (simdjson::ondemand::value polygon_value : value.get_array()) {
      std::vector<double> polygon;
      for (const double coordinate : polygon_value.get_array()) {
        if (!std::isfinite(coordinate)) {
          throw std::runtime_error("benchmark segmentation polygon has a non-finite coordinate");
        }
        polygon.push_back(coordinate);
      }
      if (!polygon.empty()) {
        if (polygon.size() < 6U || (polygon.size() & 1U) != 0U) {
          throw std::runtime_error("benchmark segmentation polygon is malformed");
        }
        segmentation->polygons.push_back(std::move(polygon));
      }
    }
  } else if (type == simdjson::ondemand::json_type::object) {
    parse_segmentation_object(value.get_object(), segmentation);
  } else if (type != simdjson::ondemand::json_type::null) {
    throw std::runtime_error("benchmark segmentation has an invalid type");
  }
}

/// Extracts scalar metadata and borrows mask JSON, requiring four values per supplied box, a finite
/// nonnegative area if present and binary flags.
[[nodiscard]] ParsedAnnotation parse_annotation_object(simdjson::ondemand::object object) {
  ParsedAnnotation parsed;
  bool have_image = false;
  bool have_category = false;
  bool have_bbox = false;
  for (auto field : object) {
    simdjson::ondemand::raw_json_string key = field.key();
    if (key == "image_id") {
      parsed.image_id = field.value().get_uint64().value();
      have_image = true;
    } else if (key == "category_id") {
      parsed.category_id =
          checked_cast<std::uint32_t>(field.value().get_uint64().value(), "category ID overflow");
      have_category = true;
    } else if (key == "bbox") {
      std::size_t coordinate = 0U;
      simdjson::ondemand::array coordinates = field.value().get_array();
      for (const double value : coordinates) {
        if (coordinate >= parsed.bbox.size()) {
          throw std::runtime_error("benchmark annotation bbox has too many coordinates");
        }
        parsed.bbox[coordinate++] = value;
      }
      if (coordinate != parsed.bbox.size())
        throw std::runtime_error("benchmark annotation bbox must have four coordinates");
      have_bbox = true;
    } else if (key == "id") {
      parsed.id = field.value().get_uint64().value();
      parsed.flags |= kAnnotationId;
    } else if (key == "area") {
      parsed.area = field.value().get_double().value();
      if (!std::isfinite(parsed.area) || parsed.area < 0.0)
        throw std::runtime_error("invalid annotation area");
      parsed.has_area = true;
    } else if (key == "iscrowd" || key == "ignore") {
      auto flag_value = field.value();
      const auto flag = flag_value.type().value() == simdjson::ondemand::json_type::boolean
                            ? static_cast<std::uint64_t>(flag_value.get_bool().value())
                            : flag_value.get_uint64().value();
      if (flag > 1U)
        throw std::runtime_error("invalid annotation flag");
      if (flag)
        parsed.flags |= key == "iscrowd" ? kAnnotationCrowd : kAnnotationIgnore;
    } else if (key == "segmentation") {
      auto value = field.value();
      parsed.has_mask = value.type().value() != simdjson::ondemand::json_type::null;
      parsed.segmentation_json = value.raw_json().value();
    }
  }
  parsed.has_bbox = have_bbox;
  parsed.complete = have_image && have_category;
  return parsed;
}

/// Validates source category IDs and names, optionally requiring full coverage while preserving
/// allocation failures.
void validate_numeric_categories(
    const PaddedMappedFile& file, std::span<const ByteRange> categories,
    std::vector<simdjson::ondemand::parser>& parsers, CompileExecution::Workspace* parser_workspace,
    NumericCategoryAdmission& admission, bool complete,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    CompileExecution* execution) try {
  std::mutex admission_mutex;
  parallel_object_array(
      file, categories, 1, parsers, parser_workspace, cancel_requested,
      [&](int, simdjson::ondemand::object object, std::uint64_t) {
        std::uint32_t id = 0U;
        std::string_view name;
        bool have_id = false;
        bool have_name = false;
        for (auto field : object) {
          simdjson::ondemand::raw_json_string key = field.key();
          if (key == "id") {
            id = checked_cast<std::uint32_t>(field.value().get_uint64().value(),
                                             "category ID overflow");
            have_id = true;
          } else if (key == "name") {
            name = field.value().get_string().value();
            have_name = true;
          }
        }
        // This call validates source category values; allocations still propagate.
        try {
          const std::lock_guard lock(admission_mutex);
          admission.observe(have_id ? std::optional(id) : std::nullopt,
                            have_name ? std::optional(name) : std::nullopt);
        } catch (const std::runtime_error& error) {
          throw AnnotationDocumentRejected(error.what());
        }
        throw_if_benchmark_cancelled(cancel_requested);
      },
      execution);
  try {
    if (complete)
      admission.complete();
  } catch (const std::runtime_error& error) {
    throw AnnotationDocumentRejected(error.what());
  }
} catch (const simdjson::simdjson_error& error) {
  reject_json_document(error);
} catch (const std::overflow_error& error) {
  throw AnnotationDocumentRejected(error.what());
}

/// Associates one admitted box and its temporary run slice with an image row.
struct BoxCandidate {
  /// Indexes the parsed image table after resolving the source ID.
  std::uint32_t image_index = 0U;
  /// Carries normalized corners, labels, source metadata and original area.
  NormalizedBox box;
  /// Borrows foreground runs from the current chunk until its storage changes.
  std::span<const RLEPair> mask_rle;
};

/// Replaces scratch counts with decoded runs and rejects invalid bytes, truncation or lengths
/// outside unsigned 32-bit range.
void decode_compressed_coco_counts(const std::string_view encoded,
                                   std::vector<std::uint32_t>& counts) {
  counts.clear();
  counts.reserve(encoded.size() / 2U);
  std::size_t cursor = 0U;
  while (cursor < encoded.size()) {
    std::int64_t value = 0;
    std::uint32_t shift = 0U;
    std::uint8_t chunk = 0U;
    bool more = false;
    do {
      if (cursor == encoded.size() || shift >= 60U) {
        throw std::runtime_error("compressed COCO mask run is truncated or overflowing");
      }
      const int decoded = static_cast<unsigned char>(encoded[cursor++]) - 48;
      if (decoded < 0 || decoded > 0x3f) {
        throw std::runtime_error("compressed COCO mask run contains an invalid byte");
      }
      chunk = static_cast<std::uint8_t>(decoded);
      value |= static_cast<std::int64_t>(chunk & 0x1fU) << shift;
      more = (chunk & 0x20U) != 0U;
      shift += 5U;
    } while (more);
    if ((chunk & 0x10U) != 0U) {
      value -= std::int64_t{1} << shift;
    }
    if (counts.size() > 2U) {
      value += counts[counts.size() - 2U];
    }
    if (value < 0 || value > std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("compressed COCO mask run is out of range");
    }
    counts.push_back(static_cast<std::uint32_t>(value));
  }
}

/// Clamps a half-open interval to the raster by rounding both bounds to the first pixel centre at
/// or beyond them.
[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> covered_pixel_span(
    const double low, const double high, const std::uint32_t extent) noexcept {
  const auto boundary = [extent](const double coordinate) {
    if (coordinate <= 0.5)
      return std::uint32_t{0U};
    if (coordinate >= static_cast<double>(extent) + 0.5)
      return extent;
    return static_cast<std::uint32_t>(std::ceil(coordinate - 0.5));
  };
  return {boundary(low), boundary(high)};
}

/// Changes horizontal coverage at a row boundary during run conversion.
struct MaskRowEvent {
  /// Selects the first row affected by the change.
  std::uint32_t y;
  /// Starts the affected column span inclusively.
  std::uint32_t x1;
  /// Ends the affected column span exclusively.
  std::uint32_t x2;
  /// Adds or removes one layer of coverage over the span.
  int delta;
};

/// Describes a polygon segment and the rows whose centres cross it.
struct PolygonEdge {
  /// Stores the first endpoint horizontally in source pixels.
  double x1;
  /// Stores the first endpoint vertically in source pixels.
  double y1;
  /// Stores the second endpoint horizontally in source pixels.
  double x2;
  /// Stores the second endpoint vertically in source pixels.
  double y2;
  /// Selects the first scan line crossing the edge.
  std::uint32_t begin;
  /// Selects the exclusive limit of crossing scan lines.
  std::uint32_t end;
  /// Groups crossings by polygon before their covered intervals are combined.
  std::size_t polygon;
};

/// Reuses per-lane buffers while converting source masks directly to foreground runs.
struct SegmentationScratch {
  /// Borrows the current chunk destination during mask materialization.
  std::vector<RLEPair>* output = nullptr;
  /// Marks the first output pair belonging to this mask.
  std::size_t output_begin = 0;
  /// Collects horizontal crossings for pairing within a polygon.
  std::vector<double> intersections;
  /// Reuses storage for decoded COCO run lengths.
  std::vector<std::uint32_t> counts;
  /// Holds row boundaries where column-major foreground coverage changes.
  std::vector<MaskRowEvent> events;
  /// Holds scan conversion geometry for all polygons in the mask.
  std::vector<PolygonEdge> edges;
  /// Tracks indices of edges crossing the current row.
  std::vector<std::size_t> active;
  /// Collects half-open column spans for union before encoding.
  std::vector<std::pair<std::uint32_t, std::uint32_t>> intervals;

  /// Reports retained vector capacity in bytes excluding the borrowed destination.
  [[nodiscard]] std::size_t retained_bytes() const noexcept {
    return intersections.capacity() * sizeof(double) + counts.capacity() * sizeof(std::uint32_t) +
           events.capacity() * sizeof(MaskRowEvent) + edges.capacity() * sizeof(PolygonEdge) +
           active.capacity() * sizeof(std::size_t) +
           intervals.capacity() * sizeof(intervals.front());
  }

  /// Detaches the output and clears temporary contents while keeping capacity.
  void reset() noexcept {
    output = nullptr;
    intersections.clear();
    counts.clear();
    events.clear();
    edges.clear();
    active.clear();
    intervals.clear();
  }
};

/// Sorts and combines touching or overlapping column spans in place.
void merge_mask_intervals(std::vector<std::pair<std::uint32_t, std::uint32_t>>& intervals) {
  std::ranges::sort(intervals);
  std::size_t count = 0;
  for (const auto interval : intervals) {
    if (interval.first == interval.second)
      continue;
    if (count && interval.first <= intervals[count - 1].second)
      intervals[count - 1].second = std::max(interval.second, intervals[count - 1].second);
    else
      intervals[count++] = interval;
  }
  intervals.resize(count);
}

/// Converts column-major counts into row-major foreground runs by sweeping rectangle boundaries
/// without expanding individual pixels.
std::span<const RLEPair> convert_coco_counts(std::span<const std::uint32_t> counts,
                                             dataset::MaskDimensions dimensions,
                                             SegmentationScratch& scratch) {
  const auto pixels = std::uint64_t{dimensions.width} * dimensions.height;
  auto& events = scratch.events;
  events.clear();
  const auto rectangle = [&](std::uint32_t x1, std::uint32_t x2, std::uint32_t y1,
                             std::uint32_t y2) {
    if (x1 == x2 || y1 == y2)
      return;
    events.push_back({y1, x1, x2, 1});
    events.push_back({y2, x1, x2, -1});
  };
  std::uint64_t position = 0;
  bool foreground = false;
  for (auto count : counts) {
    if (count > pixels - position)
      throw std::runtime_error("COCO mask run exceeds its declared dimensions");
    const auto end = position + count;
    if (foreground && count) {
      auto x = static_cast<std::uint32_t>(position / dimensions.height);
      auto y = static_cast<std::uint32_t>(position % dimensions.height);
      auto remaining = std::uint64_t{count};
      if (y) {
        const auto length = std::min(remaining, std::uint64_t{dimensions.height - y});
        rectangle(x, x + 1, y, static_cast<std::uint32_t>(y + length));
        remaining -= length;
        ++x;
      }
      const auto columns = static_cast<std::uint32_t>(remaining / dimensions.height);
      rectangle(x, x + columns, 0, dimensions.height);
      x += columns;
      remaining %= dimensions.height;
      rectangle(x, x + 1, 0, static_cast<std::uint32_t>(remaining));
    }
    position = end;
    foreground = !foreground;
  }
  if (position != pixels)
    throw std::runtime_error("COCO mask runs do not cover their declared dimensions");
  std::ranges::sort(events, {}, &MaskRowEvent::y);
  // Endpoint counts describe the union during a row slab. Each input run adds
  // at most three rectangles; no foreground pixel is expanded.
  std::map<std::uint32_t, std::int64_t> endpoints;
  auto& output = *scratch.output;
  dataset::MaskRunEmitter emitter(output, scratch.output_begin, dimensions.width, nullptr,
                                  "COCO mask run overflow", "COCO mask run overflow");
  for (std::size_t next = 0; next < events.size();) {
    const auto y = events[next].y;
    do {
      const auto event = events[next++];
      const auto add = [&](auto x, auto delta) {
        auto& value = endpoints[x];
        value += delta;
        if (!value)
          endpoints.erase(x);
      };
      add(event.x1, event.delta);
      add(event.x2, -event.delta);
    } while (next < events.size() && events[next].y == y);
    if (next == events.size())
      break;
    scratch.intervals.clear();
    std::int64_t coverage = 0;
    std::uint32_t start = 0;
    for (const auto [x, delta] : endpoints) {
      const auto previous = coverage;
      coverage += delta;
      if (!previous && coverage)
        start = x;
      if (previous && !coverage)
        scratch.intervals.emplace_back(start, x);
    }
    emitter.slab(y, events[next].y, scratch.intervals);
  }
  return std::span(output).subspan(scratch.output_begin);
}

/// Samples polygon interiors at pixel centres and unions overlapping coverage into the borrowed run
/// buffer.
std::span<const RLEPair> rasterize_coco_polygons(const std::vector<std::vector<double>>& polygons,
                                                 dataset::MaskDimensions dimensions,
                                                 SegmentationScratch& scratch) {
  auto& edges = scratch.edges;
  edges.clear();
  for (std::size_t polygon = 0; polygon < polygons.size(); ++polygon) {
    const auto& coordinates = polygons[polygon];
    for (std::size_t point = 0; point < coordinates.size(); point += 2) {
      const auto next = (point + 2) % coordinates.size();
      const auto y1 = coordinates[point + 1], y2 = coordinates[next + 1];
      const auto [begin, end] =
          covered_pixel_span(std::min(y1, y2), std::max(y1, y2), dimensions.height);
      if (begin != end)
        edges.push_back({coordinates[point], y1, coordinates[next], y2, begin, end, polygon});
    }
  }
  std::ranges::sort(edges, {}, &PolygonEdge::begin);
  scratch.active.clear();
  auto& output = *scratch.output;
  dataset::MaskRunEmitter emitter(output, scratch.output_begin, dimensions.width, nullptr,
                                  "COCO mask run overflow", "COCO mask run overflow");
  std::size_t next = 0;
  auto y = edges.empty() ? dimensions.height : edges.front().begin;
  while (next < edges.size() || !scratch.active.empty()) {
    bool changed = std::erase_if(scratch.active, [&](auto i) { return edges[i].end <= y; }) != 0;
    while (next < edges.size() && edges[next].begin <= y) {
      scratch.active.push_back(next++);
      changed = true;
    }
    if (scratch.active.empty()) {
      if (next == edges.size())
        break;
      y = edges[next].begin;
      continue;
    }
    // Polygon membership changes only at edge events, independently of crossing
    // order inside each polygon. Vertical crossings are constant to that event.
    if (changed)
      std::ranges::sort(scratch.active,
                        [&](auto a, auto b) { return edges[a].polygon < edges[b].polygon; });
    auto slab_end = next < edges.size() ? edges[next].begin : dimensions.height;
    for (const auto i : scratch.active) {
      slab_end = std::min(slab_end, edges[i].end);
      if (edges[i].x1 != edges[i].x2)
        slab_end = y + 1;
    }
    scratch.intervals.clear();
    for (std::size_t first = 0; first < scratch.active.size();) {
      const auto polygon = edges[scratch.active[first]].polygon;
      scratch.intersections.clear();
      do {
        const auto& edge = edges[scratch.active[first++]];
        const double scan_y = static_cast<double>(y) + 0.5;
        const double denominator = edge.y2 - edge.y1;
        const double numerator = (scan_y - edge.y1) * (edge.x2 - edge.x1);
        double intersection = edge.x1 + numerator / denominator;
        if (!std::isfinite(denominator) || !std::isfinite(numerator) ||
            !std::isfinite(intersection)) {
          const double fraction = (scan_y * 0.5 - edge.y1 * 0.5) / (edge.y2 * 0.5 - edge.y1 * 0.5);
          intersection = std::lerp(edge.x1, edge.x2, fraction);
        }
        if (!std::isfinite(intersection))
          throw std::runtime_error("COCO polygon intersection is not representable");
        scratch.intersections.push_back(intersection);
      } while (first < scratch.active.size() && edges[scratch.active[first]].polygon == polygon);
      std::ranges::sort(scratch.intersections);
      for (std::size_t pair = 0; pair + 1 < scratch.intersections.size(); pair += 2)
        scratch.intervals.push_back(covered_pixel_span(
            scratch.intersections[pair], scratch.intersections[pair + 1], dimensions.width));
    }
    merge_mask_intervals(scratch.intervals);
    emitter.slab(y, slab_end, scratch.intervals);
    y = slab_end;
  }
  return std::span(output).subspan(scratch.output_begin);
}

/// Encodes polygon or RLE input, rejecting run dimensions that differ from the image and returning
/// an empty span for absent data.
[[nodiscard]] std::span<const RLEPair> encode_segmentation(
    const ParsedAnnotation::Segmentation& segmentation, const ParsedImage& image,
    SegmentationScratch& scratch) {
  if (segmentation.polygons.empty() && segmentation.counts.empty() &&
      segmentation.compressed_counts.empty())
    return {};
  const dataset::MaskDimensions dimensions{image.width, image.height};
  if (!segmentation.polygons.empty())
    return rasterize_coco_polygons(segmentation.polygons, dimensions, scratch);
  if (segmentation.width != image.width || segmentation.height != image.height)
    throw std::runtime_error("COCO mask dimensions disagree with image metadata");
  std::span<const std::uint32_t> counts = segmentation.counts;
  if (counts.empty()) {
    decode_compressed_coco_counts(segmentation.compressed_counts, scratch.counts);
    counts = scratch.counts;
  }
  return convert_coco_counts(counts, dimensions, scratch);
}

/// Decodes borrowed segmentation JSON with an independent parser and returns the appended run
/// slice.
[[nodiscard]] std::span<const RLEPair> materialize_segmentation(const ParsedAnnotation& annotation,
                                                                const ParsedImage& image,
                                                                const PaddedMappedFile& file,
                                                                simdjson::ondemand::parser& parser,
                                                                SegmentationScratch& scratch) {
  if (!annotation.has_mask)
    return {};
  scratch.output_begin = scratch.output->size();
  const auto raw = annotation.segmentation_json;
  const auto offset = static_cast<std::size_t>(raw.data() - file.data());
  simdjson::ondemand::document document = parser.iterate(
      simdjson::padded_string_view(raw.data(), raw.size(), file.capacity_from(offset)));
  ParsedAnnotation::Segmentation segmentation;
  parse_segmentation(document.get_value(), &segmentation);
  return encode_segmentation(segmentation, image, scratch);
}

/// Stores finite float-range corners and reports whether positive extents survive conversion.
[[nodiscard]] bool store_normalized_coordinates(NormalizedBox& box,
                                                const std::array<double, 4>& coordinates) noexcept {
  constexpr double limit = std::numeric_limits<float>::max();
  for (const double value : coordinates) {
    if (!std::isfinite(value) || value < -limit || value > limit)
      return false;
  }
  box.x1 = static_cast<float>(coordinates[0]);
  box.y1 = static_cast<float>(coordinates[1]);
  box.x2 = static_cast<float>(coordinates[2]);
  box.y2 = static_cast<float>(coordinates[3]);
  return box.x2 > box.x1 && box.y2 > box.y1;
}

/// Resolves image and category, derives missing bounds or area and tallies rejected records before
/// returning a candidate.
[[nodiscard]] std::optional<BoxCandidate> normalize_coco_box(
    const ParsedAnnotation& annotation, const std::vector<ParsedImage>& images,
    const std::unordered_map<std::uint64_t, std::uint32_t>& image_lookup,
    const CategoryLookup& categories, AnnotationRejectCounts* rejected,
    const PaddedMappedFile& file, simdjson::ondemand::parser& segmentation_parser,
    SegmentationScratch& scratch) {
  if (!annotation.complete) {
    ++rejected->malformed_records;
    return std::nullopt;
  }
  if (annotation.category_id >= categories.target_by_id.size() ||
      categories.target_by_id[annotation.category_id] < 0) {
    ++rejected->unmapped_categories;
    return std::nullopt;
  }
  const auto image = image_lookup.find(annotation.image_id);
  if (image == image_lookup.end()) {
    ++rejected->unknown_images;
    return std::nullopt;
  }
  const ParsedImage& metadata = images[image->second];
  std::span<const RLEPair> mask;
  std::uint64_t foreground = 0;
  double x1 = annotation.bbox[0], y1 = annotation.bbox[1];
  double x2 = x1 + annotation.bbox[2], y2 = y1 + annotation.bbox[3];
  if (!annotation.has_bbox) {
    mask = materialize_segmentation(annotation, metadata, file, segmentation_parser, scratch);
    if (mask.empty()) {
      ++rejected->malformed_records;
      return std::nullopt;
    }
    const auto bounds = dataset::row_major_mask_bounds(mask, {metadata.width, metadata.height},
                                                       annotation.has_area ? nullptr : &foreground);
    x1 = bounds.min_x;
    y1 = bounds.min_y;
    x2 = bounds.max_x;
    y2 = bounds.max_y;
  }
  if (!std::isfinite(x1) || !std::isfinite(y1) || !std::isfinite(x2) || !std::isfinite(y2)) {
    ++rejected->malformed_records;
    return std::nullopt;
  }
  if (x2 <= x1 || y2 <= y1) {
    ++rejected->degenerate_boxes;
    return std::nullopt;
  }
  BoxCandidate result;
  result.image_index = image->second;
  if (!store_normalized_coordinates(result.box, {x1 / metadata.width, y1 / metadata.height,
                                                 x2 / metadata.width, y2 / metadata.height})) {
    ++rejected->malformed_records;
    return std::nullopt;
  }
  if (annotation.has_bbox)
    mask = materialize_segmentation(annotation, metadata, file, segmentation_parser, scratch);
  result.box.class_id = static_cast<std::uint8_t>(categories.target_by_id[annotation.category_id]);
  result.box.flags = annotation.flags | (annotation.has_mask ? kAnnotationMask : 0U);
  result.box.annotation_id = annotation.id;
  result.box.source_category_id = annotation.category_id;
  if (!annotation.has_area && annotation.has_bbox && annotation.has_mask)
    for (const auto& run : mask)
      foreground += run.length;
  result.box.original_area = annotation.has_area   ? annotation.area
                             : annotation.has_mask ? static_cast<double>(foreground)
                                                   : (x2 - x1) * (y2 - y1);
  if (!std::isfinite(result.box.original_area)) {
    ++rejected->malformed_records;
    return std::nullopt;
  }
  result.mask_rle = mask;
  return result;
}

/// Seeds index metadata with source provenance and combined rejection counts from all workers.
[[nodiscard]] NormalizedAnnotationBuilder begin_normalized_index_result(
    const BenchmarkDatasetSource source, const std::string& split, std::string annotation_sha256,
    const std::span<const AnnotationRejectCounts> worker_rejected) {
  NormalizedAnnotationBuilder result;
  result.source = source;
  result.split = split;
  result.annotation_sha256 = std::move(annotation_sha256);
  for (const auto& local : worker_rejected)
    result.rejected.accumulate(local, "annotation rejection count overflow");
  return result;
}

/// Builds shared provenance, record counts and rejection fields inside the enabled trace callback
/// for parser-specific extension.
template <class Index>
[[nodiscard]] nlohmann::json normalized_index_trace_json(const Index& index) {
  return nlohmann::json{{"source", benchmark_source_name(index.source)},
                        {"split", index.split},
                        {"images", index.images.size()},
                        {"boxes", index.boxes.size()},
                        {"raw_records", index.rejected.raw_records},
                        {"unmapped", index.rejected.unmapped_categories},
                        {"malformed", index.rejected.malformed_records},
                        {"degenerate", index.rejected.degenerate_boxes},
                        {"duplicates", index.rejected.duplicate_boxes}};
}

/// Owns a lane's admitted entries and run storage until ordered assembly.
struct AnnotationChunk {
  /// Pairs an image row with one box referring to local runs.
  struct Entry {
    /// Selects the destination row in the parsed image table.
    std::uint32_t image;
    /// Stores the source ordinal and mask offset relative to this chunk.
    NormalizedBox box;
  };

  /// Collects candidates in local processing order.
  std::vector<Entry> boxes;
  /// Owns the contiguous mask pairs referenced by local boxes.
  std::vector<RLEPair> runs;

  /// Records the source offset and converts a borrowed local mask slice into an offset and checked
  /// count.
  void append(BoxCandidate candidate, std::uint64_t ordinal) {
    candidate.box.source_ordinal = ordinal;
    candidate.box.mask_rle_offset =
        candidate.mask_rle.empty()
            ? runs.size()
            : static_cast<std::size_t>(candidate.mask_rle.data() - runs.data());
    candidate.box.mask_rle_pairs = checked_cast<std::uint32_t>(
        candidate.mask_rle.size(), "normalized mask run count overflow");
    boxes.push_back({candidate.image_index, candidate.box});
  }
};

/// Orders boxes by image and source offset and seals their runs, retaining empty images only when
/// requested.
NormalizedAnnotationIndex assemble_annotation_chunks(
    NormalizedAnnotationBuilder metadata, std::span<const ParsedImage> images,
    std::vector<AnnotationChunk>& chunks, bool keep_empty,
    mmltk::common::concurrency::CancellationObservation cancellation, CompileExecution* execution,
    const BenchmarkTraceSink& trace) {
  /// Locates a sortable box without moving the underlying chunk data.
  struct Reference {
    /// Selects the owning annotation buffer.
    std::size_t chunk;
    /// Indexes the entry inside that buffer.
    std::size_t box;
  };

  std::size_t total = 0, runs = 0;
  for (const auto& chunk : chunks) {
    total = mmltk::common::math::checked_add(total, chunk.boxes.size(),
                                             "normalized box count overflow");
    runs =
        mmltk::common::math::checked_add(runs, chunk.runs.size(), "normalized run count overflow");
  }
  NormalizedAnnotationIndex output;
  const auto assemble = [&](std::size_t) {
    std::vector<Reference> ordered;
    ordered.reserve(total);
    for (std::size_t chunk = 0; chunk < chunks.size(); ++chunk)
      for (std::size_t box = 0; box < chunks[chunk].boxes.size(); ++box)
        ordered.push_back({chunk, box});
    const auto entry = [&](Reference ref) -> const AnnotationChunk::Entry& {
      return chunks[ref.chunk].boxes[ref.box];
    };
    std::ranges::sort(ordered, [&](Reference a, Reference b) {
      return std::pair{entry(a).image, entry(a).box.source_ordinal} <
             std::pair{entry(b).image, entry(b).box.source_ordinal};
    });
    NormalizedAnnotationAssembler result(std::move(metadata), images.size(), total, runs,
                                         cancellation);
    std::size_t cursor = 0;
    for (std::size_t image = 0; image < images.size(); ++image) {
      throw_if_benchmark_cancelled(cancellation);
      const bool populated = cursor < ordered.size() && entry(ordered[cursor]).image == image;
      if (keep_empty || populated)
        result.begin_image({images[image].id, 0, 0, images[image].width, images[image].height,
                            images[image].shard, 0});
      while (cursor < ordered.size() && entry(ordered[cursor]).image == image) {
        const auto ref = ordered[cursor++];
        auto box = entry(ref).box;
        const auto mask =
            std::span(chunks[ref.chunk].runs)
                .subspan(static_cast<std::size_t>(box.mask_rle_offset), box.mask_rle_pairs);
        result.append_box(box, mask);
      }
    }
    output = result.finish(trace);
  };
  const auto workspace = mmltk::common::math::checked_add(
      mmltk::common::math::checked_multiply(std::uint64_t{total}, std::uint64_t{sizeof(Reference)},
                                            "normalized ordering workspace overflow"),
      std::uint64_t{65536}, "normalized ordering workspace overflow");
  if (execution)
    execution->run(CompileTaskKind::Metadata, {workspace, 0}, assemble);
  else
    assemble(0);
  return output;
}

/// Splits CSV records using borrowed input and reusable storage for escaped values.
class CsvFields final {
  /// Describes a field by offset until decoded storage stops growing.
  struct Field {
    /// Locates the first byte in the original or decoded buffer.
    std::size_t begin;
    /// Counts bytes in the resulting field.
    std::size_t length;
    /// Selects the unescaped buffer as the field's backing.
    bool decoded;
  };

  /// Retains offsets across reallocations during unescaping.
  std::vector<Field> positions_;
  /// Owns the view array returned for the current line.
  std::vector<std::string_view> fields_;
  /// Holds unescaped characters until the next parse.
  std::string decoded_;

public:
  /// Returns views valid until the next parse or destruction and requiring the original line to
  /// stay alive.
  std::span<const std::string_view> parse(std::string_view line) {
    positions_.clear();
    fields_.clear();
    decoded_.clear();
    std::size_t begin = 0;
    while (begin <= line.size()) {
      if (begin < line.size() && line[begin] == '"') {
        const auto offset = decoded_.size();
        auto cursor = begin + 1;
        bool closed = false;
        while (cursor < line.size()) {
          if (line[cursor] != '"') {
            decoded_.push_back(line[cursor++]);
            continue;
          }
          if (cursor + 1 < line.size() && line[cursor + 1] == '"') {
            decoded_.push_back('"');
            cursor += 2;
          } else {
            ++cursor;
            closed = true;
            break;
          }
        }
        if (!closed || (cursor < line.size() && line[cursor] != ','))
          throw std::runtime_error("malformed quoted CSV field in benchmark annotations");
        positions_.push_back({offset, decoded_.size() - offset, true});
        if (cursor == line.size())
          break;
        begin = cursor + 1;
      } else {
        const auto comma = line.find(',', begin);
        const auto end = comma == std::string_view::npos ? line.size() : comma;
        positions_.push_back({begin, end - begin, false});
        if (comma == std::string_view::npos)
          break;
        begin = comma + 1;
      }
    }
    // Resolve views after the last possible decoded-buffer relocation.
    fields_.reserve(positions_.size());
    for (const auto& field : positions_)
      fields_.emplace_back((field.decoded ? decoded_.data() : line.data()) + field.begin,
                           field.length);
    return fields_;
  }
};

/// Requires exactly sixteen hexadecimal digits identifying an Open Images asset.
[[nodiscard]] std::uint64_t parse_hex_image_id(const std::string_view value) {
  std::uint64_t image_id = 0U;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), image_id, 16);
  if (value.size() != 16U || parsed.ec != std::errc{} ||
      parsed.ptr != value.data() + value.size()) {
    throw std::runtime_error("Open Images annotation has an invalid image ID");
  }
  return image_id;
}

/// Requires an entire field to parse as a finite coordinate.
[[nodiscard]] double parse_csv_double(const std::string_view value) {
  double parsed_value = 0.0;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), parsed_value);
  if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
      !std::isfinite(parsed_value)) {
    throw std::runtime_error("Open Images annotation has an invalid coordinate");
  }
  return parsed_value;
}

/// Associates an accepted Open Images row with its hexadecimal image identity.
struct OpenImagesCandidate {
  /// Identifies the image used to group consecutive accepted rows.
  std::uint64_t image_id = 0U;
  /// Preserves mapped class, normalized coordinates and fractional area pending JPEG dimensions.
  NormalizedBox box;
};

/// Validates fixed columns and any group flag, returning no candidate and recording the rejection
/// for an invalid or unmapped row.
[[nodiscard]] std::optional<OpenImagesCandidate> parse_open_images_line(
    const std::string_view line, const std::unordered_map<std::string_view, std::uint8_t>& mappings,
    AnnotationRejectCounts* rejected) {
  ++rejected->raw_records;
  try {
    std::array<std::string_view, 8> fields{};
    std::size_t begin = 0U;
    for (std::size_t field = 0U; field < fields.size(); ++field) {
      const std::size_t comma = line.find(',', begin);
      const std::size_t end = comma == std::string_view::npos ? line.size() : comma;
      if (begin == end || line[begin] == '"' ||
          (field + 1U < fields.size() && comma == std::string_view::npos)) {
        throw std::runtime_error("Open Images bounding-box row has invalid fixed columns");
      }
      fields[field] = line.substr(begin, end - begin);
      begin = comma == std::string_view::npos ? line.size() : comma + 1U;
    }
    const auto category = mappings.find(fields[2]);
    if (category == mappings.end()) {
      ++rejected->unmapped_categories;
      return std::nullopt;
    }
    const double x1 = parse_csv_double(fields[4]);
    const double x2 = parse_csv_double(fields[5]);
    const double y1 = parse_csv_double(fields[6]);
    const double y2 = parse_csv_double(fields[7]);
    if (x2 <= x1 || y2 <= y1) {
      ++rejected->degenerate_boxes;
      return std::nullopt;
    }
    OpenImagesCandidate candidate;
    candidate.image_id = parse_hex_image_id(fields[0]);
    if (!store_normalized_coordinates(candidate.box, {x1, y1, x2, y2})) {
      ++rejected->malformed_records;
      return std::nullopt;
    }
    candidate.box.class_id = category->second;
    candidate.box.flags = kAnnotationCategory;
    // Standard Open Images extras: IsOccluded, IsTruncated, IsGroupOf.
    for (std::size_t column = 8U; column <= 10U && begin < line.size(); ++column) {
      const auto comma = line.find(',', begin);
      const auto end = comma == std::string_view::npos ? line.size() : comma;
      if (column == 10U) {
        const auto group = parse_csv_double(line.substr(begin, end - begin));
        if (group != 0.0 && group != 1.0)
          throw std::runtime_error("invalid Open Images IsGroupOf flag");
        if (group == 1.0)
          candidate.box.flags |= kAnnotationCrowd;
      }
      begin = comma == std::string_view::npos ? line.size() : comma + 1U;
    }
    candidate.box.source_category_id = encode_open_images_category(fields[2]);
    // Open Images dimensions arrive with the cached JPEG. Resolve bbox area then.
    candidate.box.original_area = (x2 - x1) * (y2 - y1);
    if (!std::isfinite(candidate.box.original_area)) {
      ++rejected->malformed_records;
      return std::nullopt;
    }
    return candidate;
  } catch (const std::exception&) {
    ++rejected->malformed_records;
    return std::nullopt;
  }
}

/// Partitions mapped bytes at line boundaries, optionally skipping a required header and targeting
/// 256 KiB chunks when bounded.
[[nodiscard]] std::vector<ByteRange> newline_ranges(const PaddedMappedFile& file,
                                                    int requested_workers, bool bounded = false,
                                                    bool header = true) {
  std::size_t begin = 0;
  if (header) {
    const auto* newline = static_cast<const char*>(std::memchr(file.data(), '\n', file.size()));
    if (!newline)
      throw std::runtime_error("benchmark CSV annotation file has no header line");
    begin = static_cast<std::size_t>(newline - file.data()) + 1;
  }
  const auto bytes = file.size() - begin;
  const auto workers = static_cast<std::size_t>(effective_worker_count(requested_workers, bytes));
  const auto step = bounded ? std::size_t{262144}
                            : std::max<std::size_t>(1, bytes / workers + (bytes % workers != 0));
  std::vector<ByteRange> ranges;
  do {
    auto end = begin + std::min(step, file.size() - begin);
    while (end < file.size() && file.data()[end - 1] != '\n')
      ++end;
    ranges.push_back({begin, end});
    begin = end;
  } while (begin < file.size());
  return ranges;
}

/// Visits nonempty borrowed lines without CRLF terminators and checks cancellation every 4096
/// lines.
void for_each_csv_line(const PaddedMappedFile& file, const ByteRange range,
                       mmltk::common::concurrency::CancellationObservation cancel_requested,
                       const std::function<void(std::string_view)>& callback) {
  std::size_t begin = range.begin;
  std::uint64_t line_count = 0U;
  while (begin < range.end) {
    std::size_t end = begin;
    while (end < range.end && file.data()[end] != '\n') {
      ++end;
    }
    std::size_t content_end = end;
    if (content_end > begin && file.data()[content_end - 1U] == '\r') {
      --content_end;
    }
    if (content_end > begin) {
      callback(std::string_view(file.data() + begin, content_end - begin));
    }
    begin = end < range.end ? end + 1U : end;
    if ((++line_count & 4095U) == 0U) {
      throw_if_benchmark_cancelled(cancel_requested);
    }
  }
}

/// Requires each fixed class ID to appear exactly once with its expected name and a valid target
/// mapping.
void validate_open_images_classes(const std::filesystem::path& path,
                                  const std::span<const StringCategoryMapping> mappings,
                                  const AnnotationParseOptions& options) {
  PaddedMappedFile classes(path);
  std::unordered_map<std::string_view, std::string_view> expected;
  expected.reserve(mappings.size());
  for (const StringCategoryMapping& mapping : mappings) {
    if (!expected.emplace(mapping.source_id, mapping.expected_name).second ||
        mapping.target_id >= coco80_class_names().size()) {
      throw std::runtime_error("Open Images fixed category mapping contains a duplicate");
    }
  }
  std::unordered_set<std::string_view> matched;
  for (const auto range : newline_ranges(classes, 1, true, false)) {
    const auto consume = [&](std::size_t) {
      CsvFields scratch;
      std::size_t rows = 0;
      for_each_csv_line(classes, range, options.cancel_requested, [&](const std::string_view line) {
        const auto fields = scratch.parse(line);
        if (fields.size() < 2U)
          throw std::runtime_error("Open Images class description row is malformed");
        const auto found = expected.find(fields[0]);
        if (found != expected.end() &&
            (fields[1] != found->second || !matched.emplace(found->first).second))
          throw std::runtime_error("Open Images class metadata disagrees with its fixed mapping");
        if (options.execution && ++rows % 64 == 0)
          options.execution->cooperate();
      });
    };
    if (options.execution)
      options.execution->run(
          CompileTaskKind::Metadata,
          {mmltk::common::math::checked_multiply(std::uint64_t{range.end - range.begin}, 64U,
                                                 "Open Images class workspace overflow"),
           0},
          consume);
    else
      consume(0);
  }
  if (matched.size() != expected.size()) {
    throw std::runtime_error("Open Images class metadata is missing a required mapped class");
  }
}
}  // namespace

NormalizedAnnotationIndex parse_coco_style_annotations(
    const std::filesystem::path& json_path, std::string annotation_sha256,
    const std::span<const NumericCategoryMapping> mappings, const AnnotationParseOptions& options) {
  auto producer = options.execution
                      ? options.execution->open_class(detail::CompileWorkClass::Annotations)
                      : CompileExecution::Producer{};
  auto handles = options.input_allowance ? options.input_allowance
                 : options.execution
                     ? options.execution->reserve(CompileResources::handles(1, false))
                     : CompileAllowance{};
  PaddedMappedFile file(json_path);
  constexpr std::array<std::string_view, 3> fields{"images", "annotations", "categories"};
  const CategoryLookup category_lookup = make_numeric_lookup(mappings);
  NumericCategoryAdmission category_admission(category_lookup);
  const int workers = options.execution ? static_cast<int>(options.execution->workers())
                                        : effective_worker_count(options.num_workers, file.size());
  std::vector<std::vector<ParsedImage>> worker_images(static_cast<std::size_t>(workers));
  std::vector<ParsedImage> images;
  std::unordered_map<std::uint64_t, std::uint32_t> image_lookup;
  const auto join_images = [&](std::size_t) {
    std::size_t image_count = 0;
    for (const auto& local : worker_images)
      image_count = mmltk::common::math::checked_add(image_count, local.size(),
                                                     "benchmark image count overflow");
    images.reserve(image_count);
    for (auto& local : worker_images) {
      images.insert(images.end(), std::make_move_iterator(local.begin()),
                    std::make_move_iterator(local.end()));
      std::vector<ParsedImage>().swap(local);
    }
    std::ranges::sort(images, {}, &ParsedImage::id);
    if (images.empty() ||
        std::ranges::adjacent_find(images, {}, &ParsedImage::id) != images.end() ||
        (options.expected_image_count != 0U && images.size() != options.expected_image_count))
      throw AnnotationDocumentRejected("benchmark source image metadata count or IDs are invalid");
    image_lookup.reserve(images.size());
    for (std::size_t index = 0; index < images.size(); ++index)
      image_lookup.emplace(images[index].id,
                           checked_cast<std::uint32_t>(index, "benchmark image index overflow"));
  };
  std::vector<AnnotationChunk> chunks(static_cast<std::size_t>(workers));
  std::vector<AnnotationRejectCounts> worker_rejected(static_cast<std::size_t>(workers));
  // Independent parsers cannot invalidate a borrowed outer document. Capacity
  // survives adjacent chunks with its charged lane, until pressure or pass retirement.
  std::vector<simdjson::ondemand::parser> parsers(static_cast<std::size_t>(workers));
  std::vector<simdjson::ondemand::parser> segmentation_parsers(static_cast<std::size_t>(workers));
  std::vector<SegmentationScratch> segmentation_scratch(static_cast<std::size_t>(workers));
  std::optional<CompileExecution::Workspace> parser_workspace;
  if (options.execution)
    parser_workspace.emplace(*options.execution, [&](std::size_t lane) noexcept {
      segmentation_scratch[lane] = {};
      segmentation_parsers[lane] = simdjson::ondemand::parser{};
      parsers[lane] = simdjson::ondemand::parser{};
    });
  auto* workspace = parser_workspace ? &*parser_workspace : nullptr;
  const auto parse_annotations = [&](std::span<const ByteRange> rows) {
    parallel_object_array(
        file, rows, workers, parsers, workspace, options.cancel_requested,
        [&](const int worker, simdjson::ondemand::object object, std::uint64_t ordinal) {
          auto& scratch = segmentation_scratch[static_cast<std::size_t>(worker)];
          scratch.reset();
          auto& rejected = worker_rejected[static_cast<std::size_t>(worker)];
          ++rejected.raw_records;
          auto& chunk = chunks[static_cast<std::size_t>(worker)];
          const auto first_run = chunk.runs.size();
          scratch.output = &chunk.runs;
          std::optional<BoxCandidate> candidate;
          try {
            const auto annotation = parse_annotation_object(object);
            candidate = normalize_coco_box(
                annotation, images, image_lookup, category_lookup, &rejected, file,
                segmentation_parsers[static_cast<std::size_t>(worker)], scratch);
          } catch (const simdjson::simdjson_error&) {
            chunk.runs.resize(first_run);
            ++rejected.malformed_records;
            return;
          } catch (const std::runtime_error&) {
            chunk.runs.resize(first_run);
            ++rejected.malformed_records;
            return;
          }
          if (candidate)
            chunk.append(std::move(*candidate), ordinal);
          else
            chunk.runs.resize(first_run);
        },
        options.execution,
        [&](int worker) {
          MMLTK_BENCHMARK_TRACE(
              options.trace, "benchmark.annotations.workspace",
              {"retained_sparse_bytes",
               segmentation_scratch[static_cast<std::size_t>(worker)].retained_bytes()});
        });
  };
  bool images_complete = false, categories_complete = false;
  std::vector<ByteRange> pending_annotations;
  discover_json_arrays(
      file, fields, false,
      [&](std::size_t field, std::span<const ByteRange> rows, bool complete) {
        if (field == 0) {
          parallel_object_array(
              file, rows, workers, parsers, workspace, options.cancel_requested,
              [&](int worker, simdjson::ondemand::object object, std::uint64_t) {
                worker_images[static_cast<std::size_t>(worker)].push_back(
                    parse_image_object(object, options.source));
              },
              options.execution);
          if (complete) {
            if (options.execution)
              options.execution->run(CompileTaskKind::Metadata, {65536, 0}, join_images);
            else
              join_images(0);
            images_complete = true;
          }
        } else if (field == 2) {
          validate_numeric_categories(file, rows, parsers, workspace, category_admission, complete,
                                      options.cancel_requested, options.execution);
          categories_complete = complete;
        } else if (images_complete && categories_complete)
          parse_annotations(rows);
        else
          pending_annotations.insert(pending_annotations.end(), rows.begin(), rows.end());
        if (images_complete && categories_complete && !pending_annotations.empty()) {
          parse_annotations(pending_annotations);
          std::vector<ByteRange>().swap(pending_annotations);
        }
      },
      options.cancel_requested, options.execution);
  auto metadata = begin_normalized_index_result(options.source, options.split,
                                                std::move(annotation_sha256), worker_rejected);
  auto result = assemble_annotation_chunks(
      std::move(metadata), images, chunks, options.keep_images_without_mapped_boxes,
      options.cancel_requested, options.execution, options.trace);
  trace_benchmark_event(options.trace, "benchmark.annotations.indexed", [&] {
    nlohmann::json event = normalized_index_trace_json(result);
    event["mask_rle_pairs"] = result.mask_rle_pairs.size();
    return event;
  });
  return result;
}

NormalizedAnnotationIndex parse_open_images_annotations(
    const std::filesystem::path& boxes_csv_path, const std::filesystem::path& classes_csv_path,
    std::string annotation_sha256, const std::span<const StringCategoryMapping> mappings,
    const AnnotationParseOptions& options) {
  auto producer = options.execution
                      ? options.execution->open_class(detail::CompileWorkClass::Annotations)
                      : CompileExecution::Producer{};
  auto handles = options.input_allowance ? options.input_allowance
                 : options.execution
                     ? options.execution->reserve(CompileResources::handles(1, false))
                     : CompileAllowance{};
  validate_open_images_classes(classes_csv_path, mappings, options);
  std::unordered_map<std::string_view, std::uint8_t> category_lookup;
  category_lookup.reserve(mappings.size());
  for (const StringCategoryMapping& mapping : mappings) {
    if (!category_lookup.emplace(mapping.source_id, mapping.target_id).second) {
      throw std::runtime_error("Open Images category mapping contains a duplicate MID");
    }
  }
  PaddedMappedFile file(boxes_csv_path);
  const std::vector<ByteRange> ranges =
      newline_ranges(file, options.num_workers, options.execution != nullptr);
  const int workers = effective_worker_count(options.num_workers, ranges.size());

  /// Counts consecutive accepted boxes for one image within a CSV partition.
  struct ImageRun {
    /// Identifies matching image groups across adjacent partition boundaries.
    std::uint64_t image_id = 0U;
    /// Counts admitted boxes with overflow checked again when boundary groups merge.
    std::uint32_t count = 0U;
  };

  std::vector<std::vector<ImageRun>> worker_runs(ranges.size());
  std::vector<std::vector<OpenImagesCandidate>> candidates(ranges.size());
  std::vector<AnnotationRejectCounts> worker_rejected(ranges.size());
  annotation_ranges(
      options.execution, ranges.size(), workers,
      [&](const int, const std::size_t begin, const std::size_t end) {
        for (std::size_t range_index = begin; range_index < end; ++range_index) {
          auto& runs = worker_runs[range_index];
          auto& rejected = worker_rejected[range_index];
          for_each_csv_line(
              file, ranges[range_index], options.cancel_requested,
              [&](const std::string_view line) {
                auto candidate = parse_open_images_line(line, category_lookup, &rejected);
                if (!candidate) {
                  return;
                }
                candidate->box.source_ordinal =
                    static_cast<std::uint64_t>(line.data() - file.data());
                candidates[range_index].push_back(*candidate);
                if (runs.empty() || runs.back().image_id != candidate->image_id) {
                  if (!runs.empty() && candidate->image_id < runs.back().image_id) {
                    throw std::runtime_error(
                        "Open Images bounding boxes are not sorted by image ID");
                  }
                  runs.push_back(ImageRun{candidate->image_id, 1U});
                } else {
                  if (runs.back().count == std::numeric_limits<std::uint32_t>::max()) {
                    throw std::overflow_error("Open Images per-image annotation count overflow");
                  }
                  ++runs.back().count;
                }
              });
        }
      });
  std::uint64_t run_count = 0;
  for (const auto& runs : worker_runs)
    run_count = mmltk::common::math::checked_add(run_count, std::uint64_t{runs.size()},
                                                 "Open Images boundary workspace overflow");
  NormalizedAnnotationIndex result;
  const auto assemble = [&](std::size_t) {
    std::vector<ImageRun> merged;
    merged.reserve(checked_cast<std::size_t>(run_count, "Open Images boundary run count overflow"));
    for (auto& runs : worker_runs) {
      for (const ImageRun run : runs) {
        if (!merged.empty() && merged.back().image_id == run.image_id) {
          if (run.count > std::numeric_limits<std::uint32_t>::max() - merged.back().count) {
            throw std::overflow_error("Open Images merged per-image annotation count overflow");
          }
          merged.back().count += run.count;
        } else {
          if (!merged.empty() && run.image_id < merged.back().image_id) {
            throw std::runtime_error("Open Images partition merge is not ordered");
          }
          merged.push_back(run);
        }
      }
    }
    if (merged.empty()) {
      throw std::runtime_error("Open Images has no mapped bounding-box images");
    }
    std::vector<std::uint64_t> offsets(merged.size() + 1U, 0U);
    for (std::size_t index = 0; index < merged.size(); ++index)
      offsets[index + 1] =
          mmltk::common::math::checked_add(offsets[index], std::uint64_t{merged[index].count},
                                           "Open Images annotation offset overflow");
    auto metadata =
        begin_normalized_index_result(BenchmarkDatasetSource::kOpenImagesV7, options.split,
                                      std::move(annotation_sha256), worker_rejected);
    NormalizedAnnotationAssembler assembly(
        std::move(metadata), merged.size(),
        checked_cast<std::size_t>(offsets.back(), "Open Images box count overflow"), 0,
        options.cancel_requested);
    std::optional<std::uint64_t> previous;
    for (auto& chunk : candidates)
      for (auto& candidate : chunk) {
        throw_if_benchmark_cancelled(options.cancel_requested);
        if (!previous || *previous != candidate.image_id) {
          assembly.begin_image({candidate.image_id, 0, 0, 0, 0, 0, 0});
          previous = candidate.image_id;
        }
        assembly.append_box(candidate.box, {});
      }
    result = assembly.finish(options.trace);
  };
  const auto workspace = mmltk::common::math::checked_add(
      mmltk::common::math::checked_multiply(run_count,
                                            std::uint64_t{sizeof(ImageRun) + sizeof(std::uint64_t)},
                                            "Open Images boundary workspace overflow"),
      std::uint64_t{65536}, "Open Images boundary workspace overflow");
  if (options.execution)
    options.execution->run(CompileTaskKind::Metadata, {workspace, 0}, assemble);
  else
    assemble(0);
  trace_benchmark_event(options.trace, "benchmark.annotations.indexed",
                        [&] { return normalized_index_trace_json(result); });
  return result;
}
}  // namespace mmltk::backend::data::benchmark_internal
