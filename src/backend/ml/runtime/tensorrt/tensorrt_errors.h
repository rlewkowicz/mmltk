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
/// Collects bounded TensorRT failures while retaining evidence for physical and allocation errors
/// beyond the public limit.
class EngineErrors final : public nvinfer1::IErrorRecorder {
public:
  /// Limits public error enumeration to thirty-two reports per clear interval.
  static constexpr std::int32_t kCapacity = 32;

  /// Borrow the logger that will receive the vendor's original diagnostic text.
  explicit EngineErrors(nvinfer1::ILogger& logger) noexcept : logger_(logger) {}

  /// Return the retained error count capped at the public reporting capacity.
  std::int32_t getNbErrors() const noexcept override;
  /// Read a public error code or return the unspecified code for an invalid index.
  nvinfer1::ErrorCode getErrorCode(std::int32_t index) const noexcept override;

  /// Return a fixed typed-error description while original messages go to the logger.
  ErrorDesc getErrorDesc(std::int32_t) const noexcept override {
    return "TensorRT typed engine error";
  }

  /// Report whether a vendor error arrived after the public list filled.
  bool hasOverflowed() const noexcept override;
  /// Reset error codes, overflow and cancellation classification under the recorder lock.
  void clear() noexcept override;
  /// Log a report and retain significant overflow evidence, returning true for an internal failure.
  bool reportError(nvinfer1::ErrorCode code, ErrorDesc description) noexcept override;

  /// Atomically add a vendor reference and return the resulting count.
  RefCount incRefCount() noexcept override { return ++references_; }

  /// Atomically relinquish a vendor reference and return the remaining count.
  RefCount decRefCount() noexcept override { return --references_; }

  /// Combine the operation result with recorded failures and classify cache errors when requested.
  void Check(bool succeeded, std::string_view operation, bool cache = false) const;
  /// Return true for a complete report list containing only cancelled, aborted or interrupted
  /// execution failures, including an empty list.
  [[nodiscard]] bool cancellation_failure_only() const noexcept;
  /// After capture ends return true for success, false for recoverable refusal and throw for
  /// independent CUDA or TensorRT failures.
  [[nodiscard]] bool CheckCapture(bool issued, cudaError_t submitted, cudaError_t ended,
                                  cudaError_t pending) const;

  /// Recognize unsupported or invalidated stream capture statuses.
  [[nodiscard]] static bool capture_refusal(cudaError_t status) noexcept {
    return status == cudaErrorStreamCaptureUnsupported ||
           status == cudaErrorStreamCaptureInvalidated;
  }

private:
  /// Snapshots typed reports and their classification flags for processing outside the recorder
  /// lock.
  struct Reports {
    /// Preserves public order plus the first unseen internal and allocation failures after
    /// overflow.
    std::array<nvinfer1::ErrorCode, kCapacity + 2> codes{};
    /// Counts retained codes including privately preserved overflow evidence.
    std::int32_t count{};
    /// Marks reports received after reaching public capacity.
    bool overflow{};
    /// Remembers whether TensorRT reported an internal error.
    bool physical{};
    /// Remembers whether any vendor operation failed to allocate.
    bool allocation{};

    /// Borrow the populated prefix including any additional retained failure codes.
    [[nodiscard]] std::span<const nvinfer1::ErrorCode> recorded() const noexcept {
      return std::span(codes).first(count);
    }

    /// Build exception evidence from typed codes, CUDA status and the failed operation's context.
    [[nodiscard]] std::exception_ptr Failure(cudaError_t cuda, std::string_view operation,
                                             bool cache) const;
  };

  /// Take a consistent copy of pending reports when any are available.
  [[nodiscard]] std::optional<Reports> Observe() const noexcept;
  /// Borrows the engine logger used to forward error descriptions.
  nvinfer1::ILogger& logger_;
  /// Serializes report updates and snapshot reads independently of reference counts.
  mutable std::mutex mutex_;
  /// Accumulates error evidence until the next explicit clear.
  Reports reports_;
  /// Remains set only while reports describe cancelled, aborted or interrupted execution.
  bool cancellation_only_ = true;
  /// Counts references held through the TensorRT error recorder interface.
  std::atomic<RefCount> references_{0};
};
}  // namespace mmltk::backend::ml::runtime::detail
