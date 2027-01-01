#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

/// Project-specific namespace containing the ONNX protocol buffer types.
namespace mmltk_onnx {
/// Forward declaration of the model passed by value to probe execution.
class ModelProto;
}  // namespace mmltk_onnx

namespace mmltk::backend::models::rfdetr::precision {
class CalibrationReader;
/// Specifies how each batch contributes to calibration statistics.
enum class ProbeReduction {
  /// Keeps the largest finite value at each output position.
  Maximum,
  /// Adds channel means across real images while excluding padding.
  PerImageMean
};

/// Binds a named graph reduction to caller-owned accumulation storage.
struct ProbeOutput {
  /// Graph output tensor containing the measurement.
  std::string name;
  /// Positive dimensions declared for the reduction.
  std::vector<std::int64_t> shape;
  /// Source activation name used to identify invalid measurements.
  std::string input;
  /// Combination rule applied across graph batches.
  ProbeReduction reduction;
  /// Borrowed double-precision storage kept alive through all batches.
  std::span<double> accumulator;
  /// Checks reduction geometry against the batch and accumulator, returning the packed float count.
  std::size_t elements(std::int64_t batch) const;
  /// Merges finite values into maxima or real-row sums and rejects invalid measurements.
  void accumulate(std::span<const float> values, std::size_t real) const;
};

/// Runs the probe on a borrowed CUDA stream with caller-owned accumulators kept alive through
/// completion and progress counting only real images.
void run_calibration_probe(mmltk_onnx::ModelProto probe, const std::vector<ProbeOutput>& outputs,
                           CalibrationReader& reader, int device, cudaStream_t stream,
                           std::stop_token stop, std::function_ref<void(std::size_t)> progress);
}  // namespace mmltk::backend::models::rfdetr::precision
