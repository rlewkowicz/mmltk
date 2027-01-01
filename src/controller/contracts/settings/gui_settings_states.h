#pragma once
#include "frameworks/reflection/reflected_field_policy.h"
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "controller/contracts/workflow/view_state.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller::contracts {
/// Per-feature editable values grouped for persistence and projection.
struct WorkflowSettingsState {
  /// Training inputs, execution choices and learning configuration.
  [[= mmltk::controller::contracts::reflection::feature_scope(
      mmltk::controller::contracts::FeatureId::Train)]] TrainViewState train;
  /// Validation model, dataset override and evaluation settings.
  [[= mmltk::controller::contracts::reflection::feature_scope(
      mmltk::controller::contracts::FeatureId::Validate)]] ValidateViewState validate;
  /// Prediction source, model and inference settings.
  [[= mmltk::controller::contracts::reflection::feature_scope(
      mmltk::controller::contracts::FeatureId::Predict)]] PredictViewState predict;
  /// Capture, model slots and live detection policies.
  [[= reflection::feature_scope(FeatureId::Live)]] LiveViewState live;
  // CLEANUP-IGNORE: Each reflected workflow member carries its own canonical feature scope for generated settings
  // projection.
  /// Annotation source, editing preferences and output selection.
  [[= mmltk::controller::contracts::reflection::feature_scope(
      mmltk::controller::contracts::FeatureId::Annotate)]] AnnotateViewState annotate;
  /// Model conversion and deployment settings.
  [[= mmltk::controller::contracts::reflection::feature_scope(
      mmltk::controller::contracts::FeatureId::Export)]] ExportViewState export_state;
  /// Dataset browsing source and loading options.
  [[= mmltk::controller::contracts::reflection::feature_scope(
      mmltk::controller::contracts::FeatureId::Explore)]] ExploreViewState explore;
};

/// Canonical native settings exchanged as immutable snapshots and translated at the gui.json
/// boundary.
struct GuiSettingsState {
  /// Feature selected when the workspace opens, defaulting to training.
  [[= mmltk::frameworks::serialization::DefaultValue<
      mmltk::controller::contracts::FeatureId::Train>{}]] mmltk::controller::contracts::FeatureId
      current_view = mmltk::controller::contracts::FeatureId::Train;
  /// Application-wide display and interaction preferences.
  UiSettingsState ui;
  /// Editable settings retained for individual workflows.
  WorkflowSettingsState workflows;
  /// Compare all native values recursively, including nested collections and optional presence.
  [[nodiscard]] bool operator==(const GuiSettingsState&) const noexcept;
};
MMLTK_REFLECT_FIELDS(WorkflowSettingsState)
MMLTK_REFLECT_FIELDS(GuiSettingsState)
}  // namespace mmltk::controller::contracts
