#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <array>
#include "src/controller/contracts/validation_display.h"
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "src/backend/models/rfdetr/contract/evaluation_metrics.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/compute.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/controller/presentation/visual_document.h"
namespace mmltk::controller {
struct ValidationSampleIdentity final {
 std::uint64_t generation = 0U;
 std::uint32_t dataset_index = 0U;
 auto operator<=>(const ValidationSampleIdentity&) const = default;
};
struct ValidationLabel final {
 contracts::AnnotationBox box{};
 contracts::AnnotationColor color{};
 std::array<std::uint8_t, 3> rgb{};
 std::uint32_t category = 0U;
 bool ground_truth = false;
 float confidence = 0.0F;
 MMLTK_MAX_BYTES(256U) std::string name {};
 VisualSkeleton skeleton{};
};
struct ValidationSampleMetadata final {
 ValidationSampleIdentity identity{};
 bool available = false;
 VisualRegion crop{};
 VisualExtent pixel_extent{};
 VisualExtent source_extent{};
 VisualRegion content{};
 MMLTK_MAX_ITEMS(2U * contracts::kAnnotationObjectCapacity) std::vector<ValidationLabel> labels;
};
struct ValidationOverlaySelection final {
 std::uint64_t revision = 0U;
 ValidationOverlays value{};
 bool operator==(const ValidationOverlaySelection&) const = default;
};
struct ValidationImageMetadata {
 contracts::ValidationDisplaySettings display{};
 VisualFrame frame{};
 ValidationOverlays overlays{};
 std::uint64_t content_identity = 0U;
 bool detail = false;
 std::optional<ValidationSampleIdentity> selected;
 VisualDocumentFacts document{};
 std::array<ValidationSampleMetadata, mmltk::backend::models::rfdetr::kValidationSampleCapacity> samples{};
};
namespace control {
struct ValidationSnapshot {
 std::uint64_t sample_selection_revision = 0U;
 std::uint64_t content_identity = 0U;
 bool detail = false;
 std::optional<ValidationSampleIdentity> selected;
 std::array<ValidationSampleIdentity, mmltk::backend::models::rfdetr::kValidationSampleCapacity> sample_identities{};
 std::array<bool, mmltk::backend::models::rfdetr::kValidationSampleCapacity> sample_available{};
 contracts::ComputeUiState operation{};
 mmltk::backend::models::rfdetr::ExecutionFacts execution{};
 std::optional<mmltk::backend::models::rfdetr::EvalSummary> metrics;
 std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment;
 std::uint32_t detail_rows = 0U;
 ValidationOverlays overlays{};
 ValidationOverlaySelection overlay_selection{};
};
MMLTK_REFLECT_FIELDS(ValidationSnapshot)
}  // namespace control
struct ValidationSnapshot final : control::ValidationSnapshot {
 using control_type = control::ValidationSnapshot;
 VisualFrame frame{};
 VisualDocumentFacts document{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] ValidationChanged final {
 control::ValidationSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Transient}]] ValidationProgress final {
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
