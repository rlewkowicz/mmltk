#pragma once
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <meta>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include "backend/models/rfdetr/contract/model_topology.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/serialization/cbor_wire.h"

/// Freezes serialization-only field order, scalar widths, enum spellings and limits for version-one
/// session identity.
namespace mmltk::backend::models::rfdetr::detail::training_identity_v1 {
// Persisted identity values from application 1c13fec8b04036661a4028b8807d0e1cff42407d:
// contract/model_config.h, contract/training_supervision.h, contract/class_layout.h,
// data/catalog/class_catalog.h; encoding in training/train.cpp and core/class_layout.cpp.
// These declarations are serialization-only. Their fields, order, scalar types,
// enum spellings and limits must not follow changes to the execution vocabulary.
/// Bounds encoded supervision to 4096 bytes, 128 items and 16 levels.
inline constexpr mmltk::frameworks::serialization::wire::Limits kSupervisionLimits{
  .max_bytes = 4096U, .max_items = 128U, .max_depth = 16U};
/// Bounds class layout to one MiB, 1048576 items and 64 levels.
inline constexpr mmltk::frameworks::serialization::wire::Limits kClassLayoutLimits{
  .max_bytes = 1024U * 1024U, .max_items = 1024U * 1024U, .max_depth = 64U};
/// Smallest representable positive float admitted for an open-unit parameter.
inline constexpr float kOpenUnitMinimum = std::numeric_limits<float>::denorm_min();
/// Largest float below one admitted for an open-unit parameter.
inline constexpr float kOpenUnitMaximum = std::nextafter(1.0F, 0.0F);
/// Identifies the assignment policy encoded in a version-one training signature.
enum class TrainAssignmentKind : std::uint8_t {
  /// Uses minimum-cost bipartite matching between predictions and targets.
  Hungarian,
  /// Uses correspondence scores to select supervision without Hungarian pairing.
  MatchFree
};
/// Classifies how an output position participates in foreground supervision.
enum class ClassSlotRole : std::uint8_t {
  /// Maps the output position to an ordered foreground class.
  Foreground,
  /// Reserves the output position for explicit background.
  Background,
  /// Records an output position intentionally excluded from classification.
  Unused,
  /// Leaves the position's semantic mapping undetermined.
  Unresolved
};
/// Records the activation convention for classifier scores.
enum class ClassScoreEncoding : std::uint8_t {
  /// Treats each class logit as an independent binary prediction.
  SigmoidLogits,
  /// Interprets logits as competing scores normalized across classes.
  SoftmaxLogits
};
/// Records how the classifier represents an unmatched prediction.
enum class NoObjectEncoding : std::uint8_t {
  /// Represents no object by negative targets for every foreground class.
  AllNegative,
  /// Uses a dedicated background output for unmatched predictions.
  ExplicitBackground,
  /// Leaves the no-object convention unspecified in persisted metadata.
  Unspecified
};
/// Records the provenance of the saved classifier interpretation.
enum class ClassLayoutOrigin : std::uint8_t {
  /// No source of class semantics has been established.
  Unresolved,
  /// Derives the mapping from the native training catalog.
  NativeTraining,
  /// Takes class semantics from metadata embedded in the model.
  Embedded,
  /// Uses an external descriptor tied to the artifact digest.
  DigestDescriptor,
  /// Uses class evidence associated with a verified model asset.
  VerifiedAsset
};
MMLTK_REFLECT_ENUM(TrainAssignmentKind)
MMLTK_REFLECT_ENUM(ClassSlotRole)
MMLTK_REFLECT_ENUM(ClassScoreEncoding)
MMLTK_REFLECT_ENUM(NoObjectEncoding)
MMLTK_REFLECT_ENUM(ClassLayoutOrigin)

/// Preserves the version-one correspondence threshold and supervision loss weights.
struct MatchFreeSupervisionConfig final {
  /// Fraction of the positive column maximum required for selection, strictly between zero and one.
  MMLTK_MINIMUM(float, kOpenUnitMinimum)
  MMLTK_MAXIMUM(float, kOpenUnitMaximum) MMLTK_FINITE float rho = 0.5F;
  /// Finite nonnegative multiplier for correspondence supervision.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float correspondence_weight = 1.0F;
  /// Finite nonnegative multiplier for query supervision.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float query_weight = 1.0F;
};

/// Preserves denoising group and perturbation settings used by the saved identity.
struct DenoisingSupervisionConfig final {
  /// Includes denoising queries in training when set.
  bool enabled = false;
  /// Number of denoising groups, from one through 64.
  MMLTK_MINIMUM(std::uint16_t, 1U) MMLTK_MAXIMUM(std::uint16_t, 64U) std::uint16_t groups = 5U;
  /// Probability of perturbing a class label, from zero through one.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float label_noise_ratio = 0.2F;
  /// Relative center perturbation scale strictly between zero and one.
  MMLTK_MINIMUM(float, kOpenUnitMinimum)
  MMLTK_MAXIMUM(float, kOpenUnitMaximum) MMLTK_FINITE float center_noise_scale = 0.4F;
  /// Relative size perturbation scale strictly between zero and one.
  MMLTK_MINIMUM(float, kOpenUnitMinimum)
  MMLTK_MAXIMUM(float, kOpenUnitMaximum) MMLTK_FINITE float size_noise_scale = 0.4F;
};

/// Combines the frozen assignment and auxiliary supervision settings serialized into the signature.
struct TrainingSupervisionConfig final {
  /// Determines how detection targets are associated with queries.
  TrainAssignmentKind assignment = TrainAssignmentKind::Hungarian;
  /// Threshold and loss factors retained for correspondence-based supervision.
  MatchFreeSupervisionConfig match_free;
  /// Noise settings retained independently of the main assignment method.
  DenoisingSupervisionConfig denoising;
};
MMLTK_REFLECT_FIELDS(MatchFreeSupervisionConfig)
MMLTK_REFLECT_FIELDS(DenoisingSupervisionConfig)
MMLTK_REFLECT_FIELDS(TrainingSupervisionConfig)

/// Defines the ordered model facts incorporated into version-one training identity.
struct Configuration final {
  /// Preset name identifying the model configuration.
  std::string preset_name;
  /// Square model input side length in pixels.
  int resolution = 0;
  /// Distinguishes segmentation from detection in the two-task encoding.
  bool segmentation = false;
  /// Output width of the classifier including reserved positions.
  int num_classes = 0;
  /// Number of object queries represented by the model.
  int num_queries = 0;
  /// Prediction selection count encoded with the query configuration.
  int num_select = 0;
  /// Number of decoder layers contributing to the topology.
  int dec_layers = 0;
  /// Number of grouped query sets used during training.
  int group_detr = 1;
  /// Enables proposal generation before decoder refinement.
  bool two_stage = true;
  /// Embedding width of the transformer hidden state.
  int hidden_dim = 256;
  /// Image patch side length in pixels.
  int patch_size = 16;
  /// Window subdivision count for the image backbone.
  int num_windows = 2;
  /// Spatial grid size used for positional embeddings.
  int positional_encoding_size = 24;
  /// Parallel heads in decoder self-attention.
  int sa_nheads = 8;
  /// Parallel heads in decoder cross-attention.
  int ca_nheads = 16;
  /// Sampling point count used by deformable decoder attention.
  int dec_n_points = 2;
  /// Intermediate width of the transformer feed-forward network.
  int dim_feedforward = 2048;
  /// Selects the model's reparameterized box prediction rule.
  bool bbox_reparam = true;
  /// Selects lightweight decoder reference-point refinement.
  bool lite_refpoint_refine = true;
  /// Multiplier applied to classification loss.
  double cls_loss_coef = 1.0;
  /// Multiplier applied to box coordinate loss.
  double bbox_loss_coef = 5.0;
  /// Multiplier applied to generalized intersection-over-union loss.
  double giou_loss_coef = 2.0;
  /// Multiplier applied to mask cross-entropy loss.
  double mask_ce_loss_coef = 1.0;
  /// Multiplier applied to mask Dice loss.
  double mask_dice_loss_coef = 1.0;
  /// Selects summation of supervision losses across query groups.
  bool sum_group_losses = false;
  /// Enables varifocal classification weighting.
  bool use_varifocal_loss = false;
  /// Enables position-supervised classification targets.
  bool use_position_supervised_loss = false;
  /// Enables overlap-aware binary cross-entropy supervision.
  bool ia_bce_loss = true;
  /// Includes intermediate decoder outputs in supervision.
  bool aux_loss = true;
  /// Ratio used to derive the number of spatial points sampled for mask losses.
  std::int64_t mask_point_sample_ratio = 16;
  /// Class balance coefficient used by focal loss.
  double focal_alpha = 0.25;
  /// Classification term weight in query-to-target matching cost.
  double set_cost_class = 2.0;
  /// Box coordinate term weight in query-to-target matching cost.
  double set_cost_bbox = 5.0;
  /// Generalized overlap term weight in query-to-target matching cost.
  double set_cost_giou = 2.0;
  /// Nested supervision record encoded as bounded JSON in the configuration signature.
  TrainingSupervisionConfig training_supervision;
};
MMLTK_REFLECT_FIELDS(Configuration)

/// Encodes one bounded class name within the frozen catalog.
struct ClassName final {
  /// Class label limited to 256 bytes.
  MMLTK_MAX_BYTES(256U) std::string value;
};

/// Preserves class ordering used to identify a saved model.
struct OrderedClassCatalog final {
  /// Up to 256 bounded names in catalog order.
  MMLTK_MAX_ITEMS(256U) std::vector<ClassName> names;
};

/// Describes one classifier output's meaning under the original layout schema.
struct ModelClassSlot final {
  /// Determines whether this output identifies a class, background or neither.
  ClassSlotRole role = ClassSlotRole::Unresolved;
  /// Optional position in the ordered foreground catalog.
  std::optional<std::uint32_t> foreground_index;
};

/// Records how the version-one class interpretation was established.
struct ClassLayoutProvenance final {
  /// Evidence category identifying the source of the layout.
  ClassLayoutOrigin origin = ClassLayoutOrigin::Unresolved;
  /// Name of the layout producer, limited to 1024 bytes.
  MMLTK_MAX_BYTES(1024U) std::string producer;
  /// Artifact digest associated with the layout, limited to 64 bytes.
  MMLTK_MAX_BYTES(64U) std::string artifact_sha256;
};

/// Encodes classifier slots, ordered classes and their evidence for version-one identity.
struct ModelClassLayout final {
  /// Version of the serialized classifier layout record.
  std::uint32_t version = 1U;
  /// Ordered categories used by the foreground mapping.
  OrderedClassCatalog foreground;
  /// Ordered class labels supplied as evidence for interpreting the model.
  OrderedClassCatalog class_name_evidence;
  /// Up to 4096 classifier positions in output order.
  MMLTK_MAX_ITEMS(4096U) std::vector<ModelClassSlot> slots;
  /// Activation convention used to interpret classifier logits.
  ClassScoreEncoding scores = ClassScoreEncoding::SigmoidLogits;
  /// Representation of unmatched predictions in the classifier output.
  NoObjectEncoding no_object = NoObjectEncoding::Unspecified;
  /// Origin, producer and artifact evidence behind the mapping.
  ClassLayoutProvenance provenance;
  /// Indicates that supervision tensors follow foreground catalog order.
  bool supervision_in_foreground_order = false;
};
MMLTK_REFLECT_FIELDS(ClassName)
MMLTK_REFLECT_FIELDS(OrderedClassCatalog)
MMLTK_REFLECT_FIELDS(ModelClassSlot)
MMLTK_REFLECT_FIELDS(ClassLayoutProvenance)
MMLTK_REFLECT_FIELDS(ModelClassLayout)

/// Recursively projects only frozen destination fields, converting task to the segmentation flag
/// and rejecting unsupported tasks or enum values.
template <class Destination, class Source>
[[nodiscard]] Destination project(const Source& source) {
  if constexpr (std::same_as<Destination, Source>) {
    return source;
  } else if constexpr (std::same_as<Destination, bool> && std::same_as<Source, ModelTask>) {
    switch (source) {
      case ModelTask::Detection:
        return false;
      case ModelTask::Segmentation:
        return true;
      default:
        throw std::invalid_argument(
            "baseline session identity cannot represent the requested model/schema");
    }
  } else if constexpr (std::is_enum_v<Destination> && std::is_enum_v<Source>) {
    static_assert(
        std::same_as<std::underlying_type_t<Destination>, std::underlying_type_t<Source>>);
    constexpr const auto& targets = materialized_enum_entries(std::type_identity<Destination>{});
    template for (constexpr auto target : targets) {
      constexpr auto corresponding = [=] consteval {
        for (const auto candidate : mmltk::frameworks::reflection::enum_entries<Source>())
          if (candidate.name == target.name)
            return candidate.value;
        throw "historical identity enumerator requires an explicit semantic conversion";
      }();
      if (source == corresponding)
        return target.value;
    }
    throw std::invalid_argument("baseline session identity cannot represent the requested enum");
  } else if constexpr (requires(Destination value) { value.reserve(0U); }) {
    static_assert(std::same_as<Destination, std::vector<typename Destination::value_type>>);
    static_assert(std::same_as<Source, std::vector<typename Source::value_type>>);
    Destination result;
    result.reserve(source.size());
    for (const auto& value : source)
      result.push_back(project<typename Destination::value_type>(value));
    return result;
  } else {
    static_assert(std::is_aggregate_v<Destination> && std::is_aggregate_v<Source>,
                  "historical identity scalar types must match exactly");
    Destination result;
    template for (constexpr auto target :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^Destination, std::meta::access_context::current()))) {
      constexpr auto current = [=] consteval {
        constexpr auto name = std::same_as<Destination, Configuration> &&
                                      std::meta::identifier_of(target) == "segmentation"
                                  ? "task"
                                  : std::meta::identifier_of(target);
        for (const auto candidate :
             std::meta::nonstatic_data_members_of(^^Source, std::meta::access_context::current()))
          if (std::meta::identifier_of(candidate) == name)
            return candidate;
        throw "historical identity member requires an explicit semantic conversion";
      }();
      result.[:target:] = project<typename[:std::meta::type_of(target):]>(source.[:current:]);
    }
    return result;
  }
}
}  // namespace mmltk::backend::models::rfdetr::detail::training_identity_v1
