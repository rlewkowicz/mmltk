#pragma once
#include "mmltk/frameworks/reflection/member_path.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "controller/presentation/visual/visual_source_projection.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/runtime/system_image_model.h"
#include "frameworks/serialization/cbor_wire.h"
#include "controller/presentation/visual/visual_document.h"
#include "backend/imaging/upscale/upscale_execution.h"
#include "backend/imaging/upscale/upscale_geometry.h"

namespace mmltk::controller {
/// Returns fourfold pixel dimensions and rejects invalid or overflowing input.
[[nodiscard]] VisualExtent checked_upscale_output_extent(VisualExtent);
/// Expands full-frame stretched input to enclose its original aspect ratio, leaving cropped
/// geometry unchanged. Invalid bounds or overflow throw.
[[nodiscard]] VisualExtent restored_upscale_input_extent(const VisualFrame&);
/// Chooses an upscaling method by dense wire position.
enum class UpscaleKernel : std::uint8_t {
  /// Selects the backend's basic image scaling mode.
  Default,
  /// Uses the ShiftLUT image upscaling model.
  ShiftLut,
  /// Uses the RealPLKSR super-resolution model.
  RealPlksr,
};
MMLTK_REFLECT_ENUM(UpscaleKernel)
static_assert(frameworks::reflection::enum_values_match_positions<UpscaleKernel>(),
              "Upscale kernels must be dense and zero-based in wire order");
/// Sizes per-method storage from the reflected kernel set.
inline constexpr std::size_t kUpscaleKernelCount =
    frameworks::reflection::enum_entries<UpscaleKernel>().size();

/// Checks that a kernel can index the supported method array.
[[nodiscard]] constexpr bool valid_upscale_kernel(UpscaleKernel kernel) noexcept {
  return static_cast<std::size_t>(kernel) < kUpscaleKernelCount;
}

/// Binds an upscaling method to exact source pixels and document facts.
struct UpscaleRequest final {
  /// Identifies the complete visual revision including semantic changes.
  VisualFrame source{};
  /// Selects the method, defaulting to basic scaling.
  UpscaleKernel kernel = UpscaleKernel::Default;
  /// Identifies immutable annotation content independently of reusable clean pixels.
  VisualDocumentFacts document{};
  /// Requires agreement on source, method and document identity.
  bool operator==(const UpscaleRequest&) const = default;
};
/// Distinguishes operation errors from unavailable input and unsafe physical execution.
enum class UpscaleFailureKind : std::uint8_t {
  /// Reports an ordinary upscaling operation failure.
  Failed,
  /// Indicates that required source or execution resources were unavailable.
  Unavailable,
  /// Marks a physical GPU failure requiring resource retirement handling.
  Physical
};
/// Distinguishes ordinary model execution from preparation work.
using UpscalePurpose = mmltk::backend::imaging::upscale::ImageUpscalerPurpose;

/// Defines stream-bound input preparation, upscaling and separate semantic processing.
class UpscaleAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
  /// Allows runtime-owned implementations to retire through the algorithm interface.
  ~UpscaleAlgorithm() override = default;
  /// Creates the prepared input buffer and retains the runtime stream.
  void BindExecutionContext(const mmltk::frameworks::gpu::DeviceContext&,
                            std::shared_ptr<mmltk::frameworks::gpu::ImageStream>) override;
  /// Drops prepared input and stream references after outstanding model reads settle.
  Release ReleaseResources() noexcept override;
  /// Returns empty for unchanged geometry. Otherwise borrows resampled pixels ordered on the
  /// runtime stream until publication settles model reads.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageReadView Prepare(
      mmltk::frameworks::gpu::ImagePlaneView, const VisualFrame&, VisualExtent);
  /// Prepares source pixels at the requested target dimensions on the supplied stream.
  virtual void Resample(mmltk::frameworks::gpu::ImagePlaneView,
                        mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;
  /// Initializes model resources before interactive execution.
  virtual void Warm() = 0;

  /// Reports graph replay availability for the requested kernel, defaulting to false.
  [[nodiscard]] virtual bool GraphReplay(UpscaleKernel) const { return false; }

  /// Submits a kernel on borrowed planes, consulting the optional callback to skip superseded work.
  virtual void Run(UpscaleKernel, mmltk::frameworks::gpu::ImagePlaneView source,
                   mmltk::frameworks::gpu::ImagePlaneView target, std::uintptr_t stream,
                   const std::function<bool()>& current = {},
                   UpscalePurpose purpose = UpscalePurpose::Normal) = 0;
  /// Projects semantic input into the output plane independently of clean image inference.
  virtual void Semantics(mmltk::frameworks::gpu::ImagePlaneView,
                         mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;

private:
  /// Retains the resampled clean plane across compatible requests.
  std::unique_ptr<mmltk::frameworks::gpu::ImageBuffer> prepared_;
  /// Orders prepared writes before subsequent runtime and model reads.
  std::shared_ptr<mmltk::frameworks::gpu::ImageStream> preparation_stream_;
  /// Records the clean source identity used to populate preparation storage.
  std::optional<VisualFrame> prepared_source_;
  /// Tracks the prepared pixel dimensions for cache reuse.
  VisualExtent prepared_extent_{};
};

/// Reports readiness and failures independently for one upscale method.
struct UpscaleMethodSnapshot final {
  /// Indicates a reusable completed product matching the desired source.
  bool available = false;
  /// Indicates a successful warm-up or completed output for this method.
  bool warm = false;
  /// Indicates a recorded failure for the currently requested source.
  bool failed = false;
  /// Identifies a failure during method initialization.
  bool initialization_failed = false;
  /// Reports whether execution can replay a captured graph.
  bool graph_replay = false;
  /// Names the request associated with the last completed result.
  std::optional<UpscaleRequest> completed{};
  /// Retains the specific request whose execution failed.
  std::optional<UpscaleRequest> failure{};
};

/// Describes how selected output pixels relate to the source and prepared input.
struct UpscaleImageMetadata final {
  /// Identifies the method that generated this image.
  UpscaleKernel kernel = UpscaleKernel::Default;
  /// Multiplies both prepared input dimensions by four.
  static constexpr std::uint32_t output_scale =
      mmltk::backend::imaging::upscale::kImageUpscalerOutputScale;
  /// Identifies the published upscaled pixels and their content region.
  VisualFrame frame{};
  /// Preserves the original source frame before aspect restoration.
  VisualFrame input{};
  /// Gives the actual model input dimensions in pixels.
  VisualExtent prepared_extent{};
  /// Bounds meaningful pixels within the prepared input.
  VisualRegion prepared_content{};
  /// Carries the annotation scene associated with the upscaled result.
  contracts::AnnotationSceneContent scene{};
};

namespace control {
/// Summarizes current upscale demand and per-method execution status.
struct UpscaleSnapshot {
  /// Orders observations of method, request and selection changes.
  std::uint64_t revision = 0U;
  /// Indicates an active request awaiting completion.
  bool busy = false;
  /// Signals that a selected output can be borrowed.
  bool ready = false;
  /// Identifies the request still being serviced.
  std::optional<UpscaleRequest> pending{};
  /// Indexes status by the dense reflected kernel order.
  std::array<UpscaleMethodSnapshot, kUpscaleKernelCount> methods{};
  /// Reports the method associated with the current selection.
  UpscaleKernel kernel = UpscaleKernel::Default;
};
MMLTK_REFLECT_FIELDS(UpscaleSnapshot)
}  // namespace control

/// Combines controller status with the selected result's visual geometry.
struct UpscaleSnapshot final : control::UpscaleSnapshot {
  /// Defines the control-only projection used for upscale events.
  using control_type = control::UpscaleSnapshot;
  /// Describes the selected output's pixel extent and revision.
  VisualFrame frame{};
  /// Names the input frame used by the selected method.
  VisualFrame input{};
  /// Records input size after optional aspect restoration.
  VisualExtent prepared_extent{};
  /// Locates the prepared source content in input pixels.
  VisualRegion prepared_content{};
  /// Supplies the selected document's annotation scene for presentation.
  contracts::AnnotationSceneContent scene{};
};

/// Publishes replaceable changes in upscale readiness and method status.
struct MMLTK_EVENT(LatestState) UpscaleChanged final {
  /// Carries current controls independently of image metadata.
  control::UpscaleSnapshot snapshot{};
};

/// Reports a critical method, availability or physical execution error.
struct MMLTK_EVENT(Critical) UpscaleFailed final {
  /// Captures controller state associated with the reported failure.
  control::UpscaleSnapshot snapshot{};
  /// Explains the failure within the visual diagnostic byte limit.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
  /// Identifies the affected request when failure is request-specific.
  std::optional<UpscaleRequest> request{};
  // CLEANUP-IGNORE: Upscale failure kind and source registration are domain declarations, not another runtime implementation.
  /// Classifies the failure for presentation and recovery.
  UpscaleFailureKind kind = UpscaleFailureKind::Failed;
  // CLEANUP-IGNORE: Upscale registers its own direct input endpoint and canonical source projection.
};

/// Schedules visual upscaling and retains matching source documents for each method.
class UpscaleSystem final : public VisualWorkspaceProducer<UpscaleSystem> {
public:
  /// Validates workspace mouse input against the current upscale peer.
  MMLTK_INTERACTION() void Input(WorkspaceMouse);
  /// Updates the epoch used to admit presentation interactions.
  void SetInputPeer(std::uint64_t);
  /// Projects selected output and source metadata under the upscale observation revision.
  using visual_source =
      VisualSourceProjection<UpscaleSnapshot, PresentationSourceKind::Upscale,
                             mmltk::frameworks::reflection::member_path<&UpscaleSnapshot::frame>,
                             mmltk::frameworks::reflection::member_path<&UpscaleSnapshot::revision>,
                             UpscaleImageMetadata>;
  /// Delivers the latest control state or a critical upscale failure.
  using event_type = std::variant<UpscaleChanged, UpscaleFailed>;
  /// Requires a visual runtime factory and an exact source document borrower.
  UpscaleSystem(VisualDeviceSettings, VisualRuntimeFactory, ExactVisualDocumentBorrower,
                SystemEventSink<event_type> = {}, VisualDiagnosticSink = {});
  /// Completes worker shutdown and cached resource retirement.
  ~UpscaleSystem();
  /// Queues background initialization, ignoring duplicate requests and sizes whose fourfold output
  /// exceeds device limits.
  void Warm(VisualExtent) noexcept;
  /// Reuses matching results or schedules the latest request. Rejects invalid source, document or
  /// kernel facts and out-of-bounds fourfold output.
  /// @return The current image state, including a reused result when the request matches.
  MMLTK_INTENT [[nodiscard]] UpscaleSnapshot Start(UpscaleRequest);
  // CLEANUP-IGNORE: Upscale Stop is a distinct reflected endpoint with system-specific semantics.
  /// Cancels pending work and withdraws display readiness while preserving completed method results
  /// for reuse.
  MMLTK_INTENT void Stop() noexcept;
  /// Drains visual execution and releases cached input and output references.
  void Shutdown() noexcept;
  // CLEANUP-IGNORE: The sealed Upscale facade publishes its own reflected snapshot and frame borrow.
  /// Returns synchronized method status and selected image facts.
  MMLTK_SNAPSHOT(contracts::kAnnotationUiStateByteBudget)
  [[nodiscard]] UpscaleSnapshot snapshot() const;
  /// Snapshots the selected upscale source for workspace handoff.
  [[nodiscard]] VisualSourceObservation ObserveSource() const;
  /// Returns selected upscaling metadata only for a matching frame.
  [[nodiscard]] std::optional<UpscaleImageMetadata> ImageSnapshot(const VisualFrame&) const;
  /// Consumes output geometry and the retained encoded source metadata.
  using ImageMetadataVisitor = std::function_ref<bool(
      const UpscaleImageMetadata&,
      const std::shared_ptr<const mmltk::frameworks::serialization::wire::Value>&)>;
  /// Calls the visitor outside the lock and returns its result, or false without visiting if the
  /// observation is invalid or stale.
  [[nodiscard]] bool VisitImageMetadata(const VisualSourceObservation&, ImageMetadataVisitor) const;
  /// Borrows ready output pixels or returns an empty read.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
  /// Borrows pixels and projected annotations for an exact cached frame across method selections,
  /// returning empty after eviction.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;

private:
  friend class VisualWorkspaceProducer<UpscaleSystem>;
  /// Exposes the visual worker responsible for workspace access and retirement.
  [[nodiscard]] detail::VisualRuntimeOwner& WorkspaceOwner() const noexcept;
  class Impl;
  /// Owns request coordination, method results and visual resources.
  std::unique_ptr<Impl> impl_;
};

/// Creates a visual runtime factory configured for native upscaling and optional execution
/// checkpoints.
[[nodiscard]] VisualRuntimeFactory make_native_upscale_runtime_factory(
    VisualDeviceSettings, mmltk::backend::imaging::upscale::ImageUpscalerExecutionCheckpoint = {});
MMLTK_REFLECT_ENUM(UpscaleFailureKind)
MMLTK_REFLECT_FIELDS(UpscaleRequest)
MMLTK_REFLECT_FIELDS(UpscaleMethodSnapshot)
MMLTK_REFLECT_FIELDS(UpscaleImageMetadata)
MMLTK_REFLECT_FIELDS(UpscaleSnapshot)
MMLTK_REFLECT_FIELDS(UpscaleChanged)
MMLTK_REFLECT_FIELDS(UpscaleFailed)
}  // namespace mmltk::controller
