#pragma once
#include <cstdint>
#include <cstddef>
#include <memory>
#include <span>
#if !defined(__CUDACC__)
#include "frameworks/reflection/reflected_field_policy.h"
#endif
/// Provide model-independent RGB conversion, resize planning and perceptual downscaling.
namespace mmltk::backend::imaging::resample {
/// Specify channel packing, sample type and alpha interpretation for an image view.
enum class RgbPixelFormat : std::uint8_t {
  /// Store red, green and blue consecutively as three sRGB bytes per pixel.
  RGB8,
  /// Append a straight alpha byte to each packed sRGB triple.
  RGBA8,
  /// Store unit sRGB floats in separate red, green and blue planes before model normalization.
  PlanarUnitSrgbF32
};

/// Describe logical pixels with byte strides and capacity, keeping row padding outside pixel
/// operations. Float-aligned RGB planes contain unit sRGB values. RGBA uses straight alpha.
struct RgbImageLayout {
  /// Positive count of active pixel columns per row.
  std::uint32_t width = 0;
  /// Positive number of rows per image plane.
  std::uint32_t height = 0;
  /// Byte distance between successive row starts, at least one active row and float-aligned for
  /// planes.
  std::size_t row_stride_bytes = 0;
  /// Byte separation of nonoverlapping aligned float planes, zero for packed pixels.
  std::size_t plane_stride_bytes = 0;
  /// Accessible bytes from the view base through at least the last active sample.
  std::size_t capacity_bytes = 0;
  /// Encoding that determines active row width and plane count.
  RgbPixelFormat format = RgbPixelFormat::RGB8;
};

/// Borrow readable image storage with a by-value layout.
struct RgbConstImageView {
  /// Address of the first source sample, kept readable through the operation.
  const void* data = nullptr;
  /// Source dimensions, format, byte strides and available storage.
  RgbImageLayout layout{};
};

/// Borrow a writable image region while keeping its storage under caller ownership.
struct RgbMutableImageView {
  /// Address of the first output sample, kept writable through completion.
  void* data = nullptr;
  /// Target geometry and byte bounds used to limit writes.
  RgbImageLayout layout{};
};
/// Choose how image content occupies the target canvas.
enum class ImageResizeMode : std::uint8_t {
  /// Scale each axis independently to cover the entire target.
  Stretch,
  /// Preserve aspect ratio within pixel rounding and center content inside the target.
  Letterbox
};
/// Choose native filtering or a CPU Torch bilinear variant for float output.
enum class RgbResizeMethod : std::uint8_t {
  /// Use AVIR or the enabled perceptual downscaler, preserving byte quantization for RGB8.
  Native,
  /// Resize in floating point using ATen bilinear sampling with unaligned corners.
  TorchBilinear,
  /// Use the antialiased ATen bilinear operator on floating-point samples.
  TorchBilinearAntialias
};
/// Fill the canvas independently along each axis unless requested otherwise.
inline constexpr ImageResizeMode kDefaultResizeMode = ImageResizeMode::Stretch;
/// Select native resampling unless a Torch method is explicitly requested.
inline constexpr RgbResizeMethod kDefaultResizeMethod = RgbResizeMethod::Native;
/// Leave perceptual filtering disabled for ordinary resize calls unless enabled.
inline constexpr bool kDefaultPerceptualDownscale = false;
/// Identify the operation selected after computing the active content dimensions.
enum class RgbResizePath : std::uint8_t {
  /// Skip spatial filtering when the content size already matches the source.
  Identity,
  /// Filter a whole number of source pixels per output cell on both axes.
  PerceptualInteger,
  /// Filter using partial edge weights when an axis has a nonintegral reduction ratio.
  PerceptualFractional,
  /// Resample packed RGB bytes with AVIR, including native enlargement.
  Avir,
  /// Compute unquantized output planes with the selected tensor operator.
  Torch
};
#if !defined(__CUDACC__)
MMLTK_REFLECT_ENUM(ImageResizeMode)
MMLTK_REFLECT_ENUM(RgbResizeMethod)
MMLTK_REFLECT_ENUM(RgbResizePath)
#endif
/// Locate the scaled content rectangle in target pixel coordinates.
struct ImageResizeGeometry {
  /// Number of output columns occupied by image content.
  std::uint32_t resized_width = 0;
  /// Number of output rows occupied by image content.
  std::uint32_t resized_height = 0;
  /// Columns of left padding before the first output pixel.
  std::uint32_t offset_x = 0;
  /// Rows of top padding before the first output scan line.
  std::uint32_t offset_y = 0;
};

/// Compute stretch or centered letterbox geometry, rejecting zero dimensions and unknown modes.
[[nodiscard]] ImageResizeGeometry compute_image_resize_geometry(std::uint32_t source_width,
                                                                std::uint32_t source_height,
                                                                std::uint32_t target_width,
                                                                std::uint32_t target_height,
                                                                ImageResizeMode mode);
/// Split tightly packed RGB bytes into contiguous unit float planes, rejecting null buffers or
/// invalid extents.
void rgb_hwc_u8_to_nchw_f32(const std::uint8_t* source, float* destination, std::uint32_t width,
                            std::uint32_t height);
/// Place packed RGB as unit float planes at the requested pixel offsets, clearing padding and
/// rejecting out-of-bounds placement.
void letterboxed_rgb_hwc_u8_to_nchw_f32(const std::uint8_t* source, float* destination,
                                        std::uint32_t source_width, std::uint32_t source_height,
                                        std::uint32_t destination_width,
                                        std::uint32_t destination_height, std::uint32_t offset_x,
                                        std::uint32_t offset_y);

/// Allocate parallelism across independent images while keeping each resize single-threaded.
struct ResizeWorkerPlan {
  /// Number of images that may be processed concurrently, at least one.
  int image_workers = 1;
  /// One thread per image to avoid nested resize parallelism.
  int resize_threads_per_image = 1;
};

/// Assign the available workers to images with a minimum of one regardless of the resize mix.
ResizeWorkerPlan plan_rgb_resize_workers(int total_workers, bool any_resize, bool any_downscale);

/// Capture the checked geometry and filtering decision from which all workspace sizes follow.
class RgbResizeWorkspacePlan final {
public:
  /// Return the concrete execution route, including the no-filter case.
  [[nodiscard]] RgbResizePath path() const noexcept { return path_; }

  /// Return the selected method even when the content size permits an identity operation.
  [[nodiscard]] RgbResizeMethod method() const noexcept { return method_; }

  /// Compute required caller workspace bytes with alignment padding and overflow checks.
  [[nodiscard]] std::size_t bytes() const;

  /// Return the additional byte allowance for tensor-library temporaries outside supplied storage.
  [[nodiscard]] std::size_t opaque_bytes() const noexcept { return opaque_bytes_; }

private:
  friend class RgbImageResizer;
  /// Start an identity plan for completion by the resizer factory.
  RgbResizeWorkspacePlan() = default;
  /// Workspace bytes charged for AVIR filter and queue allocations.
  std::size_t avir_bytes = 0;
  /// Packed RGB bytes reserved for intermediate AVIR output.
  std::size_t byte_output_bytes = 0;
  /// Aligned bytes reserved for footprints, rolling statistics and optional alpha rows.
  std::size_t perceptual_bytes = 0;
  /// Combined byte extent of the tensor operator's source and destination planes.
  std::size_t torch_bytes = 0;
  /// Estimated internal tensor storage in bytes, tracked separately from supplied space.
  std::size_t opaque_bytes_ = 0;
  /// Input column count required to reuse this plan.
  std::uint32_t source_width = 0;
  /// Input row count required to reuse this plan.
  std::uint32_t source_height = 0;
  /// Full output canvas width in pixels including any side margins.
  std::uint32_t target_width = 0;
  /// Full output canvas height in pixels including any top and bottom margins.
  std::uint32_t target_height = 0;
  /// Active scaled dimensions and offsets within the requested canvas.
  ImageResizeGeometry geometry{};
  /// Placement rule retained for exact plan matching.
  ImageResizeMode mode = kDefaultResizeMode;
  /// Expected source encoding used to select permitted filters.
  RgbPixelFormat format = RgbPixelFormat::RGB8;
  /// Operation fixed by the factory before computing its storage effects.
  RgbResizePath path_ = RgbResizePath::Identity;
  /// Requested algorithm family preserved when binding the plan.
  RgbResizeMethod method_ = kDefaultResizeMethod;
  /// Whether the source requires an extra coverage plane during perceptual filtering.
  bool alpha = false;
  /// Whether native reductions may take a perceptual route.
  bool perceptual = kDefaultPerceptualDownscale;
};

/// Accumulate optional work counts, using separate samples to distinguish planning from execution.
/// Allocation bytes measure workspace requested, independently of live storage.
struct RgbResizeWork {
  /// Number of recorded planning and filter preparation steps.
  std::uint64_t preparations = 0;
  /// Count of observed workspace requests, including simulated allocations during planning.
  std::uint64_t allocation_requests = 0;
  /// Sum of requested workspace byte extents across observations, independent of current residency.
  std::uint64_t allocation_bytes = 0;
};
#if !defined(__CUDACC__)
MMLTK_REFLECT_FIELDS(RgbResizeWork)
#endif
/// Reuse one CPU worker's resize state across images with owned or caller-supplied scratch.
class RgbImageResizer {
public:
  /// Create a single-threaded worker, rejecting other thread counts and unavailable methods.
  explicit RgbImageResizer(int thread_count = 1,
                           bool perceptual_downscale = kDefaultPerceptualDownscale,
                           RgbResizeMethod method = kDefaultResizeMethod);
  /// Release internally owned workspace and end use of borrowed regions.
  ~RgbImageResizer();
  /// Keep a worker's filter state and workspace exclusive to that instance.
  RgbImageResizer(const RgbImageResizer&) = delete;
  /// Prevent copy assignment from aliasing active scratch storage.
  RgbImageResizer& operator=(const RgbImageResizer&) = delete;
  /// Transfer the prepared state, preserving any external storage lifetime requirements.
  RgbImageResizer(RgbImageResizer&&) noexcept;
  /// Replace the current worker with another worker's state and workspace bindings.
  RgbImageResizer& operator=(RgbImageResizer&&) noexcept;
  /// Choose the filter from validated geometry and format, rejecting unavailable methods and
  /// unrepresentable extents.
  [[nodiscard]] static RgbResizeWorkspacePlan workspace_plan(
      std::uint32_t source_width, std::uint32_t source_height, std::uint32_t target_width,
      std::uint32_t target_height, ImageResizeMode, bool perceptual,
      RgbPixelFormat = RgbPixelFormat::RGB8, RgbResizeWork* observed = nullptr,
      RgbResizeMethod method = kDefaultResizeMethod);
  /// Reject unknown or unavailable methods before accepting resize work.
  static void require_method(RgbResizeMethod);
  /// Bind sufficient 64-byte-aligned caller storage before any owned allocation and keep it valid
  /// for all uses of the plan.
  void prepare(const RgbResizeWorkspacePlan&, std::span<std::byte> supplied);
  /// Report bound plan bytes or retained internal capacities, excluding opaque library temporaries.
  [[nodiscard]] std::size_t retained_bytes() const noexcept;
  /// Stretch tightly packed RGB8 between positive extents, rejecting null buffers and nonidentity
  /// Torch operations.
  void resize(const uint8_t* src, int src_width, int src_height, uint8_t* dst, int dst_width,
              int dst_height);
  /// After validation and preparation, place packed RGB8 on a disjoint contiguous float canvas with
  /// zero margins, preserving native byte steps or Torch precision.
  ImageResizeGeometry resize_to_planar(RgbConstImageView source, RgbMutableImageView destination,
                                       ImageResizeMode mode, RgbResizeWork* observed = nullptr);
  /// Reduce equal-format images in linear light with a two-by-two perceptual filter or copy
  /// identity exactly. Reject enlargement and overlap except exact identity aliases. Clamp floats
  /// with NaN mapped to zero and filter premultiplied color with averaged alpha and black at zero
  /// coverage. Decode sRGB once and re-encode after filtering.
  void downscale(RgbConstImageView source, RgbMutableImageView destination);

private:
  struct Impl;
  /// Exclusive worker state transferred by moves and released on destruction.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::imaging::resample
