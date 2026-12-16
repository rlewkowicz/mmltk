#pragma once
#include "src/frameworks/gpu/image/image_types.h"
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>
#include "src/backend/data/mask_run.h"
#include "src/backend/imaging/image_assist_settings.h"
#include "src/backend/imaging/visual_geometry.h"
namespace mmltk::frameworks::gpu {
class DeviceContext;
class BorrowedImageProductReadView;
}  // namespace mmltk::frameworks::gpu
namespace mmltk::backend::imaging::raster {
using AssistPixelFormat = frameworks::gpu::ImageFormat;
// Create, copy and release leases on the serialized borrowing worker, including
// workspace destruction. Allocation owners retain physical storage/events only.
// Use Read for owners with logical producer access. Their Quarantine operation
// must detach every such read without CUDA calls, even with no usable context.
// An optional noexcept Complete releases counted access on normal last release.
class AssistLease final {
public:
 AssistLease() = default;
 [[nodiscard]] static AssistLease Allocation(std::shared_ptr<const void> storage) { return {std::move(storage), nullptr}; }
 template <class Owner, class... Args>
  requires requires(Owner& owner) {
   { owner.Quarantine() } noexcept -> std::same_as<void>;
  }
 [[nodiscard]] static AssistLease Read(Args&&... args) {
  using State = Borrow<Owner>;
  return {std::make_shared<State>(std::forward<Args>(args)...), &State::Quarantine};
 }
 [[nodiscard]] explicit operator bool() const noexcept { return bool(storage_); }
 [[nodiscard]] bool operator==(const AssistLease& other) const noexcept { return !storage_.owner_before(other.storage_) && !other.storage_.owner_before(storage_); }
 void Quarantine() const noexcept {
  if (storage_ && quarantine_) quarantine_(storage_.get());
 }

private:
 template <class Owner>
 struct Borrow {
  template <class... Args>
  explicit Borrow(Args&&... args) : owner(std::forward<Args>(args)...) {}
  ~Borrow() {
   if constexpr (requires {
                  { owner.Complete() } noexcept -> std::same_as<void>;
                 }) {
    if (!terminal) owner.Complete();
   }
  }
  static void Quarantine(const void* storage) noexcept {
   const auto& read = *static_cast<const Borrow*>(storage);
   if (!std::exchange(read.terminal, true)) read.owner.Quarantine();
  }
  mutable Owner owner;
  mutable bool terminal{};
 };
 using Terminal = void (*)(const void*) noexcept;
 AssistLease(std::shared_ptr<const void> storage, Terminal retire) : storage_(std::move(storage)), quarantine_(retire) {}
 std::shared_ptr<const void> storage_;
 Terminal quarantine_{};
};
// Pixels must be accessible in the workspace context. The immutable lease retains
// both the physical source allocation and the producer event.
// A zero event means that the producer has already physically completed.
struct AssistImage {
 // Takes the counted read on the borrowing worker after producer completion.
 [[nodiscard]] static AssistImage FromCompletedClean(frameworks::gpu::BorrowedImageProductReadView);
 const std::uint8_t* pixels{};
 std::size_t pitch_bytes{}, allocation_bytes{};
 VisualExtent extent{};
 VisualRegion crop{};
 AssistPixelFormat format = AssistPixelFormat::Bgr8;
 int device{};
 std::uintptr_t ready_event{};
 AssistLease custody;
 std::size_t plane_bytes{};
};
// Supply the layers applicable to this class, in recipe order, with a null
// recipe for a disabled layer when preserving preview indices. Domain, seeds,
// mask placement and continuous boxes are in crop-local pixels.
struct AssistInstance;
struct AssistLayer {
 const ImageAssistRecipe* recipe{};
 std::optional<VisualRegion> domain{};
 float signed_weight = 1;
 bool inverted = false;
 bool outside_domain = false;
 // Present, even when empty, limits this layer to the supplied detection boxes.
 std::optional<std::span<const AssistInstance>> detections{};
 AssistMaskOperation mask_operation = AssistMaskOperation::None;
 bool visible = true;
 // Pixel-only edits retain their signed diagnostic preview without changing a
 // detection's confidence. They still participate in ordered mask refinement.
 bool contributes_evidence = true;
 bool require_containment = false;  // Restrict refinement to instances fully within the rectangular domain.
 bool clip_to_domain = false;       // Remove the crossing instance's pixels outside this layer's domain.
 bool touching_mask_only = false;
};
enum class AssistMaskFormat { Binary8, Logits16, Logits32 };
struct AssistInstance {
 std::array<float, 4> box{};  // [left,right) x [top,bottom), XYXY, tested at pixel centres
 const void* mask{};          // One contiguous device plane. Binary masks are at their native placement resolution.
 std::size_t mask_bytes{};
 AssistMaskFormat format{};
 VisualExtent mask_extent{};
 VisualRegion placement{};
 // Hard crop-local region union: bounds the starting mask and final refinement.
 std::span<const VisualRegion> clip_regions{};
};
// Caller-owned reusable device storage, retained by submission custody. Bounds
// are delivered only after successful completion; an empty bound means no mask.
struct AssistRefinement {
 std::uint8_t* mask{};
 std::size_t mask_bytes{};
 VisualRegion area{}, bounds{};
 bool clipped = false;
};
struct AssistMaskOcclusion {
 AssistRefinement mask;
 std::uint32_t order{};
 bool occludes = true;
};
struct AssistPreview {
 std::optional<std::size_t> layer{};  // No layer requests the combined signed field.
 float opacity = 1;
 bool heatmap = false;
 bool selection = false;    // One layer's post-inversion support (membership > 0).
 bool monochrome = false;   // White coverage preview retains fractional selection strength.
 bool edges = false;        // Show its edge barriers instead of the final selection.
 bool black_white = false;  // Opaque black background and white selected pixels.
 bool suppression = false;  // Accumulated subtraction support for this ordered layer group.
};
struct AssistDeviceResult {
 VisualExtent extent{};
 const std::uint8_t* heatmap_rgba{};  // Tightly packed straight-alpha RGBA
 const std::uint8_t* selection{};     // Tightly packed 0/255
};
// Raw connected-traversal eligibility at a crop-local pixel, before authored
// seeds, morphology, inversion or weighting. Evaluate writes eligible only on
// successful delivery. The caller rechecks its frame and recipe before editing.
struct AssistSeedQuery {
 std::size_t layer{};
 std::uint32_t x{}, y{};
 bool eligible{};
};
struct AssistCompactSelection {
 std::size_t maximum_runs{};         // The first additional disjoint run raises std::length_error.
 std::vector<data::RLEPair> runs{};  // Native crop, row-major. A run can span adjacent rows.
};
struct AssistSubmission {
 AssistLease custody{};
 std::uintptr_t ready_event{};  // Candidate masks and consumer destinations ready for access, or already complete.
 AssistSeedQuery* seed{};       // Optional synchronous result. Inactive and non-connected layers refuse the click.
 // Select the layer with AssistPreview::layer. Replace runs only on success,
 // after the exact post-inversion selection and any consumer work have settled.
 AssistCompactSelection* compact_selection{};
 std::span<AssistRefinement> refinements{};  // Empty or parallel to instances; null targets bypass refinement.
 bool fit_bounds = true;                     // Defer compact bounds when a following device edit fits them.
};
class AssistFrame final {
 friend class ImageAssistWorkspace;
 std::weak_ptr<const void> workspace_;
 std::uint64_t revision_{};
};
// Serialized worker API. Bind establishes a new immutable frame even when a
// producer recycled the same address. Evaluate borrows device outputs only in
// consume, which enqueues every use on the supplied stream. The submission lease
// must hold any borrowed candidate masks and asynchronous consumer resources.
// Compact evidence and seed copies complete before delivery. Device-only consumers remain
// asynchronous until frame replacement, changing custody, Wait or destruction.
class ImageAssistWorkspace final {
public:
 using Consumer = std::function<void(AssistDeviceResult, std::uintptr_t)>;
 ImageAssistWorkspace(frameworks::gpu::DeviceContext, std::size_t device_byte_budget);
 ~ImageAssistWorkspace();
 ImageAssistWorkspace(const ImageAssistWorkspace&) = delete;
 ImageAssistWorkspace& operator=(const ImageAssistWorkspace&) = delete;
 [[nodiscard]] AssistFrame Bind(AssistImage);
 // Drop the immutable frame after its last read and keep allocated workspace capacity.
 void ReleaseFrame(const AssistFrame&);
 [[nodiscard]] AnnotationColor Pick(const AssistFrame&, std::uint32_t x, std::uint32_t y);
 // Supply one output scalar per instance. A bypass fills it with exact zero.
 // Returns false on cancellation before delivery. Failed submissions settle any enqueued reads.
 [[nodiscard]] bool Evaluate(const AssistFrame&, std::span<const AssistLayer>, std::span<const AssistInstance>, std::span<float> evidence, AssistPreview = {}, AssistSubmission submission = {},
  const Consumer& consume = {}, std::stop_token = {});
 // Cuts only covered pixels of lower-order masks. Equal orders keep overlap.
 // Reuses device ownership storage and pinned compact bounds; pixels stay on GPU.
 [[nodiscard]] bool Occlude(const AssistFrame&, std::span<AssistMaskOcclusion>, AssistLease, std::stop_token = {});
 void Wait();
 [[nodiscard]] std::size_t device_capacity_bytes() const noexcept;

private:
 void check_frame(const AssistFrame&) const;
 struct Impl;
 std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::imaging::raster
