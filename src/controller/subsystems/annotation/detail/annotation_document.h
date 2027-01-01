#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "backend/media/live/live_candidate_facts.h"
#include "controller/contracts/workspace/annotation.h"
#include "annotation_object_identity.h"

namespace mmltk::controller {
enum class AnnotationMaskApplication : std::uint8_t;
struct AnnotationEdit;
struct AnnotationPointer;
struct AnnotationRenderState;
}  // namespace mmltk::controller

/// Groups document reduction, persistence and mask processing for Annotation.
namespace mmltk::controller::subsystems::annotation {
/// Provides canonical editor and scene contracts to the document owner.
namespace domain = mmltk::controller::contracts;
/// Distinguishes successful reduction from invalid input and exhausted capacity.
enum class DocumentOutcome : std::uint8_t {
  /// Indicates an accepted operation including an unchanged result.
  Applied,
  /// Indicates an unavailable or invalid operation for the current document.
  Rejected,
  /// Signals that a bounded resource cannot accommodate the requested edit.
  Capacity
};

/// Reports document admission separately from any need to redraw.
struct DocumentResult final {
  /// Defaults to rejection until the reducer accepts the request.
  DocumentOutcome outcome = DocumentOutcome::Rejected;
  /// Explains the rejection or exhausted resource to the controller.
  std::string detail;
  /// Requests rendering when committed or preview geometry changed.
  bool render_changed = false;
};
/// Separates replacement failure from confirmed or uncertain publication durability.
enum class DocumentSaveEffect : std::uint8_t {
  /// Indicates that the prepared file never replaced the destination.
  NotApplied,
  /// Confirms completed replacement and successful parent directory synchronization.
  Committed,
  /// Indicates visible replacement whose directory durability could not be confirmed.
  Uncertain
};

/// Pairs validated scene content with its source attachment status.
struct LoadedAnnotationDocument final {
  /// Contains decoded geometry checked against the current source frame.
  contracts::AnnotationSceneContent scene;
  /// Flags explicit attachment of legacy geometry without proof of original pixel identity.
  bool legacy_source_attached = false;
};

/// Returns matching frame geometry or no document, consulting a legacy directory name only when the
/// exact file is absent.
[[nodiscard]] std::optional<LoadedAnnotationDocument> load_annotation_document(
    const contracts::AnnotationSceneContent& paired_source, std::string_view source);
/// Persists valid UI state with a nonzero generation and reports replacement durability.
[[nodiscard]] DocumentSaveEffect save_annotation_document(const contracts::AnnotationUiState&,
                                                          std::string_view, std::uint64_t) noexcept;

/// Owns one editable scene, interaction targets and bounded reversible history.
class AnnotationDocument final {
public:
  /// Creates an empty document owner ready to admit a scene.
  AnnotationDocument();
  /// Releases editor history and retained rendering storage.
  ~AnnotationDocument();
  /// Prevents accidental sharing of mutable journal and pointer state.
  AnnotationDocument(const AnnotationDocument&) = delete;
  /// Requires explicit installation to replace an existing document.
  AnnotationDocument& operator=(const AnnotationDocument&) = delete;
  /// Admits a scene with optional candidate origins and initializes stable object identities.
  [[nodiscard]] DocumentResult Open(
      contracts::AnnotationSceneContent,
      std::span<const backend::media::live::LiveCandidateOrigin> origins = {});
  /// Stages a replacement independently so refusal preserves the active document.
  [[nodiscard]] std::unique_ptr<AnnotationDocument> PrepareOpen(
      contracts::AnnotationSceneContent,
      std::span<const backend::media::live::LiveCandidateOrigin>) const;
  /// Installs a prepared document through a nonthrowing ownership exchange.
  void Install(AnnotationDocument&) noexcept;
  /// Borrows object identities aligned with scene order until document mutation.
  [[nodiscard]] std::span<const AnnotationObjectIdentity> identities() const;
  /// Journals a mask against the original idle selection and requires support for creation.
  [[nodiscard]] DocumentResult ApplyMask(AnnotationMaskApplication, std::uint64_t,
                                         std::vector<contracts::AnnotationMaskRun>);
  /// Reduces one gesture observation and reports any preview or scene change.
  [[nodiscard]] DocumentResult Pointer(const mmltk::controller::AnnotationPointer&);
  /// Resolves native geometry on press and preserves its target through later progress.
  [[nodiscard]] bool ResolveTarget(mmltk::controller::AnnotationPointer&) const noexcept;
  /// Cancels an outstanding pointer interaction and reports whether a preview disappeared.
  bool PeerClosed() noexcept;
  /// Applies a typed editor command and translates mask length errors into capacity results.
  [[nodiscard]] DocumentResult Edit(const mmltk::controller::AnnotationEdit&);
  /// Reports replacement as applied even if directory synchronization fails. Check the UI save
  /// status for uncertain durability.
  [[nodiscard]] DocumentResult Save(std::string_view);
  /// Borrows current editor and scene facts until the next mutation.
  [[nodiscard]] const contracts::AnnotationUiState& ui() const noexcept;
  /// Tests tool applicability to the selected or supplied object index.
  [[nodiscard]] bool ToolAvailable(contracts::AnnotationTool,
                                   std::optional<std::uint16_t>) const noexcept;
  /// Freezes a render description whose immutable scene can also back a reviewed save.
  void CaptureRender(AnnotationRenderState&);

private:
  class Impl;
  /// Holds the journal, current pointer and reusable render storage.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::subsystems::annotation
