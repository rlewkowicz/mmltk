#pragma once
#include <NvInfer.h>
#include <cuda_runtime_api.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string_view>

namespace mmltk::backend::ml::runtime::detail {
class EngineErrors final : public nvinfer1::IErrorRecorder {
public:
 explicit EngineErrors(nvinfer1::ILogger& logger) noexcept : logger_(logger) {}
 std::int32_t getNbErrors() const noexcept override;
 nvinfer1::ErrorCode getErrorCode(std::int32_t index) const noexcept override;
 ErrorDesc getErrorDesc(std::int32_t) const noexcept override { return "TensorRT typed engine error"; }
 bool hasOverflowed() const noexcept override;
 void clear() noexcept override;
 bool reportError(nvinfer1::ErrorCode code, ErrorDesc description) noexcept override;
 RefCount incRefCount() noexcept override { return ++references_; }
 RefCount decRefCount() noexcept override { return --references_; }
 void Check(bool succeeded, std::string_view operation, bool cache = false) const;
 [[nodiscard]] bool cancellation_failure_only() const noexcept;
 // Called only after the captured enqueue has ended, with both CUDA error samples.
 [[nodiscard]] bool CheckCapture(bool issued, cudaError_t submitted, cudaError_t ended, cudaError_t pending) const;
 [[nodiscard]] static bool capture_refusal(cudaError_t status) noexcept {
  return status == cudaErrorStreamCaptureUnsupported || status == cudaErrorStreamCaptureInvalidated;
 }

private:
 [[nodiscard]] bool permits_capture_fallback() const noexcept;
 nvinfer1::ILogger& logger_;
 mutable std::mutex mutex_;
 std::array<nvinfer1::ErrorCode, 32U> errors_{};
 std::int32_t count_ = 0;
 bool overflow_ = false;
 bool cancellation_only_ = true;
 std::atomic<RefCount> references_{0};
};
}  // namespace mmltk::backend::ml::runtime::detail
