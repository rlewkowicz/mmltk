#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "src/backend/media/live/live_candidate_facts.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/subsystems/annotation/detail/annotation_object_identity.h"
namespace mmltk::controller {
enum class AnnotationMaskApplication : std::uint8_t;
struct AnnotationEdit;
struct AnnotationPointer;
struct AnnotationRenderState;
}  // namespace mmltk::controller
namespace mmltk::controller::subsystems::annotation {
namespace domain = mmltk::controller::contracts;
enum class DocumentOutcome : std::uint8_t { Applied, Rejected, Capacity };
struct DocumentResult final {
 DocumentOutcome outcome = DocumentOutcome::Rejected;
 std::string detail;
 bool render_changed = false;
};
enum class DocumentSaveEffect : std::uint8_t { NotApplied, Committed, Uncertain };
struct LoadedAnnotationDocument final {
 contracts::AnnotationSceneContent scene;
 bool legacy_source_attached = false;
};
[[nodiscard]] std::optional<LoadedAnnotationDocument> load_annotation_document(const contracts::AnnotationSceneContent& paired_source, std::string_view source);
[[nodiscard]] DocumentSaveEffect save_annotation_document(const contracts::AnnotationUiState&, std::string_view, std::uint64_t) noexcept;
class AnnotationDocument final {
public:
 AnnotationDocument();
 ~AnnotationDocument();
 AnnotationDocument(const AnnotationDocument&) = delete;
 AnnotationDocument& operator=(const AnnotationDocument&) = delete;
 [[nodiscard]] DocumentResult Open(contracts::AnnotationSceneContent, std::span<const backend::media::live::LiveCandidateOrigin> origins = {});
 [[nodiscard]] std::unique_ptr<AnnotationDocument> PrepareOpen(contracts::AnnotationSceneContent, std::span<const backend::media::live::LiveCandidateOrigin>) const;
 void Install(AnnotationDocument&) noexcept;
 [[nodiscard]] std::span<const AnnotationObjectIdentity> identities() const;
 [[nodiscard]] DocumentResult ApplyMask(AnnotationMaskApplication, std::uint64_t, std::vector<contracts::AnnotationMaskRun>);
 [[nodiscard]] DocumentResult Pointer(const mmltk::controller::AnnotationPointer&);
 // Resolve a press from current native geometry; later progress retains the
 // document/history-owned target selected by that press.
 [[nodiscard]] bool ResolveTarget(mmltk::controller::AnnotationPointer&) const noexcept;
 bool PeerClosed() noexcept;
 [[nodiscard]] DocumentResult Edit(const mmltk::controller::AnnotationEdit&);
 [[nodiscard]] DocumentResult Save(std::string_view);
 [[nodiscard]] const contracts::AnnotationUiState& ui() const noexcept;
 [[nodiscard]] bool ToolAvailable(contracts::AnnotationTool, std::optional<std::uint16_t>) const noexcept;
 // A frozen reviewed revision may share the same immutable scene as a render.
 void CaptureRender(AnnotationRenderState&);

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::subsystems::annotation
