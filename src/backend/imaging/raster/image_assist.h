#pragma once
#include "frameworks/gpu/image/image_types.h"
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
#include "backend/data/mask_run.h"
#include "backend/imaging/annotation_color.h"
#include "backend/imaging/image_assist_settings.h"
#include "backend/imaging/visual_geometry.h"

namespace mmltk::frameworks::gpu {
class DeviceContext;
class BorrowedImageProductReadView;
}  // namespace mmltk::frameworks::gpu

namespace mmltk::backend::imaging::raster {
/// Use the clean image plane’s format vocabulary for assist inputs.
using AssistPixelFormat = frameworks::gpu::ImageFormat;

/// Share physical storage and optional producer read access on the serialized borrowing worker,
/// including final release. On quarantine, detach every logical producer read without calling CUDA
/// even if its context is unavailable. Normal final release may complete counted access through a
/// nonthrowing hook.
class AssistLease final {
public:
  /// Start without storage or a producer read.
  AssistLease() = default;

  /// Retain physical allocations and events that need no logical read completion.
  [[nodiscard]] static AssistLease Allocation(std::shared_ptr<const void> storage) {
    return {std::move(storage), nullptr};
  }

  /// Construct a counted reader whose nonthrowing quarantine can detach access without CUDA, even
  /// after context loss.
  template <class Owner, class... Args>
    requires requires(Owner& owner) {
      { owner.Quarantine() } noexcept -> std::same_as<void>;
    }
  [[nodiscard]] static AssistLease Read(Args&&... args) {
    /// Shared reader state coordinating normal completion and terminal detachment.
    using State = Borrow<Owner>;
    return {std::make_shared<State>(std::forward<Args>(args)...), &State::Quarantine};
  }

  /// Test whether a retained storage pointer is present.
  [[nodiscard]] explicit operator bool() const noexcept { return bool(storage_); }

  /// Compare shared ownership identity even for aliased addresses.
  [[nodiscard]] bool operator==(const AssistLease& other) const noexcept {
    return !storage_.owner_before(other.storage_) && !other.storage_.owner_before(storage_);
  }

  /// Detach counted access once across all copies while retaining physical storage.
  void Quarantine() const noexcept {
    if (storage_ && quarantine_)
      quarantine_(storage_.get());
  }

private:
  /// Coordinate last-reader completion with terminal quarantine on the borrowing worker.
  template <class Owner>
  struct Borrow {
    /// Forward construction arguments directly into the retained reader.
    template <class... Args>
    explicit Borrow(Args&&... args) : owner(std::forward<Args>(args)...) {}

    /// Call optional nonthrowing completion on normal final release unless quarantined.
    ~Borrow() {
      if constexpr (requires {
                      { owner.Complete() } noexcept -> std::same_as<void>;
                    }) {
        if (!terminal)
          owner.Complete();
      }
    }

    /// Mark terminal before forwarding the first quarantine request to the owner.
    static void Quarantine(const void* storage) noexcept {
      const auto& read = *static_cast<const Borrow*>(storage);
      if (!std::exchange(read.terminal, true))
        read.owner.Quarantine();
    }

    /// Logical reader retained until all lease copies are released.
    mutable Owner owner;
    /// Prevent repeated quarantine and subsequent normal completion.
    mutable bool terminal{};
  };

  /// Nonthrowing callback detaching access through type-erased storage.
  using Terminal = void (*)(const void*) noexcept;

  /// Pair shared storage with an optional terminal action.
  AssistLease(std::shared_ptr<const void> storage, Terminal retire)
      : storage_(std::move(storage)), quarantine_(retire) {}

  /// Shared physical or counted-read lifetime retained by lease copies.
  std::shared_ptr<const void> storage_;
  /// Optional reader-specific action for terminal context loss.
  Terminal quarantine_{};
};

/// Describe immutable device pixels accessible in the workspace context with a retained producer
/// lifetime. A zero producer event indicates physical completion.
struct AssistImage {
  /// Take the completed clean read on the borrowing worker, rejecting unavailable or invalid planes
  /// and unsupported backing.
  [[nodiscard]] static AssistImage FromCompletedClean(
      frameworks::gpu::BorrowedImageProductReadView);
  /// Device pointer at the original image origin.
  const std::uint8_t* pixels{};
  /// Byte distance between adjacent source scanlines.
  std::size_t pitch_bytes{};
  /// Accessible source span in bytes used to validate reads.
  std::size_t allocation_bytes{};
  /// Full source dimensions before cropping.
  VisualExtent extent{};
  /// Nonempty source rectangle defining local selection coordinates.
  VisualRegion crop{};
  /// Pixel organization used for channel conversion.
  AssistPixelFormat format = AssistPixelFormat::Bgr8;
  /// Device ordinal required to match the workspace context.
  int device{};
  /// Producer event to await, or zero after physical completion.
  std::uintptr_t ready_event{};
  /// Retain the source allocation and producer event through all reads.
  AssistLease custody;
  /// Byte distance between corresponding samples in adjacent planar channels.
  std::size_t plane_bytes{};
};
// Supply the layers applicable to this class, in recipe order, with a null
// recipe for a disabled layer when preserving preview indices. Domain, seeds,
// mask placement and continuous boxes are in crop-local pixels.
struct AssistInstance;

/// One class-applicable step in recipe order, using crop-local coordinates.
struct AssistLayer {
  /// Borrow settings during evaluation or pass null to preserve a disabled layer’s index.
  const ImageAssistRecipe* recipe{};
  /// Optional rectangle restricting work within the bound crop.
  std::optional<VisualRegion> domain{};
  /// Finite evidence multiplier from minus one through one.
  float signed_weight = 1;
  /// Complement selection within the active scope before weighting.
  bool inverted = false;
  /// Apply the scope outside the specified rectangle.
  bool outside_domain = false;
  /// Optional union of detection boxes. An explicitly empty span admits no pixels.
  std::optional<std::span<const AssistInstance>> detections{};
  /// Operation applied to editable candidate masks in recipe order.
  AssistMaskOperation mask_operation = AssistMaskOperation::None;
  /// Include this layer in combined preview output.
  bool visible = true;
  /// Contribute to confidence scoring. Pixel-only edits can retain previews and mask refinement
  /// independently.
  bool contributes_evidence = true;
  /// Restrict refinement to instances fully within the domain rectangle.
  bool require_containment =
      false;  // Restrict refinement to instances fully within the rectangular domain.
  /// Erase pixels of a crossing instance outside the rectangle.
  bool clip_to_domain =
      false;  // Remove the crossing instance's pixels outside this layer's domain.
  /// Keep complete selected components that contact existing mask support.
  bool touching_mask_only = false;
};
/// Encoding of one contiguous device mask plane.
enum class AssistMaskFormat {
  /// Native placement-resolution bytes with nonzero foreground.
  Binary8,
  /// Half-precision logits resampled to the placement.
  Logits16,
  /// Single-precision logits resampled to the placement.
  Logits32
};

/// Detection geometry and optional foreground support used for scoring or refinement.
struct AssistInstance {
  /// Half-open crop-local edges in left, top, right, bottom order, clipped at pixel centers. A
  /// nonfinite box contributes no box samples.
  std::array<float, 4> box{};
  /// Borrow one contiguous device plane through submission custody, or omit for box-only support.
  const void*
      mask{};  // One contiguous device plane. Binary masks are at their native placement resolution.
  /// Available mask storage in bytes, zero when the pointer is absent.
  std::size_t mask_bytes{};
  /// Interpretation and alignment required by the mask samples.
  AssistMaskFormat format{};
  /// Native dimensions of the supplied mask plane.
  VisualExtent mask_extent{};
  /// Rectangle in crop pixels over which the plane is sampled.
  VisualRegion placement{};
  /// Limit initial and final mask support to the union of up to 64 crop-local rectangles. An empty
  /// span leaves support unrestricted.
  std::span<const VisualRegion> clip_regions{};
};

/// Caller-owned device mask updated in place with optional compact bounds delivery. Retain storage
/// through submission. Successful completion delivers an empty bound when no mask is present.
struct AssistRefinement {
  /// Writable packed foreground storage or null to bypass this target.
  std::uint8_t* mask{};
  /// Available bytes, at least one per active area pixel.
  std::size_t mask_bytes{};
  /// Crop-local placement and dimensions of the target.
  VisualRegion area{};
  /// Fitted foreground region delivered after successful completion, empty for no support.
  VisualRegion bounds{};
  /// Record clipping by an instance’s allowed regions or a layer’s domain.
  bool clipped = false;
};

/// Pair an editable foreground plane with an overlap priority.
struct AssistMaskOcclusion {
  /// Borrowed target whose covered pixels can be removed and bounds recomputed.
  AssistRefinement mask;
  /// Higher priorities remove lower ones while equal priorities retain overlap.
  std::uint32_t order{};
  /// Allow this mask to claim foreground ahead of lower priorities.
  bool occludes = true;
};

/// Choose device diagnostics and support output for an evaluation.
struct AssistPreview {
  /// Select one layer by position or omit for the combined signed field.
  std::optional<std::size_t> layer{};
  /// Scale response alpha by a finite fraction from zero through one.
  float opacity = 1;
  /// Request a packed straight-alpha color visualization.
  bool heatmap = false;
  /// Request positive membership for one layer after inversion and cleanup.
  bool selection = false;
  /// Use white with fractional response strength in alpha.
  bool monochrome = false;
  /// Request the layer’s nonzero edge responses as the selection, independent of barrier polarity.
  bool edges = false;
  /// Display selected pixels in white over opaque black.
  bool black_white = false;
  /// Visualize accumulated subtraction support for the layer group.
  bool suppression = false;
};

/// Device outputs borrowed only during the consumer callback.
struct AssistDeviceResult {
  /// Width and height of the bound crop.
  VisualExtent extent{};
  /// Optional tightly packed straight-alpha RGBA bytes.
  const std::uint8_t* heatmap_rgba{};
  /// Optional packed support bytes containing zero or 255.
  const std::uint8_t* selection{};
};

/// Probe traversal before seeds, morphology, inversion and weighting. Recheck frame and recipe
/// before editing. Read eligibility only on successful delivery.
struct AssistSeedQuery {
  /// Position of the connected layer to query.
  std::size_t layer{};
  /// In-range crop column for the probe.
  std::uint32_t x{};
  /// In-range crop row for the probe.
  std::uint32_t y{};
  /// Traversal result set only on successful delivery.
  bool eligible{};
};

/// Request bounded host intervals for one previewed layer.
struct AssistCompactSelection {
  /// Throw length_error on the first additional disjoint interval beyond this limit.
  std::size_t maximum_runs{};
  /// Row-major foreground intervals at native crop resolution, possibly crossing rows.
  std::vector<data::RLEPair> runs{};
};

/// Retain asynchronous resources and supply optional synchronous results for one evaluation.
struct AssistSubmission {
  /// Hold candidate masks, refinement buffers and asynchronous consumer dependencies until
  /// completion.
  AssistLease custody{};
  /// Event signaling candidate and destination readiness, or zero when already complete.
  std::uintptr_t
      ready_event{};  // Candidate masks and consumer destinations ready for access, or already complete.
  /// Probe traversal synchronously. A connected layer needs color or edge criteria for an eligible
  /// result.
  AssistSeedQuery*
      seed{};  // Optional synchronous result. Inactive and non-connected layers refuse the click.
  /// Replace runs only after the requested preview layer and consumer work settle successfully.
  /// Select the post-inversion layer before evaluating.
  AssistCompactSelection* compact_selection{};
  /// Leave empty or provide one retained target per candidate, using null masks to bypass
  /// individual edits.
  std::span<AssistRefinement>
      refinements{};  // Empty or parallel to instances; null targets bypass refinement.
  /// Compute compact bounds unless deferred to a following device edit.
  bool fit_bounds = true;
};

/// Non-owning token for one immutable workspace binding.
class AssistFrame final {
  friend class ImageAssistWorkspace;
  /// Weak owner identity preventing use with another workspace.
  std::weak_ptr<const void> workspace_;
  /// Binding generation distinguishing reused pixel addresses.
  std::uint64_t revision_{};
};

/// Serialize frame binding, GPU selection and device consumers on one borrowing worker. Rebinding a
/// reused address starts a new frame. Borrow device outputs only inside the consumer and enqueue
/// every use on the supplied stream. Keep mask and consumer resources in the submission lease.
/// Evidence and seed copies settle before delivery. Device consumers may run until replacement,
/// custody change, an explicit wait or destruction.
class ImageAssistWorkspace final {
public:
  /// Default combined device scratch and marker budget of 128 MiB.
  static constexpr std::size_t kDefaultDeviceBytes = 128U << 20;
  /// Enqueue every use of borrowed outputs on the supplied stream without reentering this
  /// workspace.
  using Consumer = std::function<void(AssistDeviceResult, std::uintptr_t)>;
  /// Create a workspace with a positive device byte budget and lazy stream preparation.
  explicit ImageAssistWorkspace(frameworks::gpu::DeviceContext,
                                std::size_t device_byte_budget = kDefaultDeviceBytes);
  /// Settle outstanding work on the borrowing worker and quarantine resources if safe release
  /// fails.
  ~ImageAssistWorkspace();
  /// Prevent duplication of bindings and in-flight stream custody.
  ImageAssistWorkspace(const ImageAssistWorkspace&) = delete;
  /// Disallow replacing the active workspace by copy assignment.
  ImageAssistWorkspace& operator=(const ImageAssistWorkspace&) = delete;
  /// Retain a validated source and establish a new revision even for recycled addresses. Order
  /// reads after producer readiness.
  [[nodiscard]] AssistFrame Bind(AssistImage);
  /// Settle the current frame and release it while preserving reusable workspace capacity.
  void ReleaseFrame(const AssistFrame&);
  /// Synchronously return the HSV sample at an in-range crop pixel. Invalid or stale coordinates
  /// and bindings throw.
  [[nodiscard]] AnnotationColor Pick(const AssistFrame&, std::uint32_t x, std::uint32_t y);
  /// Test connected traversal at an in-range pixel. A brush checks only connected mode, crop,
  /// domain and detection inclusion.
  [[nodiscard]] bool EligibleSeed(const AssistFrame&, const AssistLayer&, std::uint32_t x,
                                  std::uint32_t y, AssistSeedShape, std::stop_token = {});
  /// Deliver one score per instance from the mean clamped evidence on mask support, falling back to
  /// the box mean or zero. Cancellation before delivery returns false. Failed reads settle or enter
  /// quarantine and device-only consumers may remain queued. A bypass fills every output with zero.
  [[nodiscard]] bool Evaluate(const AssistFrame&, std::span<const AssistLayer>,
                              std::span<const AssistInstance>, std::span<float> evidence,
                              AssistPreview = {}, AssistSubmission submission = {},
                              const Consumer& consume = {}, std::stop_token = {});
  /// Remove strictly lower-priority covered pixels in two device sweeps, returning fitted bounds. A
  /// pre-cancelled request returns false.
  [[nodiscard]] bool Occlude(const AssistFrame&, std::span<AssistMaskOcclusion>, AssistLease,
                             std::stop_token = {});
  /// Settle pending consumers and release submission custody, propagating completion failures.
  void Wait();
  /// Report retained working and marker capacity in bytes.
  [[nodiscard]] std::size_t device_capacity_bytes() const noexcept;

private:
  /// Reject expired, foreign or superseded frame bindings.
  void check_frame(const AssistFrame&) const;
  struct Impl;
  /// Keep resources together for normal completion or terminal retirement.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::imaging::raster
