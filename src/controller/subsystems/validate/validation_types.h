#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <array>
#include "controller/contracts/workflow/validation_display.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "backend/models/rfdetr/contract/evaluation_metrics.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/compute.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/visual/visual_document.h"

namespace mmltk::controller {
/// Identifies one dataset example within a validation run.
struct ValidationSampleIdentity final {
  /// Disambiguates selections from different validation generations.
  std::uint64_t generation = 0U;
  /// Indexes the example in the evaluated dataset.
  std::uint32_t dataset_index = 0U;
  /// Orders samples by generation and then dataset index.
  auto operator<=>(const ValidationSampleIdentity&) const = default;
};

/// Describes one detection or reference annotation in sample pixel coordinates.
struct ValidationLabel final {
  /// Stores opposing corners of the annotation bounds.
  contracts::AnnotationBox box{};
  /// Identifies the category's annotation palette color.
  contracts::AnnotationColor color{};
  /// Provides the three display color bytes used by the rendered overlay.
  std::array<std::uint8_t, 3> rgb{};
  /// Indexes the sample's validated class catalog.
  std::uint32_t category = 0U;
  /// Distinguishes reference annotations from model detections.
  bool ground_truth = false;
  /// Records the score used for prediction visibility filtering.
  float confidence = 0.0F;
  /// Stores the category name within 256 bytes.
  MMLTK_MAX_BYTES(256U) std::string name {};
  /// Carries joint schema, locations and available uncertainty data.
  VisualSkeleton skeleton{};
};

/// Describes one available or pending validation grid entry.
struct ValidationSampleMetadata final {
  /// Associates the entry with its originating validation example.
  ValidationSampleIdentity identity{};
  /// Indicates that the source capture is ready for display.
  bool available = false;
  /// Locates this sample in output pixels, remaining empty for uncaptured or undisplayed entries.
  VisualRegion crop{};
  /// Gives the dimensions of captured model-space pixels.
  VisualExtent pixel_extent{};
  /// Gives original image dimensions before preprocessing.
  VisualExtent source_extent{};
  /// Bounds the resized image within the model input.
  VisualRegion content{};
  /// Stores up to 8,192 labels across predictions and reference objects.
  MMLTK_MAX_ITEMS(2U * contracts::kAnnotationObjectCapacity) std::vector<ValidationLabel> labels;
};

/// Versions requested overlays separately from the last rendered frame.
struct ValidationOverlaySelection final {
  /// Advances when the selected layer combination changes.
  std::uint64_t revision = 0U;
  /// Defines the desired prediction and ground-truth overlays.
  ValidationOverlays value{};
  /// Compares both the overlay choice and its revision.
  bool operator==(const ValidationOverlaySelection&) const = default;
};

/// Describes the visible layout, display options and validation samples for one frame.
struct ValidationImageMetadata {
  /// Arranges the validation grid in two columns.
  static constexpr std::uint32_t atlas_columns = 2U;
  static_assert(backend::models::rfdetr::kValidationSampleCapacity % atlas_columns == 0U);
  /// Determines row count from sample capacity and column count.
  static constexpr std::uint32_t atlas_rows =
      backend::models::rfdetr::kValidationSampleCapacity / atlas_columns;
  /// Horizontal component of each grid cell's four-to-three aspect ratio.
  static constexpr std::uint32_t cell_aspect_width = 4U;
  /// Vertical component of each grid cell's four-to-three aspect ratio.
  static constexpr std::uint32_t cell_aspect_height = 3U;
  static_assert(cell_aspect_width > 0U && cell_aspect_height > 0U && atlas_rows > 0U);
  /// Measures grid width in common cell aspect units.
  static constexpr std::uint32_t atlas_unit_width = atlas_columns * cell_aspect_width;
  /// Measures grid height in common cell aspect units.
  static constexpr std::uint32_t atlas_unit_height = atlas_rows * cell_aspect_height;
  /// Captures the display settings applied to these pixels.
  contracts::ValidationDisplaySettings display{};
  /// Identifies the completed grid or detail image.
  VisualFrame frame{};
  /// Records the layers used for this rendering.
  ValidationOverlays overlays{};
  /// Distinguishes logical sample content from a new overlay rendering.
  std::uint64_t content_identity = 0U;
  /// Indicates that the visible frame shows one selected example.
  bool detail = false;
  /// Identifies the detail sample when a selection is active.
  std::optional<ValidationSampleIdentity> selected;
  /// Summarizes the immutable visual document available in detail mode.
  VisualDocumentFacts document{};
  /// Holds per-position metadata for the bounded validation population.
  std::array<ValidationSampleMetadata, mmltk::backend::models::rfdetr::kValidationSampleCapacity>
      samples{};
};

namespace control {
/// Annotates control fields with the consistency group used when merging updates.
struct ValidationField final {
  /// Limits this annotation's effect to binding generation.
  static constexpr bool binding_generation_only = true;

  /// Identifies which validation facts must advance together.
  enum Group : std::uint8_t {
    /// Groups sample membership, selected content and rendered layers.
    Selection,
    /// Groups metrics, deployment and detail availability by evaluation.
    Evaluation,
    /// Allows control state to advance independently of grouped results.
    Independent
  };

  /// Assigns the annotated declaration to its merge group.
  Group group;
};

/// Reports validation status and sample selection without full image payloads.
struct ValidationSnapshot {
  /// Orders changes to displayed membership and detail selection.
  [[= ValidationField{ValidationField::Selection}]] std::uint64_t sample_selection_revision = 0U;
  /// Identifies the logical grid or detail content being displayed.
  [[= ValidationField{ValidationField::Selection}]] std::uint64_t content_identity = 0U;
  /// Reports whether the selected view is single-sample detail.
  [[= ValidationField{ValidationField::Selection}]] bool detail = false;
  /// Identifies the current detail selection when present.
  [[= ValidationField{ValidationField::Selection}]] std::optional<ValidationSampleIdentity>
      selected;
  /// Lists example identities by displayed grid position.
  [[= ValidationField{ValidationField::Selection}]] std::array<
      ValidationSampleIdentity, mmltk::backend::models::rfdetr::kValidationSampleCapacity>
      sample_identities{};
  /// Indicates which positions have captured pixels available for selection.
  [[= ValidationField{ValidationField::Selection}]] std::array<
      bool, mmltk::backend::models::rfdetr::kValidationSampleCapacity>
      sample_available{};
  /// Reports validation progress, output and terminal state.
  [[= ValidationField{ValidationField::Independent}]] contracts::ComputeUiState operation{};
  /// Describes actual validation execution parameters and generation.
  [[= ValidationField{
    ValidationField::Independent}]] mmltk::backend::models::rfdetr::ExecutionFacts execution{};
  /// Contains the evaluation summary when available for this operation.
  [[= ValidationField{
    ValidationField::Evaluation}]] std::optional<mmltk::backend::models::rfdetr::EvalSummary>
      metrics;
  /// Identifies the deployed model associated with the evaluation.
  [[= ValidationField{
    ValidationField::Evaluation}]] std::optional<backend::models::rfdetr::DeploymentArtifactFact>
      deployment;
  /// Counts metric detail rows available through paged queries.
  [[= ValidationField{ValidationField::Evaluation}]] std::uint32_t detail_rows = 0U;
  /// Reports layers actually applied to the visible frame.
  [[= ValidationField{ValidationField::Selection}]] ValidationOverlays overlays{};
  /// Preserves the requested overlay revision while rendering catches up.
  [[= ValidationField{
    ValidationField::Independent}]] ValidationOverlaySelection overlay_selection{};
};
MMLTK_REFLECT_FIELDS(ValidationSnapshot)

/// Returns a field's single valid merge annotation or empty for missing, duplicate or invalid
/// assignments.
template <class Declaration>
[[nodiscard]] consteval std::optional<ValidationField::Group> validation_field_group() {
  std::size_t count = 0;
  std::optional<ValidationField::Group> result;
  Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
    if constexpr (std::same_as<Annotation, ValidationField>) {
      ++count;
      if (annotation.group <= ValidationField::Independent)
        result = annotation.group;
    }
  });
  return count == 1U ? result : std::nullopt;
}

/// Visits each reflected control field with its checked compile-time merge group.
template <class Visitor>
constexpr void visit_validation_fields(Visitor&& visitor) {
  frameworks::reflection::visit_record_fields<ValidationSnapshot>(
      [&]<class Declaration>(const auto& fact) {
        constexpr auto group = validation_field_group<Declaration>();
        static_assert(group.has_value(),
                      "every Validation control field requires one valid merge group");
        visitor.template operator()<*group>(fact);
      });
}
}  // namespace control

/// Combines validation controls with the published frame and document identity.
struct ValidationSnapshot final : control::ValidationSnapshot {
  /// Selects the control-only record used for critical notifications.
  using control_type = control::ValidationSnapshot;
  /// Identifies the visual product associated with this observation.
  VisualFrame frame{};
  /// Provides document facts for the displayed validation detail.
  VisualDocumentFacts document{};
};

/// Announces a critical transition in validation controls or sample state.
struct MMLTK_EVENT(Critical) ValidationChanged final {
  /// Contains synchronized control facts without image label payloads.
  control::ValidationSnapshot snapshot{};
};

/// Publishes replaceable validation progress during computation.
struct MMLTK_EVENT(Transient) ValidationProgress final {
  /// Captures current validation operation status at the accepted update.
  contracts::ComputeUiState operation{};
};
MMLTK_REFLECT_FIELDS(ValidationSampleIdentity)
MMLTK_REFLECT_FIELDS(ValidationLabel)
MMLTK_REFLECT_FIELDS(ValidationSampleMetadata)
MMLTK_REFLECT_FIELDS(ValidationOverlaySelection)
MMLTK_REFLECT_FIELDS(ValidationImageMetadata)
MMLTK_REFLECT_FIELDS(ValidationSnapshot)
MMLTK_REFLECT_FIELDS(ValidationChanged)
MMLTK_REFLECT_FIELDS(ValidationProgress)
}  // namespace mmltk::controller
