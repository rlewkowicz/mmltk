#pragma once
#include "backend/imaging/annotation_color.h"
#include "common/types/cuda_qualifiers.h"
#include "frameworks/gpu/image/image_types.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include "mask_logits.h"

/// Define device views and asynchronous selection and refinement operations.
namespace mmltk::backend::imaging::raster::detail::assist {
/// Borrow a validated clean image cropped to the active pixels.
struct Image {
  /// Device address at the crop’s first pixel.
  const std::uint8_t* pixels;
  /// Number of accessible cropped columns.
  int width;
  /// Number of accessible cropped rows.
  int height;
  /// Original format, plane spacing and row pitch for channel reads.
  frameworks::gpu::ImagePlaneDescriptor descriptor{};
};

/// Half-open pixel rectangle in crop coordinates.
struct Rect {
  /// First included horizontal pixel position.
  unsigned x;
  /// First included vertical pixel position.
  unsigned y;
  /// Number of covered columns.
  unsigned width;
  /// Number of covered rows.
  unsigned height;

  /// Check membership by subtracting the origin after validating lower bounds.
  [[nodiscard]] MMLTK_HOST_DEVICE bool contains(unsigned px, unsigned py) const noexcept {
    return px >= x && py >= y && px - x < width && py - y < height;
  }
};

/// Map source content into a padded destination canvas.
struct Canvas {
  /// Total output columns including padding.
  unsigned width;
  /// Total output rows including padding.
  unsigned height;
  /// Destination region occupied by projected source data.
  Rect content;
  /// First sampled source column.
  unsigned source_x{};
  /// First sampled source row.
  unsigned source_y{};
};

/// Encode one ordered selection edit for a launch packet.
struct Seed {
  /// Signed one-based row-major position, negative for subtraction.
  int position;
  /// Apply radial coverage instead of component flooding.
  bool brush;
};

/// Host description of ordered seed packets and common brush controls.
struct Seeds {
  /// Borrow host edits while constructing by-value packets.
  const Seed* values;
  /// Number of edits consumed in source order.
  unsigned count;
  /// Brush reach in crop pixels.
  float radius;
  /// Normalized fraction controlling radial falloff.
  float hardness;
  /// Raise fuzzy membership toward full coverage without changing component eligibility.
  float spread;
  /// Indicate whether color or edge tests constrain selection.
  bool criteria;
};

/// Borrow barrier responses over a crop-local rectangle.
struct EdgeMap {
  /// Packed device bytes or null for no edge detection.
  const std::uint8_t* pixels{};
  /// Placement and row dimensions of the response map.
  Rect area{};
  /// Invert barrier polarity so zero responses block traversal.
  bool fill_white = false;

  /// Test only whether response storage exists.
  [[nodiscard]] MMLTK_HOST_DEVICE explicit operator bool() const noexcept {
    return pixels != nullptr;
  }

  /// Return the local response or zero for missing or out-of-area pixels.
  [[nodiscard]] __device__ std::uint8_t at(unsigned x, unsigned y) const noexcept {
    return pixels && area.contains(x, y) ? pixels[std::size_t(y - area.y) * area.width + x - area.x]
                                         : 0;
  }

  /// Test barrier polarity within the available edge rectangle.
  [[nodiscard]] __device__ bool barrier(unsigned x, unsigned y) const noexcept {
    return pixels && area.contains(x, y) && ((at(x, y) != 0) != fill_white);
  }
};

/// Combine scoped pixel criteria and optional detection support.
struct Layer {
  /// Borrowed crop used to read selection colors.
  Image image;
  /// Rectangle defining the spatial test.
  Rect domain;
  /// Asymmetric HSV window for soft membership.
  AssistColorSelection color;
  /// Optional edge response and barrier rule.
  EdgeMap edges;
  /// Use edges as traversal barriers when selecting components.
  bool connected;
  /// Select the complement of the rectangle.
  bool outside_domain = false;
  /// Optional full-crop flags restricting support to detected boxes.
  const unsigned* detections{};
  /// Clear refinement pixels outside the rectangular domain.
  bool clip_to_domain = false;

  /// Combine rectangle polarity with optional detection membership.
  [[nodiscard]] MMLTK_HOST_DEVICE bool contains(unsigned x, unsigned y) const noexcept {
    return (outside_domain != domain.contains(x, y)) &&
           (!detections || detections[std::size_t(y) * image.width + x]);
  }
};

/// Bound one detection’s scan and provide its optional mask.
struct Candidate {
  /// Pixel-center projection of continuous box edges.
  Rect box;
  /// Borrowed native-resolution mask bytes, null when sampling logits.
  const std::uint8_t* binary;
  /// Alternative floating-point mask representation.
  MaskLogits logits;
  /// Crop rectangle occupied by mask samples.
  Rect placement;
  /// Bounding union of box and placed mask for evidence reduction.
  Rect scan;

  /// Reject pixels outside placement, then read binary support or sample logits.
  [[nodiscard]] MMLTK_HOST_DEVICE bool mask_contains(unsigned x, unsigned y) const noexcept {
    if (!placement.contains(x, y))
      return false;
    const unsigned px = x - placement.x, py = y - placement.y;
    return binary ? binary[std::size_t(py) * placement.width + px] != 0
                  : logits.contains(0, px, py, placement.width, placement.height);
  }
};

/// Maximum descriptors per by-value packet without separate descriptor transfers. Each block
/// reduces a disjoint strided subset of candidates.
inline constexpr int candidate_batch = 16;
/// Bound per-candidate partial reductions to 128 blocks for the supplied pixel count.
int evidence_tiles(int support);

/// Pass a short list of borrowed instance views by value.
struct Candidates {
  /// Up to sixteen entries indexed by the active batch count.
  Candidate items[candidate_batch];
};

/// Describe one editable layer of ordered foreground coverage.
struct MaskOcclusion {
  /// Location and packed dimensions of the mask.
  Rect area;
  /// Mutable device foreground bytes, skipped when absent.
  std::uint8_t* pixels;
  /// Higher values take precedence at overlapping pixels.
  unsigned order;
  /// Permit this mask to claim covered positions when its order is positive.
  bool occludes;
};

/// Carry a fixed batch for one ownership or removal sweep.
struct MaskOcclusions {
  /// Mask targets indexed by the launch’s candidate dimension.
  MaskOcclusion items[candidate_batch];
};

/// Group independent foreground extent queries into one launch.
struct MaskBounds {
  /// Pair a packed mask with its device output rectangle.
  struct Target {
    /// Crop-local placement of the input bytes.
    Rect area;
    /// Borrow the foreground plane until the reduction completes.
    const std::uint8_t* pixels;
    /// Device destination for origins and exclusive maximum coordinates.
    Rect* bounds;
  };

  /// Up to sixteen source and destination bindings for the reduction.
  Target items[candidate_batch];
};

/// Queue a claim or removal sweep on a shared ownership plane. Equal orders retain overlap.
cudaError_t occlude_masks(unsigned width, MaskOcclusions, int count, unsigned* owners, bool claim,
                          cudaStream_t);

/// Partial evidence totals kept separately for mask and box support.
struct Partial {
  /// Sum of signed weights on foreground pixels.
  double mask_sum;
  /// Sum of signed weights inside the detection rectangle.
  double box_sum;
  /// Number of pixels contributing to the foreground mean.
  unsigned mask_count;
  /// Number of pixels contributing to the box fallback.
  unsigned box_count;
};
/// Boolean edit applied to positive selection support.
enum class MaskOperation : std::uint8_t {
  /// Keep pixels in either input.
  Add,
  /// Remove selected pixels from the original.
  Subtract,
  /// Keep only pixels selected in both inputs.
  Intersect,
  /// Discard previous membership in favor of current selection.
  Replace,
  /// Preserve the original foreground decision.
  None
};

/// Hard crop-local clipping union passed by value.
struct ClipRegions {
  /// Storage for at most 64 permitted rectangles.
  Rect items[64];
  /// Number of active rectangles in the union.
  unsigned count{};
};

/// Queue removal of foreground outside every supplied rectangle.
cudaError_t clip_mask(Rect area, std::uint8_t*, ClipRegions, cudaStream_t);
/// Mark boundary-reaching labels and exclude them from traversal eligibility.
cudaError_t closed_components(Layer, std::uint8_t* eligible, const unsigned* labels, unsigned* open,
                              cudaStream_t);
/// Materialize scoped binary support from an existing mask or positive field.
cudaError_t cleanup_input(Layer, Rect area, const std::uint8_t* mask, const float* field,
                          std::uint8_t* output, cudaStream_t);
/// Threshold scoped byte values using an inclusive minimum.
cudaError_t cleanup_threshold(Layer, Rect area, const std::uint8_t*, std::uint8_t*,
                              unsigned threshold, cudaStream_t);

/// Borrow temporary device arrays for component selection and ranking.
struct ComponentScratch {
  /// Population or boundary flags indexed by component label.
  unsigned* counts;
  /// Packed population and tie-break values.
  unsigned long long* keys;
  /// Descending keys used for a multiple-island cutoff.
  unsigned long long* ranked;
  /// Temporary device allocation for radix sorting.
  void* sort;
  /// Capacity in bytes available to the sort.
  std::size_t sort_bytes;
};

/// Fixed RGB reference for the entire hint expansion.
struct HintColor {
  /// Channel means on the byte scale after trimming both tails.
  float rgb[3];
  /// Number of original samples, zero for an unusable hint.
  unsigned count;
};

/// Total bins for three independent byte histograms.
inline constexpr unsigned hint_histogram_size = 3 * 256;
/// Collect active hint samples and compute a fixed trimmed color reference.
cudaError_t hint_color(Layer, Rect, const std::uint8_t*, unsigned* histogram, HintColor*,
                       cudaStream_t);
/// Mark allowed color matches inside the growth envelope and outside barriers.
cudaError_t hint_eligibility(Layer, Rect, const std::uint8_t* envelope, const HintColor*,
                             float tolerance, std::uint8_t*, cudaStream_t);
/// Rank components by overlap with the hint, optionally excluding open labels.
cudaError_t hint_components(Layer, Rect, const std::uint8_t* hint, const std::uint8_t* eligible,
                            const unsigned* labels, unsigned* counts, unsigned long long* largest,
                            bool closed, unsigned* open, cudaStream_t);
/// Apply overlapping or dominant components with optional neighboring edge support.
cudaError_t hint_apply(Layer, Rect, const std::uint8_t* eligible, const unsigned* labels,
                       const unsigned* counts, const unsigned long long* largest, bool dominant,
                       bool include_edges, const std::uint8_t* envelope, const HintColor*,
                       float tolerance, std::uint8_t* output, std::uint8_t* support, cudaStream_t);
/// Accumulate a refined mask into optional weighted and binary preview buffers.
cudaError_t mask_preview(Layer, Rect, const std::uint8_t*, float weight, float* field,
                         std::uint8_t* selection, cudaStream_t);
/// Keep complete components touching the anchor under the chosen adjacency, preserving soft
/// coverage.
cudaError_t touching_components(Layer, const unsigned* labels, const std::uint8_t* anchor,
                                const float* suppression, bool eight, unsigned* touched,
                                float* selected, cudaStream_t);
/// Query temporary bytes for descending component sorting and return CUDA status.
cudaError_t island_sort_storage(int count, std::size_t&, cudaStream_t);
/// Fill bounded holes or filter labeled foreground by minimum population and maximum rank.
cudaError_t cleanup_components(Layer, Rect area, std::uint8_t*, const unsigned* labels,
                               ComponentScratch, bool holes, unsigned maximum, unsigned minimum,
                               cudaStream_t);
/// Remove features narrower than the requested pixel width by separable opening.
cudaError_t segment_open(Rect area, std::uint8_t* mask, std::uint8_t* output, unsigned width,
                         cudaStream_t);
/// Limit foreground to a contour band using inner edges where requested and available.
cudaError_t segment_band(Layer, Rect area, const std::uint8_t* mask, unsigned* labels,
                         unsigned* interiors, std::uint8_t* band, unsigned width, bool from_inside,
                         cudaStream_t);
/// Write cleaned values back into mask or membership storage under the optional support limit.
cudaError_t cleanup_apply(Layer, Rect area, const std::uint8_t*, std::uint8_t* mask, float* field,
                          const std::uint8_t* limit, cudaStream_t);
/// Prepare assist kernel entry points before admitting frame work.
cudaError_t prepare_kernels();
/// Queue opaque black and white rendering of binary support.
cudaError_t black_white(int pixels, const std::uint8_t* selection, std::uint8_t* rgba,
                        cudaStream_t);
/// Mark detection rectangles in the supplied crop-sized union buffer.
cudaError_t detection_boxes(int width, Candidates, int count, unsigned*, cudaStream_t);
/// Initialize an editable region from candidate mask or box coverage.
cudaError_t initialize_mask(Candidate, Rect area, std::uint8_t*, cudaStream_t);
/// Convert packed foreground bytes to unit floating-point weights.
cudaError_t mask_membership(Rect area, const std::uint8_t*, float*, cudaStream_t);
/// Apply an ordered mask operation to local or full-crop selection weights.
cudaError_t refine_mask(Layer, const float* selected, bool inverted, MaskOperation, Rect area,
                        const float* local, std::uint8_t*, cudaStream_t);
/// Queue foreground extrema for one through sixteen targets, rejecting invalid batch counts.
cudaError_t mask_bounds(MaskBounds, int count, cudaStream_t);
/// Write one device HSV sample at the supplied in-range crop coordinate.
cudaError_t pick(Image, int x, int y, AnnotationColor*, cudaStream_t);
/// Queue conversion to packed eight-bit luminance.
cudaError_t luminance(Image, std::uint8_t*, cudaStream_t);
/// Scale and threshold derivative responses into byte strengths.
cudaError_t magnitude(int pixels, const short* horizontal, const short* vertical, float scale,
                      float threshold, std::uint8_t*, cudaStream_t);
/// Keep directional gradient maxima above the weak threshold.
cudaError_t canny_maxima(int width, int height, const short* horizontal, const short* vertical,
                         float threshold, std::uint8_t*, cudaStream_t);
/// Keep labeled ridges with at least one strong response.
cudaError_t canny_hysteresis(int pixels, const short* horizontal, const short* vertical,
                             float threshold, const unsigned* labels, unsigned* strong,
                             std::uint8_t*, cudaStream_t);
/// Compute raw connected traversal eligibility before editing.
cudaError_t eligibility(Layer, std::uint8_t*, cudaStream_t);
/// Submit bounded seed packets in order and clear output when no seeds exist.
cudaError_t fold(Layer, const std::uint8_t* eligible, const unsigned* labels, Seeds,
                 float* selected, cudaStream_t);
/// Extend current selection onto adjacent barriers in a separate output field.
cudaError_t include_edges(Layer, const float*, float*, cudaStream_t);
/// Combine selected or computed membership into optional score and preview planes.
cudaError_t accumulate(Layer, const float* selected, bool inverted, float weight, float* sum,
                       float* preview, std::uint8_t* selection, cudaStream_t, bool neutral = false);
/// Render packed straight-alpha RGBA using opacity and signed field magnitude.
cudaError_t heatmap(int pixels, const float* field, float opacity, bool monochrome,
                    std::uint8_t* rgba, cudaStream_t);
/// Reduce one score per candidate using bounded partials and box fallback. Empty support produces
/// zero.
cudaError_t evidence(Image, const float* field, const Candidates&, int count, Partial*,
                     float* result, cudaStream_t);
}  // namespace mmltk::backend::imaging::raster::detail::assist
