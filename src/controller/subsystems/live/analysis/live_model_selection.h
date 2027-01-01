#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include <cstdint>
#include "backend/media/live/live_dispatch.h"
#include <optional>
#include "backend/models/rfdetr/contract/model_topology.h"
#include "controller/contracts/model/model_selection.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller {
/// Brings the workspace model selector into Live preparation and reporting.
using contracts::LiveModelSelection;

/// Describes the selected model and outputs available after Live admission.
struct LiveReadyModel final {
  /// Records the selection that produced these capabilities.
  LiveModelSelection model{};
  /// Identifies the inference task used to interpret detection outputs.
  backend::models::rfdetr::ModelTask task{};
  /// Associates readiness with the model installation that produced it.
  std::uint64_t generation{};
  /// Indicates whether instance masks are available to Live consumers.
  bool has_masks{};
  /// Enables joint projection for models that supply keypoints.
  bool has_keypoints{};
  /// Reports deployment artifact details when available for the active model.
  std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment;
  /// Identifies the runtime dispatch chosen for this slot when known.
  std::optional<backend::media::live::LiveDispatch> dispatch{};
};
MMLTK_REFLECT_FIELDS(LiveReadyModel)
}  // namespace mmltk::controller
