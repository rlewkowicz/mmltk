#pragma once
#include "presentation/presentation_system.h"
#include "services/file_dialog/file_dialog_system.h"
#include "services/settings/settings_system.h"
#include "subsystems/annotation/annotation_system.h"
#include "subsystems/explore/explore_system.h"
#include "subsystems/live/live_system.h"
#include "subsystems/validate/validation_system.h"
#include "subsystems/export/export_system.h"
#include "subsystems/system/prediction/predict_system.h"
#include "subsystems/system/dataset_system.h"
#include "subsystems/system/model_system.h"
#include "subsystems/train/training_system.h"
#include "subsystems/upscale/upscale_system.h"

/// Coordinate native systems, their browser projections and application lifetime.
namespace mmltk::controller {
/// Borrow the live systems for dispatch, snapshot collection and event routing.
/// The shell owns each object. Each member name determines its stable system identity,
/// so a rename also changes the contract presented to a browser peer.
struct ApplicationSystems final {
  /// Admit settings edits and expose the installed preferences and setup state.
  SettingsSystem* settings = nullptr;
  /// Resolve file and directory requests within the active launch scope.
  FileDialogSystem* file_dialog = nullptr;
  /// Compile input datasets and inspect published artifacts.
  DatasetSystem* dataset = nullptr;
  /// Admit a model selection against the requested workflow and device.
  ModelSystem* model = nullptr;
  /// Manage local and remote runs, checkpoint inspection and retained history.
  TrainingSystem* training = nullptr;
  /// Evaluate predictions against annotations and retain samples for inspection.
  ValidationSystem* validation = nullptr;
  /// Prepare the selected deployment graph and publish the requested formats.
  ExportSystem* export_system = nullptr;
  /// Process image or video inputs and settle preview and output work.
  PredictSystem* predict = nullptr;
  /// Browse compiled splits and export a frozen filtered selection.
  ExploreSystem* explore = nullptr;
  /// Edit the active document and publish reviewed training samples.
  AnnotationSystem* annotation = nullptr;
  /// Derive an enlarged image while preserving its source association.
  UpscaleSystem* upscale = nullptr;
  /// Own capture, analysis, collection and held images for the current session.
  LiveSystem* live = nullptr;
  /// Route the foreground source and retain graphics access until readers finish.
  PresentationSystem* presentation = nullptr;
};
}  // namespace mmltk::controller
