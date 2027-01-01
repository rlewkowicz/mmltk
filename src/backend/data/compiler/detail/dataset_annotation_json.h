#pragma once
#include "compile_json_number.h"
#include "common/types/workspace_buffer.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <array>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <simdjson.h>
#include <stdexcept>
#include <string_view>
#include <variant>

namespace mmltk::backend::data::compiler_internal {
/// Represent a primitive JSON value while preserving the distinction between absence and null.
struct DatasetAnnotationScalar {
  /// Store the decoded type and borrow any string contents from the parser.
  std::optional<
      std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t, double, std::string_view>>
      value;

  /// Borrow the requested alternative or return null when absent or differently typed.
  template <class T>
  const T* get() const {
    return value ? std::get_if<T>(&*value) : nullptr;
  }

  /// Recognize either JSON boolean value before numeric coercion.
  [[nodiscard]] bool is_bool() const { return get<bool>(); }

  /// Recognize an integer recorded with a signed representation.
  [[nodiscard]] bool is_int64() const { return get<std::int64_t>(); }

  /// Recognize an integer recorded with an unsigned representation.
  [[nodiscard]] bool is_uint64() const { return get<std::uint64_t>(); }
};

/// Retain a scalar or bounded array projection from one annotation property.
struct DatasetAnnotationValue : DatasetAnnotationScalar {
  /// Record the complete array length independently of how many elements fit.
  std::optional<std::size_t> array_size;
  /// Keep up to four leading values for box and image-size decoding.
  std::array<DatasetAnnotationScalar, 4> coordinates;
  /// Borrow the supplied bounded array for complete keypoint sequences.
  std::span<DatasetAnnotationScalar> sequence;
};

/// Capture the final occurrences of recognized properties in one JSON annotation.
struct DatasetAnnotationJson final {
  /// Resolve the external class string against the dataset catalog.
  std::optional<DatasetAnnotationValue> class_name;
  /// Retain the declared left, top, right and bottom box coordinates.
  std::optional<DatasetAnnotationValue> bbox_xyxy;
  /// Borrow the encoded source mask intervals for later projection.
  std::optional<DatasetAnnotationValue> mask_rle;
  /// Identify the coordinate convention used for the encoded mask.
  std::optional<DatasetAnnotationValue> mask_rle_encoding;
  /// Check the optional width and height against the decoded image.
  std::optional<DatasetAnnotationValue> image_size_wh;
  /// Retain the declared source instance area before resizing.
  std::optional<DatasetAnnotationValue> area;
  /// Mark a group annotation using a boolean or binary flag.
  std::optional<DatasetAnnotationValue> iscrowd;
  /// Indicate that an annotation should carry the ignore flag.
  std::optional<DatasetAnnotationValue> ignore;
  /// Keep the original annotation identifier when present.
  std::optional<DatasetAnnotationValue> id;
  /// Bind annotations belonging to the same source image.
  std::optional<DatasetAnnotationValue> image_id;
  /// Check the external category number against the resolved class.
  std::optional<DatasetAnnotationValue> category_id;
  /// Retain the flat source joint coordinates and visibility values.
  std::optional<DatasetAnnotationValue> keypoints;
};
MMLTK_REFLECT_FIELDS(DatasetAnnotationJson)

/// Resume an on-demand container traversal from a bounded workspace stack.
struct DatasetAnnotationFrame {
  /// Track the next object member while iterating nested fields.
  simdjson::ondemand::object_iterator object;
  /// Track the next array element while projecting coordinates.
  simdjson::ondemand::array_iterator array;
  /// Borrow the array result that receives selected element values.
  DatasetAnnotationValue* coordinates = nullptr;
  /// Choose the object iterator instead of the array iterator.
  bool is_object = false;
  /// Advance the parent iterator after a child has been fully consumed.
  bool child_consumed = false;
};

/// Walk one complete JSON value using supplied stack storage, optionally projecting selected
/// scalars.
inline void consume_dataset_annotation_value(
    simdjson::ondemand::value source, common::types::WorkspaceBuffer<DatasetAnnotationFrame>& stack,
    DatasetAnnotationValue* target = nullptr) {
  stack.clear();
  DatasetAnnotationScalar* scalar = target;
  DatasetAnnotationValue* array_target = target;
  for (;;) {
    switch (source.type().value()) {
      case simdjson::ondemand::json_type::object: {
        DatasetAnnotationFrame frame;
        frame.is_object = true;
        frame.object = source.get_object().value().begin().value();
        stack.push_back(frame);
        break;
      }
      case simdjson::ondemand::json_type::array: {
        DatasetAnnotationFrame frame;
        frame.array = source.get_array().value().begin().value();
        frame.coordinates = array_target;
        if (array_target)
          array_target->array_size = 0;
        stack.push_back(frame);
        break;
      }
      case simdjson::ondemand::json_type::string: {
        const auto text = source.get_string().value();
        if (scalar)
          scalar->value = text;
        break;
      }
      case simdjson::ondemand::json_type::number:
        detail::consume_compile_json_number(
            source,
            [&](auto number) {
              if (scalar)
                scalar->value = number;
            },
            [](const char* error) { throw std::runtime_error(error); });
        break;
      case simdjson::ondemand::json_type::boolean: {
        const auto boolean = source.get_bool().value();
        if (scalar)
          scalar->value = boolean;
        break;
      }
      case simdjson::ondemand::json_type::null:
        if (!source.is_null().value())
          throw std::runtime_error("invalid JSON value");
        if (scalar)
          scalar->value = nullptr;
        break;
    }
    // The supplied stack validates arbitrarily nested unknown values without
    // recursion or a payload tree. A valid line has at most bytes / 2 containers.
    for (;;) {
      if (stack.empty())
        return;
      auto& frame = stack.back();
      scalar = nullptr;
      array_target = nullptr;
      if (frame.is_object) {
        if (frame.child_consumed)
          ++frame.object;
        if (frame.object == simdjson::ondemand::object_iterator{}) {
          stack.resize(stack.size() - 1);
          continue;
        }
        auto field = *frame.object;
        (void)field.unescaped_key().value();
        source = field.value().value();
      } else {
        if (frame.child_consumed)
          ++frame.array;
        if (frame.array == simdjson::ondemand::array_iterator{}) {
          stack.resize(stack.size() - 1);
          continue;
        }
        source = (*frame.array).value();
        if (frame.coordinates) {
          auto& count = *frame.coordinates->array_size;
          if (!frame.coordinates->sequence.empty()) {
            if (count >= frame.coordinates->sequence.size())
              throw std::runtime_error("keypoint array exceeds admitted capacity");
            scalar = &frame.coordinates->sequence[count];
          } else if (count < frame.coordinates->coordinates.size())
            scalar = &frame.coordinates->coordinates[count];
          ++count;
        }
      }
      frame.child_consumed = true;
      break;
    }
  }
}

/// Project recognized fields in document order, retaining the last duplicate and borrowing supplied
/// joint storage and parser strings.
[[nodiscard]] inline DatasetAnnotationJson project_dataset_annotation(
    simdjson::ondemand::object object,
    common::types::WorkspaceBuffer<DatasetAnnotationFrame>& stack,
    std::span<DatasetAnnotationScalar> joints) {
  DatasetAnnotationJson result;
  for (auto field : object) {
    const auto key = field.unescaped_key().value();
    DatasetAnnotationValue* target = nullptr;
    frameworks::reflection::visit_materialized_members<DatasetAnnotationJson>(
        [&]<class Member>(const auto& fact) {
          // `class` is the single external spelling that is a C++ keyword.
          const auto name = Member::pointer == &DatasetAnnotationJson::class_name
                                ? std::string_view{"class"}
                                : fact.member_name;
          if (key == name)
            target = &(result.*Member::pointer).emplace();
        });
    if (target && key == "keypoints") {
      std::ranges::fill(joints, DatasetAnnotationScalar{});
      target->sequence = joints;
    }
    consume_dataset_annotation_value(field.value(), stack, target);
  }
  // Document-order assignment deliberately retains the final duplicate key.
  return result;
}
}  // namespace mmltk::backend::data::compiler_internal
