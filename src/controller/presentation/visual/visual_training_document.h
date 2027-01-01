#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "backend/data/catalog/class_catalog.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/media/live/live_candidate_facts.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_collection_state.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/media/live/live_frame_id.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/media/live/live_sample_provenance.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include "common/io/file_digest.h"
#include "controller/contracts/workspace/annotation.h"
#include "visual_document.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller {
/// Retain detached review facts after the importer installs the scene and independent pixel
/// baseline and releases the source read.
struct VisualTrainingSource final {
  /// Snapshot resource and semantic identity selected for review.
  VisualDocumentFacts document{};
  /// Capture identity attached to the completed inference.
  backend::media::live::LiveFrameId frame{};
  /// Inference model generation producing the selected result.
  std::uint64_t model{};
  /// Selection token required to materialize this held frame.
  std::uint64_t hold{};
  /// Detection policy version active at selection.
  std::uint64_t policy_revision{};
  /// Live request settings version retained for review.
  std::uint64_t settings_version{};
  /// Edit version associated with the selected request.
  std::uint64_t edit_revision{};
  /// Spatial binding from captured pixels to sampled image geometry.
  backend::media::live::LiveSpatialBinding capture{};
  /// Previously saved sample identity when available.
  std::optional<backend::media::live::LiveSampleIdentity> original{};
  /// Analysis artifact path when supplied by the model catalog.
  MMLTK_MAX_PATH_BYTES std::string artifact{};
  /// Directory selected for reviewed training output.
  MMLTK_MAX_PATH_BYTES std::string destination{};
  /// Compiled dataset path supplying matched save geometry when applicable.
  MMLTK_MAX_PATH_BYTES std::string bin{};
  /// Policy selecting the saved image dimensions.
  backend::media::live::LiveSaveSize size{};
  /// Resolved output width and height in pixels.
  VisualExtent target{};
  /// Resize policy retained for subsequent saving.
  backend::imaging::resample::ImageResizeMode resize{};
  /// Reason saving is unavailable, bounded to 512 bytes.
  MMLTK_MAX_BYTES(512) std::string save_error {};
  /// Catalog numbering used to interpret selected candidate classes.
  backend::data::catalog::ClassReferenceDomain class_domain{};
  /// Zero-based learning crop index, absent when reviewing the full image.
  std::optional<std::uint16_t> crop{};
  /// Actual region of captured pixels used for the training sample.
  backend::imaging::VisualRegion sample_region{};
};
MMLTK_REFLECT_FIELDS(VisualTrainingSource)

/// Compiled image source and optional geometry constraints retained for save verification.
struct VisualTrainingMatchedSource final {
  /// File snapshot identifying the compiled geometry source.
  common::io::FileSnapshot identity;
  /// Expected pixel dimensions when dataset size matching is requested.
  std::optional<VisualExtent> extent{};
  /// Expected resampling policy when resize matching is requested.
  std::optional<backend::imaging::resample::ImageResizeMode> resize{};

  /// Compare only the supplied geometry constraints with actual values.
  [[nodiscard]] bool matches(
      VisualExtent actual_extent,
      backend::imaging::resample::ImageResizeMode actual_resize) const noexcept {
    return (!extent || *extent == actual_extent) && (!resize || *resize == actual_resize);
  }
};

/// Immutable inference facts needed to interpret and save a reviewed scene.
struct VisualTrainingMeaning final {
  /// Capture, review and destination facts frozen for this import.
  VisualTrainingSource source;
  /// Detection facts retained in projection order.
  std::vector<backend::media::live::LiveTrainingCandidateFacts> candidates;
  /// Detection rules applied to the selected request.
  backend::media::live::LiveDetectionPolicy policy;
  /// Confidence threshold inherited by the selected detection policy.
  float inherited_confidence{};
  /// Shared analysis artifact providing model and catalog provenance.
  std::shared_ptr<const backend::ml::runtime::AnalysisArtifact> artifact;
  /// Optional compiled geometry identity to recheck before saving.
  std::optional<VisualTrainingMatchedSource> matched_source;
  /// Shared capture provenance from the completed inference.
  std::shared_ptr<const backend::media::live::LiveSampleProvenance> provenance;
};

/// Editable annotation scene coupled to its original training evidence.
struct VisualTrainingDocument final {
  /// Imported geometry and catalog for review.
  contracts::AnnotationSceneContent scene;
  /// Candidate provenance corresponding to imported objects.
  std::vector<backend::media::live::LiveCandidateOrigin> origins;
  /// Detached source and policy facts retained across edits.
  VisualTrainingMeaning meaning;
};

/// Retains the selected inference independently of later hold or resume operations.
struct VisualTrainingDocumentRead final {
  /// Exact borrowed product and its source document.
  VisualDocumentRead exact{};
  /// When available, build the retained scene and reject a zero hold token or one differing from
  /// the original selection.
  std::function<VisualTrainingDocument(std::uint64_t hold)> materialize{};
};

/// Resolve an exact held frame into pixels and a deferred training-scene builder.
using HeldVisualTrainingBorrower = std::function<VisualTrainingDocumentRead(const VisualFrame&)>;
}  // namespace mmltk::controller
