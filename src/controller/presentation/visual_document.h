#pragma once
#include <functional>
#include "src/backend/data/mask_run.h"
#include "src/backend/media/live/live_detection_policy.h"
#include "src/backend/media/live/live_collection_state.h"
#include "src/backend/media/live/live_sample_settings.h"
#include "src/common/io/file_digest.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <cstddef>
#include <array>
#include <vector>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include "src/controller/contracts/annotation.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/serialization/reflected_cbor.h"
namespace mmltk::controller {
// A paired source occupies one existing 8 MiB output value. Derived products
// carry source and destination values in the existing two-value envelope.
inline constexpr std::size_t kVisualMetadataByteBudget = 8U * 1024U * 1024U;
template <class Metadata>
[[nodiscard]] bool visual_metadata_admitted(const Metadata& metadata, std::size_t budget = kVisualMetadataByteBudget) {
 namespace serial = mmltk::frameworks::serialization;
 return serial::measure_transport(metadata, {.max_bytes = budget, .max_items = kVisualMetadataByteBudget}).has_value();
}
struct VisualKeypoint final {
 contracts::AnnotationPoint point{};
 MMLTK_FINITE float confidence = 0;
 std::optional<mmltk::backend::data::catalog::KeypointVisibility> visibility{};
 std::optional<std::array<float, 3>> covariance{};
 void Sanitize() noexcept;
};
MMLTK_REFLECT_FIELDS(VisualKeypoint)
struct VisualSkeleton final {
 mmltk::backend::data::catalog::ClassKeypointSchema schema;
 MMLTK_MAX_ITEMS(contracts::kAnnotationJointCapacity) std::vector<VisualKeypoint> joints;
 [[nodiscard]] std::vector<mmltk::backend::data::catalog::KeypointAnnotation> Annotations() const;
};
MMLTK_REFLECT_FIELDS(VisualSkeleton)
struct VisualObjectLabel final {
 contracts::AnnotationBox box{};
 int class_reference = 0;
 mmltk::backend::data::catalog::ClassReferenceDomain class_domain = mmltk::backend::data::catalog::ClassReferenceDomain::Foreground;
 float confidence = 0.0F;
 contracts::AnnotationColor color{};
 MMLTK_MAX_BYTES(256U) std::string name {};
 VisualSkeleton skeleton{};
};
MMLTK_REFLECT_FIELDS(VisualObjectLabel)
struct VisualDocumentFacts final {
 contracts::WorkspaceResource resource{};
 std::uint64_t meaning_identity = 0U;
 [[nodiscard]] bool valid() const noexcept { return resource.valid() && meaning_identity != 0U; }
 bool operator==(const VisualDocumentFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(VisualDocumentFacts)
// Immutable annotation meaning accompanies a product borrow. Mask support is
// queried in normalized full-image coordinates; editable runs are made only
// by the importing document, never by gallery publication.
struct VisualDocument final {
 VisualDocument() = default;
 VisualDocument(const VisualDocument& other) : scene(other.scene), read_mask(other.read_mask), mask_bounds(other.mask_bounds) {}
 contracts::AnnotationSceneContent scene{};
 using MaskSampler = std::function<bool(float, float)>;
 using MaskScratch = std::unique_ptr<frameworks::gpu::PinnedHostBuffer>;
 std::function<MaskSampler(std::size_t, MaskScratch&)> read_mask;
 // Object-indexed normalized support bounds, checked on import.
 // Every present mask has an entry; empty masks use {0,0,0,0}.
 std::vector<std::array<float, 4>> mask_bounds{};
 void BindResource(contracts::WorkspaceResource);
 void SetCatalog(const mmltk::backend::data::catalog::ClassCatalog&);
 void AppendSourceObject(contracts::AnnotationObject object, std::array<float, 4> bounds, std::span<const mmltk::backend::data::catalog::KeypointAnnotation> joints = {});
 [[nodiscard]] VisualDocumentFacts facts() const { return {scene.document, meaning_identity_}; }

private:
 [[nodiscard]] static std::uint64_t NextIdentity();
 const std::uint64_t meaning_identity_ = NextIdentity();
};
// Detached meaning for a reviewed frame. The importer releases the source read
// once its scene and independently owned pixel baseline have been installed.
struct VisualTrainingSource final {
 VisualDocumentFacts document{};
 backend::media::live::LiveFrameId frame{};
 std::uint64_t model{},hold{}, policy_revision{}, settings_version{}, edit_revision{};
 backend::media::live::LiveSpatialBinding capture{};
 std::optional<backend::media::live::LiveSampleIdentity> original{};
 MMLTK_MAX_PATH_BYTES std::string artifact{}, destination{}, bin{};
 backend::media::live::LiveSaveSize size{};
 VisualExtent target{};
 backend::imaging::resample::ImageResizeMode resize{};
 MMLTK_MAX_BYTES(512) std::string save_error{};
 backend::data::catalog::ClassReferenceDomain class_domain{};
};
MMLTK_REFLECT_FIELDS(VisualTrainingSource)
struct VisualTrainingMeaning final {
 VisualTrainingSource source;
 std::vector<backend::media::live::LiveTrainingCandidateFacts> candidates;
 backend::media::live::LiveDetectionPolicy policy;
 float inherited_confidence{};
 std::optional<common::io::Sha256Digest> artifact_digest,descriptor_digest,companion_digest;
 std::optional<VisualExtent> bin_extent;
 std::optional<backend::imaging::resample::ImageResizeMode> bin_resize;
 std::optional<common::io::FileSnapshot> bin_identity;
};
struct VisualTrainingDocument final {
 contracts::AnnotationSceneContent scene;
 std::vector<backend::media::live::LiveCandidateOrigin> origins;
 VisualTrainingMeaning meaning;
};
struct VisualDocumentRead final {
 mmltk::frameworks::gpu::BorrowedImageProductReadView pixels{};
 std::shared_ptr<const VisualDocument> document{};
 // Source-owned reflected image meaning retained with the exact borrowed
 // product. Receiver products carry it without consulting mutable UI state.
 std::shared_ptr<const mmltk::frameworks::serialization::wire::Value> image_metadata{};
 std::function<VisualTrainingDocument(std::uint64_t)> refine{};
 [[nodiscard]] bool valid() const noexcept { return pixels.valid() && document != nullptr; }
};
[[nodiscard]] std::vector<contracts::AnnotationMaskRun> split_selection_rows(std::span<const backend::data::RLEPair>,std::uint32_t width,std::uint32_t height,
 std::size_t maximum=contracts::kAnnotationMaskRunCapacity);
using ExactVisualDocumentBorrower = std::function<VisualDocumentRead(const VisualFrame&)>;
[[nodiscard]] contracts::AnnotationSceneContent materialize_visual_document(const VisualDocument&, VisualExtent, VisualRegion, VisualExtent target = {}, VisualDocument::MaskScratch* = nullptr);
[[nodiscard]] std::shared_ptr<const VisualDocument> scale_visual_document(const std::shared_ptr<const VisualDocument>&, VisualExtent source_extent, VisualExtent target_extent);
}  // namespace mmltk::controller
