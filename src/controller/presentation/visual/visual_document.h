#pragma once
#include <functional>
#include "backend/data/mask_run.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <cstddef>
#include <array>
#include <vector>
#include <utility>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include "controller/contracts/workspace/annotation.h"
#include "visual_system_types.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller {
/// Eight MiB per metadata value, allowing derived products separate source and destination values.
inline constexpr std::size_t kVisualMetadataByteBudget = 8U * 1024U * 1024U;

/// Measure reflected transport size against byte and item limits without retaining an encoding.
template <class Metadata>
[[nodiscard]] bool visual_metadata_admitted(const Metadata& metadata,
                                            std::size_t budget = kVisualMetadataByteBudget) {
  /// Reflected serialization machinery used for admission measurement.
  namespace serial = mmltk::frameworks::serialization;
  return serial::measure_transport(metadata,
                                   {.max_bytes = budget, .max_items = kVisualMetadataByteBudget})
      .has_value();
}

/// Joint prediction with optional catalog visibility and spatial uncertainty.
struct VisualKeypoint final {
  /// Joint coordinates in image space.
  contracts::AnnotationPoint point{};
  /// Finite score used to infer visibility when unspecified.
  MMLTK_FINITE float confidence = 0;
  /// Explicit catalog state overriding the confidence threshold.
  std::optional<mmltk::backend::data::catalog::KeypointVisibility> visibility{};
  /// Optional three-component uncertainty for the two image coordinates.
  std::optional<std::array<float, 3>> covariance{};
  /// Zero invalid coordinates and their score and replace nonfinite confidence with zero.
  void Sanitize() noexcept;
};
MMLTK_REFLECT_FIELDS(VisualKeypoint)

/// Class-defined joint ordering paired with observed positions.
struct VisualSkeleton final {
  /// Supplies stable joint names and their connections.
  mmltk::backend::data::catalog::ClassKeypointSchema schema;
  /// Predictions in schema order, bounded by annotation joint capacity.
  MMLTK_MAX_ITEMS(contracts::kAnnotationJointCapacity) std::vector<VisualKeypoint> joints;
  /// Require matching joint counts and use confidence of at least 0.5 for default visibility.
  [[nodiscard]] std::vector<mmltk::backend::data::catalog::KeypointAnnotation> Annotations() const;
};
MMLTK_REFLECT_FIELDS(VisualSkeleton)

/// Display and annotation attributes associated with a detected or authored object.
struct VisualObjectLabel final {
  /// Image-space bounds of the labeled object.
  contracts::AnnotationBox box{};
  /// Category identifier interpreted in the supplied class domain.
  int class_reference = 0;
  /// Specifies which catalog numbering the category identifier uses.
  mmltk::backend::data::catalog::ClassReferenceDomain class_domain =
      mmltk::backend::data::catalog::ClassReferenceDomain::Foreground;
  /// Score supplied with the object label.
  float confidence = 0.0F;
  /// Marks labels originating from authoring rather than inference.
  bool authored = false;
  /// Display color used to distinguish the object’s class.
  contracts::AnnotationColor color{};
  /// Human-readable class text bounded to 256 bytes.
  MMLTK_MAX_BYTES(256U) std::string name {};
  /// Joint arrangement in class schema order, empty for objects without joints.
  VisualSkeleton skeleton{};
};
MMLTK_REFLECT_FIELDS(VisualObjectLabel)

/// Resource and semantic identity retained alongside a visual product.
struct VisualDocumentFacts final {
  /// Bound snapshot resource with its source revision.
  contracts::WorkspaceResource resource{};
  /// Process-local identity distinguishing independently constructed meanings.
  std::uint64_t meaning_identity = 0U;

  /// Require both a usable resource and nonzero semantic identity.
  [[nodiscard]] bool valid() const noexcept { return resource.valid() && meaning_identity != 0U; }

  /// Match resource and semantic identity together.
  bool operator==(const VisualDocumentFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(VisualDocumentFacts)

/// Retains immutable annotation meaning alongside borrowed pixels until editable import
/// materializes mask runs. Query mask support in normalized full-image coordinates.
struct VisualDocument final {
  /// Start a new semantic identity with no bound resource.
  VisualDocument() = default;

  /// Copy scene and mask access while assigning a distinct semantic identity.
  VisualDocument(const VisualDocument& other)
      : scene(other.scene), read_mask(other.read_mask), mask_bounds(other.mask_bounds) {}

  /// Source geometry and catalog before editable import.
  contracts::AnnotationSceneContent scene{};
  /// Tests mask support in normalized full-image coordinates.
  using MaskSampler = std::function<bool(float, float)>;
  /// Reusable pinned host storage owned by the importing caller.
  using MaskScratch = std::unique_ptr<frameworks::gpu::PinnedHostBuffer>;
  /// Prepare a per-object sampler using scratch retained through sampling.
  std::function<MaskSampler(std::size_t, MaskScratch&)> read_mask;
  /// Normalized bounds required at import for each present mask by object index, with four zeros
  /// for an empty mask.
  std::vector<std::array<float, 4>> mask_bounds{};
  /// Bind a snapshot using process incarnation, PID, semantic identity and revision, throwing on
  /// unavailable entropy or invalid or oversized resources.
  void BindResource(contracts::WorkspaceResource);
  /// Copy class names and optional keypoint schemas into the scene.
  void SetCatalog(const mmltk::backend::data::catalog::ClassCatalog&);
  /// Append geometry and mask bounds together, requiring supplied joints to match the object’s
  /// class schema.
  void AppendSourceObject(
      contracts::AnnotationObject object, std::array<float, 4> bounds,
      std::span<const mmltk::backend::data::catalog::KeypointAnnotation> joints = {});

  /// Capture the bound resource and this instance’s semantic identity.
  [[nodiscard]] VisualDocumentFacts facts() const { return {scene.document, meaning_identity_}; }

private:
  /// Allocate a process-local monotonic identity and terminate on exhaustion.
  [[nodiscard]] static std::uint64_t NextIdentity();
  /// Immutable identity assigned independently of editor revisions.
  const std::uint64_t meaning_identity_ = NextIdentity();
};

/// Return a shared immutable reflected wire value or empty if encoding fails.
template <class Metadata>
[[nodiscard]] std::shared_ptr<const frameworks::serialization::wire::Value>
encode_visual_image_metadata(const Metadata& metadata) {
  auto encoded = frameworks::serialization::reflected_transport_value(metadata);
  if (!encoded)
    return {};
  return std::make_shared<const frameworks::serialization::wire::Value>(std::move(*encoded));
}

/// Keeps GPU pixels, annotation meaning and optional reflected metadata together.
struct VisualDocumentRead final {
  /// Borrowed image product protected for the read lifetime.
  mmltk::frameworks::gpu::BorrowedImageProductReadView pixels{};
  /// Shared immutable annotation facts for these pixels.
  std::shared_ptr<const VisualDocument> document{};
  /// Source-owned meaning retained by downstream products without rereading mutable UI state.
  std::shared_ptr<const mmltk::frameworks::serialization::wire::Value> image_metadata{};

  /// Require both a valid pixel borrow and a document regardless of metadata availability.
  [[nodiscard]] bool valid() const noexcept { return pixels.valid() && document != nullptr; }
};

/// Encode before acquiring GPU custody and discard a borrow that no longer matches the observed
/// frame.
template <class Metadata, class Borrow>
[[nodiscard]] VisualDocumentRead borrow_visual_document(
    const Metadata& metadata, std::shared_ptr<const VisualDocument> document, Borrow&& borrow) {
  auto encoded = encode_visual_image_metadata(metadata);
  if (!encoded)
    return {};
  return {borrow_matching_visual_product(metadata.frame, std::invoke(std::forward<Borrow>(borrow))),
          std::move(document), std::move(encoded)};
}

/// Split nonempty in-bounds linear runs into inclusive rows on a positive 16-bit canvas, rejecting
/// excess rows.
[[nodiscard]] std::vector<contracts::AnnotationMaskRun> split_selection_rows(
    std::span<const backend::data::RLEPair>, std::uint32_t width, std::uint32_t height,
    std::size_t maximum = contracts::kAnnotationMaskRunCapacity);
/// Requests a document read tied to an exact visual frame.
using ExactVisualDocumentBorrower = std::function<VisualDocumentRead(const VisualFrame&)>;
/// Import geometry and nearest-sampled masks with a full-image crop and crop-sized target by
/// default, rejecting invalid support, capacity overflow or dimensions exceeding 16 bits for crop
/// or target.
[[nodiscard]] contracts::AnnotationSceneContent materialize_visual_document(
    const VisualDocument&, VisualExtent, VisualRegion, VisualExtent target = {},
    VisualDocument::MaskScratch* = nullptr);
/// Scale source geometry while preserving normalized mask access, rejecting missing documents and
/// invalid extents and deferring editable validation to import.
[[nodiscard]] std::shared_ptr<const VisualDocument> scale_visual_document(
    const std::shared_ptr<const VisualDocument>&, VisualExtent source_extent,
    VisualExtent target_extent);
}  // namespace mmltk::controller
