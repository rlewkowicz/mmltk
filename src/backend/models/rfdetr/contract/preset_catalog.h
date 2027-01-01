#pragma once
#include <array>
#include <meta>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <span>
#include <string_view>
#include "model_config.h"
#include "model_topology.h"
#include "train_hyperparameters.h"
#include "train_recipe.h"
#include "training_supervision.h"
#include "weight_catalog.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::models::rfdetr {
/// Identifies the license associated with an official model asset.
enum class ModelLicense : std::uint8_t {
  /// Catalog designation for Apache License 2.0.
  Apache20,
  /// Catalog designation for Platform Model License 1.0.
  PlatformModel10
};
MMLTK_REFLECT_ENUM(ModelLicense)

/// Describes an official checkpoint, its topology and default training settings.
struct PresetCatalogEntry final {
  /// Unique selector used as the preset’s catalog key.
  std::string_view preset_name;
  /// Full model title for selection and inspection.
  std::string_view display_name;
  /// Compact model size caption.
  std::string_view size_label;
  /// Output task supported by the official weights.
  ModelTask task;
  /// Nominal square input size in pixels.
  std::uint32_t resolution;
  /// Encoder family, widths and feature taps for this preset.
  BackboneConfig backbone;
  /// Unique local filename for the canonical checkpoint.
  std::string_view canonical_weight_filename;
  /// Download location published for the stock weights.
  std::string_view canonical_weight_url;
  /// Expected 32-character MD5 text for identifying the checkpoint.
  std::string_view canonical_weight_md5;
  /// Patch side length in input pixels.
  std::uint8_t patch_size;
  /// Window partitions per axis of the patch grid.
  std::uint8_t window_count;
  /// Side length of the stored positional grid.
  std::uint8_t positional_encoding_size;
  /// Number of decoder blocks in the stock architecture.
  std::uint8_t decoder_layer_count;
  /// Learned object queries per prediction group.
  std::uint16_t query_count;
  /// Default number of queries retained for postprocessing.
  std::uint16_t selected_query_count;
  /// Classifier width verified against the official checkpoint.
  std::uint16_t class_count;
  /// Channel width shared by decoder attention blocks.
  std::uint16_t hidden_dimension;
  /// Training groups sharing the decoder.
  std::uint8_t group_count;
  /// Whether encoder proposals initialize the decoder.
  bool two_stage;
  /// Stock scale for the classification loss term.
  double classification_loss_coefficient;
  /// Stock multiplier for coordinate regression loss.
  double bounding_box_loss_coefficient;
  /// Contribution of generalized box overlap to the preset loss.
  double generalized_iou_loss_coefficient;
  /// Cross-entropy contribution for segmentation masks.
  double mask_cross_entropy_loss_coefficient;
  /// Dice contribution for segmentation masks.
  double mask_dice_loss_coefficient;
  /// Unique upstream model class accepted as a preset selector.
  std::string_view upstream_class;
  /// Class count passed to the upstream constructor before checkpoint loading.
  std::uint16_t configured_class_count = 90U;
  /// Self-attention partitions of the decoder representation.
  std::uint8_t self_attention_heads = 8U;
  /// Cross-attention partitions of the decoder representation.
  std::uint8_t cross_attention_heads = 16U;
  /// Deformable attention sample count per head and feature level.
  std::uint8_t sampling_points = 2U;
  /// Intermediate width in each decoder feedforward network.
  std::uint16_t feedforward_dimension = 2048U;
  /// License designation attached to the distributed weights.
  ModelLicense license = ModelLicense::Apache20;
  /// Known class slot arrangement for this official asset.
  OfficialClassLayout official_class_layout = OfficialClassLayout::CocoSparse;
  /// Projection layout compatible with the preset task.
  ProjectorKind projector = ProjectorKind::Single;
  /// Pose head architecture for joint prediction.
  KeypointHeadKind keypoint_head = KeypointHeadKind::None;
  /// Width reduction applied to pose features.
  std::uint8_t keypoint_dimension_downscale = 1U;
  /// Permit pose features to attend to the encoded image.
  bool keypoint_cross_attention = true;
  /// Allow pose attention across individual detections.
  bool inter_instance_keypoint_attention = false;
  /// Joint count for the person category, zero outside pose models.
  std::uint16_t default_person_keypoints = 0U;
  /// Scale for the preset’s joint coordinate objective.
  double keypoint_l1_loss_coefficient = 0.0;
  /// Weight given to the predicted availability of joints.
  double keypoint_findable_loss_coefficient = 0.0;
  /// Scale for the joint visibility objective.
  double keypoint_visible_loss_coefficient = 0.0;
  /// Likelihood loss multiplier for pose uncertainty.
  double keypoint_nll_loss_coefficient = 0.0;
  /// Training extensions permitted by this architecture.
  PresetTrainingCapabilities training_capabilities{};
  /// Published starting values for a fresh training configuration.
  PresetTrainingDefaults training_defaults{};
  /// Compare asset identity, model topology and training defaults.
  constexpr bool operator==(const PresetCatalogEntry&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(PresetCatalogEntry)

/// Keeps matching aliases alongside presets without exporting them as catalog fields.
namespace preset_detail {
/// Groups optional selector and path tokens for a single preset. The published schema excludes
/// these internal matching tokens.
struct Aliases final {
  /// Alternative name recognized by exact catalog lookup.
  std::string_view selector{};
  /// Up to three extra tokens used when inferring a model from its path.
  std::array<std::string_view, 3> paths{};
};

/// Associates a public preset with private matching hints.
struct Declaration final {
  /// Model metadata exposed to downstream catalog consumers.
  PresetCatalogEntry preset;
  /// Supplementary names used only for matching this declaration.
  Aliases aliases{};
};

/// Build the ordered preset definitions and their matching tokens at compile time.
[[nodiscard]] consteval auto declarations() {
  constexpr std::string_view two_xlarge = "rf-detr-2xlarge";
  return std::array<Declaration, 16U>{{
    {{"rf-detr-nano",
      "RF-DETR Nano",
      "N",
      ModelTask::Detection,
      384U,
      {},
      "rf-detr-nano.pth",
      "https://repo.roboflow.com/rfdetr/nano_coco/checkpoint_best_regular.pth",
      "fb6504cce7fbdc783f7a46991f07639f",
      16U,
      2U,
      24U,
      2U,
      300U,
      300U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRNano"}},
    {{"rf-detr-small",
      "RF-DETR Small",
      "S",
      ModelTask::Detection,
      512U,
      {},
      "rf-detr-small.pth",
      "https://repo.roboflow.com/rfdetr/small_coco/checkpoint_best_regular.pth",
      "fb37061c1af7bace359c91b723a8d5c1",
      16U,
      2U,
      32U,
      3U,
      300U,
      300U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRSmall"}},
    {{"rf-detr-medium",
      "RF-DETR Medium",
      "M",
      ModelTask::Detection,
      576U,
      {},
      "rf-detr-medium.pth",
      "https://repo.roboflow.com/rfdetr/medium_coco/checkpoint_best_regular.pth",
      "7223f764a87b863f02eb8d52bf0ce2ee",
      16U,
      2U,
      36U,
      4U,
      300U,
      300U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRMedium"}},
    {{"rf-detr-large",
      "RF-DETR Large",
      "L",
      ModelTask::Detection,
      704U,
      {},
      "rf-detr-large-2026.pth",
      "https://repo.roboflow.com/rfdetr/rf-detr-large-2026.pth",
      "5cb72153541cbcb9aa6efa26222acc75",
      16U,
      2U,
      44U,
      // CLEANUP-IGNORE: Each immutable preset row remains a complete independently audited catalog record.
      4U,
      300U,
      300U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRLarge"}},
    {{"rf-detr-seg-nano",
      "RF-DETR Seg Nano",
      "N",
      ModelTask::Segmentation,
      312U,
      {},
      "rf-detr-seg-nano.pt",
      "https://repo.roboflow.com/rfdetr/rf-detr-seg-n-ft.pth",
      "9995497791d0ff1664a1d9ddee9cfd20",
      12U,
      1U,
      26U,
      4U,
      100U,
      100U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      5.0,
      5.0,
      "RFDETRSegNano"},
     {{}, {"seg-n"}}},
    {{"rf-detr-seg-small",
      "RF-DETR Seg Small",
      "S",
      ModelTask::Segmentation,
      384U,
      {},
      "rf-detr-seg-small.pt",
      "https://repo.roboflow.com/rfdetr/rf-detr-seg-s-ft.pth",
      "0a2a3006381d0c42853907e700eadd08",
      12U,
      2U,
      32U,
      // CLEANUP-IGNORE: Each immutable preset row remains a complete independently audited catalog record.
      4U,
      100U,
      100U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      5.0,
      5.0,
      "RFDETRSegSmall"},
     {{}, {"seg-s"}}},
    {{"rf-detr-seg-medium",
      "RF-DETR Seg Medium",
      "M",
      ModelTask::Segmentation,
      432U,
      {},
      "rf-detr-seg-medium.pt",
      "https://repo.roboflow.com/rfdetr/rf-detr-seg-m-ft.pth",
      "a49af1562c3719227ad43d0ca53b4c7a",
      12U,
      2U,
      36U,
      5U,
      200U,
      200U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      5.0,
      5.0,
      "RFDETRSegMedium"},
     {{}, {"seg-med", "seg-m"}}},
    {{"rf-detr-seg-large",
      "RF-DETR Seg Large",
      "L",
      ModelTask::Segmentation,
      504U,
      {},
      "rf-detr-seg-large.pt",
      "https://repo.roboflow.com/rfdetr/rf-detr-seg-l-ft.pth",
      "275f7b094909544ed2841c94a677d07e",
      12U,
      2U,
      42U,
      // CLEANUP-IGNORE: Each immutable preset row remains a complete independently audited catalog record.
      5U,
      200U,
      200U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      5.0,
      5.0,
      "RFDETRSegLarge"},
     {{}, {"seg-l"}}},
    {{"rf-detr-seg-xlarge",
      "RF-DETR Seg XLarge",
      "XL",
      ModelTask::Segmentation,
      624U,
      {},
      "rf-detr-seg-xlarge.pt",
      "https://repo.roboflow.com/rfdetr/rf-detr-seg-xl-ft.pth",
      "3693b35d0eea86ebb3e0444f4a611fba",
      12U,
      2U,
      52U,
      6U,
      300U,
      300U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      5.0,
      5.0,
      "RFDETRSegXLarge"},
     {{}, {"seg-xl"}}},
    {{"rf-detr-seg-xxlarge",
      "RF-DETR Seg 2XLarge",
      "2XL",
      ModelTask::Segmentation,
      768U,
      {},
      "rf-detr-seg-xxlarge.pt",
      "https://repo.roboflow.com/rfdetr/rf-detr-seg-2xl-ft.pth",
      "040bc3412af840fa8a47e0ff69b552ba",
      12U,
      2U,
      64U,
      // CLEANUP-IGNORE: Each immutable preset row remains a complete independently audited catalog record.
      6U,
      300U,
      300U,
      91U,
      256U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      5.0,
      5.0,
      "RFDETRSeg2XLarge"},
     {"rf-detr-seg-2xlarge", {"seg-2xl", "seg-2xlarge", "seg-xxl"}}},
    {{"rf-detr-atto",
      "RF-DETR Atto",
      "Atto",
      ModelTask::Detection,
      380U,
      {BackboneKind::PeCoreTiny, 192U, 768U, 3U, 12U, {2U, 5U, 8U, 11U}},
      "rf-detr-atto.pth",
      "https://storage.googleapis.com/rfdetr/platform-licensed/rf-detr-atto.pth",
      "89e793e6246ac5808e2f2769ae9b4fe0",
      20U,
      1U,
      19U,
      0U,
      300U,
      300U,
      91U,
      128U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRAtto",
      90U,
      4U,
      8U,
      2U,
      1024U,
      ModelLicense::PlatformModel10}},
    {{"rf-detr-femto",
      "RF-DETR Femto",
      "Femto",
      ModelTask::Detection,
      384U,
      {BackboneKind::PeCoreTiny, 192U, 768U, 3U, 12U, {2U, 5U, 8U, 11U}},
      "rf-detr-femto.pth",
      "https://storage.googleapis.com/rfdetr/platform-licensed/rf-detr-femto.pth",
      "f1265b9cf62c8d30ae94918b794ac69e",
      16U,
      2U,
      24U,
      2U,
      200U,
      200U,
      91U,
      128U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRFemto",
      90U,
      4U,
      8U,
      2U,
      1024U,
      ModelLicense::PlatformModel10}},
    {{"rf-detr-pico",
      "RF-DETR Pico",
      "Pico",
      ModelTask::Detection,
      560U,
      {BackboneKind::PeCoreTiny, 192U, 768U, 3U, 12U, {2U, 5U, 8U, 11U}},
      "rf-detr-pico.pth",
      "https://storage.googleapis.com/rfdetr/platform-licensed/rf-detr-pico.pth",
      "ab8da50b62f1f6b3ed234e1292139b72",
      20U,
      2U,
      28U,
      3U,
      200U,
      200U,
      91U,
      128U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRPico",
      90U,
      4U,
      8U,
      2U,
      1024U,
      ModelLicense::PlatformModel10}},
    {{"rf-detr-xlarge",
      "RF-DETR XLarge",
      "XLarge",
      ModelTask::Detection,
      700U,
      {BackboneKind::DinoV2Base, 768U, 3072U, 12U, 12U, {3U, 6U, 9U, 12U}},
      "rf-detr-xlarge.pth",
      "https://repo.roboflow.com/rfdetr/platform-licensed/rf-detr-xlarge.pth",
      "6ddf834f2bc5bed3214a82f9b0aaeed7",
      20U,
      1U,
      35U,
      5U,
      300U,
      300U,
      91U,
      512U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRXLarge",
      365U,
      16U,
      32U,
      4U,
      2048U,
      ModelLicense::PlatformModel10}},
    {{"rf-detr-xxlarge",
      "RF-DETR 2XLarge",
      "2XLarge",
      ModelTask::Detection,
      880U,
      {BackboneKind::DinoV2Base, 768U, 3072U, 12U, 12U, {3U, 6U, 9U, 12U}},
      "rf-detr-xxlarge.pth",
      "https://repo.roboflow.com/rfdetr/platform-licensed/rf-detr-xxlarge.pth",
      "e3204689c1f0280427e4c33e6a2ac6cd",
      20U,
      2U,
      44U,
      5U,
      300U,
      300U,
      91U,
      512U,
      13U,
      true,
      1.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETR2XLarge",
      365U,
      16U,
      32U,
      4U,
      2048U,
      ModelLicense::PlatformModel10},
     {two_xlarge, {two_xlarge, "rfdetr-2xlarge"}}},
    {{"rf-detr-keypoint-preview",
      "RF-DETR Keypoint Preview",
      "Preview",
      ModelTask::Keypoints,
      576U,
      {},
      "rf-detr-keypoint-preview-xlarge.pth",
      "https://repo.roboflow.com/rfdetr/rf-detr-keypoint-preview-xlarge.pth",
      "6de511943ee85a547d4c5cb527daf0eb",
      12U,
      2U,
      48U,
      4U,
      100U,
      100U,
      2U,
      256U,
      13U,
      true,
      2.0,
      5.0,
      2.0,
      1.0,
      1.0,
      "RFDETRKeypointPreview",
      90U,
      8U,
      16U,
      2U,
      2048U,
      ModelLicense::Apache20,
      OfficialClassLayout::PersonBackgroundFirst,
      ProjectorKind::DualKeypointOnly,
      KeypointHeadKind::GroupPose,
      1U,
      true,
      false,
      17U,
      1.0,
      1.0,
      1.0,
      1.0}},
  }};
}

/// Path and selector hints indexed in parallel with the public catalog.
inline constexpr auto aliases = [] consteval {
  constexpr auto rows = declarations();
  std::array<Aliases, rows.size()> result{};
  for (std::size_t i = 0; i < rows.size(); ++i)
    result[i] = rows[i].aliases;
  return result;
}();
}  // namespace preset_detail

/// Immutable preset rows projected from the shared declarations.
inline constexpr auto kPresetCatalog = [] consteval {
  constexpr auto rows = preset_detail::declarations();
  std::array<PresetCatalogEntry, rows.size()> presets{};
  for (std::size_t i = 0; i < rows.size(); ++i) {
    auto& preset = presets[i];
    preset = rows[i].preset;
    preset.training_capabilities =
        model_training_capabilities(preset.task, preset.decoder_layer_count);
  }
  return presets;
}();

/// Check unique preset identities, checkpoint metadata, dimensions and training values.
[[nodiscard]] consteval bool preset_catalog_is_valid() {
  /// Apply native geometry and loss checks to the published presets.
  using namespace model_config_detail;
  for (std::size_t index = 0U; index < kPresetCatalog.size(); ++index) {
    const auto& preset = kPresetCatalog[index];
    if (preset.preset_name.empty() || preset.display_name.empty() || preset.size_label.empty() ||
        preset.resolution == 0U || !model_task_name(preset.task).has_value() ||
        preset.resolution > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        backbone_encoder_name(preset.backbone.kind).empty() ||
        preset.canonical_weight_filename.empty() || preset.canonical_weight_url.empty() ||
        preset.canonical_weight_md5.size() != 32U || preset.patch_size == 0U ||
        preset.window_count == 0U || preset.positional_encoding_size == 0U ||
        !valid_decoder(preset.task, preset.decoder_layer_count, preset.two_stage) ||
        !valid_queries(preset.query_count, preset.selected_query_count) ||
        preset.class_count == 0U || preset.group_count == 0U ||
        mmltk::frameworks::reflection::validate_reflected_fields(preset.training_defaults) ||
        !train_recipe_values_valid(preset.training_defaults.recipe)) {
      return false;
    }
    if (preset.upstream_class.empty() || preset.feedforward_dimension == 0U ||
        !valid_attention(preset.hidden_dimension, preset.self_attention_heads,
                         preset.cross_attention_heads) ||
        !backbone_config_valid(preset.backbone) ||
        preset.resolution % (static_cast<std::uint32_t>(preset.patch_size) * preset.window_count) !=
            0U ||
        !valid_heads(preset.task, preset.keypoint_head, preset.projector) ||
        (preset.task == ModelTask::Keypoints) != (preset.default_person_keypoints != 0U))
      return false;
    if (!valid_losses(preset))
      return false;
    for (std::size_t sibling = index + 1U; sibling < kPresetCatalog.size(); ++sibling) {
      if (preset.preset_name == kPresetCatalog[sibling].preset_name ||
          preset.canonical_weight_filename == kPresetCatalog[sibling].canonical_weight_filename ||
          preset.upstream_class == kPresetCatalog[sibling].upstream_class) {
        return false;
      }
    }
  }
  return true;
}

static_assert(preset_catalog_is_valid());

/// Presents native presets to reflected catalog consumers.
struct RfdetrPresetCatalog final {
  /// Record supplied to clients enumerating available models.
  using row_type = PresetCatalogEntry;
  /// Stable reflection identity for the RF-DETR preset collection.
  static constexpr std::string_view identity = "rfdetr.presets";
  /// Borrow the static preset array in presentation order.
  static constexpr std::span<const row_type> rows{kPresetCatalog};

  /// Use the canonical preset name as its stable lookup key.
  [[nodiscard]] static constexpr std::string_view row_key(const row_type& row) noexcept {
    return row.preset_name;
  }

  /// Require the preset audit to succeed during catalog materialization.
  [[nodiscard]] static consteval bool valid() noexcept { return preset_catalog_is_valid(); }
};

/// Return a static preset matching its name, upstream class or selector alias, otherwise null.
[[nodiscard]] constexpr const PresetCatalogEntry* find_preset_catalog_entry(
    std::string_view preset_name) noexcept {
  for (std::size_t i = 0U; i < kPresetCatalog.size(); ++i) {
    const auto& preset = kPresetCatalog[i];
    const auto selector = preset_detail::aliases[i].selector;
    if (preset.preset_name == preset_name || preset.upstream_class == preset_name ||
        (!selector.empty() && selector == preset_name))
      return &preset;
  }
  return nullptr;
}
}  // namespace mmltk::backend::models::rfdetr
