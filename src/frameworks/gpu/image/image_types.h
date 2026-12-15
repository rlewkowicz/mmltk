#pragma once
#include <cuda.h>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <functional>
#include "src/frameworks/gpu/image/image_geometry.h"
namespace mmltk::frameworks::gpu {
struct ImageStreamSettlement final {
 bool completion_reached = false;
 std::exception_ptr failure{};
};
struct ImageStorageFootprint final {
 std::size_t device_bytes = 0U;
 std::size_t pinned_bytes = 0U;
 std::size_t preimage_reserved_bytes = 0U;  // Shares the persistent source pool.
 std::size_t patch_resident_bytes = 0U;     // Extra VMM residency included in device_bytes.
};
[[nodiscard]] std::uint64_t next_image_allocation_identity();
enum class ImageFormat : std::uint8_t { Rgba8, Bgr8, Rgb8, PlanarRgb, PlanarBgr };
enum class ImagePlaneKind : std::uint8_t { Clean, Semantic };
enum class ImagePlanePreservation : std::uint8_t { All, Clean };
enum class ImageSubmission : std::uint8_t { Complete, Enqueue };
struct ImagePlaneDescriptor final {
 ImagePlaneKind kind = ImagePlaneKind::Clean;
 ImageFormat format = ImageFormat::Rgba8;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 std::size_t pitch_bytes = 0U;
 std::size_t plane_bytes{};
 std::size_t available_bytes{};
 SourceChannels requested_order=SourceChannels::Rgb;
 [[nodiscard]] constexpr unsigned stored_component(unsigned index) const noexcept {
  const bool bgr=format==ImageFormat::Bgr8 || format==ImageFormat::PlanarBgr;
  return index>=3U || bgr==(requested_order==SourceChannels::Bgr) ? index : 2U-index;
 }
#if defined(__CUDACC__)
 __device__ std::uint8_t channel(const void* source, std::uint32_t x, std::uint32_t y, unsigned component) const noexcept {
  const auto* row = static_cast<const std::uint8_t*>(source) + y * pitch_bytes;
  if (format == ImageFormat::Rgba8) return row[4ULL*x+component];
  if (component == 3U) return 255U;
  const auto index = format == ImageFormat::Bgr8 || format == ImageFormat::PlanarBgr ? 2U-component : component;
  return plane_bytes ? row[index*plane_bytes+x] : row[3ULL*x+index];
 }
#endif
 [[nodiscard]] constexpr std::size_t row_bytes() const noexcept { return static_cast<std::size_t>(width)*(format==ImageFormat::Rgba8 ? 4U : format==ImageFormat::Rgb8 || format==ImageFormat::Bgr8 ? 3U : 1U); }
 [[nodiscard]] constexpr bool valid() const noexcept {
  const bool known=format==ImageFormat::Rgba8 || format==ImageFormat::Rgb8 || format==ImageFormat::Bgr8 ||
   format==ImageFormat::PlanarRgb || format==ImageFormat::PlanarBgr;
  if ((requested_order!=SourceChannels::Rgb && requested_order!=SourceChannels::Bgr) || !height || pitch_bytes < row_bytes() || !pitch_bytes || height > SIZE_MAX / pitch_bytes) return false;
  const auto span = (height-1U)*pitch_bytes + row_bytes();
  const bool planar = format==ImageFormat::PlanarRgb || format==ImageFormat::PlanarBgr;
  if (planar ? plane_bytes < span || available_bytes < span || plane_bytes > (available_bytes-span)/2U
             : plane_bytes || (available_bytes && available_bytes < span)) return false;
  return ((kind==ImagePlaneKind::Clean && known) || (kind==ImagePlaneKind::Semantic && format==ImageFormat::Rgba8)) && width != 0U && height != 0U && pitch_bytes >= row_bytes();
 }
 constexpr bool operator==(const ImagePlaneDescriptor&) const noexcept = default;
};
struct ImageAllocation final {
 std::uint64_t identity = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 std::uint64_t owner = 0U;
 constexpr bool operator==(const ImageAllocation&) const noexcept = default;
};
struct ImagePlaneView final {
 CUdeviceptr data = 0U;
 ImagePlaneDescriptor descriptor{};
 // Physical storage identity survives logical extent/revision changes and
 // changes even when an allocator reuses the same device address.
 ImageAllocation allocation{};
 [[nodiscard]] constexpr bool valid() const noexcept { return data != 0U && descriptor.valid(); }
};
struct DmaImageRead;
struct ImagePreimage;
class DeviceDmaPool;
struct ImageReadReceipt final {
 std::uint64_t revision{},allocation{},output_bytes{};
 bool sampled{},edited{};
 std::uint64_t composition_ns{},device_incarnation{},transfer{};
 std::uint64_t sampled_epoch{},sampled_generation{},sampled_revision{},publication{};
 std::uint32_t sampled_slot{},sampled_offset{},sampled_span{};
 bool submission{};
};
enum class ImagePixelTransfer : std::uint8_t { Snapshot, Restore, InPlace, Output };
// Observations carry only scalar correlation, never a physical lease. A
// missing stream duration is distinct from a completed zero-byte operation.
struct ImageTransferSample {
 std::uint64_t revision{},started{},completed{},gpu_ns{},read_bytes{},write_bytes{};
 ImagePixelTransfer operation{};
 std::uint32_t reserved_root{},secondary_resident{},events_created{};
};
struct ImageTransferProbe {
 std::uint64_t session{},ordinal{},origin_ns{},revision{};
 void (*record)(const ImageTransferProbe&,ImageTransferSample) noexcept{};
};
// Clean data remains in the physical pool. The optional drawing layer is
// separately owned and may be finished by the exclusive receiver submission.
struct ImageSourceBinding final {
 std::shared_ptr<const DmaImageRead> read;
 SourceImageView view{};
 std::shared_ptr<void> layer;
 ImagePlaneView semantic{};
 void (*convert)(ImagePlaneView,ImagePlaneView,std::uintptr_t){};
 void (*compose)(ImagePlaneView,ImagePlaneView,ImagePlaneView,std::uintptr_t){};
 bool transparent{};
 std::shared_ptr<const std::function<void(ImageReadReceipt)>> release_observer;
 std::shared_ptr<const ImagePreimage> preimage;
 SourceChannels requested_order=SourceChannels::Rgb;
 ImageTransferProbe probe{};
 void (*observe_transfer)(ImagePixelTransfer,std::size_t,std::uint32_t,std::uintptr_t,bool begin) noexcept{};
 [[nodiscard]] bool typed() const noexcept {return read || preimage;}
 [[nodiscard]] DeviceDmaPool* pool() const noexcept;
 [[nodiscard]] std::uint32_t extent_bytes() const noexcept;
 [[nodiscard]] ImagePlaneView clean() const noexcept;
 [[nodiscard]] bool sampleable() const noexcept;
 [[nodiscard]] bool valid() const noexcept;
};
enum class ImageCopyPath : std::uint8_t {
 SameDevice,
 Peer,
 PinnedStaging,
 Conversion,
 Retained,
};
enum class DeviceContextMode : std::uint8_t {
 Isolated,
 PrimaryInterop,
};
}  // namespace mmltk::frameworks::gpu
