#pragma once
#include <cstdint>
#include <memory>
#include <functional>
#include <optional>
#include <span>
#include "controller/contracts/workflow/validation_display.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/subsystems/validate/validation_types.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "backend/models/rfdetr/inference/validate.h"
#include "controller/subsystems/system/prediction/detail/prediction_preview.h"
#include "frameworks/gpu/image/image_buffer.h"

namespace mmltk::controller {
class ValidationSystem;
}

namespace mmltk::controller::detail {
/// Owns validation sample storage, visual selection and rendering independently of model execution.
class ValidationSamples final {
public:
  /// Binds transfer overrides and notifications. A configured display must fit at least one atlas
  /// unit, eight by nine pixels.
  ValidationSamples(VisualDeviceSettings, std::function<void()> changed,
                    PredictionPreviewPool::TransferOperations = {});
  /// Retires the sample renderer and releases retained populations.
  ~ValidationSamples();
  /// Accepts up to six dataset indices for a new nonzero generation. Older and duplicate
  /// generations have no effect.
  void Begin(std::uint64_t generation, std::span<const std::uint32_t> indices);
  /// Consumes pixels only for a pending generation and restores the prior selection if capture
  /// fails.
  void Capture(std::uint64_t generation, mmltk::backend::models::rfdetr::ValidationSampleView);
  /// Shares an existing raw capture with preview, ignoring repeat deliveries to occupied slots. An
  /// unselected index fails the pending generation.
  void Adopt(std::uint64_t generation, const mmltk::backend::models::rfdetr::ValidationSampleView&,
             std::shared_ptr<const PredictionPreviewFrame>);
  /// Returns the shared receiver for output capture, throwing if visual placement is unavailable or
  /// GPU admission is closed.
  [[nodiscard]] mmltk::frameworks::gpu::DeviceContext CaptureContext();
  /// Commits useful samples on success or schedules rollback for the matching generation.
  void Settle(std::uint64_t generation, bool succeeded);
  /// Requests detail for a currently displayed and captured sample.
  void Select(ValidationSampleIdentity);
  /// Requests the grid view while preserving valid newer captures.
  void CloseDetail();
  /// Selects the semantic layers used for validation rendering.
  void SetOverlays(ValidationOverlays);
  /// Applies updated display settings and redraws affected samples.
  void SetDisplay(contracts::ValidationDisplaySettings);
  /// Returns sample selection, layer preferences and committed visual facts.
  [[nodiscard]] ValidationSnapshot snapshot() const;
  /// Reports the published frame and its physical revision.
  [[nodiscard]] VisualSourceObservation ObserveSource() const;
  /// Returns validation metadata for the requested frame only while it matches.
  [[nodiscard]] std::optional<ValidationImageMetadata> ImageSnapshot(const VisualFrame&) const;
  /// Pins the matching visual product or returns an empty read.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
  /// Returns empty outside the matching detail view. Borrows ground-truth annotations and pixels
  /// together, throwing if metadata cannot be projected.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;
  /// Stops visual work and retires the capture pool and output resources.
  void Shutdown() noexcept;

private:
  friend class mmltk::controller::ValidationSystem;
  /// Provides the runtime responsible for validation workspace ownership.
  [[nodiscard]] VisualRuntimeOwner& WorkspaceOwner() const noexcept;
  class Impl;
  /// Encapsulates generation tracking, rollback and visual worker state.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::detail
