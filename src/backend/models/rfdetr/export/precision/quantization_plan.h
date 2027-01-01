#pragma once
#include "backend/models/rfdetr/contract/model_topology.h"
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace mmltk_onnx {
class ModelProto;
}

namespace mmltk::backend::models::rfdetr::precision {
/// Identifies the original constant and channel axis for a weighted operation.
struct PlannedWeight {
  /// Unique consumer operation name.
  std::string node;
  /// Constant input selected for weight quantization.
  std::string tensor;
  /// Tensor dimension along which independent scales are measured.
  int axis;
};

/// Marks one operator input for a calibrated activation pair.
struct ActivationSlot {
  /// Operation whose input must be rebound.
  std::string node;
  /// Zero-based position of the activation operand.
  int slot;
  /// Source activation used to look up the measured peak.
  std::string tensor;
};

/// Describes one projection that must compensate for normalization scaling.
struct SmoothingReader {
  /// Name of the projection consuming the scaled activation.
  std::string node;
  /// Matrix width used to associate weight entries with input channels.
  std::int64_t columns;
};

/// Groups a normalization and all projections sharing its channel scaling.
struct SmoothingNorm {
  /// Normalization operation selected for smoothing.
  std::string node;
  /// Activation whose channel peaks determine candidate scales.
  std::string output;
  /// Number of independently scaled channels.
  std::int64_t channels;
  /// Projection consumers requiring reciprocal compensation.
  std::vector<SmoothingReader> readers;
};

/// Identifies a bias addition and the matrix geometry needed to estimate output error.
struct MlpBias {
  /// Name of the addition applying the bias.
  std::string add;
  /// Input position holding the constant bias.
  int slot;
  /// Weighted operation whose rounding error is measured.
  std::string projection;
  /// Projection row count used to match activation statistics.
  std::int64_t input_channels;
  /// Projection column count determining the number of bias corrections.
  std::int64_t output_channels;
};

/// Freezes structurally verified quantization choices for calibration and deployment emission.
class Int8Plan final {
public:
  /// Borrows the weighted operations and selected channel axes.
  [[nodiscard]] std::span<const PlannedWeight> weighted() const noexcept { return weights_; }

  /// Borrows activation inputs requiring quantize/dequantize insertion.
  [[nodiscard]] std::span<const ActivationSlot> activations() const noexcept { return slots_; }

  /// Returns coordinated normalization and projection groups.
  [[nodiscard]] std::span<const SmoothingNorm> smoothing() const noexcept { return smoothing_; }

  /// Returns correction targets for selected MLP biases.
  [[nodiscard]] std::span<const MlpBias> biases() const noexcept { return biases_; }

private:
  /// Restricts construction to structural planning.
  Int8Plan() = default;
  friend Int8Plan plan_int8(const mmltk_onnx::ModelProto&, ModelTask);
  /// Ordered constant weight targets.
  std::vector<PlannedWeight> weights_;
  /// Consumer input positions requiring activation scales.
  std::vector<ActivationSlot> slots_;
  /// Groups whose activation ranges can be balanced against downstream weights.
  std::vector<SmoothingNorm> smoothing_;
  /// Ordered additions used for bias measurements and replay.
  std::vector<MlpBias> biases_;
};

/// Analyzes task-specific graph structure and validates selected weights before returning a
/// quantization plan.
Int8Plan plan_int8(const mmltk_onnx::ModelProto& calibration, ModelTask task);
}  // namespace mmltk::backend::models::rfdetr::precision
