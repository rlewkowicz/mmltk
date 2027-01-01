#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "model_topology.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include "mmltk/frameworks/reflection/materializer.h"

namespace mmltk::backend::models::rfdetr {
/// Advertises the optional supervision mechanisms supported by a model.
struct PresetTrainingCapabilities final {
  /// Allow correspondence-based assignment in the decoder.
  bool match_free = false;
  /// Allow noisy target queries during training.
  bool denoising = false;
  /// Compare support for both decoder supervision extensions.
  constexpr bool operator==(const PresetTrainingCapabilities&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(PresetTrainingCapabilities)

/// Enable both extensions for models with a decoder outside keypoint tasks.
[[nodiscard]] constexpr PresetTrainingCapabilities model_training_capabilities(
    const ModelTask task, const std::int64_t decoder_layers) noexcept {
  const bool decoder_supervision = task != ModelTask::Keypoints && decoder_layers != 0;
  return {.match_free = decoder_supervision, .denoising = decoder_supervision};
}
/// Chooses the correspondence between prediction queries and targets.
enum class TrainAssignmentKind : std::uint8_t {
  /// Solve a discrete minimum-cost assignment.
  Hungarian,
  /// Use dense correspondence supervision without Hungarian assignment.
  MatchFree,
};
MMLTK_REFLECT_ENUM(TrainAssignmentKind)

/// Return the assignment’s CLI token or empty text for unknown values.
[[nodiscard]] constexpr std::string_view cli_enum_spelling(
    const TrainAssignmentKind assignment) noexcept {
  switch (assignment) {
    case TrainAssignmentKind::Hungarian:
      return "hungarian";
    case TrainAssignmentKind::MatchFree:
      return "match-free";
  }
  return {};
}

/// Recognize an exact assignment spelling or return no selection.
[[nodiscard]] constexpr std::optional<TrainAssignmentKind> train_assignment_from_spelling(
    const std::string_view spelling) noexcept {
  if (spelling == cli_enum_spelling(TrainAssignmentKind::Hungarian))
    return TrainAssignmentKind::Hungarian;
  if (spelling == cli_enum_spelling(TrainAssignmentKind::MatchFree))
    return TrainAssignmentKind::MatchFree;
  return std::nullopt;
}

/// Smallest positive representable float accepted above zero.
inline constexpr float kSupervisionOpenUnitMinimum = std::numeric_limits<float>::denorm_min();
/// Largest representable float below one.
inline constexpr float kSupervisionOpenUnitMaximum = std::nextafter(1.0F, 0.0F);
/// At most 64 copies of the denoising target group.
inline constexpr std::uint16_t kMaximumDenoisingGroups = 64U;

/// Controls dense target assignment and its loss contributions.
struct MatchFreeSupervisionConfig {
  /// Correspondence parameter strictly between zero and one.
  MMLTK_MINIMUM(float, kSupervisionOpenUnitMinimum)
  MMLTK_MAXIMUM(float, kSupervisionOpenUnitMaximum) MMLTK_FINITE float rho = 0.5F;
  /// Finite nonnegative scale for correspondence supervision.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float correspondence_weight = 1.0F;
  /// Finite nonnegative scale for the query objective.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float query_weight = 1.0F;
  /// Compare correspondence tuning and both objective weights.
  constexpr bool operator==(const MatchFreeSupervisionConfig&) const noexcept = default;
};

/// Controls noisy target groups added to ordinary decoder queries.
struct DenoisingSupervisionConfig {
  /// Include denoising queries in supervised training.
  bool enabled = false;
  /// Number of denoising groups from one to 64.
  MMLTK_MINIMUM(std::uint16_t, 1U)
  MMLTK_MAXIMUM(std::uint16_t, kMaximumDenoisingGroups) std::uint16_t groups = 5U;
  /// Probability of replacing a valid label with a different class when at least two classes are
  /// available.
  MMLTK_UNIT_FLOAT float label_noise_ratio = 0.2F;
  /// Constrains center noise to a positive fraction below one of each box half-extent.
  MMLTK_MINIMUM(float, kSupervisionOpenUnitMinimum)
  MMLTK_MAXIMUM(float, kSupervisionOpenUnitMaximum) MMLTK_FINITE float center_noise_scale = 0.4F;
  /// Relative box-size perturbation scale strictly between zero and one.
  MMLTK_MINIMUM(float, kSupervisionOpenUnitMinimum)
  MMLTK_MAXIMUM(float, kSupervisionOpenUnitMaximum) MMLTK_FINITE float size_noise_scale = 0.4F;
  /// Compare activation, replication count and label and box noise.
  constexpr bool operator==(const DenoisingSupervisionConfig&) const noexcept = default;
};

/// Specifies ordinary target assignment and optional denoising.
struct TrainingSupervisionConfig {
  /// Assignment algorithm for ordinary prediction queries.
  TrainAssignmentKind assignment = TrainAssignmentKind::Hungarian;
  /// Correspondence options used with match-free assignment.
  MatchFreeSupervisionConfig match_free;
  /// Additional noisy-target supervision independent of the assignment choice.
  DenoisingSupervisionConfig denoising;
  /// Compare the selected assignment and both supervision configurations.
  constexpr bool operator==(const TrainingSupervisionConfig&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(MatchFreeSupervisionConfig)
MMLTK_REFLECT_FIELDS(DenoisingSupervisionConfig)
MMLTK_REFLECT_FIELDS(TrainingSupervisionConfig)
static_assert(
    mmltk::frameworks::reflection::reflected_defaults_are_valid<TrainingSupervisionConfig>());
static_assert(
    mmltk::frameworks::reflection::ingress_policies_are_valid<TrainingSupervisionConfig>());

/// Check field ranges and require a positive objective weight in match-free mode.
[[nodiscard]] constexpr bool training_supervision_config_valid(
    const TrainingSupervisionConfig& config) noexcept {
  const bool selected_objective = config.assignment != TrainAssignmentKind::MatchFree ||
                                  config.match_free.correspondence_weight > 0.0F ||
                                  config.match_free.query_weight > 0.0F;
  return !mmltk::frameworks::reflection::validate_reflected_fields(config).has_value() &&
         mmltk::frameworks::reflection::enum_contains(config.assignment) && selected_objective;
}

/// Report whether either match-free assignment or denoising is active.
[[nodiscard]] constexpr bool training_supervision_enabled(
    const TrainingSupervisionConfig& config) noexcept {
  return config.assignment == TrainAssignmentKind::MatchFree || config.denoising.enabled;
}

/// Return a diagnostic when the task or decoder cannot support the requested extensions.
[[nodiscard]] constexpr std::optional<std::string_view> training_supervision_admission_error(
    const ModelTask task, const std::int64_t decoder_layers,
    const TrainingSupervisionConfig& config) noexcept {
  const auto capabilities = model_training_capabilities(task, decoder_layers);
  if (!training_supervision_enabled(config) ||
      ((config.assignment != TrainAssignmentKind::MatchFree || capabilities.match_free) &&
       (!config.denoising.enabled || capabilities.denoising)))
    return std::nullopt;
  if (task == ModelTask::Keypoints)
    return "Keypoint training requires stock Hungarian supervision; Match-Free and denoising are "
           "unsupported";
  return "Zero-decoder Atto training does not support Match-Free or denoising supervision";
}

/// Check that grouped ordinary and denoising query counts and their sum fit in size_t.
[[nodiscard]] constexpr bool training_supervision_query_layout_valid(
    const TrainingSupervisionConfig& config, const std::size_t ordinary_queries,
    const std::size_t ordinary_groups, const std::size_t maximum_targets) noexcept {
  if (ordinary_groups != 0U &&
      ordinary_queries > std::numeric_limits<std::size_t>::max() / ordinary_groups)
    return false;
  const std::size_t ordinary_count = ordinary_queries * ordinary_groups;
  const std::size_t denoising_groups = config.denoising.enabled ? config.denoising.groups : 0U;
  if (denoising_groups != 0U &&
      maximum_targets > std::numeric_limits<std::size_t>::max() / denoising_groups)
    return false;
  const std::size_t denoising_count = denoising_groups * maximum_targets;
  return denoising_count <= std::numeric_limits<std::size_t>::max() - ordinary_count;
}
}  // namespace mmltk::backend::models::rfdetr
