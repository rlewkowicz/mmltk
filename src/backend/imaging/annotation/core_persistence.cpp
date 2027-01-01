module;
#include "backend/imaging/annotation_shape.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include "common/io/json_file.h"
#include "frameworks/serialization/serialization.h"
#include "frameworks/serialization/json_wire.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/imaging/mask_rle_text.h"
module mmltk.backend.imaging.annotation.core;

namespace mmltk::backend::imaging::annotation {
namespace {
/// Represent persisted category metadata and individual scene records.
using json = nlohmann::json;
/// Access shared dataset class validation and capacity limits.
namespace catalog = mmltk::backend::data::catalog;
/// Required version string when category metadata is present.
constexpr std::string_view kAnnotationCategoriesSchemaVersion = "3.0";
/// Advertise PNG encoding for saved scene images.
constexpr std::string_view kAnnotationImageFormat = "png";
/// Declare absolute pixel corners for persisted bounds.
constexpr std::string_view kAnnotationBoxFormat = "xyxy_absolute_pixels";
/// Declare foreground intervals using flattened row-major starts and lengths.
constexpr std::string_view kAnnotationMaskFormat = "rle_row_major_start_length";
/// Represent a background scene by an empty annotation file.
constexpr std::string_view kAnnotationBackgroundAnnotationPolicy = "empty_jsonl_file";
/// Borrow canonical shape spellings in discriminator order for metadata checks.
constexpr auto& kAnnotationShapeTypes = kAnnotationSceneNames<AnnotationShapeType>;

/// Decode an exact shape spelling or throw for an unsupported value.
AnnotationShapeType annotation_shape_type_from_name(const std::string_view shape_type_name) {
  if (const auto type = annotation_scene_value<AnnotationShapeType>(shape_type_name))
    return *type;
  throw std::runtime_error("unsupported `shape_type` value `" + std::string(shape_type_name) + "`");
}

/// Reject incompatible format fields, version, background policy or ordered shape names.
void validate_annotation_categories_meta(const json& meta) {
  const auto require_string = [&](const char* key, const std::string_view expected) {
    const auto field = meta.find(key);
    if (field == meta.end() || !field->is_string() || field->get<std::string>() != expected) {
      throw std::runtime_error("annotation categories meta: unexpected `" + std::string(key) + "`");
    }
  };
  const auto require_shape_types = [&]() {
    const auto field = meta.find("shape_types");
    if (field == meta.end() || !field->is_array() ||
        field->size() != kAnnotationShapeTypes.size()) {
      throw std::runtime_error("annotation categories meta: unexpected `shape_types`");
    }
    for (std::size_t index = 0; index < kAnnotationShapeTypes.size(); ++index) {
      if (!(*field)[index].is_string() ||
          (*field)[index].get<std::string>() != kAnnotationShapeTypes[index]) {
        throw std::runtime_error("annotation categories meta: unexpected `shape_types`");
      }
    }
  };
  require_string("version", kAnnotationCategoriesSchemaVersion);
  require_string("image_format", kAnnotationImageFormat);
  require_string("bbox_format", kAnnotationBoxFormat);
  require_string("mask_format", kAnnotationMaskFormat);
  require_string("background_annotation_policy", kAnnotationBackgroundAnnotationPolicy);
  require_shape_types();
}

/// Require a nonempty decimal digit sequence for a numeric scene stem.
bool all_digits(std::string_view value) {
  return !value.empty() &&
         std::ranges::all_of(value, [](const unsigned char ch) { return std::isdigit(ch) != 0; });
}

/// Advance beyond the largest numeric PNG stem, starting at one for a new partition.
std::uint32_t next_scene_index(const std::filesystem::path& split_dir) {
  std::uint32_t maximum = 0;
  if (!std::filesystem::exists(split_dir)) {
    return 1;
  }
  for (const auto& entry : std::filesystem::directory_iterator(split_dir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".png") {
      continue;
    }
    const std::string stem = entry.path().stem().string();
    if (!all_digits(stem)) {
      continue;
    }
    maximum = std::max(maximum, static_cast<std::uint32_t>(std::stoul(stem)));
  }
  return maximum + 1U;
}

/// Pad a decimal scene number to at least six digits.
std::string format_scene_name(const std::uint32_t scene_index) {
  return std::format("{:06}", scene_index);
}

/// Serialize class identity and include keypoints and connections when present.
json category_json(const AnnotationCategory& category) {
  json payload{
    {"id", category.id},
    {"name", category.name},
  };
  if (!category.keypoints.empty()) {
    payload["keypoints"] = category.keypoints;
  }
  if (!category.skeleton_edges.empty()) {
    payload["skeleton_edges"] = json::array();
    for (const AnnotationCategorySkeletonEdge& edge : category.skeleton_edges) {
      payload["skeleton_edges"].push_back({edge.source_index, edge.target_index});
    }
  }
  return payload;
}

/// Count regular PNG files as annotated scenes with zero recorded backgrounds.
json category_split_stats(const std::filesystem::path& split_dir) {
  std::uint64_t total = 0;
  if (std::filesystem::exists(split_dir)) {
    for (const auto& entry : std::filesystem::directory_iterator(split_dir)) {
      if (entry.is_regular_file() && entry.path().extension() == ".png") {
        ++total;
      }
    }
  }
  return json{
    {"total", total},
    {"background", 0},
    {"annotated", total},
  };
}

/// Append one manifest record and throw with the path on failure.
void append_jsonl(const std::filesystem::path& path, const json& entry) {
  mmltk::common::io::throw_on_json_write_failure(mmltk::common::io::append_json_line(path, entry),
                                                 path, "JSONL manifest");
}

/// Store a pixel position as horizontal then vertical coordinates.
json point_to_json(const AnnotationPoint& point) {
  return json::array({point.x, point.y});
}

/// Store both corners as four consecutive integer coordinates.
json box_to_json(const AnnotationBox& box) {
  return json::array({box.x1, box.y1, box.x2, box.y2});
}

/// Visit the concrete shape to preserve editable geometry alongside resolved masks.
json serialize_annotation_shape_payload(const AnnotationFrame& frame,
                                        const AnnotationObject& object) {
  return std::visit(
      [&frame](const auto& shape) -> json {
        /// Select the serialization branch from the unqualified geometry type.
        using T = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<T, AnnotationBoxShape> ||
                      std::is_same_v<T, AnnotationMaskShape>) {
          return json{
            {"box_xyxy", box_to_json(annotation_box_to_frame(frame, shape.box))},
          };
        } else if constexpr (std::is_same_v<T, AnnotationPointShape>) {
          return json{
            {"xy", point_to_json(annotation_capture_point_to_frame_unclipped(frame, shape.point))},
          };
        } else if constexpr (std::is_same_v<T, AnnotationSplineShape>) {
          json knots = json::array();
          for (const AnnotationSplineKnot& knot : shape.knots) {
            json payload{
              {"xy",
               point_to_json(annotation_capture_point_to_frame_unclipped(frame, knot.position))},
              {"handle_mode", annotation_spline_handle_mode_name(knot.handle_mode)},
            };
            if (knot.in_handle.enabled) {
              payload["in_handle_xy"] = point_to_json(
                  annotation_capture_point_to_frame_unclipped(frame, knot.in_handle.position));
            }
            if (knot.out_handle.enabled) {
              payload["out_handle_xy"] = point_to_json(
                  annotation_capture_point_to_frame_unclipped(frame, knot.out_handle.position));
            }
            knots.push_back(std::move(payload));
          }
          return json{
            {"closed", shape.closed},
            {"knots", std::move(knots)},
          };
        } else if constexpr (std::is_same_v<T, AnnotationSkeletonShape>) {
          json nodes = json::array();
          for (const AnnotationSkeletonNode& node : shape.nodes) {
            nodes.push_back(json{
              {"key", node.key},
              {"visibility", static_cast<std::uint8_t>(node.visibility)},
              {"xy", point_to_json(annotation_capture_point_to_frame_unclipped(frame, node.point))},
            });
          }
          json edges = json::array();
          for (const AnnotationSkeletonEdge& edge : shape.edges) {
            edges.push_back({edge.source_index, edge.target_index});
          }
          json payload{{"nodes", std::move(nodes)}, {"edges", std::move(edges)}};
          if (!shape.schema.names.empty()) {
            catalog::validate_keypoint_schema(shape.schema);
            /// Encode validated keypoint schemas through bounded CBOR before writing JSON.
            namespace serial = mmltk::frameworks::serialization;
            constexpr serial::wire::Limits limits{.max_bytes = 128U * 1024U,
                                                  .max_items = 128U * 1024U};
            serial::wire::ByteBuffer bytes;
            if (!serial::encode(shape.schema, bytes, limits))
              throw std::runtime_error("annotation keypoint schema exceeds serialization limits");
            payload["schema"] = serial::json_from_cbor({bytes, {}}, limits);
          }
          return payload;
        } else {
          return json::object();
        }
      },
      object.shape);
}

/// Read two numeric coordinates. Wrong array shape yields no point and conversion errors propagate.
std::optional<AnnotationPoint> annotation_point_from_json(const json& value) {
  if (!value.is_array() || value.size() != 2U) {
    return std::nullopt;
  }
  return AnnotationPoint{
    value.at(0).get<float>(),
    value.at(1).get<float>(),
  };
}

/// Read four integer corners. Wrong array shape yields no box and conversion errors propagate.
std::optional<AnnotationBox> annotation_box_from_json(const json& value) {
  if (!value.is_array() || value.size() != 4U) {
    return std::nullopt;
  }
  return AnnotationBox{
    value.at(0).get<int>(),
    value.at(1).get<int>(),
    value.at(2).get<int>(),
    value.at(3).get<int>(),
  };
}

/// Offset saved local corners into the capture and normalize against its dimensions.
std::optional<AnnotationBox> frame_box_to_capture_box(const AnnotationBox& frame_box,
                                                      const std::uint32_t view_x,
                                                      const std::uint32_t view_y,
                                                      const std::uint32_t capture_width,
                                                      const std::uint32_t capture_height) {
  return normalize_annotation_box(
      AnnotationBox{
        frame_box.x1 + static_cast<int>(view_x),
        frame_box.y1 + static_cast<int>(view_y),
        frame_box.x2 + static_cast<int>(view_x),
        frame_box.y2 + static_cast<int>(view_y),
      },
      capture_width, capture_height);
}

/// Copy the indicated in-bounds rectangle from a dense mask into compact row-major storage.
std::vector<std::uint8_t> trim_dense_mask_to_bbox(const std::vector<std::uint8_t>& dense_mask,
                                                  const std::uint32_t image_width,
                                                  const AnnotationBox& bbox) {
  const std::uint32_t trimmed_width = static_cast<std::uint32_t>(std::max(0, bbox.x2 - bbox.x1));
  const std::uint32_t trimmed_height = static_cast<std::uint32_t>(std::max(0, bbox.y2 - bbox.y1));
  std::vector<std::uint8_t> trimmed(
      static_cast<std::size_t>(trimmed_width) * static_cast<std::size_t>(trimmed_height), 0U);
  for (std::uint32_t row = 0; row < trimmed_height; ++row) {
    const std::size_t src_offset = static_cast<std::size_t>(bbox.y1 + static_cast<int>(row)) *
                                       static_cast<std::size_t>(image_width) +
                                   static_cast<std::size_t>(bbox.x1);
    const std::size_t dst_offset =
        static_cast<std::size_t>(row) * static_cast<std::size_t>(trimmed_width);
    std::copy_n(dense_mask.begin() + static_cast<std::ptrdiff_t>(src_offset), trimmed_width,
                trimmed.begin() + static_cast<std::ptrdiff_t>(dst_offset));
  }
  return trimmed;
}

/// Restore an editable object from persisted geometry and frame metadata, resolving the saved
/// class.
AnnotationObject annotation_object_from_scene_record(const json& record,
                                                     AnnotationCategories* categories) {
  const auto fail = [](const std::string& message) -> void {
    throw std::runtime_error("annotation scene record: " + message);
  };
  const auto required_array_field = [&](const char* key,
                                        const std::size_t expected_size) -> const json& {
    const auto it = record.find(key);
    if (it == record.end() || !it->is_array() || it->size() != expected_size) {
      fail("missing required array field `" + std::string(key) + "`");
    }
    return *it;
  };
  const auto required_shape_object = [&]() -> const json& {
    const auto it = record.find("shape");
    if (it == record.end() || !it->is_object()) {
      fail("missing required object field `shape`");
    }
    return *it;
  };
  const std::string class_name = record.value("class", std::string{});
  const std::size_t category_index =
      categories != nullptr ? ensure_annotation_category(*categories, class_name) : 0U;
  const auto shape_type_it = record.find("shape_type");
  if (shape_type_it == record.end() || !shape_type_it->is_string()) {
    fail("missing required string field `shape_type`");
  }
  const std::string shape_type_name = shape_type_it->get<std::string>();
  const AnnotationShapeType shape_type = annotation_shape_type_from_name(shape_type_name);
  const json& image_size = required_array_field("image_size_wh", 2U);
  const auto [image_width, image_height] = image_size.get<std::array<std::uint32_t, 2>>();
  const json& view_origin = required_array_field("view_origin_xy", 2U);
  const auto [view_x, view_y] = view_origin.get<std::array<std::uint32_t, 2>>();
  const json& capture_size = required_array_field("capture_size_wh", 2U);
  const auto [capture_width, capture_height] = capture_size.get<std::array<std::uint32_t, 2>>();
  AnnotationObject object;
  object.object_id.clear();
  object.category_index = category_index;
  switch (shape_type) {
    case AnnotationShapeType::Point: {
      const json& shape_payload = required_shape_object();
      const auto xy = shape_payload.find("xy");
      if (xy == shape_payload.end()) {
        fail("point record is missing `shape.xy`");
      }
      const std::optional<AnnotationPoint> point = annotation_point_from_json(*xy);
      if (!point.has_value()) {
        fail("point record has invalid `shape.xy`");
      }
      const AnnotationPoint point_value = point.value_or(AnnotationPoint{});
      object.shape = AnnotationPointShape{
        annotation_frame_point_to_capture_unclipped(point_value, view_x, view_y),
      };
      break;
    }
    case AnnotationShapeType::Spline: {
      const json& shape_payload = required_shape_object();
      const auto knots = shape_payload.find("knots");
      if (knots == shape_payload.end() || !knots->is_array()) {
        fail("spline record is missing array `shape.knots`");
      }
      AnnotationSplineShape spline;
      spline.closed = shape_payload.value("closed", false);
      spline.knots.reserve(knots->size());
      for (const auto& knot_entry : *knots) {
        if (!knot_entry.is_object()) {
          fail("spline record contains a non-object knot");
        }
        const auto knot_xy = knot_entry.find("xy");
        if (knot_xy == knot_entry.end()) {
          fail("spline knot is missing `xy`");
        }
        const std::optional<AnnotationPoint> knot_point = annotation_point_from_json(*knot_xy);
        if (!knot_point.has_value()) {
          fail("spline knot has invalid `xy`");
        }
        const AnnotationPoint knot_point_value = knot_point.value_or(AnnotationPoint{});
        AnnotationSplineKnot knot;
        knot.position =
            annotation_frame_point_to_capture_unclipped(knot_point_value, view_x, view_y);
        knot.handle_mode =
            annotation_spline_handle_mode_from_name(knot_entry.value("handle_mode", std::string{}));
        if (const auto in_handle = knot_entry.find("in_handle_xy"); in_handle != knot_entry.end()) {
          const std::optional<AnnotationPoint> handle_point =
              annotation_point_from_json(*in_handle);
          if (!handle_point.has_value()) {
            fail("spline knot has invalid `in_handle_xy`");
          }
          const AnnotationPoint handle_point_value = handle_point.value_or(AnnotationPoint{});
          knot.in_handle.position =
              annotation_frame_point_to_capture_unclipped(handle_point_value, view_x, view_y);
          knot.in_handle.enabled = true;
        }
        if (const auto out_handle = knot_entry.find("out_handle_xy");
            out_handle != knot_entry.end()) {
          const std::optional<AnnotationPoint> handle_point =
              annotation_point_from_json(*out_handle);
          if (!handle_point.has_value()) {
            fail("spline knot has invalid `out_handle_xy`");
          }
          const AnnotationPoint handle_point_value = handle_point.value_or(AnnotationPoint{});
          knot.out_handle.position =
              annotation_frame_point_to_capture_unclipped(handle_point_value, view_x, view_y);
          knot.out_handle.enabled = true;
        }
        spline.knots.push_back(knot);
      }
      object.shape = std::move(spline);
      break;
    }
    case AnnotationShapeType::Skeleton: {
      const json& shape_payload = required_shape_object();
      const auto nodes = shape_payload.find("nodes");
      if (nodes == shape_payload.end() || !nodes->is_array()) {
        fail("skeleton record is missing array `shape.nodes`");
      }
      const auto edges = shape_payload.find("edges");
      if (edges == shape_payload.end() || !edges->is_array()) {
        fail("skeleton record is missing array `shape.edges`");
      }
      AnnotationSkeletonShape skeleton;
      if (nodes->size() > catalog::kKeypointsPerClassCapacity ||
          edges->size() > catalog::kSkeletonEdgeCapacity)
        fail("skeleton exceeds catalog capacity");
      if (const auto schema = shape_payload.find("schema"); schema != shape_payload.end()) {
        /// Decode a bounded keypoint schema from JSON through the shared CBOR reader.
        namespace serial = mmltk::frameworks::serialization;
        constexpr serial::wire::Limits limits{.max_bytes = 128U * 1024U, .max_items = 128U * 1024U};
        const auto bytes = serial::json_to_cbor(schema->dump(), limits);
        auto decoded = serial::decode<catalog::ClassKeypointSchema>({bytes, {}}, limits);
        if (!decoded)
          fail("invalid keypoint schema");
        skeleton.schema = std::move(*decoded);
        catalog::validate_keypoint_schema(skeleton.schema);
      }
      skeleton.nodes.reserve(nodes->size());
      for (const auto& node_entry : *nodes) {
        if (!node_entry.is_object()) {
          fail("skeleton record contains a non-object node");
        }
        const auto node_xy = node_entry.find("xy");
        if (node_xy == node_entry.end()) {
          fail("skeleton node is missing `xy`");
        }
        const std::optional<AnnotationPoint> node_point = annotation_point_from_json(*node_xy);
        if (!node_point.has_value()) {
          fail("skeleton node has invalid `xy`");
        }
        const AnnotationPoint node_point_value = node_point.value_or(AnnotationPoint{});
        const auto key = node_entry.find("key");
        if (key == node_entry.end() || !key->is_string()) {
          fail("skeleton node is missing string `key`");
        }
        if (node_entry.contains("visibility") && node_entry.contains("visible"))
          fail("skeleton node mixes current and old visibility");
        if (node_entry.contains("visibility") &&
            (!node_entry["visibility"].is_number_unsigned() ||
             node_entry["visibility"].get<std::uint64_t>() >
                 std::numeric_limits<std::uint8_t>::max() ||
             !mmltk::frameworks::reflection::enum_contains(static_cast<catalog::KeypointVisibility>(
                 node_entry["visibility"].get<std::uint8_t>()))))
          fail("skeleton visibility is invalid");
        skeleton.nodes.push_back(AnnotationSkeletonNode{
          key->get<std::string>(),
          annotation_frame_point_to_capture_unclipped(node_point_value, view_x, view_y),
          node_entry.contains("visibility")   ? static_cast<catalog::KeypointVisibility>(
                                                    node_entry.at("visibility").get<std::uint8_t>())
          : node_entry.value("visible", true) ? catalog::KeypointVisibility::Visible
                                              : catalog::KeypointVisibility::Unannotated,
        });
      }
      skeleton.edges.reserve(edges->size());
      for (const auto& edge_entry : *edges) {
        if (!edge_entry.is_array() || edge_entry.size() != 2U) {
          fail("skeleton edge must contain exactly two indices");
        }
        skeleton.edges.push_back(AnnotationSkeletonEdge{
          edge_entry.at(0).get<std::size_t>(),
          edge_entry.at(1).get<std::size_t>(),
        });
      }
      if (!skeleton.schema.names.empty()) {
        if (skeleton.schema.names.size() != skeleton.nodes.size())
          fail("skeleton schema count disagrees");
        for (std::size_t joint = 0; joint < skeleton.nodes.size(); ++joint)
          if (skeleton.nodes[joint].key != skeleton.schema.names[joint])
            fail("skeleton schema joint identity disagrees");
      }
      object.shape = std::move(skeleton);
      if (categories != nullptr && object.category_index < categories->items.size()) {
        AnnotationCategory& category = categories->items[object.category_index];
        if (category.keypoints.empty()) {
          category.keypoints.reserve(std::get<AnnotationSkeletonShape>(object.shape).nodes.size());
          for (const AnnotationSkeletonNode& node :
               std::get<AnnotationSkeletonShape>(object.shape).nodes) {
            category.keypoints.push_back(node.key);
          }
        }
        if (category.skeleton_edges.empty()) {
          category.skeleton_edges.reserve(
              std::get<AnnotationSkeletonShape>(object.shape).edges.size());
          for (const AnnotationSkeletonEdge& edge :
               std::get<AnnotationSkeletonShape>(object.shape).edges) {
            category.skeleton_edges.push_back(AnnotationCategorySkeletonEdge{
              edge.source_index,
              edge.target_index,
            });
          }
        }
      }
      break;
    }
    case AnnotationShapeType::Mask: {
      const json& shape_payload = required_shape_object();
      const auto shape_box_xyxy = shape_payload.find("box_xyxy");
      if (shape_box_xyxy == shape_payload.end()) {
        fail("mask record is missing `shape.box_xyxy`");
      }
      const std::optional<AnnotationBox> shape_frame_box =
          annotation_box_from_json(*shape_box_xyxy);
      if (!shape_frame_box.has_value()) {
        fail("mask record has invalid `shape.box_xyxy`");
      }
      const AnnotationBox shape_frame_box_value = shape_frame_box.value_or(AnnotationBox{});
      const std::optional<AnnotationBox> shape_capture_box = frame_box_to_capture_box(
          shape_frame_box_value, view_x, view_y, capture_width, capture_height);
      if (!shape_capture_box.has_value()) {
        fail("mask shape box falls outside the declared capture bounds");
      }
      const AnnotationBox shape_capture_box_value = shape_capture_box.value_or(AnnotationBox{});
      const auto mask_rle = record.find("mask_rle");
      if (mask_rle == record.end() || !mask_rle->is_string()) {
        fail("mask record is missing string `mask_rle`");
      }
      const auto mask_rle_encoding = record.find("mask_rle_encoding");
      if (mask_rle_encoding == record.end() || !mask_rle_encoding->is_string() ||
          mask_rle_encoding->get<std::string>() != kMaskRleEncoding) {
        fail("mask record is missing `mask_rle_encoding` value `" + std::string(kMaskRleEncoding) +
             "`");
      }
      const std::vector<std::uint8_t> dense_mask =
          decode_annotation_mask_rle(mask_rle->get<std::string>(), image_width, image_height);
      object.shape = AnnotationMaskShape{
        shape_capture_box_value,
        AnnotationMaskRegion{
          static_cast<std::uint32_t>(shape_capture_box_value.x1),
          static_cast<std::uint32_t>(shape_capture_box_value.y1),
          static_cast<std::uint32_t>(
              std::max(0, shape_capture_box_value.x2 - shape_capture_box_value.x1)),
          static_cast<std::uint32_t>(
              std::max(0, shape_capture_box_value.y2 - shape_capture_box_value.y1)),
        },
        trim_dense_mask_to_bbox(dense_mask, image_width, shape_frame_box_value),
        0U,
        std::nullopt,
        nullptr,
        {},
      };
      break;
    }
    case AnnotationShapeType::Box: {
      const json& shape_payload = required_shape_object();
      const auto shape_box_xyxy = shape_payload.find("box_xyxy");
      if (shape_box_xyxy == shape_payload.end()) {
        fail("box record is missing `shape.box_xyxy`");
      }
      const std::optional<AnnotationBox> shape_frame_box =
          annotation_box_from_json(*shape_box_xyxy);
      if (!shape_frame_box.has_value()) {
        fail("box record has invalid `shape.box_xyxy`");
      }
      const AnnotationBox shape_frame_box_value = shape_frame_box.value_or(AnnotationBox{});
      const std::optional<AnnotationBox> shape_capture_box = frame_box_to_capture_box(
          shape_frame_box_value, view_x, view_y, capture_width, capture_height);
      if (!shape_capture_box.has_value()) {
        fail("box shape box falls outside the declared capture bounds");
      }
      const AnnotationBox shape_capture_box_value = shape_capture_box.value_or(AnnotationBox{});
      object.shape = AnnotationBoxShape{shape_capture_box_value};
      break;
    }
  }
  return object;
}

/// Validate catalog names and unique contiguous IDs, returning their zero or one base.
int validate_categories(const AnnotationCategories& categories) {
  std::vector<std::string> names;
  names.reserve(categories.items.size());
  int base = 1;
  for (const auto& item : categories.items) {
    names.push_back(item.name);
    if (item.id == 0)
      base = 0;
  }
  const mmltk::backend::data::catalog::ClassCatalog catalog(std::move(names));
  std::array<bool, mmltk::backend::data::catalog::kClassCatalogCapacity> ids{};
  for (const auto& item : categories.items) {
    if (item.id < base || static_cast<std::size_t>(item.id - base) >= categories.items.size() ||
        ids[item.id - base])
      throw std::invalid_argument(
          "annotation category IDs must be unique, dense, and start at zero or one");
    ids[item.id - base] = true;
  }
  return base;
}

/// Normalize a path for matching, falling back to lexical normalization if canonicalization fails.
std::string normalized_path_string(const std::filesystem::path& path) {
  if (path.empty()) {
    return {};
  }
  try {
    return std::filesystem::weakly_canonical(path).lexically_normal().string();
  } catch (const std::exception&) {
    return path.lexically_normal().string();
  }
}
}  // namespace

AnnotationCategories load_annotation_categories(const std::filesystem::path& output_root) {
  AnnotationCategories categories;
  if (!output_root.empty() && output_root.filename() != ".") {
    categories.dataset_name = output_root.filename().string();
  }
  const std::filesystem::path categories_path = output_root / "categories.json";
  if (!std::filesystem::exists(categories_path)) {
    return categories;
  }
  std::ifstream stream(categories_path);
  if (!stream.is_open()) {
    throw std::runtime_error("failed to open annotation categories: " + categories_path.string());
  }
  const json parsed = json::parse(stream);
  const auto meta = parsed.find("meta");
  if (meta != parsed.end()) {
    if (!meta->is_object())
      throw std::runtime_error("annotation categories meta must be an object");
    validate_annotation_categories_meta(*meta);
    if (const auto dataset_name = meta->find("dataset_name");
        dataset_name != meta->end() && dataset_name->is_string())
      categories.dataset_name = dataset_name->get<std::string>();
  }
  const auto classes = parsed.find("classes");
  if (classes == parsed.end() || !classes->is_array()) {
    throw std::runtime_error("annotation categories file is missing array `classes`");
  }
  if (classes->size() > mmltk::backend::data::catalog::kClassCatalogCapacity)
    throw std::invalid_argument("annotation category catalog exceeds capacity");
  categories.items.clear();
  categories.items.reserve(classes->size());
  for (const auto& entry : *classes) {
    AnnotationCategory category;
    category.id = entry.at("id").get<int>();
    category.name = entry.value("name", std::string{});
    if (const auto keypoints = entry.find("keypoints");
        keypoints != entry.end() && keypoints->is_array()) {
      category.keypoints = keypoints->get<std::vector<std::string>>();
    }
    if (const auto edges = entry.find("skeleton_edges");
        edges != entry.end() && edges->is_array()) {
      for (const auto& edge : *edges) {
        if (!edge.is_array() || edge.size() != 2U) {
          continue;
        }
        category.skeleton_edges.push_back(AnnotationCategorySkeletonEdge{
          edge.at(0).get<std::size_t>(),
          edge.at(1).get<std::size_t>(),
        });
      }
    }
    categories.items.push_back(std::move(category));
  }
  static_cast<void>(validate_categories(categories));
  return categories;
}

std::size_t ensure_annotation_category(AnnotationCategories& categories,
                                       const std::string& class_name) {
  const auto found = std::ranges::find_if(
      categories.items, [&](const AnnotationCategory& item) { return item.name == class_name; });
  if (found != categories.items.end()) {
    return static_cast<std::size_t>(std::distance(categories.items.begin(), found));
  }
  const int base = validate_categories(categories);
  if (!mmltk::backend::data::catalog::ClassName{class_name}.valid() ||
      categories.items.size() == mmltk::backend::data::catalog::kClassCatalogCapacity)
    throw std::invalid_argument("invalid annotation category addition");
  const int next_id = base + static_cast<int>(categories.items.size());
  categories.items.emplace_back(next_id, class_name);
  return categories.items.size() - 1U;
}

void write_annotation_categories(const std::filesystem::path& output_root,
                                 const AnnotationCategories& categories) {
  static_cast<void>(validate_categories(categories));
  std::filesystem::create_directories(output_root);
  json payload;
  payload["meta"] = {
    {"dataset_name",
     categories.dataset_name.empty() ? output_root.filename().string() : categories.dataset_name},
    {"version", kAnnotationCategoriesSchemaVersion},
    {"image_format", kAnnotationImageFormat},
    {"bbox_format", kAnnotationBoxFormat},
    {"mask_format", kAnnotationMaskFormat},
    {"shape_types", kAnnotationShapeTypes},
    {"background_annotation_policy", kAnnotationBackgroundAnnotationPolicy},
  };
  payload["classes"] = json::array();
  for (const AnnotationCategory& category : categories.items) {
    payload["classes"].push_back(category_json(category));
  }
  json splits = json::object();
  for (const char* split_name : {"train", "val", "test"}) {
    const std::filesystem::path split_dir = output_root / split_name;
    if (!std::filesystem::exists(split_dir)) {
      continue;
    }
    splits[split_name] = category_split_stats(split_dir);
  }
  if (!splits.empty()) {
    payload["splits"] = std::move(splits);
  }
  const std::filesystem::path categories_path = output_root / "categories.json";
  std::ofstream stream(categories_path, std::ios::trunc);
  if (!stream.is_open()) {
    throw std::runtime_error("failed to write annotation categories: " + categories_path.string());
  }
  stream << payload.dump(2) << '\n';
}

std::vector<AnnotationObject> load_annotation_scene_objects(
    const std::filesystem::path& scene_jsonl_path, AnnotationCategories* categories) {
  std::ifstream stream(scene_jsonl_path);
  if (!stream.is_open()) {
    throw std::runtime_error("failed to open annotation scene JSONL: " + scene_jsonl_path.string());
  }
  std::optional<AnnotationCategories> candidate;
  if (categories)
    candidate = *categories;
  std::vector<AnnotationObject> objects;
  std::string line;
  while (std::getline(stream, line)) {
    if (line.empty()) {
      continue;
    }
    const json record = json::parse(line);
    AnnotationObject object =
        annotation_object_from_scene_record(record, candidate ? &*candidate : nullptr);
    object.object_id = next_annotation_object_id(objects.size());
    objects.push_back(std::move(object));
  }
  if (candidate)
    *categories = std::move(*candidate);
  return objects;
}

std::optional<std::vector<AnnotationObject>> load_saved_annotation_scene_for_frame(
    const std::filesystem::path& output_root, const AnnotationFrame& frame,
    AnnotationCategories* categories) {
  const std::filesystem::path manifest_path = output_root / "manifests" / "scenes.jsonl";
  if (!std::filesystem::exists(manifest_path)) {
    return std::nullopt;
  }
  std::ifstream stream(manifest_path);
  if (!stream.is_open()) {
    throw std::runtime_error("failed to open annotation scenes manifest: " +
                             manifest_path.string());
  }
  const std::string target_source_path = normalized_path_string(frame.source_path);
  std::uint32_t best_scene_index = 0U;
  std::filesystem::path best_scene_jsonl_path;
  std::string line;
  while (std::getline(stream, line)) {
    if (line.empty()) {
      continue;
    }
    const json entry = json::parse(line);
    const std::filesystem::path source_path = entry.value("source_path", std::string{});
    const std::uint64_t frame_id = entry.value("frame_id", 0ULL);
    if (frame_id != frame.frame_id) {
      continue;
    }
    if (!target_source_path.empty() && normalized_path_string(source_path) != target_source_path) {
      continue;
    }
    const std::uint32_t scene_index = entry.value("scene_index", 0U);
    if (scene_index < best_scene_index) {
      continue;
    }
    const std::filesystem::path relative_scene_jsonl = entry.value("scene_jsonl", std::string{});
    if (relative_scene_jsonl.empty()) {
      continue;
    }
    best_scene_index = scene_index;
    best_scene_jsonl_path = output_root / relative_scene_jsonl;
  }
  if (best_scene_jsonl_path.empty()) {
    return std::nullopt;
  }
  return load_annotation_scene_objects(best_scene_jsonl_path, categories);
}

AnnotationSaveResult save_annotation_scene(const AnnotationSaveConfig& config,
                                           const AnnotationFrame& frame,
                                           AnnotationCategories& categories,
                                           const std::vector<AnnotationObject>& objects,
                                           const bool live_mode) {
  static_cast<void>(validate_categories(categories));
  if (config.output_root.empty()) {
    throw std::runtime_error("annotation output root must not be empty");
  }
  const std::vector<AnnotationResolvedObject> resolved_objects =
      resolve_annotation_objects(frame, categories, objects, live_mode);
  std::filesystem::create_directories(config.output_root);
  const std::filesystem::path split_dir = config.output_root / config.split;
  const std::filesystem::path entity_dir = config.output_root / "entities";
  const std::filesystem::path manifest_dir = config.output_root / "manifests";
  std::filesystem::create_directories(split_dir);
  std::filesystem::create_directories(entity_dir);
  std::filesystem::create_directories(manifest_dir);
  const std::uint32_t scene_index = next_scene_index(split_dir);
  const std::string scene_stem = format_scene_name(scene_index);
  const std::filesystem::path scene_image_path = split_dir / (scene_stem + ".png");
  const std::filesystem::path scene_jsonl_path = split_dir / (scene_stem + ".jsonl");
  write_annotation_frame_png(scene_image_path, frame);
  std::ofstream scene_stream(scene_jsonl_path, std::ios::trunc);
  if (!scene_stream.is_open()) {
    throw std::runtime_error("failed to write annotation JSONL: " + scene_jsonl_path.string());
  }
  AnnotationSaveResult result;
  result.scene_image_path = scene_image_path;
  result.scene_jsonl_path = scene_jsonl_path;
  result.scene_index = scene_index;
  result.entity_paths.reserve(resolved_objects.size());
  for (std::size_t index = 0; index < resolved_objects.size(); ++index) {
    const AnnotationResolvedObject& resolved = resolved_objects[index];
    if (resolved.object_index >= objects.size()) {
      throw std::runtime_error("resolved annotation object index is out of range");
    }
    const AnnotationObject& object = objects[resolved.object_index];
    if (resolved.category_index >= categories.items.size()) {
      throw std::runtime_error("resolved annotation object category index is out of range");
    }
    const AnnotationCategory& category = categories.items[resolved.category_index];
    json record{
      {"class", category.name},
      {"shape_type", annotation_shape_type_name(resolved.shape_type)},
      {"image_size_wh", {frame.width, frame.height}},
      {"view_origin_xy", {frame.view_x, frame.view_y}},
      {"capture_size_wh",
       {annotation_frame_capture_width(frame), annotation_frame_capture_height(frame)}},
    };
    if (annotation_box_has_area(resolved.bbox)) {
      record["bbox_xyxy"] = {resolved.bbox.x1, resolved.bbox.y1, resolved.bbox.x2,
                             resolved.bbox.y2};
    }
    if (!resolved.mask_rle.empty()) {
      record["mask_rle_encoding"] = kMaskRleEncoding;
      record["mask_rle"] = resolved.mask_rle;
    }
    const json shape_payload = serialize_annotation_shape_payload(frame, object);
    if (!shape_payload.empty()) {
      record["shape"] = shape_payload;
    }
    scene_stream << record.dump() << '\n';
    if (resolved.crop_width > 0U && resolved.crop_height > 0U && !resolved.crop_rgba.empty()) {
      const std::filesystem::path class_dir = entity_dir / category.name;
      std::filesystem::create_directories(class_dir);
      const auto suffix = std::format("{:06}_{:03}.png", scene_index, index + 1U);
      const std::filesystem::path entity_path = class_dir / (config.split + "_" + suffix);
      write_annotation_png(entity_path, static_cast<int>(resolved.crop_width),
                           static_cast<int>(resolved.crop_height), 4, resolved.crop_rgba.data(),
                           static_cast<int>(resolved.crop_width * 4U));
      result.entity_paths.push_back(entity_path);
      append_jsonl(
          manifest_dir / "entities.jsonl",
          json{
            {"split", config.split},
            {"scene_index", scene_index},
            {"source_name", frame.source_name},
            {"source_path", frame.source_path.string()},
            {"frame_id", frame.frame_id},
            {"class", category.name},
            {"shape_type", annotation_shape_type_name(resolved.shape_type)},
            {"bbox_xyxy", {resolved.bbox.x1, resolved.bbox.y1, resolved.bbox.x2, resolved.bbox.y2}},
            {"entity_png", std::filesystem::relative(entity_path, config.output_root).string()},
            {"scene_png", std::filesystem::relative(scene_image_path, config.output_root).string()},
          });
    }
  }
  scene_stream.close();
  append_jsonl(
      manifest_dir / "scenes.jsonl",
      json{
        {"split", config.split},
        {"scene_index", scene_index},
        {"source_name", frame.source_name},
        {"source_path", frame.source_path.string()},
        {"frame_id", frame.frame_id},
        {"scene_png", std::filesystem::relative(scene_image_path, config.output_root).string()},
        {"scene_jsonl", std::filesystem::relative(scene_jsonl_path, config.output_root).string()},
        {"object_count", resolved_objects.size()},
      });
  write_annotation_categories(config.output_root, categories);
  return result;
}
}  // namespace mmltk::backend::imaging::annotation
