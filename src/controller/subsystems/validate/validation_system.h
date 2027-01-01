#pragma once
#include <cstdint>
#include <functional>
#include "controller/subsystems/system/compute_runtime.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <memory>
#include <optional>
#include <variant>
#include "controller/contracts/application_boundary.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "validation_types.h"
#include "backend/imaging/raster/rendered_image_writer.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/visual/visual_source_projection.h"
#include "mmltk/frameworks/reflection/member_path.h"

namespace mmltk::controller {
class SettingsSystem;
class DatasetSystem;
class ModelSystem;
class ValidationRuntime;
/// Creates a validation backend for the chosen compute placement.
using ValidationRuntimeFactory =
    std::function<std::unique_ptr<ValidationRuntime>(DirectComputeConfiguration)>;

/// Controls validation, metric queries and interactive inspection of sampled results.
class ValidationSystem final : public VisualWorkspaceProducer<ValidationSystem> {
public:
  /// Combines critical validation changes and transient compute progress.
  using event_type = std::variant<ValidationChanged, ValidationProgress>;
  /// Projects validation images using the committed frame revision as source identity.
  using visual_source =
      VisualSourceProjection<ValidationSnapshot, PresentationSourceKind::Validation,
                             mmltk::frameworks::reflection::member_path<&ValidationSnapshot::frame>,
                             mmltk::frameworks::reflection::member_path<&ValidationSnapshot::frame,
                                                                        &VisualFrame::revision>,
                             ValidationImageMetadata>;
  /// Borrows workflow owners and configures runtime placement, optional preview and sample
  /// encoding.
  ValidationSystem(SettingsSystem&, DatasetSystem&, ModelSystem&, ValidationRuntimeFactory,
                   SystemEventSink<event_type> = {},
                   DirectComputeResolver = resolve_compute_configuration, VisualDeviceSettings = {},
                   mmltk::backend::imaging::raster::RenderedImageWriter::PngEncoder = {},
                   std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> = {});
  /// Drains outstanding validation and sample work through the private owner.
  ~ValidationSystem();
  /// Requires idle, safe execution and confidence in [0, 1]. Schedules validation with the
  /// requested sample rendering options and returns the current snapshot.
  /// @return The current validation state. Use SelectSample to inspect a retained result.
  MMLTK_INTENT [[nodiscard]] ValidationSnapshot Start(contracts::ValidateWorkflowIntent);
  /// Requests a cooperative stop while preserving already reported results.
  MMLTK_INTENT [[nodiscard]] ValidationSnapshot Stop() noexcept;
  /// Schedules detail for a captured identity in the displayed population, rejecting stale or
  /// unavailable samples.
  MMLTK_INTENT [[nodiscard]] ValidationSnapshot SelectSample(ValidationSampleIdentity);
  /// Requests the eligible grid without waiting for rendering. Repeated close requests are ignored
  /// until ordinary draw retries are exhausted.
  MMLTK_INTENT [[nodiscard]] ValidationSnapshot CloseDetail();
  /// Changes preview layers and schedules composition when needed.
  MMLTK_INTENT [[nodiscard]] ValidationSnapshot SetOverlays(ValidationOverlays);
  /// Requests one to four metric rows from the current evaluation. An offset at the end yields an
  /// empty page. Larger offsets and stale generations throw.
  MMLTK_INTENT [[nodiscard]] mmltk::backend::models::rfdetr::EvaluationDetailPage Details(
      mmltk::backend::models::rfdetr::EvaluationDetailQuery) const;
  /// Accepts pointer interaction for the validation workspace under the controller lock.
  MMLTK_INTERACTION() void Input(WorkspaceMouse);
  /// Sets the peer epoch used for validation input admission.
  void SetInputPeer(std::uint64_t);
  /// Refreshes display settings and reports application errors without throwing to the caller.
  void DisplaySettingsChanged() noexcept;
  /// Stops computation before retiring sample rendering resources.
  void Shutdown() noexcept;
  // CLEANUP-IGNORE: Validation's sealed read API uses shared rendering without sharing another system's state.
  /// Returns operation, metric and sample selection facts together.
  MMLTK_SNAPSHOT(64U * 1024U) [[nodiscard]] ValidationSnapshot snapshot() const;
  /// Returns validation image details only for a currently matching frame.
  [[nodiscard]] std::optional<ValidationImageMetadata> ImageSnapshot(const VisualFrame&) const;
  /// Captures the visible validation source and its frame revision.
  [[nodiscard]] VisualSourceObservation ObserveSource() const;
  /// Borrows the currently published validation pixels when still available.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
  /// Borrows matching ground-truth document and pixels only for a displayed detail. Metadata
  /// projection failure throws.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;

private:
  friend class VisualWorkspaceProducer<ValidationSystem>;
  /// Returns the validation sample worker responsible for workspace handoff.
  [[nodiscard]] detail::VisualRuntimeOwner& WorkspaceOwner() const noexcept;
  class Impl;
  /// Keeps runtime, evaluation and sample state private to this controller.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller
