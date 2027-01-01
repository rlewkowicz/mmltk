#pragma once
#include "backend/data/catalog/class_catalog.h"
#include "analysis_ranking.h"
#include "analysis_shape.h"
#include "analysis_value_count.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>
#include <meta>

namespace mmltk::backend::ml::runtime {
/// Identifies a rectangular crop in the source image's pixel coordinates.
struct AnalysisRegion final {
  /// Offsets the left edge from the source image origin.
  std::uint32_t x = 0U;
  /// Offsets the top edge from the source image origin.
  std::uint32_t y = 0U;
  /// Counts pixels across the selected rectangle.
  std::uint32_t width = 0U;
  /// Counts pixel rows in the selected rectangle.
  std::uint32_t height = 0U;

  /// Require nonzero dimensions independently of source bounds.
  [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }

  /// Compare the crop origin and dimensions for exact region matching.
  bool operator==(const AnalysisRegion&) const noexcept = default;
};
/// Controls how strictly a supplied buffer must match the requested leading extent.
enum class AnalysisExtent : std::uint8_t {
  /// Require identical extents on every axis.
  Exact,
  /// Allow the supplied leading dimension to exceed the required row count.
  Prefix
};

/// Describes a non-owning device allocation with explicit scalar and dimensional constraints.
struct AnalysisDeviceBuffer final {
  /// Carries the native address of the first accessible device byte.
  std::uintptr_t address = 0U;
  /// Bounds the byte interval available from the starting address.
  std::size_t capacity_bytes = 0U;
  /// Describes the logical tensor represented by the buffer.
  AnalysisShape shape{};
  /// Determines scalar width and type compatibility with consumers.
  AnalysisElementType element_type = AnalysisElementType::Float32;

  /// Construct a descriptor from the full shape and scalar type, optionally attaching a device
  /// address.
  [[nodiscard]] static constexpr AnalysisDeviceBuffer describe(
      AnalysisShape shape, AnalysisElementType type, std::uintptr_t address = 0) noexcept {
    return {address, shape.bytes(type, shape.extents[0]), shape, type};
  }

  /// Check address range, byte capacity, element type and axes under exact or leading-prefix
  /// matching.
  [[nodiscard]] constexpr bool covers(
      const AnalysisDeviceBuffer& needed,
      AnalysisExtent extent = AnalysisExtent::Exact) const noexcept {
    if (!address || !needed.capacity_bytes || capacity_bytes < needed.capacity_bytes ||
        needed.capacity_bytes - 1 > std::numeric_limits<std::uintptr_t>::max() - address ||
        element_type != needed.element_type || shape.rank != needed.shape.rank ||
        shape.rank > kMaximumAnalysisRank || shape.extents[0] < needed.shape.extents[0] ||
        (extent == AnalysisExtent::Exact && shape.extents[0] != needed.shape.extents[0]))
      return false;
    for (std::size_t axis = 1; axis < shape.rank; ++axis)
      if (shape.extents[axis] != needed.shape.extents[axis])
        return false;
    return true;
  }
};

/// Represents an active joint in source pixels with symmetric covariance, using zero confidence and
/// NaN covariance for padding. Crop offsets translate coordinates while leaving covariance
/// unchanged.
struct AnalysisKeypoint final {
  /// Includes the crop's horizontal origin in the joint position.
  float x;
  /// Includes the crop's vertical origin in the joint position.
  float y;
  /// Gives the joint score, zero in padding, with the separate count determining which joints are
  /// active.
  float confidence;
  /// Measures horizontal variance in squared pixels independently of the crop origin.
  float covariance_xx;
  /// Stores the shared off-diagonal covariance in squared pixels.
  float covariance_xy;
  /// Measures vertical variance in squared pixels independently of translation.
  float covariance_yy;
};

/// Counts the position, confidence and covariance scalars in each joint packet.
inline constexpr std::size_t kAnalysisKeypointChannels = sizeof(AnalysisKeypoint) / sizeof(float);

/// Sizes the planes needed for a single region and its admitted output heads.
struct AnalysisOutputCapacity final {
  /// Bounds the leading count of candidate detections.
  std::uint32_t candidates = 1;
  /// Specifies reserved joint packets per candidate.
  std::uint32_t joints = 0;
  /// Gives the number of mask samples across one row.
  std::uint32_t mask_width = 0;
  /// Gives the number of mask rows per detection.
  std::uint32_t mask_height = 0;
  /// Selects the scalar representation of each mask sample.
  AnalysisElementType mask_type = AnalysisElementType::Uint8;
};
/// Associates a device plane with the output availability rule that governs it.
enum class AnalysisPlaneHead : std::uint8_t {
  /// Requires the core detection planes whenever candidate capacity exists.
  Required,
  /// Requires per-detection display colors with nonzero candidate capacity.
  Colors,
  /// Guards the optional mask product.
  Masks,
  /// Groups joint packets and active joint counts under one availability flag.
  Keypoints,
  /// Guards the optional proposal rectangles.
  Proposals
};
/// Maps a plane's semantic contents to dimensions following the candidate axis.
enum class AnalysisPlaneAxes : std::uint8_t {
  /// Stores one scalar per candidate.
  Values,
  /// Appends four corner coordinates to each candidate.
  BoxCoordinates,
  /// Appends a red, green and blue component to each candidate.
  RgbChannels,
  /// Appends mask height and width for each candidate.
  MaskPixels,
  /// Appends the joint count and scalar packet width for each candidate.
  JointPackets
};

/// Annotates a storage member with its scalar, shape derivation and initialization rule.
struct AnalysisPlaneRule final {
  /// Defines the plane's default element representation.
  AnalysisElementType scalar;
  /// Determines how capacity expands into the remaining shape axes.
  AnalysisPlaneAxes axes = AnalysisPlaneAxes::Values;
  /// Links the plane to its product availability check.
  AnalysisPlaneHead head = AnalysisPlaneHead::Required;

  /// Derive a buffer description from capacity, rejecting mask scalar types outside byte, half and
  /// float.
  [[nodiscard]] constexpr AnalysisDeviceBuffer describe(const AnalysisOutputCapacity& capacity,
                                                        std::uintptr_t address = 0) const noexcept {
    AnalysisShape shape{1, {capacity.candidates}};
    auto type = scalar;
    switch (axes) {
      case AnalysisPlaneAxes::Values:
        break;
      case AnalysisPlaneAxes::BoxCoordinates:
        shape = {2, {capacity.candidates, 4}};
        break;
      case AnalysisPlaneAxes::RgbChannels:
        shape = {2, {capacity.candidates, 3}};
        break;
      case AnalysisPlaneAxes::JointPackets:
        shape = {3, {capacity.candidates, capacity.joints, kAnalysisKeypointChannels}};
        break;
      case AnalysisPlaneAxes::MaskPixels:
        shape = {3, {capacity.candidates, capacity.mask_height, capacity.mask_width}};
        type = capacity.mask_type;
        if (type != scalar && type != AnalysisElementType::Float16 &&
            type != AnalysisElementType::Float32)
          return {};
        break;
    }
    return AnalysisDeviceBuffer::describe(shape, type, address);
  }
};
/// Selects whether validation covers reserved storage or only published output.
enum class AnalysisPlaneUse : std::uint8_t {
  /// Inspect supplied optional capacity even before a provider fills it.
  Supplied,
  /// Check only planes declared ready for consumption.
  Initialized
};

/// Groups device planes for one source region with detection count, catalog and ranking evidence.
struct AnalysisAnnotationStorage final {
  /// Binds all output rows to the rectangle submitted for analysis.
  AnalysisRegion source_region{};
  /// Bounds the number of detections these planes can store.
  std::size_t value_capacity = 0U;
  /// Carries the known or pending length of the active output prefix.
  AnalysisValueCount count{};
  /// Stores four floating-point corner coordinates per detected box.
  [[= AnalysisPlaneRule{AnalysisElementType::Float32,
                        AnalysisPlaneAxes::BoxCoordinates}]] AnalysisDeviceBuffer boxes_xyxy{};
  /// Stores optional proposal corners separately from the resulting boxes.
  [[= AnalysisPlaneRule{AnalysisElementType::Float32, AnalysisPlaneAxes::BoxCoordinates,
                        AnalysisPlaneHead::Proposals}]] AnalysisDeviceBuffer proposals_xyxy{};
  /// Indicates that proposal coordinates were produced for this result.
  bool proposals_available = false;
  /// Stores signed class references interpreted using the selected domain.
  [[= AnalysisPlaneRule{AnalysisElementType::Int32}]] AnalysisDeviceBuffer class_references{};
  /// Supplies a floating-point confidence score per candidate.
  [[= AnalysisPlaneRule{AnalysisElementType::Float32}]] AnalysisDeviceBuffer confidences{};
  /// Carries three byte-valued display color channels per candidate.
  [[= AnalysisPlaneRule{AnalysisElementType::Uint8, AnalysisPlaneAxes::RgbChannels,
                        AnalysisPlaneHead::Colors}]] AnalysisDeviceBuffer colors_rgb{};
  /// Stores one source-region-sized byte mask per candidate or floating-point grids with their own
  /// resolution.
  [[= AnalysisPlaneRule{AnalysisElementType::Uint8, AnalysisPlaneAxes::MaskPixels,
                        AnalysisPlaneHead::Masks}]] AnalysisDeviceBuffer masks{};
  /// Declares initialized mask data independently of reserved plane capacity.
  bool masks_available = false;
  /// Limits the number of joints stored for each candidate.
  std::uint32_t keypoint_capacity = 0;
  /// Holds fixed-width floating-point joint packets with positions, scores and covariance.
  [[= AnalysisPlaneRule{AnalysisElementType::Float32, AnalysisPlaneAxes::JointPackets,
                        AnalysisPlaneHead::Keypoints}]] AnalysisDeviceBuffer keypoints{};
  /// Specifies the active joint prefix for each candidate independently of padding.
  [[= AnalysisPlaneRule{AnalysisElementType::Int32, AnalysisPlaneAxes::Values,
                        AnalysisPlaneHead::Keypoints}]] AnalysisDeviceBuffer keypoint_counts{};
  /// Indicates that joint packets and their counts may be consumed.
  bool keypoints_available = false;
  /// Determines how to interpret class references within the associated catalog.
  data::catalog::ClassReferenceDomain class_domain =
      data::catalog::ClassReferenceDomain::RawOutputSlot;
  /// Shares immutable class and keypoint definitions with result consumers.
  std::shared_ptr<const data::catalog::ClassCatalog> class_catalog{};
  /// Retains optional host evidence describing submitted score selection.
  std::optional<AnalysisRankingWork> ranking{};

  /// Check candidate capacity and head availability even when the known detection count is zero.
  [[nodiscard]] constexpr bool initialized(AnalysisPlaneHead head) const noexcept {
    if (!value_capacity)
      return false;
    switch (head) {
      case AnalysisPlaneHead::Required:
      case AnalysisPlaneHead::Colors:
        return true;
      case AnalysisPlaneHead::Masks:
        return masks_available;
      case AnalysisPlaneHead::Keypoints:
        return keypoints_available;
      case AnalysisPlaneHead::Proposals:
        return proposals_available;
    }
    return false;
  }

  /// Check exact plane extents, scalar types, candidate and joint limits and optional products
  /// according to the selected use.
  [[nodiscard]] bool valid_planes(AnalysisPlaneUse use) const noexcept;
};

/// Collect the reflected device buffer members used to traverse annotation storage.
inline constexpr auto kAnalysisDeviceBufferMembers =
    frameworks::reflection::materialize<AnalysisAnnotationStorage>(
        []<class, class Fields>() consteval {
          std::vector<std::meta::info> planes;
          for (const auto field : Fields::members)
            if (std::meta::type_of(field) == ^^AnalysisDeviceBuffer)
              planes.push_back(field);
          return std::define_static_array(planes);
        });
/// Retrieve the layout annotation associated with a particular buffer member.
template <std::meta::info Member>
inline constexpr auto analysis_plane_rule =
    frameworks::reflection::reflected_annotation<Member, AnalysisPlaneRule>();

/// Visit each device plane with its reflected rule while preserving the caller's storage access.
template <class Storage, class Visitor>
constexpr void visit_analysis_planes(Storage& storage, Visitor&& visitor) {
  template for (constexpr auto member : kAnalysisDeviceBufferMembers) {
    visitor.template operator()<member>(analysis_plane_rule<member>, storage.[:member:]);
  }
}

inline bool AnalysisAnnotationStorage::valid_planes(AnalysisPlaneUse use) const noexcept {
  const bool include_reserved = use == AnalysisPlaneUse::Supplied;
  if (value_capacity > std::numeric_limits<std::uint32_t>::max() ||
      ((value_capacity || !include_reserved) &&
       keypoint_capacity > data::catalog::kKeypointsPerClassCapacity) ||
      (proposals_available && (!value_capacity || !proposals_xyxy.address)) ||
      (masks_available && (!value_capacity || !masks.address)) ||
      (keypoints_available && (!value_capacity || !keypoint_capacity)))
    return false;
  const bool dense = masks.element_type == AnalysisElementType::Uint8;
  const AnalysisOutputCapacity capacity{
    static_cast<std::uint32_t>(value_capacity), keypoint_capacity,
    dense ? source_region.width : masks.shape.extents[2],
    dense ? source_region.height : masks.shape.extents[1], masks.element_type};
  bool valid = true;
  visit_analysis_planes(
      *this, [&]<std::meta::info>(AnalysisPlaneRule rule, const AnalysisDeviceBuffer& plane) {
        if (!initialized(rule.head)) {
          if (!include_reserved)
            return;
          if (!value_capacity || (rule.head == AnalysisPlaneHead::Masks && !plane.address)) {
            if (plane.capacity_bytes)
              valid = false;
            return;
          }
          if (rule.head == AnalysisPlaneHead::Proposals && !plane.address)
            return;
          if (rule.head == AnalysisPlaneHead::Keypoints && !keypoint_capacity) {
            if (plane.address || plane.capacity_bytes)
              valid = false;
            return;
          }
        }
        if (!plane.covers(rule.describe(capacity)))
          valid = false;
      });
  return valid;
}
}  // namespace mmltk::backend::ml::runtime
