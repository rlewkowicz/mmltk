#pragma once
#include "backend/data/loading/compiled_slice.h"
#include <cstdint>
#include <type_traits>
#include <cuda_runtime_api.h>
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"

namespace mmltk::backend::models::rfdetr {
/// Packs one group's draw probability and effect range for numeric planning.
struct GpuAugmentationGroupLaunchConfig {
  /// Base probability used when sampling this group.
  float probability = 0.0F;
  /// Lower endpoint of the interpolated effect magnitude.
  float min_strength = 0.0F;
  /// Upper endpoint of the interpolated effect magnitude.
  float max_strength = 0.0F;
};

/// Mirrors the reflected training groups in a trivially copyable layout shared with CUDA.
struct GpuAugmentationLaunchConfig {
  /// Zero selects identity geometry and disables effect draws.
  int enabled = 0;
  /// Controls horizontal and vertical flips and scaled rotation.
  GpuAugmentationGroupLaunchConfig geometry;
  /// Controls uniform magnification or reduction with random placement.
  GpuAugmentationGroupLaunchConfig resize;
  /// Controls brightness, contrast, saturation and grayscale draws.
  GpuAugmentationGroupLaunchConfig color;
  /// Controls additive channel noise or replacement with white pixels.
  GpuAugmentationGroupLaunchConfig noise;
  /// Controls interpolation toward the four-neighbor mean.
  GpuAugmentationGroupLaunchConfig blur;
  /// Controls channel attenuation, pixel dropout or a rectangular cutout.
  GpuAugmentationGroupLaunchConfig occlusion;
};

static_assert(std::is_standard_layout_v<GpuAugmentationLaunchConfig> &&
              std::is_trivially_copyable_v<GpuAugmentationLaunchConfig>);
static_assert(sizeof(GpuAugmentationGroupLaunchConfig) == 3 * sizeof(float));
static_assert(sizeof(GpuAugmentationLaunchConfig) ==
              sizeof(int) + 6 * sizeof(GpuAugmentationGroupLaunchConfig));

/// Describes physical sampling storage independently of normalized annotation geometry.
struct GpuAugmentationPreparedView {
  /// Borrowed planar RGB device data, null when sampling a fragmented slice.
  const float* pixels = nullptr;
  /// Physical columns available after any perceptual reduction.
  int width = 0;
  /// Physical rows available after any perceptual reduction.
  int height = 0;
  /// Distance between row starts in floats.
  std::int64_t row_stride = 0;
  /// Distance between color planes in floats.
  std::int64_t plane_stride = 0;
};

/// Binds a bounded source and optional donor to their original parameter, random and output row.
struct GpuAugmentationPair {
  /// Logical batch position retained by a single-image launch.
  std::int64_t row{};
  /// Borrowed compiled image bytes valid during the reader's ordered consumption.
  data::CompiledSlice source{};
  /// Borrowed donor image range when a paste is active.
  data::CompiledSlice donor{};
  /// Source and donor layouts in that order, including any prepared reductions.
  GpuAugmentationPreparedView views[2]{};
};

/// Floats reserved for one image's affine coefficients, flags and effects.
inline constexpr std::int64_t kGpuAugmentationParameterCount = 40;

/// Locates the two integer-valued floats and inverse transform in each paste row.
enum CopyPasteParameterIndex : std::uint8_t {
  /// Encoded donor index, negative to skip the paste.
  kPasteDonorSlot = 0,
  /// Encoded coverage policy selecting mask, box or no paste.
  kPasteMode = 1,
  /// Offset of the first of six row-major output-to-donor coefficients.
  kPasteInverse00 = 2,
};
/// Selects the donor coverage test applied before final image effects.
enum class GpuCopyPasteMode : std::uint8_t {
  /// Keeps every source pixel independent of donor data.
  Disabled = 0,
  /// Copies pixels selected by the donor's packed mask.
  Mask = 1,
  /// Copies samples inside the donor's normalized rectangle.
  Box = 2
};
/// Floats per paste record including its two integer-valued entries.
inline constexpr std::int64_t kGpuCopyPasteParameterCount =
    kPasteInverse00 + kAugmentationTransformSize;
static_assert(kGpuCopyPasteParameterCount == 8);
/// Enqueues interleaved RGBA byte conversion to planar unit RGB and reports launch failures.
void launch_gpu_rgba8_to_planar_float(const std::uint8_t* input, float* output,
                                      std::int64_t batch_size, int height, int width,
                                      cudaStream_t stream);
/// Enqueues typed model normalization and zero padding, skipping work if either batch count is
/// zero.
void launch_gpu_batch_normalization(const float* input, void* output,
                                    std::int64_t active_batch_size, std::int64_t output_batch_size,
                                    int height, int width, GpuPreprocessOutputType output_type,
                                    cudaStream_t stream, data::CompiledSlice slice = {});
/// Chooses how kernels recover the random key for each logical image.
enum class AugmentationKeys : std::uint8_t {
  /// Reconstructs keys from the run seed, epoch, rank, sequence and row.
  Training,
  /// Loads explicit device keys indexed by the original image row.
  PerImage
};

/// Collects borrowed device inputs and staged parameters for a stream-ordered augmentation launch.
struct AugmentationLaunch {
  /// Contiguous planar RGB source when neither slots nor compiled ranges supply pixels.
  const float* input{};
  /// Writable planar float batch indexed by the original logical row.
  float* output{};
  /// Device table of per-image transforms and photometric effects.
  const float* parameters{};
  /// Optional device table describing donor selection and inverse placement.
  const float* copy_paste_parameters{};
  /// Contiguous planar donor images indexed by the selected slot.
  const float* donor_images{};
  /// Packed foreground bits for mask-based pastes.
  const std::int64_t* donor_masks{};
  /// Normalized XYXY coordinates stored as four floats per donor slot.
  const float* donor_boxes{};
  /// Stride between donor masks in 64-bit words.
  std::int64_t donor_mask_words{};
  /// Images processed by this launch, one for a bounded source pair.
  std::int64_t batch_size{};
  /// Output rows per image and original mask height in pixels.
  int height{};
  /// Output columns per image and original mask width in pixels.
  int width{};
  /// Selects explicit device keys or reconstruction from training coordinates.
  AugmentationKeys keys{};
  /// Device key for each original image when explicit draws are requested.
  const std::uint64_t* image_keys{};
  /// Run seed shared by host and device training draws.
  std::uint64_t seed{};
  /// Training epoch contributing to each reconstructed image key.
  int epoch{};
  /// Worker rank separating deterministic training streams.
  int rank{};
  /// Batch sequence component of the training key.
  std::uint64_t sequence{};
  /// Selects inverse sampling for rotation, resizing, blur or copy-paste.
  bool remap{};
  /// Chooses unit RGB or channel-standardized model pixels after effects.
  GpuAugmentationOutputDomain output_domain{};
  /// CUDA work queue on which borrowed storage must remain available.
  cudaStream_t stream{};
  /// Optional device array of planar input addresses in logical row order.
  const float* const* input_slots{};
  /// Optional device array of planar donor addresses in metadata order.
  const float* const* donor_slots{};
  /// Optional source and donor view pairs for batch-wide perceptual reduction.
  const GpuAugmentationPreparedView* prepared{};
  /// Bounded reader ranges and original row when processing one image at a time.
  GpuAugmentationPair pair{};
};

/// Dispatches the selected key and sampling kernels, skipping empty batches and reporting CUDA
/// launch errors.
void launch_gpu_augmentation_images(const AugmentationLaunch&);
}  // namespace mmltk::backend::models::rfdetr
