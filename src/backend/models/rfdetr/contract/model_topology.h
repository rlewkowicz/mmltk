#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::models::rfdetr {
/// Specifies which outputs accompany RF-DETR class and box predictions.
enum class ModelTask : std::uint8_t {
  /// Predict categories and bounding boxes.
  Detection,
  /// Predict an instance mask alongside each detection.
  Segmentation,
  /// Estimate joint locations for detected instances.
  Keypoints,
};
MMLTK_REFLECT_ENUM(ModelTask)

/// Return the lowercase task caption or no value for an unknown task.
[[nodiscard]] constexpr std::optional<std::string_view> model_task_name(
    const ModelTask task) noexcept {
  switch (task) {
    case ModelTask::Detection:
      return "detection";
    case ModelTask::Segmentation:
      return "segmentation";
    case ModelTask::Keypoints:
      return "keypoints";
  }
  return std::nullopt;
}
/// Identifies the vision encoder implementation and pretrained asset family.
enum class BackboneKind : std::uint8_t {
  /// Use the small windowed DINOv2 encoder.
  DinoV2Small,
  /// Use the base-width windowed DINOv2 encoder.
  DinoV2Base,
  /// Use the tiny PE-Core vision transformer.
  PeCoreTiny
};
/// Determines how extracted features are projected for decoding.
enum class ProjectorKind : std::uint8_t {
  /// Share one feature projection across detection or segmentation.
  Single,
  /// Add a separate projection for keypoint features.
  DualKeypointOnly
};
/// Selects the optional pose prediction architecture.
enum class KeypointHeadKind : std::uint8_t {
  /// Omit pose decoding for box and mask models.
  None,
  /// Use grouped attention to predict keypoints.
  GroupPose
};
MMLTK_REFLECT_ENUM(BackboneKind)
MMLTK_REFLECT_ENUM(ProjectorKind)
MMLTK_REFLECT_ENUM(KeypointHeadKind)

/// Configures encoder channels, depth and the four feature taps.
struct BackboneConfig final {
  /// Encoder family determining feature index conventions.
  BackboneKind kind = BackboneKind::DinoV2Small;
  /// Token channel count divisible by the number of heads.
  std::uint16_t dimension = 384U;
  /// Hidden width of each encoder feedforward layer.
  std::uint16_t feedforward_dimension = 1536U;
  /// Number of parallel encoder attention heads.
  std::uint8_t heads = 6U;
  /// Encoder depth in transformer blocks.
  std::uint8_t layers = 12U;
  /// Increasing tap indices, zero-based for PE-Core and one-based for DINOv2.
  std::array<std::uint16_t, 4U> features{3U, 6U, 9U, 12U};
  /// Compare the encoder family, dimensions and feature taps.
  constexpr bool operator==(const BackboneConfig&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(BackboneConfig)

/// Check encoder kind, positive dimensions, head divisibility and tap ordering.
[[nodiscard]] constexpr bool backbone_config_valid(const BackboneConfig& config) noexcept {
  if (!mmltk::frameworks::reflection::enum_contains(config.kind) || config.dimension == 0U ||
      config.feedforward_dimension == 0U || config.heads == 0U ||
      config.dimension % config.heads != 0U || config.layers == 0U)
    return false;
  const bool zero_based = config.kind == BackboneKind::PeCoreTiny;
  for (std::size_t index = 0U; index < config.features.size(); ++index) {
    const auto feature = config.features[index];
    if ((zero_based ? feature >= config.layers : feature == 0U || feature > config.layers) ||
        (index != 0U && feature <= config.features[index - 1U]))
      return false;
  }
  return true;
}

/// Return the encoder configuration name or an empty view for an unknown kind.
[[nodiscard]] constexpr std::string_view backbone_encoder_name(BackboneKind kind) noexcept {
  switch (kind) {
    case BackboneKind::DinoV2Small:
      return "dinov2_windowed_small";
    case BackboneKind::DinoV2Base:
      return "dinov2_windowed_base";
    case BackboneKind::PeCoreTiny:
      return "pe_core_t";
  }
  return {};
}
}  // namespace mmltk::backend::models::rfdetr
