#pragma once
#include <NvInfer.h>
#include <cuda_runtime_api.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>

namespace mmltk::backend::ml::runtime::detail {
class EngineErrors final : public nvinfer1::IErrorRecorder {
public:
 static constexpr std::int32_t kCapacity = 32;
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
 // Called after capture ends with the enqueue sample, end status and pending sample.
 [[nodiscard]] bool CheckCapture(bool issued, cudaError_t submitted, cudaError_t ended, cudaError_t pending) const;
 [[nodiscard]] static bool capture_refusal(cudaError_t status) noexcept {
  return status == cudaErrorStreamCaptureUnsupported || status == cudaErrorStreamCaptureInvalidated;
 }

private:
 struct Reports {
  // After the public list fills, retain one first occurrence of each still-unseen
  // internal or allocation error in its original order.
  std::array<nvinfer1::ErrorCode, kCapacity + 2> codes{};
  std::int32_t count{};
  bool overflow{}, physical{}, allocation{};
  [[nodiscard]] std::span<const nvinfer1::ErrorCode> recorded() const noexcept { return std::span(codes).first(count); }
  [[nodiscard]] std::exception_ptr Failure(cudaError_t cuda, std::string_view operation, bool cache) const;
 };
 [[nodiscard]] std::optional<Reports> Observe() const noexcept;
 nvinfer1::ILogger& logger_;
 mutable std::mutex mutex_;
 Reports reports_;
 bool cancellation_only_ = true;
 std::atomic<RefCount> references_{0};
};
}  // namespace mmltk::backend::ml::runtime::detail
