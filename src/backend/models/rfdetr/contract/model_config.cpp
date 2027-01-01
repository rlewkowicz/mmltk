#include "model_config.h"
#include "class_layout.h"
#include <algorithm>
#include <initializer_list>
#include <meta>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <stdexcept>
#include "preset_catalog.h"
#include "common/math/checked_arithmetic.h"
#include <type_traits>
#include "common/types/string_utils.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// Borrow the portion after the final slash, returning the whole URL without a separator.
[[nodiscard]] std::string_view url_basename(const std::string_view url) {
  const std::size_t slash = url.find_last_of('/');
  return slash == std::string_view::npos ? url : url.substr(slash + 1U);
}

/// Treat nonalphanumeric characters as delimiters for preset matching.
[[nodiscard]] bool is_match_boundary(const char character) {
  return !std::isalnum(static_cast<unsigned char>(character));
}

/// Look for a nonempty token bounded by delimiters or path ends.
[[nodiscard]] bool contains_path_token(const std::string_view normalized_path,
                                       const std::string_view candidate) {
  if (candidate.empty() || normalized_path.size() < candidate.size())
    return false;
  std::size_t position = normalized_path.find(candidate);
  while (position != std::string_view::npos) {
    const std::size_t end = position + candidate.size();
    if ((position == 0U || is_match_boundary(normalized_path[position - 1U])) &&
        (end == normalized_path.size() || is_match_boundary(normalized_path[end]))) {
      return true;
    }
    position = normalized_path.find(candidate, position + 1U);
  }
  return false;
}

/// Retain the highest matching base score plus token length, preserving earlier ties.
void consider_candidate(const PresetCatalogEntry& preset, const std::string_view normalized_path,
                        const std::string_view candidate, const std::size_t base_score,
                        const PresetCatalogEntry*& best, std::size_t& best_score) {
  if (!contains_path_token(normalized_path, candidate))
    return;
  const std::size_t score = base_score + candidate.size();
  if (score > best_score) {
    best = &preset;
    best_score = score;
  }
}
}  // namespace

std::span<const PresetCatalogEntry> model_presets() noexcept {
  return kPresetCatalog;
}

const PresetCatalogEntry* find_model_preset_by_weight_filename(
    const std::string_view filename) noexcept {
  if (filename.ends_with(".pth") || filename.ends_with(".pt")) {
    const auto stem = filename.substr(0U, filename.find_last_of('.'));
    if (const auto* alias = find_preset_catalog_entry(stem); alias && stem != alias->preset_name)
      return alias;
  }
  const PresetCatalogEntry* match = nullptr;
  for (const auto& preset : kPresetCatalog) {
    if (preset.canonical_weight_filename == filename)
      return &preset;
    if (url_basename(preset.canonical_weight_url) == filename) {
      if (match != nullptr)
        return nullptr;
      match = &preset;
    }
  }
  return match;
}

const PresetCatalogEntry* infer_model_preset_from_path(const std::filesystem::path& path) {
  if (path.empty())
    return nullptr;
  if (const auto* preset = find_model_preset_by_weight_filename(path.filename().string())) {
    return preset;
  }
  const std::string normalized = mmltk::common::types::to_lower(path.lexically_normal().string());
  const PresetCatalogEntry* best = nullptr;
  std::size_t best_score = 0U;
  for (std::size_t i = 0; i < kPresetCatalog.size(); ++i) {
    const auto& preset = kPresetCatalog[i];
    const std::string weight = mmltk::common::types::to_lower(preset.canonical_weight_filename);
    consider_candidate(preset, normalized, weight, 3000U, best, best_score);
    consider_candidate(
        preset, normalized,
        mmltk::common::types::to_lower(std::filesystem::path(weight).stem().string()), 2900U, best,
        best_score);
    consider_candidate(preset, normalized, mmltk::common::types::to_lower(preset.preset_name),
                       2800U, best, best_score);
    if (preset.preset_name.starts_with("rf-detr-")) {
      consider_candidate(preset, normalized,
                         mmltk::common::types::to_lower(
                             preset.preset_name.substr(std::string_view{"rf-detr-"}.size())),
                         1500U, best, best_score);
    }
    consider_candidate(preset, normalized, mmltk::common::types::to_lower(preset.upstream_class),
                       2800U, best, best_score);
    for (const auto token : preset_detail::aliases[i].paths) {
      if (token.empty())
        break;
      consider_candidate(preset, normalized, token, 1400U, best, best_score);
    }
  }
  return best;
}

void apply_stock_training_coefficients(NativeRfDetrConfig& config) {
  // Weight metadata describes its artifact. A fresh run takes the current recipe;
  // exact Resume never enters this operation.
  const auto task = config.task;
  const auto preset = std::ranges::find(kPresetCatalog, task, &PresetCatalogEntry::task);
  if (preset == kPresetCatalog.end())
    throw std::invalid_argument("RF-DETR training task is invalid");
  const auto stock = native_config_from_preset(*preset);
  project_loss_coefficients(config, stock);
}

namespace {
/// Destination record for projecting catalog presets into native settings.
using Config = NativeRfDetrConfig;
/// Catalog record supplying reflected model defaults.
using Preset = PresetCatalogEntry;

/// Resolve a destination member’s preset source or return reflected void for native defaults.
[[nodiscard]] consteval std::meta::info preset_source(std::meta::info target) {
  /// Pairs differently named members across the two configuration records.
  struct Rename {
    /// Reflected native member receiving the projected value.
    std::meta::info target;
    /// Reflected catalog member supplying that value.
    std::meta::info source;
  };

  constexpr Rename renamed[]{
    {^^Config::num_classes, ^^Preset::class_count},
    {^^Config::num_queries, ^^Preset::query_count},
    {^^Config::num_select, ^^Preset::selected_query_count},
    {^^Config::dec_layers, ^^Preset::decoder_layer_count},
    {^^Config::group_detr, ^^Preset::group_count},
    {^^Config::hidden_dim, ^^Preset::hidden_dimension},
    {^^Config::num_windows, ^^Preset::window_count},
    {^^Config::sa_nheads, ^^Preset::self_attention_heads},
    {^^Config::ca_nheads, ^^Preset::cross_attention_heads},
    {^^Config::dec_n_points, ^^Preset::sampling_points},
    {^^Config::dim_feedforward, ^^Preset::feedforward_dimension},
    {^^Config::cls_loss_coef, ^^Preset::classification_loss_coefficient},
    {^^Config::bbox_loss_coef, ^^Preset::bounding_box_loss_coefficient},
    {^^Config::giou_loss_coef, ^^Preset::generalized_iou_loss_coefficient},
    {^^Config::mask_ce_loss_coef, ^^Preset::mask_cross_entropy_loss_coefficient},
    {^^Config::mask_dice_loss_coef, ^^Preset::mask_dice_loss_coefficient},
    {^^Config::keypoint_l1_loss_coef, ^^Preset::keypoint_l1_loss_coefficient},
    {^^Config::keypoint_findable_loss_coef, ^^Preset::keypoint_findable_loss_coefficient},
    {^^Config::keypoint_visible_loss_coef, ^^Preset::keypoint_visible_loss_coefficient},
    {^^Config::keypoint_nll_loss_coef, ^^Preset::keypoint_nll_loss_coefficient},
  };
  for (const auto& entry : renamed)
    if (entry.target == target)
      return entry.source;
  // These are native training or execution policy, independent of preset topology.
  for (const auto field :
       {^^Config::bbox_reparam, ^^Config::lite_refpoint_refine, ^^Config::sum_group_losses,
        ^^Config::use_varifocal_loss, ^^Config::use_position_supervised_loss, ^^Config::ia_bce_loss,
        ^^Config::aux_loss, ^^Config::mask_point_sample_ratio, ^^Config::focal_alpha,
        ^^Config::set_cost_class, ^^Config::set_cost_bbox, ^^Config::set_cost_giou,
        ^^Config::training_supervision})
    if (target == field)
      return ^^void;
  return model_config_detail::field_named<Preset>(std::meta::identifier_of(target));
}

static_assert([] consteval {
  constexpr auto losses = model_config_detail::loss_fields<Preset>;
  constexpr auto native = model_config_detail::loss_fields<NativeRfDetrConfig>;
  if (losses.size() != native.size())
    return false;
  for (auto source : losses) {
    std::size_t count = 0;
    for (auto target : native)
      count += preset_source(target) == source;
    if (count != 1)
      return false;
  }
  return true;
}());

/// Copy like types, own borrowed text and check unsigned dimensions before narrowing.
template <class Destination, class Source>
void project_preset_value(Destination& target, const Source& value) {
  if constexpr (std::is_same_v<Destination, Source> || (std::is_same_v<Destination, std::string> &&
                                                        std::is_same_v<Source, std::string_view>)) {
    target = value;
  } else {
    static_assert(std::is_same_v<Destination, int> && std::is_unsigned_v<Source>);
    target =
        common::math::checked_cast<int>(value, "RF-DETR preset dimension exceeds the native range");
  }
}

/// Populate one native field, expanding person keypoints around any leading background slot.
template <std::meta::info Target>
void project_preset_field(NativeRfDetrConfig& config, const PresetCatalogEntry& preset) {
  if constexpr (Target == ^^NativeRfDetrConfig::keypoints_per_class) {
    if (preset.default_person_keypoints != 0U) {
      if (preset.official_class_layout == OfficialClassLayout::PersonBackgroundFirst)
        config.keypoints_per_class.push_back(0U);
      config.keypoints_per_class.push_back(preset.default_person_keypoints);
    }
  } else {
    constexpr auto source = preset_source(Target);
    if constexpr (source != ^^void)
      project_preset_value(config.[:Target:], preset.[:source:]);
  }
}
}  // namespace

NativeRfDetrConfig native_config_from_preset(const PresetCatalogEntry& preset) {
  NativeRfDetrConfig config{};
  model_config_detail::visit_fields<model_config_detail::members<NativeRfDetrConfig>>(
      [&]<auto target>() { project_preset_field<target>(config, preset); });
  return config;
}

bool native_model_config_valid(const NativeRfDetrConfig& config) noexcept {
  /// Use the reflected configuration checks when validating a resolved model.
  using namespace model_config_detail;
  if (!mmltk::frameworks::reflection::enum_contains(config.task) ||
      !mmltk::frameworks::reflection::enum_contains(config.backbone.kind) ||
      !mmltk::frameworks::reflection::enum_contains(config.projector) ||
      !mmltk::frameworks::reflection::enum_contains(config.keypoint_head) ||
      config.resolution <= 0 || config.num_classes <= 0 ||
      static_cast<std::size_t>(config.num_classes) > kMaximumClassOutputSlots ||
      !valid_queries(config.num_queries, config.num_select) ||
      !valid_decoder(config.task, config.dec_layers, config.two_stage) || config.group_detr <= 0 ||
      !valid_attention(config.hidden_dim, config.sa_nheads, config.ca_nheads) ||
      !valid_heads(config.task, config.keypoint_head, config.projector) ||
      config.dim_feedforward <= 0 || config.dec_n_points <= 0 || config.patch_size <= 0 ||
      config.num_windows <= 0 || config.positional_encoding_size <= 0 ||
      config.resolution / config.patch_size == 0 ||
      (config.resolution / config.patch_size) % config.num_windows != 0 ||
      (config.backbone.kind == BackboneKind::PeCoreTiny &&
       config.resolution % config.patch_size != 0) ||
      !backbone_config_valid(config.backbone) || !training_supervision_model_config_valid(config))
    return false;
  if (config.has_keypoints()) {
    const auto attention = config.keypoint_attention();
    if (!valid_attention(attention.width, attention.self_heads, attention.cross_heads) ||
        !config.lite_refpoint_refine || config.keypoints_per_class.empty() ||
        config.keypoints_per_class.size() > static_cast<std::size_t>(config.num_classes) ||
        config.keypoints_per_class.size() > kMaximumClassOutputSlots)
      return false;
    std::size_t active_classes = 0;
    for (const auto count : config.keypoints_per_class) {
      if (count > mmltk::backend::data::catalog::kKeypointsPerClassCapacity)
        return false;
      active_classes += count != 0U;
    }
    if (active_classes == 0 ||
        active_classes > mmltk::backend::data::catalog::kClassCatalogCapacity)
      return false;
  } else if (!config.keypoints_per_class.empty())
    return false;
  return valid_losses(config) &&
         valid_costs(config.set_cost_class, config.set_cost_bbox, config.set_cost_giou);
}
}  // namespace mmltk::backend::models::rfdetr

#include "contract.h"

namespace mmltk::backend::models::rfdetr {
std::string_view infer_artifact_preset(const std::filesystem::path& path) {
  const auto* preset = infer_model_preset_from_path(path);
  return preset == nullptr ? std::string_view{} : preset->preset_name;
}
}  // namespace mmltk::backend::models::rfdetr
