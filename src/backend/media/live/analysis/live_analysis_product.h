#pragma once
#include "backend/media/live/live_frame_id.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/imaging/visual_geometry.h"
#include "common/types/container_shape.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include <meta>
#include <type_traits>
#include <array>
#include <bitset>
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <cuda_runtime_api.h>

namespace mmltk::backend::media::live {
/// Groups Live measurements, including per-plane readback costs.
namespace performance {
struct AnalysisReadbackTotals;
}
struct LiveFrameDecisions;
struct LiveAnalyzedInput;
class LiveDetectionCompletion;
class LiveClassRouting;

/// Provides controlled access to Live internals for fixture construction.
namespace test_support {
/// Builds analysis inputs and binds receiver products for tests.
struct LiveAnalysisFixture;
}  // namespace test_support

/// Borrows one candidate mask on the host for pixel membership checks.
struct LiveMaskRead {
  /// Points to the returned byte or logit data until its backing scratch or owner changes.
  const void* data{};
  /// Counts mask samples along a row.
  std::uint32_t width{};
  /// Counts rows in this mask grid.
  std::uint32_t height{};
  /// Distinguishes binary bytes from half- or single-precision logits.
  ml::runtime::AnalysisElementType type{};
  /// Check a crop-relative pixel, rejecting missing data, out-of-bounds positions and mismatched
  /// binary mask dimensions.
  [[nodiscard]] bool contains(unsigned x, unsigned y, unsigned source_width,
                              unsigned source_height) const noexcept;
};

/// Associates retained mask pixels with their device and optional host reader.
struct LiveMaskStorage final {
  /// Reads a device byte range using caller-retained pinned scratch and returns a borrowed host
  /// address.
  using Read = const void* (*)(int, const void*, std::size_t,
                               std::unique_ptr<frameworks::gpu::PinnedHostBuffer>&);
  /// Keeps the underlying mask plane alive across copies of candidate views.
  std::shared_ptr<const void> custody;
  /// Identifies the GPU to select when reading a mask.
  int device{};
  /// Overrides the default synchronous device copy when supplied.
  Read read{};
};

/// Describes the initialized prefix of masks that remain on the device after compact readback.
struct LiveRetainedMasks final {
  /// Wrap a single refined binary mask with its allocation owner and device without copying pixels.
  [[nodiscard]] static LiveRetainedMasks Binary(const imaging::raster::AssistRefinement&,
                                                std::shared_ptr<const void>, int device);
  /// Describes the device address, capacity and candidate-by-height-by-width shape.
  ml::runtime::AnalysisDeviceBuffer plane{};
  /// Retains the allocation and its host access policy.
  LiveMaskStorage storage;
  /// Limits instance reads to initialized masks.
  std::size_t count{};
  /// Read one mask into borrowed scratch, returning an empty view without custody or a valid index
  /// and throwing on inconsistent plane bounds.
  [[nodiscard]] LiveMaskRead Read(
      std::size_t instance, std::unique_ptr<frameworks::gpu::PinnedHostBuffer>& scratch) const;
};

/// Borrows initialized candidate spans from the owning product while retaining canonical joint
/// packets and device masks.
struct LiveAnalysisRegion final {
  /// Project a valid candidate into frame coordinates with an optional borrowed mask or throw for
  /// an unavailable index.
  [[nodiscard]] imaging::raster::AssistInstance Instance(std::size_t index) const;
  /// Locates the analyzed crop in pixels within the submitted frame.
  mmltk::backend::ml::runtime::AnalysisRegion source_region{};
  /// Determines whether class references denote foreground categories or raw model output slots.
  mmltk::backend::data::catalog::ClassReferenceDomain class_domain{};
  /// Shares the ordered class and joint definitions used by this crop.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog;
  /// Counts initialized candidate rows after validating the producer's survivor count.
  std::size_t count = 0;
  /// Sets the fixed joint packet stride per candidate, including padding.
  std::uint32_t keypoint_capacity = 0;
  /// Distinguishes produced masks from merely reserved device capacity.
  bool masks_available = false;
  /// Marks joint values and counts as initialized for this result.
  bool keypoints_available = false;
  /// Borrows the two crop-relative pixel corners of each detection.
  std::span<const std::array<float, 4>> boxes_xyxy{};
  /// Provides optional crop-relative proposal corners in candidate order.
  std::span<const std::array<float, 4>> proposals_xyxy{};
  /// Borrows the settled labels after any routing to a shared catalog.
  std::span<const std::int32_t> class_references{};
  /// Supplies one detector score per initialized row.
  std::span<const float> confidences{};
  /// Borrows three display color bytes per candidate after class routing.
  std::span<const std::array<std::uint8_t, 3>> colors_rgb{};
  /// Defers pixel readback while retaining the producer's original mask row order.
  LiveRetainedMasks masks{};
  /// Borrows source-coordinate joint packets with each candidate padded to its joint capacity.
  std::span<const mmltk::backend::ml::runtime::AnalysisKeypoint> keypoints{};
  /// Specifies the active prefix of each candidate's joint packets.
  std::span<const std::int32_t> keypoint_counts{};
  /// Identifies the model responsible for this crop even when its results are rejected.
  std::uint32_t model_slot{};
  /// Marks a crop whose selected provider ran without a slot-wide rejection.
  bool executed{};
  /// Marks shared catalog categories filtered out of this crop.
  std::bitset<data::catalog::kClassCatalogCapacity> excluded{};

  /// Borrow the indexed proposal or its detection box fallback, requiring an initialized index.
  [[nodiscard]] const std::array<float, 4>& Proposal(std::size_t index) const noexcept {
    return (proposals_xyxy.empty() ? boxes_xyxy : proposals_xyxy)[index];
  }

  /// Translate a valid proposal by both crop and sampled-region origins into source pixels.
  [[nodiscard]] std::array<float, 4> SourceProposal(std::size_t index,
                                                    imaging::VisualRegion sampled) const noexcept {
    auto box = Proposal(index);
    const auto x = static_cast<float>(sampled.x + source_region.x);
    const auto y = static_cast<float>(sampled.y + source_region.y);
    box[0] += x;
    box[1] += y;
    box[2] += x;
    box[3] += y;
    return box;
  }

  /// Check a valid candidate against the exclusion bits, allowing references beyond the bitset.
  [[nodiscard]] bool accepts(std::size_t index) const noexcept {
    const auto category = static_cast<std::size_t>(class_references[index]);
    return category >= excluded.size() || !excluded[category];
  }
};

namespace detail {
/// Pairs device members with host destinations in device declaration order.
struct LiveAnalysisPlanes {
  /// Describes one compile-time match between an annotation plane and its published representation.
  struct Binding {
    /// Identifies the reflected device buffer member supplying the plane.
    std::meta::info device;
    /// Identifies the matching member in a settled region.
    std::meta::info host;
    /// Selects host transfer for span values and device retention for masks.
    bool compact;
  };

  /// Lists each plane exactly once in transfer order.
  std::array<Binding, ml::runtime::kAnalysisDeviceBufferMembers.size()> fields{};
  /// Bounds transfers per crop including one possible device survivor count.
  std::size_t compact_transfers = 1;
};

/// Checks unique bidirectional plane matches, scalar layouts and mask retention at compile time.
inline constexpr auto kLiveAnalysisPlanes =
    frameworks::reflection::materialize<LiveAnalysisRegion>([]<class, class Fields>() consteval {
      /// Supplies canonical plane declarations and dimensional rules to the projection.
      using namespace ml::runtime;
      LiveAnalysisPlanes result;
      std::size_t next{};
      template for (constexpr auto device : kAnalysisDeviceBufferMembers) {
        constexpr auto rule = analysis_plane_rule<device>;
        const auto before = next;
        template for (constexpr auto host : Fields::members) {
          if constexpr (std::meta::identifier_of(host) == std::meta::identifier_of(device)) {
            /// Distinguishes a compact span from a retained mask when matching a device member.
            using View = typename[:std::meta::type_of(host):];
            constexpr bool compact = common::IsSpan<View>::value;
            if constexpr (compact) {
              static_assert(rule.head != AnalysisPlaneHead::Masks &&
                            rule.axes != AnalysisPlaneAxes::MaskPixels);
              /// Checks the const row type and byte width against the reflected analysis rule.
              using Element = typename common::IsSpan<View>::value_type;
              static_assert(std::is_const_v<Element> &&
                            common::IsSpan<View>::extent == std::dynamic_extent);
              static_assert(rule.describe({1, 1, 1, 1}).capacity_bytes == sizeof(Element));
              static_assert((rule.axes == AnalysisPlaneAxes::Values &&
                             rule.scalar == AnalysisElementType::Int32 &&
                             std::is_same_v<Element, const std::int32_t>) ||
                            (rule.axes == AnalysisPlaneAxes::Values &&
                             rule.scalar == AnalysisElementType::Float32 &&
                             std::is_same_v<Element, const float>) ||
                            (rule.axes == AnalysisPlaneAxes::RgbChannels &&
                             rule.scalar == AnalysisElementType::Uint8 &&
                             std::is_same_v<Element, const std::array<std::uint8_t, 3>>) ||
                            (rule.axes == AnalysisPlaneAxes::BoxCoordinates &&
                             rule.scalar == AnalysisElementType::Float32 &&
                             std::is_same_v<Element, const std::array<float, 4>>) ||
                            (rule.axes == AnalysisPlaneAxes::JointPackets &&
                             rule.scalar == AnalysisElementType::Float32 &&
                             std::is_same_v<Element, const AnalysisKeypoint>));
              ++result.compact_transfers;
            } else {
              static_assert(std::is_same_v<View, LiveRetainedMasks> &&
                            rule.head == AnalysisPlaneHead::Masks &&
                            rule.axes == AnalysisPlaneAxes::MaskPixels &&
                            rule.scalar == AnalysisElementType::Uint8);
            }
            result.fields[next++] = {device, host, compact};
          }
        }
        if (next != before + 1)
          throw "Live analysis plane has no unique host projection";
      }
      template for (constexpr auto host : Fields::members) {
        /// Identifies host span and mask fields requiring exactly one device source.
        using View = typename[:std::meta::type_of(host):];
        if constexpr (common::IsSpan<View>::value || std::is_same_v<View, LiveRetainedMasks>) {
          std::size_t matches{};
          for (const auto& field : result.fields)
            matches += field.host == host;
          if (matches != 1)
            throw "Live host view has no unique device plane";
        }
      }
      return result;
    });

/// Invoke the visitor once per checked binding in canonical device order.
template <class Visitor>
constexpr void visit_live_planes(Visitor&& visitor) {
  template for (constexpr auto field : kLiveAnalysisPlanes.fields) {
    visitor.template operator()<field>();
  }
}
}  // namespace detail

/// Owns compact host values for one frame and keeps masks available for deferred reads.
class LiveCandidateProduct final {
public:
  /// Selects the allocation policy for compact candidate pages.
  enum class Storage : std::uint8_t {
    /// Use ordinary host allocation for independently copied values.
    Host,
    /// Use device-associated pinned pages for asynchronous readback.
    Pinned
  };
  /// Supplies an owning allocation of at least the requested byte count under the selected policy.
  using Allocate = std::shared_ptr<void> (*)(std::size_t, Storage);
  /// Queues a borrowed device range into host storage on the supplied stream and returns a CUDA
  /// status without throwing.
  using DeviceCopy = cudaError_t (*)(void*, const void*, std::size_t, std::uintptr_t) noexcept;

  /// Separates transfer success from the obligation to settle any attempted work.
  struct CopySubmission {
    /// Reports invalid submission arguments or the copy operation's CUDA result.
    cudaError_t status;
    /// Requires the caller to settle the stream even if an attempted transfer failed.
    bool attempted;
  };

  /// Carries expected class meaning and active model assignments through asynchronous readback.
  struct Admission {
    /// Supplies the expected catalog when no per-crop routing is installed.
    std::optional<ml::runtime::AnalysisCatalog> admitted;
    /// Pins crop assignments and class remapping for the entire submitted generation.
    std::shared_ptr<const LiveClassRouting> routing;
    /// Identifies model slots with available providers for this submission.
    std::bitset<kLiveModelSlots> active;
  };

  /// Indexes optional rejection diagnostics by model slot.
  using SlotFailures = std::array<const char*, kLiveModelSlots>;

  /// Reports slot-wide failures separately from refusal of a single admitted class mapping.
  struct Settlement {
    /// Names the first rejection that invalidates every sibling crop of each affected slot.
    SlotFailures failed{};
    /// Explains disagreement with the admitted single-model catalog when routing is absent.
    const char* refusal{};
  };

  /// Reserve bounded staging metadata with optional custom page allocation and ordinary host
  /// storage by default.
  explicit LiveCandidateProduct(Storage storage = Storage::Host, Allocate allocation = nullptr);
  /// Release compact pages and shared mask custody with checked retirement for uncertain pinned
  /// reads.
  ~LiveCandidateProduct();
  /// Require explicit semantic copying so host views never alias another product's mutable pages.
  LiveCandidateProduct(const LiveCandidateProduct&) = delete;
  /// Prevent assignment from silently replacing storage still referenced by device work.
  LiveCandidateProduct& operator=(const LiveCandidateProduct&) = delete;
  /// Invalidate previous views while retaining page capacity, publishing an empty result only for a
  /// valid frame.
  void Reset(LiveFrameId = {}) noexcept;
  /// Reserve reusable count and compact plane bytes for one device output before issue.
  void ReserveReadback(const ml::runtime::AnalysisAnnotationStorage&);
  /// Size reusable pages for all supplied crops and reject an outstanding physical readback.
  void ReserveReadback(std::span<const ml::runtime::AnalysisAnnotationStorage>);
  /// Validate frame, crops and initialized planes, retaining mask ownership and borrowing device
  /// sources through copy completion.
  void PrepareDevice(LiveFrameId, std::uint32_t width, std::uint32_t height,
                     std::span<const ml::runtime::AnalysisAnnotationStorage>,
                     LiveMaskStorage masks = {}, Admission admission = {});
  /// Submit a prepared plan on a nonzero stream and settle all attempted work before reuse, even on
  /// a copy error.
  [[nodiscard]] CopySubmission EnqueueDeviceCopy(
      std::uintptr_t stream, DeviceCopy = nullptr,
      performance::AnalysisReadbackTotals* = nullptr) noexcept;
  /// Reserves one nullable failure explanation for each supported analysis crop.
  using CropFailures = std::array<const char*, ml::runtime::kMaximumAnalysisRegions>;
  /// After physical completion, validate counts and classes, trim rows and publish empty
  /// placeholders for every crop of a rejected model slot.
  Settlement CompleteDeviceCopy();
  /// Mark physical access complete after the caller settles the stream, allowing failed or stopped
  /// work to be discarded.
  void SettleDeviceCopy() noexcept;
  /// Copy a distinct ready product into independent host pages while sharing mask custody,
  /// preserving existing values if growth fails.
  void CopyFrom(const LiveCandidateProduct&);
  /// Copy a distinct ready product and rebind nonempty mask rows to equally ordered playback planes
  /// under supplied custody.
  void Detach(const LiveCandidateProduct&, std::span<const ml::runtime::AnalysisAnnotationStorage>,
              LiveMaskStorage);
  /// Read the frame identifier assigned to the current product.
  [[nodiscard]] LiveFrameId frame() const noexcept;
  /// Check whether the product may expose its host views, including an empty frame.
  [[nodiscard]] bool ready() const noexcept;
  /// Require publication and at least one submitted region.
  [[nodiscard]] bool analyzed() const noexcept;
  /// Borrow settled regions until the product changes or get an empty span before publication.
  [[nodiscard]] std::span<const LiveAnalysisRegion> regions() const noexcept;
  /// Report reusable compact host storage in bytes excluding retained masks.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept;

private:
  struct Impl;
  /// Owns unpublished plans, compact pages and published region views behind a stable address.
  std::unique_ptr<Impl> impl_;
};

/// Receives independently copied values or shares immutable results through a rendered frame.
class LiveAnalysisProduct final {
public:
  /// Selects how this receiver allocates its independent candidate pages.
  using Storage = LiveCandidateProduct::Storage;
  /// Provides optional custom storage for receiver-owned compact values.
  using Allocate = LiveCandidateProduct::Allocate;

  /// Create an unbound receiver with configurable fallback page storage.
  explicit LiveAnalysisProduct(Storage storage = Storage::Host, Allocate allocation = nullptr)
      : owned_(storage, allocation) {}

  /// Keep each receiver's internal view pointer associated with its own storage or explicit
  /// rendering.
  LiveAnalysisProduct(const LiveAnalysisProduct&) = delete;
  /// Require explicit copying to distinguish shared rendered values from independent host pages.
  LiveAnalysisProduct& operator=(const LiveAnalysisProduct&) = delete;
  /// Drop the rendering and switch to owned values, ready and empty for a valid supplied frame.
  void Reset(LiveFrameId = {}) noexcept;
  /// Share a rendering's immutable candidate product when possible or copy settled values into
  /// independent pages, rejecting self-copy.
  void CopyFrom(const LiveAnalysisProduct&);
  /// Borrow the bound detection completion or an empty shared pointer when no rendering is
  /// attached.
  [[nodiscard]] const std::shared_ptr<const LiveDetectionCompletion>& completion() const noexcept;
  /// Borrow rendered frame decisions or an empty shared pointer when unavailable.
  [[nodiscard]] const std::shared_ptr<const LiveFrameDecisions>& decisions() const noexcept;

  /// Return the identity of the currently selected candidate product.
  [[nodiscard]] LiveFrameId frame() const noexcept { return values_->frame(); }

  /// Check the selected product's publication state.
  [[nodiscard]] bool ready() const noexcept { return values_->ready(); }

  /// Report whether the selected product published a nonempty set of submitted crops.
  [[nodiscard]] bool analyzed() const noexcept { return values_->analyzed(); }

  /// Borrow published crop views until the receiver changes or is destroyed.
  [[nodiscard]] std::span<const LiveAnalysisRegion> regions() const noexcept {
    return values_->regions();
  }

  /// Return the selected product's compact page capacity in bytes.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept { return values_->capacity_bytes(); }

private:
  /// Require final decisions for the exact completed frame before sharing its immutable candidates.
  void Bind(std::shared_ptr<const LiveAnalyzedInput>);
  /// Provides reusable compact storage when no shared product is selected.
  LiveCandidateProduct owned_;
  /// Borrows either local storage or the candidate product retained by the rendering.
  const LiveCandidateProduct* values_ = &owned_;
  /// Keeps shared values, clean source pixels and corresponding decisions alive.
  std::shared_ptr<const LiveAnalyzedInput> rendering_;
  friend class LiveCompositor;
  friend class LiveHeldRenderer;
  friend struct test_support::LiveAnalysisFixture;
};
}  // namespace mmltk::backend::media::live
