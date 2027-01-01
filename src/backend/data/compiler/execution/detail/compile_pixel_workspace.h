#pragma once
#include "image_decoder.h"
#include "compile_resources.h"
#include "backend/imaging/resample/image_resize.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::data::detail {
/// Locate the current operation when measuring or diagnosing pixel conversion.
enum class CompilePixelStage : std::uint8_t {
  /// Check the encoded input, precomputed layout and supplied storage.
  Validation,
  /// Bind the prepared resampling plan to its scratch range.
  Preparation,
  /// Expand the encoded bytes into the decoder's pixel representation.
  Decode,
  /// Prepare the destination after successful decoding and before storing pixels.
  Destination,
  /// Resize and write the final image into caller-provided storage.
  ResizeStore,
  /// Mark successful completion of the entire conversion.
  Complete
};

/// Capture the selected conversion path, memory requirements and timing for one image.
struct CompilePixelObservation {
  /// Identify the encoding recognized in the image header.
  ImageEncoding codec = ImageEncoding::Stb;
  /// Record which resize path the planner selected.
  imaging::resample::RgbResizePath path = imaging::resample::RgbResizePath::Identity;
  /// Report the RGB sampling method selected by the resize plan.
  imaging::resample::RgbResizeMethod method = imaging::resample::kDefaultResizeMethod;
  /// Measure the encoded image width in pixels.
  std::uint32_t source_width = 0;
  /// Measure the encoded image height in pixels.
  std::uint32_t source_height = 0;
  /// Measure the destination canvas width in pixels.
  std::uint32_t target_width = 0;
  /// Measure the destination canvas height in pixels.
  std::uint32_t target_height = 0;
  /// Record the size of the compressed input in bytes.
  std::uint64_t encoded_bytes = 0;
  /// Record the planned working buffer extent in bytes.
  std::uint64_t requested_bytes = 0;
  /// Account for opaque decoder or library allocations in bytes.
  std::uint64_t opaque_bytes = 0;
  /// Record the minimum byte capacity of the planned destination.
  std::uint64_t output_bytes = 0;
  /// Measure input and workspace checks in nanoseconds.
  std::uint64_t validation_ns = 0;
  /// Measure the time to bind the resizer's supplied workspace in nanoseconds.
  std::uint64_t preparation_ns = 0;
  /// Measure image decoding in nanoseconds.
  std::uint64_t decode_ns = 0;
  /// Measure the caller's destination preparation in nanoseconds.
  std::uint64_t destination_ns = 0;
  /// Measure the final resampling and stores in nanoseconds.
  std::uint64_t resize_store_ns = 0;
  /// Measure total wall time of the conversion in nanoseconds.
  std::uint64_t duration_ns = 0;
  /// Flag a conversion that left the pipeline through an exception.
  bool failed = false;
  /// Identify the stage reached at completion or failure.
  CompilePixelStage stage = CompilePixelStage::Validation;
  /// Measure nanoseconds spent in the stage that failed.
  std::uint64_t failed_stage_ns = 0;
  /// Count observed preparations of resize state.
  std::uint64_t resize_preparations = 0;
  /// Count allocation requests attributed to the resizer.
  std::uint64_t resize_allocation_requests = 0;
  /// Sum the byte extents requested during resize preparation.
  std::uint64_t resize_allocation_bytes = 0;
  /// Record thread CPU time for the conversion in nanoseconds.
  std::uint64_t cpu_ns = 0;
  /// Indicate that processor time could not be measured completely.
  bool cpu_incomplete = false;
};
MMLTK_REFLECT_FIELDS(CompilePixelObservation)
/// Receive a borrowed image conversion observation synchronously.
using CompilePixelObserver = std::function<void(const CompilePixelObservation&)>;

/// Specify the destination shape and the sampling decisions used to plan conversion.
struct CompilePixelPolicy {
  /// Set the number of horizontal pixels in the output.
  std::uint32_t width = 0;
  /// Set the number of vertical pixels in the output.
  std::uint32_t height = 0;
  /// Select the source-to-canvas geometry transform.
  imaging::resample::ImageResizeMode mode = imaging::resample::kDefaultResizeMode;
  /// Request perceptual filtering on suitable downscaling paths.
  bool perceptual = imaging::resample::kDefaultPerceptualDownscale;
  /// Choose the RGB sampling implementation.
  imaging::resample::RgbResizeMethod method = imaging::resample::kDefaultResizeMethod;
  /// Compare the full geometry and filter policy for plan compatibility.
  bool operator==(const CompilePixelPolicy&) const = default;
};

/// Precompute decoder, resize and destination requirements before admitting pixel work. The
/// admitted resource demand and geometry form one immutable plan.
class CompilePixelWorkspacePlan final {
public:
  /// Borrow the source header this plan was derived from.
  [[nodiscard]] const ImageHeader& header() const noexcept { return header_; }

  /// Borrow the target geometry and transformation choices fixed by the plan.
  [[nodiscard]] CompilePixelPolicy policy() const noexcept { return policy_; }

  /// Expose the scheduler request for supplied and opaque capacity.
  [[nodiscard]] CompileResources resources() const noexcept { return resources_; }

  /// Return the byte extent required for the caller-supplied working range.
  [[nodiscard]] std::size_t bytes() const noexcept { return resources_.bytes; }

  /// Borrow the layout required for the output image.
  [[nodiscard]] const imaging::resample::RgbImageLayout& destination() const noexcept {
    return destination_;
  }

  /// Borrow precomputed resampling decisions for execution and observation.
  [[nodiscard]] const imaging::resample::RgbResizeWorkspacePlan& resize_plan() const noexcept {
    return resize_;
  }

private:
  friend class CompilePixelWorkspace;
  friend CompilePixelWorkspacePlan compile_pixel_workspace_plan(const ImageHeader&,
                                                                CompilePixelPolicy,
                                                                imaging::resample::RgbResizeWork*);
  /// Prepare matching decode and resize plans and optionally account for preparation work.
  CompilePixelWorkspacePlan(const ImageHeader&, CompilePixelPolicy,
                            imaging::resample::RgbResizeWork*);
  /// Retain the original header for execution-time compatibility checks.
  ImageHeader header_;
  /// Remember the exact requested image conversion.
  CompilePixelPolicy policy_;
  /// Store the decoder's workspace requirements for this encoding.
  ImageDecodePlan decoder_;
  /// Store the selected resize path and temporary storage layout.
  imaging::resample::RgbResizeWorkspacePlan resize_;
  /// Separate aligned decode memory from the following resize workspace.
  std::size_t decoder_extent_ = 0;
  /// Keep a single admission request covering the planned operation.
  CompileResources resources_;
  /// Describe the caller-owned image that receives the final pixels.
  imaging::resample::RgbImageLayout destination_;
};

/// Plan the conversion for a rectangular policy and optionally accumulate resize work.
[[nodiscard]] CompilePixelWorkspacePlan compile_pixel_workspace_plan(
    const ImageHeader&, CompilePixelPolicy, imaging::resample::RgbResizeWork* observed = nullptr);
/// Plan a square target using the selected mode, perceptual setting and RGB method.
[[nodiscard]] CompilePixelWorkspacePlan compile_pixel_workspace_plan(
    const ImageHeader&, std::uint32_t resolution, imaging::resample::ImageResizeMode,
    bool perceptual, imaging::resample::RgbResizeMethod = imaging::resample::kDefaultResizeMethod);

/// Reuse session controls while binding scratch and output only for the current conversion. Prepare
/// any supplied storage after decoding and before the first pixel store.
class CompilePixelWorkspace final {
public:
  /// Decode with 64-byte-aligned scratch, invoke destination preparation after decoding and store
  /// planar floats into a matching destination. Report success or failure synchronously before
  /// propagating conversion errors. Both optional observations borrow their targets only through
  /// this call.
  void write(
      const CompilePixelWorkspacePlan&, std::span<const std::uint8_t> encoded, const ImageHeader&,
      std::span<std::byte> workspace, imaging::resample::RgbMutableImageView destination,
      std::function_ref<void()> prepare_destination = +[] {},
      const CompilePixelObserver& observer = {},
      imaging::resample::RgbResizeWork* resize_observed = nullptr);

private:
  /// Reuse the image decoding control across admitted inputs.
  ImageDecoder decoder_;
  /// Perform resampling on the current worker without a separate resize pool.
  imaging::resample::RgbImageResizer resizer_{1};
};
}  // namespace mmltk::backend::data::detail
