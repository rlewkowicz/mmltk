#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/controller/contracts/workspace_input.h"
#include "src/controller/presentation/visual_source_projection.h"
#include <cstdint>
#include <functional>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/controller/presentation/visual_runtime.h"
#include "src/controller/presentation/visual_diagnostics.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_workspace.h"
#include "src/frameworks/gpu/runtime/system_image_model.h"
#include "src/frameworks/serialization/cbor_wire.h"
#include "src/controller/presentation/visual_document.h"
#include "src/backend/imaging/upscale/upscale_execution.h"
namespace mmltk::controller {
[[nodiscard]] VisualExtent checked_upscale_output_extent(VisualExtent);
[[nodiscard]] VisualExtent restored_upscale_input_extent(const VisualFrame&);
enum class UpscaleKernel : std::uint8_t {
 Default,
 ShiftLut,
 RealPlksr,
};
struct UpscaleRequest final {
 // Full source revision identifies semantic pixels. Document facts identify
 // the immutable borrowed meaning independently of reusable clean pixels.
 VisualFrame source{};
 UpscaleKernel kernel = UpscaleKernel::Default;
 VisualDocumentFacts document{};
 bool operator==(const UpscaleRequest&) const = default;
};
enum class UpscaleFailureKind : std::uint8_t { Failed, Unavailable, Physical };
using UpscalePurpose = mmltk::backend::imaging::upscale::ImageUpscalerPurpose;
class UpscaleAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
 ~UpscaleAlgorithm() override = default;
 void BindExecutionContext(const mmltk::frameworks::gpu::DeviceContext&, std::shared_ptr<mmltk::frameworks::gpu::ImageStream>) override;
 Release ReleaseResources() noexcept override;
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageReadView Prepare(mmltk::frameworks::gpu::ImagePlaneView, const VisualFrame&, VisualExtent);
 virtual void Resample(mmltk::frameworks::gpu::ImagePlaneView, mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;
 virtual void Warm() = 0;
 [[nodiscard]] virtual bool GraphReplay(UpscaleKernel) const { return false; }
 virtual void Run(UpscaleKernel, mmltk::frameworks::gpu::ImagePlaneView source, mmltk::frameworks::gpu::ImagePlaneView target, std::uintptr_t stream, const std::function<bool()>& current = {},
  UpscalePurpose purpose = UpscalePurpose::Normal) = 0;
 virtual void Semantics(mmltk::frameworks::gpu::ImagePlaneView, mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t) = 0;

private:
 std::unique_ptr<mmltk::frameworks::gpu::ImageBuffer> prepared_;
 std::shared_ptr<mmltk::frameworks::gpu::ImageStream> preparation_stream_;
 std::optional<VisualFrame> prepared_source_;
 VisualExtent prepared_extent_{};
};
struct UpscaleMethodSnapshot final {
 bool available = false;
 bool warm = false;
 bool failed = false;
 bool initialization_failed = false;
 bool graph_replay = false;
 std::optional<UpscaleRequest> completed{};
 std::optional<UpscaleRequest> failure{};
};
struct UpscaleImageMetadata final {
 UpscaleKernel kernel = UpscaleKernel::Default;
 static constexpr std::uint32_t output_scale = 4U;
 VisualFrame frame{};
 VisualFrame input{};
 VisualExtent prepared_extent{};
 VisualRegion prepared_content{};
 contracts::AnnotationSceneContent scene{};
};
namespace control {
struct UpscaleSnapshot {
 std::uint64_t revision = 0U;
 bool busy = false;
 bool ready = false;
 std::optional<UpscaleRequest> pending{};
 std::array<UpscaleMethodSnapshot, 3U> methods{};
 UpscaleKernel kernel = UpscaleKernel::Default;
};
MMLTK_REFLECT_FIELDS(UpscaleSnapshot)
}  // namespace control
struct UpscaleSnapshot final : control::UpscaleSnapshot {
 using control_type = control::UpscaleSnapshot;
 VisualFrame frame{};
 VisualFrame input{};
 VisualExtent prepared_extent{};
 VisualRegion prepared_content{};
 contracts::AnnotationSceneContent scene{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::LatestState}]] UpscaleChanged final {
 control::UpscaleSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] UpscaleFailed final {
 control::UpscaleSnapshot snapshot{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
 std::optional<UpscaleRequest> request{};
 // CLEANUP-IGNORE: Upscale failure kind and source registration are domain declarations, not another runtime implementation.
 UpscaleFailureKind kind = UpscaleFailureKind::Failed;
 // CLEANUP-IGNORE: Upscale registers its own direct input endpoint and canonical source projection.
};
class UpscaleSystem final {
public:
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void Input(WorkspaceMouse);
 void SetInputPeer(std::uint64_t);
 using visual_source = VisualSourceProjection<UpscaleSnapshot, PresentationSourceKind::Upscale, mmltk::frameworks::reflection::member_path<&UpscaleSnapshot::frame>,
  mmltk::frameworks::reflection::member_path<&UpscaleSnapshot::revision>, UpscaleImageMetadata>;
 using event_type = std::variant<UpscaleChanged, UpscaleFailed>;
 UpscaleSystem(VisualDeviceSettings, VisualRuntimeFactory, ExactVisualDocumentBorrower, SystemEventSink<event_type> = {}, VisualDiagnosticSink = {});
 ~UpscaleSystem();
 void Warm(VisualExtent) noexcept;
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] UpscaleSnapshot Start(UpscaleRequest);
 // CLEANUP-IGNORE: Upscale Stop is a distinct reflected endpoint with system-specific semantics.
 [[= contracts::reflection::direct::IntentEndpoint{}]] void Stop() noexcept;
 void Shutdown() noexcept;
 [[nodiscard]] bool stopped() const noexcept;
 // CLEANUP-IGNORE: The sealed Upscale facade publishes its own reflected snapshot and frame borrow.
 [[= contracts::reflection::Snapshot{contracts::kAnnotationUiStateByteBudget}]] [[nodiscard]] UpscaleSnapshot snapshot() const;
 [[nodiscard]] VisualSourceObservation ObserveSource() const;
 [[nodiscard]] std::optional<UpscaleImageMetadata> ImageSnapshot(const VisualFrame&) const;
 using ImageMetadataVisitor = std::function_ref<bool(const UpscaleImageMetadata&, const std::shared_ptr<const mmltk::frameworks::serialization::wire::Value>&)>;
 [[nodiscard]] bool VisitImageMetadata(const VisualSourceObservation&, ImageMetadataVisitor) const;
 // CLEANUP-IGNORE: Upscale owns this ordinary read API; a shared facade would couple independent domain systems.
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const;
 [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const;
 void RequestWorkspace(VisualWorkspaceRequest);
 [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
[[nodiscard]] VisualRuntimeFactory make_native_upscale_runtime_factory(VisualDeviceSettings, mmltk::backend::imaging::upscale::ImageUpscalerExecutionCheckpoint = {});
MMLTK_REFLECT_ENUM(UpscaleKernel)
MMLTK_REFLECT_ENUM(UpscaleFailureKind)
MMLTK_REFLECT_FIELDS(UpscaleRequest)
MMLTK_REFLECT_FIELDS(UpscaleMethodSnapshot)
MMLTK_REFLECT_FIELDS(UpscaleImageMetadata)
MMLTK_REFLECT_FIELDS(UpscaleSnapshot)
MMLTK_REFLECT_FIELDS(UpscaleChanged)
MMLTK_REFLECT_FIELDS(UpscaleFailed)
}  // namespace mmltk::controller
