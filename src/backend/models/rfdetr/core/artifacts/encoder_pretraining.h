#pragma once
#include <cstdint>
#include <filesystem>
#include <span>
#include <stop_token>
#include <vector>
#include "backend/models/rfdetr/contract/encoder_pretraining.h"
#include "model_state_load.h"

namespace mmltk::backend::models::rfdetr {
class NativeRfDetrModel;

/// Reports which encoder was installed and how its tensors matched.
struct EncoderPretrainingResult final {
  /// Verified upstream identity and conversion revision for the initialized encoder.
  EncoderPretrainingProvenance provenance;
  /// Model state matching summary from the staged parameter transfer.
  ModelStateLoadSummary summary;
};

/// Validate and adapt the pinned encoder before installing weights, honoring cancellation and
/// reporting incompatible state.
[[nodiscard]] EncoderPretrainingResult initialize_encoder_pretraining(NativeRfDetrModel&,
                                                                      const std::filesystem::path&,
                                                                      std::stop_token = {});

namespace detail {
/// Copy finite CPU float32 tensors from a bounded safetensors span, rejecting gaps, overlaps and
/// shape mismatches.
[[nodiscard]] std::vector<NormalizedModelStateEntry> decode_encoder_safetensors(
    std::span<const std::uint8_t> bytes, std::uint64_t maximum_bytes);
/// Adapt square float32 CPU patch kernels up to 32 pixels using a bicubic pseudoinverse, reusing
/// unchanged tensors.
[[nodiscard]] torch::Tensor resample_encoder_patch(const torch::Tensor&, std::int64_t patch_size);
/// Preserve the prefix token while interpolating a square float32 CPU position table to a grid of
/// one through 128 patches.
[[nodiscard]] torch::Tensor resample_encoder_positions(const torch::Tensor&, std::int64_t grid);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
