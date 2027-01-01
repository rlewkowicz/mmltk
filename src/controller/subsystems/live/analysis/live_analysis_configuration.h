#pragma once
#include <array>
#include <functional>
#include <memory>
#include <stop_token>
#include "backend/media/live/live_capture_geometry.h"
#include "backend/ml/runtime/backend_factory.h"
#include "controller/subsystems/system/admitted_model_artifact.h"
#include "live_model_selection.h"

namespace mmltk::controller {
/// Pairs one Live model selection with its deferred admission operation.
struct LiveSlotConfiguration final {
  /// Identifies the model requested for this analysis slot.
  LiveModelSelection model;
  /// Prepares the selected artifact on a borrowed command stream with cooperative cancellation.
  std::function<AdmittedModelArtifact(backend::ml::runtime::BorrowedCommandStream, std::stop_token)>
      prepare;
};

/// Snapshots the model slots together for capture startup or replacement.
struct LiveAnalysisConfiguration final {
  /// Shares immutable preparations by slot index, leaving unused entries empty.
  std::array<std::shared_ptr<const LiveSlotConfiguration>, backend::media::live::kLiveModelSlots>
      slots{};
};
}  // namespace mmltk::controller
