#pragma once
#include <algorithm>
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
#include "model_topology.h"
#include "backend/models/rfdetr/contract/class_layout.h"
#include <vector>
#include "training_supervision.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::models::rfdetr {
/// Produce one segmentation mask sample per four input pixels along each axis.
inline constexpr int kSegmentationMaskDownsample = 4;
struct PresetCatalogEntry;
/// Selects which parts of model execution use tracing.
enum class CompilationMode : std::uint8_t {
  /// Leave execution in eager mode.
  kNone,
  /// Trace supported portions while retaining eager execution elsewhere.
  kSelective,
  /// Request tracing of the full model graph.
  kFullTrace,
};
MMLTK_REFLECT_ENUM(CompilationMode)

/// Return the compilation option token or an empty view for an invalid mode.
[[nodiscard]] constexpr std::string_view cli_enum_spelling(const CompilationMode mode) noexcept {
  switch (mode) {
    case CompilationMode::kNone:
      return "none";
    case CompilationMode::kSelective:
      return "selective";
    case CompilationMode::kFullTrace:
      return "full";
  }
  return {};
}

/// Combines RF-DETR topology, query limits and training objectives.
struct NativeRfDetrConfig {
  /// Catalog identifier associated with this configuration.
  MMLTK_MAX_BYTES(65536U) std::string preset_name;
  /// Side length of the square network input in pixels.
  int resolution = 0;
  /// Task determining the required prediction and supervision heads.
  ModelTask task = ModelTask::Detection;
  /// Encoder dimensions and feature extraction stages.
  BackboneConfig backbone{};
  /// Feature projection strategy required by the active task.
  ProjectorKind projector = ProjectorKind::Single;
  /// Pose decoder choice, disabled for other tasks.
  KeypointHeadKind keypoint_head = KeypointHeadKind::None;
  /// Positive divisor reducing hidden width for keypoint attention.
  int keypoint_dimension_downscale = 1;
  /// Allow keypoint tokens to attend to image features.
  bool keypoint_cross_attention = true;
  /// Enable attention between keypoints belonging to different instances.
  bool inter_instance_keypoint_attention = false;
  /// Joint counts by physical classifier slot, with zero for inactive slots and at most 256 active
  /// classes.
  MMLTK_MAX_ITEMS(kMaximumClassOutputSlots) std::vector<std::uint16_t> keypoints_per_class {};
  /// Physical class output width, limited to 4,096 slots.
  int num_classes = 0;
  /// Object query positions available in each group.
  int num_queries = 0;
  /// Positive postprocessing selection limit at most the query count.
  int num_select = 0;
  /// Decoder depth, permitting zero only for two-stage detection.
  int dec_layers = 0;
  /// Positive number of query groups during training.
  int group_detr = 1;
  /// Initialize decoder queries from encoder proposals.
  bool two_stage = true;
  /// Decoder feature width divisible by both attention head counts.
  int hidden_dim = 256;
  /// Side length of one backbone patch in pixels.
  int patch_size = 16;
  /// Positive window count dividing the patch grid along each axis.
  int num_windows = 2;
  /// Spatial side length of the learned position table.
  int positional_encoding_size = 24;
  /// Parallel heads for decoder self-attention.
  int sa_nheads = 8;
  /// Parallel heads for decoder cross-attention.
  int ca_nheads = 16;
  /// Sampling points per deformable attention head and level.
  int dec_n_points = 2;
  /// Hidden units in the decoder feedforward block.
  int dim_feedforward = 2048;
  /// Predict bounding boxes relative to reference geometry.
  bool bbox_reparam = true;
  /// Use lightweight reference refinement, required by keypoint models.
  bool lite_refpoint_refine = true;
  /// Multiplier for the classification objective.
  double cls_loss_coef = 1.0;
  /// Weight of the absolute box coordinate error.
  double bbox_loss_coef = 5.0;
  /// Weight assigned to generalized intersection-over-union loss.
  double giou_loss_coef = 2.0;
  /// Pixel classification loss multiplier for segmentation.
  double mask_ce_loss_coef = 1.0;
  /// Overlap loss multiplier for predicted masks.
  double mask_dice_loss_coef = 1.0;
  /// Accumulate group losses without averaging across query groups.
  bool sum_group_losses = false;
  /// Select the varifocal classification objective.
  bool use_varifocal_loss = false;
  /// Use localization information to supervise classification.
  bool use_position_supervised_loss = false;
  /// Enable IoU-aware binary cross-entropy for classification.
  bool ia_bce_loss = true;
  /// Include intermediate decoder predictions in training losses.
  bool aux_loss = true;
  /// Divisor used to choose the number of mask points for supervision.
  std::int64_t mask_point_sample_ratio = 16;
  /// Class balancing factor for focal loss in the unit interval.
  double focal_alpha = 0.25;
  /// Classification cost multiplier for assigning targets to queries.
  double set_cost_class = 2.0;
  /// Absolute box distance weight in target matching.
  double set_cost_bbox = 5.0;
  /// Generalized overlap cost weight in target matching.
  double set_cost_giou = 2.0;
  /// Contribution of absolute joint coordinate error.
  double keypoint_l1_loss_coef = 0.0;
  /// Weight for determining whether each joint can be located.
  double keypoint_findable_loss_coef = 0.0;
  /// Contribution of keypoint visibility classification.
  double keypoint_visible_loss_coef = 0.0;
  /// Weight of the keypoint negative log-likelihood objective.
  double keypoint_nll_loss_coef = 0.0;
  /// Assignment and denoising settings constrained by task and query geometry.
  TrainingSupervisionConfig training_supervision;

  /// Check whether the task emits instance masks.
  [[nodiscard]] bool has_masks() const noexcept { return task == ModelTask::Segmentation; }

  /// Check whether the task requires pose outputs.
  [[nodiscard]] bool has_keypoints() const noexcept { return task == ModelTask::Keypoints; }

  /// Reports the reduced embedding and head layout for pose attention.
  struct KeypointAttention {
    /// Channels remaining after the keypoint width reduction.
    int width;
    /// Self-attention heads after reduction, at least one for a valid scale.
    int self_heads;
    /// Cross-attention heads derived from the same width divisor.
    int cross_heads;
  };

  /// Return zero dimensions for a nonpositive or indivisible scale, otherwise the reduced layout.
  [[nodiscard]] constexpr KeypointAttention keypoint_attention() const noexcept {
    const int scale = keypoint_dimension_downscale;
    if (scale <= 0 || hidden_dim % scale != 0)
      return {};
    return {hidden_dim / scale, std::max(1, sa_nheads / scale), std::max(1, ca_nheads / scale)};
  }

  /// Compare architecture, loss settings, query limits and supervision.
  bool operator==(const NativeRfDetrConfig&) const = default;
};
MMLTK_REFLECT_FIELDS(NativeRfDetrConfig)

/// Compile-time helpers for matching presets to configurations and checking model constraints.
namespace model_config_detail {
/// Reflected member sequence for a configuration record without base classes.
template <class Owner>
inline constexpr auto members =
    frameworks::reflection::materialize<Owner>([]<class, class Fields>() consteval {
      static_assert(Fields::bases.empty(), "configuration projections require flat records");
      return Fields::members;
    });

/// Find a unique member by name or return reflected void if absent.
template <class Owner>
[[nodiscard]] consteval std::meta::info matching_field(std::string_view name) {
  std::meta::info result = ^^void;
  for (auto member : members<Owner>) {
    if (std::meta::identifier_of(member) != name)
      continue;
    if (result != ^^void)
      throw "ambiguous RF-DETR configuration member";
    result = member;
  }
  return result;
}

/// Require an unambiguous reflected member name at compile time.
template <class Owner>
[[nodiscard]] consteval std::meta::info field_named(std::string_view name) {
  const auto result = matching_field<Owner>(name);
  if (result == ^^void)
    throw "unclassified RF-DETR configuration member";
  return result;
}
/// Select double-valued loss coefficients by the record’s naming convention.
template <class Record>
inline constexpr auto loss_fields = [] consteval {
  static_assert(std::is_same_v<Record, NativeRfDetrConfig> ||
                std::is_same_v<Record, PresetCatalogEntry>);
  constexpr std::string_view suffix =
      std::is_same_v<Record, NativeRfDetrConfig> ? "_loss_coef" : "_loss_coefficient";
  std::vector<std::meta::info> losses;
  for (auto field : members<Record>) {
    if (!std::meta::identifier_of(field).ends_with(suffix))
      continue;
    if (std::meta::dealias(std::meta::type_of(field)) != ^^double)
      throw "loss coefficient must be double";
    losses.push_back(field);
  }
  return std::define_static_array(losses);
}();

/// Invoke a templated visitor for each selected reflected field.
template <const auto& Fields, class Visitor>
constexpr void visit_fields(Visitor&& visitor) {
  template for (constexpr auto field : Fields) {
    visitor.template operator()<field>();
  }
}

/// Require finite nonnegative values for all supplied costs.
[[nodiscard]] constexpr bool valid_costs(auto... costs) noexcept {
  return ((std::isfinite(costs) && costs >= 0.0) && ...);
}

/// Validate every reflected loss coefficient in a preset or native model.
template <class Record>
[[nodiscard]] constexpr bool valid_losses(const Record& record) noexcept {
  template for (constexpr auto member : loss_fields<Record>) {
    if (!valid_costs(record.[:member:]))
      return false;
  }
  return true;
}

/// Require valid costs with at least one positive contribution.
[[nodiscard]] constexpr bool active_costs(auto... costs) noexcept {
  return valid_costs(costs...) && ((costs > 0.0) || ...);
}

/// Accept a positive selection count bounded by available queries.
[[nodiscard]] constexpr bool valid_queries(std::int64_t queries, std::int64_t selected) noexcept {
  return selected > 0 && selected <= queries;
}

/// Allow an empty decoder only for detection with encoder proposals.
[[nodiscard]] constexpr bool valid_decoder(ModelTask task, int layers, bool two_stage) noexcept {
  return layers > 0 || (layers == 0 && task == ModelTask::Detection && two_stage);
}

/// Require positive head counts that both divide the feature width.
[[nodiscard]] constexpr bool valid_attention(int width, int self, int cross) noexcept {
  return width > 0 && self > 0 && cross > 0 && width % self == 0 && width % cross == 0;
}

/// Check the task’s permitted projector and keypoint head combination.
[[nodiscard]] constexpr bool valid_heads(ModelTask task, KeypointHeadKind head,
                                         ProjectorKind projector) noexcept {
  return task == ModelTask::Keypoints
             ? head == KeypointHeadKind::GroupPose && projector == ProjectorKind::DualKeypointOnly
             : head == KeypointHeadKind::None && projector == ProjectorKind::Single;
}
}  // namespace model_config_detail

/// Check model geometry, task topology, losses and supervision together before construction.
[[nodiscard]] bool native_model_config_valid(const NativeRfDetrConfig& config) noexcept;

/// Validate supervision against task, decoder, query capacity and required active costs.
[[nodiscard]] inline bool training_supervision_model_config_valid(
    const NativeRfDetrConfig& config) noexcept {
  if (!training_supervision_config_valid(config.training_supervision))
    return false;
  if (training_supervision_admission_error(config.task, config.dec_layers,
                                           config.training_supervision))
    return false;
  if (training_supervision_enabled(config.training_supervision) &&
      (config.num_queries < 0 || config.group_detr <= 0 ||
       !training_supervision_query_layout_valid(config.training_supervision,
                                                static_cast<std::size_t>(config.num_queries),
                                                static_cast<std::size_t>(config.group_detr), 0U))) {
    return false;
  }
  /// Use the common numerical predicates for supervision-specific loss and cost checks.
  using namespace model_config_detail;
  if (config.has_masks() && training_supervision_enabled(config.training_supervision) &&
      (!valid_costs(config.mask_ce_loss_coef, config.mask_dice_loss_coef) ||
       config.mask_point_sample_ratio <= 0))
    return false;
  if (config.training_supervision.assignment == TrainAssignmentKind::MatchFree &&
      !active_costs(config.set_cost_class, config.set_cost_bbox, config.set_cost_giou))
    return false;
  if (training_supervision_enabled(config.training_supervision) &&
      (!valid_costs(config.focal_alpha) || config.focal_alpha > 1.0))
    return false;
  if (config.training_supervision.denoising.enabled &&
      !active_costs(config.cls_loss_coef, config.bbox_loss_coef, config.giou_loss_coef))
    return false;
  return true;
}

/// Borrow all static model presets in catalog order.
[[nodiscard]] std::span<const PresetCatalogEntry> model_presets() noexcept;
/// Match a weight filename, alias or unambiguous download basename, returning null otherwise.
[[nodiscard]] const PresetCatalogEntry* find_model_preset_by_weight_filename(
    std::string_view filename) noexcept;
/// Prefer filename evidence, then score delimited path tokens, returning null without a match.
[[nodiscard]] const PresetCatalogEntry* infer_model_preset_from_path(
    const std::filesystem::path& path);
/// Materialize an owned configuration from catalog values and native-only defaults.
[[nodiscard]] NativeRfDetrConfig native_config_from_preset(const PresetCatalogEntry& preset);

/// Copy all reflected loss coefficients into matching, identically typed destination members.
template <class Destination>
void project_loss_coefficients(Destination& destination, const NativeRfDetrConfig& source) {
  template for (constexpr auto member : model_config_detail::loss_fields<NativeRfDetrConfig>) {
    constexpr auto target =
        model_config_detail::field_named<Destination>(std::meta::identifier_of(member));
    static_assert(std::meta::type_of(target) == std::meta::type_of(member));
    destination.[:target:] = source.[:member:];
  }
}

/// Restore current task coefficients for a fresh run, throwing if no preset covers the task.
void apply_stock_training_coefficients(NativeRfDetrConfig& config);
}  // namespace mmltk::backend::models::rfdetr
