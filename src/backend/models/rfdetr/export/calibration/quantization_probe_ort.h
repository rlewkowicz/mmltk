#pragma once
#include <onnxruntime_cxx_api.h>
#include <stop_token>
#include <string_view>

namespace mmltk::backend::models::rfdetr::precision {
/// Loads a serialized ONNX probe with cancellation tied to the supplied session options.
Ort::Session load_probe_session(const Ort::Env& environment, std::string_view bytes,
                                Ort::SessionOptions& options, std::stop_token stop);
/// Executes bound probe tensors with a stop callback that requests runtime termination.
void run_probe_session(Ort::Session& session, Ort::IoBinding& bindings, Ort::RunOptions& options,
                       std::stop_token stop);
}  // namespace mmltk::backend::models::rfdetr::precision
