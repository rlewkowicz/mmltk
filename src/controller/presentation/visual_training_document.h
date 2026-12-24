#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/imaging/resample/image_resize.h"
#include "src/backend/media/live/live_candidate_facts.h"
#include "src/backend/media/live/live_capture_geometry.h"
#include "src/backend/media/live/live_collection_state.h"
#include "src/backend/media/live/live_detection_policy.h"
#include "src/backend/media/live/live_frame_id.h"
#include "src/backend/media/live/live_sample_settings.h"
#include "src/common/io/file_digest.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/presentation/visual_document.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::controller {
// Detached meaning for a reviewed frame. The importer releases the source read
// once its scene and independently owned pixel baseline have been installed.
struct VisualTrainingSource final {
 VisualDocumentFacts document{};
 backend::media::live::LiveFrameId frame{};
 std::uint64_t model{}, hold{}, policy_revision{}, settings_version{}, edit_revision{};
 backend::media::live::LiveSpatialBinding capture{};
 std::optional<backend::media::live::LiveSampleIdentity> original{};
 MMLTK_MAX_PATH_BYTES std::string artifact{}, destination{}, bin{};
 backend::media::live::LiveSaveSize size{};
 VisualExtent target{};
 backend::imaging::resample::ImageResizeMode resize{};
 MMLTK_MAX_BYTES(512) std::string save_error {};
 backend::data::catalog::ClassReferenceDomain class_domain{};
};
MMLTK_REFLECT_FIELDS(VisualTrainingSource)
struct VisualTrainingMatchedSource final {
 common::io::FileSnapshot identity;
 std::optional<VisualExtent> extent{};
 std::optional<backend::imaging::resample::ImageResizeMode> resize{};
 [[nodiscard]] bool matches(VisualExtent actual_extent, backend::imaging::resample::ImageResizeMode actual_resize) const noexcept {
  return (!extent || *extent == actual_extent) && (!resize || *resize == actual_resize);
 }
};
struct VisualTrainingMeaning final {
 VisualTrainingSource source;
 std::vector<backend::media::live::LiveTrainingCandidateFacts> candidates;
 backend::media::live::LiveDetectionPolicy policy;
 float inherited_confidence{};
 std::optional<common::io::Sha256Digest> artifact_digest, descriptor_digest, companion_digest;
 std::optional<VisualTrainingMatchedSource> matched_source;
};
struct VisualTrainingDocument final {
 contracts::AnnotationSceneContent scene;
 std::vector<backend::media::live::LiveCandidateOrigin> origins;
 VisualTrainingMeaning meaning;
};
// The closure owns the selected inference independently of later Hold or Resume.
struct VisualTrainingDocumentRead final {
 VisualDocumentRead exact{};
 std::function<VisualTrainingDocument(std::uint64_t hold)> materialize{};
};
using HeldVisualTrainingBorrower = std::function<VisualTrainingDocumentRead(const VisualFrame&)>;
}  // namespace mmltk::controller
