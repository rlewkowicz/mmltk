#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include "image_geometry.h"
#include "image_types.h"
#if !defined(__CUDACC__)
#include "mmltk/frameworks/reflection/materializer.h"
#endif
namespace mmltk::frameworks::gpu {
struct DmaImageRead;
class CaptureRead;
struct ImagePreimage;
class DeviceDmaPool;

/// Describe one workspace submission or read settlement without retaining physical storage.
struct ImageReadReceipt final {
  /// Image product revision observed by the workspace.
  std::uint64_t revision{};
  /// Physical workspace allocation identity.
  std::uint64_t allocation{};
  /// Size of the output allocation in bytes.
  std::uint64_t output_bytes{};
  /// Whether the read used a retained DMA source.
  bool sampled{};
  /// Whether the sampled content included an edit.
  bool edited{};
  /// Steady-clock timestamp in nanoseconds when observed composition became available.
  std::uint64_t composition_ns{};
  /// Device generation associated with this workspace allocation.
  std::uint64_t device_incarnation{};
  /// Transfer identifier supplied by the reader.
  std::uint64_t transfer{};
  /// Epoch of the sampled DMA ticket.
  std::uint64_t sampled_epoch{};
  /// Slot generation captured by the source lease.
  std::uint64_t sampled_generation{};
  /// Published source revision held by the DMA grant.
  std::uint64_t sampled_revision{};
  /// Publication identifier supplied with this observation.
  std::uint64_t publication{};
  /// DMA slot index retained for sampling.
  std::uint32_t sampled_slot{};
  /// Byte offset of the sampled view including the grant's displacement.
  std::uint32_t sampled_offset{};
  /// Covered bytes through the last sampled pixel including intervening pitch gaps.
  std::uint32_t sampled_span{};
  /// Distinguish a submission observation from a release receipt.
  bool submission{};
  /// Indicate a peer-device sampling route.
  bool peer{};
};

/// Share a callback receiving scalar observations without extending the physical read.
using ImageReadObserver = std::shared_ptr<const std::function<void(ImageReadReceipt)>>;
#if !defined(__CUDACC__)
/// Expose the receipt's direct fields in declaration order for compile-time projection.
inline constexpr auto kImageReadReceiptMembers =
    reflection::materialize<ImageReadReceipt>([]<class, class Fields>() consteval {
      static_assert(Fields::bases.empty());
      return Fields::members;
    });
#endif
/// Identify the image operation represented by a transfer sample.
enum class ImagePixelTransfer : std::uint8_t {
  /// Save original pixels before editing them.
  Snapshot,
  /// Copy saved pixels back into the original image.
  Restore,
  /// Modify pixels directly in their source storage.
  InPlace,
  /// Compose or convert pixels into a display destination.
  Output
};

/// Correlate transfer timing, logical byte counts and physical storage costs. Scalar observations
/// carry no lease. A missing duration differs from a completed zero-byte transfer.
struct ImageTransferSample {
  /// Product revision supplied by the recording probe.
  std::uint64_t revision{};
  /// Host steady-clock timestamp in nanoseconds at transfer start.
  std::uint64_t started{};
  /// Host completion timestamp in nanoseconds, zero when settlement was unconfirmed.
  std::uint64_t completed{};
  /// Positive CUDA event duration converted to nanoseconds when available.
  std::uint64_t gpu_ns{};
  /// Logical number of source bytes read by this operation.
  std::uint64_t read_bytes{};
  /// Logical number of destination bytes written.
  std::uint64_t write_bytes{};
  /// Pixel operation associated with these measurements.
  ImagePixelTransfer operation{};
  /// Padded bytes reserved by the root DMA grant.
  std::uint32_t reserved_root{};
  /// Additional resident bytes used by secondary patch storage.
  std::uint32_t secondary_resident{};
  /// Number of new CUDA timing events allocated for this measurement.
  std::uint32_t events_created{};
};

/// Optional measurement callback and scalar identity of the originating frame.
struct ImageTransferProbe {
  /// Capture session associated with the observed transfer.
  std::uint64_t session{};
  /// Frame sequence number within the capture session.
  std::uint64_t ordinal{};
  /// Monotonic source timestamp in nanoseconds selecting the measurement window.
  std::uint64_t origin_ns{};
  /// Revision copied into each transfer sample.
  std::uint64_t revision{};
  /// Nonthrowing recorder, with null disabling event measurement.
  void (*record)(const ImageTransferProbe&, ImageTransferSample) noexcept {};
};

/// Bind a retained source or saved preimage to a validated view and optional drawing layer.
struct ImageSourceBinding final {
  /// Retain a DMA read of the source, which may contain presentation edits.
  std::shared_ptr<const DmaImageRead> read;
  /// Source-relative layout and byte range of the requested crop.
  SourceImageView view{};
  /// Owner retaining the optional semantic drawing storage.
  std::shared_ptr<void> layer{};
  /// Distinct RGBA overlay matching the clean plane's dimensions when present.
  ImagePlaneView semantic{};
  /// Required operation converting the clean view into an output on the supplied stream.
  void (*convert)(ImagePlaneView, ImagePlaneView, std::uintptr_t){};
  /// Optional operation combining source pixels and semantic content on a stream.
  void (*compose)(ImagePlaneView, ImagePlaneView, ImagePlaneView, std::uintptr_t){};
  /// Signal that the semantic layer contributes no visible pixels.
  bool transparent{};
  /// Optional recipient of read submission and release measurements.
  ImageReadObserver release_observer{};
  /// Keep the associated capture qualification alive while this source is retained.
  std::shared_ptr<CaptureRead> qualification{};
  /// Retain saved clean pixels as an alternative to a live DMA read.
  std::shared_ptr<const ImagePreimage> preimage{};
  /// Component order requested by consumers, RGB by default.
  SourceChannels requested_order = SourceChannels::Rgb;
  /// Optional frame correlation and measurements for pixel operations.
  ImageTransferProbe probe{};
  /// Observe transfer boundaries with operation, row bytes, height, stream and begin flag.
  void (*observe_transfer)(ImagePixelTransfer, std::size_t, std::uint32_t, std::uintptr_t,
                           bool begin) noexcept {};

  /// Report whether either source representation is present before layout validation.
  [[nodiscard]] bool typed() const noexcept { return read || preimage; }

  /// Borrow the owning DMA pool when a live read or preimage supplies one.
  [[nodiscard]] DeviceDmaPool* pool() const noexcept;
  /// Return useful bytes in the original grant, or zero without a source.
  [[nodiscard]] std::uint32_t extent_bytes() const noexcept;
  /// Derive the clean plane for an exact supported crop or return an empty view.
  [[nodiscard]] ImagePlaneView clean() const noexcept;

  /// Validated sampling coverage relative to the original source grant.
  struct SamplingRange {
    /// Pixel region relative to the root view's origin.
    ImageRegion crop{};
    /// Byte span covering all sampled rows and planes including internal gaps.
    std::uint32_t bytes{};
  };

  /// Validate a single clean source and its optional overlay, writing the checked plane only on
  /// success.
  [[nodiscard]] bool valid(ImagePlaneView* checked = nullptr) const noexcept;
  /// Require a direct full-slot DMA grant with initialized coverage for aligned graphics sampling.
  [[nodiscard]] bool sampleable(SamplingRange* checked = nullptr) const noexcept;
};
}  // namespace mmltk::frameworks::gpu
