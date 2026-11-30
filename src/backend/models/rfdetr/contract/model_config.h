#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <meta>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "src/backend/models/rfdetr/contract/model_topology.h"
#include "src/backend/models/rfdetr/contract/class_layout.h"
#include <vector>
#include "src/backend/models/rfdetr/contract/training_supervision.h"
#include "src/frameworks/reflection/reflection_metadata.h"
namespace mmltk::backend::models::rfdetr {
inline constexpr int kSegmentationMaskDownsample = 4;
struct PresetCatalogEntry;
enum class CompilationMode : std::uint8_t {
 kNone,
 kSelective,
 kFullTrace,
};
MMLTK_REFLECT_ENUM(CompilationMode)
[[nodiscard]] constexpr std::string_view cli_enum_spelling(const CompilationMode mode) noexcept {
 switch (mode) {
  case CompilationMode::kNone: return "none";
  case CompilationMode::kSelective: return "selective";
  case CompilationMode::kFullTrace: return "full";
 }
 return {};
}
struct NativeRfDetrConfig {
 MMLTK_MAX_BYTES(65536U) std::string preset_name;
 int resolution = 0;
 ModelTask task = ModelTask::Detection;
 BackboneConfig backbone{};
 ProjectorKind projector = ProjectorKind::Single;
 KeypointHeadKind keypoint_head = KeypointHeadKind::None;
 int keypoint_dimension_downscale = 1;
 bool keypoint_cross_attention = true;
 bool inter_instance_keypoint_attention = false;
 // Counts index physical classifier slots; at most 256 slots own foreground schemas.
 MMLTK_MAX_ITEMS(kMaximumClassOutputSlots) std::vector<std::uint16_t> keypoints_per_class {};
 int num_classes = 0;
 int num_queries = 0;
 int num_select = 0;
 int dec_layers = 0;
 int group_detr = 1;
 bool two_stage = true;
 int hidden_dim = 256;
 int patch_size = 16;
 int num_windows = 2;
 int positional_encoding_size = 24;
 int sa_nheads = 8;
 int ca_nheads = 16;
 int dec_n_points = 2;
 int dim_feedforward = 2048;
 bool bbox_reparam = true;
 bool lite_refpoint_refine = true;
 double cls_loss_coef = 1.0;
 double bbox_loss_coef = 5.0;
 double giou_loss_coef = 2.0;
 double mask_ce_loss_coef = 1.0;
 double mask_dice_loss_coef = 1.0;
 bool sum_group_losses = false;
 bool use_varifocal_loss = false;
 bool use_position_supervised_loss = false;
 bool ia_bce_loss = true;
 bool aux_loss = true;
 std::int64_t mask_point_sample_ratio = 16;
 double focal_alpha = 0.25;
 double set_cost_class = 2.0;
 double set_cost_bbox = 5.0;
 double set_cost_giou = 2.0;
 double keypoint_l1_loss_coef = 0.0;
 double keypoint_findable_loss_coef = 0.0;
 double keypoint_visible_loss_coef = 0.0;
 double keypoint_nll_loss_coef = 0.0;
 TrainingSupervisionConfig training_supervision;
 [[nodiscard]] bool has_masks() const noexcept { return task == ModelTask::Segmentation; }
 [[nodiscard]] bool has_keypoints() const noexcept { return task == ModelTask::Keypoints; }
 bool operator==(const NativeRfDetrConfig&) const = default;
};
MMLTK_REFLECT_FIELDS(NativeRfDetrConfig)
[[nodiscard]] bool native_model_config_valid(const NativeRfDetrConfig& config) noexcept;
[[nodiscard]] inline bool training_supervision_model_config_valid(const NativeRfDetrConfig& config) noexcept {
 if (!training_supervision_config_valid(config.training_supervision)) return false;
 if (training_supervision_admission_error(config.task, config.dec_layers, config.training_supervision)) return false;
 if (training_supervision_enabled(config.training_supervision) &&
     (config.num_queries < 0 || config.group_detr <= 0 ||
      !training_supervision_query_layout_valid(config.training_supervision, static_cast<std::size_t>(config.num_queries), static_cast<std::size_t>(config.group_detr), 0U))) {
  return false;
 }
 if (config.has_masks() && training_supervision_enabled(config.training_supervision) &&
     (!std::isfinite(config.mask_ce_loss_coef) || config.mask_ce_loss_coef < 0.0 || !std::isfinite(config.mask_dice_loss_coef) || config.mask_dice_loss_coef < 0.0 ||
      config.mask_point_sample_ratio <= 0))
  return false;
 if (config.training_supervision.assignment == TrainAssignmentKind::MatchFree) {
  if (!std::isfinite(config.set_cost_class) || config.set_cost_class < 0.0 || !std::isfinite(config.set_cost_bbox) || config.set_cost_bbox < 0.0 || !std::isfinite(config.set_cost_giou) ||
      config.set_cost_giou < 0.0 || (config.set_cost_class == 0.0 && config.set_cost_bbox == 0.0 && config.set_cost_giou == 0.0)) {
   return false;
  }
 }
 if (training_supervision_enabled(config.training_supervision) && (!std::isfinite(config.focal_alpha) || config.focal_alpha < 0.0 || config.focal_alpha > 1.0)) { return false; }
 if (config.training_supervision.denoising.enabled &&
     (!std::isfinite(config.cls_loss_coef) || config.cls_loss_coef < 0.0 || !std::isfinite(config.bbox_loss_coef) || config.bbox_loss_coef < 0.0 || !std::isfinite(config.giou_loss_coef) ||
      config.giou_loss_coef < 0.0 || (config.cls_loss_coef == 0.0 && config.bbox_loss_coef == 0.0 && config.giou_loss_coef == 0.0))) {
  return false;
 }
 return true;
}
[[nodiscard]] std::span<const PresetCatalogEntry> model_presets() noexcept;
[[nodiscard]] const PresetCatalogEntry* find_model_preset_by_weight_filename(std::string_view filename) noexcept;
[[nodiscard]] const PresetCatalogEntry* infer_model_preset_from_path(const std::filesystem::path& path);
[[nodiscard]] NativeRfDetrConfig native_config_from_preset(const PresetCatalogEntry& preset);
template <class Destination>
void project_loss_coefficients(Destination& destination, const NativeRfDetrConfig& source) {
 template for (constexpr auto member : std::define_static_array(std::meta::nonstatic_data_members_of(^^NativeRfDetrConfig, std::meta::access_context::current()))) {
  if constexpr (std::meta::identifier_of(member).ends_with("_loss_coef")) {
   template for (constexpr auto target : std::define_static_array(std::meta::nonstatic_data_members_of(^^Destination, std::meta::access_context::current()))) {
    if constexpr (std::meta::identifier_of(member) == std::meta::identifier_of(target)) destination.[:target:] = source.[:member:];
   }
  }
 }
}
void apply_stock_training_coefficients(NativeRfDetrConfig& config);
}  // namespace mmltk::backend::models::rfdetr
