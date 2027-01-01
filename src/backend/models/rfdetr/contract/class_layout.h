#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "deployment.h"
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include "backend/data/catalog/class_catalog.h"
#include "output_roles.h"
#include "model_topology.h"
#include "mmltk/frameworks/reflection/materializer.h"

namespace mmltk::backend::models::rfdetr {
/// Schema revision accepted for RF-DETR classifier layouts.
inline constexpr std::uint32_t kClassLayoutVersion = 1U;
/// Maximum classifier width of 4,096 output slots.
inline constexpr std::size_t kMaximumClassOutputSlots = 4096U;
/// One MiB limit for serialized class layout data.
inline constexpr std::size_t kClassLayoutByteBudget = 1024U * 1024U;

/// Append .classes.json to the complete artifact path, preserving its extension.
[[nodiscard]] inline std::filesystem::path class_companion_path(
    const std::filesystem::path& artifact) {
  auto companion = artifact;
  companion += ".classes.json";
  return companion;
}
/// Distinguishes semantic classifier outputs from reserved or unknown positions.
enum class ClassSlotRole : std::uint8_t {
  /// Map the logit to a named foreground category.
  Foreground,
  /// Reserve this logit for the absence of an object.
  Background,
  /// Exclude this position from prediction and class mapping.
  Unused,
  /// Retain the raw output position until its meaning is known.
  Unresolved
};
/// Specifies how classifier logits become category probabilities.
enum class ClassScoreEncoding : std::uint8_t {
  /// Apply an independent sigmoid to each class score.
  SigmoidLogits,
  /// Normalize class scores together with softmax.
  SoftmaxLogits
};
/// Describes the target used for an unmatched query.
enum class NoObjectEncoding : std::uint8_t {
  /// Represent absence with every foreground target cleared.
  AllNegative,
  /// Assign unmatched queries to a dedicated background slot.
  ExplicitBackground,
  /// No reliable absence convention has been established.
  Unspecified
};
/// Records the evidence used to interpret classifier slots.
enum class ClassLayoutOrigin : std::uint8_t {
  /// No authoritative output mapping has been found.
  Unresolved,
  /// Layout established by the native training pipeline.
  NativeTraining,
  /// Layout read from metadata inside the model.
  Embedded,
  /// Companion metadata verified against the artifact digest.
  DigestDescriptor,
  /// Layout supplied by an identified, verified model asset.
  VerifiedAsset
};
MMLTK_REFLECT_ENUM(ClassSlotRole)
MMLTK_REFLECT_ENUM(ClassScoreEncoding)
MMLTK_REFLECT_ENUM(NoObjectEncoding)
MMLTK_REFLECT_ENUM(ClassLayoutOrigin)

/// Describes the meaning of one zero-based classifier output position.
struct ModelClassSlot final {
  /// Interpretation used when selecting output candidates.
  ClassSlotRole role = ClassSlotRole::Unresolved;
  /// Zero-based catalog position for a foreground slot.
  std::optional<std::uint32_t> foreground_index;

  /// Permit foreground and unresolved logits to participate in selection.
  [[nodiscard]] constexpr bool eligible() const noexcept {
    return role == ClassSlotRole::Foreground || role == ClassSlotRole::Unresolved;
  }

  /// Order slots by role and then optional foreground index.
  auto operator<=>(const ModelClassSlot&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassSlot)

/// Identifies where class semantics came from and which artifact they describe.
struct ClassLayoutProvenance final {
  /// Evidence category behind this mapping.
  ClassLayoutOrigin origin = ClassLayoutOrigin::Unresolved;
  /// Producer identifier limited to 1,024 bytes.
  MMLTK_MAX_BYTES(1024U) std::string producer;
  /// Artifact digest text limited to 64 bytes.
  MMLTK_MAX_BYTES(64U) std::string artifact_sha256;
  /// Compare origin, producer and artifact digest in declaration order.
  auto operator<=>(const ClassLayoutProvenance&) const = default;
};
MMLTK_REFLECT_FIELDS(ClassLayoutProvenance)

/// Maps physical classifier positions to semantic classes and training targets.
struct ModelClassLayout final {
  /// Wire revision governing the interpretation of the layout.
  std::uint32_t version = kClassLayoutVersion;
  /// Authoritative foreground catalog in semantic index order.
  mmltk::backend::data::catalog::OrderedClassCatalog foreground;
  /// Producer names retained as evidence separately from verified slot assignments.
  mmltk::backend::data::catalog::OrderedClassCatalog class_name_evidence;
  /// One entry per physical classifier output, including reserved positions.
  MMLTK_MAX_ITEMS(kMaximumClassOutputSlots) std::vector<ModelClassSlot> slots;
  /// Activation used to interpret scores across output slots.
  ClassScoreEncoding scores = ClassScoreEncoding::SigmoidLogits;
  /// Unmatched-query convention for this classifier.
  NoObjectEncoding no_object = NoObjectEncoding::Unspecified;
  /// Evidence supporting the slot assignments.
  ClassLayoutProvenance provenance;
  /// Whether supported producer metadata establishes foreground supervision order independently of
  /// the physical classifier map.
  bool supervision_in_foreground_order = false;
  /// Compare complete mappings, scoring conventions and their evidence.
  auto operator<=>(const ModelClassLayout&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassLayout)

/// Summarizes classifier meaning for consumers that do not need individual slots.
struct ModelClassLayoutSummary final {
  /// Coordinate system used by class references, initially raw output positions.
  mmltk::backend::data::catalog::ClassReferenceDomain domain =
      mmltk::backend::data::catalog::ClassReferenceDomain::RawOutputSlot;
  /// Number of entries in the resolved foreground catalog.
  std::uint32_t foreground_count = 0;
  /// Physical classifier width including background and unused outputs.
  std::uint32_t output_count = 0;
  /// Count of slots dedicated to no-object scores.
  std::uint32_t background_count = 0;
  /// Count of reserved positions excluded from selection.
  std::uint32_t unused_count = 0;
  /// Reported activation convention for this classifier.
  ClassScoreEncoding scores = ClassScoreEncoding::SigmoidLogits;
  /// Reported representation of the no-object target.
  NoObjectEncoding no_object = NoObjectEncoding::Unspecified;
  /// Source and artifact identity accompanying the reported counts.
  ClassLayoutProvenance provenance;
  /// Compare reference domains, counts, conventions and provenance.
  auto operator<=>(const ModelClassLayoutSummary&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassLayoutSummary)

/// Describes the task and keypoint topology carried by model outputs. Only recognized older named
/// detection and segmentation outputs can omit this metadata.
struct RfdetrOutputContract final {
  /// Schema revision for the task-specific output metadata.
  std::uint32_t version = 1U;
  /// Prediction task determining which auxiliary outputs are expected.
  ModelTask task = ModelTask::Detection;
  /// Number of keypoints expected for each class in layout order.
  MMLTK_MAX_ITEMS(kMaximumClassOutputSlots) std::vector<std::uint16_t> keypoints_per_class;
  /// Compare output revision, task and class-specific keypoint widths.
  auto operator<=>(const RfdetrOutputContract&) const = default;
};
MMLTK_REFLECT_FIELDS(RfdetrOutputContract)

/// Associates class metadata and optional deployment facts with exact artifact bytes.
struct ModelClassDescriptor final {
  /// Descriptor revision required by the included facts.
  std::uint32_t version = 1U;
  /// SHA-256 text used to bind the companion to its artifact.
  MMLTK_MAX_BYTES(64U) std::string artifact_sha256;
  /// Classifier mapping recorded for the referenced model.
  ModelClassLayout layout;
  /// Explicit tensor name assignments for graph outputs.
  MMLTK_MAX_ITEMS(kMaximumNamedOutputRoles) std::vector<RfdetrNamedOutputRole> output_roles {};
  /// Task and keypoint declarations when provided by the producer.
  std::optional<RfdetrOutputContract> output_contract{};
  /// Build provenance that requires descriptor version two.
  std::optional<DeploymentArtifactFact> deployment{};

  /// Use revision two with deployment facts and one otherwise.
  [[nodiscard]] constexpr std::uint32_t required_version() const noexcept {
    return deployment ? 2U : 1U;
  }

  /// Compare all artifact metadata including optional output declarations.
  bool operator==(const ModelClassDescriptor&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassDescriptor)

/// Adopt the first supplied fact and throw invalid_argument on conflicting evidence. Layouts and
/// named roles have separate reconciliation rules.
template <class Fact>
void admit_artifact_fact(std::optional<Fact>& selected, const std::optional<Fact>& supplied,
                         const char* disagreement) {
  if (!supplied)
    return;
  if (!selected)
    selected = supplied;
  else if (*selected != *supplied)
    throw std::invalid_argument(disagreement);
}
}  // namespace mmltk::backend::models::rfdetr
