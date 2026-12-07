#include "src/backend/ml/runtime/onnx_environment.h"
#include <mutex>
#include <array>
#include <memory>
#include <string>
namespace mmltk::backend::ml::runtime {
namespace {
std::mutex& onnx_environment_mutex() {
 static std::mutex mutex;
 return mutex;
}
}  // namespace
void configure_onnx_cuda(Ort::SessionOptions& session, Ort::RunOptions& run, int device_id, void* stream, bool tf32) {
  session.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
  session.SetIntraOpNumThreads(1);
  session.SetInterOpNumThreads(1);
  const auto& api = Ort::GetApi();
  OrtCUDAProviderOptionsV2* provider = nullptr;
  Ort::ThrowOnError(api.CreateCUDAProviderOptions(&provider));
  const std::unique_ptr<OrtCUDAProviderOptionsV2, decltype(api.ReleaseCUDAProviderOptions)> cuda_options(provider, api.ReleaseCUDAProviderOptions);
  const auto device = std::to_string(device_id);
  const std::array<const char*, 3> keys{"device_id", "do_copy_in_default_stream", "use_tf32"};
  const std::array<const char*, 3> values{device.c_str(), "1", tf32 ? "1" : "0"};
  Ort::ThrowOnError(api.UpdateCUDAProviderOptions(cuda_options.get(), keys.data(), values.data(), keys.size()));
  Ort::ThrowOnError(api.UpdateCUDAProviderOptionsWithValue(cuda_options.get(), "user_compute_stream", stream));
  session.AppendExecutionProvider_CUDA_V2(*cuda_options);
  run.AddConfigEntry("disable_synchronize_execution_providers", "1");
 }
OnnxEnvironment::OnnxEnvironment(const OrtLoggingLevel logging_level, const char* const log_id) {
 std::scoped_lock lock(onnx_environment_mutex());
 environment_ = Ort::Env(logging_level, log_id);
}
OnnxEnvironment::~OnnxEnvironment() noexcept {
 std::scoped_lock lock(onnx_environment_mutex());
 if (OrtEnv* const environment = environment_.release()) Ort::GetApi().ReleaseEnv(environment);
}
}  // namespace mmltk::backend::ml::runtime
