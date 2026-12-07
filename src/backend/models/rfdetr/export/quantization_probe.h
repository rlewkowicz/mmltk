#pragma once
#include "calibration_reader.h"
#include "onnx_graph.h"
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <string_view>
#include <exception>
#include <functional>
#include <stop_token>
namespace mmltk::backend::models::rfdetr::precision {
struct ProbeOutput {
 std::string name;
 std::vector<std::int64_t> shape;
 std::size_t elements() const;
};
Ort::Session load_probe_session(const Ort::Env& environment,std::string_view bytes,Ort::SessionOptions& options,std::stop_token stop);
void run_probe_session(Ort::Session& session,Ort::IoBinding& bindings,Ort::RunOptions& options,std::stop_token stop);
// Report the operation after custody has settled or retained its resources.
void finish_calibration_probe(std::exception_ptr operation,cudaError_t retirement,std::exception_ptr allocator_failure={});
// Supplies only named scalar/channel reductions packed in output order.
void run_calibration_probe(Model probe, const std::vector<ProbeOutput>& outputs, CalibrationReader& reader, int device, cudaStream_t stream,
 std::stop_token stop, std::function_ref<void(std::span<const float>,std::size_t)> consume);
}
