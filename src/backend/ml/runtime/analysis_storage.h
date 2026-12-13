#pragma once
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/ml/runtime/analysis_value_count.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <meta>
#include <type_traits>
namespace mmltk::backend::ml::runtime {
inline constexpr std::size_t kMaximumAnalysisRank = 4U;
inline constexpr std::size_t kMaximumAnalysisRegions = 16U;
struct AnalysisRegion final {
 std::uint32_t x = 0U;
 std::uint32_t y = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }
 bool operator==(const AnalysisRegion&) const noexcept = default;
};
enum class AnalysisElementType : std::uint8_t { Float16, Float32, Int32, Int64, Uint8 };
[[nodiscard]] constexpr std::size_t analysis_element_bytes(AnalysisElementType type) noexcept {
 switch (type) {
  case AnalysisElementType::Float16: return 2U;
  case AnalysisElementType::Float32:
  case AnalysisElementType::Int32: return 4U;
  case AnalysisElementType::Int64: return 8U;
  case AnalysisElementType::Uint8: return 1U;
 }
 return 0U;
}
struct AnalysisShape final {
 std::uint8_t rank = 0U;
 std::uint32_t extents[kMaximumAnalysisRank]{};
 bool operator==(const AnalysisShape&) const = default;
 // Bytes for a prefix along the leading dimension. Zero denotes an empty or unrepresentable extent.
 [[nodiscard]] constexpr std::size_t bytes(AnalysisElementType type, std::size_t rows) const noexcept {
  if (!rank || rank > kMaximumAnalysisRank) return 0;
  auto stride = analysis_element_bytes(type);
  for (std::size_t axis = 1; axis < rank; ++axis) {
   if (!extents[axis] || stride > std::numeric_limits<std::size_t>::max() / extents[axis]) return 0;
   stride *= extents[axis];
  }
  return stride && rows <= std::numeric_limits<std::size_t>::max() / stride ? rows * stride : 0;
 }
};
// Host observation of submitted work. Operation and provider names have static storage.
struct AnalysisRankingWork final {
 std::string_view operation{}, provider{}, input_scalar{}, score_scalar{}, precision{};
 std::uint32_t input_resolution{};
 AnalysisShape scores{};
 std::uint32_t selected_per_row{}, ordered_per_row{};
 // Current-operation storage can alias the lane's retained eager allocation. Captured keys belong to the graph pool.
 std::uint64_t key_storage_bytes{}, eager_key_bytes{}, captured_key_bytes{};
 bool masks{}, keypoints{}, proposals{}, admitted_masks{}, admitted_keypoints{};
 bool operator==(const AnalysisRankingWork&) const = default;
};
enum class AnalysisExtent : std::uint8_t { Exact, Prefix };
struct AnalysisDeviceBuffer final {
 std::uintptr_t address = 0U;
 std::size_t capacity_bytes = 0U;
 AnalysisShape shape{};
 AnalysisElementType element_type = AnalysisElementType::Float32;
 [[nodiscard]] static constexpr AnalysisDeviceBuffer describe(AnalysisShape shape, AnalysisElementType type, std::uintptr_t address = 0) noexcept {
  return {address, shape.bytes(type, shape.extents[0]), shape, type};
 }
 [[nodiscard]] constexpr bool covers(const AnalysisDeviceBuffer& needed, AnalysisExtent extent = AnalysisExtent::Exact) const noexcept {
  if (!address || !needed.capacity_bytes || capacity_bytes < needed.capacity_bytes || needed.capacity_bytes - 1 > std::numeric_limits<std::uintptr_t>::max() - address ||
      element_type != needed.element_type || shape.rank != needed.shape.rank || shape.rank > kMaximumAnalysisRank || shape.extents[0] < needed.shape.extents[0] ||
      (extent == AnalysisExtent::Exact && shape.extents[0] != needed.shape.extents[0]))
   return false;
  for (std::size_t axis = 1; axis < shape.rank; ++axis)
   if (shape.extents[axis] != needed.shape.extents[axis]) return false;
  return true;
 }
};
// Coordinates and symmetric covariance use source-image pixels. Crop origins
// are included in coordinates and do not change covariance. Padding has zero
// confidence and NaN covariance. Counts explicitly name active joints.
struct AnalysisKeypoint final {
 float x, y, confidence, covariance_xx, covariance_xy, covariance_yy;
};
inline constexpr std::size_t kAnalysisKeypointChannels = sizeof(AnalysisKeypoint) / sizeof(float);
struct AnalysisOutputCapacity final {
 std::uint32_t candidates = 1;
 std::uint32_t joints = 0;
 std::uint32_t mask_width = 0, mask_height = 0;
 AnalysisElementType mask_type = AnalysisElementType::Uint8;
};
enum class AnalysisPlaneHead : std::uint8_t { Required, Colors, Masks, Keypoints, Proposals };
enum class AnalysisPlaneAxes : std::uint8_t { Values, BoxCoordinates, RgbChannels, MaskPixels, JointPackets };
struct AnalysisPlaneRule final {
 AnalysisElementType scalar;
 AnalysisPlaneAxes axes = AnalysisPlaneAxes::Values;
 AnalysisPlaneHead head = AnalysisPlaneHead::Required;
 [[nodiscard]] constexpr AnalysisDeviceBuffer describe(const AnalysisOutputCapacity& capacity, std::uintptr_t address = 0) const noexcept {
  AnalysisShape shape{1, {capacity.candidates}};
  auto type = scalar;
  switch (axes) {
   case AnalysisPlaneAxes::Values: break;
   case AnalysisPlaneAxes::BoxCoordinates: shape = {2, {capacity.candidates, 4}}; break;
   case AnalysisPlaneAxes::RgbChannels: shape = {2, {capacity.candidates, 3}}; break;
   case AnalysisPlaneAxes::JointPackets: shape = {3, {capacity.candidates, capacity.joints, kAnalysisKeypointChannels}}; break;
   case AnalysisPlaneAxes::MaskPixels:
    shape = {3, {capacity.candidates, capacity.mask_height, capacity.mask_width}};
    type = capacity.mask_type;
    if (type != scalar && type != AnalysisElementType::Float16 && type != AnalysisElementType::Float32) return {};
    break;
  }
  return AnalysisDeviceBuffer::describe(shape, type, address);
 }
};
enum class AnalysisPlaneUse : std::uint8_t { Supplied, Initialized };
struct AnalysisAnnotationStorage final {
 AnalysisRegion source_region{};
 std::size_t value_capacity = 0U;
 AnalysisValueCount count{};
 [[= AnalysisPlaneRule{AnalysisElementType::Float32, AnalysisPlaneAxes::BoxCoordinates}]] AnalysisDeviceBuffer boxes_xyxy{};
 [[= AnalysisPlaneRule{AnalysisElementType::Float32, AnalysisPlaneAxes::BoxCoordinates, AnalysisPlaneHead::Proposals}]] AnalysisDeviceBuffer proposals_xyxy{};
 bool proposals_available = false;
 [[= AnalysisPlaneRule{AnalysisElementType::Int32}]] AnalysisDeviceBuffer class_references{};
 [[= AnalysisPlaneRule{AnalysisElementType::Float32}]] AnalysisDeviceBuffer confidences{};
 [[= AnalysisPlaneRule{AnalysisElementType::Uint8, AnalysisPlaneAxes::RgbChannels, AnalysisPlaneHead::Colors}]] AnalysisDeviceBuffer colors_rgb{};
 [[= AnalysisPlaneRule{AnalysisElementType::Uint8, AnalysisPlaneAxes::MaskPixels, AnalysisPlaneHead::Masks}]] AnalysisDeviceBuffer masks{};
 // Capacity does not establish that a provider initialized a mask product.
 bool masks_available = false;
 std::uint32_t keypoint_capacity = 0;
 [[= AnalysisPlaneRule{AnalysisElementType::Float32, AnalysisPlaneAxes::JointPackets, AnalysisPlaneHead::Keypoints}]] AnalysisDeviceBuffer keypoints{};
 [[= AnalysisPlaneRule{AnalysisElementType::Int32, AnalysisPlaneAxes::Values, AnalysisPlaneHead::Keypoints}]] AnalysisDeviceBuffer keypoint_counts{};
 bool keypoints_available = false;
 data::catalog::ClassReferenceDomain class_domain = data::catalog::ClassReferenceDomain::RawOutputSlot;
 std::shared_ptr<const data::catalog::ClassCatalog> class_catalog{};
 std::optional<AnalysisRankingWork> ranking{};
 [[nodiscard]] bool valid_planes(AnalysisPlaneUse use) const noexcept;
};
template <std::meta::info Member>
inline constexpr auto analysis_plane_rule = frameworks::reflection::reflected_annotation<Member, AnalysisPlaneRule>();
template <class Storage, class Visitor>
constexpr void visit_analysis_planes(Storage& storage, Visitor&& visitor) {
 template for (constexpr auto member : std::define_static_array(std::meta::nonstatic_data_members_of(^^AnalysisAnnotationStorage, std::meta::access_context::current()))) {
  if constexpr (std::is_same_v<typename[:std::meta::type_of(member):], AnalysisDeviceBuffer>) visitor.template operator()<member>(analysis_plane_rule<member>, storage.[:member:]);
 }
}
inline bool AnalysisAnnotationStorage::valid_planes(AnalysisPlaneUse use) const noexcept {
 const bool include_reserved = use == AnalysisPlaneUse::Supplied;
 if (value_capacity > std::numeric_limits<std::uint32_t>::max() || ((value_capacity || !include_reserved) && keypoint_capacity > data::catalog::kKeypointsPerClassCapacity) ||
     (proposals_available && (!value_capacity || !proposals_xyxy.address)) || (masks_available && (!value_capacity || !masks.address)) ||
     (keypoints_available && (!value_capacity || !keypoint_capacity)))
  return false;
 const bool dense = masks.element_type == AnalysisElementType::Uint8;
 const AnalysisOutputCapacity capacity{
  static_cast<std::uint32_t>(value_capacity), keypoint_capacity, dense ? source_region.width : masks.shape.extents[2], dense ? source_region.height : masks.shape.extents[1], masks.element_type
 };
 bool valid = true;
 visit_analysis_planes(*this, [&]<std::meta::info>(AnalysisPlaneRule rule, const AnalysisDeviceBuffer& plane) {
  if (!value_capacity) {
   if (include_reserved && plane.capacity_bytes) valid = false;
   return;
  }
  if (rule.head == AnalysisPlaneHead::Proposals && !(include_reserved ? plane.address != 0 : proposals_available)) return;
  if (rule.head == AnalysisPlaneHead::Masks && !masks_available && (!include_reserved || !plane.address)) {
   if (include_reserved && plane.capacity_bytes) valid = false;
   return;
  }
  if (rule.head == AnalysisPlaneHead::Keypoints && !keypoints_available && (!include_reserved || !keypoint_capacity)) {
   if (include_reserved && (plane.address || plane.capacity_bytes)) valid = false;
   return;
  }
  if (!plane.covers(rule.describe(capacity))) valid = false;
 });
 return valid;
}
}  // namespace mmltk::backend::ml::runtime
