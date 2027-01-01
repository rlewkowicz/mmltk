#pragma once
#include "backend/models/rfdetr/core/model_fwd.h"
#include <filesystem>
#include <stop_token>
#include <memory>
#include <variant>
#include "backend/models/rfdetr/core/class_artifact.h"
#include "common/io/file_digest.h"
#include "backend/models/rfdetr/contract/training_metrics.h"

namespace mmltk::backend::models::rfdetr {
class DecodedNativeModelState;
class TrainingSessionAdmission;
struct ModelStateLoadSummary;
/// Applies decoded tensors with their class layout, checking topology first in strict mode and
/// returning the load summary.
ModelStateLoadSummary apply_checkpoint_to_module(NativeRfDetrModel& module,
                                                 const DecodedNativeModelState& checkpoint,
                                                 bool strict = true);
/// Decodes a checkpoint path and applies its state to the supplied model, enforcing topology by
/// default.
ModelStateLoadSummary apply_checkpoint_to_module(NativeRfDetrModel& module,
                                                 const std::filesystem::path& checkpoint_path,
                                                 bool strict = true);
/// Publishes a validated native weights archive excluding training supervision tensors, with
/// optional explicit descriptor handling.
void save_native_checkpoint(const std::filesystem::path& checkpoint_path,
                            const DecodedNativeModelState& checkpoint,
                            const std::filesystem::path& explicit_descriptor = {});
/// Decodes input weights with optional class layout evidence, publishes the complete native tensor
/// inventory and returns the decoded state.
DecodedNativeModelState normalize_checkpoint_to_native(
    const std::filesystem::path& input_path, const std::filesystem::path& output_path,
    const std::filesystem::path& class_layout_path = {});
/// Loads compatible model weights and reports transfers, requiring exact topology only when strict
/// loading is requested.
ModelStateLoadSummary load_model_weights(NativeRfDetrModel& model,
                                         const std::filesystem::path& weights_path,
                                         bool strict = false);

/// Retains immutable checkpoint facts and exact file or leased generation evidence after inspection
/// releases archives, tensors and plans.
class TrainingCheckpointAdmission final {
public:
  /// Pairs native checkpoint facts with required shared artifact and companion evidence.
  TrainingCheckpointAdmission(TrainingCheckpoint, std::shared_ptr<const ClassArtifactAdmission>);
  /// Retains an external container's file snapshot alongside its import capability.
  TrainingCheckpointAdmission(TrainingCheckpoint, mmltk::common::io::FileSnapshot);
  /// Keeps a session generation leased together with any separately selected transfer weights.
  TrainingCheckpointAdmission(TrainingCheckpoint, std::shared_ptr<const TrainingSessionAdmission>,
                              std::shared_ptr<const ClassArtifactAdmission> selected_artifact = {});

  /// Borrows inspected capabilities and provenance for the lifetime of this admission.
  [[nodiscard]] const TrainingCheckpoint& checkpoint() const noexcept { return checkpoint_; }

  /// Rechecks the retained file, session and selected artifact evidence, throwing on change or
  /// cancellation.
  void RequireUnchanged(std::stop_token stop = {}) const;

private:
  /// Inspected path, provenance and available transfer or resume operations.
  TrainingCheckpoint checkpoint_;
  /// Native artifact proof, external container snapshot or shared session lease supporting the
  /// inspection.
  std::variant<std::shared_ptr<const ClassArtifactAdmission>, mmltk::common::io::FileSnapshot,
               std::shared_ptr<const TrainingSessionAdmission>>
      evidence_;
  /// Additional evidence when transfer weights were selected separately from the resume session.
  std::shared_ptr<const ClassArtifactAdmission> selected_artifact_;
};

/// Inspects a file or session on CPU without constructing a model or initializing CUDA, preserving
/// transfer capability when an adjacent session cannot resume.
[[nodiscard]] TrainingCheckpointAdmission inspect_training_checkpoint(const std::filesystem::path&,
                                                                      std::stop_token stop = {});
/// Returns the published session path only for the recorded run and attempt. Resume requires fresh
/// inspection.
[[nodiscard]] std::filesystem::path published_training_session(const std::filesystem::path& output,
                                                               const TrainingRecord&);
}  // namespace mmltk::backend::models::rfdetr
