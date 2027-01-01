#pragma once
#include <cuda.h>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include "common/types/cuda_qualifiers.h"
#include "image_geometry.h"

namespace mmltk::frameworks::gpu {
/// Track physical stream completion independently from operation success.
struct ImageStreamSettlement final {
  /// All work covered by this result reached a confirmed completion boundary.
  bool completion_reached = false;
  /// Exception from execution or settlement, possibly present despite physical completion.
  std::exception_ptr failure{};
  /// Require completion of both results and retain their failures in order.
  void Join(const ImageStreamSettlement&) noexcept;
};

/// Account for device, staging and edit-history storage held by image resources.
struct ImageStorageFootprint final {
  /// Total resident device bytes including additional virtual-memory patch residency.
  std::size_t device_bytes = 0U;
  /// Host bytes retained in pinned staging allocations.
  std::size_t pinned_bytes = 0U;
  /// Preimage bytes reserved within the persistent source pool.
  std::size_t preimage_reserved_bytes = 0U;
  /// Resident patch bytes already included in the device total.
  std::size_t patch_resident_bytes = 0U;
};

/// Issue a process-wide nonzero allocation identifier or throw before exhaustion.
[[nodiscard]] std::uint64_t next_image_allocation_identity();
/// Byte layout and component order for an image plane.
enum class ImageFormat : std::uint8_t {
  /// Interleaved red, green, blue and alpha bytes.
  Rgba8,
  /// Packed blue, green and red bytes.
  Bgr8,
  /// Packed red, green and blue bytes.
  Rgb8,
  /// Separate red, green and blue byte planes in that order.
  PlanarRgb,
  /// Separate blue, green and red byte planes in that order.
  PlanarBgr
};
/// Distinguish source image content from its semantic overlay.
enum class ImagePlaneKind : std::uint8_t {
  /// Primary image pixels without semantic decoration.
  Clean,
  /// RGBA overlay associated with the clean image.
  Semantic
};
/// Choose the planes carried forward from a baseline.
enum class ImagePlanePreservation : std::uint8_t {
  /// Preserve every available baseline plane.
  All,
  /// Carry forward only clean image content.
  Clean
};
/// Select the caller's synchronization responsibility for submitted image work.
enum class ImageSubmission : std::uint8_t {
  /// Wait for stream completion before returning.
  Complete,
  /// Leave submitted work pending for explicit settlement by the owner.
  Enqueue
};

/// Describe logical pixels, byte strides and available storage for one device image.
struct ImagePlaneDescriptor final {
  /// Role of the pixels in a combined image product.
  ImagePlaneKind kind = ImagePlaneKind::Clean;
  /// Physical component encoding, initially interleaved RGBA.
  ImageFormat format = ImageFormat::Rgba8;
  /// Number of active pixel columns.
  std::uint32_t width = 0U;
  /// Number of active pixel rows.
  std::uint32_t height = 0U;
  /// Byte distance between neighboring row starts.
  std::size_t pitch_bytes = 0U;
  /// Stride in bytes between planar components, zero for packed formats.
  std::size_t plane_bytes{};
  /// Accessible storage size in bytes, optional only for packed pixels.
  std::size_t available_bytes{};
  /// Logical RGB or BGR order requested when mapping stored components.
  SourceChannels requested_order = SourceChannels::Rgb;

  /// Map packed or planar RGB and BGR byte layouts to image formats, rejecting other combinations.
  [[nodiscard]] static constexpr std::optional<ImageFormat> u8_format(
      SourceLayout layout, SourceChannels channels) noexcept {
    if (channels != SourceChannels::Rgb && channels != SourceChannels::Bgr)
      return {};
    const bool bgr = channels == SourceChannels::Bgr;
    if (layout == SourceLayout::Packed)
      return bgr ? ImageFormat::Bgr8 : ImageFormat::Rgb8;
    if (layout == SourceLayout::Planar)
      return bgr ? ImageFormat::PlanarBgr : ImageFormat::PlanarRgb;
    return {};
  }

  /// Identify formats with separate component planes.
  [[nodiscard]] MMLTK_HOST_DEVICE constexpr bool planar() const noexcept {
    return format == ImageFormat::PlanarRgb || format == ImageFormat::PlanarBgr;
  }

  /// Return the byte step between adjacent pixels in a row, zero for unsupported formats.
  [[nodiscard]] MMLTK_HOST_DEVICE constexpr unsigned pixel_stride() const noexcept {
    if (format == ImageFormat::Rgba8)
      return 4U;
    if (format == ImageFormat::Rgb8 || format == ImageFormat::Bgr8)
      return 3U;
    return planar() ? 1U : 0U;
  }

  /// Compute a pixel's byte offset within the first plane without bounds checking.
  [[nodiscard]] MMLTK_HOST_DEVICE constexpr std::size_t pixel_offset(std::size_t x,
                                                                     std::size_t y) const noexcept {
    return y * pitch_bytes + x * pixel_stride();
  }

  /// Map an RGB component index to physical storage order, leaving alpha unchanged.
  [[nodiscard]] MMLTK_HOST_DEVICE constexpr unsigned rgb_component(unsigned index) const noexcept {
    return index < 3U && (format == ImageFormat::Bgr8 || format == ImageFormat::PlanarBgr)
               ? 2U - index
               : index;
  }

  /// Map a requested component through both logical and physical channel order.
  [[nodiscard]] constexpr unsigned stored_component(unsigned index) const noexcept {
    return rgb_component(index < 3U && requested_order == SourceChannels::Bgr ? 2U - index : index);
  }

  /// Read a logical RGB or alpha component at unchecked coordinates. Missing alpha yields 255.
  [[nodiscard]] MMLTK_HOST_DEVICE std::uint8_t channel(const void* source, std::uint32_t x,
                                                       std::uint32_t y,
                                                       unsigned component) const noexcept {
    if (component == 3U && format != ImageFormat::Rgba8)
      return 255U;
    const auto index = rgb_component(component);
    return static_cast<const std::uint8_t*>(
        source)[pixel_offset(x, y) + index * (planar() ? plane_bytes : 1U)];
  }

  /// Count active bytes in one row of the first plane, excluding pitch padding.
  [[nodiscard]] constexpr std::size_t row_bytes() const noexcept {
    return static_cast<std::size_t>(width) * pixel_stride();
  }

  /// Validate extents, strides, channel order and accessible storage, requiring RGBA for semantic
  /// overlays.
  [[nodiscard]] constexpr bool valid() const noexcept {
    if (!width || !height || !pixel_stride() || pitch_bytes < row_bytes() ||
        height > SIZE_MAX / pitch_bytes)
      return false;
    if (requested_order != SourceChannels::Rgb && requested_order != SourceChannels::Bgr)
      return false;
    const auto span = (height - 1U) * pitch_bytes + row_bytes();
    if (planar() ? plane_bytes < span || available_bytes < span ||
                       plane_bytes > (available_bytes - span) / 2U
                 : plane_bytes || (available_bytes && available_bytes < span))
      return false;
    return kind == ImagePlaneKind::Clean ||
           (kind == ImagePlaneKind::Semantic && format == ImageFormat::Rgba8);
  }

  /// Compare all addressing and interpretation fields.
  constexpr bool operator==(const ImagePlaneDescriptor&) const noexcept = default;
};

/// Track physical storage identity and capacity independently of logical image revisions.
struct ImageAllocation final {
  /// Nonzero allocation token distinguishing reuse of the same device address.
  std::uint64_t identity = 0U;
  /// Allocated pixel width before logical cropping.
  std::uint32_t width = 0U;
  /// Allocated pixel height available to later revisions.
  std::uint32_t height = 0U;
  /// Stable owning buffer identity used alongside content revisions.
  std::uint64_t owner = 0U;
  /// Compare physical identity, dimensions and owner.
  constexpr bool operator==(const ImageAllocation&) const noexcept = default;
};

/// Nonowning device address with logical layout and physical storage identity.
struct ImagePlaneView final {
  /// Starting CUDA address of the accessible plane.
  CUdeviceptr data = 0U;
  /// Logical extent and addressing rules for the referenced pixels.
  ImagePlaneDescriptor descriptor{};
  /// Retained identity that distinguishes physical replacement from a revision change.
  ImageAllocation allocation{};

  /// Require a nonzero device address and a valid descriptor.
  [[nodiscard]] constexpr bool valid() const noexcept { return data != 0U && descriptor.valid(); }
};
/// Record how one destination plane obtained its contents.
enum class ImageCopyPath : std::uint8_t {
  /// Transfer pixels between allocations on one device.
  SameDevice,
  /// Copy directly between peer-accessible devices.
  Peer,
  /// Route the transfer through pinned host memory.
  PinnedStaging,
  /// Produce destination pixels through format conversion.
  Conversion,
  /// Retain the incoming typed clean plane without copying its pixels.
  Retained,
};
/// Choose how an image owner acquires its CUDA context.
enum class DeviceContextMode : std::uint8_t {
  /// Create a separate driver context for this owner.
  Isolated,
  /// Retain the device primary context for shared graphics or runtime interoperability.
  PrimaryInterop,
};
}  // namespace mmltk::frameworks::gpu
