#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/image/image_types.h"
#if !defined(__CUDACC__)
#include "mmltk/frameworks/reflection/materializer.h"
#endif
namespace mmltk::frameworks::gpu {
struct DmaImageRead;
class CaptureRead;
struct ImagePreimage;
class DeviceDmaPool;
struct ImageReadReceipt final {
 std::uint64_t revision{}, allocation{}, output_bytes{};
 bool sampled{}, edited{};
 std::uint64_t composition_ns{}, device_incarnation{}, transfer{};
 std::uint64_t sampled_epoch{}, sampled_generation{}, sampled_revision{}, publication{};
 std::uint32_t sampled_slot{}, sampled_offset{}, sampled_span{};
 bool submission{}, peer{};
};
using ImageReadObserver = std::shared_ptr<const std::function<void(ImageReadReceipt)>>;
#if !defined(__CUDACC__)
// Only the scalar receipt participates in structural projection.
inline constexpr auto kImageReadReceiptMembers = reflection::materialize<ImageReadReceipt>([]<class, class Fields>() consteval {
 static_assert(Fields::bases.empty());
 return Fields::members;
});
#endif
enum class ImagePixelTransfer : std::uint8_t { Snapshot, Restore, InPlace, Output };
// Observations carry only scalar correlation, never a physical lease. A
// missing stream duration is distinct from a completed zero-byte operation.
struct ImageTransferSample {
 std::uint64_t revision{}, started{}, completed{}, gpu_ns{}, read_bytes{}, write_bytes{};
 ImagePixelTransfer operation{};
 std::uint32_t reserved_root{}, secondary_resident{}, events_created{};
};
struct ImageTransferProbe {
 std::uint64_t session{}, ordinal{}, origin_ns{}, revision{};
 void (*record)(const ImageTransferProbe&, ImageTransferSample) noexcept {};
};
// Clean data remains in the physical pool. The optional drawing layer is
// separately owned and may be finished by the exclusive receiver submission.
struct ImageSourceBinding final {
 std::shared_ptr<const DmaImageRead> read;
 SourceImageView view{};
 std::shared_ptr<void> layer{};
 ImagePlaneView semantic{};
 void (*convert)(ImagePlaneView, ImagePlaneView, std::uintptr_t){};
 void (*compose)(ImagePlaneView, ImagePlaneView, ImagePlaneView, std::uintptr_t){};
 bool transparent{};
 ImageReadObserver release_observer{};
 std::shared_ptr<CaptureRead> qualification{};
 std::shared_ptr<const ImagePreimage> preimage{};
 SourceChannels requested_order = SourceChannels::Rgb;
 ImageTransferProbe probe{};
 void (*observe_transfer)(ImagePixelTransfer, std::size_t, std::uint32_t, std::uintptr_t, bool begin) noexcept {};
 [[nodiscard]] bool typed() const noexcept { return read || preimage; }
 [[nodiscard]] DeviceDmaPool* pool() const noexcept;
 [[nodiscard]] std::uint32_t extent_bytes() const noexcept;
 [[nodiscard]] ImagePlaneView clean() const noexcept;
 struct SamplingRange {
  ImageRegion crop{};
  std::uint32_t bytes{};
 };
 // Only write checked outputs when all admission conditions hold.
 [[nodiscard]] bool valid(ImagePlaneView* checked = nullptr) const noexcept;
 [[nodiscard]] bool sampleable(SamplingRange* checked = nullptr) const noexcept;
};
}  // namespace mmltk::frameworks::gpu
