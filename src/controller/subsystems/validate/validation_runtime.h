#pragma once
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include "backend/models/rfdetr/inference/validate.h"
#include "controller/subsystems/system/compute_runtime.h"

namespace mmltk::controller {
/// Returns execution status independently of any completed report or evaluation.
struct ValidationRuntimeResult final {
  /// Describes success, cancellation or failure and the processed image count.
  contracts::ComputeTerminal terminal{};
  /// Names the published JSON report, empty when no report was committed.
  std::filesystem::path report{};
  /// Retains backend metrics and detail rows when evaluation produced a result.
  std::optional<mmltk::backend::models::rfdetr::ValidationBackendResult> evaluation{};
};

/// Defines cancellable validation execution and physical resource retirement.
class ValidationRuntime {
public:
  /// Allows the owning controller to destroy an injected validation implementation.
  virtual ~ValidationRuntime() = default;

  /// Retires physical validation resources and permits repeated calls after success.
  virtual void Close() {}

  /// Reports unresolved validation resource custody, defaulting to safe release.
  [[nodiscard]] virtual bool HasUnsafeCustody() const noexcept { return false; }

  /// Evaluates one request with progress and sample callbacks for the supplied generation.
  [[nodiscard]] virtual ValidationRuntimeResult Run(
      mmltk::backend::models::rfdetr::ValidateRequest, std::stop_token, const ComputeProgressSink&,
      const mmltk::backend::models::rfdetr::ValidationDelivery&, std::uint64_t generation = 0) = 0;
};

/// Runs validation on a configured CUDA session and optionally publishes a report.
class CudaValidationRuntime final : public ValidationRuntime {
public:
  /// Creates the validation session for a resolved device with optional diagnostics.
  explicit CudaValidationRuntime(DirectComputeConfiguration,
                                 services::RuntimeDiagnosticTarget = {});
  /// Releases private validation session resources.
  ~CudaValidationRuntime() override;
  /// Settles outstanding work and retires the CUDA validation session.
  void Close() override;
  /// Checks whether the session's CUDA resources remain unsafe to release.
  [[nodiscard]] bool HasUnsafeCustody() const noexcept override;
  /// Requires matching compute and compile devices and at most one backend evaluation. Converts
  /// exceptions to failure while retaining any evaluation produced before report failure.
  [[nodiscard]] ValidationRuntimeResult Run(
      mmltk::backend::models::rfdetr::ValidateRequest, std::stop_token, const ComputeProgressSink&,
      const mmltk::backend::models::rfdetr::ValidationDelivery&,
      std::uint64_t generation = 0) override;

private:
  /// Receives execution diagnostics for the admitted validation generation.
  services::RuntimeDiagnosticTarget diagnostics_;
  class Impl;
  /// Owns the backend session and its stream resources.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller
