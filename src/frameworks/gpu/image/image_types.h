#pragma once
#include <cuda.h>
#include <cstddef>
#include <cstdint>
#include <exception>
namespace mmltk::frameworks::gpu {
struct ImageStreamSettlement final {
 bool completion_reached = false;
 std::exception_ptr failure{};
};
struct ImageStorageFootprint final {
 std::size_t device_bytes = 0U;
 std::size_t pinned_bytes = 0U;
};
[[nodiscard]] std::uint64_t next_image_allocation_identity();
// Source storage is independent of the Firefox-owned RGBA display descriptor.
enum class SourceLayout : std::uint8_t { Packed, Planar, Nv12, Numeric, Packet };
enum class SourceChannels : std::uint8_t { Rgb, Bgr, Yuv, Scalar };
enum class SourceElement : std::uint8_t { U8 = 1, U16 = 2, F32 = 4, F64 = 8, I32 = 12, I64 = 16 };
struct SourceImageLayout final {
 SourceLayout layout{};
 SourceChannels channels{};
 SourceElement element = SourceElement::U8;
 std::uint32_t width{}, height{}, row_bytes{}, plane_bytes{};
 std::uint32_t origin_x{}, origin_y{};
 [[nodiscard]] constexpr std::uint32_t element_bytes() const noexcept {
  switch (element) {
   case SourceElement::U8: return 1;
   case SourceElement::U16: return 2;
   case SourceElement::I32:
   case SourceElement::F32: return 4;
   case SourceElement::I64:
   case SourceElement::F64: return 8;
  }
  return 0;
 }
 constexpr bool operator==(const SourceImageLayout&) const noexcept = default;
};
enum class ImageFormat : std::uint8_t { Rgba8 };
enum class ImagePlaneKind : std::uint8_t { Clean, Semantic };
enum class ImagePlanePreservation : std::uint8_t { All, Clean };
enum class ImageSubmission : std::uint8_t { Complete, Enqueue };
struct ImagePlaneDescriptor final {
 ImagePlaneKind kind = ImagePlaneKind::Clean;
 ImageFormat format = ImageFormat::Rgba8;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 std::size_t pitch_bytes = 0U;
 [[nodiscard]] constexpr std::size_t row_bytes() const noexcept { return static_cast<std::size_t>(width) * 4U; }
 [[nodiscard]] constexpr bool valid() const noexcept {
  return (kind == ImagePlaneKind::Clean || kind == ImagePlaneKind::Semantic) && format == ImageFormat::Rgba8 && width != 0U && height != 0U && pitch_bytes >= row_bytes();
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
enum class ImageCopyPath : std::uint8_t {
 SameDevice,
 Peer,
 PinnedStaging,
};
enum class DeviceContextMode : std::uint8_t {
 Isolated,
 PrimaryInterop,
};
}  // namespace mmltk::frameworks::gpu
