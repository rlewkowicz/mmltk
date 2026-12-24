#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>
namespace mmltk_onnx {
class ModelProto;
}
namespace mmltk::backend::models::rfdetr::precision {
class CalibrationReader;
enum class ProbeReduction { Maximum, PerImageMean };
struct ProbeOutput {
 std::string name;
 std::vector<std::int64_t> shape;
 std::string input;
 ProbeReduction reduction;
 std::span<double> accumulator;
 std::size_t elements(std::int64_t batch) const;
 void accumulate(std::span<const float> values, std::size_t real) const;
};
// Accumulators borrow the caller's storage through all batches. Progress counts real rows.
void run_calibration_probe(mmltk_onnx::ModelProto probe, const std::vector<ProbeOutput>& outputs, CalibrationReader& reader, int device, cudaStream_t stream, std::stop_token stop,
 std::function_ref<void(std::size_t)> progress);
}  // namespace mmltk::backend::models::rfdetr::precision
