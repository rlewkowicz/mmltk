#pragma once
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <exception>
#include <stop_token>
#include <string_view>

namespace mmltk::backend::models::rfdetr::precision {
Ort::Session load_probe_session(const Ort::Env& environment, std::string_view bytes, Ort::SessionOptions& options, std::stop_token stop);
void run_probe_session(Ort::Session& session, Ort::IoBinding& bindings, Ort::RunOptions& options, std::stop_token stop);
// Select the operation error after all physical resources have settled or entered custody.
void finish_calibration_probe(std::exception_ptr operation, cudaError_t retirement, std::exception_ptr allocator_failure = {});
}  // namespace mmltk::backend::models::rfdetr::precision
