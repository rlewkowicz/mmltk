#pragma once
#include "calibration_reader.h"
#include "onnx_graph.h"
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <exception>
#include <functional>
#include <stop_token>
namespace mmltk::backend::models::rfdetr::precision {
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
Ort::Session load_probe_session(const Ort::Env& environment,std::string_view bytes,Ort::SessionOptions& options,std::stop_token stop);
void run_probe_session(Ort::Session& session,Ort::IoBinding& bindings,Ort::RunOptions& options,std::stop_token stop);
// Report the operation after custody has settled or retained its resources.
void finish_calibration_probe(std::exception_ptr operation,cudaError_t retirement,std::exception_ptr allocator_failure={});
// Accumulators borrow the caller's storage through all batches. Progress counts real rows.
void run_calibration_probe(Model probe, const std::vector<ProbeOutput>& outputs, CalibrationReader& reader, int device, cudaStream_t stream,
 std::stop_token stop, std::function_ref<void(std::size_t)> progress);
}
